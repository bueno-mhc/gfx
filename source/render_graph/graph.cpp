/// @file graph.cpp
/// @brief RenderGraph's declarations: frames, resources, imports, history, passes and their accesses (PassBuilder), the
///        arenas, and the compile() front door with its plan cache.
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

// ------------------------------------------------------------------------------------------------- ByteArena

auto
ByteArena::allocate(std::size_t size,
                     std::size_t alignment) -> void*
{
    // Room in the last block, aligned: take it.
    if (!m_blocks.empty())
    {
        Block& block = m_blocks.back();
        const std::size_t start = (m_used + alignment - 1) & ~(alignment - 1);
        if (start + size <= block.size)
        {
            m_used = start + size;
            m_total_used += size + (start - (m_used - size));
            return block.bytes.get() + start;
        }
    }

    // Otherwise a new block, at least twice the last one (merged into one block at the next reset()).
    const std::size_t previous = m_blocks.empty() ? GRAPH_ARENA_INITIAL_BYTES : m_blocks.back().size * 2;
    const std::size_t block_size = std::max(previous, size + alignment);
    m_blocks.push_back({.bytes = std::make_unique_for_overwrite<std::byte[]>(block_size), .size = block_size});
    const auto address = reinterpret_cast<std::uintptr_t>(m_blocks.back().bytes.get());
    const std::size_t start = static_cast<std::size_t>(((address + alignment - 1) & ~(std::uintptr_t{alignment} - 1)) - address);
    m_used = start + size;
    m_total_used += start + size;
    return m_blocks.back().bytes.get() + start;
}

void
ByteArena::reset()
{
    // A frame that needed several blocks gets one block holding them all from now on.
    if (m_blocks.size() > 1)
    {
        std::size_t total = 0;
        for (const Block& block : m_blocks)
        {
            total += block.size;
        }
        m_blocks.clear();
        m_blocks.push_back({.bytes = std::make_unique_for_overwrite<std::byte[]>(total), .size = total});
    }
    m_used = 0;
    m_total_used = 0;
}

auto
ByteArena::capacity() const noexcept -> std::size_t
{
    std::size_t total = 0;
    for (const Block& block : m_blocks)
    {
        total += block.size;
    }
    return total;
}

// ------------------------------------------------------------------------------------------------- RenderGraphState

auto
RenderGraphState::copy_name(std::string_view name) -> std::string_view
{
    if (name.empty())
    {
        return {};
    }
    char* storage = static_cast<char*>(names.allocate(name.size(), 1));
    std::ranges::copy(name, storage);
    return {storage, name.size()};
}

void
RenderGraphState::destroy_callables() noexcept
{
    for (PassDeclaration& pass : passes)
    {
        if (pass.destroy != nullptr && pass.callable != nullptr)
        {
            pass.destroy(pass.callable);
        }
        pass.callable = nullptr;
    }
}

void
RenderGraphState::add_issue(RenderGraphProblem problem,
                            std::string_view pass,
                            std::string_view resource,
                            std::string message)
{
    issues.push_back({.problem = problem, .pass = std::string{pass}, .resource = std::string{resource}, .message = std::move(message)});
}

auto
RenderGraphState::pass_name(std::uint32_t pass) const -> std::string_view
{
    return pass < passes.size() ? passes[pass].name : std::string_view{};
}

// ------------------------------------------------------------------------------------------------- helpers

namespace
{

/// The name of a resource for messages ("texture 3" when it has none).
auto
resource_label(const ResourceDeclaration& resource,
               std::uint32_t index) -> std::string
{
    if (!resource.name.empty())
    {
        return std::string{resource.name};
    }
    return std::format("{} {}", resource.kind, index);
}

/// The pass's name for messages, or "(outside passes)".
auto
pass_label(const RenderGraphState& state,
           std::uint32_t pass) -> std::string_view
{
    return pass < state.passes.size() ? state.passes[pass].name : std::string_view{"(outside passes)"};
}

/// @p description with its size resolved against @p reference and no name (what a history slot compares: a relative size
/// that follows a new reference extent is a new texture).
auto
comparable(const GraphTextureDescription& description,
           Extent reference) noexcept -> GraphTextureDescription
{
    GraphTextureDescription resolved = description;
    resolved.size = TextureSize::absolute(description.size.resolve(reference));
    resolved.debug_name = {};
    return resolved;
}

/// Whether two comparable texture descriptions describe the same texture.
auto
same_texture(const GraphTextureDescription& first,
             const GraphTextureDescription& second) noexcept -> bool
{
    return first.dimension == second.dimension && first.format == second.format && first.size.extent == second.size.extent &&
           first.mip_level_count == second.mip_level_count && first.array_layer_count == second.array_layer_count &&
           first.samples == second.samples && first.options == second.options;
}

/// Whether two buffer descriptions describe the same buffer.
auto
same_buffer(const GraphBufferDescription& first,
            const GraphBufferDescription& second) noexcept -> bool
{
    return first.size == second.size && first.location == second.location;
}

} // namespace

// ------------------------------------------------------------------------------------------------- RenderGraph

RenderGraph::RenderGraph(Device& device,
                         const RenderGraphDescription& description)
    : m_state{std::make_unique<RenderGraphState>()}
{
    // At least one frame in flight.
    if (description.frames_in_flight == 0)
    {
        throw InvalidUsageError({
            .backend = device.backend(),
            .operation = "RenderGraph::RenderGraph",
            .problem = "frames_in_flight is 0",
            .suggestion = "record at least one frame ahead of the GPU (2 is usual)",
        });
    }
    // At least one cached plan.
    if (description.cached_plans == 0)
    {
        throw InvalidUsageError({
            .backend = device.backend(),
            .operation = "RenderGraph::RenderGraph",
            .problem = "cached_plans is 0",
            .suggestion = "keep at least the frame's own plan (DEFAULT_GRAPH_CACHED_PLANS is usual)",
        });
    }
    m_state->device = &device;
    m_state->description = description;
    m_state->cached_plans.reserve(description.cached_plans - 1);
    m_state->cached_plan_frames.reserve(description.cached_plans - 1);

    // The device's queues: the compute and transfer queues only when the device has them.
    const auto information = [&device](QueueType type) -> QueueInformation
    {
        if (device.queue_count(type) == 0)
        {
            return {};
        }
        return {.available = true, .family = device.queue(type).family_index()};
    };
    m_state->queues[static_cast<std::size_t>(PassQueue::GRAPHICS)] = information(QueueType::GRAPHICS);
    m_state->queues[static_cast<std::size_t>(PassQueue::COMPUTE)] = information(QueueType::COMPUTE);
    m_state->queues[static_cast<std::size_t>(PassQueue::TRANSFER)] = information(QueueType::TRANSFER);

    // Room for typical frames from the start.
    m_state->resources.reserve(256);
    m_state->accesses.reserve(1024);
    m_state->passes.reserve(256);
    m_state->dependencies.reserve(64);
}

RenderGraph::~RenderGraph()
{
    // The GPU finishes the frames it was given before their objects go (destructors never throw).
    try
    {
        wait_idle();
    }
    catch (...)
    {
    }
    m_state->destroy_callables();
}

void
RenderGraph::begin_frame(std::uint64_t frame)
{
    // Frames go forward.
    if (frame == 0 || frame <= m_state->frame)
    {
        throw InvalidUsageError({
            .backend = m_state->device->backend(),
            .operation = "RenderGraph::begin_frame",
            .problem = std::format("frame {} after frame {}", frame, m_state->frame),
            .suggestion = "number frames from 1, one more each frame (FrameTimeline::begin_frame() does)",
        });
    }

    // The previous frame's declarations go; their storage stays for this frame's.
    m_state->destroy_callables();
    m_state->callables.reset();
    m_state->names.reset();
    m_state->resources.clear();
    m_state->accesses.clear();
    m_state->passes.clear();
    m_state->dependencies.clear();
    m_state->issues.clear();
    m_state->frame = frame;
}

auto
RenderGraph::frame() const noexcept -> std::uint64_t
{
    return m_state->frame;
}

void
RenderGraph::set_reference_extent(Extent extent)
{
    m_state->description.reference_extent = extent;
}

auto
RenderGraph::reference_extent() const noexcept -> Extent
{
    return m_state->description.reference_extent;
}

void
RenderGraph::set_options(const RenderGraphOptions& options)
{
    m_state->description.options = options;
}

auto
RenderGraph::options() const noexcept -> const RenderGraphOptions&
{
    return m_state->description.options;
}

auto
RenderGraph::device() const noexcept -> Device&
{
    return *m_state->device;
}

auto
RenderGraph::create_texture(const GraphTextureDescription& description) -> GraphTexture
{
    ResourceDeclaration& resource = m_state->resources.emplace_back();
    resource.kind = GraphResourceKind::TEXTURE;
    resource.lifetime = ResourceLifetime::TRANSIENT;
    resource.name = m_state->copy_name(description.debug_name);
    resource.texture = description;
    resource.texture.debug_name = resource.name;
    return GraphTexture::create(handle_key(), static_cast<std::uint32_t>(m_state->resources.size() - 1), 0);
}

auto
RenderGraph::create_buffer(const GraphBufferDescription& description) -> GraphBuffer
{
    ResourceDeclaration& resource = m_state->resources.emplace_back();
    resource.kind = GraphResourceKind::BUFFER;
    resource.lifetime = ResourceLifetime::TRANSIENT;
    resource.name = m_state->copy_name(description.debug_name);
    resource.buffer = description;
    resource.buffer.debug_name = resource.name;
    return GraphBuffer::create(handle_key(), static_cast<std::uint32_t>(m_state->resources.size() - 1), 0);
}

auto
RenderGraph::create_acceleration_structure(const GraphAccelerationStructureDescription& description) -> GraphAccelerationStructure
{
    ResourceDeclaration& resource = m_state->resources.emplace_back();
    resource.kind = GraphResourceKind::ACCELERATION_STRUCTURE;
    resource.lifetime = ResourceLifetime::TRANSIENT;
    resource.name = m_state->copy_name(description.debug_name);
    resource.acceleration_structure = description;
    resource.acceleration_structure.debug_name = resource.name;
    return GraphAccelerationStructure::create(handle_key(), static_cast<std::uint32_t>(m_state->resources.size() - 1), 0);
}

auto
RenderGraph::import_texture(const ImportedTexture& texture) -> GraphTexture
{
    ResourceDeclaration& resource = m_state->resources.emplace_back();
    resource.kind = GraphResourceKind::TEXTURE;
    resource.lifetime = ResourceLifetime::IMPORTED;
    resource.name = m_state->copy_name(texture.debug_name);
    resource.imported_texture = texture;
    resource.imported_texture.debug_name = resource.name;
    resource.texture = {
        .dimension = texture.dimension,
        .format = texture.format,
        .size = TextureSize::absolute(texture.extent),
        .mip_level_count = texture.mip_level_count,
        .array_layer_count = texture.array_layer_count,
        .samples = texture.samples,
        .options = ImageCreationOption::NONE,
        .debug_name = resource.name,
    };
    return GraphTexture::create(handle_key(), static_cast<std::uint32_t>(m_state->resources.size() - 1), 0);
}

auto
RenderGraph::import_buffer(const ImportedBuffer& buffer) -> GraphBuffer
{
    ResourceDeclaration& resource = m_state->resources.emplace_back();
    resource.kind = GraphResourceKind::BUFFER;
    resource.lifetime = ResourceLifetime::IMPORTED;
    resource.name = m_state->copy_name(buffer.debug_name);
    resource.imported_buffer = buffer;
    resource.imported_buffer.debug_name = resource.name;
    resource.buffer = {.size = buffer.size, .location = MemoryLocation::DEVICE_LOCAL, .debug_name = resource.name};
    return GraphBuffer::create(handle_key(), static_cast<std::uint32_t>(m_state->resources.size() - 1), 0);
}

auto
RenderGraph::import_acceleration_structure(const ImportedAccelerationStructure& structure) -> GraphAccelerationStructure
{
    ResourceDeclaration& resource = m_state->resources.emplace_back();
    resource.kind = GraphResourceKind::ACCELERATION_STRUCTURE;
    resource.lifetime = ResourceLifetime::IMPORTED;
    resource.name = m_state->copy_name(structure.debug_name);
    resource.imported_acceleration_structure = structure;
    resource.imported_acceleration_structure.debug_name = resource.name;
    resource.acceleration_structure.debug_name = resource.name;
    return GraphAccelerationStructure::create(handle_key(), static_cast<std::uint32_t>(m_state->resources.size() - 1), 0);
}

namespace
{

/// The history slot named @p key, made when first asked for (or started again when its description changed); whether its
/// previous version holds last frame's contents.
auto
history_slot(RenderGraphState& state,
             std::string_view key,
             GraphResourceKind kind,
             const GraphTextureDescription* texture,
             const GraphBufferDescription* buffer) -> std::pair<std::uint32_t, bool>
{
    const GraphTextureDescription resolved = texture != nullptr ? comparable(*texture, state.description.reference_extent)
                                                                : GraphTextureDescription{};

    // Find it (few history resources: a linear search allocates nothing).
    std::uint32_t index = 0;
    for (; index < state.history.size(); ++index)
    {
        if (state.history[index].key == key)
        {
            break;
        }
    }
    if (index == state.history.size())
    {
        HistorySlot& created = state.history.emplace_back();
        created.key = std::string{key};
        created.kind = kind;
        created.made_texture = resolved;
        created.made_buffer = buffer != nullptr ? *buffer : GraphBufferDescription{};
    }
    HistorySlot& slot = state.history[index];

    // Twice in a frame, or of another kind: a declaration problem.
    if (slot.declared_frame == state.frame || slot.kind != kind)
    {
        state.add_issue(RenderGraphProblem::INVALID_HANDLE, "", key,
                        std::format("history resource '{}' is declared twice this frame, or as another kind", key));
        return {index, false};
    }
    slot.declared_frame = state.frame;

    // A new description (or a new size) starts it again: its previous contents do not fit.
    const bool changed = texture != nullptr ? !same_texture(slot.made_texture, resolved) : !same_buffer(slot.made_buffer, *buffer);
    if (changed)
    {
        slot.made_texture = resolved;
        slot.made_buffer = buffer != nullptr ? *buffer : GraphBufferDescription{};
        slot.last_written_frame = 0;
        slot.final_known = false;
    }

    // Written last frame: last frame's current resource is this frame's previous one.
    const bool previous_valid = slot.last_written_frame != 0 && slot.last_written_frame + 1 == state.frame;
    if (previous_valid)
    {
        slot.current ^= 1U;
    }
    else
    {
        slot.final_known = false;
    }
    return {index, previous_valid};
}

} // namespace

auto
RenderGraph::history_texture(std::string_view key,
                             const GraphTextureDescription& description) -> History<GraphTexture>
{
    const auto [slot, previous_valid] = history_slot(*m_state, key, GraphResourceKind::TEXTURE, &description, nullptr);
    m_state->history[slot].texture = description;

    // Two resources: last frame's contents (readable from version 0) and this frame's.
    const std::string_view name = m_state->copy_name(key);
    History<GraphTexture> history{};
    for (const ResourceLifetime lifetime : {ResourceLifetime::HISTORY_PREVIOUS, ResourceLifetime::HISTORY_CURRENT})
    {
        ResourceDeclaration& resource = m_state->resources.emplace_back();
        resource.kind = GraphResourceKind::TEXTURE;
        resource.lifetime = lifetime;
        resource.name = name;
        resource.texture = description;
        resource.texture.debug_name = name;
        resource.history = slot;
        const GraphTexture handle = GraphTexture::create(handle_key(), static_cast<std::uint32_t>(m_state->resources.size() - 1), 0);
        (lifetime == ResourceLifetime::HISTORY_PREVIOUS ? history.previous : history.current) = handle;
    }
    history.previous_valid = previous_valid;
    return history;
}

auto
RenderGraph::history_buffer(std::string_view key,
                            const GraphBufferDescription& description) -> History<GraphBuffer>
{
    const auto [slot, previous_valid] = history_slot(*m_state, key, GraphResourceKind::BUFFER, nullptr, &description);
    m_state->history[slot].buffer = description;

    const std::string_view name = m_state->copy_name(key);
    History<GraphBuffer> history{};
    for (const ResourceLifetime lifetime : {ResourceLifetime::HISTORY_PREVIOUS, ResourceLifetime::HISTORY_CURRENT})
    {
        ResourceDeclaration& resource = m_state->resources.emplace_back();
        resource.kind = GraphResourceKind::BUFFER;
        resource.lifetime = lifetime;
        resource.name = name;
        resource.buffer = description;
        resource.buffer.debug_name = name;
        resource.history = slot;
        const GraphBuffer handle = GraphBuffer::create(handle_key(), static_cast<std::uint32_t>(m_state->resources.size() - 1), 0);
        (lifetime == ResourceLifetime::HISTORY_PREVIOUS ? history.previous : history.current) = handle;
    }
    history.previous_valid = previous_valid;
    return history;
}

auto
RenderGraph::begin_pass(std::string_view name,
                        PassKind kind) -> std::uint32_t
{
    // A frame must have begun, and passes are added one at a time.
    if (m_state->frame == 0)
    {
        throw InvalidUsageError({
            .backend = m_state->device->backend(),
            .operation = "RenderGraph::add_pass",
            .problem = std::format("pass '{}' added before the first begin_frame()", name),
            .suggestion = "call begin_frame() at the start of each frame",
        });
    }
    if (m_state->passes.size() >= MAXIMUM_GRAPH_PASSES)
    {
        throw InvalidUsageError({
            .backend = m_state->device->backend(),
            .operation = "RenderGraph::add_pass",
            .problem = std::format("the frame declares more than {} passes", MAXIMUM_GRAPH_PASSES),
            .suggestion = "merge small passes",
        });
    }
    PassDeclaration& pass = m_state->passes.emplace_back();
    pass.name = m_state->copy_name(name);
    pass.kind = kind;
    pass.first_access = static_cast<std::uint32_t>(m_state->accesses.size());
    pass.first_dependency = static_cast<std::uint32_t>(m_state->dependencies.size());
    return static_cast<std::uint32_t>(m_state->passes.size() - 1);
}

void
RenderGraph::end_pass(std::uint32_t pass,
                      ExecuteThunk invoke,
                      DestroyThunk destroy,
                      void* callable)
{
    PassDeclaration& declaration = m_state->passes[pass];
    declaration.access_count = static_cast<std::uint32_t>(m_state->accesses.size()) - declaration.first_access;
    declaration.dependency_count = static_cast<std::uint32_t>(m_state->dependencies.size()) - declaration.first_dependency;
    declaration.invoke = invoke;
    declaration.destroy = destroy;
    declaration.callable = callable;
    declaration.finished = true;
}

auto
RenderGraph::allocate_callable(std::size_t size,
                               std::size_t alignment) -> void*
{
    return m_state->callables.allocate(std::max<std::size_t>(size, 1), alignment);
}

auto
RenderGraph::compile() -> const CompiledGraph&
{
    const auto start = std::chrono::steady_clock::now();

    RenderGraphState& state = *m_state;
    const auto take_planned_statistics = [&state]
    {
        const RenderGraphStatistics& planned = state.plan.statistics;
        RenderGraphStatistics& statistics = state.statistics;
        statistics.declared_passes = planned.declared_passes;
        statistics.culled_passes = planned.culled_passes;
        statistics.barriers = planned.barriers;
        statistics.split_barriers = planned.split_barriers;
        statistics.batches = planned.batches;
        statistics.transient_resources = planned.transient_resources;
        statistics.transient_bytes = planned.transient_bytes;
        statistics.heap_bytes = planned.heap_bytes;
    };

    // The same topology as the frame before's plan, and nothing wrong in the declarations: the plan stands.
    const std::uint64_t key = render_graph::topology_key(state);
    const auto cached = std::ranges::find(state.cached_plans, key, &CompiledGraph::key);
    if (state.has_plan && state.plan.key == key && state.issues.empty())
    {
        ++state.statistics.cache_hits;
    }
    else if (state.has_plan && cached != state.cached_plans.end() && state.issues.empty())
    {
        // Another cached plan: it becomes the frame's, the frame before's takes its place in the cache (vectors swapped: nothing
        // allocated).
        const auto index = static_cast<std::size_t>(cached - state.cached_plans.begin());
        std::swap(state.plan, state.cached_plans[index]);
        state.cached_plan_frames[index] = state.plan_frame;
        ++state.statistics.cache_hits;
        ++state.statistics.plan_switches;
        take_planned_statistics();
    }
    else
    {
        // Compiled; the frame before's plan is cached (replacing the least recently used one) once the compilation succeeded,
        // and stays the frame's plan when it fails.
        CompiledGraph previous = std::move(state.plan);
        try
        {
            compile_plan(state);
        }
        catch (...)
        {
            state.plan = std::move(previous);
            throw;
        }
        if (state.has_plan && state.description.cached_plans > 1)
        {
            if (state.cached_plans.size() + 1 < state.description.cached_plans)
            {
                state.cached_plans.push_back(std::move(previous));
                state.cached_plan_frames.push_back(state.plan_frame);
            }
            else
            {
                const auto oldest = static_cast<std::size_t>(std::ranges::min_element(state.cached_plan_frames) - state.cached_plan_frames.begin());
                state.cached_plans[oldest] = std::move(previous);
                state.cached_plan_frames[oldest] = state.plan_frame;
            }
        }
        state.plan.key = key;
        state.has_plan = true;
        ++state.statistics.compilations;
        take_planned_statistics();
        state.statistics.compile_milliseconds =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    }
    state.plan_frame = state.frame;

    m_state->compiled_frame = m_state->frame;

    // The history resources written this frame, and how the frame leaves them (the next frame's previous versions start there).
    for (const PlannedResource& resource : m_state->plan.resources)
    {
        if (resource.lifetime != ResourceLifetime::HISTORY_CURRENT || !resource.used)
        {
            continue;
        }
        const ResourceDeclaration& declaration = m_state->resources[resource.declared];
        HistorySlot& slot = m_state->history[declaration.history];
        slot.last_written_frame = m_state->frame;
        slot.final_known = true;
        slot.final_stages = resource.final_stages;
        slot.final_access = resource.final_access;
        slot.final_layout = resource.final_layout;
        slot.final_queue = resource.final_queue;
    }
    return m_state->plan;
}

auto
RenderGraph::compiled() const -> const CompiledGraph&
{
    if (!m_state->has_plan)
    {
        throw InvalidUsageError({
            .backend = m_state->device->backend(),
            .operation = "RenderGraph::compiled",
            .problem = "nothing was compiled yet",
            .suggestion = "call compile() first",
        });
    }
    return m_state->plan;
}

auto
RenderGraph::topology_key() const -> std::uint64_t
{
    return render_graph::topology_key(*m_state);
}

auto
RenderGraph::statistics() const noexcept -> const RenderGraphStatistics&
{
    return m_state->statistics;
}

// ------------------------------------------------------------------------------------------------- PassBuilder

PassBuilder::PassBuilder(RenderGraph& graph,
                         std::uint32_t pass) noexcept
    : m_graph{&graph}
    , m_pass{pass}
{
}

auto
PassBuilder::pass() const noexcept -> GraphPass
{
    return GraphPass::create(RenderGraph::handle_key(), m_pass);
}

auto
PassBuilder::create_texture(const GraphTextureDescription& description) -> GraphTexture
{
    return m_graph->create_texture(description);
}

auto
PassBuilder::create_buffer(const GraphBufferDescription& description) -> GraphBuffer
{
    return m_graph->create_buffer(description);
}

auto
PassBuilder::create_acceleration_structure(const GraphAccelerationStructureDescription& description) -> GraphAccelerationStructure
{
    return m_graph->create_acceleration_structure(description);
}

namespace
{

/// Records an access of declared pass @p pass and returns the version it makes (writes) or reads; problems with the handle
/// become declaration issues.
auto
declare_access(RenderGraphState& state,
               std::uint32_t pass,
               GraphResourceKind kind,
               std::uint32_t resource_index,
               std::uint32_t version,
               bool valid,
               AccessDeclaration access) -> std::uint32_t
{
    const std::string_view pass_name = pass_label(state, pass);

    // The handle must name a resource of this frame, of this kind, at a version that exists.
    if (!valid || resource_index >= state.resources.size() || state.resources[resource_index].kind != kind)
    {
        state.add_issue(RenderGraphProblem::INVALID_HANDLE, pass_name, "",
                        std::format("pass '{}' names a {} this graph did not issue this frame (resource {}, version {})", pass_name,
                                    kind, resource_index, version));
        return version;
    }
    ResourceDeclaration& resource = state.resources[resource_index];
    // The resource's name for messages, made only when there is one to write (a declaration must not allocate).
    const auto label = [&resource, resource_index] { return resource_label(resource, resource_index); };
    if (version > resource.latest_version)
    {
        const std::string name = label();
        state.add_issue(RenderGraphProblem::INVALID_HANDLE, pass_name, name,
                        std::format("pass '{}' names version {} of '{}', which has only {} versions this frame", pass_name, version,
                                    name, resource.latest_version + 1));
        return version;
    }

    // Writes: only the latest version may be written; the previous version of a history resource is read only.
    access.pass = pass;
    access.kind = kind;
    access.resource = resource_index;
    access.version = version;
    std::uint32_t result = version;
    if (access.mode != AccessMode::READ)
    {
        if (resource.lifetime == ResourceLifetime::HISTORY_PREVIOUS)
        {
            const std::string name = label();
            state.add_issue(RenderGraphProblem::INVALID_STATE, pass_name, name,
                            std::format("pass '{}' writes the previous version of history resource '{}', which is read only "
                                        "(write its current version)",
                                        pass_name, name));
        }
        if (version != resource.latest_version)
        {
            const std::string name = label();
            state.add_issue(RenderGraphProblem::CONFLICTING_WRITE, pass_name, name,
                            std::format("pass '{}' writes version {} of '{}', which another pass wrote already (the latest version "
                                        "is {})",
                                        pass_name, version, name, resource.latest_version));
        }
        if (resource.latest_version >= MAXIMUM_GRAPH_RESOURCE_VERSION)
        {
            const std::string name = label();
            state.add_issue(RenderGraphProblem::INVALID_HANDLE, pass_name, name,
                            std::format("'{}' is written more than {} times in a frame", name, MAXIMUM_GRAPH_RESOURCE_VERSION));
        }
        else
        {
            ++resource.latest_version;
        }
        result = resource.latest_version;
    }
    state.accesses.push_back(access);
    return result;
}

} // namespace

void
PassBuilder::read(GraphTexture texture,
                  ResourceState state,
                  TextureRange range)
{
    (void)declare_access(*m_graph->m_state, m_pass, GraphResourceKind::TEXTURE, texture.resource(), texture.version(), texture.is_valid(),
                         {.mode = AccessMode::READ, .state = state, .texture_range = range});
}

auto
PassBuilder::write(GraphTexture texture,
                   ResourceState state,
                   TextureRange range) -> GraphTexture
{
    const std::uint32_t version = declare_access(*m_graph->m_state, m_pass, GraphResourceKind::TEXTURE, texture.resource(),
                                                 texture.version(), texture.is_valid(),
                                                 {.mode = AccessMode::WRITE, .state = state, .texture_range = range});
    return GraphTexture::create(RenderGraph::handle_key(), texture.resource(), version);
}

auto
PassBuilder::read_write(GraphTexture texture,
                        ResourceState state,
                        TextureRange range) -> GraphTexture
{
    const std::uint32_t version = declare_access(*m_graph->m_state, m_pass, GraphResourceKind::TEXTURE, texture.resource(),
                                                 texture.version(), texture.is_valid(),
                                                 {.mode = AccessMode::READ_WRITE, .state = state, .texture_range = range});
    return GraphTexture::create(RenderGraph::handle_key(), texture.resource(), version);
}

void
PassBuilder::read(GraphBuffer buffer,
                  ResourceState state,
                  BufferRange range)
{
    (void)declare_access(*m_graph->m_state, m_pass, GraphResourceKind::BUFFER, buffer.resource(), buffer.version(), buffer.is_valid(),
                         {.mode = AccessMode::READ, .state = state, .buffer_range = range});
}

auto
PassBuilder::write(GraphBuffer buffer,
                   ResourceState state,
                   BufferRange range) -> GraphBuffer
{
    const std::uint32_t version = declare_access(*m_graph->m_state, m_pass, GraphResourceKind::BUFFER, buffer.resource(), buffer.version(),
                                                 buffer.is_valid(), {.mode = AccessMode::WRITE, .state = state, .buffer_range = range});
    return GraphBuffer::create(RenderGraph::handle_key(), buffer.resource(), version);
}

auto
PassBuilder::read_write(GraphBuffer buffer,
                        ResourceState state,
                        BufferRange range) -> GraphBuffer
{
    const std::uint32_t version =
        declare_access(*m_graph->m_state, m_pass, GraphResourceKind::BUFFER, buffer.resource(), buffer.version(), buffer.is_valid(),
                       {.mode = AccessMode::READ_WRITE, .state = state, .buffer_range = range});
    return GraphBuffer::create(RenderGraph::handle_key(), buffer.resource(), version);
}

void
PassBuilder::read(GraphAccelerationStructure structure,
                  ResourceState state)
{
    (void)declare_access(*m_graph->m_state, m_pass, GraphResourceKind::ACCELERATION_STRUCTURE, structure.resource(), structure.version(),
                         structure.is_valid(), {.mode = AccessMode::READ, .state = state});
}

auto
PassBuilder::write(GraphAccelerationStructure structure,
                   ResourceState state) -> GraphAccelerationStructure
{
    const std::uint32_t version = declare_access(*m_graph->m_state, m_pass, GraphResourceKind::ACCELERATION_STRUCTURE, structure.resource(),
                                                 structure.version(), structure.is_valid(), {.mode = AccessMode::WRITE, .state = state});
    return GraphAccelerationStructure::create(RenderGraph::handle_key(), structure.resource(), version);
}

auto
PassBuilder::color_attachment(GraphTexture texture,
                              std::uint32_t location,
                              Load load,
                              TextureRange range) -> GraphTexture
{
    const AccessMode mode = load.kind == LoadKind::KEEP ? AccessMode::READ_WRITE : AccessMode::WRITE;
    const ResourceState state = load.kind == LoadKind::KEEP ? ResourceState::COLOR_ATTACHMENT_READ_WRITE : ResourceState::COLOR_ATTACHMENT_WRITE;
    const std::uint32_t version = declare_access(
        *m_graph->m_state, m_pass, GraphResourceKind::TEXTURE, texture.resource(), texture.version(), texture.is_valid(),
        {.mode = mode, .state = state, .texture_range = range, .attachment = AttachmentRole::COLOR, .location = location, .load = load});
    return GraphTexture::create(RenderGraph::handle_key(), texture.resource(), version);
}

auto
PassBuilder::resolve_attachment(GraphTexture texture,
                                std::uint32_t location,
                                ResolveMode mode,
                                TextureRange range) -> GraphTexture
{
    const std::uint32_t version = declare_access(*m_graph->m_state, m_pass, GraphResourceKind::TEXTURE, texture.resource(),
                                                 texture.version(), texture.is_valid(),
                                                 {.mode = AccessMode::WRITE,
                                                  .state = ResourceState::COLOR_ATTACHMENT_WRITE,
                                                  .texture_range = range,
                                                  .attachment = AttachmentRole::RESOLVE,
                                                  .location = location,
                                                  .resolve_mode = mode});
    return GraphTexture::create(RenderGraph::handle_key(), texture.resource(), version);
}

auto
PassBuilder::depth_attachment(GraphTexture texture,
                              Load load,
                              TextureRange range) -> GraphTexture
{
    const AccessMode mode = load.kind == LoadKind::KEEP ? AccessMode::READ_WRITE : AccessMode::WRITE;
    const std::uint32_t version = declare_access(*m_graph->m_state, m_pass, GraphResourceKind::TEXTURE, texture.resource(),
                                                 texture.version(), texture.is_valid(),
                                                 {.mode = mode,
                                                  .state = ResourceState::DEPTH_STENCIL_ATTACHMENT_WRITE,
                                                  .texture_range = range,
                                                  .attachment = AttachmentRole::DEPTH_STENCIL,
                                                  .load = load});
    return GraphTexture::create(RenderGraph::handle_key(), texture.resource(), version);
}

void
PassBuilder::depth_attachment_read_only(GraphTexture texture,
                                        TextureRange range)
{
    (void)declare_access(*m_graph->m_state, m_pass, GraphResourceKind::TEXTURE, texture.resource(), texture.version(), texture.is_valid(),
                         {.mode = AccessMode::READ,
                          .state = ResourceState::DEPTH_STENCIL_ATTACHMENT_READ,
                          .texture_range = range,
                          .attachment = AttachmentRole::DEPTH_STENCIL,
                          .load = Load::keep(),
                          .read_only = true});
}

void
PassBuilder::side_effect()
{
    m_graph->m_state->passes[m_pass].side_effect = true;
}

void
PassBuilder::depends_on(GraphPass other)
{
    RenderGraphState& state = *m_graph->m_state;
    if (!other.is_valid() || other.index() >= m_pass)
    {
        state.add_issue(RenderGraphProblem::INVALID_HANDLE, pass_label(state, m_pass), "",
                        std::format("pass '{}' depends on a pass that is not an earlier pass of this frame", pass_label(state, m_pass)));
        return;
    }
    state.dependencies.push_back(other.index());
}

} // namespace gfx::render_graph
