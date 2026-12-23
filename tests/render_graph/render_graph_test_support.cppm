// Test support of the render graph: a fake device with chosen queue families, a description of a frame's graph (resources
// and passes) that is declared through the real API, an independent reference scheduler (dependencies and culling found by
// brute force), a generator of random valid graphs, and a hazard checker that replays a compiled plan subresource by
// subresource and reports every access that is not synchronized, every layout or ownership mistake and every aliasing
// overlap.
export module gfx.tests.render_graph_support;

import std;
import gfx;
import gfx.render_graph;
import gfx.tests.fake_backend;

export namespace gfx::tests
{

using namespace gfx::render_graph;

/// Queue families of a test device.
enum class QueueSetup : std::uint8_t
{
    GRAPHICS_ONLY,     ///< One graphics queue (no compute, no transfer queue).
    ONE_FAMILY,        ///< Graphics, compute and transfer queues of one family (Intel UHD).
    SEPARATE_FAMILIES, ///< Graphics family 0, compute family 2, transfer family 1 (RTX 5060).
    SHARED_FAMILY,     ///< Graphics family 0, compute and transfer queues of family 1.
};

/// Makes handles of any kind for imported resources (tests own no real objects).
class TestHandles : private HandleIssuer
{
public:
    template<class Tag>
    [[nodiscard]] static auto make(std::uint32_t index) -> Handle<Tag>
    {
        return Handle<Tag>::create(handle_key(), index, 1);
    }

    /// A graph handle naming version @p version of resource @p resource (any graph accepts it; it checks the frame's resources).
    template<class Tag>
    [[nodiscard]] static auto graph(std::uint32_t resource, std::uint32_t version) -> GraphResource<Tag>
    {
        return GraphResource<Tag>::create(handle_key(), resource, version);
    }
};

/// A fake device whose queues and memory requirements the render graph can query.
class GraphTestDevice
{
public:
    explicit GraphTestDevice(QueueSetup setup = QueueSetup::SEPARATE_FAMILIES,
                             bool events = true)
        : m_physical{PhysicalDeviceType::DISCRETE_GPU, features(events)}
        , m_device{m_physical}
        , m_setup{setup}
    {
        switch (setup)
        {
            case QueueSetup::GRAPHICS_ONLY:
                m_device.use_queue_families({0U, std::nullopt, std::nullopt});
                break;
            case QueueSetup::ONE_FAMILY:
                m_device.use_queue_families({0U, 0U, 0U});
                break;
            case QueueSetup::SEPARATE_FAMILIES:
                m_device.use_queue_families({0U, 2U, 1U});
                break;
            case QueueSetup::SHARED_FAMILY:
                m_device.use_queue_families({0U, 1U, 1U});
                break;
        }
        m_device.use_memory_requirements();
        m_device.use_validation_level(ValidationLevel::COMMANDS);
    }

    [[nodiscard]] auto device() noexcept -> FakeDevice&
    {
        return m_device;
    }

    [[nodiscard]] auto setup() const noexcept -> QueueSetup
    {
        return m_setup;
    }

    /// The family of the queue a pass of queue @p queue runs on (unavailable queues fall back to graphics).
    [[nodiscard]] auto family(PassQueue queue) const noexcept -> std::uint32_t
    {
        if (m_setup == QueueSetup::SEPARATE_FAMILIES)
        {
            return queue == PassQueue::COMPUTE ? 2U : queue == PassQueue::TRANSFER ? 1U : 0U;
        }
        if (m_setup == QueueSetup::SHARED_FAMILY)
        {
            return queue == PassQueue::COMPUTE || queue == PassQueue::TRANSFER ? 1U : 0U;
        }
        return 0;
    }

private:
    static auto features(bool events) -> std::vector<DeviceFeature>
    {
        std::vector<DeviceFeature> list{CORE_FEATURES.begin(), CORE_FEATURES.end()};
        if (events)
        {
            list.push_back(DeviceFeature::EVENTS);
        }
        return list;
    }

private:
    FakePhysicalDevice m_physical;
    FakeDevice m_device;
    QueueSetup m_setup;
};

// ================================================================================================= graph descriptions

/// A resource of a described graph.
struct SpecResource
{
    GraphResourceKind kind = GraphResourceKind::TEXTURE;
    ResourceLifetime lifetime = ResourceLifetime::TRANSIENT; ///< TRANSIENT, IMPORTED or HISTORY_CURRENT (both versions declared).
    Format format = Format::R8G8B8A8_UNORM;
    std::uint32_t width = 64;
    std::uint32_t height = 64;
    std::uint32_t mip_levels = 1;
    std::uint32_t layers = 1;
    std::uint64_t size = 1024;
    MemoryLocation location = MemoryLocation::DEVICE_LOCAL;
    ResourceState initial_state = ResourceState::UNDEFINED;
    ResourceState final_state = ResourceState::UNDEFINED;
    PassQueue initial_queue = PassQueue::GRAPHICS;
    PassQueue final_queue = PassQueue::GRAPHICS;
    SharingMode sharing = SharingMode::EXCLUSIVE; ///< Imported resources.
    std::string name{};
};

/// An access of a described pass.
struct SpecAccess
{
    std::uint32_t resource = 0;                  ///< Index in GraphSpec::resources.
    AccessMode mode = AccessMode::READ;
    ResourceState state = ResourceState::COMPUTE_SHADER_STORAGE_READ;
    AttachmentRole attachment = AttachmentRole::NONE;
    std::uint32_t location = 0;
    LoadKind load = LoadKind::DISCARD;
    TextureRange range = TextureRange::all();
    BufferRange buffer_range = BufferRange::whole();
    bool stale = false;                          ///< Reads the version before the latest one.
    bool previous = false;                       ///< Reads a history resource's previous version.
};

/// A pass of a described graph.
struct SpecPass
{
    std::string name{};
    PassKind kind = PassKind::COMPUTE;
    std::vector<SpecAccess> accesses{};
    bool side_effect = false;
    std::vector<std::uint32_t> depends_on{};     ///< Earlier passes (indices).
};

/// A frame's graph.
struct GraphSpec
{
    std::vector<SpecResource> resources{};
    std::vector<SpecPass> passes{};
};

/// What the checker knows about a declared resource (by graph resource index).
struct ModelResource
{
    GraphResourceKind kind = GraphResourceKind::TEXTURE;
    ResourceLifetime lifetime = ResourceLifetime::TRANSIENT;
    Format format = Format::R8G8B8A8_UNORM;
    std::uint32_t mip_levels = 1;
    std::uint32_t layers = 1;
    std::uint64_t size = 0;
    ResourceState initial_state = ResourceState::UNDEFINED;
    ResourceState final_state = ResourceState::UNDEFINED;
    PassQueue initial_queue = PassQueue::GRAPHICS;
    PassQueue final_queue = PassQueue::GRAPHICS;
    bool previous_valid = false;                 ///< HISTORY_PREVIOUS: holds last frame's contents.
};

/// What the checker knows about a declared access.
struct ModelAccess
{
    std::uint32_t resource = 0;                  ///< Graph resource index.
    AccessMode mode = AccessMode::READ;
    ResourceState state = ResourceState::UNDEFINED;
    AttachmentRole attachment = AttachmentRole::NONE;
    TextureRange range{};                        ///< Resolved (textures).
    std::uint64_t begin = 0;                     ///< Bytes (buffers).
    std::uint64_t end = 0;
    std::uint32_t version = 0;                   ///< The version read, or written over.
};

/// A declared frame, as the checker sees it.
struct GraphModel
{
    std::vector<ModelResource> resources{};
    std::vector<std::vector<ModelAccess>> passes{}; ///< By declared pass.
    std::vector<PassKind> kinds{};
    std::vector<bool> side_effects{};
    std::vector<std::vector<std::uint32_t>> depends_on{};
};

/// Declares @p spec in @p graph (a frame begun) and returns its model.
inline auto
declare(RenderGraph& graph,
        const GraphSpec& spec) -> GraphModel
{
    GraphModel model{};
    std::vector<std::vector<std::uint32_t>> versions(spec.resources.size()); // every version made, by spec resource
    std::vector<std::uint32_t> graph_index(spec.resources.size(), 0);         // graph resource of the spec resource
    std::vector<std::uint32_t> previous_index(spec.resources.size(), 0);      // history: the previous version's resource
    std::uint32_t next_handle = 1;
    for (std::size_t index = 0; index < spec.resources.size(); ++index)
    {
        const SpecResource& resource = spec.resources[index];
        ModelResource modeled{.kind = resource.kind,
                              .lifetime = resource.lifetime,
                              .format = resource.format,
                              .mip_levels = resource.mip_levels,
                              .layers = resource.layers,
                              .size = resource.size,
                              .initial_state = resource.initial_state,
                              .final_state = resource.final_state,
                              .initial_queue = resource.initial_queue,
                              .final_queue = resource.final_queue};
        if (resource.kind == GraphResourceKind::TEXTURE)
        {
            const GraphTextureDescription description{.format = resource.format,
                                                      .size = TextureSize::absolute(resource.width, resource.height),
                                                      .mip_level_count = resource.mip_levels,
                                                      .array_layer_count = resource.layers,
                                                      .debug_name = resource.name};
            if (resource.lifetime == ResourceLifetime::IMPORTED)
            {
                const GraphTexture texture = graph.import_texture({
                    .image = TestHandles::make<ImageTag>(next_handle++),
                    .format = resource.format,
                    .extent = {.width = resource.width, .height = resource.height, .depth = 1},
                    .mip_level_count = resource.mip_levels,
                    .array_layer_count = resource.layers,
                    .usage = static_cast<ImageUsage>(0x1FF),
                    .sharing = resource.sharing,
                    .initial_state = resource.initial_state,
                    .final_state = resource.final_state,
                    .initial_queue = resource.initial_queue,
                    .final_queue = resource.final_queue,
                    .debug_name = resource.name,
                });
                graph_index[index] = texture.resource();
            }
            else if (resource.lifetime == ResourceLifetime::HISTORY_CURRENT)
            {
                const History<GraphTexture> history = graph.history_texture(resource.name, description);
                graph_index[index] = history.current.resource();
                previous_index[index] = history.previous.resource();
                ModelResource previous = modeled;
                previous.lifetime = ResourceLifetime::HISTORY_PREVIOUS;
                previous.previous_valid = history.previous_valid;
                model.resources.resize(std::max<std::size_t>(model.resources.size(), previous_index[index] + 1));
                model.resources[previous_index[index]] = previous;
            }
            else
            {
                graph_index[index] = graph.create_texture(description).resource();
            }
        }
        else
        {
            const GraphBufferDescription description{.size = resource.size, .location = resource.location, .debug_name = resource.name};
            if (resource.lifetime == ResourceLifetime::IMPORTED)
            {
                graph_index[index] = graph
                                         .import_buffer({.buffer = TestHandles::make<BufferTag>(next_handle++),
                                                         .size = resource.size,
                                                         .usage = static_cast<BufferUsage>(0x1FFF),
                                                         .sharing = resource.sharing,
                                                         .initial_state = resource.initial_state,
                                                         .final_state = resource.final_state,
                                                         .initial_queue = resource.initial_queue,
                                                         .final_queue = resource.final_queue,
                                                         .debug_name = resource.name})
                                         .resource();
            }
            else
            {
                graph_index[index] = graph.create_buffer(description).resource();
            }
        }
        model.resources.resize(std::max<std::size_t>(model.resources.size(), graph_index[index] + 1));
        model.resources[graph_index[index]] = modeled;
        versions[index].push_back(0);
    }

    // The passes, each access on the latest version (or the one before it, for stale reads).
    std::vector<GraphPass> passes;
    for (const SpecPass& pass : spec.passes)
    {
        std::vector<ModelAccess> accesses;
        const auto setup = [&](PassBuilder& builder)
        {
            for (const std::uint32_t dependency : pass.depends_on)
            {
                builder.depends_on(passes.at(dependency));
            }
            if (pass.side_effect)
            {
                builder.side_effect();
            }
            for (const SpecAccess& access : pass.accesses)
            {
                const SpecResource& resource = spec.resources[access.resource];
                const std::vector<std::uint32_t>& made = versions[access.resource];
                const std::uint32_t version = access.previous ? 0U : access.stale && made.size() > 1 ? made[made.size() - 2] : made.back();
                const std::uint32_t index = access.previous ? previous_index[access.resource] : graph_index[access.resource];
                ModelAccess modeled{.resource = index, .mode = access.mode, .state = access.state, .attachment = access.attachment, .version = version};
                std::uint32_t written = version;
                if (resource.kind == GraphResourceKind::TEXTURE)
                {
                    const GraphTexture texture = TestHandles::graph<GraphTextureTag>(index, version);
                    modeled.range = access.range.resolved(resource.mip_levels, resource.layers);
                    switch (access.attachment)
                    {
                        case AttachmentRole::COLOR:
                            written = builder.color_attachment(texture, access.location,
                                                               access.load == LoadKind::CLEAR  ? Load::clear({0.0F, 0.0F, 0.0F, 1.0F})
                                                               : access.load == LoadKind::KEEP ? Load::keep()
                                                                                               : Load::discard(),
                                                               access.range)
                                          .version();
                            break;
                        case AttachmentRole::DEPTH_STENCIL:
                            if (access.mode == AccessMode::READ)
                            {
                                builder.depth_attachment_read_only(texture, access.range);
                            }
                            else
                            {
                                written = builder.depth_attachment(texture,
                                                                   access.load == LoadKind::CLEAR  ? Load::clear_depth(0.0F)
                                                                   : access.load == LoadKind::KEEP ? Load::keep()
                                                                                                   : Load::discard(),
                                                                   access.range)
                                              .version();
                            }
                            break;
                        case AttachmentRole::RESOLVE:
                            written = builder.resolve_attachment(texture, access.location, ResolveMode::AVERAGE, access.range).version();
                            break;
                        default:
                            if (access.mode == AccessMode::READ)
                            {
                                builder.read(texture, access.state, access.range);
                            }
                            else if (access.mode == AccessMode::WRITE)
                            {
                                written = builder.write(texture, access.state, access.range).version();
                            }
                            else
                            {
                                written = builder.read_write(texture, access.state, access.range).version();
                            }
                            break;
                    }
                }
                else
                {
                    const GraphBuffer buffer = TestHandles::graph<GraphBufferTag>(index, version);
                    modeled.begin = access.buffer_range.offset;
                    modeled.end = access.buffer_range.size == WHOLE_SIZE ? resource.size : access.buffer_range.offset + access.buffer_range.size;
                    if (access.mode == AccessMode::READ)
                    {
                        builder.read(buffer, access.state, access.buffer_range);
                    }
                    else if (access.mode == AccessMode::WRITE)
                    {
                        written = builder.write(buffer, access.state, access.buffer_range).version();
                    }
                    else
                    {
                        written = builder.read_write(buffer, access.state, access.buffer_range).version();
                    }
                }
                if (access.mode != AccessMode::READ)
                {
                    versions[access.resource].push_back(written);
                }
                accesses.push_back(modeled);
            }
        };
        const auto add = [&]<PassKind Kind>()
        {
            if constexpr (Kind == PassKind::HOST)
            {
                passes.push_back(graph.add_pass<Kind>(pass.name, setup, [](PassContext&) {}));
            }
            else
            {
                passes.push_back(graph.add_pass<Kind>(pass.name, setup, [](PassContext&, auto&) {}));
            }
        };
        switch (pass.kind)
        {
            case PassKind::RASTER:
                add.template operator()<PassKind::RASTER>();
                break;
            case PassKind::GRAPHICS:
                add.template operator()<PassKind::GRAPHICS>();
                break;
            case PassKind::COMPUTE:
                add.template operator()<PassKind::COMPUTE>();
                break;
            case PassKind::ASYNC_COMPUTE:
                add.template operator()<PassKind::ASYNC_COMPUTE>();
                break;
            case PassKind::TRANSFER:
                add.template operator()<PassKind::TRANSFER>();
                break;
            case PassKind::ASYNC_TRANSFER:
                add.template operator()<PassKind::ASYNC_TRANSFER>();
                break;
            case PassKind::RAY_TRACING:
                add.template operator()<PassKind::RAY_TRACING>();
                break;
            case PassKind::HOST:
                add.template operator()<PassKind::HOST>();
                break;
        }
        model.passes.push_back(std::move(accesses));
        model.kinds.push_back(pass.kind);
        model.side_effects.push_back(pass.side_effect);
        model.depends_on.push_back(pass.depends_on);
    }
    return model;
}

// ================================================================================================= reference scheduler

/// What the reference finds: dependency edges between declared passes, the passes kept, cycles, reads of nothing.
struct Reference
{
    std::set<std::pair<std::uint32_t, std::uint32_t>> edges{}; ///< Must-precede pairs (declared passes).
    std::set<std::pair<std::uint32_t, std::uint32_t>> data{};  ///< Data dependencies among them.
    std::vector<bool> kept{};
    bool cycle = false;
    bool read_before_write = false;
};

/// The cells (mip level × layer, or byte) an access covers: textures by cell index, buffers by bytes (begin, end).
inline auto
reference(const GraphModel& model,
          bool culling) -> Reference
{
    Reference result{};
    const std::size_t pass_count = model.passes.size();

    // Every cell of every resource: the accesses touching it, in declaration order (pass, access).
    struct Touch
    {
        std::uint32_t pass;
        const ModelAccess* access;
    };
    std::map<std::pair<std::uint32_t, std::uint64_t>, std::vector<Touch>> cells;
    for (std::uint32_t pass = 0; pass < pass_count; ++pass)
    {
        for (const ModelAccess& access : model.passes[pass])
        {
            const ModelResource& resource = model.resources[access.resource];
            if (resource.kind == GraphResourceKind::TEXTURE)
            {
                for (std::uint32_t level = access.range.base_mip_level; level < access.range.base_mip_level + access.range.mip_level_count; ++level)
                {
                    for (std::uint32_t layer = access.range.base_array_layer; layer < access.range.base_array_layer + access.range.array_layer_count; ++layer)
                    {
                        cells[{access.resource, std::uint64_t{level} * resource.layers + layer}].push_back({pass, &access});
                    }
                }
            }
            else
            {
                // Bytes in steps of 64 (the generator's ranges are multiples of 64).
                for (std::uint64_t byte = access.begin; byte < access.end; byte += 64)
                {
                    cells[{access.resource, byte}].push_back({pass, &access});
                }
            }
        }
    }

    // Per cell: each read's producer (latest write whose version made is at most the version read) and next write.
    for (const auto& [cell, touches] : cells)
    {
        const ModelResource& resource = model.resources[cell.first];
        for (const Touch& reader : touches)
        {
            if (reader.access->mode == AccessMode::WRITE)
            {
                continue;
            }
            const Touch* producer = nullptr;
            const Touch* next = nullptr;
            for (const Touch& writer : touches)
            {
                if (writer.access->mode == AccessMode::READ)
                {
                    continue;
                }
                const std::uint32_t made = writer.access->version + 1;
                if (made <= reader.access->version && (producer == nullptr || made > producer->access->version + 1))
                {
                    producer = &writer;
                }
                if (made > reader.access->version && writer.pass != reader.pass && (next == nullptr || made < next->access->version + 1))
                {
                    next = &writer;
                }
            }
            if (producer != nullptr && producer->pass != reader.pass)
            {
                result.edges.insert({producer->pass, reader.pass});
                result.data.insert({producer->pass, reader.pass});
            }
            if (producer == nullptr &&
                (resource.lifetime == ResourceLifetime::TRANSIENT || resource.lifetime == ResourceLifetime::HISTORY_CURRENT ||
                 (resource.lifetime == ResourceLifetime::IMPORTED && resource.kind == GraphResourceKind::TEXTURE &&
                  resource.initial_state == ResourceState::UNDEFINED)))
            {
                result.read_before_write = true;
            }
            if (next != nullptr)
            {
                result.edges.insert({reader.pass, next->pass});
            }
        }
        // Writes in version order.
        std::vector<const Touch*> writes;
        for (const Touch& writer : touches)
        {
            if (writer.access->mode != AccessMode::READ)
            {
                writes.push_back(&writer);
            }
        }
        std::ranges::sort(writes, {}, [](const Touch* touch) { return touch->access->version; });
        for (std::size_t index = 1; index < writes.size(); ++index)
        {
            if (writes[index - 1]->pass != writes[index]->pass)
            {
                result.edges.insert({writes[index - 1]->pass, writes[index]->pass});
            }
        }
    }
    for (std::uint32_t pass = 0; pass < pass_count; ++pass)
    {
        for (const std::uint32_t dependency : model.depends_on[pass])
        {
            result.edges.insert({dependency, pass});
        }
    }

    // Cycles: a depth-first search over the edges.
    std::vector<std::vector<std::uint32_t>> outgoing(pass_count);
    for (const auto& [from, to] : result.edges)
    {
        outgoing[from].push_back(to);
    }
    std::vector<std::uint8_t> mark(pass_count, 0);
    std::function<void(std::uint32_t)> visit = [&](std::uint32_t pass)
    {
        mark[pass] = 1;
        for (const std::uint32_t next : outgoing[pass])
        {
            if (mark[next] == 1)
            {
                result.cycle = true;
            }
            else if (mark[next] == 0)
            {
                visit(next);
            }
        }
        mark[pass] = 2;
    };
    for (std::uint32_t pass = 0; pass < pass_count; ++pass)
    {
        if (mark[pass] == 0)
        {
            visit(pass);
        }
    }

    // Culling: side effects, host passes and the last writers of imported and history cells, then what they read.
    result.kept.assign(pass_count, !culling);
    if (culling)
    {
        std::vector<std::uint32_t> work;
        const auto keep = [&](std::uint32_t pass)
        {
            if (!result.kept[pass])
            {
                result.kept[pass] = true;
                work.push_back(pass);
            }
        };
        for (std::uint32_t pass = 0; pass < pass_count; ++pass)
        {
            if (model.side_effects[pass] || model.kinds[pass] == PassKind::HOST)
            {
                keep(pass);
            }
        }
        for (const auto& [cell, touches] : cells)
        {
            const ResourceLifetime lifetime = model.resources[cell.first].lifetime;
            if (lifetime != ResourceLifetime::IMPORTED && lifetime != ResourceLifetime::HISTORY_CURRENT)
            {
                continue;
            }
            const Touch* last = nullptr;
            for (const Touch& touch : touches)
            {
                if (touch.access->mode != AccessMode::READ && (last == nullptr || touch.access->version > last->access->version))
                {
                    last = &touch;
                }
            }
            if (last != nullptr)
            {
                keep(last->pass);
            }
        }
        while (!work.empty())
        {
            const std::uint32_t pass = work.back();
            work.pop_back();
            for (const auto& [from, to] : result.data)
            {
                if (to == pass)
                {
                    keep(from);
                }
            }
        }
    }
    return result;
}

// ================================================================================================= hazard checker

namespace detail
{

constexpr std::uint32_t NONE = ~0U;

constexpr auto
covers_stages(PipelineStage scope,
              PipelineStage stages) noexcept -> bool
{
    return has_any(scope, PipelineStage::ALL_COMMANDS) || has_all(scope, stages);
}

constexpr auto
intersects(PipelineStage first,
           PipelineStage second) noexcept -> bool
{
    return has_any(first, PipelineStage::ALL_COMMANDS) || has_any(second, PipelineStage::ALL_COMMANDS) || has_any(first, second);
}

constexpr MemoryAccess WRITES = MemoryAccess::SHADER_STORAGE_WRITE | MemoryAccess::COLOR_ATTACHMENT_WRITE |
                                MemoryAccess::DEPTH_STENCIL_ATTACHMENT_WRITE | MemoryAccess::TRANSFER_WRITE | MemoryAccess::HOST_WRITE |
                                MemoryAccess::MEMORY_WRITE | MemoryAccess::ACCELERATION_STRUCTURE_WRITE;

constexpr auto
covers_access(MemoryAccess scope,
              MemoryAccess access) noexcept -> bool
{
    return has_all(scope, access) || (has_any(scope, MemoryAccess::MEMORY_READ) && is_empty(access & WRITES));
}

/// A prior access (or layout transition) later accesses must be ordered after.
struct Tracked
{
    std::uint32_t position = NONE;   // NONE: before the frame
    std::uint32_t queue = 0;
    PipelineStage stages = PipelineStage::NONE;
    MemoryAccess writes = MemoryAccess::NONE;
    bool write = false;
    PipelineStage waited = PipelineStage::NONE;
    MemoryAccess visible = MemoryAccess::NONE;
    bool available = false;
};

} // namespace detail

/// Replays @p plan over @p model, cell by cell, and returns every problem found (empty: the plan is correct).
inline auto
check_plan(const GraphModel& model,
           const CompiledGraph& plan,
           const GraphTestDevice& device) -> std::vector<std::string>
{
    using namespace detail;
    std::vector<std::string> problems;
    const auto problem = [&problems](std::string text)
    {
        if (problems.size() < 40)
        {
            problems.push_back(std::move(text));
        }
    };

    // Positions of declared passes; the queue and batch of each position.
    std::vector<std::uint32_t> position_of(model.passes.size(), NONE);
    for (std::uint32_t position = 0; position < plan.passes.size(); ++position)
    {
        position_of[plan.passes[position].declared] = position;
    }
    const auto queue_of = [&](std::uint32_t position) { return static_cast<std::uint32_t>(std::to_underlying(plan.passes[position].queue)); };
    const auto family_of = [&](std::uint32_t queue) { return device.family(static_cast<PassQueue>(queue)); };

    // Batches: each GPU pass in exactly one, in order; waits only for earlier batches; what each batch's start is ordered after.
    std::vector<std::array<std::uint32_t, 3>> reach(plan.batches.size(), {0, 0, 0});
    std::array<std::uint32_t, 3> signals{};
    std::array<std::uint32_t, 3> last_batch{NONE, NONE, NONE};
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> batch_with_signal;
    for (std::uint32_t batch = 0; batch < plan.batches.size(); ++batch)
    {
        const PlannedBatch& planned = plan.batches[batch];
        const std::uint32_t queue = static_cast<std::uint32_t>(std::to_underlying(planned.queue));
        if (planned.signal != ++signals[queue])
        {
            problem(std::format("batch {} signals {} on queue {}, expected {}", batch, planned.signal, planned.queue, signals[queue]));
        }
        batch_with_signal[{queue, planned.signal}] = batch;
        std::array<std::uint32_t, 3> start = last_batch[queue] == NONE ? std::array<std::uint32_t, 3>{0, 0, 0} : reach[last_batch[queue]];
        for (const PlannedWait& wait : plan.waits_of(batch))
        {
            if (wait.previous_frame)
            {
                continue;
            }
            const std::uint32_t source_queue = static_cast<std::uint32_t>(std::to_underlying(wait.queue));
            const auto found = batch_with_signal.find({source_queue, wait.value});
            if (found == batch_with_signal.end())
            {
                problem(std::format("batch {} waits for {} on queue {}, which no earlier batch signals", batch, wait.value, wait.queue));
                continue;
            }
            start[source_queue] = std::max(start[source_queue], wait.value);
            for (std::size_t other = 0; other < 3; ++other)
            {
                start[other] = std::max(start[other], reach[found->second][other]);
            }
        }
        reach[batch] = start;
        last_batch[queue] = batch;
        for (const std::uint32_t position : plan.passes_of(batch))
        {
            if (plan.passes[position].batch != batch || plan.passes[position].queue != planned.queue)
            {
                problem(std::format("pass at {} is listed in batch {} but names batch {}", position, batch, plan.passes[position].batch));
            }
        }
    }
    if (plan.batches.empty() || !plan.batches.back().last_of_frame || plan.batches.back().queue != PassQueue::GRAPHICS)
    {
        problem("the last batch is not the graphics queue's frame-end batch");
    }
    else
    {
        for (std::uint32_t queue = 1; queue < 3; ++queue)
        {
            if (reach.back()[queue] < signals[queue])
            {
                problem(std::format("the frame-end batch does not wait for every signal of queue {}", queue));
            }
        }
    }
    const std::uint32_t frame_end = plan.batches.empty() ? 0U : static_cast<std::uint32_t>(plan.batches.size() - 1);
    const auto batch_of_position = [&](std::uint32_t position) { return position == NONE ? frame_end : plan.passes[position].batch; };
    // Whether what ran at position @p from (queue @p from_queue) completed before position @p to's batch started.
    const auto semaphore_before = [&](std::uint32_t from, std::uint32_t from_queue, std::uint32_t to)
    {
        const std::uint32_t source = batch_of_position(from);
        return reach[batch_of_position(to)][from_queue] >= plan.batches[source].signal;
    };

    // Every barrier recorded, with where (position, 0 before / 1 after / 2 frame end) and its event's producer.
    struct Recorded
    {
        const PlannedBarrier* barrier;
        std::uint32_t position;
        std::uint32_t placement;
        std::uint32_t producer;
    };
    std::vector<Recorded> recorded;
    for (std::uint32_t position = 0; position < plan.passes.size(); ++position)
    {
        const PlannedPass& pass = plan.passes[position];
        for (std::uint32_t wait = 0; wait < pass.event_wait_count; ++wait)
        {
            const PlannedEvent& event = plan.events.at(plan.event_waits.at(pass.first_event_wait + wait));
            if (event.consumer != position)
            {
                problem(std::format("an event waited before pass {} names consumer {}", position, event.consumer));
            }
            for (std::uint32_t index = 0; index < event.barrier_count; ++index)
            {
                recorded.push_back({&plan.barriers.at(event.first_barrier + index), position, 0, event.producer});
            }
        }
        for (const PlannedBarrier& barrier : plan.barriers_before(position))
        {
            recorded.push_back({&barrier, position, 0, NONE});
        }
        for (const PlannedBarrier& barrier : plan.barriers_after(position))
        {
            recorded.push_back({&barrier, position, 1, NONE});
        }
    }
    if (!plan.batches.empty())
    {
        const PlannedBatch& last = plan.batches.back();
        for (std::uint32_t index = 0; index < last.end_barrier_count; ++index)
        {
            recorded.push_back({&plan.barriers.at(last.first_end_barrier + index), NONE, 2, NONE});
        }
    }

    // Each resource, cell by cell.
    for (std::uint32_t resource = 0; resource < model.resources.size(); ++resource)
    {
        const ModelResource& declared = model.resources[resource];
        const bool texture = declared.kind == GraphResourceKind::TEXTURE;
        const bool exclusive = plan.resources.at(resource).sharing == SharingMode::EXCLUSIVE;

        // Accesses of kept passes, in plan order; buffer cells from their boundaries.
        struct Use
        {
            std::uint32_t position;
            const ModelAccess* access;
        };
        std::vector<Use> uses;
        std::vector<std::uint64_t> boundaries{0, declared.size};
        for (std::uint32_t pass = 0; pass < model.passes.size(); ++pass)
        {
            for (const ModelAccess& access : model.passes[pass])
            {
                if (access.resource == resource && position_of[pass] != NONE)
                {
                    uses.push_back({position_of[pass], &access});
                    boundaries.push_back(access.begin);
                    boundaries.push_back(access.end);
                }
            }
        }
        std::ranges::stable_sort(uses, {}, &Use::position);
        std::ranges::sort(boundaries);
        boundaries.erase(std::ranges::unique(boundaries).begin(), boundaries.end());
        const std::uint32_t cell_count = texture ? declared.mip_levels * declared.layers : static_cast<std::uint32_t>(boundaries.size() - 1);
        const auto covers_cell = [&](std::uint32_t cell, const TextureRange& range, std::uint64_t begin, std::uint64_t end)
        {
            if (texture)
            {
                const std::uint32_t level = cell / declared.layers;
                const std::uint32_t layer = cell % declared.layers;
                return level >= range.base_mip_level && level < range.base_mip_level + range.mip_level_count && layer >= range.base_array_layer &&
                       layer < range.base_array_layer + range.array_layer_count;
            }
            return boundaries[cell] >= begin && boundaries[cell + 1] <= end;
        };
        const auto barrier_covers = [&](std::uint32_t cell, const PlannedBarrier& barrier)
        {
            if (texture)
            {
                return covers_cell(cell, barrier.texture_range, 0, 0);
            }
            const std::uint64_t end = barrier.buffer_range.size == WHOLE_SIZE ? declared.size : barrier.buffer_range.offset + barrier.buffer_range.size;
            if (boundaries[cell] < end && barrier.buffer_range.offset < boundaries[cell + 1] &&
                !(boundaries[cell] >= barrier.buffer_range.offset && boundaries[cell + 1] <= end))
            {
                return false; // a barrier never splits a cell (reported below as uncovered if needed)
            }
            return boundaries[cell] >= barrier.buffer_range.offset && boundaries[cell + 1] <= end;
        };

        for (std::uint32_t cell = 0; cell < cell_count; ++cell)
        {
            const std::string where = std::format("'{}' cell {}", plan.resources[resource].name, cell);

            // The cell before the frame.
            ImageLayout layout = ImageLayout::UNDEFINED;
            bool valid = false;
            std::uint32_t owner = NONE; // family
            std::optional<Tracked> pending_write{};
            std::vector<Tracked> pending_reads;
            struct Transit
            {
                std::uint32_t position;
                std::uint32_t from;
                std::uint32_t to;
                ImageLayout old_layout;
                ImageLayout new_layout;
            };
            std::optional<Transit> transit{};
            if (declared.lifetime == ResourceLifetime::IMPORTED)
            {
                const ResourceStateSynchronization& initial = resource_state_synchronization(declared.initial_state);
                layout = texture ? initial.layout : ImageLayout::UNDEFINED;
                valid = !texture || declared.initial_state != ResourceState::UNDEFINED;
                owner = device.family(declared.initial_queue);
            }
            else if (declared.lifetime == ResourceLifetime::HISTORY_PREVIOUS)
            {
                valid = declared.previous_valid;
                layout = ImageLayout::UNDEFINED; // the checker does not know last frame's layout: barriers are trusted there
            }
            bool layout_known = declared.lifetime != ResourceLifetime::HISTORY_PREVIOUS || !declared.previous_valid;
            bool first_barrier = true;
            const bool aliased = !plan.resources[resource].aliases.empty();

            // Orders a pending access before something at position @p position on queue @p queue (stages @p stages).
            const auto ordered = [&](const Tracked& prior, std::uint32_t position, std::uint32_t queue, PipelineStage stages, MemoryAccess access,
                                     bool visibility)
            {
                if (prior.position == NONE)
                {
                    return true;
                }
                if (prior.queue == queue)
                {
                    if (!covers_stages(prior.waited, stages))
                    {
                        return false;
                    }
                    return !visibility || !prior.write || is_empty(prior.writes) || (prior.available && covers_access(prior.visible, access));
                }
                return semaphore_before(prior.position, prior.queue, position);
            };

            // Merge barriers and uses of this cell in execution order.
            std::size_t next_use = 0;
            const auto apply_barrier = [&](const Recorded& entry)
            {
                const PlannedBarrier& barrier = *entry.barrier;
                const std::uint32_t queue = entry.placement == 2 ? 0U : queue_of(entry.position);
                const std::uint32_t at = entry.position;

                // The barrier's first scope takes the pending accesses of its queue that came before it.
                const auto chain = [&](Tracked& prior)
                {
                    if (prior.position != NONE && prior.queue != queue)
                    {
                        // Another queue's access: covered when a semaphore orders it before the barrier.
                        return entry.placement == 2 ? semaphore_before(prior.position, prior.queue, NONE)
                                                    : semaphore_before(prior.position, prior.queue, at);
                    }
                    if (prior.position != NONE && entry.placement != 2)
                    {
                        const std::uint32_t limit = entry.producer != NONE ? entry.producer : at;
                        if (entry.placement == 0 ? prior.position > limit || (entry.producer == NONE && prior.position == at)
                                                 : prior.position > at)
                        {
                            return false;
                        }
                    }
                    if (covers_stages(barrier.source_stages, prior.stages) || (prior.position != NONE && intersects(prior.waited, barrier.source_stages)))
                    {
                        prior.waited |= barrier.destination_stages;
                        if (prior.write && has_all(barrier.source_access, prior.writes))
                        {
                            prior.available = true;
                        }
                        if (prior.available || !prior.write)
                        {
                            prior.visible |= barrier.destination_access;
                        }
                        return true;
                    }
                    return false;
                };
                bool covered = true;
                if (pending_write)
                {
                    covered = chain(*pending_write) && covered;
                }
                for (Tracked& read : pending_reads)
                {
                    covered = chain(read) && covered;
                }

                const bool release = barrier.role == BarrierRole::RELEASE;
                const bool acquire = barrier.role == BarrierRole::ACQUIRE;
                if (release)
                {
                    if (!covered)
                    {
                        problem(std::format("{}: the release before position {} does not cover the accesses before it", where, at));
                    }
                    if (texture && layout_known && barrier.old_layout != layout && barrier.old_layout != ImageLayout::UNDEFINED)
                    {
                        problem(std::format("{}: release expects {} but the cell is in {}", where, barrier.old_layout, layout));
                    }
                    transit = Transit{at, barrier.source_queue ? device.family(static_cast<PassQueue>(*barrier.source_queue)) : 0U,
                                      barrier.destination_queue ? device.family(static_cast<PassQueue>(*barrier.destination_queue)) : 0U,
                                      barrier.old_layout, barrier.new_layout};
                    if (owner != NONE && exclusive && owner != transit->from)
                    {
                        problem(std::format("{}: released by family {} while family {} owns it", where, transit->from, owner));
                    }
                    if (barrier.old_layout == ImageLayout::UNDEFINED && texture)
                    {
                        valid = false;
                    }
                    layout = barrier.new_layout;
                    layout_known = true;
                    return;
                }
                if (acquire)
                {
                    if (!transit)
                    {
                        problem(std::format("{}: acquired at position {} without a release", where, at));
                        return;
                    }
                    if (transit->old_layout != barrier.old_layout || transit->new_layout != barrier.new_layout)
                    {
                        problem(std::format("{}: the acquire's layouts differ from the release's", where));
                    }
                    if (entry.placement != 2 && transit->position != NONE && !semaphore_before(transit->position, queue_of(transit->position), at))
                    {
                        problem(std::format("{}: the acquire at {} is not ordered after the release at {}", where, at, transit->position));
                    }
                    if (entry.placement == 2 && transit->position != NONE && !semaphore_before(transit->position, queue_of(transit->position), NONE))
                    {
                        problem(std::format("{}: the frame-end acquire is not ordered after the release at {}", where, transit->position));
                    }
                    owner = transit->to;
                    transit.reset();
                    pending_reads.clear();
                    pending_write = Tracked{.position = at == NONE ? NONE - 1 : at, .queue = queue, .stages = barrier.destination_stages,
                                            .writes = MemoryAccess::NONE, .write = true, .waited = barrier.destination_stages,
                                            .visible = barrier.destination_access, .available = true};
                    if (at == NONE)
                    {
                        pending_write.reset();
                    }
                    return;
                }

                // Layouts: a barrier names the layout the cell is in (or discards it); a transition is a write that must be
                // ordered after every pending access.
                if (texture)
                {
                    if (layout_known && barrier.old_layout != ImageLayout::UNDEFINED && barrier.old_layout != layout)
                    {
                        problem(std::format("{}: a barrier before position {} expects {} but the cell is in {}", where, at, barrier.old_layout, layout));
                    }
                    if (barrier.aspects != format_aspects(declared.format))
                    {
                        problem(std::format("{}: a barrier names aspects {} of a {} texture", where, barrier.aspects, declared.format));
                    }
                }
                const bool transition = texture && barrier.old_layout != barrier.new_layout;
                if (transition)
                {
                    const auto before_transition = [&](const Tracked& prior)
                    {
                        if (prior.position == NONE)
                        {
                            return true;
                        }
                        if (prior.queue == queue)
                        {
                            return covers_stages(barrier.source_stages, prior.stages) || intersects(prior.waited, barrier.source_stages);
                        }
                        return semaphore_before(prior.position, prior.queue, at);
                    };
                    if (pending_write && !before_transition(*pending_write))
                    {
                        problem(std::format("{}: the transition before position {} races with the write at {}", where, at, pending_write->position));
                    }
                    for (const Tracked& read : pending_reads)
                    {
                        if (!before_transition(read))
                        {
                            problem(std::format("{}: the transition before position {} races with the read at {}", where, at, read.position));
                        }
                    }
                    if (barrier.old_layout == ImageLayout::UNDEFINED)
                    {
                        valid = false;
                    }
                    layout = barrier.new_layout;
                    layout_known = true;
                    pending_reads.clear();
                    pending_write = Tracked{.position = at, .queue = queue, .stages = barrier.destination_stages, .writes = MemoryAccess::NONE,
                                            .write = true, .waited = barrier.destination_stages, .visible = barrier.destination_access,
                                            .available = true};
                    if (entry.placement == 2)
                    {
                        pending_write.reset();
                    }
                }
                if (first_barrier && aliased && barrier.role != BarrierRole::ALIASING && declared.lifetime == ResourceLifetime::TRANSIENT)
                {
                    problem(std::format("{}: the first barrier of an aliased transient is {}, not ALIASING", where, barrier.role));
                }
                first_barrier = false;
            };

            std::size_t next_barrier = 0;
            std::vector<const Recorded*> cell_barriers;
            for (const Recorded& entry : recorded)
            {
                if (entry.barrier->resource == resource && barrier_covers(cell, *entry.barrier))
                {
                    cell_barriers.push_back(&entry);
                }
            }
            const auto entry_order = [](const Recorded* entry) -> std::pair<std::uint64_t, std::uint32_t>
            {
                if (entry->placement == 2)
                {
                    return {~0ULL, 0};
                }
                return {std::uint64_t{entry->position} * 2 + entry->placement, 0};
            };
            std::ranges::stable_sort(cell_barriers, {}, entry_order);

            const auto apply_use = [&](const Use& use)
            {
                const ModelAccess& access = *use.access;
                if (!covers_cell(cell, access.range, access.begin, access.end))
                {
                    return;
                }
                const PassQueue pass_queue = plan.passes[use.position].queue;
                if (pass_queue == PassQueue::HOST)
                {
                    valid = true;
                    return;
                }
                const std::uint32_t queue = queue_of(use.position);
                const ResourceStateSynchronization& synchronization = resource_state_synchronization(access.state);
                const bool needs = access.mode != AccessMode::WRITE;
                const bool writes = access.mode != AccessMode::READ;
                if (texture && layout_known && layout != synchronization.layout)
                {
                    problem(std::format("{}: pass at {} accesses it in {} but it is in {}", where, use.position, synchronization.layout, layout));
                }
                if (texture && !layout_known)
                {
                    layout = synchronization.layout;
                    layout_known = true;
                }
                if (transit)
                {
                    problem(std::format("{}: pass at {} uses it between a release and its acquire", where, use.position));
                }
                if (exclusive && needs && valid && owner != NONE && owner != family_of(queue))
                {
                    problem(std::format("{}: pass at {} (family {}) reads it while family {} owns it", where, use.position, family_of(queue), owner));
                }
                if (needs && !valid && declared.lifetime != ResourceLifetime::HISTORY_PREVIOUS)
                {
                    problem(std::format("{}: pass at {} reads contents a barrier discarded (or never written)", where, use.position));
                }
                if (writes)
                {
                    if (pending_write && !ordered(*pending_write, use.position, queue, synchronization.stages, synchronization.access, false))
                    {
                        problem(std::format("{}: write at {} is not ordered after the write at {}", where, use.position, pending_write->position));
                    }
                    for (const Tracked& read : pending_reads)
                    {
                        if (!ordered(read, use.position, queue, synchronization.stages, synchronization.access, false))
                        {
                            problem(std::format("{}: write at {} is not ordered after the read at {}", where, use.position, read.position));
                        }
                    }
                }
                if (needs && pending_write && !ordered(*pending_write, use.position, queue, synchronization.stages, synchronization.access, true))
                {
                    problem(std::format("{}: read at {} does not see the write at {}", where, use.position, pending_write->position));
                }
                const Tracked self{.position = use.position, .queue = queue, .stages = synchronization.stages,
                                   .writes = synchronization.access & WRITES, .write = writes};
                if (writes)
                {
                    pending_write = self;
                    pending_reads.clear();
                    valid = true;
                    owner = family_of(queue);
                }
                else
                {
                    pending_reads.push_back(self);
                    if (owner == NONE)
                    {
                        owner = family_of(queue);
                    }
                }
            };

            // Execution order: before-barriers, the use, after-barriers, position by position; frame-end barriers last.
            for (std::uint32_t position = 0; position < plan.passes.size(); ++position)
            {
                while (next_barrier < cell_barriers.size() && cell_barriers[next_barrier]->placement == 0 &&
                       cell_barriers[next_barrier]->position == position)
                {
                    apply_barrier(*cell_barriers[next_barrier++]);
                }
                while (next_use < uses.size() && uses[next_use].position == position)
                {
                    apply_use(uses[next_use++]);
                }
                while (next_barrier < cell_barriers.size() && cell_barriers[next_barrier]->placement == 1 &&
                       cell_barriers[next_barrier]->position == position)
                {
                    apply_barrier(*cell_barriers[next_barrier++]);
                }
            }
            while (next_barrier < cell_barriers.size())
            {
                apply_barrier(*cell_barriers[next_barrier++]);
            }
            if (transit)
            {
                problem(std::format("{}: released and never acquired", where));
            }

            // Imported resources end in their final state; history textures in one layout (the next frame starts there).
            if (declared.lifetime == ResourceLifetime::IMPORTED && declared.final_state != ResourceState::UNDEFINED && texture)
            {
                const ImageLayout final_layout = resource_state_synchronization(declared.final_state).layout;
                if (layout != final_layout)
                {
                    problem(std::format("{}: ends the frame in {}, not {}", where, layout, final_layout));
                }
            }
            if (declared.lifetime == ResourceLifetime::HISTORY_CURRENT && texture && plan.resources[resource].used &&
                layout != plan.resources[resource].final_layout)
            {
                problem(std::format("{}: a history texture's cell ends in {}, not in the resource's final layout {}", where, layout,
                                    plan.resources[resource].final_layout));
            }
        }
    }

    // Aliasing: transients sharing memory are used one entirely before the other.
    const auto before = [&](std::uint32_t from, std::uint32_t to)
    {
        if (from >= to)
        {
            return false;
        }
        if (plan.passes[from].queue == plan.passes[to].queue)
        {
            return true; // with the aliasing barrier, checked above
        }
        return semaphore_before(from, queue_of(from), to);
    };
    std::vector<std::vector<std::uint32_t>> uses_of(model.resources.size());
    for (std::uint32_t pass = 0; pass < model.passes.size(); ++pass)
    {
        for (const ModelAccess& access : model.passes[pass])
        {
            if (position_of[pass] != NONE)
            {
                uses_of[access.resource].push_back(position_of[pass]);
            }
        }
    }
    for (std::uint32_t first = 0; first < plan.resources.size(); ++first)
    {
        for (std::uint32_t second = first + 1; second < plan.resources.size(); ++second)
        {
            const PlannedResource& a = plan.resources[first];
            const PlannedResource& b = plan.resources[second];
            if (a.heap == PlannedResource::NO_HEAP || a.heap != b.heap || a.offset + a.size <= b.offset || b.offset + b.size <= a.offset)
            {
                continue;
            }
            const auto all_before = [&](std::uint32_t x, std::uint32_t y)
            {
                for (const std::uint32_t from : uses_of[x])
                {
                    for (const std::uint32_t to : uses_of[y])
                    {
                        if (!before(from, to))
                        {
                            return false;
                        }
                    }
                }
                return true;
            };
            if (!all_before(first, second) && !all_before(second, first))
            {
                problem(std::format("'{}' and '{}' share memory while in use at the same time", a.name, b.name));
            }
        }
    }
    return problems;
}

/// The described graph in words (for failure reports).
inline auto
describe_spec(const GraphSpec& spec) -> std::string
{
    std::string text;
    for (std::uint32_t index = 0; index < spec.resources.size(); ++index)
    {
        const SpecResource& resource = spec.resources[index];
        text += std::format("  r{} '{}' {} {}{}\n", index, resource.name, resource.kind, resource.lifetime,
                            resource.kind == GraphResourceKind::TEXTURE ? std::format(" {} mips {} layers {}", resource.format, resource.mip_levels, resource.layers)
                                                                        : std::format(" {} bytes", resource.size));
    }
    for (std::uint32_t index = 0; index < spec.passes.size(); ++index)
    {
        const SpecPass& pass = spec.passes[index];
        text += std::format("  '{}' {}{}:", pass.name, pass.kind, pass.side_effect ? " (side effect)" : "");
        for (const SpecAccess& access : pass.accesses)
        {
            text += std::format(" [r{} {} {}", access.resource, access.mode, access.state);
            if (spec.resources[access.resource].kind == GraphResourceKind::TEXTURE)
            {
                text += std::format(" mips {}+{} layers {}+{}", access.range.base_mip_level, access.range.mip_level_count, access.range.base_array_layer,
                                    access.range.array_layer_count);
            }
            else
            {
                text += std::format(" bytes {}+{}", access.buffer_range.offset, access.buffer_range.size);
            }
            text += std::format("{}{}]", access.stale ? " stale" : "", access.previous ? " previous" : "");
        }
        for (const std::uint32_t dependency : pass.depends_on)
        {
            text += std::format(" after {}", dependency);
        }
        text += '\n';
    }
    return text;
}

/// The plan in words: passes with their barriers, events and attachments, batches with their waits (for failure reports).
inline auto
describe_plan(const CompiledGraph& plan) -> std::string
{
    std::string text;
    const auto barrier_text = [&](const PlannedBarrier& barrier)
    {
        std::string range = plan.resources[barrier.resource].kind == GraphResourceKind::BUFFER
                                ? std::format("bytes {}+{}", barrier.buffer_range.offset, barrier.buffer_range.size)
                                : std::format("mips {}+{} layers {}+{}", barrier.texture_range.base_mip_level, barrier.texture_range.mip_level_count,
                                              barrier.texture_range.base_array_layer, barrier.texture_range.array_layer_count);
        return std::format("      {} '{}' {}: {} {} -> {} {}, {} -> {}{}\n", barrier.role, plan.resources[barrier.resource].name, range,
                           barrier.source_stages, barrier.source_access, barrier.destination_stages, barrier.destination_access,
                           barrier.old_layout, barrier.new_layout,
                           barrier.source_queue ? std::format(" (queues {} -> {})", *barrier.source_queue, barrier.destination_queue.value_or(QueueType::GRAPHICS)) : "");
    };
    for (std::uint32_t position = 0; position < plan.passes.size(); ++position)
    {
        const PlannedPass& pass = plan.passes[position];
        text += std::format("  {}. '{}' {} on {} batch {}\n", position, pass.name, pass.kind, pass.queue, pass.batch);
        for (std::uint32_t wait = 0; wait < pass.event_wait_count; ++wait)
        {
            const PlannedEvent& event = plan.events[plan.event_waits[pass.first_event_wait + wait]];
            text += std::format("    event from {}:\n", event.producer);
            for (std::uint32_t index = 0; index < event.barrier_count; ++index)
            {
                text += barrier_text(plan.barriers[event.first_barrier + index]);
            }
        }
        if (!plan.barriers_before(position).empty())
        {
            text += "    before:\n";
            for (const PlannedBarrier& barrier : plan.barriers_before(position))
            {
                text += barrier_text(barrier);
            }
        }
        if (!plan.barriers_after(position).empty())
        {
            text += "    after:\n";
            for (const PlannedBarrier& barrier : plan.barriers_after(position))
            {
                text += barrier_text(barrier);
            }
        }
    }
    for (std::uint32_t batch = 0; batch < plan.batches.size(); ++batch)
    {
        const PlannedBatch& planned = plan.batches[batch];
        text += std::format("  batch {} on {} signals {}{}:", batch, planned.queue, planned.signal, planned.last_of_frame ? " (frame end)" : "");
        for (const PlannedWait& wait : plan.waits_of(batch))
        {
            text += std::format(" waits {} {}{}", wait.queue, wait.value, wait.previous_frame ? " (previous frame)" : "");
        }
        text += '\n';
        for (std::uint32_t index = 0; index < planned.end_barrier_count; ++index)
        {
            text += barrier_text(plan.barriers[planned.first_end_barrier + index]);
        }
    }
    return text;
}

// ================================================================================================= random graphs

/// Switches of a random graph.
struct RandomGraphSettings
{
    std::uint32_t passes = 12;
    bool stale_reads = false;
    bool host_pass = true;
    bool history = false;
};

/// A random valid graph (reads only what was written, no access conflicts within a pass).
inline auto
random_graph(std::mt19937& random,
             const RandomGraphSettings& settings) -> GraphSpec
{
    GraphSpec spec{};
    const auto chance = [&random](double probability) { return std::uniform_real_distribution<double>{0.0, 1.0}(random) < probability; };
    const auto pick = [&random](std::size_t count) { return std::uniform_int_distribution<std::size_t>{0, count - 1}(random); };

    // Resources: color textures with mips and layers, one depth texture, buffers, an import of each, a host buffer, history.
    const std::uint32_t colors = 3 + static_cast<std::uint32_t>(pick(3));
    for (std::uint32_t index = 0; index < colors; ++index)
    {
        spec.resources.push_back({.kind = GraphResourceKind::TEXTURE,
                                  .format = Format::R8G8B8A8_UNORM,
                                  .mip_levels = 1 + static_cast<std::uint32_t>(pick(3)),
                                  .layers = 1 + static_cast<std::uint32_t>(pick(2)),
                                  .name = std::format("color {}", index)});
    }
    const std::uint32_t depth = static_cast<std::uint32_t>(spec.resources.size());
    spec.resources.push_back({.kind = GraphResourceKind::TEXTURE, .format = Format::D32_SFLOAT, .name = "depth"});
    const std::uint32_t first_buffer = static_cast<std::uint32_t>(spec.resources.size());
    const std::uint32_t buffers = 2 + static_cast<std::uint32_t>(pick(3));
    for (std::uint32_t index = 0; index < buffers; ++index)
    {
        spec.resources.push_back({.kind = GraphResourceKind::BUFFER, .size = 1024, .name = std::format("buffer {}", index)});
    }
    const std::uint32_t imported_texture = static_cast<std::uint32_t>(spec.resources.size());
    spec.resources.push_back({.kind = GraphResourceKind::TEXTURE,
                              .lifetime = ResourceLifetime::IMPORTED,
                              .format = Format::R8G8B8A8_UNORM,
                              .initial_state = chance(0.5) ? ResourceState::UNDEFINED : ResourceState::FRAGMENT_SHADER_SAMPLED_READ,
                              .final_state = chance(0.5) ? ResourceState::UNDEFINED : ResourceState::SHADER_SAMPLED_READ,
                              .sharing = chance(0.5) ? SharingMode::CONCURRENT : SharingMode::EXCLUSIVE,
                              .name = "imported texture"});
    const std::uint32_t imported_buffer = static_cast<std::uint32_t>(spec.resources.size());
    spec.resources.push_back({.kind = GraphResourceKind::BUFFER,
                              .lifetime = ResourceLifetime::IMPORTED,
                              .size = 1024,
                              .initial_state = ResourceState::COMPUTE_SHADER_STORAGE_READ,
                              .sharing = chance(0.5) ? SharingMode::CONCURRENT : SharingMode::EXCLUSIVE,
                              .name = "imported buffer"});
    const std::uint32_t host_buffer = static_cast<std::uint32_t>(spec.resources.size());
    spec.resources.push_back({.kind = GraphResourceKind::BUFFER, .size = 512, .location = MemoryLocation::HOST_UPLOAD, .name = "host buffer"});
    std::uint32_t history = ~0U;
    if (settings.history)
    {
        history = static_cast<std::uint32_t>(spec.resources.size());
        spec.resources.push_back({.kind = GraphResourceKind::TEXTURE, .lifetime = ResourceLifetime::HISTORY_CURRENT, .name = "history"});
    }

    // Written cells (textures: mip × layer; buffers: 64-byte blocks), with the versions that wrote them.
    std::vector<std::vector<bool>> written(spec.resources.size());
    std::vector<std::uint32_t> writes(spec.resources.size(), 0);
    for (std::uint32_t index = 0; index < spec.resources.size(); ++index)
    {
        const SpecResource& resource = spec.resources[index];
        const std::size_t cells = resource.kind == GraphResourceKind::TEXTURE ? resource.mip_levels * resource.layers : resource.size / 64;
        // Imported resources hold contents, except textures imported in the UNDEFINED state.
        written[index].assign(cells, resource.lifetime == ResourceLifetime::IMPORTED &&
                                         (resource.kind == GraphResourceKind::BUFFER || resource.initial_state != ResourceState::UNDEFINED));
    }
    const auto texture_cells = [&](std::uint32_t resource, const TextureRange& range)
    {
        const SpecResource& declared = spec.resources[resource];
        const TextureRange resolved = range.resolved(declared.mip_levels, declared.layers);
        std::vector<std::size_t> cells;
        for (std::uint32_t level = resolved.base_mip_level; level < resolved.base_mip_level + resolved.mip_level_count; ++level)
        {
            for (std::uint32_t layer = resolved.base_array_layer; layer < resolved.base_array_layer + resolved.array_layer_count; ++layer)
            {
                cells.push_back(std::size_t{level} * declared.layers + layer);
            }
        }
        return cells;
    };
    const auto all_written = [&](std::uint32_t resource, const std::vector<std::size_t>& cells)
    {
        return std::ranges::all_of(cells, [&](std::size_t cell) { return written[resource][cell]; });
    };
    const auto buffer_cells = [](const BufferRange& range, std::uint64_t size)
    {
        std::vector<std::size_t> cells;
        const std::uint64_t end = range.size == WHOLE_SIZE ? size : range.offset + range.size;
        for (std::uint64_t byte = range.offset; byte < end; byte += 64)
        {
            cells.push_back(static_cast<std::size_t>(byte / 64));
        }
        return cells;
    };
    const auto random_texture_range = [&](std::uint32_t resource)
    {
        const SpecResource& declared = spec.resources[resource];
        const std::uint32_t level = static_cast<std::uint32_t>(pick(declared.mip_levels));
        if (declared.layers > 1 && chance(0.4))
        {
            return TextureRange::subresource(level, static_cast<std::uint32_t>(pick(declared.layers)));
        }
        return chance(0.2) ? TextureRange::all() : TextureRange::mip(level);
    };
    const auto random_buffer_range = [&](std::uint32_t resource)
    {
        const std::uint64_t half = spec.resources[resource].size / 2;
        switch (pick(3))
        {
            case 0:
                return BufferRange{.offset = 0, .size = half};
            case 1:
                return BufferRange{.offset = half, .size = half};
            default:
                return BufferRange::whole();
        }
    };

    // An optional host pass first: it uploads the host buffer.
    if (settings.host_pass && chance(0.6))
    {
        spec.passes.push_back({.name = "upload", .kind = PassKind::HOST,
                               .accesses = {{.resource = host_buffer, .mode = AccessMode::WRITE, .state = ResourceState::HOST_WRITE}}});
        std::ranges::fill(written[host_buffer], true);
    }

    const std::array kinds{PassKind::RASTER, PassKind::RASTER, PassKind::COMPUTE, PassKind::ASYNC_COMPUTE, PassKind::ASYNC_COMPUTE,
                           PassKind::TRANSFER, PassKind::ASYNC_TRANSFER, PassKind::GRAPHICS};
    for (std::uint32_t index = 0; index < settings.passes; ++index)
    {
        SpecPass pass{.name = std::format("pass {}", index), .kind = kinds[pick(kinds.size())]};
        pass.side_effect = chance(0.08);
        std::set<std::uint32_t> touched;
        const bool compute_queue = pass.kind == PassKind::ASYNC_COMPUTE;
        const bool transfer_only = pass.kind == PassKind::TRANSFER || pass.kind == PassKind::ASYNC_TRANSFER;
        // Exclusive imports start on the graphics queue: passes that may run on other queues leave them alone (the graph
        // refuses a first read on another family, CONFLICTING_ACCESS, tested by hand).
        const bool async = pass.kind == PassKind::ASYNC_COMPUTE || pass.kind == PassKind::ASYNC_TRANSFER;
        const auto may_touch = [&](std::uint32_t resource)
        { return !async || spec.resources[resource].lifetime != ResourceLifetime::IMPORTED || spec.resources[resource].sharing == SharingMode::CONCURRENT; };
        std::vector<std::pair<std::uint32_t, std::vector<std::size_t>>> pending_writes;

        // Raster passes: color attachments (mip 0, layer 0) and maybe the depth attachment.
        if (pass.kind == PassKind::RASTER)
        {
            const std::uint32_t attachments = 1 + static_cast<std::uint32_t>(pick(2));
            for (std::uint32_t location = 0; location < attachments; ++location)
            {
                std::uint32_t texture = static_cast<std::uint32_t>(pick(colors + 1));
                if (texture == colors)
                {
                    texture = imported_texture;
                }
                if (touched.contains(texture))
                {
                    break;
                }
                const TextureRange range = TextureRange::subresource(0, 0);
                const std::vector<std::size_t> cells = texture_cells(texture, range);
                const bool keep = all_written(texture, cells) && chance(0.4);
                pass.accesses.push_back({.resource = texture,
                                         .mode = keep ? AccessMode::READ_WRITE : AccessMode::WRITE,
                                         .state = keep ? ResourceState::COLOR_ATTACHMENT_READ_WRITE : ResourceState::COLOR_ATTACHMENT_WRITE,
                                         .attachment = AttachmentRole::COLOR,
                                         .location = location,
                                         .load = keep ? LoadKind::KEEP : (chance(0.5) ? LoadKind::CLEAR : LoadKind::DISCARD),
                                         .range = range});
                touched.insert(texture);
                pending_writes.emplace_back(texture, cells);
            }
            if (chance(0.5))
            {
                const std::vector<std::size_t> cells{0};
                const bool written_depth = written[depth][0];
                if (written_depth && chance(0.3))
                {
                    pass.accesses.push_back({.resource = depth, .mode = AccessMode::READ, .state = ResourceState::DEPTH_STENCIL_ATTACHMENT_READ,
                                             .attachment = AttachmentRole::DEPTH_STENCIL, .load = LoadKind::KEEP, .range = TextureRange::mip(0)});
                }
                else
                {
                    const bool keep = written_depth && chance(0.5);
                    pass.accesses.push_back({.resource = depth,
                                             .mode = keep ? AccessMode::READ_WRITE : AccessMode::WRITE,
                                             .state = ResourceState::DEPTH_STENCIL_ATTACHMENT_WRITE,
                                             .attachment = AttachmentRole::DEPTH_STENCIL,
                                             .load = keep ? LoadKind::KEEP : LoadKind::CLEAR,
                                             .range = TextureRange::mip(0)});
                    pending_writes.emplace_back(depth, cells);
                }
                touched.insert(depth);
            }
        }

        // Other accesses: reads of written cells, writes, by what the pass's queue can do.
        const std::uint32_t extra = 1 + static_cast<std::uint32_t>(pick(3));
        for (std::uint32_t count = 0; count < extra; ++count)
        {
            const bool texture = chance(0.55);
            std::uint32_t resource = 0;
            if (texture)
            {
                const std::size_t choice = pick(colors + 2 + (history != ~0U ? 1U : 0U));
                resource = choice < colors ? static_cast<std::uint32_t>(choice) : choice == colors ? imported_texture : choice == colors + 1 ? depth : history;
            }
            else
            {
                const std::size_t choice = pick(buffers + 2);
                resource = choice < buffers ? first_buffer + static_cast<std::uint32_t>(choice) : choice == buffers ? imported_buffer : host_buffer;
            }
            if (touched.contains(resource) || !may_touch(resource))
            {
                continue;
            }
            const bool is_depth = resource == depth;
            const bool is_host = resource == host_buffer;
            const bool read = chance(0.55) || is_host || is_depth;
            SpecAccess access{.resource = resource};
            std::vector<std::size_t> cells;
            if (texture)
            {
                access.range = random_texture_range(resource);
                cells = texture_cells(resource, access.range);
            }
            else
            {
                access.buffer_range = random_buffer_range(resource);
                cells = buffer_cells(access.buffer_range, spec.resources[resource].size);
            }
            if (read)
            {
                if (resource == history && chance(0.5))
                {
                    access.previous = true;
                }
                else if (!all_written(resource, cells))
                {
                    continue;
                }
                access.mode = AccessMode::READ;
                if (texture)
                {
                    access.state = transfer_only ? ResourceState::TRANSFER_SOURCE
                                   : compute_queue || pass.kind == PassKind::COMPUTE
                                       ? (chance(0.5) ? ResourceState::COMPUTE_SHADER_SAMPLED_READ : ResourceState::COMPUTE_SHADER_STORAGE_READ)
                                   : pass.kind == PassKind::RASTER ? ResourceState::FRAGMENT_SHADER_SAMPLED_READ
                                                                   : ResourceState::TRANSFER_SOURCE;
                    if (is_depth && access.state == ResourceState::COMPUTE_SHADER_STORAGE_READ)
                    {
                        access.state = ResourceState::COMPUTE_SHADER_SAMPLED_READ;
                    }
                }
                else
                {
                    access.state = transfer_only ? ResourceState::TRANSFER_SOURCE
                                   : compute_queue || pass.kind == PassKind::COMPUTE ? ResourceState::COMPUTE_SHADER_STORAGE_READ
                                   : pass.kind == PassKind::RASTER                   ? (chance(0.5) ? ResourceState::VERTEX_BUFFER : ResourceState::INDIRECT_ARGUMENT)
                                                                                     : ResourceState::TRANSFER_SOURCE;
                }
                access.stale = settings.stale_reads && !access.previous && writes[resource] > 1 && chance(0.15);
                if (access.stale)
                {
                    access.range = TextureRange::all();
                    access.buffer_range = BufferRange::whole();
                }
            }
            else
            {
                const bool keep = all_written(resource, cells) && chance(0.3) && !transfer_only;
                access.mode = keep ? AccessMode::READ_WRITE : AccessMode::WRITE;
                access.state = transfer_only ? ResourceState::TRANSFER_DESTINATION
                               : pass.kind == PassKind::RASTER
                                   ? (keep ? ResourceState::FRAGMENT_SHADER_STORAGE_WRITE : ResourceState::FRAGMENT_SHADER_STORAGE_WRITE)
                               : keep ? ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE
                                      : ResourceState::COMPUTE_SHADER_STORAGE_WRITE;
                if (pass.kind == PassKind::GRAPHICS)
                {
                    access.state = keep ? ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE : ResourceState::TRANSFER_DESTINATION;
                }
                if (pass.kind == PassKind::RASTER)
                {
                    access.mode = AccessMode::WRITE;
                }
                pending_writes.emplace_back(resource, cells);
            }
            touched.insert(resource);
            pass.accesses.push_back(access);
        }

        // The mip chain pattern: read one level, write the next, in one pass.
        if (!transfer_only && pass.kind != PassKind::RASTER && chance(0.2))
        {
            const std::uint32_t texture = static_cast<std::uint32_t>(pick(colors));
            const SpecResource& declared = spec.resources[texture];
            if (!touched.contains(texture) && declared.mip_levels > 1)
            {
                const std::uint32_t level = 1 + static_cast<std::uint32_t>(pick(declared.mip_levels - 1));
                const std::vector<std::size_t> source = texture_cells(texture, TextureRange::mip(level - 1));
                if (all_written(texture, source))
                {
                    pass.accesses.push_back({.resource = texture, .mode = AccessMode::READ, .state = ResourceState::COMPUTE_SHADER_SAMPLED_READ,
                                             .range = TextureRange::mip(level - 1)});
                    pass.accesses.push_back({.resource = texture, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE,
                                             .range = TextureRange::mip(level)});
                    pending_writes.emplace_back(texture, texture_cells(texture, TextureRange::mip(level)));
                    touched.insert(texture);
                }
            }
        }

        if (pass.accesses.empty())
        {
            continue;
        }
        if (!spec.passes.empty() && chance(0.05))
        {
            pass.depends_on.push_back(static_cast<std::uint32_t>(pick(spec.passes.size())));
        }
        for (const auto& [resource, cells] : pending_writes)
        {
            for (const std::size_t cell : cells)
            {
                written[resource][cell] = true;
            }
            ++writes[resource];
        }
        spec.passes.push_back(std::move(pass));
    }

    // The history resource's current version is written by a last pass (a graph that declares it writes it).
    if (history != ~0U)
    {
        spec.passes.push_back({.name = "history", .kind = PassKind::COMPUTE,
                               .accesses = {{.resource = history, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE}}});
    }
    return spec;
}

} // namespace gfx::tests
