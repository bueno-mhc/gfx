/// @file compiler.cpp
/// @brief The render graph compiler: a frame's declarations → a CompiledGraph.
///
/// Steps, in order (docs/render-design.md §A):
/// 1. validation of every declaration (descriptions, ranges, states, attachments, usages, conflicts within a pass);
/// 2. pieces: each texture is split into its subresources (mip level × array layer), each buffer into the byte segments its
///    accesses' ranges delimit, so every access covers whole pieces;
/// 3. dependencies: per piece, each read finds the write that made the version it reads (a data edge) and the next write
///    (a write-after-read edge); consecutive writes are ordered (write-after-write); explicit depends_on() edges are added;
/// 4. cycles (stale reads can make them), queues (by kind and policy), stages each queue cannot run, host passes after GPU work;
/// 5. culling: passes kept are the sinks (side effects, host passes, the last writers of imported and history resources) and
///    whatever they read, transitively;
/// 6. ordering: a topological sort (host passes first; then declaration order, or with reordering the passes feeding other
///    queues first);
/// 7. placement: transients whose uses all happen before another's share memory (first fit, largest first);
/// 8. barriers: per piece, a simulation of layouts, writes, reads and ownership in plan order gives each pass its barriers
///    (reads of one layout merged), the ownership transfers, the final states and the synchronization edges they need;
/// 9. batches: runs of one queue's passes, split where another queue's pass is waited for or waits; the last batch waits for
///    every queue and signals the frame;
/// 10. split barriers (events), load and store operations, statistics.
module gfx.render_graph;

import std;
import gfx.enums;
import gfx.errors;
import gfx.handles;
import gfx.interface;
import gfx.render_graph.enums;
import gfx.render_graph.errors;
import gfx.render_graph.handles;
import :descriptions;
import :plan;
import :graph;
import :state;

namespace gfx::render_graph
{

namespace
{

/// No index.
constexpr std::uint32_t NO_INDEX = ~0U;

/// The position of what happened before the frame (an imported resource's initial state, a history resource at the end of
/// the previous frame).
constexpr std::uint32_t BEFORE_FRAME = ~0U - 1U;

/// The GPU queues, by index (PassQueue values 0 to 2).
constexpr std::size_t GPU_QUEUES = GRAPH_QUEUE_COUNT;

/// The writes among memory accesses.
constexpr MemoryAccess WRITE_ACCESSES = MemoryAccess::SHADER_STORAGE_WRITE | MemoryAccess::COLOR_ATTACHMENT_WRITE |
                                        MemoryAccess::DEPTH_STENCIL_ATTACHMENT_WRITE | MemoryAccess::TRANSFER_WRITE |
                                        MemoryAccess::HOST_WRITE | MemoryAccess::MEMORY_WRITE |
                                        MemoryAccess::ACCELERATION_STRUCTURE_WRITE;

/// Stages a compute queue runs.
constexpr PipelineStage COMPUTE_QUEUE_STAGES = PipelineStage::DRAW_INDIRECT | PipelineStage::COMPUTE_SHADER | PipelineStage::TRANSFER |
                                               PipelineStage::HOST | PipelineStage::RAY_TRACING_SHADER |
                                               PipelineStage::ACCELERATION_STRUCTURE_BUILD | PipelineStage::ALL_COMMANDS;

/// Stages a transfer queue runs.
constexpr PipelineStage TRANSFER_QUEUE_STAGES = PipelineStage::TRANSFER | PipelineStage::HOST | PipelineStage::ALL_COMMANDS;

/// The index of a GPU queue.
constexpr auto
queue_index(PassQueue queue) noexcept -> std::size_t
{
    return static_cast<std::size_t>(queue);
}

/// The queue type of a GPU queue.
constexpr auto
to_queue_type(PassQueue queue) noexcept -> QueueType
{
    switch (queue)
    {
        case PassQueue::COMPUTE:
            return QueueType::COMPUTE;
        case PassQueue::TRANSFER:
            return QueueType::TRANSFER;
        default:
            return QueueType::GRAPHICS;
    }
}

/// Whether @p visible (stages a write is visible to) covers @p stages.
constexpr auto
covers(PipelineStage visible,
       PipelineStage stages) noexcept -> bool
{
    return has_any(visible, PipelineStage::ALL_COMMANDS) || has_all(visible, stages);
}

/// Whether @p visible (accesses a write is visible to) covers @p access.
constexpr auto
covers(MemoryAccess visible,
       MemoryAccess access) noexcept -> bool
{
    if (has_all(visible, access))
    {
        return true;
    }
    return has_any(visible, MemoryAccess::MEMORY_READ) && is_empty(access & WRITE_ACCESSES);
}

/// The image usage an access in @p state needs.
constexpr auto
image_usage_of(ResourceState state) noexcept -> ImageUsage
{
    switch (state)
    {
        case ResourceState::VERTEX_SHADER_SAMPLED_READ:
        case ResourceState::FRAGMENT_SHADER_SAMPLED_READ:
        case ResourceState::COMPUTE_SHADER_SAMPLED_READ:
        case ResourceState::SHADER_SAMPLED_READ:
            return ImageUsage::SAMPLED;
        case ResourceState::GENERAL:
        case ResourceState::VERTEX_SHADER_STORAGE_READ:
        case ResourceState::FRAGMENT_SHADER_STORAGE_READ:
        case ResourceState::FRAGMENT_SHADER_STORAGE_WRITE:
        case ResourceState::COMPUTE_SHADER_STORAGE_READ:
        case ResourceState::COMPUTE_SHADER_STORAGE_WRITE:
        case ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE:
        case ResourceState::SHADER_STORAGE_READ:
        case ResourceState::SHADER_STORAGE_READ_WRITE:
            return ImageUsage::STORAGE;
        case ResourceState::FRAGMENT_SHADER_INPUT_ATTACHMENT:
            return ImageUsage::INPUT_ATTACHMENT;
        case ResourceState::COLOR_ATTACHMENT_READ:
        case ResourceState::COLOR_ATTACHMENT_WRITE:
        case ResourceState::COLOR_ATTACHMENT_READ_WRITE:
            return ImageUsage::COLOR_ATTACHMENT;
        case ResourceState::DEPTH_STENCIL_ATTACHMENT_READ:
        case ResourceState::DEPTH_STENCIL_ATTACHMENT_WRITE:
            return ImageUsage::DEPTH_STENCIL_ATTACHMENT;
        case ResourceState::TRANSFER_SOURCE:
            return ImageUsage::TRANSFER_SOURCE;
        case ResourceState::TRANSFER_DESTINATION:
            return ImageUsage::TRANSFER_DESTINATION;
        case ResourceState::SHADING_RATE_ATTACHMENT:
            return ImageUsage::SHADING_RATE_ATTACHMENT;
        default:
            return ImageUsage::NONE;
    }
}

/// The buffer usage an access in @p state needs.
constexpr auto
buffer_usage_of(ResourceState state) noexcept -> BufferUsage
{
    switch (state)
    {
        case ResourceState::GENERAL:
            return BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE | BufferUsage::TRANSFER_DESTINATION;
        case ResourceState::INDIRECT_ARGUMENT:
            return BufferUsage::INDIRECT;
        case ResourceState::VERTEX_BUFFER:
            return BufferUsage::VERTEX;
        case ResourceState::INDEX_BUFFER:
            return BufferUsage::INDEX;
        case ResourceState::VERTEX_SHADER_UNIFORM_READ:
        case ResourceState::FRAGMENT_SHADER_UNIFORM_READ:
        case ResourceState::COMPUTE_SHADER_UNIFORM_READ:
            return BufferUsage::UNIFORM;
        case ResourceState::VERTEX_SHADER_SAMPLED_READ:
        case ResourceState::FRAGMENT_SHADER_SAMPLED_READ:
        case ResourceState::COMPUTE_SHADER_SAMPLED_READ:
        case ResourceState::SHADER_SAMPLED_READ:
            return BufferUsage::UNIFORM_TEXEL;
        case ResourceState::VERTEX_SHADER_STORAGE_READ:
        case ResourceState::FRAGMENT_SHADER_STORAGE_READ:
        case ResourceState::FRAGMENT_SHADER_STORAGE_WRITE:
        case ResourceState::COMPUTE_SHADER_STORAGE_READ:
        case ResourceState::COMPUTE_SHADER_STORAGE_WRITE:
        case ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE:
        case ResourceState::SHADER_STORAGE_READ:
        case ResourceState::SHADER_STORAGE_READ_WRITE:
            return BufferUsage::STORAGE;
        case ResourceState::TRANSFER_SOURCE:
            return BufferUsage::TRANSFER_SOURCE;
        case ResourceState::TRANSFER_DESTINATION:
            return BufferUsage::TRANSFER_DESTINATION;
        case ResourceState::ACCELERATION_STRUCTURE_BUILD_INPUT:
            return BufferUsage::ACCELERATION_STRUCTURE_BUILD_INPUT | BufferUsage::SHADER_DEVICE_ADDRESS;
        case ResourceState::ACCELERATION_STRUCTURE_WRITE:
        case ResourceState::ACCELERATION_STRUCTURE_READ:
            return BufferUsage::ACCELERATION_STRUCTURE_STORAGE;
        default:
            return BufferUsage::NONE;
    }
}

/// Whether @p state is an attachment state (declared through the attachment functions only).
constexpr auto
is_attachment_state(ResourceState state) noexcept -> bool
{
    return state == ResourceState::COLOR_ATTACHMENT_READ || state == ResourceState::COLOR_ATTACHMENT_WRITE ||
           state == ResourceState::COLOR_ATTACHMENT_READ_WRITE || state == ResourceState::DEPTH_STENCIL_ATTACHMENT_READ ||
           state == ResourceState::DEPTH_STENCIL_ATTACHMENT_WRITE;
}

/// Whether @p state is a host access.
constexpr auto
is_host_state(ResourceState state) noexcept -> bool
{
    return state == ResourceState::HOST_READ || state == ResourceState::HOST_WRITE;
}

/// Whether @p state is an acceleration structure's own state.
constexpr auto
is_acceleration_structure_state(ResourceState state) noexcept -> bool
{
    return state == ResourceState::ACCELERATION_STRUCTURE_READ || state == ResourceState::ACCELERATION_STRUCTURE_WRITE;
}

/// Mip levels a texture of @p extent can have.
constexpr auto
maximum_mip_levels(Extent extent) noexcept -> std::uint32_t
{
    const std::uint32_t largest = std::max({extent.width, extent.height, extent.depth, 1U});
    return static_cast<std::uint32_t>(std::bit_width(largest));
}

/// The extent of mip level @p level of @p extent.
constexpr auto
mip_extent(Extent extent,
           std::uint32_t level) noexcept -> Extent
{
    return {.width = std::max(1U, extent.width >> level), .height = std::max(1U, extent.height >> level),
            .depth = std::max(1U, extent.depth >> level)};
}

// ------------------------------------------------------------------------------------------------- topology key

/// FNV-1a 64 over the fields given one at a time (structs are hashed field by field: padding holds garbage).
class KeyHasher
{
public:
    template<class Value>
        requires std::is_trivially_copyable_v<Value>
    void value(const Value& value) noexcept
    {
        const auto* bytes = reinterpret_cast<const unsigned char*>(&value);
        for (std::size_t index = 0; index < sizeof(Value); ++index)
        {
            m_hash = (m_hash ^ bytes[index]) * 1099511628211ULL;
        }
    }

    void text(std::string_view text) noexcept
    {
        value(text.size());
        for (const char character : text)
        {
            m_hash = (m_hash ^ static_cast<unsigned char>(character)) * 1099511628211ULL;
        }
    }

    void extent(Extent extent) noexcept
    {
        value(extent.width);
        value(extent.height);
        value(extent.depth);
    }

    [[nodiscard]] auto hash() const noexcept -> std::uint64_t
    {
        return m_hash;
    }

private:
    std::uint64_t m_hash{14695981039346656037ULL};
};

/// A resolved description of a texture (its relative size applied).
auto
resolved_texture(const RenderGraphState& state,
                 const ResourceDeclaration& resource) -> GraphTextureDescription
{
    GraphTextureDescription description = resource.texture;
    description.size = TextureSize::absolute(description.size.resolve(state.description.reference_extent));
    return description;
}

// ------------------------------------------------------------------------------------------------- the compiler

/// An edge between declared passes.
struct Edge
{
    std::uint32_t from{0};
    std::uint32_t to{0};
    bool data{false};

    constexpr auto operator<=>(const Edge& other) const noexcept
    {
        return std::tie(from, to) <=> std::tie(other.from, other.to);
    }

    constexpr bool operator==(const Edge& other) const noexcept
    {
        return from == other.from && to == other.to;
    }
};

/// A write in a piece's history: the version it made, its pass and its access.
struct PieceWrite
{
    std::uint32_t version{0};
    std::uint32_t pass{0};
    std::uint32_t access{0};
};

/// How a resource is split into pieces.
struct PieceLayout
{
    std::uint32_t count{1};                    // pieces
    std::uint32_t mip_levels{1};               // textures
    std::uint32_t array_layers{1};             // textures
    std::vector<std::uint64_t> boundaries{};   // buffers: segment k is [boundaries[k], boundaries[k + 1])
};

/// A barrier found by the simulation, on one piece.
struct BarrierRecord
{
    std::uint32_t position{0};   // the pass (or NO_INDEX for the frame-end batch)
    std::uint32_t placement{0};  // 0 before the pass, 1 after it, 2 at the end of the frame-end batch
    std::uint32_t resource{0};
    BarrierRole role{BarrierRole::TRANSITION};
    PipelineStage source_stages{PipelineStage::NONE};
    MemoryAccess source_access{MemoryAccess::NONE};
    ImageLayout old_layout{ImageLayout::UNDEFINED};
    PipelineStage destination_stages{PipelineStage::NONE};
    MemoryAccess destination_access{MemoryAccess::NONE};
    ImageLayout new_layout{ImageLayout::UNDEFINED};
    std::uint8_t source_queue{0xFF};       // queue index, 0xFF when no ownership transfer
    std::uint8_t destination_queue{0xFF};
    std::uint32_t producer{NO_INDEX};       // the single pass on the same queue whose accesses are the source (split barriers)
    std::uint32_t piece{0};

    [[nodiscard]] auto key() const noexcept
    {
        return std::tie(placement, position, resource, role, source_stages, source_access, old_layout, destination_stages,
                        destination_access, new_layout, source_queue, destination_queue, producer);
    }
};

/// A piece's synchronization state during the simulation.
struct PieceState
{
    ImageLayout layout{ImageLayout::UNDEFINED};
    std::uint32_t owner{NO_INDEX};                     // queue index owning it (EXCLUSIVE resources), NO_INDEX before its first use
    std::uint32_t owner_last_position{NO_INDEX};       // the last access on the owner queue
    bool write{false};                                 // a write (or a layout transition) later accesses must wait for
    std::uint32_t write_queue{0};
    std::uint32_t write_position{0};
    PipelineStage write_stages{PipelineStage::NONE};
    MemoryAccess write_access{MemoryAccess::NONE};
    std::array<PipelineStage, GPU_QUEUES> visible_stages{};   // stages of each queue the write is visible to
    std::array<MemoryAccess, GPU_QUEUES> visible_access{};
    std::array<PipelineStage, GPU_QUEUES> read_stages{};      // reads since the write (or the last barrier ordering them)
    std::array<std::uint32_t, GPU_QUEUES> read_position{NO_INDEX, NO_INDEX, NO_INDEX};
    std::array<std::uint32_t, GPU_QUEUES> read_count{};
    bool used{false};                                  // a GPU pass used it this frame
    std::uint32_t last_queue{0};
    std::uint32_t last_position{NO_INDEX};
    PipelineStage last_stages{PipelineStage::NONE};
    MemoryAccess last_access{MemoryAccess::NONE};
};

/// The producer of a barrier: the single position its source accesses come from, or NO_INDEX.
struct Producer
{
    std::uint32_t position{NO_INDEX};
    std::uint32_t count{0};

    void add(std::uint32_t added) noexcept
    {
        if (added == BEFORE_FRAME || added == NO_INDEX)
        {
            count = 2;
            return;
        }
        if (count == 0)
        {
            position = added;
            count = 1;
        }
        else if (position != added)
        {
            count = 2;
        }
    }

    [[nodiscard]] auto single() const noexcept -> std::uint32_t
    {
        return count == 1 ? position : NO_INDEX;
    }
};

/// A set of positions, a bit each.
class PositionSet
{
public:
    PositionSet() = default;

    explicit PositionSet(std::size_t size)
        : m_words((size + 63) / 64, 0)
    {
    }

    void insert(std::uint32_t position) noexcept
    {
        m_words[position / 64] |= 1ULL << (position % 64);
    }

    void unite(const PositionSet& other) noexcept
    {
        for (std::size_t word = 0; word < m_words.size(); ++word)
        {
            m_words[word] |= other.m_words[word];
        }
    }

    void intersect(const PositionSet& other) noexcept
    {
        for (std::size_t word = 0; word < m_words.size(); ++word)
        {
            m_words[word] &= other.m_words[word];
        }
    }

    [[nodiscard]] auto subset_of(const PositionSet& other) const noexcept -> bool
    {
        for (std::size_t word = 0; word < m_words.size(); ++word)
        {
            if ((m_words[word] & ~other.m_words[word]) != 0)
            {
                return false;
            }
        }
        return true;
    }

    void fill() noexcept
    {
        std::ranges::fill(m_words, ~0ULL);
    }

private:
    std::vector<std::uint64_t> m_words{};
};

class Compiler
{
public:
    explicit Compiler(RenderGraphState& state)
        : m_state{state}
        , m_plan{}
    {
    }

    void run();

private:
    // Steps.
    void validate();
    void validate_resource(std::uint32_t index);
    void validate_access(std::uint32_t index);
    void validate_pass(std::uint32_t pass);
    void build_pieces();
    void analyze();
    void check_cycles();
    void assign_queues();
    void cull();
    void bridge_culled();
    void order();
    void choose_sharing();
    void derive_usages();
    void place();
    void simulate();
    void simulate_piece(std::uint32_t resource, std::uint32_t piece, std::span<const std::uint32_t> uses);
    void finish_piece(std::uint32_t resource, std::uint32_t piece, const PieceState& state);
    void semaphores_and_edges();
    void form_batches();
    void assemble();

    // Helpers.
    void throw_if_problems(std::string_view suggestion);
    void issue(RenderGraphProblem problem, std::uint32_t pass, std::uint32_t resource, std::string message);
    [[nodiscard]] auto resource_name(std::uint32_t resource) const -> std::string;
    [[nodiscard]] auto pass_name(std::uint32_t pass) const -> std::string_view;
    [[nodiscard]] auto texture_range(const AccessDeclaration& access) const -> TextureRange;
    [[nodiscard]] auto buffer_end(const AccessDeclaration& access) const -> std::uint64_t;
    [[nodiscard]] auto covers_piece(const AccessDeclaration& access, std::uint32_t piece) const -> bool;
    template<class Function>
    void for_each_piece(const AccessDeclaration& access, Function&& function) const;
    [[nodiscard]] auto family(std::uint32_t queue) const noexcept -> std::uint32_t;
    [[nodiscard]] auto effective_queue(PassQueue queue) const noexcept -> PassQueue;
    [[nodiscard]] auto initial_piece(std::uint32_t resource, std::uint32_t piece) const -> PieceState;
    void add_sync_edge(std::uint32_t from, std::uint32_t to);
    void add_barrier(const BarrierRecord& record);

private:
    RenderGraphState& m_state;
    CompiledGraph m_plan;
    std::vector<GraphIssue> m_issues{};

    std::vector<PieceLayout> m_pieces{};                    // by resource
    std::vector<Edge> m_edges{};                            // between declared passes
    std::vector<PassQueue> m_queue_of{};                    // by declared pass
    std::vector<bool> m_alive{};                            // by declared pass
    std::vector<std::uint32_t> m_order{};                   // declared pass by position
    std::vector<std::uint32_t> m_position{};                // position by declared pass (NO_INDEX when culled)
    std::vector<std::pair<std::uint32_t, std::uint32_t>> m_sync_edges{}; // between positions
    std::vector<SharingMode> m_sharing{};                   // by resource
    std::vector<ImageUsage> m_image_usage{};                // by resource
    std::vector<BufferUsage> m_buffer_usage{};              // by resource
    std::vector<std::vector<std::uint32_t>> m_uses{};       // alive accesses by resource, in plan order
    std::vector<BarrierRecord> m_barriers{};                // found by the simulation
    std::vector<bool> m_store{};                            // by access: a later access reads what the attachment rendered
    std::vector<bool> m_previous_frame{};                   // by position: waits for the previous frame (history on another queue)
    std::vector<std::uint32_t> m_first_use{};               // by resource: first GPU position (NO_INDEX: none)
    std::vector<std::uint32_t> m_last_use{};                // by resource: last GPU position
    std::vector<bool> m_end_barrier{};                      // by resource: it has barriers in the frame-end batch
    std::vector<std::array<std::uint32_t, GPU_QUEUES>> m_first_on_queue{}; // by resource
    std::vector<std::array<std::uint32_t, GPU_QUEUES>> m_last_on_queue{};  // by resource
    std::vector<std::uint32_t> m_batch_of{};                // by position (PlannedPass::NO_BATCH for host passes)
    std::uint32_t m_frame_end_batch{0};
    bool m_events{false};

    /// How a used piece of a history texture ends (they are unified into one layout once all are known).
    struct HistoryEnd
    {
        std::uint32_t resource{0};
        std::uint32_t piece{0};
        ImageLayout layout{ImageLayout::UNDEFINED};
        MemoryAccess write_access{MemoryAccess::NONE};
    };
    std::vector<HistoryEnd> m_history_ends{};
};

void
Compiler::issue(RenderGraphProblem problem,
                std::uint32_t pass,
                std::uint32_t resource,
                std::string message)
{
    m_issues.push_back({.problem = problem,
                        .pass = std::string{pass == NO_INDEX ? std::string_view{} : pass_name(pass)},
                        .resource = resource == NO_INDEX ? std::string{} : resource_name(resource),
                        .message = std::move(message)});
}

auto
Compiler::resource_name(std::uint32_t resource) const -> std::string
{
    const ResourceDeclaration& declaration = m_state.resources[resource];
    if (!declaration.name.empty())
    {
        return std::string{declaration.name};
    }
    return std::format("{} {}", declaration.kind, resource);
}

auto
Compiler::pass_name(std::uint32_t pass) const -> std::string_view
{
    return m_state.passes[pass].name;
}

void
Compiler::throw_if_problems(std::string_view suggestion)
{
    if (m_issues.empty())
    {
        return;
    }
    throw RenderGraphError({.subsystem = RenderGraphSubsystem::COMPILATION,
                            .operation = "RenderGraph::compile",
                            .issues = std::move(m_issues),
                            .suggestion = std::string{suggestion}});
}

auto
Compiler::texture_range(const AccessDeclaration& access) const -> TextureRange
{
    const ResourceDeclaration& resource = m_state.resources[access.resource];
    return access.texture_range.resolved(resource.texture.mip_level_count, resource.texture.array_layer_count);
}

auto
Compiler::buffer_end(const AccessDeclaration& access) const -> std::uint64_t
{
    const std::uint64_t size = m_state.resources[access.resource].buffer.size;
    if (access.buffer_range.size == WHOLE_SIZE)
    {
        return size;
    }
    return access.buffer_range.offset + access.buffer_range.size;
}

auto
Compiler::family(std::uint32_t queue) const noexcept -> std::uint32_t
{
    return m_state.queues[queue].family;
}

auto
Compiler::effective_queue(PassQueue queue) const noexcept -> PassQueue
{
    if (queue == PassQueue::HOST || !m_state.queues[queue_index(queue)].available)
    {
        return PassQueue::GRAPHICS;
    }
    return queue;
}

template<class Function>
void
Compiler::for_each_piece(const AccessDeclaration& access,
                         Function&& function) const
{
    const PieceLayout& layout = m_pieces[access.resource];
    if (access.kind == GraphResourceKind::TEXTURE)
    {
        // Ranges past the resource were reported by the validation; the analysis goes on with what exists.
        const TextureRange range = texture_range(access);
        const std::uint32_t level_end = std::min(range.base_mip_level + range.mip_level_count, layout.mip_levels);
        const std::uint32_t layer_end = std::min(range.base_array_layer + range.array_layer_count, layout.array_layers);
        for (std::uint32_t level = range.base_mip_level; level < level_end; ++level)
        {
            for (std::uint32_t layer = range.base_array_layer; layer < layer_end; ++layer)
            {
                function(level * layout.array_layers + layer);
            }
        }
    }
    else if (access.kind == GraphResourceKind::BUFFER)
    {
        const std::uint64_t begin = access.buffer_range.offset;
        const std::uint64_t end = buffer_end(access);
        const auto first = std::ranges::lower_bound(layout.boundaries, begin);
        for (auto boundary = first; boundary + 1 < layout.boundaries.end() && *boundary < end; ++boundary)
        {
            function(static_cast<std::uint32_t>(boundary - layout.boundaries.begin()));
        }
    }
    else
    {
        function(0U);
    }
}

auto
Compiler::covers_piece(const AccessDeclaration& access,
                       std::uint32_t piece) const -> bool
{
    const PieceLayout& layout = m_pieces[access.resource];
    if (access.kind == GraphResourceKind::TEXTURE)
    {
        const TextureRange range = texture_range(access);
        const std::uint32_t level = piece / layout.array_layers;
        const std::uint32_t layer = piece % layout.array_layers;
        return level >= range.base_mip_level && level < range.base_mip_level + range.mip_level_count &&
               layer >= range.base_array_layer && layer < range.base_array_layer + range.array_layer_count;
    }
    if (access.kind == GraphResourceKind::BUFFER)
    {
        return layout.boundaries[piece] >= access.buffer_range.offset && layout.boundaries[piece + 1] <= buffer_end(access);
    }
    return true;
}

// ------------------------------------------------------------------------------------------------- 1. validation

void
Compiler::validate_resource(std::uint32_t index)
{
    const ResourceDeclaration& resource = m_state.resources[index];
    const std::string name = resource_name(index);
    if (resource.kind == GraphResourceKind::TEXTURE)
    {
        if (resource.lifetime == ResourceLifetime::IMPORTED)
        {
            const ImportedTexture& imported = resource.imported_texture;
            if (!imported.image.is_valid())
            {
                issue(RenderGraphProblem::INVALID_HANDLE, NO_INDEX, index, std::format("imported texture '{}' has no image", name));
            }
            if (imported.initial_state == ResourceState::PRESENT && imported.final_state == ResourceState::UNDEFINED)
            {
                // Fine: a swapchain image left presentable by the previous frame.
            }
        }
        const GraphTextureDescription description = resolved_texture(m_state, resource);
        const Extent extent = description.size.extent;
        std::string problem;
        if (description.format == Format::UNDEFINED)
        {
            problem = "its format is UNDEFINED";
        }
        else if (extent.width == 0 || extent.height == 0 || extent.depth == 0)
        {
            problem = std::format("its extent is {}x{}x{}", extent.width, extent.height, extent.depth);
        }
        else if (description.mip_level_count == 0 || description.mip_level_count > maximum_mip_levels(extent))
        {
            problem = std::format("it has {} mip levels (1 to {} for {}x{}x{})", description.mip_level_count, maximum_mip_levels(extent),
                                  extent.width, extent.height, extent.depth);
        }
        else if (description.array_layer_count == 0)
        {
            problem = "it has no array layer";
        }
        else if (description.dimension == ImageDimension::THREE_DIMENSIONAL && description.array_layer_count != 1)
        {
            problem = "a 3D texture has one array layer";
        }
        else if (description.samples != SampleCount::ONE && description.mip_level_count != 1)
        {
            problem = "a multisampled texture has one mip level";
        }
        if (!problem.empty())
        {
            issue(RenderGraphProblem::INVALID_DESCRIPTION, NO_INDEX, index, std::format("texture '{}' cannot be made: {}", name, problem));
        }
    }
    else if (resource.kind == GraphResourceKind::BUFFER)
    {
        if (resource.lifetime == ResourceLifetime::IMPORTED && !resource.imported_buffer.buffer.is_valid())
        {
            issue(RenderGraphProblem::INVALID_HANDLE, NO_INDEX, index, std::format("imported buffer '{}' has no buffer", name));
        }
        if (resource.buffer.size == 0)
        {
            issue(RenderGraphProblem::INVALID_DESCRIPTION, NO_INDEX, index, std::format("buffer '{}' has a size of 0", name));
        }
    }
    else
    {
        if (resource.lifetime == ResourceLifetime::IMPORTED && !resource.imported_acceleration_structure.acceleration_structure.is_valid())
        {
            issue(RenderGraphProblem::INVALID_HANDLE, NO_INDEX, index,
                  std::format("imported acceleration structure '{}' has no acceleration structure", name));
        }
        if (resource.lifetime == ResourceLifetime::TRANSIENT && resource.acceleration_structure.size == 0)
        {
            issue(RenderGraphProblem::INVALID_DESCRIPTION, NO_INDEX, index,
                  std::format("acceleration structure '{}' has a size of 0", name));
        }
    }

    // A history resource's current version must be written in the frame that declares it.
    if (resource.lifetime == ResourceLifetime::HISTORY_CURRENT)
    {
        const bool written = std::ranges::any_of(m_state.accesses, [index](const AccessDeclaration& access)
                                                 { return access.resource == index && access.mode != AccessMode::READ; });
        if (!written)
        {
            issue(RenderGraphProblem::HISTORY_NOT_WRITTEN, NO_INDEX, index,
                  std::format("no pass writes the current version of history resource '{}' (the next frame would read garbage)",
                              name));
        }
    }
}

void
Compiler::validate_access(std::uint32_t index)
{
    const AccessDeclaration& access = m_state.accesses[index];
    if (access.resource >= m_state.resources.size() || m_state.resources[access.resource].kind != access.kind)
    {
        return; // reported when declared
    }
    const ResourceDeclaration& resource = m_state.resources[access.resource];
    const PassDeclaration& pass = m_state.passes[access.pass];
    const std::string name = resource_name(access.resource);
    const ResourceStateSynchronization& synchronization = resource_state_synchronization(access.state);

    // The range must name subresources (bytes) the resource has.
    if (access.kind == GraphResourceKind::TEXTURE)
    {
        const TextureRange range = texture_range(access);
        const std::uint32_t levels = resource.texture.mip_level_count;
        const std::uint32_t layers = resource.texture.array_layer_count;
        if (range.mip_level_count == 0 || range.array_layer_count == 0 || range.base_mip_level + range.mip_level_count > levels ||
            range.base_array_layer + range.array_layer_count > layers)
        {
            issue(RenderGraphProblem::INVALID_SUBRESOURCE, access.pass, access.resource,
                  std::format("pass '{}' names mip levels {}+{} and layers {}+{} of '{}', which has {} mip levels and {} layers",
                              pass.name, access.texture_range.base_mip_level, range.mip_level_count,
                              access.texture_range.base_array_layer, range.array_layer_count, name, levels, layers));
        }
    }
    else if (access.kind == GraphResourceKind::BUFFER)
    {
        const std::uint64_t size = resource.buffer.size;
        const std::uint64_t end = buffer_end(access);
        if (access.buffer_range.offset >= size || end > size || end <= access.buffer_range.offset)
        {
            issue(RenderGraphProblem::INVALID_SUBRESOURCE, access.pass, access.resource,
                  std::format("pass '{}' names bytes [{}, {}) of '{}', which has {} bytes", pass.name, access.buffer_range.offset, end,
                              name, size));
        }
    }

    // The state must apply to the resource and match the access mode.
    const bool texture = access.kind == GraphResourceKind::TEXTURE;
    const ResourceCategory needed = texture ? ResourceCategory::IMAGE : ResourceCategory::BUFFER;
    std::string state_problem;
    if (access.state == ResourceState::UNDEFINED || access.state == ResourceState::PRESENT)
    {
        state_problem = std::format("{} is not a state a pass accesses in (it is an initial or final state)", access.state);
    }
    else if (!has_any(synchronization.categories, needed))
    {
        state_problem = std::format("{} does not apply to a {}", access.state, access.kind);
    }
    else if (access.kind == GraphResourceKind::ACCELERATION_STRUCTURE && !is_acceleration_structure_state(access.state))
    {
        state_problem = std::format("an acceleration structure is accessed in ACCELERATION_STRUCTURE_READ or "
                                    "ACCELERATION_STRUCTURE_WRITE, not {}",
                                    access.state);
    }
    else if (texture && is_host_state(access.state))
    {
        state_problem = "the CPU accesses buffers only";
    }
    else if (access.mode == AccessMode::READ && synchronization.writes)
    {
        state_problem = std::format("{} writes, but the access is a read (use write() or read_write())", access.state);
    }
    else if (access.mode != AccessMode::READ && !synchronization.writes)
    {
        state_problem = std::format("{} only reads, but the access is a write (use read())", access.state);
    }
    else if (access.attachment == AttachmentRole::NONE && is_attachment_state(access.state))
    {
        state_problem = std::format("{} is declared with color_attachment(), depth_attachment() or resolve_attachment()", access.state);
    }
    else if (pass.kind == PassKind::HOST && !is_host_state(access.state))
    {
        state_problem = std::format("a host pass accesses buffers in HOST_READ or HOST_WRITE, not {}", access.state);
    }
    else if (pass.kind != PassKind::HOST && is_host_state(access.state))
    {
        state_problem = std::format("{} is for host passes (a GPU pass leaving a buffer for the CPU imports it with final_state "
                                    "HOST_READ)",
                                    access.state);
    }
    if (!state_problem.empty())
    {
        issue(RenderGraphProblem::INVALID_STATE, access.pass, access.resource,
              std::format("pass '{}' accesses '{}' in {}: {}", pass.name, name, access.state, state_problem));
    }

    // Host passes reach host-visible memory only.
    if (pass.kind == PassKind::HOST && access.kind == GraphResourceKind::BUFFER && resource.lifetime != ResourceLifetime::IMPORTED &&
        resource.buffer.location == MemoryLocation::DEVICE_LOCAL)
    {
        issue(RenderGraphProblem::INVALID_DESCRIPTION, access.pass, access.resource,
              std::format("host pass '{}' accesses '{}', whose memory is DEVICE_LOCAL (the CPU cannot reach it: create it HOST_UPLOAD, "
                          "HOST_READBACK or DEVICE_LOCAL_HOST_VISIBLE)",
                          pass.name, name));
    }

    // Attachments: raster passes, formats that fit, one mip level.
    if (access.attachment != AttachmentRole::NONE)
    {
        if (pass.kind != PassKind::RASTER)
        {
            issue(RenderGraphProblem::INVALID_STATE, access.pass, access.resource,
                  std::format("pass '{}' is a {} pass, but declares '{}' as an attachment (only raster passes render)", pass.name,
                              pass.kind, name));
        }
        const Format format = resource.texture.format;
        if ((access.attachment == AttachmentRole::COLOR || access.attachment == AttachmentRole::RESOLVE) && !is_color_format(format))
        {
            issue(RenderGraphProblem::FORMAT_MISMATCH, access.pass, access.resource,
                  std::format("pass '{}' uses '{}' ({}) as a color attachment", pass.name, name, format));
        }
        if (access.attachment == AttachmentRole::DEPTH_STENCIL && !is_depth_stencil_format(format))
        {
            issue(RenderGraphProblem::FORMAT_MISMATCH, access.pass, access.resource,
                  std::format("pass '{}' uses '{}' ({}) as the depth/stencil attachment", pass.name, name, format));
        }
        if (texture_range(access).mip_level_count != 1)
        {
            issue(RenderGraphProblem::INVALID_SUBRESOURCE, access.pass, access.resource,
                  std::format("pass '{}' renders into {} mip levels of '{}' (an attachment is one mip level)", pass.name,
                              texture_range(access).mip_level_count, name));
        }
    }
}

void
Compiler::validate_pass(std::uint32_t index)
{
    const PassDeclaration& pass = m_state.passes[index];
    if (!pass.finished)
    {
        issue(RenderGraphProblem::INVALID_DESCRIPTION, index, NO_INDEX,
              std::format("pass '{}' was not finished (its setup threw, or it was added during another pass's setup)", pass.name));
        return;
    }
    const std::span<const AccessDeclaration> accesses = std::span{m_state.accesses}.subspan(pass.first_access, pass.access_count);

    // Accesses of one pass to the same subresources must agree: no write next to another access, one layout for reads.
    for (std::size_t first = 0; first < accesses.size(); ++first)
    {
        for (std::size_t second = first + 1; second < accesses.size(); ++second)
        {
            const AccessDeclaration& a = accesses[first];
            const AccessDeclaration& b = accesses[second];
            if (a.resource != b.resource || a.kind != b.kind || a.resource >= m_state.resources.size())
            {
                continue;
            }
            bool overlap = true;
            if (a.kind == GraphResourceKind::TEXTURE)
            {
                overlap = texture_range(a).overlaps(texture_range(b));
            }
            else if (a.kind == GraphResourceKind::BUFFER)
            {
                overlap = a.buffer_range.offset < buffer_end(b) && b.buffer_range.offset < buffer_end(a);
            }
            if (!overlap)
            {
                continue;
            }
            const bool writes = a.mode != AccessMode::READ || b.mode != AccessMode::READ;
            const bool layouts = a.kind == GraphResourceKind::TEXTURE && resource_state_synchronization(a.state).layout !=
                                                                             resource_state_synchronization(b.state).layout;
            if (writes || layouts)
            {
                issue(RenderGraphProblem::CONFLICTING_ACCESS, index, a.resource,
                      std::format("pass '{}' accesses the same subresources of '{}' twice ({} and {}){}", pass.name, resource_name(a.resource),
                                  a.state, b.state,
                                  writes ? ": a pass writes a subresource through one access only"
                                         : ": reads of one pass share a layout"));
            }
        }
    }

    // Raster passes: at least one attachment, color locations 0..n-1, one extent, one sample count, resolves of multisampled
    // colors.
    if (pass.kind != PassKind::RASTER)
    {
        return;
    }
    std::uint32_t colors = 0;
    std::uint32_t location_mask = 0;
    std::optional<Extent> area{};
    std::optional<std::uint32_t> layers{};
    std::optional<SampleCount> samples{};
    std::array<SampleCount, 32> color_samples{};
    std::array<Format, 32> color_formats{};
    for (const AccessDeclaration& access : accesses)
    {
        if (access.attachment == AttachmentRole::NONE || access.resource >= m_state.resources.size())
        {
            continue;
        }
        const ResourceDeclaration& resource = m_state.resources[access.resource];
        const TextureRange range = texture_range(access);
        const Extent extent = mip_extent(resolved_texture(m_state, resource).size.extent, range.base_mip_level);
        if (access.attachment == AttachmentRole::RESOLVE)
        {
            continue;
        }
        if (access.attachment == AttachmentRole::COLOR)
        {
            if (access.location >= 32 || (location_mask & (1U << access.location)) != 0)
            {
                issue(RenderGraphProblem::INVALID_DESCRIPTION, index, access.resource,
                      std::format("pass '{}' declares color attachment {} twice (or past 31)", pass.name, access.location));
                continue;
            }
            location_mask |= 1U << access.location;
            color_samples[access.location] = resource.texture.samples;
            color_formats[access.location] = resource.texture.format;
            ++colors;
        }
        if (area && (area->width != extent.width || area->height != extent.height))
        {
            issue(RenderGraphProblem::INVALID_DESCRIPTION, index, access.resource,
                  std::format("pass '{}' renders into '{}' ({}x{}) and attachments of {}x{} (attachments share one extent)", pass.name,
                              resource_name(access.resource), extent.width, extent.height, area->width, area->height));
        }
        if (layers && *layers != range.array_layer_count)
        {
            issue(RenderGraphProblem::INVALID_DESCRIPTION, index, access.resource,
                  std::format("pass '{}' renders {} layers of '{}' and {} layers of other attachments", pass.name, range.array_layer_count,
                              resource_name(access.resource), *layers));
        }
        if (samples && *samples != resource.texture.samples)
        {
            issue(RenderGraphProblem::INVALID_DESCRIPTION, index, access.resource,
                  std::format("pass '{}' mixes attachments of {} and {} samples", pass.name, *samples, resource.texture.samples));
        }
        area = extent;
        layers = range.array_layer_count;
        samples = resource.texture.samples;
    }
    if (!area)
    {
        issue(RenderGraphProblem::MISSING_ATTACHMENT, index, NO_INDEX,
              std::format("raster pass '{}' declares no color or depth attachment", pass.name));
    }
    if (location_mask != 0 && location_mask != (1U << colors) - 1U)
    {
        issue(RenderGraphProblem::MISSING_ATTACHMENT, index, NO_INDEX,
              std::format("raster pass '{}' leaves gaps between its color attachments (locations are 0 to n-1)", pass.name));
    }
    for (const AccessDeclaration& access : accesses)
    {
        if (access.attachment != AttachmentRole::RESOLVE || access.resource >= m_state.resources.size())
        {
            continue;
        }
        const ResourceDeclaration& resource = m_state.resources[access.resource];
        if (access.location >= 32 || (location_mask & (1U << access.location)) == 0)
        {
            issue(RenderGraphProblem::MISSING_ATTACHMENT, index, access.resource,
                  std::format("pass '{}' resolves color attachment {} into '{}', but declares no such color attachment", pass.name,
                              access.location, resource_name(access.resource)));
        }
        else if (color_samples[access.location] == SampleCount::ONE || resource.texture.samples != SampleCount::ONE)
        {
            issue(RenderGraphProblem::FORMAT_MISMATCH, index, access.resource,
                  std::format("pass '{}' resolves color attachment {} into '{}': a resolve goes from a multisampled attachment into a "
                              "single-sampled texture",
                              pass.name, access.location, resource_name(access.resource)));
        }
        else if (color_formats[access.location] != resource.texture.format)
        {
            issue(RenderGraphProblem::FORMAT_MISMATCH, index, access.resource,
                  std::format("pass '{}' resolves color attachment {} ({}) into '{}' ({}): the formats must match", pass.name,
                              access.location, color_formats[access.location], resource_name(access.resource), resource.texture.format));
        }
    }
}

void
Compiler::validate()
{
    // Problems found while declaring come first.
    m_issues = m_state.issues;
    for (std::uint32_t index = 0; index < m_state.resources.size(); ++index)
    {
        validate_resource(index);
    }
    for (std::uint32_t index = 0; index < m_state.accesses.size(); ++index)
    {
        validate_access(index);
    }
    for (std::uint32_t index = 0; index < m_state.passes.size(); ++index)
    {
        validate_pass(index);
    }
    derive_usages();

    // Imported resources must allow every usage their accesses need.
    for (std::uint32_t index = 0; index < m_state.resources.size(); ++index)
    {
        const ResourceDeclaration& resource = m_state.resources[index];
        if (resource.lifetime != ResourceLifetime::IMPORTED)
        {
            continue;
        }
        if (resource.kind == GraphResourceKind::TEXTURE && !has_all(resource.imported_texture.usage, m_image_usage[index]))
        {
            issue(RenderGraphProblem::USAGE_MISMATCH, NO_INDEX, index,
                  std::format("imported texture '{}' was created with usage {}, but its accesses need {}", resource_name(index),
                              resource.imported_texture.usage, m_image_usage[index]));
        }
        if (resource.kind == GraphResourceKind::BUFFER && !has_all(resource.imported_buffer.usage, m_buffer_usage[index]))
        {
            issue(RenderGraphProblem::USAGE_MISMATCH, NO_INDEX, index,
                  std::format("imported buffer '{}' was created with usage {}, but its accesses need {}", resource_name(index),
                              resource.imported_buffer.usage, m_buffer_usage[index]));
        }
    }
}

void
Compiler::derive_usages()
{
    m_image_usage.assign(m_state.resources.size(), ImageUsage::NONE);
    m_buffer_usage.assign(m_state.resources.size(), BufferUsage::NONE);
    for (const AccessDeclaration& access : m_state.accesses)
    {
        if (access.resource >= m_state.resources.size() || m_state.resources[access.resource].kind != access.kind)
        {
            continue;
        }
        if (access.kind == GraphResourceKind::TEXTURE)
        {
            m_image_usage[access.resource] |= image_usage_of(access.state);
        }
        else
        {
            m_buffer_usage[access.resource] |= buffer_usage_of(access.state);
        }
    }
}

// ------------------------------------------------------------------------------------------------- 2. pieces

void
Compiler::build_pieces()
{
    m_pieces.assign(m_state.resources.size(), PieceLayout{});
    for (std::uint32_t index = 0; index < m_state.resources.size(); ++index)
    {
        const ResourceDeclaration& resource = m_state.resources[index];
        PieceLayout& layout = m_pieces[index];
        if (resource.kind == GraphResourceKind::TEXTURE)
        {
            layout.mip_levels = std::max(1U, resource.texture.mip_level_count);
            layout.array_layers = std::max(1U, resource.texture.array_layer_count);
            layout.count = layout.mip_levels * layout.array_layers;
        }
        else if (resource.kind == GraphResourceKind::BUFFER)
        {
            layout.boundaries.push_back(0);
            layout.boundaries.push_back(resource.buffer.size);
        }
    }

    // Buffers: the segments every access's range delimits.
    for (const AccessDeclaration& access : m_state.accesses)
    {
        if (access.kind != GraphResourceKind::BUFFER || access.resource >= m_state.resources.size() ||
            m_state.resources[access.resource].kind != GraphResourceKind::BUFFER)
        {
            continue;
        }
        PieceLayout& layout = m_pieces[access.resource];
        const std::uint64_t size = m_state.resources[access.resource].buffer.size;
        layout.boundaries.push_back(std::min(access.buffer_range.offset, size));
        layout.boundaries.push_back(std::min(buffer_end(access), size));
    }
    for (std::uint32_t index = 0; index < m_state.resources.size(); ++index)
    {
        PieceLayout& layout = m_pieces[index];
        if (m_state.resources[index].kind != GraphResourceKind::BUFFER)
        {
            continue;
        }
        std::ranges::sort(layout.boundaries);
        const auto [first, last] = std::ranges::unique(layout.boundaries);
        layout.boundaries.erase(first, last);
        layout.count = layout.boundaries.size() > 1 ? static_cast<std::uint32_t>(layout.boundaries.size() - 1) : 1;
        if (layout.boundaries.size() < 2)
        {
            layout.boundaries = {0, std::max<std::uint64_t>(1, m_state.resources[index].buffer.size)};
        }
    }
}

// ------------------------------------------------------------------------------------------------- 3. dependencies

void
Compiler::analyze()
{
    // Each piece's writes, in version order (writes are declared on the latest version, so in declaration order).
    std::vector<std::vector<std::vector<PieceWrite>>> writes(m_state.resources.size());
    for (std::uint32_t index = 0; index < m_state.resources.size(); ++index)
    {
        writes[index].resize(m_pieces[index].count);
    }
    for (std::uint32_t index = 0; index < m_state.accesses.size(); ++index)
    {
        const AccessDeclaration& access = m_state.accesses[index];
        if (access.mode == AccessMode::READ || access.resource >= m_state.resources.size() ||
            m_state.resources[access.resource].kind != access.kind)
        {
            continue;
        }
        for_each_piece(access, [&](std::uint32_t piece)
                       { writes[access.resource][piece].push_back({.version = access.version + 1, .pass = access.pass, .access = index}); });
    }

    // Reads: the write that made the version read (data), the next write (write after read).
    for (std::uint32_t index = 0; index < m_state.accesses.size(); ++index)
    {
        const AccessDeclaration& access = m_state.accesses[index];
        if (access.mode == AccessMode::WRITE || access.resource >= m_state.resources.size() ||
            m_state.resources[access.resource].kind != access.kind)
        {
            continue;
        }
        const ResourceDeclaration& resource = m_state.resources[access.resource];
        const ResourceLifetime lifetime = resource.lifetime;
        // An imported texture whose initial state is UNDEFINED has no contents to read (a swapchain image, for one).
        const bool undefined_import = lifetime == ResourceLifetime::IMPORTED && resource.kind == GraphResourceKind::TEXTURE &&
                                      resource.imported_texture.initial_state == ResourceState::UNDEFINED;
        bool unwritten = false;
        for_each_piece(access,
                       [&](std::uint32_t piece)
                       {
                           const std::vector<PieceWrite>& list = writes[access.resource][piece];
                           const auto next = std::ranges::upper_bound(list, access.version, {}, &PieceWrite::version);
                           if (next != list.begin())
                           {
                               const PieceWrite& producer = *(next - 1);
                               if (producer.pass != access.pass)
                               {
                                   m_edges.push_back({.from = producer.pass, .to = access.pass, .data = true});
                               }
                           }
                           else if (lifetime == ResourceLifetime::TRANSIENT || lifetime == ResourceLifetime::HISTORY_CURRENT || undefined_import)
                           {
                               unwritten = true;
                           }
                           if (next != list.end() && next->pass != access.pass)
                           {
                               m_edges.push_back({.from = access.pass, .to = next->pass, .data = false});
                           }
                       });
        if (unwritten)
        {
            issue(RenderGraphProblem::READ_BEFORE_WRITE, access.pass, access.resource,
                  std::format("pass '{}' reads '{}' (version {}){}, which no pass wrote this frame{}", pass_name(access.pass),
                              resource_name(access.resource), access.version,
                              access.attachment != AttachmentRole::NONE ? " as an attachment kept with Load::keep()" : "",
                              undefined_import ? " (it was imported with initial state UNDEFINED: its contents are undefined)" : ""));
        }
    }

    // Consecutive writes of a piece are ordered.
    for (const auto& resource : writes)
    {
        for (const std::vector<PieceWrite>& list : resource)
        {
            for (std::size_t index = 1; index < list.size(); ++index)
            {
                if (list[index - 1].pass != list[index].pass)
                {
                    m_edges.push_back({.from = list[index - 1].pass, .to = list[index].pass, .data = false});
                }
            }
        }
    }

    // Explicit orderings.
    for (std::uint32_t pass = 0; pass < m_state.passes.size(); ++pass)
    {
        const PassDeclaration& declaration = m_state.passes[pass];
        for (std::uint32_t index = 0; index < declaration.dependency_count; ++index)
        {
            m_edges.push_back({.from = m_state.dependencies[declaration.first_dependency + index], .to = pass, .data = false});
        }
    }

    // One edge per pair, data when any of its reasons is.
    std::ranges::sort(m_edges);
    std::vector<Edge> merged;
    merged.reserve(m_edges.size());
    for (const Edge& edge : m_edges)
    {
        if (!merged.empty() && merged.back() == edge)
        {
            merged.back().data = merged.back().data || edge.data;
        }
        else
        {
            merged.push_back(edge);
        }
    }
    m_edges = std::move(merged);
}

// ------------------------------------------------------------------------------------------------- 4. cycles and queues

void
Compiler::check_cycles()
{
    const std::size_t count = m_state.passes.size();
    std::vector<std::uint32_t> incoming(count, 0);
    std::vector<std::vector<std::uint32_t>> outgoing(count);
    for (const Edge& edge : m_edges)
    {
        ++incoming[edge.to];
        outgoing[edge.from].push_back(edge.to);
    }
    std::vector<std::uint32_t> ready;
    for (std::uint32_t pass = 0; pass < count; ++pass)
    {
        if (incoming[pass] == 0)
        {
            ready.push_back(pass);
        }
    }
    std::size_t done = 0;
    while (!ready.empty())
    {
        const std::uint32_t pass = ready.back();
        ready.pop_back();
        ++done;
        for (const std::uint32_t next : outgoing[pass])
        {
            if (--incoming[next] == 0)
            {
                ready.push_back(next);
            }
        }
    }
    if (done == count)
    {
        return;
    }

    // A cycle among the passes left: walk edges between them until a pass repeats.
    std::vector<std::uint32_t> path;
    std::vector<std::uint32_t> seen(count, NO_INDEX);
    std::uint32_t pass = 0;
    while (incoming[pass] == 0)
    {
        ++pass;
    }
    while (seen[pass] == NO_INDEX)
    {
        seen[pass] = static_cast<std::uint32_t>(path.size());
        path.push_back(pass);
        for (const std::uint32_t next : outgoing[pass])
        {
            if (incoming[next] != 0)
            {
                pass = next;
                break;
            }
        }
    }
    std::string cycle;
    for (std::size_t index = seen[pass]; index < path.size(); ++index)
    {
        cycle += std::format("'{}' -> ", pass_name(path[index]));
    }
    cycle += std::format("'{}'", pass_name(pass));
    issue(RenderGraphProblem::CYCLE, pass, NO_INDEX,
          std::format("the passes depend on each other in a cycle: {} (a pass reads a version another pass overwrote before it, or "
                      "depends_on() closes a loop)",
                      cycle));
}

void
Compiler::assign_queues()
{
    const RenderGraphOptions& options = m_state.description.options;
    const auto asynchronous = [this](AsyncQueuePolicy policy, PassQueue queue)
    {
        const QueueInformation& information = m_state.queues[queue_index(queue)];
        const QueueInformation& graphics = m_state.queues[queue_index(PassQueue::GRAPHICS)];
        switch (policy)
        {
            case AsyncQueuePolicy::ALWAYS:
                return information.available ? queue : PassQueue::GRAPHICS;
            case AsyncQueuePolicy::NEVER:
                return PassQueue::GRAPHICS;
            default:
                return information.available && information.family != graphics.family ? queue : PassQueue::GRAPHICS;
        }
    };
    m_queue_of.assign(m_state.passes.size(), PassQueue::GRAPHICS);
    for (std::uint32_t pass = 0; pass < m_state.passes.size(); ++pass)
    {
        switch (m_state.passes[pass].kind)
        {
            case PassKind::ASYNC_COMPUTE:
                m_queue_of[pass] = asynchronous(options.async_compute, PassQueue::COMPUTE);
                break;
            case PassKind::ASYNC_TRANSFER:
                m_queue_of[pass] = asynchronous(options.async_transfer, PassQueue::TRANSFER);
                break;
            case PassKind::HOST:
                m_queue_of[pass] = PassQueue::HOST;
                break;
            default:
                m_queue_of[pass] = PassQueue::GRAPHICS;
                break;
        }
    }

    // Each access's stages must run on its pass's queue.
    for (const AccessDeclaration& access : m_state.accesses)
    {
        const PassQueue queue = m_queue_of[access.pass];
        if (queue == PassQueue::GRAPHICS || queue == PassQueue::HOST)
        {
            continue;
        }
        const PipelineStage stages = resource_state_synchronization(access.state).stages;
        const PipelineStage allowed = queue == PassQueue::COMPUTE ? COMPUTE_QUEUE_STAGES : TRANSFER_QUEUE_STAGES;
        if (!is_empty(stages) && is_empty(stages & allowed))
        {
            issue(RenderGraphProblem::STAGE_MISMATCH, access.pass, access.resource,
                  std::format("pass '{}' runs on the {} queue, which cannot access '{}' in {} (stages {})", pass_name(access.pass), queue,
                              access.resource < m_state.resources.size() ? resource_name(access.resource) : std::string{}, access.state,
                              stages));
        }
    }

    // Host passes run while the frame is recorded, before any GPU work: nothing the GPU does in the frame comes before them.
    for (const Edge& edge : m_edges)
    {
        if (m_queue_of[edge.to] != PassQueue::HOST || m_queue_of[edge.from] == PassQueue::HOST)
        {
            continue;
        }
        if (edge.data)
        {
            issue(RenderGraphProblem::HOST_READ_OF_GPU_WRITE, edge.to, NO_INDEX,
                  std::format("host pass '{}' reads what GPU pass '{}' writes in the same frame (host passes run while the frame is "
                              "recorded: read GPU results a frame later, through a readback buffer imported with final_state HOST_READ)",
                              pass_name(edge.to), pass_name(edge.from)));
        }
        else
        {
            issue(RenderGraphProblem::CONFLICTING_ACCESS, edge.to, NO_INDEX,
                  std::format("host pass '{}' must come after GPU pass '{}', but host passes run while the frame is recorded, before "
                              "the GPU starts (give the host pass a resource of its own per frame)",
                              pass_name(edge.to), pass_name(edge.from)));
        }
    }
}

// ------------------------------------------------------------------------------------------------- 5. culling, 6. order

void
Compiler::cull()
{
    const std::size_t count = m_state.passes.size();
    m_alive.assign(count, !m_state.description.options.culling);
    if (!m_state.description.options.culling)
    {
        return;
    }

    // Sinks: side effects, host passes, and the last writers of each piece of imported and history resources.
    std::vector<std::uint32_t> work;
    const auto keep = [&](std::uint32_t pass)
    {
        if (!m_alive[pass])
        {
            m_alive[pass] = true;
            work.push_back(pass);
        }
    };
    for (std::uint32_t pass = 0; pass < count; ++pass)
    {
        if (m_state.passes[pass].side_effect || m_state.passes[pass].kind == PassKind::HOST)
        {
            keep(pass);
        }
    }
    std::vector<std::vector<std::uint32_t>> last_writer(m_state.resources.size());
    for (std::uint32_t index = 0; index < m_state.accesses.size(); ++index)
    {
        const AccessDeclaration& access = m_state.accesses[index];
        if (access.mode == AccessMode::READ || access.resource >= m_state.resources.size())
        {
            continue;
        }
        const ResourceLifetime lifetime = m_state.resources[access.resource].lifetime;
        if (lifetime != ResourceLifetime::IMPORTED && lifetime != ResourceLifetime::HISTORY_CURRENT)
        {
            continue;
        }
        std::vector<std::uint32_t>& writers = last_writer[access.resource];
        writers.resize(m_pieces[access.resource].count, NO_INDEX);
        for_each_piece(access, [&](std::uint32_t piece) { writers[piece] = access.pass; });
    }
    for (const std::vector<std::uint32_t>& writers : last_writer)
    {
        for (const std::uint32_t pass : writers)
        {
            if (pass != NO_INDEX)
            {
                keep(pass);
            }
        }
    }

    // Whatever a kept pass reads is kept.
    std::vector<std::vector<std::uint32_t>> producers(count);
    for (const Edge& edge : m_edges)
    {
        if (edge.data)
        {
            producers[edge.to].push_back(edge.from);
        }
    }
    while (!work.empty())
    {
        const std::uint32_t pass = work.back();
        work.pop_back();
        for (const std::uint32_t producer : producers[pass])
        {
            keep(producer);
        }
    }
}

void
Compiler::bridge_culled()
{
    // Order edges link neighbors only (a read and the next write, two consecutive writes): when the pass between two kept
    // passes is culled, the kept ones must still be ordered. Each path through culled passes becomes an order edge.
    const std::size_t count = m_state.passes.size();
    if (std::ranges::all_of(m_alive, [](bool alive) { return alive; }))
    {
        return;
    }
    std::vector<std::vector<std::uint32_t>> successors(count);
    for (const Edge& edge : m_edges)
    {
        successors[edge.from].push_back(edge.to);
    }
    std::vector<Edge> bridges;
    std::vector<std::uint32_t> visited(count, NO_INDEX);
    std::vector<std::uint32_t> work;
    for (std::uint32_t pass = 0; pass < count; ++pass)
    {
        if (!m_alive[pass])
        {
            continue;
        }
        // Walk through the culled successors only; the kept passes reached that way follow this one.
        work.clear();
        for (const std::uint32_t next : successors[pass])
        {
            if (!m_alive[next] && visited[next] != pass)
            {
                visited[next] = pass;
                work.push_back(next);
            }
        }
        while (!work.empty())
        {
            const std::uint32_t culled = work.back();
            work.pop_back();
            for (const std::uint32_t next : successors[culled])
            {
                if (visited[next] == pass)
                {
                    continue;
                }
                visited[next] = pass;
                if (m_alive[next])
                {
                    bridges.push_back({.from = pass, .to = next, .data = false});
                }
                else
                {
                    work.push_back(next);
                }
            }
        }
    }
    m_edges.insert(m_edges.end(), bridges.begin(), bridges.end());
}

void
Compiler::order()
{
    const std::size_t count = m_state.passes.size();
    const bool reordering = m_state.description.options.reordering;

    // Which passes feed another queue (they go first when reordering, so other queues start early).
    std::vector<bool> feeds(count, false);
    for (const Edge& edge : m_edges)
    {
        if (m_alive[edge.from] && m_alive[edge.to] && m_queue_of[edge.from] != m_queue_of[edge.to])
        {
            feeds[edge.from] = true;
        }
    }
    for (std::uint32_t pass = 0; pass < count; ++pass)
    {
        if (m_queue_of[pass] == PassQueue::COMPUTE || m_queue_of[pass] == PassQueue::TRANSFER)
        {
            feeds[pass] = true;
        }
    }

    // Kahn over the kept passes, smallest key first: host passes, then (reordering) passes feeding other queues, then
    // declaration order.
    std::vector<std::uint32_t> incoming(count, 0);
    std::vector<std::vector<std::uint32_t>> outgoing(count);
    for (const Edge& edge : m_edges)
    {
        if (m_alive[edge.from] && m_alive[edge.to])
        {
            ++incoming[edge.to];
            outgoing[edge.from].push_back(edge.to);
        }
    }
    using Key = std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>;
    std::priority_queue<Key, std::vector<Key>, std::greater<>> ready;
    const auto key = [&](std::uint32_t pass) -> Key
    {
        const std::uint32_t host = m_queue_of[pass] == PassQueue::HOST ? 0U : 1U;
        const std::uint32_t early = reordering && feeds[pass] ? 0U : 1U;
        return {host, early, pass};
    };
    for (std::uint32_t pass = 0; pass < count; ++pass)
    {
        if (m_alive[pass] && incoming[pass] == 0)
        {
            ready.push(key(pass));
        }
    }
    m_order.clear();
    m_position.assign(count, NO_INDEX);
    while (!ready.empty())
    {
        const std::uint32_t pass = std::get<2>(ready.top());
        ready.pop();
        m_position[pass] = static_cast<std::uint32_t>(m_order.size());
        m_order.push_back(pass);
        for (const std::uint32_t next : outgoing[pass])
        {
            if (--incoming[next] == 0)
            {
                ready.push(key(next));
            }
        }
    }
}

// ------------------------------------------------------------------------------------------------- 7. placement

void
Compiler::choose_sharing()
{
    // Families the graph's queues use.
    std::set<std::uint32_t> families;
    for (std::uint32_t queue = 0; queue < GPU_QUEUES; ++queue)
    {
        if (m_state.queues[queue].available)
        {
            families.insert(family(queue));
        }
    }

    m_sharing.assign(m_state.resources.size(), SharingMode::EXCLUSIVE);
    m_uses.assign(m_state.resources.size(), {});
    for (std::uint32_t position = 0; position < m_order.size(); ++position)
    {
        const PassDeclaration& pass = m_state.passes[m_order[position]];
        for (std::uint32_t index = pass.first_access; index < pass.first_access + pass.access_count; ++index)
        {
            const AccessDeclaration& access = m_state.accesses[index];
            m_uses[access.resource].push_back(index);
        }
    }
    for (std::uint32_t index = 0; index < m_state.resources.size(); ++index)
    {
        const ResourceDeclaration& resource = m_state.resources[index];
        std::set<std::uint32_t> used;
        for (const std::uint32_t access : m_uses[index])
        {
            const PassQueue queue = m_queue_of[m_state.accesses[access].pass];
            if (queue != PassQueue::HOST)
            {
                used.insert(family(static_cast<std::uint32_t>(queue_index(queue))));
            }
        }
        if (resource.lifetime == ResourceLifetime::IMPORTED)
        {
            m_sharing[index] = resource.kind == GraphResourceKind::TEXTURE  ? resource.imported_texture.sharing
                               : resource.kind == GraphResourceKind::BUFFER ? resource.imported_buffer.sharing
                                                                            : SharingMode::CONCURRENT;
        }
        else if (resource.lifetime == ResourceLifetime::HISTORY_PREVIOUS || resource.lifetime == ResourceLifetime::HISTORY_CURRENT)
        {
            // History crosses frames whose queues may differ: shared whenever the graph spans several families.
            m_sharing[index] = families.size() > 1 ? SharingMode::CONCURRENT : SharingMode::EXCLUSIVE;
        }
        else if (m_state.description.options.concurrent_sharing && used.size() > 1)
        {
            m_sharing[index] = SharingMode::CONCURRENT;
        }
        else if (resource.kind == GraphResourceKind::ACCELERATION_STRUCTURE)
        {
            m_sharing[index] = used.size() > 1 ? SharingMode::CONCURRENT : SharingMode::EXCLUSIVE;
        }
    }
}

void
Compiler::place()
{
    const std::size_t positions = m_order.size();
    m_plan.resources.resize(m_state.resources.size());

    // Placed resources: device-local transient textures and buffers used by a kept pass.
    std::vector<std::uint32_t> placed;
    for (std::uint32_t index = 0; index < m_state.resources.size(); ++index)
    {
        const ResourceDeclaration& resource = m_state.resources[index];
        PlannedResource& planned = m_plan.resources[index];
        if (resource.lifetime != ResourceLifetime::TRANSIENT || m_uses[index].empty())
        {
            continue;
        }
        if (resource.kind == GraphResourceKind::TEXTURE)
        {
            const GraphTextureDescription description = resolved_texture(m_state, resource);
            const MemoryRequirements requirements = m_state.device->memory_requirements(ImageDescription{
                .dimension = description.dimension,
                .format = description.format,
                .extent = description.size.extent,
                .mip_level_count = description.mip_level_count,
                .array_layer_count = description.array_layer_count,
                .samples = description.samples,
                .usage = m_image_usage[index],
                .tiling = ImageTiling::OPTIMAL,
                .options = description.options | ImageCreationOption::ALIASED,
                .location = MemoryLocation::DEVICE_LOCAL,
                .sharing = m_sharing[index],
                .placement = std::nullopt,
                .debug_name = description.debug_name,
            });
            planned.size = requirements.size;
            planned.alignment = std::max<std::uint64_t>(1, requirements.alignment);
            planned.memory_type_bits = requirements.memory_type_bits;
            placed.push_back(index);
        }
        else if (resource.kind == GraphResourceKind::BUFFER && resource.buffer.location == MemoryLocation::DEVICE_LOCAL)
        {
            const MemoryRequirements requirements = m_state.device->memory_requirements(BufferDescription{
                .size = resource.buffer.size,
                .usage = m_buffer_usage[index],
                .location = MemoryLocation::DEVICE_LOCAL,
                .sharing = m_sharing[index],
                .placement = std::nullopt,
                .sparse = false,
                .bindless = false,
                .debug_name = resource.buffer.debug_name,
            });
            planned.size = requirements.size;
            planned.alignment = std::max<std::uint64_t>(1, requirements.alignment);
            planned.memory_type_bits = requirements.memory_type_bits;
            placed.push_back(index);
        }
    }

    // Without aliasing (or past the limit), each transient gets a heap of its own.
    const bool aliasing = m_state.description.options.aliasing && positions <= MAXIMUM_ALIASING_PASSES;
    if (!aliasing)
    {
        for (const std::uint32_t index : placed)
        {
            PlannedResource& planned = m_plan.resources[index];
            planned.heap = static_cast<std::uint32_t>(m_plan.heaps.size());
            planned.offset = 0;
            m_plan.heaps.push_back({.kind = m_state.resources[index].kind,
                                    .memory_type_bits = planned.memory_type_bits,
                                    .size = planned.size,
                                    .alignment = planned.alignment});
        }
        return;
    }

    // Happens-before: a position's ancestors through dependency edges and the order of its queue.
    std::vector<std::vector<std::uint32_t>> predecessors(positions);
    for (const Edge& edge : m_edges)
    {
        if (m_position[edge.from] != NO_INDEX && m_position[edge.to] != NO_INDEX)
        {
            predecessors[m_position[edge.to]].push_back(m_position[edge.from]);
        }
    }
    std::array<std::uint32_t, GPU_QUEUES> previous{NO_INDEX, NO_INDEX, NO_INDEX};
    for (std::uint32_t position = 0; position < positions; ++position)
    {
        const PassQueue queue = m_queue_of[m_order[position]];
        if (queue == PassQueue::HOST)
        {
            continue;
        }
        if (previous[queue_index(queue)] != NO_INDEX)
        {
            predecessors[position].push_back(previous[queue_index(queue)]);
        }
        previous[queue_index(queue)] = position;
    }
    std::vector<PositionSet> ancestors(positions, PositionSet{positions});
    for (std::uint32_t position = 0; position < positions; ++position)
    {
        for (const std::uint32_t predecessor : predecessors[position])
        {
            ancestors[position].unite(ancestors[predecessor]);
            ancestors[position].insert(predecessor);
        }
    }

    // Per placed resource: its uses, and what happens before all of them.
    std::vector<PositionSet> uses(m_state.resources.size());
    std::vector<PositionSet> before_all(m_state.resources.size());
    for (const std::uint32_t index : placed)
    {
        uses[index] = PositionSet{positions};
        before_all[index] = PositionSet{positions};
        before_all[index].fill();
        for (const std::uint32_t access : m_uses[index])
        {
            const std::uint32_t position = m_position[m_state.accesses[access].pass];
            uses[index].insert(position);
            before_all[index].intersect(ancestors[position]);
        }
    }
    const auto before = [&](std::uint32_t first, std::uint32_t second) { return uses[first].subset_of(before_all[second]); };

    // First fit, largest first, one heap per kind and memory types.
    std::vector<std::uint32_t> sorted = placed;
    std::ranges::stable_sort(sorted, [this](std::uint32_t a, std::uint32_t b) { return m_plan.resources[a].size > m_plan.resources[b].size; });
    std::vector<std::vector<std::uint32_t>> members;
    for (const std::uint32_t index : sorted)
    {
        PlannedResource& planned = m_plan.resources[index];
        const GraphResourceKind kind = m_state.resources[index].kind;
        std::uint32_t heap = 0;
        for (; heap < m_plan.heaps.size(); ++heap)
        {
            if (m_plan.heaps[heap].kind == kind && m_plan.heaps[heap].memory_type_bits == planned.memory_type_bits)
            {
                break;
            }
        }
        if (heap == m_plan.heaps.size())
        {
            m_plan.heaps.push_back({.kind = kind, .memory_type_bits = planned.memory_type_bits, .size = 0, .alignment = 1});
            members.emplace_back();
        }

        // Candidate offsets: 0 and the aligned end of each member; the first where no member in use at the same time overlaps.
        std::vector<std::uint64_t> candidates{0};
        for (const std::uint32_t member : members[heap])
        {
            const PlannedResource& other = m_plan.resources[member];
            const std::uint64_t end = other.offset + other.size;
            candidates.push_back((end + planned.alignment - 1) / planned.alignment * planned.alignment);
        }
        std::ranges::sort(candidates);
        std::uint64_t chosen = candidates.back();
        for (const std::uint64_t candidate : candidates)
        {
            const bool fits = std::ranges::none_of(members[heap], [&](std::uint32_t member)
                                                   {
                                                       const PlannedResource& other = m_plan.resources[member];
                                                       const bool overlap =
                                                           candidate < other.offset + other.size && other.offset < candidate + planned.size;
                                                       return overlap && !before(member, index) && !before(index, member);
                                                   });
            if (fits)
            {
                chosen = candidate;
                break;
            }
        }
        planned.heap = heap;
        planned.offset = chosen;
        for (const std::uint32_t member : members[heap])
        {
            PlannedResource& other = m_plan.resources[member];
            if (chosen < other.offset + other.size && other.offset < chosen + planned.size)
            {
                if (before(member, index))
                {
                    planned.aliases.push_back(member);
                }
                else
                {
                    other.aliases.push_back(index);
                }
            }
        }
        members[heap].push_back(index);
        m_plan.heaps[heap].size = std::max(m_plan.heaps[heap].size, chosen + planned.size);
        m_plan.heaps[heap].alignment = std::max(m_plan.heaps[heap].alignment, planned.alignment);
    }
    for (PlannedResource& planned : m_plan.resources)
    {
        std::ranges::sort(planned.aliases);
    }
}

// ------------------------------------------------------------------------------------------------- 8. barriers

void
Compiler::add_sync_edge(std::uint32_t from,
                        std::uint32_t to)
{
    if (from != to && from < m_order.size() && to < m_order.size())
    {
        m_sync_edges.emplace_back(from, to);
    }
}

void
Compiler::add_barrier(const BarrierRecord& record)
{
    m_barriers.push_back(record);
}

auto
Compiler::initial_piece(std::uint32_t resource,
                        std::uint32_t /*piece*/) const -> PieceState
{
    const ResourceDeclaration& declaration = m_state.resources[resource];
    PieceState piece{};
    const auto previous_access = [&](ResourceState state, PassQueue queue)
    {
        const ResourceStateSynchronization& synchronization = resource_state_synchronization(state);
        const std::uint32_t index = static_cast<std::uint32_t>(queue_index(effective_queue(queue)));
        piece.layout = declaration.kind == GraphResourceKind::TEXTURE ? synchronization.layout : ImageLayout::UNDEFINED;
        piece.owner = index;
        piece.owner_last_position = BEFORE_FRAME;
        if (synchronization.writes)
        {
            piece.write = true;
            piece.write_queue = index;
            piece.write_position = BEFORE_FRAME;
            piece.write_stages = synchronization.stages;
            piece.write_access = synchronization.access & WRITE_ACCESSES;
        }
        else if (!is_empty(synchronization.stages))
        {
            piece.read_stages[index] = synchronization.stages;
            piece.read_position[index] = BEFORE_FRAME;
            piece.read_count[index] = 1;
        }
    };
    switch (declaration.lifetime)
    {
        case ResourceLifetime::IMPORTED:
        {
            const ResourceState initial = declaration.kind == GraphResourceKind::TEXTURE  ? declaration.imported_texture.initial_state
                                          : declaration.kind == GraphResourceKind::BUFFER ? declaration.imported_buffer.initial_state
                                                                                          : declaration.imported_acceleration_structure.initial_state;
            const PassQueue queue = declaration.kind == GraphResourceKind::TEXTURE  ? declaration.imported_texture.initial_queue
                                    : declaration.kind == GraphResourceKind::BUFFER ? declaration.imported_buffer.initial_queue
                                                                                    : PassQueue::GRAPHICS;
            previous_access(initial, queue);
            break;
        }
        case ResourceLifetime::HISTORY_PREVIOUS:
        {
            const HistorySlot& slot = m_state.history[declaration.history];
            if (slot.final_known)
            {
                const std::uint32_t index = static_cast<std::uint32_t>(queue_index(effective_queue(slot.final_queue)));
                piece.layout = declaration.kind == GraphResourceKind::TEXTURE ? slot.final_layout : ImageLayout::UNDEFINED;
                piece.owner = index;
                piece.owner_last_position = BEFORE_FRAME;
                piece.write = true;
                piece.write_queue = index;
                piece.write_position = BEFORE_FRAME;
                piece.write_stages = is_empty(slot.final_stages) ? PipelineStage::ALL_COMMANDS : slot.final_stages;
                piece.write_access = slot.final_access & WRITE_ACCESSES;
            }
            break;
        }
        default:
            break;
    }
    return piece;
}

void
Compiler::simulate_piece(std::uint32_t resource,
                         std::uint32_t piece_index,
                         std::span<const std::uint32_t> uses)
{
    const ResourceDeclaration& declaration = m_state.resources[resource];
    const bool texture = declaration.kind == GraphResourceKind::TEXTURE;
    const bool exclusive = m_sharing[resource] == SharingMode::EXCLUSIVE;
    const PlannedResource& planned = m_plan.resources[resource];
    PieceState piece = initial_piece(resource, piece_index);
    bool first = true;
    const bool before_frame_context = declaration.lifetime == ResourceLifetime::IMPORTED || declaration.lifetime == ResourceLifetime::HISTORY_PREVIOUS;

    // The reads that follow use @p use on its queue in the same layout: one barrier (or acquire) covers them all.
    const auto merge_following_reads = [&](std::size_t use, PassQueue pass_queue, ImageLayout layout, PipelineStage& stages,
                                           MemoryAccess& memory)
    {
        for (std::size_t next = use + 1; next < uses.size(); ++next)
        {
            const AccessDeclaration& later = m_state.accesses[uses[next]];
            const ResourceStateSynchronization& later_state = resource_state_synchronization(later.state);
            if (later.mode != AccessMode::READ || m_queue_of[later.pass] != pass_queue || (texture && later_state.layout != layout))
            {
                break;
            }
            stages |= later_state.stages;
            memory |= later_state.access;
        }
    };

    for (std::size_t use = 0; use < uses.size(); ++use)
    {
        const AccessDeclaration& access = m_state.accesses[uses[use]];
        const std::uint32_t position = m_position[access.pass];
        const PassQueue pass_queue = m_queue_of[access.pass];

        // Host accesses run before the GPU: their writes reach the GPU with the submission.
        if (pass_queue == PassQueue::HOST)
        {
            continue;
        }
        const std::uint32_t queue = static_cast<std::uint32_t>(queue_index(pass_queue));
        const ResourceStateSynchronization& synchronization = resource_state_synchronization(access.state);
        const PipelineStage stages = synchronization.stages;
        const MemoryAccess memory = synchronization.access;
        const ImageLayout layout = texture ? synchronization.layout : ImageLayout::UNDEFINED;
        const bool needs = access.mode != AccessMode::WRITE;
        const bool writes = access.mode != AccessMode::READ;
        const ImageLayout old_layout = needs ? piece.layout : ImageLayout::UNDEFINED;
        const bool layout_change = texture && old_layout != layout;

        // Attachment stores: does this access need what the previous one rendered?
        if (use > 0 && needs)
        {
            const AccessDeclaration& previous = m_state.accesses[uses[use - 1]];
            if (previous.attachment != AttachmentRole::NONE)
            {
                m_store[uses[use - 1]] = true;
            }
        }

        PipelineStage source_stages = PipelineStage::NONE;
        MemoryAccess source_access = MemoryAccess::NONE;
        Producer producer{};
        bool cross = false; // a semaphore from another queue precedes this access

        // Before the frame on another queue: the previous frame's end orders it (graphics queue), or a wait for it (others).
        const auto before_frame_on_other_queue = [&](std::uint32_t other)
        {
            cross = true;
            if (queue != queue_index(PassQueue::GRAPHICS))
            {
                m_previous_frame[position] = true;
            }
            (void)other;
        };

        // Ownership: an exclusive piece moving to another family with its contents. The release goes after the last access
        // of the owning family (on whichever of its queues), the family's other pending accesses ordered before it.
        const bool transfer = exclusive && piece.owner != NO_INDEX && family(piece.owner) != family(queue) && needs;
        if (transfer)
        {
            const std::uint32_t owner_family = family(piece.owner);
            const auto in_frame = [this](std::uint32_t at) { return at < m_order.size(); };
            std::uint32_t release_queue = piece.owner;
            std::uint32_t release_position = piece.owner_last_position;
            const auto consider = [&](std::uint32_t candidate_queue, std::uint32_t at)
            {
                if (in_frame(at) && family(candidate_queue) == owner_family && (!in_frame(release_position) || at > release_position))
                {
                    release_position = at;
                    release_queue = candidate_queue;
                }
            };
            for (std::uint32_t other = 0; other < GPU_QUEUES; ++other)
            {
                if (!is_empty(piece.read_stages[other]))
                {
                    consider(other, piece.read_position[other]);
                }
            }
            if (piece.write)
            {
                consider(piece.write_queue, piece.write_position);
            }
            if (in_frame(release_position))
            {
                for (std::uint32_t other = 0; other < GPU_QUEUES; ++other)
                {
                    if (other != release_queue && family(other) == owner_family && !is_empty(piece.read_stages[other]) &&
                        in_frame(piece.read_position[other]))
                    {
                        add_sync_edge(piece.read_position[other], release_position);
                    }
                }
                if (piece.write && piece.write_queue != release_queue && family(piece.write_queue) == owner_family &&
                    in_frame(piece.write_position))
                {
                    add_sync_edge(piece.write_position, release_position);
                }
                piece.owner = release_queue;
                piece.owner_last_position = release_position;
            }
            if (piece.owner_last_position == BEFORE_FRAME || piece.owner_last_position == NO_INDEX)
            {
                if (first && declaration.lifetime == ResourceLifetime::IMPORTED)
                {
                    issue(RenderGraphProblem::CONFLICTING_ACCESS, access.pass, resource,
                          std::format("'{}' belongs to the {} queue when the frame starts, but pass '{}' first reads it on the {} queue "
                                      "(another queue family): import it with initial_queue = {}, or make it CONCURRENT",
                                      resource_name(resource), PassQueue{static_cast<std::uint8_t>(piece.owner)}, pass_name(access.pass),
                                      pass_queue, pass_queue));
                }
                else
                {
                    before_frame_on_other_queue(piece.owner);
                }
            }
            else
            {
                const std::uint32_t owner = piece.owner;
                BarrierRecord release{};
                release.position = piece.owner_last_position;
                release.placement = 1;
                release.resource = resource;
                release.role = BarrierRole::RELEASE;
                release.source_stages = piece.read_stages[owner];
                if (piece.write && piece.write_queue == owner)
                {
                    release.source_stages |= piece.write_stages;
                    release.source_access = piece.write_access;
                }
                if (is_empty(release.source_stages))
                {
                    release.source_stages = PipelineStage::ALL_COMMANDS;
                }
                release.old_layout = piece.layout;
                release.new_layout = texture ? layout : ImageLayout::UNDEFINED;
                release.source_queue = static_cast<std::uint8_t>(owner);
                release.destination_queue = static_cast<std::uint8_t>(queue);
                release.piece = piece_index;
                add_barrier(release);

                BarrierRecord acquire = release;
                acquire.position = position;
                acquire.placement = 0;
                acquire.role = BarrierRole::ACQUIRE;
                acquire.source_stages = PipelineStage::NONE;
                acquire.source_access = MemoryAccess::NONE;
                acquire.destination_stages = stages;
                acquire.destination_access = memory;
                if (!writes)
                {
                    // Later accesses on this queue must be inside the acquire's scope: the reads that follow join it.
                    merge_following_reads(use, pass_queue, layout, acquire.destination_stages, acquire.destination_access);
                }
                add_barrier(acquire);
                add_sync_edge(piece.owner_last_position, position);

                // The acquire is what later accesses wait for (on this queue by barriers, on the family's other queues by
                // semaphores); the release made the contents available, the acquire visible to its scope.
                piece.write = true;
                piece.write_queue = queue;
                piece.write_position = position;
                piece.write_stages = acquire.destination_stages;
                piece.write_access = MemoryAccess::NONE;
                piece.visible_stages = {};
                piece.visible_access = {};
                piece.visible_stages[queue] = acquire.destination_stages;
                piece.visible_access[queue] = acquire.destination_access;
                piece.read_stages = {};
                piece.read_count = {};
                piece.read_position = {NO_INDEX, NO_INDEX, NO_INDEX};
            }
        }

        if (!transfer || piece.owner_last_position == BEFORE_FRAME || piece.owner_last_position == NO_INDEX)
        {
            if (writes)
            {
                if (piece.write)
                {
                    if (piece.write_queue == queue)
                    {
                        source_stages |= piece.write_stages;
                        source_access |= piece.write_access;
                        producer.add(piece.write_position);
                    }
                    else if (piece.write_position == BEFORE_FRAME)
                    {
                        before_frame_on_other_queue(piece.write_queue);
                    }
                    else
                    {
                        // A write, or a layout transition another queue's read made (no dependency edge names it).
                        add_sync_edge(piece.write_position, position);
                        cross = true;
                    }
                }
                for (std::uint32_t other = 0; other < GPU_QUEUES; ++other)
                {
                    if (is_empty(piece.read_stages[other]))
                    {
                        continue;
                    }
                    if (other == queue)
                    {
                        source_stages |= piece.read_stages[other];
                        producer.add(piece.read_count[other] == 1 ? piece.read_position[other] : NO_INDEX);
                    }
                    else if (piece.read_position[other] == BEFORE_FRAME)
                    {
                        before_frame_on_other_queue(other);
                    }
                    else
                    {
                        cross = true;
                    }
                }
            }
            else
            {
                if (piece.write)
                {
                    if (piece.write_queue == queue)
                    {
                        if (!covers(piece.visible_stages[queue], stages) || !covers(piece.visible_access[queue], memory))
                        {
                            source_stages |= piece.write_stages;
                            source_access |= piece.write_access;
                            producer.add(piece.write_position);
                        }
                    }
                    else if (piece.write_position == BEFORE_FRAME)
                    {
                        if (!covers(piece.visible_stages[queue], PipelineStage::ALL_COMMANDS))
                        {
                            before_frame_on_other_queue(piece.write_queue);
                        }
                    }
                    else
                    {
                        // A write, or a layout transition another queue's read made (no dependency edge names it).
                        add_sync_edge(piece.write_position, position);
                        cross = true;
                    }
                }
                if (layout_change)
                {
                    // A layout transition is a write: the reads before it complete first.
                    for (std::uint32_t other = 0; other < GPU_QUEUES; ++other)
                    {
                        if (is_empty(piece.read_stages[other]))
                        {
                            continue;
                        }
                        if (other == queue)
                        {
                            source_stages |= piece.read_stages[other];
                            producer.add(piece.read_count[other] == 1 ? piece.read_position[other] : NO_INDEX);
                        }
                        else if (piece.read_position[other] == BEFORE_FRAME)
                        {
                            before_frame_on_other_queue(other);
                        }
                        else
                        {
                            add_sync_edge(piece.read_position[other], position);
                            cross = true;
                        }
                    }
                    if (piece.write && piece.write_queue == queue && is_empty(source_stages & piece.write_stages))
                    {
                        source_stages |= piece.write_stages;
                        producer.add(piece.write_position);
                    }
                }
            }

            // The first use: the import's binary semaphore, aliased memory, a history resource's previous frame.
            BarrierRole role = BarrierRole::TRANSITION;
            if (first)
            {
                if (declaration.lifetime == ResourceLifetime::IMPORTED && texture && declaration.imported_texture.wait.is_valid())
                {
                    source_stages |= declaration.imported_texture.wait_stages;
                    producer.add(NO_INDEX);
                }
                if (declaration.lifetime == ResourceLifetime::TRANSIENT && !planned.aliases.empty())
                {
                    for (const std::uint32_t alias : planned.aliases)
                    {
                        const PlannedResource& other = m_plan.resources[alias];
                        if (m_last_on_queue[alias][queue] == m_last_use[alias] && m_last_use[alias] != NO_INDEX)
                        {
                            source_stages |= is_empty(other.final_stages) ? PipelineStage::ALL_COMMANDS : other.final_stages;
                            source_access |= other.final_access & WRITE_ACCESSES;
                        }
                        else
                        {
                            source_stages |= PipelineStage::ALL_COMMANDS;
                        }
                    }
                    producer.add(NO_INDEX);
                    role = BarrierRole::ALIASING;
                }
                if (declaration.lifetime == ResourceLifetime::HISTORY_CURRENT)
                {
                    // Its last use was as the previous version, read in the previous frame.
                    source_stages |= PipelineStage::ALL_COMMANDS;
                    producer.add(NO_INDEX);
                    if (queue != queue_index(PassQueue::GRAPHICS))
                    {
                        m_previous_frame[position] = true;
                    }
                }
                (void)before_frame_context;
            }
            if (cross && (layout_change || !is_empty(source_stages)))
            {
                source_stages |= PipelineStage::ALL_COMMANDS;
                producer.add(NO_INDEX);
            }

            // Emit the barrier, with the reads of the same layout that follow on this queue merged into its destination.
            if (!is_empty(source_stages) || layout_change)
            {
                PipelineStage destination_stages = stages;
                MemoryAccess destination_access = memory;
                if (!writes)
                {
                    merge_following_reads(use, pass_queue, layout, destination_stages, destination_access);
                }
                BarrierRecord barrier{};
                barrier.position = position;
                barrier.placement = 0;
                barrier.resource = resource;
                barrier.role = role;
                barrier.source_stages = source_stages;
                barrier.source_access = source_access;
                barrier.old_layout = texture ? old_layout : ImageLayout::UNDEFINED;
                barrier.destination_stages = destination_stages;
                barrier.destination_access = destination_access;
                barrier.new_layout = layout;
                barrier.producer = producer.single();
                barrier.piece = piece_index;
                add_barrier(barrier);

                if (!writes)
                {
                    piece.visible_stages[queue] |= destination_stages;
                    piece.visible_access[queue] |= destination_access;
                    if (layout_change)
                    {
                        // The transition is now what later accesses wait for; the reads before it are done.
                        piece.write = true;
                        piece.write_queue = queue;
                        piece.write_position = position;
                        piece.write_stages = destination_stages;
                        piece.write_access = MemoryAccess::NONE;
                        piece.read_stages = {};
                        piece.read_count = {};
                        piece.read_position = {NO_INDEX, NO_INDEX, NO_INDEX};
                    }
                }
            }
            else if (!writes && piece.write && piece.write_queue != queue && cross)
            {
                // A semaphore made the other queue's write visible to everything after it on this queue.
                piece.visible_stages[queue] |= PipelineStage::ALL_COMMANDS;
            }
        }
        else if (!writes)
        {
            piece.visible_stages[queue] |= stages;
            piece.visible_access[queue] |= memory;
        }
        if (cross && !writes && piece.write && piece.write_queue != queue)
        {
            piece.visible_stages[queue] |= PipelineStage::ALL_COMMANDS;
        }

        // The piece after the access.
        if (writes)
        {
            piece.write = true;
            piece.write_queue = queue;
            piece.write_position = position;
            piece.write_stages = stages;
            piece.write_access = memory & WRITE_ACCESSES;
            piece.visible_stages = {};
            piece.visible_access = {};
            piece.read_stages = {};
            piece.read_count = {};
            piece.read_position = {NO_INDEX, NO_INDEX, NO_INDEX};
        }
        else
        {
            piece.read_stages[queue] |= stages;
            piece.read_position[queue] = position;
            ++piece.read_count[queue];
        }
        if (texture)
        {
            piece.layout = layout;
        }
        if (!exclusive || piece.owner == NO_INDEX || family(piece.owner) != family(queue) || piece.owner == queue)
        {
            piece.owner = queue;
        }
        if (piece.owner == queue)
        {
            piece.owner_last_position = position;
        }
        piece.used = true;
        piece.last_queue = queue;
        piece.last_position = position;
        piece.last_stages = stages;
        piece.last_access = memory;
        first = false;

        // First and last uses per queue (semaphores of imports, alias predecessors).
        m_first_use[resource] = std::min(m_first_use[resource], position);
        m_last_use[resource] = m_last_use[resource] == NO_INDEX ? position : std::max(m_last_use[resource], position);
        m_first_on_queue[resource][queue] = std::min(m_first_on_queue[resource][queue], position);
        m_last_on_queue[resource][queue] =
            m_last_on_queue[resource][queue] == NO_INDEX ? position : std::max(m_last_on_queue[resource][queue], position);
    }

    // The last access of an attachment is stored when the contents leave the frame.
    if (!uses.empty())
    {
        const AccessDeclaration& last = m_state.accesses[uses.back()];
        if (last.attachment != AttachmentRole::NONE &&
            (declaration.lifetime == ResourceLifetime::IMPORTED || declaration.lifetime == ResourceLifetime::HISTORY_CURRENT))
        {
            m_store[uses.back()] = true;
        }
    }
    finish_piece(resource, piece_index, piece);
}

void
Compiler::finish_piece(std::uint32_t resource,
                       std::uint32_t piece_index,
                       const PieceState& piece)
{
    const ResourceDeclaration& declaration = m_state.resources[resource];
    const bool texture = declaration.kind == GraphResourceKind::TEXTURE;
    PlannedResource& planned = m_plan.resources[resource];

    // The resource's final state: that of its last access (pieces ending on several queues: every stage).
    if (piece.used)
    {
        if (planned.used && planned.final_queue != PassQueue{static_cast<std::uint8_t>(piece.last_queue)})
        {
            planned.final_stages = PipelineStage::ALL_COMMANDS;
        }
        else
        {
            planned.final_stages |= piece.last_stages;
        }
        planned.final_access |= piece.last_access & WRITE_ACCESSES;
        if (!planned.used || piece.last_position >= planned.last_pass)
        {
            planned.final_layout = texture ? piece.layout : ImageLayout::UNDEFINED;
            planned.final_queue = PassQueue{static_cast<std::uint8_t>(piece.last_queue)};
        }
        planned.used = true;
    }

    // Imported resources end in their final state, on their final queue.
    if (declaration.lifetime == ResourceLifetime::IMPORTED && declaration.kind != GraphResourceKind::ACCELERATION_STRUCTURE)
    {
        const ResourceState final_state = texture ? declaration.imported_texture.final_state : declaration.imported_buffer.final_state;
        const PassQueue final_queue = effective_queue(texture ? declaration.imported_texture.final_queue : declaration.imported_buffer.final_queue);
        const std::uint32_t final_index = static_cast<std::uint32_t>(queue_index(final_queue));
        if (final_state == ResourceState::UNDEFINED && !piece.used)
        {
            return;
        }
        const ResourceStateSynchronization& target = resource_state_synchronization(
            final_state == ResourceState::UNDEFINED ? ResourceState::GENERAL : final_state);
        if (piece.used)
        {
            const std::uint32_t last = piece.last_queue;
            const bool move = m_sharing[resource] == SharingMode::EXCLUSIVE && family(last) != family(final_index);
            const ImageLayout final_layout = final_state == ResourceState::UNDEFINED ? piece.layout : (texture ? target.layout : ImageLayout::UNDEFINED);
            const bool visible = final_state == ResourceState::UNDEFINED || is_empty(target.access) ||
                                 !piece.write || piece.write_queue != last ||
                                 (covers(piece.visible_stages[last], target.stages) && covers(piece.visible_access[last], target.access));
            if (!move && final_layout == piece.layout && visible && final_index == last)
            {
                return;
            }
            if (!move && final_layout == piece.layout && visible)
            {
                return; // same family: the frame-end batch's waits order it
            }
            // A transition (or a release) is a write: the reads still pending on other queues finish first.
            if (move || final_layout != piece.layout)
            {
                for (std::uint32_t other = 0; other < GPU_QUEUES; ++other)
                {
                    if (other != last && !is_empty(piece.read_stages[other]))
                    {
                        add_sync_edge(piece.read_position[other], piece.last_position);
                    }
                }
                if (piece.write && piece.write_queue != last)
                {
                    add_sync_edge(piece.write_position, piece.last_position);
                }
            }
            BarrierRecord barrier{};
            barrier.position = piece.last_position;
            barrier.placement = 1;
            barrier.resource = resource;
            barrier.role = move ? BarrierRole::RELEASE : BarrierRole::FINAL;
            barrier.source_stages = piece.read_stages[last];
            if (piece.write && piece.write_queue == last)
            {
                barrier.source_stages |= piece.write_stages;
                barrier.source_access = piece.write_access;
            }
            if (is_empty(barrier.source_stages))
            {
                barrier.source_stages = piece.last_stages;
            }
            barrier.old_layout = texture ? piece.layout : ImageLayout::UNDEFINED;
            barrier.new_layout = texture ? final_layout : ImageLayout::UNDEFINED;
            barrier.piece = piece_index;
            if (move)
            {
                barrier.source_queue = static_cast<std::uint8_t>(last);
                barrier.destination_queue = static_cast<std::uint8_t>(final_index);
                if (final_queue != PassQueue::GRAPHICS)
                {
                    issue(RenderGraphProblem::CONFLICTING_ACCESS, NO_INDEX, resource,
                          std::format("'{}' must end the frame on the {} queue, but its last access is on the {} queue (another family); "
                                      "a frame ends on the graphics queue, which can take it over",
                                      resource_name(resource), final_queue, PassQueue{static_cast<std::uint8_t>(last)}));
                    return;
                }
                add_barrier(barrier);
                BarrierRecord acquire = barrier;
                acquire.position = NO_INDEX;
                acquire.placement = 2;
                acquire.role = BarrierRole::ACQUIRE;
                acquire.source_stages = PipelineStage::NONE;
                acquire.source_access = MemoryAccess::NONE;
                acquire.destination_stages = target.stages;
                acquire.destination_access = target.access;
                add_barrier(acquire);
                m_end_barrier[resource] = true;
            }
            else
            {
                barrier.destination_stages = target.stages;
                barrier.destination_access = target.access;
                add_barrier(barrier);
            }
            return;
        }

        // Never used: from its initial state to its final state at the end of the frame, on the graphics queue.
        const ResourceState initial = texture ? declaration.imported_texture.initial_state : declaration.imported_buffer.initial_state;
        const PassQueue initial_queue = effective_queue(texture ? declaration.imported_texture.initial_queue : declaration.imported_buffer.initial_queue);
        const ResourceStateSynchronization& source = resource_state_synchronization(initial);
        if (!texture || source.layout == target.layout)
        {
            return;
        }
        if (m_sharing[resource] == SharingMode::EXCLUSIVE &&
            family(static_cast<std::uint32_t>(queue_index(initial_queue))) != family(static_cast<std::uint32_t>(queue_index(PassQueue::GRAPHICS))))
        {
            issue(RenderGraphProblem::CONFLICTING_ACCESS, NO_INDEX, resource,
                  std::format("'{}' changes from {} to {} without being used, but belongs to the {} queue (another family than the "
                              "graphics queue, where the frame ends)",
                              resource_name(resource), initial, final_state, initial_queue));
            return;
        }
        BarrierRecord barrier{};
        barrier.position = NO_INDEX;
        barrier.placement = 2;
        barrier.resource = resource;
        barrier.role = BarrierRole::FINAL;
        barrier.source_stages = is_empty(source.stages) ? PipelineStage::ALL_COMMANDS : PipelineStage::ALL_COMMANDS;
        barrier.source_access = source.access & WRITE_ACCESSES;
        barrier.old_layout = source.layout;
        barrier.destination_stages = target.stages;
        barrier.destination_access = target.access;
        barrier.new_layout = target.layout;
        barrier.piece = piece_index;
        add_barrier(barrier);
        m_end_barrier[resource] = true;
        return;
    }

    // History resources end in one layout (the next frame reads them from it); unwritten pieces join it.
    if (declaration.lifetime == ResourceLifetime::HISTORY_CURRENT && texture)
    {
        if (piece.used)
        {
            // Unified below, once every piece is known: remember how this one ends.
            m_history_ends.push_back({.resource = resource, .piece = piece_index, .layout = piece.layout, .write_access = piece.write ? piece.write_access : MemoryAccess::NONE});
            return;
        }
        BarrierRecord barrier{};
        barrier.position = NO_INDEX;
        barrier.placement = 2;
        barrier.resource = resource;
        barrier.role = BarrierRole::FINAL;
        barrier.source_stages = PipelineStage::ALL_COMMANDS;
        barrier.old_layout = ImageLayout::UNDEFINED;
        barrier.destination_stages = PipelineStage::ALL_COMMANDS;
        barrier.new_layout = ImageLayout::GENERAL; // replaced by the unified layout
        barrier.piece = piece_index;
        add_barrier(barrier);
        m_end_barrier[resource] = true;
    }
}

void
Compiler::simulate()
{
    const std::size_t resources = m_state.resources.size();
    m_store.assign(m_state.accesses.size(), false);
    m_previous_frame.assign(m_order.size(), false);
    m_first_use.assign(resources, NO_INDEX);
    m_last_use.assign(resources, NO_INDEX);
    m_end_barrier.assign(resources, false);
    m_first_on_queue.assign(resources, {NO_INDEX, NO_INDEX, NO_INDEX});
    m_last_on_queue.assign(resources, {NO_INDEX, NO_INDEX, NO_INDEX});

    // Aliased resources need their predecessors' last uses: simulate in the order of first use.
    std::vector<std::uint32_t> by_first_use(resources);
    std::ranges::iota(by_first_use, 0U);
    std::vector<std::uint32_t> first_position(resources, NO_INDEX);
    for (std::uint32_t index = 0; index < resources; ++index)
    {
        if (!m_uses[index].empty())
        {
            first_position[index] = m_position[m_state.accesses[m_uses[index].front()].pass];
        }
    }
    std::ranges::stable_sort(by_first_use, [&](std::uint32_t a, std::uint32_t b) { return first_position[a] < first_position[b]; });

    std::vector<std::uint32_t> uses;
    for (const std::uint32_t resource : by_first_use)
    {
        const PieceLayout& layout = m_pieces[resource];
        for (std::uint32_t piece = 0; piece < layout.count; ++piece)
        {
            uses.clear();
            for (const std::uint32_t access : m_uses[resource])
            {
                if (covers_piece(m_state.accesses[access], piece))
                {
                    uses.push_back(access);
                }
            }
            simulate_piece(resource, piece, uses);
        }
        PlannedResource& planned = m_plan.resources[resource];
        planned.first_pass = m_first_use[resource] == NO_INDEX ? 0 : m_first_use[resource];
        planned.last_pass = m_last_use[resource] == NO_INDEX ? 0 : m_last_use[resource];
    }

    // History textures: every piece ends in the layout of the resource's last access.
    for (std::uint32_t resource = 0; resource < resources; ++resource)
    {
        const ResourceDeclaration& declaration = m_state.resources[resource];
        if (declaration.lifetime != ResourceLifetime::HISTORY_CURRENT || declaration.kind != GraphResourceKind::TEXTURE)
        {
            continue;
        }
        const ImageLayout final_layout = m_plan.resources[resource].final_layout;
        for (BarrierRecord& barrier : m_barriers)
        {
            if (barrier.resource == resource && barrier.placement == 2)
            {
                barrier.new_layout = final_layout;
            }
        }

        // Used pieces that end in another layout move to it at the end of the frame (the frame-end batch waits for every queue).
        for (const HistoryEnd& end : m_history_ends)
        {
            if (end.resource != resource || end.layout == final_layout)
            {
                continue;
            }
            BarrierRecord barrier{};
            barrier.position = NO_INDEX;
            barrier.placement = 2;
            barrier.resource = resource;
            barrier.role = BarrierRole::FINAL;
            barrier.source_stages = PipelineStage::ALL_COMMANDS;
            barrier.source_access = end.write_access;
            barrier.old_layout = end.layout;
            barrier.destination_stages = PipelineStage::ALL_COMMANDS;
            barrier.new_layout = final_layout;
            barrier.piece = end.piece;
            add_barrier(barrier);
            m_end_barrier[resource] = true;
        }
    }
}

// ------------------------------------------------------------------------------------------------- 9. batches

void
Compiler::semaphores_and_edges()
{
    // Imports used on several queues: their first use (which waits for the binary semaphore) comes before the others' first uses,
    // and every queue's last use comes before the overall last use (which signals).
    for (std::uint32_t resource = 0; resource < m_state.resources.size(); ++resource)
    {
        if (m_first_use[resource] == NO_INDEX)
        {
            continue;
        }
        for (std::uint32_t queue = 0; queue < GPU_QUEUES; ++queue)
        {
            if (m_first_on_queue[resource][queue] != NO_INDEX && m_first_on_queue[resource][queue] != m_first_use[resource])
            {
                const ResourceDeclaration& declaration = m_state.resources[resource];
                if (declaration.lifetime == ResourceLifetime::IMPORTED && declaration.kind == GraphResourceKind::TEXTURE &&
                    declaration.imported_texture.wait.is_valid())
                {
                    add_sync_edge(m_first_use[resource], m_first_on_queue[resource][queue]);
                }
            }
            if (m_last_on_queue[resource][queue] != NO_INDEX && m_last_on_queue[resource][queue] != m_last_use[resource])
            {
                const ResourceDeclaration& declaration = m_state.resources[resource];
                if (declaration.lifetime == ResourceLifetime::IMPORTED && declaration.kind == GraphResourceKind::TEXTURE &&
                    declaration.imported_texture.signal.is_valid())
                {
                    add_sync_edge(m_last_on_queue[resource][queue], m_last_use[resource]);
                }
            }
        }
    }
}

void
Compiler::form_batches()
{
    const std::size_t positions = m_order.size();

    // Every ordering edge between kept GPU passes, as positions (dependency edges and the simulation's).
    std::vector<std::pair<std::uint32_t, std::uint32_t>> edges = m_sync_edges;
    for (const Edge& edge : m_edges)
    {
        if (m_position[edge.from] != NO_INDEX && m_position[edge.to] != NO_INDEX)
        {
            edges.emplace_back(m_position[edge.from], m_position[edge.to]);
        }
    }
    std::ranges::sort(edges);
    const auto [first_duplicate, last_duplicate] = std::ranges::unique(edges);
    edges.erase(first_duplicate, last_duplicate);
    m_plan.dependencies = edges;

    std::vector<std::vector<std::uint32_t>> incoming(positions);
    std::vector<bool> outgoing_cross(positions, false);
    const auto queue_at = [this](std::uint32_t position) { return m_queue_of[m_order[position]]; };
    for (const auto& [from, to] : edges)
    {
        const PassQueue from_queue = queue_at(from);
        const PassQueue to_queue = queue_at(to);
        if (from_queue == PassQueue::HOST || to_queue == PassQueue::HOST || from_queue == to_queue)
        {
            continue;
        }
        incoming[to].push_back(from);
        outgoing_cross[from] = true;
    }

    // Walk the passes: a pass waiting for something its queue's open batch does not wait for starts a batch; a pass another
    // queue waits for ends one.
    struct OpenBatch
    {
        std::uint32_t batch{NO_INDEX};
        std::array<std::uint32_t, GPU_QUEUES> waits{};
        bool previous_frame{false};
    };
    std::array<OpenBatch, GPU_QUEUES> open{};
    std::array<std::uint32_t, GPU_QUEUES> signals{};
    std::vector<std::vector<std::uint32_t>> batch_passes;
    std::vector<std::array<std::uint32_t, GPU_QUEUES>> batch_waits;
    std::vector<bool> batch_previous_frame;
    m_batch_of.assign(positions, PlannedPass::NO_BATCH);
    m_plan.batches.clear();
    for (std::uint32_t position = 0; position < positions; ++position)
    {
        const PassQueue queue = queue_at(position);
        if (queue == PassQueue::HOST)
        {
            continue;
        }
        const std::size_t index = queue_index(queue);
        std::array<std::uint32_t, GPU_QUEUES> needed{};
        for (const std::uint32_t from : incoming[position])
        {
            const std::uint32_t source = m_batch_of[from];
            const std::size_t source_queue = queue_index(m_plan.batches[source].queue);
            needed[source_queue] = std::max(needed[source_queue], m_plan.batches[source].signal);
        }
        OpenBatch& current = open[index];
        if (current.batch != NO_INDEX)
        {
            bool covered = !m_previous_frame[position] || current.previous_frame;
            for (std::size_t other = 0; other < GPU_QUEUES; ++other)
            {
                covered = covered && needed[other] <= current.waits[other];
            }
            if (!covered)
            {
                current.batch = NO_INDEX;
            }
        }
        if (current.batch == NO_INDEX)
        {
            current.batch = static_cast<std::uint32_t>(m_plan.batches.size());
            current.waits = needed;
            current.previous_frame = m_previous_frame[position];
            m_plan.batches.push_back({.queue = queue, .signal = ++signals[index]});
            batch_passes.emplace_back();
            batch_waits.push_back(needed);
            batch_previous_frame.push_back(m_previous_frame[position]);
        }
        batch_passes[current.batch].push_back(position);
        m_batch_of[position] = current.batch;
        if (outgoing_cross[position])
        {
            current.batch = NO_INDEX;
        }
    }

    // The frame's last batch: on the graphics queue, after every other queue's last batch, waiting for them.
    const std::size_t graphics = queue_index(PassQueue::GRAPHICS);
    bool last_covers = false;
    if (!m_plan.batches.empty() && m_plan.batches.back().queue == PassQueue::GRAPHICS)
    {
        last_covers = true;
        const std::array<std::uint32_t, GPU_QUEUES>& waits = batch_waits.back();
        for (std::size_t other = 0; other < GPU_QUEUES; ++other)
        {
            if (other != graphics && signals[other] > waits[other])
            {
                last_covers = false;
            }
        }
    }
    if (!last_covers)
    {
        std::array<std::uint32_t, GPU_QUEUES> waits{};
        for (std::size_t other = 0; other < GPU_QUEUES; ++other)
        {
            if (other != graphics)
            {
                waits[other] = signals[other];
            }
        }
        m_plan.batches.push_back({.queue = PassQueue::GRAPHICS, .signal = ++signals[graphics]});
        batch_passes.emplace_back();
        batch_waits.push_back(waits);
        batch_previous_frame.push_back(false);
    }
    m_frame_end_batch = static_cast<std::uint32_t>(m_plan.batches.size() - 1);
    m_plan.batches.back().last_of_frame = true;
    for (std::size_t queue = 0; queue < GPU_QUEUES; ++queue)
    {
        m_plan.signals_per_queue[queue] = signals[queue];
    }

    // Flatten the passes and waits.
    for (std::uint32_t batch = 0; batch < m_plan.batches.size(); ++batch)
    {
        PlannedBatch& planned = m_plan.batches[batch];
        planned.first_pass = static_cast<std::uint32_t>(m_plan.batch_passes.size());
        planned.pass_count = static_cast<std::uint32_t>(batch_passes[batch].size());
        m_plan.batch_passes.insert(m_plan.batch_passes.end(), batch_passes[batch].begin(), batch_passes[batch].end());
        planned.first_wait = static_cast<std::uint32_t>(m_plan.waits.size());
        for (std::size_t queue = 0; queue < GPU_QUEUES; ++queue)
        {
            if (batch_waits[batch][queue] != 0 && queue != queue_index(planned.queue))
            {
                m_plan.waits.push_back({.queue = PassQueue{static_cast<std::uint8_t>(queue)},
                                        .value = batch_waits[batch][queue],
                                        .stages = PipelineStage::ALL_COMMANDS,
                                        .previous_frame = false});
            }
        }
        if (batch_previous_frame[batch] && planned.queue != PassQueue::GRAPHICS)
        {
            m_plan.waits.push_back({.queue = PassQueue::GRAPHICS, .value = 0, .stages = PipelineStage::ALL_COMMANDS, .previous_frame = true});
        }
        planned.wait_count = static_cast<std::uint32_t>(m_plan.waits.size()) - planned.first_wait;
    }

    // Binary semaphores of imported textures: waited for by the batch of the first use, signaled by that of the last.
    for (std::uint32_t resource = 0; resource < m_state.resources.size(); ++resource)
    {
        const ResourceDeclaration& declaration = m_state.resources[resource];
        if (declaration.lifetime != ResourceLifetime::IMPORTED || declaration.kind != GraphResourceKind::TEXTURE)
        {
            continue;
        }
        const ImportedTexture& imported = declaration.imported_texture;
        if (imported.wait.is_valid())
        {
            const std::uint32_t batch = m_first_use[resource] == NO_INDEX ? m_frame_end_batch : m_batch_of[m_first_use[resource]];
            m_plan.binary_semaphores.push_back({.batch = batch, .resource = resource, .signal = false, .stages = imported.wait_stages});
        }
        if (imported.signal.is_valid())
        {
            const std::uint32_t batch =
                m_first_use[resource] == NO_INDEX || m_end_barrier[resource] ? m_frame_end_batch : m_batch_of[m_last_use[resource]];
            m_plan.binary_semaphores.push_back({.batch = batch, .resource = resource, .signal = true, .stages = PipelineStage::ALL_COMMANDS});
        }
    }
}

// ------------------------------------------------------------------------------------------------- 10. assembly

/// Rectangles of cells (mip level × layer): runs of layers per level, joined across levels with the same run.
auto
texture_ranges(std::span<const std::uint32_t> pieces,
               std::uint32_t layers) -> std::vector<TextureRange>
{
    std::vector<TextureRange> runs;
    for (std::size_t index = 0; index < pieces.size();)
    {
        const std::uint32_t level = pieces[index] / layers;
        const std::uint32_t layer = pieces[index] % layers;
        std::size_t end = index + 1;
        while (end < pieces.size() && pieces[end] == pieces[end - 1] + 1 && pieces[end] / layers == level)
        {
            ++end;
        }
        runs.push_back({.base_mip_level = level,
                        .mip_level_count = 1,
                        .base_array_layer = layer,
                        .array_layer_count = static_cast<std::uint32_t>(end - index)});
        index = end;
    }
    std::vector<TextureRange> ranges;
    for (const TextureRange& run : runs)
    {
        if (!ranges.empty())
        {
            TextureRange& last = ranges.back();
            if (last.base_mip_level + last.mip_level_count == run.base_mip_level && last.base_array_layer == run.base_array_layer &&
                last.array_layer_count == run.array_layer_count)
            {
                ++last.mip_level_count;
                continue;
            }
        }
        ranges.push_back(run);
    }
    return ranges;
}

void
Compiler::assemble()
{
    const std::size_t positions = m_order.size();

    // Barriers grouped by where they are recorded and what they do; pieces joined into ranges.
    std::ranges::stable_sort(m_barriers, [](const BarrierRecord& a, const BarrierRecord& b)
                             {
                                 if (a.key() != b.key())
                                 {
                                     return a.key() < b.key();
                                 }
                                 return a.piece < b.piece;
                             });

    // Events: barriers before a pass whose source is one earlier pass of the same compute-capable queue, with work between.
    std::vector<std::uint32_t> previous_on_queue(positions, NO_INDEX);
    {
        std::array<std::uint32_t, GPU_QUEUES> last{NO_INDEX, NO_INDEX, NO_INDEX};
        for (std::uint32_t position = 0; position < positions; ++position)
        {
            const PassQueue queue = m_queue_of[m_order[position]];
            if (queue == PassQueue::HOST)
            {
                continue;
            }
            previous_on_queue[position] = last[queue_index(queue)];
            last[queue_index(queue)] = position;
        }
    }
    const auto split = [&](const BarrierRecord& record)
    {
        if (!m_events || record.placement != 0 || record.producer == NO_INDEX || record.source_queue != 0xFF)
        {
            return false;
        }
        const PassQueue queue = m_queue_of[m_order[record.position]];
        return (queue == PassQueue::GRAPHICS || queue == PassQueue::COMPUTE) && previous_on_queue[record.position] != record.producer &&
               record.producer < record.position;
    };

    // Join pieces: consecutive records with the same key become one barrier per range.
    struct Joined
    {
        PlannedBarrier barrier{};
        std::uint32_t position{0};
        std::uint32_t placement{0};
        std::uint32_t producer{NO_INDEX};
        bool split{false};
    };
    std::vector<Joined> joined;
    std::vector<std::uint32_t> pieces;
    for (std::size_t index = 0; index < m_barriers.size();)
    {
        std::size_t end = index + 1;
        while (end < m_barriers.size() && m_barriers[end].key() == m_barriers[index].key())
        {
            ++end;
        }
        const BarrierRecord& record = m_barriers[index];
        const ResourceDeclaration& declaration = m_state.resources[record.resource];
        pieces.clear();
        for (std::size_t piece = index; piece < end; ++piece)
        {
            pieces.push_back(m_barriers[piece].piece);
        }
        PlannedBarrier barrier{};
        barrier.role = record.role;
        barrier.kind = declaration.kind;
        barrier.resource = record.resource;
        barrier.aspects = declaration.kind == GraphResourceKind::TEXTURE ? format_aspects(declaration.texture.format) : ImageAspect::COLOR;
        barrier.source_stages = record.source_stages;
        barrier.source_access = record.source_access;
        barrier.old_layout = record.old_layout;
        barrier.destination_stages = record.destination_stages;
        barrier.destination_access = record.destination_access;
        barrier.new_layout = record.new_layout;
        if (record.source_queue != 0xFF)
        {
            barrier.source_queue = to_queue_type(PassQueue{record.source_queue});
            barrier.destination_queue = to_queue_type(PassQueue{record.destination_queue});
        }
        const bool event = split(record);
        if (declaration.kind == GraphResourceKind::TEXTURE)
        {
            for (const TextureRange& range : texture_ranges(pieces, m_pieces[record.resource].array_layers))
            {
                barrier.texture_range = range;
                joined.push_back({.barrier = barrier, .position = record.position, .placement = record.placement,
                                  .producer = record.producer, .split = event});
            }
        }
        else if (declaration.kind == GraphResourceKind::BUFFER)
        {
            const std::vector<std::uint64_t>& boundaries = m_pieces[record.resource].boundaries;
            for (std::size_t run = 0; run < pieces.size();)
            {
                std::size_t run_end = run + 1;
                while (run_end < pieces.size() && pieces[run_end] == pieces[run_end - 1] + 1)
                {
                    ++run_end;
                }
                const std::uint64_t begin = boundaries[pieces[run]];
                const std::uint64_t finish = boundaries[pieces[run_end - 1] + 1];
                barrier.buffer_range = begin == 0 && finish == declaration.buffer.size ? BufferRange::whole()
                                                                                         : BufferRange{.offset = begin, .size = finish - begin};
                joined.push_back({.barrier = barrier, .position = record.position, .placement = record.placement,
                                  .producer = record.producer, .split = event});
                run = run_end;
            }
        }
        else
        {
            joined.push_back({.barrier = barrier, .position = record.position, .placement = record.placement, .producer = record.producer,
                              .split = event});
        }
        index = end;
    }

    // Passes: their barriers (before, after), events, attachments.
    std::vector<std::vector<std::uint32_t>> before(positions);
    std::vector<std::vector<std::uint32_t>> after(positions);
    std::vector<std::uint32_t> end_barriers;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::vector<std::uint32_t>> events;
    for (std::uint32_t index = 0; index < joined.size(); ++index)
    {
        const Joined& entry = joined[index];
        if (entry.placement == 2)
        {
            end_barriers.push_back(index);
        }
        else if (entry.split)
        {
            events[{entry.producer, entry.position}].push_back(index);
        }
        else if (entry.placement == 0)
        {
            before[entry.position].push_back(index);
        }
        else
        {
            after[entry.position].push_back(index);
        }
    }

    m_plan.passes.resize(positions);
    for (std::uint32_t position = 0; position < positions; ++position)
    {
        const std::uint32_t declared = m_order[position];
        const PassDeclaration& declaration = m_state.passes[declared];
        PlannedPass& pass = m_plan.passes[position];
        pass.declared = declared;
        pass.name = std::string{declaration.name};
        pass.kind = declaration.kind;
        pass.queue = m_queue_of[declared];
        pass.batch = m_batch_of[position];
        pass.first_barrier = static_cast<std::uint32_t>(m_plan.barriers.size());
        for (const std::uint32_t index : before[position])
        {
            m_plan.barriers.push_back(joined[index].barrier);
        }
        pass.barrier_count = static_cast<std::uint32_t>(m_plan.barriers.size()) - pass.first_barrier;
        pass.first_post_barrier = static_cast<std::uint32_t>(m_plan.barriers.size());
        for (const std::uint32_t index : after[position])
        {
            m_plan.barriers.push_back(joined[index].barrier);
        }
        pass.post_barrier_count = static_cast<std::uint32_t>(m_plan.barriers.size()) - pass.first_post_barrier;

        // Attachments: colors by location, the depth attachment, resolves; loads as declared, stores as needed.
        if (declaration.kind == PassKind::RASTER)
        {
            pass.first_attachment = static_cast<std::uint32_t>(m_plan.attachments.size());
            std::vector<std::uint32_t> attachments;
            for (std::uint32_t index = declaration.first_access; index < declaration.first_access + declaration.access_count; ++index)
            {
                if (m_state.accesses[index].attachment != AttachmentRole::NONE)
                {
                    attachments.push_back(index);
                }
            }
            const auto rank = [this](std::uint32_t index)
            {
                const AccessDeclaration& access = m_state.accesses[index];
                const std::uint32_t role = access.attachment == AttachmentRole::COLOR ? 0U : access.attachment == AttachmentRole::DEPTH_STENCIL ? 1U : 2U;
                return std::pair{role, access.location};
            };
            std::ranges::sort(attachments, {}, rank);
            for (const std::uint32_t index : attachments)
            {
                const AccessDeclaration& access = m_state.accesses[index];
                const TextureRange range = texture_range(access);
                PlannedAttachment attachment{};
                attachment.role = access.attachment;
                attachment.access = index;
                attachment.resource = access.resource;
                attachment.location = access.location;
                attachment.range = range;
                attachment.load = access.load.kind == LoadKind::CLEAR  ? LoadOperation::CLEAR
                                  : access.load.kind == LoadKind::KEEP ? LoadOperation::LOAD
                                                                       : LoadOperation::DONT_CARE;
                attachment.store = access.read_only ? StoreOperation::NONE : (m_store[index] ? StoreOperation::STORE : StoreOperation::DONT_CARE);
                attachment.clear = access.load;
                attachment.read_only = access.read_only;
                attachment.resolve_mode = access.resolve_mode;
                if (access.attachment == AttachmentRole::RESOLVE)
                {
                    attachment.load = LoadOperation::DONT_CARE;
                }
                m_plan.attachments.push_back(attachment);
                if (access.attachment != AttachmentRole::RESOLVE)
                {
                    const Extent extent =
                        mip_extent(resolved_texture(m_state, m_state.resources[access.resource]).size.extent, range.base_mip_level);
                    pass.render_area = {.x = 0, .y = 0, .width = extent.width, .height = extent.height};
                    pass.layer_count = range.array_layer_count;
                }
            }
            pass.attachment_count = static_cast<std::uint32_t>(m_plan.attachments.size()) - pass.first_attachment;
        }
    }

    // Events, their barriers, waits grouped by consumer and sets by producer.
    std::vector<std::vector<std::uint32_t>> waits(positions);
    std::vector<std::vector<std::uint32_t>> sets(positions);
    for (const auto& [pair, indices] : events)
    {
        const auto [producer, consumer] = pair;
        PlannedEvent event{};
        event.producer = producer;
        event.consumer = consumer;
        event.queue = m_queue_of[m_order[consumer]];
        event.first_barrier = static_cast<std::uint32_t>(m_plan.barriers.size());
        for (const std::uint32_t index : indices)
        {
            PlannedBarrier barrier = joined[index].barrier;
            barrier.event = static_cast<std::uint32_t>(m_plan.events.size());
            m_plan.barriers.push_back(barrier);
        }
        event.barrier_count = static_cast<std::uint32_t>(indices.size());
        waits[consumer].push_back(static_cast<std::uint32_t>(m_plan.events.size()));
        sets[producer].push_back(static_cast<std::uint32_t>(m_plan.events.size()));
        m_plan.events.push_back(event);
    }
    for (std::uint32_t position = 0; position < positions; ++position)
    {
        PlannedPass& pass = m_plan.passes[position];
        pass.first_event_wait = static_cast<std::uint32_t>(m_plan.event_waits.size());
        m_plan.event_waits.insert(m_plan.event_waits.end(), waits[position].begin(), waits[position].end());
        pass.event_wait_count = static_cast<std::uint32_t>(waits[position].size());
        pass.first_event_set = static_cast<std::uint32_t>(m_plan.event_sets.size());
        m_plan.event_sets.insert(m_plan.event_sets.end(), sets[position].begin(), sets[position].end());
        pass.event_set_count = static_cast<std::uint32_t>(sets[position].size());
    }

    // The frame-end batch's barriers.
    PlannedBatch& frame_end = m_plan.batches[m_frame_end_batch];
    frame_end.first_end_barrier = static_cast<std::uint32_t>(m_plan.barriers.size());
    for (const std::uint32_t index : end_barriers)
    {
        m_plan.barriers.push_back(joined[index].barrier);
    }
    frame_end.end_barrier_count = static_cast<std::uint32_t>(end_barriers.size());

    // Culled passes.
    for (std::uint32_t pass = 0; pass < m_state.passes.size(); ++pass)
    {
        if (m_position[pass] == NO_INDEX)
        {
            m_plan.culled.push_back(pass);
            m_plan.culled_names.emplace_back(m_state.passes[pass].name);
        }
    }

    // Resources.
    RenderGraphStatistics& statistics = m_plan.statistics;
    for (std::uint32_t index = 0; index < m_state.resources.size(); ++index)
    {
        const ResourceDeclaration& declaration = m_state.resources[index];
        PlannedResource& planned = m_plan.resources[index];
        planned.name = std::string{declaration.name};
        planned.kind = declaration.kind;
        planned.lifetime = declaration.lifetime;
        planned.declared = index;
        planned.texture = declaration.kind == GraphResourceKind::TEXTURE ? resolved_texture(m_state, declaration) : GraphTextureDescription{};
        planned.texture.debug_name = {};
        planned.buffer = declaration.buffer;
        planned.buffer.debug_name = {};
        planned.acceleration_structure = declaration.acceleration_structure;
        planned.acceleration_structure.debug_name = {};
        planned.image_usage = m_image_usage[index];
        planned.buffer_usage = m_buffer_usage[index];
        planned.sharing = m_sharing[index];
        if (declaration.lifetime == ResourceLifetime::TRANSIENT && planned.used)
        {
            ++statistics.transient_resources;
            statistics.transient_bytes += planned.size;
        }
    }
    for (const PlannedHeap& heap : m_plan.heaps)
    {
        statistics.heap_bytes += heap.size;
    }
    statistics.declared_passes = static_cast<std::uint32_t>(m_state.passes.size());
    statistics.culled_passes = static_cast<std::uint32_t>(m_plan.culled.size());
    statistics.barriers = static_cast<std::uint32_t>(m_plan.barriers.size());
    statistics.split_barriers = 0;
    for (const PlannedEvent& event : m_plan.events)
    {
        statistics.split_barriers += event.barrier_count;
    }
    statistics.batches = static_cast<std::uint32_t>(m_plan.batches.size());
}

void
Compiler::run()
{
    // Declarations that cannot be compiled are refused with every problem found.
    validate();
    build_pieces();
    analyze();
    check_cycles();
    assign_queues();
    throw_if_problems("fix the declarations listed (each names its pass and resource)");

    cull();
    bridge_culled();
    order();
    choose_sharing();
    place();
    m_events = m_state.description.options.split_barriers && m_state.device->enabled(DeviceFeature::EVENTS);
    simulate();
    throw_if_problems("import the resources on the queues that use them, or let the graph share them (concurrent_sharing)");
    semaphores_and_edges();
    form_batches();
    assemble();

    // The plan replaces the cached one only when the whole compilation succeeded.
    m_state.plan = std::move(m_plan);
}

} // namespace

// ------------------------------------------------------------------------------------------------- entry points

void
compile_plan(RenderGraphState& state)
{
    Compiler compiler{state};
    compiler.run();
}

auto
topology_key(const RenderGraphState& state) -> std::uint64_t
{
    KeyHasher hasher;

    // What every compilation depends on: the reference extent, the switches, the queues.
    hasher.extent(state.description.reference_extent);
    const RenderGraphOptions& options = state.description.options;
    hasher.value(options.culling);
    hasher.value(options.reordering);
    hasher.value(options.aliasing);
    hasher.value(options.split_barriers);
    hasher.value(options.concurrent_sharing);
    hasher.value(options.async_compute);
    hasher.value(options.async_transfer);
    for (const QueueInformation& queue : state.queues)
    {
        hasher.value(queue.available);
        hasher.value(queue.family);
    }

    // Resources: kinds, lifetimes, names, descriptions (imported handles excepted: they change from frame to frame).
    hasher.value(state.resources.size());
    for (const ResourceDeclaration& resource : state.resources)
    {
        hasher.value(resource.kind);
        hasher.value(resource.lifetime);
        hasher.text(resource.name);
        const GraphTextureDescription& texture = resource.texture;
        hasher.value(texture.dimension);
        hasher.value(texture.format);
        hasher.value(texture.size.kind);
        hasher.extent(texture.size.extent);
        hasher.value(std::bit_cast<std::uint32_t>(texture.size.scale));
        hasher.value(texture.mip_level_count);
        hasher.value(texture.array_layer_count);
        hasher.value(texture.samples);
        hasher.value(texture.options);
        hasher.value(resource.buffer.size);
        hasher.value(resource.buffer.location);
        hasher.value(resource.acceleration_structure.type);
        hasher.value(resource.acceleration_structure.size);
        if (resource.lifetime == ResourceLifetime::IMPORTED)
        {
            const ImportedTexture& imported = resource.imported_texture;
            hasher.value(imported.usage);
            hasher.value(imported.sharing);
            hasher.value(imported.initial_state);
            hasher.value(imported.final_state);
            hasher.value(imported.initial_queue);
            hasher.value(imported.final_queue);
            hasher.value(imported.wait.is_valid());
            hasher.value(imported.wait_stages);
            hasher.value(imported.signal.is_valid());
            const ImportedBuffer& buffer = resource.imported_buffer;
            hasher.value(buffer.usage);
            hasher.value(buffer.sharing);
            hasher.value(buffer.initial_state);
            hasher.value(buffer.final_state);
            hasher.value(buffer.initial_queue);
            hasher.value(buffer.final_queue);
            hasher.value(resource.imported_acceleration_structure.initial_state);
            hasher.value(resource.imported_acceleration_structure.final_state);
        }
        if (resource.history != ResourceDeclaration::NONE && resource.history < state.history.size())
        {
            const HistorySlot& slot = state.history[resource.history];
            hasher.value(slot.final_known);
            hasher.value(slot.final_layout);
            hasher.value(slot.final_queue);
            hasher.value(slot.final_stages);
            hasher.value(slot.final_access);
        }
    }

    // Passes and their accesses (clear values excepted: the plan reads them each frame).
    hasher.value(state.passes.size());
    for (const PassDeclaration& pass : state.passes)
    {
        hasher.text(pass.name);
        hasher.value(pass.kind);
        hasher.value(pass.side_effect);
        hasher.value(pass.finished);
        hasher.value(pass.access_count);
        hasher.value(pass.dependency_count);
    }
    for (const AccessDeclaration& access : state.accesses)
    {
        hasher.value(access.pass);
        hasher.value(access.kind);
        hasher.value(access.resource);
        hasher.value(access.version);
        hasher.value(access.mode);
        hasher.value(access.state);
        hasher.value(access.texture_range.base_mip_level);
        hasher.value(access.texture_range.mip_level_count);
        hasher.value(access.texture_range.base_array_layer);
        hasher.value(access.texture_range.array_layer_count);
        hasher.value(access.buffer_range.offset);
        hasher.value(access.buffer_range.size);
        hasher.value(access.attachment);
        hasher.value(access.location);
        hasher.value(access.load.kind);
        hasher.value(access.resolve_mode);
        hasher.value(access.read_only);
    }
    for (const std::uint32_t dependency : state.dependencies)
    {
        hasher.value(dependency);
    }
    return hasher.hash();
}

} // namespace gfx::render_graph
