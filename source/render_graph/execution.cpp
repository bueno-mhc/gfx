/// @file execution.cpp
/// @brief RenderGraph::execute() and PassContext: the physical resources behind a compiled plan (made once per frame in flight
///        and plan), host passes, recording in chunks (in parallel on the description's JobScheduler), submission with the
///        plan's semaphores, timestamps read back once a frame in flight is reused, and the lookups passes make.
///
/// Frames in flight never share a transient: each frame slot holds its own heaps, images and buffers (made when the slot is
/// first used with a plan; one set per cached plan, every set placed in the slot's heaps, which only one plan uses in a frame),
/// so a frame's first accesses discard what an earlier frame left without waiting for it. History
/// resources are one pair shared by every frame (the compiler orders a frame's accesses after the previous frame's). Steady
/// frames allocate nothing: every vector keeps its capacity, command buffers, events and query pools are reused, views are made
/// with the resources.
module gfx.render_graph;

import std;
import gfx.enums;
import gfx.errors;
import gfx.handles;
import gfx.interface;
import gfx.core.jobs;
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

/// Index of a GPU queue in the per-queue arrays.
constexpr auto
queue_index(PassQueue queue) noexcept -> std::size_t
{
    return static_cast<std::size_t>(std::to_underlying(queue));
}

/// The queue type of a GPU queue.
constexpr auto
queue_type(PassQueue queue) noexcept -> QueueType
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

/// The extent of mip level @p level of @p extent.
constexpr auto
level_extent(Extent extent,
             std::uint32_t level) noexcept -> Extent
{
    return {.width = std::max(1U, extent.width >> level), .height = std::max(1U, extent.height >> level),
            .depth = std::max(1U, extent.depth >> level)};
}

/// @p value scaled by @p scale, rounded up, at least 1.
auto
scaled(std::uint32_t value,
       float scale) noexcept -> std::uint32_t
{
    if (scale >= 1.0F)
    {
        return value;
    }
    return std::max(1U, static_cast<std::uint32_t>(std::ceil(static_cast<double>(value) * static_cast<double>(scale))));
}

/// Whether views of @p format used as attachments differ from the others (depth and stencil together).
auto
has_depth_and_stencil(Format format) noexcept -> bool
{
    return has_all(format_properties(format).aspects, ImageAspect::DEPTH | ImageAspect::STENCIL);
}

/// The aspects a view reads: every aspect for attachments, the depth aspect alone for other views of depth formats.
auto
view_aspects(Format format,
             bool attachment) noexcept -> ImageAspect
{
    const ImageAspect aspects = format_properties(format).aspects;
    if (attachment || !has_any(aspects, ImageAspect::DEPTH))
    {
        return aspects;
    }
    return ImageAspect::DEPTH;
}

/// How a view of a texture interprets its subresources: arrays for textures with several layers.
constexpr auto
view_type(ImageDimension dimension,
          std::uint32_t layers) noexcept -> ImageViewType
{
    switch (dimension)
    {
        case ImageDimension::ONE_DIMENSIONAL:
            return layers > 1 ? ImageViewType::ONE_DIMENSIONAL_ARRAY : ImageViewType::ONE_DIMENSIONAL;
        case ImageDimension::THREE_DIMENSIONAL:
            return ImageViewType::THREE_DIMENSIONAL;
        default:
            return layers > 1 ? ImageViewType::TWO_DIMENSIONAL_ARRAY : ImageViewType::TWO_DIMENSIONAL;
    }
}

/// A label color per queue in debugging tools.
constexpr auto
label_color(PassQueue queue) noexcept -> std::array<float, 4>
{
    switch (queue)
    {
        case PassQueue::COMPUTE:
            return {0.95F, 0.55F, 0.15F, 1.0F};
        case PassQueue::TRANSFER:
            return {0.30F, 0.80F, 0.35F, 1.0F};
        default:
            return {0.25F, 0.55F, 0.95F, 1.0F};
    }
}

/// The name of declared resource @p index for messages.
auto
resource_name(const RenderGraphState& state,
              std::uint32_t index) -> std::string
{
    if (index < state.resources.size() && !state.resources[index].name.empty())
    {
        return std::string{state.resources[index].name};
    }
    return std::format("resource {}", index);
}

/// An execution error naming the pass and the resource.
[[noreturn]] void
throw_execution_error(RenderGraphProblem problem,
                      std::string_view operation,
                      std::string_view pass,
                      std::string resource,
                      std::string message,
                      std::string suggestion)
{
    throw RenderGraphError({
        .subsystem = RenderGraphSubsystem::EXECUTION,
        .operation = std::string{operation},
        .issues = {GraphIssue{.problem = problem, .pass = std::string{pass}, .resource = std::move(resource), .message = std::move(message)}},
        .suggestion = std::move(suggestion),
    });
}

/// A view of @p range of @p image.
auto
make_view(Device& device,
          ImageHandle image,
          ImageDimension dimension,
          Format format,
          std::uint32_t layers,
          TextureRange range,
          bool attachment,
          std::string_view name) -> PhysicalView
{
    PhysicalView view{};
    view.image = image;
    view.range = range;
    view.attachment = attachment;
    view.view = device.create_image_view({
        .image = image,
        .type = view_type(dimension, layers),
        .format = Format::UNDEFINED,
        .components = {},
        .range = {.aspects = view_aspects(format, attachment),
                  .base_mip_level = range.base_mip_level,
                  .mip_level_count = range.mip_level_count,
                  .base_array_layer = range.base_array_layer,
                  .array_layer_count = range.array_layer_count},
        .bindless = true,
        .debug_name = name,
    });
    view.handle = view.view->handle();
    view.sampled = view.view->sampled_index();
    view.storage = view.view->storage_index();
    return view;
}

/// The usages a history texture is made with: what the plan needs and what its format supports among the usual ones, so that a
/// later plan needing another of them does not remake it (which would lose its contents).
auto
history_image_usage(const Device& device,
                    Format format,
                    ImageUsage needed) -> ImageUsage
{
    const bool depth = has_any(format_properties(format).aspects, ImageAspect::DEPTH | ImageAspect::STENCIL);
    const ImageUsage usual = ImageUsage::SAMPLED | ImageUsage::STORAGE | ImageUsage::TRANSFER_SOURCE | ImageUsage::TRANSFER_DESTINATION |
                             (depth ? ImageUsage::DEPTH_STENCIL_ATTACHMENT : ImageUsage::COLOR_ATTACHMENT);
    const ImageUsage supported = device.physical_device().format_support(format).optimal_tiling_usage;
    return needed | (usual & supported);
}

/// The usages a history buffer is made with (what the plan needs and the usual ones).
constexpr auto
history_buffer_usage(BufferUsage needed) noexcept -> BufferUsage
{
    return needed | BufferUsage::STORAGE | BufferUsage::UNIFORM | BufferUsage::TRANSFER_SOURCE | BufferUsage::TRANSFER_DESTINATION |
           BufferUsage::VERTEX | BufferUsage::INDEX | BufferUsage::INDIRECT;
}

/// The ranges views are made for: every subresource, each range a declared access names, each mip level.
void
collect_view_ranges(const RenderGraphState& state,
                    std::uint32_t resource,
                    std::uint32_t mip_levels,
                    std::uint32_t layers,
                    bool depth_stencil,
                    std::vector<std::pair<TextureRange, bool>>& ranges)
{
    ranges.clear();
    const auto add = [&ranges](TextureRange range, bool attachment)
    {
        if (range.mip_level_count == 0 || range.array_layer_count == 0)
        {
            return;
        }
        if (std::ranges::find(ranges, std::pair{range, attachment}) == ranges.end())
        {
            ranges.emplace_back(range, attachment);
        }
    };
    add(TextureRange::all().resolved(mip_levels, layers), false);
    for (const AccessDeclaration& access : state.accesses)
    {
        if (access.resource != resource || access.kind != GraphResourceKind::TEXTURE)
        {
            continue;
        }
        const TextureRange range = access.texture_range.resolved(mip_levels, layers);
        if (range.base_mip_level + range.mip_level_count > mip_levels || range.base_array_layer + range.array_layer_count > layers)
        {
            continue;
        }
        add(range, false);
        if (depth_stencil && access.attachment == AttachmentRole::DEPTH_STENCIL)
        {
            add(range, true);
        }
    }
    if (mip_levels > 1)
    {
        for (std::uint32_t level = 0; level < mip_levels; ++level)
        {
            add(TextureRange::mip(level).resolved(mip_levels, layers), false);
        }
    }
}

} // namespace

// ------------------------------------------------------------------------------------------------- physical resources

namespace
{

/// Whether transient set @p set of frame slot @p slot was made for the plan and its heaps are still the ones it was placed in.
[[nodiscard]] auto
holds_plan(const FrameSlot& slot,
           const SlotTransients& set,
           std::uint64_t key) noexcept -> bool
{
    if (!set.built || set.plan_key != key)
    {
        return false;
    }
    for (std::size_t index = 0; index < set.heaps.size(); ++index)
    {
        if (slot.heaps[set.heaps[index]].generation != set.heap_generations[index])
        {
            return false;
        }
    }
    return true;
}

/// Makes transient set @p set of frame slot @p slot for the plan (what it held goes: the GPU finished the frame that used it).
/// The plan's j-th heap of a class (images or buffers, memory types) is the slot's j-th heap of that class, made or remade
/// larger as needed (the sets placed in a remade heap are made again when their plan comes back).
void
build_slot(RenderGraphState& state,
           FrameSlot& slot,
           SlotTransients& set,
           std::uint32_t slot_index)
{
    Device& device = *state.device;
    const CompiledGraph& plan = state.plan;
    set.clear();
    set.resources.resize(plan.resources.size());

    // The heaps transients are placed in.
    std::uint64_t bytes = 0;
    for (std::uint32_t index = 0; index < plan.heaps.size(); ++index)
    {
        const PlannedHeap& heap = plan.heaps[index];
        std::uint32_t rank = 0;
        for (std::uint32_t earlier = 0; earlier < index; ++earlier)
        {
            rank += plan.heaps[earlier].kind == heap.kind && plan.heaps[earlier].memory_type_bits == heap.memory_type_bits ? 1U : 0U;
        }
        std::uint32_t found = static_cast<std::uint32_t>(slot.heaps.size());
        for (std::uint32_t candidate = 0, seen = 0; candidate < slot.heaps.size(); ++candidate)
        {
            if (slot.heaps[candidate].kind == heap.kind && slot.heaps[candidate].memory_type_bits == heap.memory_type_bits && seen++ == rank)
            {
                found = candidate;
                break;
            }
        }
        if (found == slot.heaps.size())
        {
            slot.heaps.push_back({.kind = heap.kind, .memory_type_bits = heap.memory_type_bits});
        }
        SlotHeap& shared = slot.heaps[found];
        if (shared.size < heap.size)
        {
            const std::string name = std::format("{}: {} heap {} (frame slot {})", state.description.debug_name,
                                                 heap.kind == GraphResourceKind::TEXTURE ? "image" : "buffer", found, slot_index);
            shared.memory = device.allocate_memory(
                {.size = heap.size, .location = MemoryLocation::DEVICE_LOCAL, .memory_type_bits = heap.memory_type_bits, .debug_name = name});
            shared.size = heap.size;
            ++shared.generation;
        }
        set.heaps.push_back(found);
        set.heap_generations.push_back(shared.generation);
    }

    // The transients, placed as planned, and their views.
    std::vector<std::pair<TextureRange, bool>> ranges;
    for (std::uint32_t index = 0; index < plan.resources.size(); ++index)
    {
        const PlannedResource& planned = plan.resources[index];
        if (planned.lifetime != ResourceLifetime::TRANSIENT || !planned.used)
        {
            continue;
        }
        PhysicalResource& physical = set.resources[index];
        const std::string name = std::format("{}: {} (frame slot {})", state.description.debug_name, planned.name, slot_index);
        const std::optional<MemoryPlacement> placement =
            planned.heap != PlannedResource::NO_HEAP
                ? std::optional{MemoryPlacement{.memory = slot.heaps[set.heaps[planned.heap]].memory->handle(), .offset = planned.offset}}
                : std::nullopt;
        switch (planned.kind)
        {
            case GraphResourceKind::TEXTURE:
            {
                const GraphTextureDescription& description = planned.texture;
                physical.image_usage = planned.image_usage;
                physical.image = device.create_image({
                    .dimension = description.dimension,
                    .format = description.format,
                    .extent = description.size.extent,
                    .mip_level_count = description.mip_level_count,
                    .array_layer_count = description.array_layer_count,
                    .samples = description.samples,
                    .usage = planned.image_usage,
                    .tiling = ImageTiling::OPTIMAL,
                    .options = description.options | (placement ? ImageCreationOption::ALIASED : ImageCreationOption::NONE),
                    .location = MemoryLocation::DEVICE_LOCAL,
                    .sharing = planned.sharing,
                    .placement = placement,
                    .debug_name = name,
                });
                collect_view_ranges(state, index, description.mip_level_count, description.array_layer_count,
                                    has_depth_and_stencil(description.format), ranges);
                for (const auto& [range, attachment] : ranges)
                {
                    physical.views.push_back(make_view(device, physical.image->handle(), description.dimension, description.format,
                                                       description.array_layer_count, range, attachment, name));
                }
                break;
            }
            case GraphResourceKind::BUFFER:
            {
                physical.buffer_usage = planned.buffer_usage;
                physical.buffer = device.create_buffer({
                    .size = planned.buffer.size,
                    .usage = planned.buffer_usage,
                    .location = planned.buffer.location,
                    .sharing = planned.sharing,
                    .placement = placement,
                    .sparse = false,
                    .bindless = true,
                    .debug_name = name,
                });
                if (!placement)
                {
                    bytes += planned.buffer.size;
                }
                break;
            }
            case GraphResourceKind::ACCELERATION_STRUCTURE:
            {
                const GraphAccelerationStructureDescription& description = planned.acceleration_structure;
                physical.buffer = device.create_buffer({
                    .size = description.size,
                    .usage = BufferUsage::ACCELERATION_STRUCTURE_STORAGE,
                    .location = MemoryLocation::DEVICE_LOCAL,
                    .sharing = planned.sharing,
                    .placement = std::nullopt,
                    .sparse = false,
                    .bindless = false,
                    .debug_name = name,
                });
                physical.acceleration_structure = device.create_acceleration_structure({
                    .type = description.type,
                    .buffer = physical.buffer->handle(),
                    .offset = 0,
                    .size = description.size,
                    .bindless = true,
                    .debug_name = name,
                });
                bytes += description.size;
                break;
            }
        }
    }
    set.plan_key = plan.key;
    set.built = true;
    set.unplaced_bytes = bytes;
}

/// Makes (or remakes) the physical pairs of the history resources declared this frame.
void
prepare_history(RenderGraphState& state,
                ExecutionState& execution)
{
    Device& device = *state.device;
    const CompiledGraph& plan = state.plan;
    execution.history.resize(state.history.size());
    std::vector<std::pair<TextureRange, bool>> ranges;
    for (std::uint32_t index = 0; index < plan.resources.size(); ++index)
    {
        const ResourceDeclaration& declaration = state.resources[index];
        if (declaration.lifetime != ResourceLifetime::HISTORY_CURRENT)
        {
            continue;
        }
        const HistorySlot& slot = state.history[declaration.history];
        HistoryPhysical& physical = execution.history[declaration.history];

        // What this frame's plan needs of both versions.
        ImageUsage image_usage = plan.resources[index].image_usage;
        BufferUsage buffer_usage = plan.resources[index].buffer_usage;
        for (std::uint32_t other = 0; other < plan.resources.size(); ++other)
        {
            if (state.resources[other].history == declaration.history)
            {
                image_usage |= plan.resources[other].image_usage;
                buffer_usage |= plan.resources[other].buffer_usage;
            }
        }
        const bool texture = declaration.kind == GraphResourceKind::TEXTURE;
        const bool same = physical.made && (texture ? physical.texture == slot.made_texture && has_all(physical.resources[0].image_usage, image_usage)
                                                    : physical.buffer.size == slot.made_buffer.size &&
                                                          physical.buffer.location == slot.made_buffer.location &&
                                                          has_all(physical.resources[0].buffer_usage, buffer_usage));
        if (same)
        {
            continue;
        }

        // Remade: a new description starts the history again (the slot knows); usages beyond the usual ones remake it with
        // its contents lost, which the previous version's first access then reads as undefined (recorded in the statistics).
        if (physical.made)
        {
            ++state.statistics.history_remakes;
        }
        physical.made = true;
        physical.texture = slot.made_texture;
        physical.buffer = slot.made_buffer;
        physical.memory_bytes = 0;
        for (std::uint32_t version = 0; version < 2; ++version)
        {
            PhysicalResource& resource = physical.resources[version];
            resource = PhysicalResource{};
            const std::string name = std::format("{}: {} (history {})", state.description.debug_name, slot.key, version);
            if (texture)
            {
                const GraphTextureDescription& description = slot.made_texture;
                resource.image_usage = history_image_usage(device, description.format, image_usage);
                resource.image = device.create_image({
                    .dimension = description.dimension,
                    .format = description.format,
                    .extent = description.size.extent,
                    .mip_level_count = description.mip_level_count,
                    .array_layer_count = description.array_layer_count,
                    .samples = description.samples,
                    .usage = resource.image_usage,
                    .tiling = ImageTiling::OPTIMAL,
                    .options = description.options,
                    .location = MemoryLocation::DEVICE_LOCAL,
                    .sharing = SharingMode::CONCURRENT,
                    .placement = std::nullopt,
                    .debug_name = name,
                });
                collect_view_ranges(state, index, description.mip_level_count, description.array_layer_count,
                                    has_depth_and_stencil(description.format), ranges);
                for (const auto& [range, attachment] : ranges)
                {
                    resource.views.push_back(make_view(device, resource.image->handle(), description.dimension, description.format,
                                                       description.array_layer_count, range, attachment, name));
                }
                physical.memory_bytes += device.memory_requirements(ImageDescription{
                                                                        .dimension = description.dimension,
                                                                        .format = description.format,
                                                                        .extent = description.size.extent,
                                                                        .mip_level_count = description.mip_level_count,
                                                                        .array_layer_count = description.array_layer_count,
                                                                        .samples = description.samples,
                                                                        .usage = resource.image_usage,
                                                                        .sharing = SharingMode::CONCURRENT,
                                                                    })
                                             .size;
            }
            else
            {
                resource.buffer_usage = history_buffer_usage(buffer_usage);
                resource.buffer = device.create_buffer({
                    .size = slot.made_buffer.size,
                    .usage = resource.buffer_usage,
                    .location = slot.made_buffer.location,
                    .sharing = SharingMode::CONCURRENT,
                    .placement = std::nullopt,
                    .sparse = false,
                    .bindless = true,
                    .debug_name = name,
                });
                physical.memory_bytes += slot.made_buffer.size;
            }
        }
    }

    // Their memory.
    std::uint64_t bytes = 0;
    for (const HistoryPhysical& physical : execution.history)
    {
        bytes += physical.memory_bytes;
    }
    state.statistics.history_memory_bytes = bytes;
}

/// Binds every declared resource to its physical object for this frame.
void
bind_resources(RenderGraphState& state,
               ExecutionState& execution,
               FrameSlot& slot)
{
    execution.bound.assign(state.resources.size(), BoundResource{});
    for (std::uint32_t index = 0; index < state.resources.size(); ++index)
    {
        const ResourceDeclaration& declaration = state.resources[index];
        BoundResource& bound = execution.bound[index];
        bound.kind = declaration.kind;
        PhysicalResource* physical = nullptr;
        switch (declaration.lifetime)
        {
            case ResourceLifetime::IMPORTED:
            {
                bound.imported = true;
                if (declaration.kind == GraphResourceKind::TEXTURE)
                {
                    const ImportedTexture& texture = declaration.imported_texture;
                    bound.image = texture.image;
                    bound.dimension = texture.dimension;
                    bound.format = texture.format;
                    bound.extent = texture.extent;
                    bound.mip_levels = texture.mip_level_count;
                    bound.layers = texture.array_layer_count;
                    bound.aspects = format_properties(texture.format).aspects;
                    bound.imported_view = texture.view;
                    bound.imported_sampled = texture.sampled_index;
                }
                else if (declaration.kind == GraphResourceKind::BUFFER)
                {
                    bound.buffer = declaration.imported_buffer.buffer;
                    bound.size = declaration.imported_buffer.size;
                    bound.storage_index = declaration.imported_buffer.storage_index;
                }
                else
                {
                    bound.acceleration_structure = declaration.imported_acceleration_structure.acceleration_structure;
                    bound.structure_index = declaration.imported_acceleration_structure.bindless_index;
                }
                continue;
            }
            case ResourceLifetime::TRANSIENT:
                physical = &slot.transients[slot.current].resources[index];
                break;
            case ResourceLifetime::HISTORY_PREVIOUS:
            case ResourceLifetime::HISTORY_CURRENT:
            {
                const HistorySlot& history = state.history[declaration.history];
                const std::uint32_t version =
                    declaration.lifetime == ResourceLifetime::HISTORY_CURRENT ? history.current : history.current ^ 1U;
                physical = &execution.history[declaration.history].resources[version];
                break;
            }
        }

        // Transients no kept pass uses have no object.
        if (physical->image != nullptr)
        {
            const Image& image = *physical->image;
            bound.image = image.handle();
            bound.dimension = image.dimension();
            bound.format = image.format();
            bound.extent = image.extent();
            bound.mip_levels = image.mip_level_count();
            bound.layers = image.array_layer_count();
            bound.aspects = format_properties(image.format()).aspects;
            bound.views = &physical->views;
        }
        if (physical->buffer != nullptr && physical->acceleration_structure == nullptr)
        {
            Buffer& buffer = *physical->buffer;
            bound.buffer = buffer.handle();
            bound.size = buffer.size();
            bound.storage_index = buffer.bindless_index();
            if (buffer.location() != MemoryLocation::DEVICE_LOCAL)
            {
                bound.mapped = buffer.mapped_memory();
            }
        }
        if (physical->acceleration_structure != nullptr)
        {
            bound.acceleration_structure = physical->acceleration_structure->handle();
            bound.structure_index = physical->acceleration_structure->bindless_index();
        }
    }
}

} // namespace

// ------------------------------------------------------------------------------------------------- recording

namespace
{

/// Appends @p barrier, on the physical resource it concerns, to @p scratch.
void
append_barrier(const ExecutionState& execution,
               const PlannedBarrier& barrier,
               ChunkScratch& scratch)
{
    const BoundResource& bound = execution.bound[barrier.resource];
    switch (barrier.kind)
    {
        case GraphResourceKind::TEXTURE:
            scratch.image_barriers.push_back({
                .image = bound.image,
                .range = {.aspects = barrier.aspects,
                          .base_mip_level = barrier.texture_range.base_mip_level,
                          .mip_level_count = barrier.texture_range.mip_level_count,
                          .base_array_layer = barrier.texture_range.base_array_layer,
                          .array_layer_count = barrier.texture_range.array_layer_count},
                .old_layout = barrier.old_layout,
                .new_layout = barrier.new_layout,
                .source_stages = barrier.source_stages,
                .source_access = barrier.source_access,
                .destination_stages = barrier.destination_stages,
                .destination_access = barrier.destination_access,
                .source_queue = barrier.source_queue,
                .destination_queue = barrier.destination_queue,
            });
            break;
        case GraphResourceKind::BUFFER:
            scratch.buffer_barriers.push_back({
                .buffer = bound.buffer,
                .offset = barrier.buffer_range.offset,
                .size = barrier.buffer_range.size,
                .source_stages = barrier.source_stages,
                .source_access = barrier.source_access,
                .destination_stages = barrier.destination_stages,
                .destination_access = barrier.destination_access,
                .source_queue = barrier.source_queue,
                .destination_queue = barrier.destination_queue,
            });
            break;
        case GraphResourceKind::ACCELERATION_STRUCTURE:
            scratch.memory_barriers.push_back({
                .source_stages = barrier.source_stages,
                .source_access = barrier.source_access,
                .destination_stages = barrier.destination_stages,
                .destination_access = barrier.destination_access,
            });
            break;
    }
}

/// Fills @p scratch with @p barriers on their physical resources.
void
gather_barriers(const ExecutionState& execution,
                std::span<const PlannedBarrier> barriers,
                ChunkScratch& scratch)
{
    scratch.image_barriers.clear();
    scratch.buffer_barriers.clear();
    scratch.memory_barriers.clear();
    for (const PlannedBarrier& barrier : barriers)
    {
        append_barrier(execution, barrier, scratch);
    }
}

/// The batch of barriers in @p scratch.
auto
batch_of(const ChunkScratch& scratch) noexcept -> BarrierBatch
{
    return {.memory_barriers = scratch.memory_barriers, .buffer_barriers = scratch.buffer_barriers, .image_barriers = scratch.image_barriers};
}

} // namespace

/// Records one chunk: for each pass, its event waits, barriers, label, timestamps, its commands, its later barriers and events;
/// the batch's end barriers after its last pass.
class ChunkRecording
{
public:
    ChunkRecording(RenderGraphState& state,
                   ExecutionState& execution,
                   FrameSlot& slot,
                   const RecordingChunk& chunk,
                   ChunkScratch& scratch) noexcept
        : m_state{state}
        , m_execution{execution}
        , m_slot{slot}
        , m_chunk{chunk}
        , m_scratch{scratch}
    {
    }

    template<QueueType Type>
    void record(CommandBuffer& command_buffer)
    {
        const CompiledGraph& plan = m_state.plan;
        Recorder<Type> recorder{command_buffer};
        for (const std::uint32_t position : plan.passes_of(m_chunk.batch).subspan(m_chunk.first, m_chunk.count))
        {
            const PlannedPass& pass = plan.passes[position];

            // Split barriers: wait for the events their producers set (each with the barriers it was set with); one whose
            // producer another command buffer records is a plain barrier here (events are kept within a command buffer).
            for (std::uint32_t entry = pass.first_event_wait; entry < pass.first_event_wait + pass.event_wait_count; ++entry)
            {
                const std::uint32_t event = plan.event_waits[entry];
                const PlannedEvent& planned = plan.events[event];
                gather_barriers(m_execution, std::span{plan.barriers}.subspan(planned.first_barrier, planned.barrier_count), m_scratch);
                if (m_execution.event_recorded[event] == 0)
                {
                    recorder.barrier(batch_of(m_scratch));
                    continue;
                }
                if constexpr (has_any(Recorder<Type>::CAPABILITIES, QueueCapability::COMPUTE))
                {
                    const std::array events{m_slot.events[event]->handle()};
                    recorder.wait_events(events, batch_of(m_scratch));
                }
            }

            // The barriers before it.
            if (pass.barrier_count != 0)
            {
                gather_barriers(m_execution, plan.barriers_before(position), m_scratch);
                recorder.barrier(batch_of(m_scratch));
            }

            // The pass between its label and its timestamps.
            const std::uint32_t timestamp = m_execution.timestamp_of[position];
            if (timestamp != ExecutionState::NO_TIMESTAMP)
            {
                recorder.write_timestamp(m_slot.timestamps->handle(), PipelineStage::ALL_COMMANDS, timestamp);
            }
            recorder.begin_debug_label(pass.name, label_color(pass.queue));
            record_pass<Type>(recorder, position);
            recorder.end_debug_label();
            if (timestamp != ExecutionState::NO_TIMESTAMP)
            {
                recorder.write_timestamp(m_slot.timestamps->handle(), PipelineStage::ALL_COMMANDS, timestamp + 1);
            }

            // The barriers after it (releases, final states), then the events of split barriers it produces.
            if (pass.post_barrier_count != 0)
            {
                gather_barriers(m_execution, plan.barriers_after(position), m_scratch);
                recorder.barrier(batch_of(m_scratch));
            }
            for (std::uint32_t entry = pass.first_event_set; entry < pass.first_event_set + pass.event_set_count; ++entry)
            {
                const std::uint32_t event = plan.event_sets[entry];
                if (m_execution.event_recorded[event] == 0)
                {
                    continue;
                }
                const PlannedEvent& planned = plan.events[event];
                gather_barriers(m_execution, std::span{plan.barriers}.subspan(planned.first_barrier, planned.barrier_count), m_scratch);
                if constexpr (has_any(Recorder<Type>::CAPABILITIES, QueueCapability::COMPUTE))
                {
                    recorder.set_event(m_slot.events[event]->handle(), batch_of(m_scratch));
                }
            }
        }

        // The batch's end barriers (imported resources moved to their final states).
        if (m_chunk.last_of_batch)
        {
            const PlannedBatch& batch = plan.batches[m_chunk.batch];
            if (batch.end_barrier_count != 0)
            {
                gather_barriers(m_execution, std::span{plan.barriers}.subspan(batch.first_end_barrier, batch.end_barrier_count), m_scratch);
                recorder.barrier(batch_of(m_scratch));
            }
        }
    }

private:
    /// Records the commands of the pass at @p position with the recorder its kind takes.
    template<QueueType Type>
    void record_pass(Recorder<Type>& recorder,
                     std::uint32_t position)
    {
        const PlannedPass& pass = m_state.plan.passes[position];
        const PassDeclaration& declaration = m_state.passes[pass.declared];
        PassContext context{m_state, position};
        switch (pass.kind)
        {
            case PassKind::RASTER:
                if constexpr (Type == QueueType::GRAPHICS)
                {
                    record_rendering(recorder, position, context, declaration);
                    return;
                }
                break;
            case PassKind::GRAPHICS:
                if constexpr (Type == QueueType::GRAPHICS)
                {
                    declaration.invoke(declaration.callable, context, &recorder);
                    return;
                }
                break;
            case PassKind::COMPUTE:
            case PassKind::ASYNC_COMPUTE:
            case PassKind::RAY_TRACING:
                if constexpr (Type == QueueType::COMPUTE)
                {
                    declaration.invoke(declaration.callable, context, &recorder);
                    return;
                }
                else if constexpr (Type == QueueType::GRAPHICS)
                {
                    ComputeRecorder narrowed = recorder.template narrow<QueueType::COMPUTE>();
                    declaration.invoke(declaration.callable, context, &narrowed);
                    return;
                }
                break;
            case PassKind::TRANSFER:
            case PassKind::ASYNC_TRANSFER:
                if constexpr (Type == QueueType::TRANSFER)
                {
                    declaration.invoke(declaration.callable, context, &recorder);
                    return;
                }
                else
                {
                    TransferRecorder narrowed = recorder.template narrow<QueueType::TRANSFER>();
                    declaration.invoke(declaration.callable, context, &narrowed);
                    return;
                }
            case PassKind::HOST:
                break;
        }
        throw_execution_error(RenderGraphProblem::INVALID_STATE, "RenderGraph::execute", pass.name, {},
                              std::format("a {} pass was planned on a {} queue", pass.kind, Type),
                              "report this: the compiler planned a pass on a queue that cannot record it");
    }

    /// Begins the rendering pass of a raster pass from its planned attachments, sets the viewport and the scissor to its area,
    /// and records it.
    void record_rendering(GraphicsRecorder& recorder,
                          std::uint32_t position,
                          PassContext& context,
                          const PassDeclaration& declaration)
    {
        const CompiledGraph& plan = m_state.plan;
        const PlannedPass& pass = plan.passes[position];
        std::array<ColorAttachment, MAXIMUM_COLOR_ATTACHMENTS> colors{};
        for (ColorAttachment& color : colors)
        {
            color.load = LoadOperation::DONT_CARE;
            color.store = StoreOperation::DONT_CARE;
        }
        std::uint32_t color_count = 0;
        std::optional<DepthStencilAttachment> depth{};
        for (const PlannedAttachment& attachment : plan.attachments_of(position))
        {
            const Load& load = m_state.accesses[attachment.access].load; // this frame's clear values
            switch (attachment.role)
            {
                case AttachmentRole::COLOR:
                {
                    ColorAttachment& color = colors[attachment.location];
                    color.view = context.find_view(attachment.resource, attachment.range, false).handle;
                    color.load = attachment.load;
                    color.store = attachment.store;
                    color.clear_color = load.color;
                    color_count = std::max(color_count, attachment.location + 1);
                    break;
                }
                case AttachmentRole::RESOLVE:
                {
                    ColorAttachment& color = colors[attachment.location];
                    color.resolve_view = context.find_view(attachment.resource, attachment.range, false).handle;
                    color.resolve_mode = attachment.resolve_mode;
                    color_count = std::max(color_count, attachment.location + 1);
                    break;
                }
                case AttachmentRole::DEPTH_STENCIL:
                {
                    const BoundResource& bound = m_execution.bound[attachment.resource];
                    const bool stencil = has_any(format_properties(bound.format).aspects, ImageAspect::STENCIL);
                    depth = DepthStencilAttachment{
                        .view = context.find_view(attachment.resource, attachment.range, true).handle,
                        .depth_load = attachment.load,
                        .depth_store = attachment.store,
                        .stencil_load = stencil ? attachment.load : LoadOperation::DONT_CARE,
                        .stencil_store = stencil ? attachment.store : StoreOperation::DONT_CARE,
                        .clear_depth = load.depth,
                        .clear_stencil = load.stencil,
                        .read_only = attachment.read_only,
                    };
                    break;
                }
                case AttachmentRole::NONE:
                    break;
            }
        }
        const Rectangle area = context.render_area();
        RenderingScope<QueueType::GRAPHICS> rendering = recorder.begin_rendering({
            .area = area,
            .layer_count = pass.layer_count,
            .color_attachments = std::span<const ColorAttachment>{colors}.first(color_count),
            .depth_stencil_attachment = depth,
            .view_mask = 0,
            .shading_rate_attachment = std::nullopt,
            .debug_name = pass.name,
        });
        rendering.set_viewport({.x = static_cast<float>(area.x),
                                .y = static_cast<float>(area.y),
                                .width = static_cast<float>(area.width),
                                .height = static_cast<float>(area.height),
                                .minimum_depth = 0.0F,
                                .maximum_depth = 1.0F});
        rendering.set_scissor(area);
        RenderingCommands& commands = rendering;
        declaration.invoke(declaration.callable, context, &commands);
    }

private:
    RenderGraphState& m_state;
    ExecutionState& m_execution;
    FrameSlot& m_slot;
    const RecordingChunk& m_chunk;
    ChunkScratch& m_scratch;
};

namespace
{

/// Cuts each batch into chunks and gives each chunk a command pool (and command buffer) of the slot.
void
plan_chunks(RenderGraphState& state,
            ExecutionState& execution,
            FrameSlot& slot,
            std::uint32_t slot_index)
{
    const CompiledGraph& plan = state.plan;
    JobScheduler* scheduler = state.description.scheduler;
    const std::uint32_t concurrency = scheduler != nullptr ? std::max(1U, scheduler->concurrency()) : 1U;
    execution.chunks.clear();
    slot.pools_used = {};
    for (std::uint32_t batch = 0; batch < plan.batches.size(); ++batch)
    {
        const PlannedBatch& planned = plan.batches[batch];
        const std::uint32_t passes = planned.pass_count;
        const std::uint32_t size =
            std::clamp<std::uint32_t>((passes + concurrency - 1) / concurrency, 1U, GRAPH_PASSES_PER_CHUNK);
        std::uint32_t first = 0;
        do
        {
            const std::uint32_t count = std::min(size, passes - first);
            const std::size_t queue = queue_index(planned.queue);
            execution.chunks.push_back({.batch = batch,
                                        .first = first,
                                        .count = count,
                                        .queue = planned.queue,
                                        .pool = slot.pools_used[queue]++,
                                        .last_of_batch = first + count == passes});
            first += count;
        } while (first < passes);
    }

    // Events whose set and wait fall in different chunks become a plain barrier before their consumer: an event stays within a
    // command buffer (chunks are recorded apart, and synchronization validation follows events within one command buffer).
    execution.chunk_of.resize(plan.passes.size());
    for (std::uint32_t chunk = 0; chunk < execution.chunks.size(); ++chunk)
    {
        const RecordingChunk& recording = execution.chunks[chunk];
        for (const std::uint32_t position : plan.passes_of(recording.batch).subspan(recording.first, recording.count))
        {
            execution.chunk_of[position] = chunk;
        }
    }
    execution.event_recorded.resize(plan.events.size());
    state.statistics.joined_split_barriers = 0;
    for (std::size_t event = 0; event < plan.events.size(); ++event)
    {
        const PlannedEvent& planned = plan.events[event];
        const bool recorded = execution.chunk_of[planned.producer] == execution.chunk_of[planned.consumer];
        execution.event_recorded[event] = recorded ? 1U : 0U;
        state.statistics.joined_split_barriers += recorded ? 0U : 1U;
    }

    // Pools (with their command buffer) for every chunk: made once, reused frame after frame.
    for (std::size_t queue = 0; queue < GRAPH_QUEUE_COUNT; ++queue)
    {
        while (slot.pools[queue].size() < slot.pools_used[queue])
        {
            const PassQueue pass_queue = PassQueue{static_cast<std::uint8_t>(queue)};
            const std::string name = std::format("{}: {} chunk {} (frame slot {})", state.description.debug_name, pass_queue,
                                                 slot.pools[queue].size(), slot_index);
            slot.pools[queue].push_back(state.device->create_command_pool({.queue_type = queue_type(pass_queue), .debug_name = name}));
            slot.command_buffers[queue].push_back(slot.pools[queue].back()->allocate(CommandBufferLevel::PRIMARY, name));
        }
    }
    if (execution.scratch.size() < execution.chunks.size())
    {
        execution.scratch.resize(execution.chunks.size());
    }
}

/// Gives each timed pass two timestamps and the slot's events their objects.
void
prepare_queries_and_events(RenderGraphState& state,
                           ExecutionState& execution,
                           FrameSlot& slot,
                           std::uint32_t slot_index)
{
    const CompiledGraph& plan = state.plan;

    // Events of split barriers (reset from the CPU when the slot was reused).
    while (slot.events.size() < plan.events.size())
    {
        slot.events.push_back(state.device->create_event(
            {.debug_name = std::format("{}: event {} (frame slot {})", state.description.debug_name, slot.events.size(), slot_index)}));
    }
    slot.events_used = static_cast<std::uint32_t>(plan.events.size());

    // Timestamps.
    execution.timestamp_of.assign(plan.passes.size(), ExecutionState::NO_TIMESTAMP);
    slot.timed.clear();
    std::uint32_t queries = 0;
    if (state.description.timestamps)
    {
        for (std::uint32_t position = 0; position < plan.passes.size(); ++position)
        {
            const PlannedPass& pass = plan.passes[position];
            if (pass.queue == PassQueue::HOST || !execution.queue_timestamps[queue_index(pass.queue)])
            {
                continue;
            }
            execution.timestamp_of[position] = queries;
            slot.timed.push_back({.position = position, .query = queries, .queue = pass.queue});
            queries += GRAPH_TIMESTAMPS_PER_PASS;
        }
    }
    if (queries != 0 && (slot.timestamps == nullptr || slot.timestamps->count() < queries))
    {
        const std::uint32_t count = std::bit_ceil(std::max(queries, 64U));
        slot.timestamps = state.device->create_query_pool(
            {.type = QueryType::TIMESTAMP, .count = count, .debug_name = std::format("{}: timestamps (frame slot {})", state.description.debug_name, slot_index)});
    }
    slot.timestamps_used = queries;
    if (slot.timed_names.size() < slot.timed.size())
    {
        slot.timed_names.resize(slot.timed.size());
    }
    for (std::size_t index = 0; index < slot.timed.size(); ++index)
    {
        slot.timed_names[index].assign(plan.passes[slot.timed[index].position].name);
    }
}

/// Reads the timestamps of the frame that last used @p slot (finished: the slot was waited for) and resets what it used.
void
read_timings(RenderGraphState& state,
             ExecutionState& execution,
             FrameSlot& slot)
{
    if (slot.timestamps_used == 0 || slot.timestamps == nullptr)
    {
        return;
    }
    execution.timestamp_values.resize(std::max<std::size_t>(execution.timestamp_values.size(), slot.timestamps_used));
    const std::span<std::uint64_t> values = std::span{execution.timestamp_values}.first(slot.timestamps_used);
    const bool available = slot.timestamps->results(0, values, false);
    slot.timestamps->reset(0, slot.timestamps_used);
    if (!available)
    {
        return;
    }
    if (execution.timing_names.size() < slot.timed.size())
    {
        execution.timing_names.resize(slot.timed.size());
    }
    execution.timings.clear();
    const auto& families = state.device->physical_device().queue_families();
    for (std::size_t index = 0; index < slot.timed.size(); ++index)
    {
        const TimedPass& timed = slot.timed[index];
        const std::uint32_t bits = families[state.queues[queue_index(timed.queue)].family].timestamp_valid_bits;
        const std::uint64_t mask = bits >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << bits) - 1;
        const std::uint64_t ticks = (values[timed.query + 1] - values[timed.query]) & mask;
        execution.timing_names[index].assign(slot.timed_names[index]);
        execution.timings.push_back({.name = {}, .queue = timed.queue, .milliseconds = static_cast<double>(ticks) * execution.nanoseconds_per_tick * 1e-6});
    }
    for (std::size_t index = 0; index < execution.timings.size(); ++index)
    {
        execution.timings[index].name = execution.timing_names[index];
    }
}

} // namespace

// ------------------------------------------------------------------------------------------------- RenderGraph

void
RenderGraph::execute(const GraphExecution& execution_description)
{
    RenderGraphState& state = *m_state;
    Device& device = *state.device;

    // Once per frame, compiled first.
    if (state.frame == 0)
    {
        throw InvalidUsageError({
            .backend = device.backend(),
            .operation = "RenderGraph::execute",
            .problem = "no frame was begun",
            .suggestion = "call begin_frame() and declare the frame first",
        });
    }
    if (state.executed_frame == state.frame)
    {
        throw InvalidUsageError({
            .backend = device.backend(),
            .operation = "RenderGraph::execute",
            .problem = std::format("frame {} was executed already", state.frame),
            .suggestion = "begin the next frame with begin_frame(), declare it, then execute it",
        });
    }
    if (state.compiled_frame != state.frame)
    {
        (void)compile();
    }
    const CompiledGraph& plan = state.plan;

    // What execution keeps across frames, made at the first frame.
    if (state.execution == nullptr)
    {
        state.execution = std::make_unique<ExecutionState>();
        ExecutionState& made = *state.execution;
        made.slots.resize(state.description.frames_in_flight);
        for (FrameSlot& made_slot : made.slots)
        {
            made_slot.transients.reserve(state.description.cached_plans);
        }
        made.frame_timeline =
            device.create_timeline_semaphore({.initial_value = 0, .debug_name = std::format("{}: frames", state.description.debug_name)});
        const auto& families = device.physical_device().queue_families();
        for (std::size_t queue = 0; queue < GRAPH_QUEUE_COUNT; ++queue)
        {
            if (!state.queues[queue].available)
            {
                continue;
            }
            made.queue_timelines[queue] = device.create_timeline_semaphore(
                {.initial_value = 0,
                 .debug_name = std::format("{}: {} queue", state.description.debug_name, PassQueue{static_cast<std::uint8_t>(queue)})});
            made.queue_timestamps[queue] = families[state.queues[queue].family].timestamp_valid_bits != 0;
        }
        made.nanoseconds_per_tick = device.physical_device().properties().limits.timestamp_period_nanoseconds;
        made.chunks.reserve(64);
        made.scratch.reserve(64);
        made.command_buffer_handles.reserve(64);
        made.timeline_waits.reserve(16);
        made.timeline_signals.reserve(8);
        made.binary_waits.reserve(4);
        made.binary_signals.reserve(4);
    }
    ExecutionState& execution = *state.execution;

    // The frame slot: once the GPU finished the frame that used it last, its timestamps are read and its objects reused.
    const std::uint32_t slot_index = static_cast<std::uint32_t>(state.frame % state.description.frames_in_flight);
    FrameSlot& slot = execution.slots[slot_index];
    if (slot.frame != 0)
    {
        (void)execution.frame_timeline->wait(slot.frame);
        read_timings(state, execution, slot);
        for (std::size_t queue = 0; queue < GRAPH_QUEUE_COUNT; ++queue)
        {
            for (std::uint32_t pool = 0; pool < slot.pools_used[queue]; ++pool)
            {
                slot.pools[queue][pool]->reset();
            }
        }
        for (std::uint32_t event = 0; event < slot.events_used; ++event)
        {
            slot.events[event]->reset();
        }
    }

    // Views of imported images nobody asked for in a few frames go (their images may be gone).
    std::erase_if(execution.imported_views, [&state](const std::unique_ptr<PhysicalView>& view)
    {
        return view->last_used_frame + state.description.frames_in_flight + 2 < state.frame;
    });

    // Physical resources: the slot's transients for this plan (made in a free set, else in the least recently used one), the
    // history pairs, every resource bound.
    const auto held = std::ranges::find_if(slot.transients, [&slot, &plan](const SlotTransients& set) { return holds_plan(slot, set, plan.key); });
    if (held != slot.transients.end())
    {
        slot.current = static_cast<std::uint32_t>(held - slot.transients.begin());
    }
    else
    {
        if (slot.transients.size() < state.description.cached_plans)
        {
            slot.transients.emplace_back();
            slot.current = static_cast<std::uint32_t>(slot.transients.size() - 1);
        }
        else
        {
            slot.current = static_cast<std::uint32_t>(std::ranges::min_element(slot.transients, {}, &SlotTransients::last_used_frame) -
                                                      slot.transients.begin());
        }
        build_slot(state, slot, slot.transients[slot.current], slot_index);
        ++state.statistics.slot_builds;
        slot.memory_bytes = 0;
        for (const SlotHeap& heap : slot.heaps)
        {
            slot.memory_bytes += heap.size;
        }
        for (const SlotTransients& set : slot.transients)
        {
            slot.memory_bytes += set.unplaced_bytes;
        }
    }
    slot.transients[slot.current].last_used_frame = state.frame;
    prepare_history(state, execution);
    bind_resources(state, execution, slot);
    execution.current_slot = &slot;
    std::uint64_t transient_bytes = 0;
    for (const FrameSlot& each : execution.slots)
    {
        transient_bytes += each.memory_bytes;
    }
    state.statistics.transient_memory_bytes = transient_bytes;

    // Host passes run first, in order: they fill host-visible memory the GPU passes read.
    for (std::uint32_t position = 0; position < plan.passes.size(); ++position)
    {
        const PlannedPass& pass = plan.passes[position];
        if (pass.queue != PassQueue::HOST)
        {
            continue;
        }
        const PassDeclaration& declaration = state.passes[pass.declared];
        PassContext context{state, position};
        declaration.invoke(declaration.callable, context, nullptr);
    }

    // Recording: chunks of each batch, in parallel when a scheduler is given (each chunk its own pool and scratch).
    plan_chunks(state, execution, slot, slot_index);
    prepare_queries_and_events(state, execution, slot, slot_index);
    const auto record = [&](std::uint32_t begin, std::uint32_t end)
    {
        for (std::uint32_t index = begin; index < end; ++index)
        {
            const RecordingChunk& chunk = execution.chunks[index];
            CommandBuffer& command_buffer = *slot.command_buffers[queue_index(chunk.queue)][chunk.pool];
            ChunkRecording recording{state, execution, slot, chunk, execution.scratch[index]};
            switch (chunk.queue)
            {
                case PassQueue::COMPUTE:
                    recording.record<QueueType::COMPUTE>(command_buffer);
                    break;
                case PassQueue::TRANSFER:
                    recording.record<QueueType::TRANSFER>(command_buffer);
                    break;
                default:
                    recording.record<QueueType::GRAPHICS>(command_buffer);
                    break;
            }
        }
    };
    for_each_range(state.description.scheduler, execution.chunks.size(), 1, record);

    // Submission, batch after batch in the plan's order (every signal before its waits): each batch waits for the values of
    // the other queues the plan names, signals its queue's next value; the last batch signals the frame.
    execution.command_buffer_handles.clear();
    for (const RecordingChunk& chunk : execution.chunks)
    {
        execution.command_buffer_handles.push_back(slot.command_buffers[queue_index(chunk.queue)][chunk.pool]->handle());
    }
    const std::array<std::uint64_t, GRAPH_QUEUE_COUNT> base = execution.queue_values;
    std::array<bool, GRAPH_QUEUE_COUNT> first_on_queue{true, true, true};
    std::uint32_t chunk = 0;
    std::uint32_t submissions = 0;
    const auto submit = [&](PassQueue queue, std::span<const CommandBufferHandle> command_buffers)
    {
        const SubmitDescription description{
            .command_buffers = command_buffers,
            .waits = execution.binary_waits,
            .timeline_waits = execution.timeline_waits,
            .signals = execution.binary_signals,
            .timeline_signals = execution.timeline_signals,
        };
        device.queue(queue_type(queue)).submit(std::span{&description, 1});
        ++submissions;
    };
    const auto frame_signals = [&]
    {
        execution.timeline_signals.push_back(
            {.semaphore = execution.frame_timeline->handle(), .value = state.frame, .stages = PipelineStage::ALL_COMMANDS});
        if (execution_description.frame_signal)
        {
            execution.timeline_signals.push_back(*execution_description.frame_signal);
        }
    };
    for (std::uint32_t batch = 0; batch < plan.batches.size(); ++batch)
    {
        const PlannedBatch& planned = plan.batches[batch];
        const std::size_t queue = queue_index(planned.queue);
        execution.timeline_waits.clear();
        execution.timeline_signals.clear();
        execution.binary_waits.clear();
        execution.binary_signals.clear();
        for (const PlannedWait& wait : plan.waits_of(batch))
        {
            const std::size_t other = queue_index(wait.queue);
            const std::uint64_t value = wait.previous_frame ? base[other] : base[other] + wait.value;
            if (value != 0 && execution.queue_timelines[other] != nullptr)
            {
                execution.timeline_waits.push_back({.semaphore = execution.queue_timelines[other]->handle(), .value = value, .stages = wait.stages});
            }
        }
        if (first_on_queue[queue])
        {
            first_on_queue[queue] = false;
            execution.timeline_waits.insert(execution.timeline_waits.end(), execution_description.waits.begin(), execution_description.waits.end());
        }
        for (const PlannedBinarySemaphore& semaphore : plan.binary_semaphores)
        {
            if (semaphore.batch != batch)
            {
                continue;
            }
            const ImportedTexture& texture = state.resources[semaphore.resource].imported_texture;
            if (semaphore.signal)
            {
                execution.binary_signals.push_back({.semaphore = texture.signal, .stages = semaphore.stages});
            }
            else
            {
                execution.binary_waits.push_back({.semaphore = texture.wait, .stages = semaphore.stages});
            }
        }
        if (planned.signal != 0)
        {
            execution.timeline_signals.push_back({.semaphore = execution.queue_timelines[queue]->handle(),
                                                  .value = base[queue] + planned.signal,
                                                  .stages = PipelineStage::ALL_COMMANDS});
        }
        if (planned.last_of_frame)
        {
            frame_signals();
        }
        std::uint32_t end = chunk;
        while (end < execution.chunks.size() && execution.chunks[end].batch == batch)
        {
            ++end;
        }
        submit(planned.queue, std::span{execution.command_buffer_handles}.subspan(chunk, end - chunk));
        chunk = end;
    }
    if (plan.batches.empty() || !plan.batches.back().last_of_frame)
    {
        // Nothing marked the frame's end (no batch at all): an empty submission signals it after every queue's work.
        execution.timeline_waits.clear();
        execution.timeline_signals.clear();
        execution.binary_waits.clear();
        execution.binary_signals.clear();
        for (std::size_t queue = 0; queue < GRAPH_QUEUE_COUNT; ++queue)
        {
            const std::uint64_t value = base[queue] + plan.signals_per_queue[queue];
            if (value != 0 && execution.queue_timelines[queue] != nullptr && queue != queue_index(PassQueue::GRAPHICS))
            {
                execution.timeline_waits.push_back({.semaphore = execution.queue_timelines[queue]->handle(), .value = value, .stages = PipelineStage::ALL_COMMANDS});
            }
        }
        execution.timeline_waits.insert(execution.timeline_waits.end(), execution_description.waits.begin(), execution_description.waits.end());
        frame_signals();
        submit(PassQueue::GRAPHICS, {});
    }
    for (std::size_t queue = 0; queue < GRAPH_QUEUE_COUNT; ++queue)
    {
        execution.queue_values[queue] = base[queue] + plan.signals_per_queue[queue];
    }

    // The frame is the slot's now.
    slot.frame = state.frame;
    execution.last_submitted_frame = state.frame;
    execution.current_slot = nullptr;
    state.executed_frame = state.frame;
    ++state.statistics.frames_executed;
    state.statistics.command_buffers = static_cast<std::uint32_t>(execution.chunks.size());
    state.statistics.submissions = submissions;
}

auto
RenderGraph::pass_timings() const noexcept -> std::span<const PassTiming>
{
    if (m_state->execution == nullptr)
    {
        return {};
    }
    return m_state->execution->timings;
}

void
RenderGraph::set_render_scale(float scale)
{
    if (!(scale > 0.0F && scale <= 1.0F))
    {
        throw InvalidUsageError({
            .backend = m_state->device->backend(),
            .operation = "RenderGraph::set_render_scale",
            .problem = std::format("the render scale {} is not in (0, 1]", scale),
            .suggestion = "textures are made at full size; render a fraction of them (0.5 renders half the width and height)",
        });
    }
    m_state->render_scale = scale;
}

auto
RenderGraph::render_scale() const noexcept -> float
{
    return m_state->render_scale;
}

void
RenderGraph::wait_idle()
{
    if (m_state->execution != nullptr && m_state->execution->last_submitted_frame != 0)
    {
        (void)m_state->execution->frame_timeline->wait(m_state->execution->last_submitted_frame);
    }
}

auto
RenderGraph::completed_frame() const -> std::uint64_t
{
    if (m_state->execution == nullptr || m_state->execution->last_submitted_frame == 0)
    {
        return 0;
    }
    return std::min(m_state->execution->frame_timeline->value(), m_state->execution->last_submitted_frame);
}

void
RenderGraph::wait_for_frame(std::uint64_t frame)
{
    if (m_state->execution == nullptr || m_state->execution->last_submitted_frame == 0 || frame == 0)
    {
        return;
    }
    (void)m_state->execution->frame_timeline->wait(std::min(frame, m_state->execution->last_submitted_frame));
}

// ------------------------------------------------------------------------------------------------- PassContext

PassContext::PassContext(RenderGraphState& state,
                         std::uint32_t position) noexcept
    : m_state{&state}
    , m_position{position}
{
}

auto
PassContext::frame() const noexcept -> std::uint64_t
{
    return m_state->frame;
}

auto
PassContext::pass_name() const noexcept -> std::string_view
{
    return m_state->plan.passes[m_position].name;
}

auto
PassContext::declared(std::uint32_t resource,
                      GraphResourceKind kind,
                      std::string_view operation) const -> const BoundResource&
{
    const PlannedPass& pass = m_state->plan.passes[m_position];

    // A handle of this frame, of the right kind.
    if (resource >= m_state->resources.size() || m_state->resources[resource].kind != kind)
    {
        throw_execution_error(RenderGraphProblem::INVALID_HANDLE, operation, pass.name, std::format("{} {}", kind, resource),
                              std::format("pass '{}' names {} {}, which this frame did not declare", pass.name, kind, resource),
                              "use the handles the frame's declarations returned");
    }

    // Declared by the pass (checked at ValidationLevel::COMMANDS).
    if (m_state->device->validates(ValidationLevel::COMMANDS))
    {
        const PassDeclaration& declaration = m_state->passes[pass.declared];
        bool found = false;
        for (std::uint32_t index = declaration.first_access; index < declaration.first_access + declaration.access_count; ++index)
        {
            if (m_state->accesses[index].resource == resource && m_state->accesses[index].kind == kind)
            {
                found = true;
                break;
            }
        }
        if (!found)
        {
            throw_execution_error(RenderGraphProblem::UNDECLARED_ACCESS, operation, pass.name, resource_name(*m_state, resource),
                                  std::format("pass '{}' uses '{}', which its setup did not declare", pass.name, resource_name(*m_state, resource)),
                                  "declare every resource a pass uses in its setup (read(), write(), read_write(), attachments): the "
                                  "graph orders passes and places barriers from those declarations only");
        }
    }
    return m_state->execution->bound[resource];
}

auto
PassContext::find_view(std::uint32_t resource,
                       TextureRange range,
                       bool attachment) const -> const PhysicalView&
{
    ExecutionState& execution = *m_state->execution;
    const BoundResource& bound = execution.bound[resource];
    const TextureRange resolved = range.resolved(bound.mip_levels, bound.layers);
    const bool attachment_view = attachment && has_depth_and_stencil(bound.format);
    if (resolved.mip_level_count == 0 || resolved.array_layer_count == 0 ||
        resolved.base_mip_level + resolved.mip_level_count > bound.mip_levels ||
        resolved.base_array_layer + resolved.array_layer_count > bound.layers)
    {
        throw_execution_error(RenderGraphProblem::INVALID_SUBRESOURCE, "PassContext::view", pass_name(), resource_name(*m_state, resource),
                              std::format("mip levels {}+{} and layers {}+{} are outside '{}' ({} levels, {} layers)", resolved.base_mip_level,
                                          resolved.mip_level_count, resolved.base_array_layer, resolved.array_layer_count,
                                          resource_name(*m_state, resource), bound.mip_levels, bound.layers),
                              "view subresources the texture has");
    }

    // Views made with the resource (no lock: they never change while passes record).
    if (bound.views != nullptr)
    {
        for (const PhysicalView& view : *bound.views)
        {
            if (view.range == resolved && view.attachment == attachment_view)
            {
                return view;
            }
        }
    }

    // Other views: made the first time a pass asks, kept (with the slot's transients, or for a few frames for imported images).
    const std::scoped_lock lock{execution.views_mutex};
    std::vector<std::unique_ptr<PhysicalView>>& cache =
        bound.imported ? execution.imported_views : execution.current_slot->transients[execution.current_slot->current].extra_views;
    for (const std::unique_ptr<PhysicalView>& view : cache)
    {
        if (view->image == bound.image && view->range == resolved && view->attachment == attachment_view)
        {
            view->last_used_frame = m_state->frame;
            return *view;
        }
    }
    const std::string name = std::format("{}: {} view", m_state->description.debug_name, resource_name(*m_state, resource));
    cache.push_back(std::make_unique<PhysicalView>(
        make_view(*m_state->device, bound.image, bound.dimension, bound.format, bound.layers, resolved, attachment_view, name)));
    cache.back()->last_used_frame = m_state->frame;
    return *cache.back();
}

auto
PassContext::image(GraphTexture texture) const -> ImageHandle
{
    return declared(texture.resource(), GraphResourceKind::TEXTURE, "PassContext::image").image;
}

auto
PassContext::view(GraphTexture texture,
                  TextureRange range) const -> ImageViewHandle
{
    const BoundResource& bound = declared(texture.resource(), GraphResourceKind::TEXTURE, "PassContext::view");
    if (bound.imported && bound.imported_view.is_valid() && range.resolved(bound.mip_levels, bound.layers) ==
                                                                TextureRange::all().resolved(bound.mip_levels, bound.layers))
    {
        return bound.imported_view;
    }
    return find_view(texture.resource(), range, false).handle;
}

auto
PassContext::sampled_index(GraphTexture texture,
                           TextureRange range) const -> SampledImageIndex
{
    const BoundResource& bound = declared(texture.resource(), GraphResourceKind::TEXTURE, "PassContext::sampled_index");
    const bool whole = range.resolved(bound.mip_levels, bound.layers) == TextureRange::all().resolved(bound.mip_levels, bound.layers);
    const SampledImageIndex index = bound.imported && whole && bound.imported_sampled.is_valid()
                                        ? bound.imported_sampled
                                        : find_view(texture.resource(), range, false).sampled;
    if (!index.is_valid())
    {
        throw InvalidUsageError({
            .backend = m_state->device->backend(),
            .operation = "PassContext::sampled_index",
            .problem = std::format("pass '{}': '{}' has no bindless sampled index (not SAMPLED, or not registered)", pass_name(),
                                   resource_name(*m_state, texture.resource())),
            .suggestion = "read it in a sampled state (…_SAMPLED_READ) so that the graph makes it SAMPLED",
        });
    }
    return index;
}

auto
PassContext::storage_index(GraphTexture texture,
                           std::uint32_t level) const -> StorageImageIndex
{
    (void)declared(texture.resource(), GraphResourceKind::TEXTURE, "PassContext::storage_index");
    const StorageImageIndex index = find_view(texture.resource(), TextureRange::mip(level), false).storage;
    if (!index.is_valid())
    {
        throw InvalidUsageError({
            .backend = m_state->device->backend(),
            .operation = "PassContext::storage_index",
            .problem = std::format("pass '{}': '{}' has no bindless storage index (not STORAGE)", pass_name(),
                                   resource_name(*m_state, texture.resource())),
            .suggestion = "access it in a storage state (…_STORAGE_READ or …_STORAGE_WRITE) so that the graph makes it STORAGE",
        });
    }
    return index;
}

auto
PassContext::extent(GraphTexture texture) const -> Extent
{
    return declared(texture.resource(), GraphResourceKind::TEXTURE, "PassContext::extent").extent;
}

auto
PassContext::scaled_extent(GraphTexture texture,
                           std::uint32_t level) const -> Extent
{
    const Extent extent = level_extent(declared(texture.resource(), GraphResourceKind::TEXTURE, "PassContext::scaled_extent").extent, level);
    const float scale = m_state->render_scale;
    return {.width = scaled(extent.width, scale), .height = scaled(extent.height, scale), .depth = extent.depth};
}

auto
PassContext::buffer(GraphBuffer buffer) const -> BufferHandle
{
    return declared(buffer.resource(), GraphResourceKind::BUFFER, "PassContext::buffer").buffer;
}

auto
PassContext::storage_index(GraphBuffer buffer) const -> StorageBufferIndex
{
    const BoundResource& bound = declared(buffer.resource(), GraphResourceKind::BUFFER, "PassContext::storage_index");
    if (!bound.storage_index.is_valid())
    {
        throw InvalidUsageError({
            .backend = m_state->device->backend(),
            .operation = "PassContext::storage_index",
            .problem = std::format("pass '{}': '{}' has no bindless storage index (not STORAGE)", pass_name(),
                                   resource_name(*m_state, buffer.resource())),
            .suggestion = "access it in a storage state so that the graph makes it STORAGE (imported buffers: pass their index)",
        });
    }
    return bound.storage_index;
}

auto
PassContext::mapped_memory(GraphBuffer buffer) const -> std::span<std::byte>
{
    const BoundResource& bound = declared(buffer.resource(), GraphResourceKind::BUFFER, "PassContext::mapped_memory");
    if (!bound.buffer.is_valid())
    {
        return {}; // a transient no kept pass reads: no object, nothing to write
    }
    if (bound.mapped.empty())
    {
        throw InvalidUsageError({
            .backend = m_state->device->backend(),
            .operation = "PassContext::mapped_memory",
            .problem = std::format("pass '{}': '{}' is not a host-visible buffer of the graph", pass_name(), resource_name(*m_state, buffer.resource())),
            .suggestion = "create it with MemoryLocation::HOST_UPLOAD (or HOST_READBACK); imported buffers are mapped by their owner",
        });
    }
    return bound.mapped;
}

auto
PassContext::acceleration_structure(GraphAccelerationStructure structure) const -> AccelerationStructureHandle
{
    return declared(structure.resource(), GraphResourceKind::ACCELERATION_STRUCTURE, "PassContext::acceleration_structure").acceleration_structure;
}

auto
PassContext::render_area() const noexcept -> Rectangle
{
    const Rectangle area = m_state->plan.passes[m_position].render_area;
    const float scale = m_state->render_scale;
    return {.x = area.x, .y = area.y, .width = scaled(area.width, scale), .height = scaled(area.height, scale)};
}

auto
PassContext::render_scale() const noexcept -> float
{
    return m_state->render_scale;
}

} // namespace gfx::render_graph
