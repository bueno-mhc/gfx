// GraphicsGpuSink: objects in a table with generations (gfx buffers, images and views owned there), staging regions of one
// mapped buffer, a command pool per region, the open recording (a transfer recorder over the region's next command buffer),
// textures moved in and out of TRANSFER_DESTINATION around each submission, a timeline semaphore numbering submissions,
// destructions held until the submissions before them completed.
module;

#define GFX_PROFILE_CATEGORY ::gfx::profiler::ProfilerCategory::ASSETS
#include <gfx/profiler.hpp>

module gfx.assets.graphics;

import std;
import gfx.core.enums;
import gfx.core.handles;
import gfx.core.log;
import gfx.profiler;
import gfx.enums;
import gfx.errors;
import gfx.handles;
import gfx.interface;
import gfx.assets;

namespace gfx::assets
{

namespace
{

constexpr std::string_view ORIGIN = "gfx::assets::GRAPHICS";

/// @p value rounded up to a multiple of @p alignment (a power of two, or 0/1 for none).
constexpr auto
align_up(std::uint64_t value,
         std::uint64_t alignment) noexcept -> std::uint64_t
{
    return alignment <= 1 ? value : (value + alignment - 1) / alignment * alignment;
}

/// The gfx usage of a buffer of usage @p usage (a copy destination and source besides: uploads, readbacks, moves).
constexpr auto
buffer_usage(GpuBufferUsage usage) noexcept -> BufferUsage
{
    BufferUsage translated = BufferUsage::TRANSFER_DESTINATION | BufferUsage::TRANSFER_SOURCE;
    if (has_any(usage, GpuBufferUsage::VERTICES))
    {
        translated |= BufferUsage::VERTEX;
    }
    if (has_any(usage, GpuBufferUsage::INDICES))
    {
        translated |= BufferUsage::INDEX;
    }
    if (has_any(usage, GpuBufferUsage::STORAGE))
    {
        translated |= BufferUsage::STORAGE;
    }
    if (has_any(usage, GpuBufferUsage::UNIFORM))
    {
        translated |= BufferUsage::UNIFORM;
    }
    if (has_any(usage, GpuBufferUsage::INDIRECT))
    {
        translated |= BufferUsage::INDIRECT;
    }
    return translated;
}

/// The gfx format of the Vulkan format @p format (both name their formats as Vulkan does), if gfx has it.
auto
graphics_format(TextureFormat format) noexcept -> std::optional<Format>
{
    if (format == TextureFormat::UNDEFINED)
    {
        return std::nullopt;
    }
    return from_string<Format>(to_string(format));
}

/// The bytes of a texture of @p description in @p format (every mip level, layer and face).
auto
texture_bytes(const GpuTextureDescription& description,
              Format format) noexcept -> std::uint64_t
{
    const FormatProperties& properties = format_properties(format);
    const std::uint64_t block_width = std::max<std::uint64_t>(properties.block_width, 1);
    const std::uint64_t block_height = std::max<std::uint64_t>(properties.block_height, 1);
    std::uint64_t total = 0;
    for (std::uint32_t level = 0; level < std::max(1U, description.mip_levels); ++level)
    {
        const std::uint64_t width = std::max(1U, description.width >> level);
        const std::uint64_t height = std::max(1U, description.height >> level);
        const std::uint64_t depth = std::max(1U, description.depth >> level);
        total += (width + block_width - 1) / block_width * ((height + block_height - 1) / block_height) * depth * properties.bytes_per_block;
    }
    const std::uint64_t faces = has_any(description.flags, GpuTextureFlag::CUBE) ? 6 : 1;
    return total * std::max(1U, description.layers) * faces;
}

/// The error a graphics exception becomes.
auto
creation_error(const std::exception_ptr& exception) noexcept -> AssetError
{
    try
    {
        std::rethrow_exception(exception);
    }
    catch (const OutOfMemoryError&)
    {
        return AssetError{.code = AssetErrorCode::OUT_OF_MEMORY, .message = "the device is out of memory"};
    }
    catch (const BackendCapabilityError&)
    {
        return AssetError{.code = AssetErrorCode::UPLOAD_FAILED, .message = "the device cannot make an object of this description"};
    }
    catch (const std::bad_alloc&)
    {
        return AssetError{.code = AssetErrorCode::OUT_OF_MEMORY, .message = "no memory for the object"};
    }
    catch (...)
    {
        return AssetError{.code = AssetErrorCode::UPLOAD_FAILED, .message = "the device refused the object"};
    }
}

} // namespace

struct GraphicsGpuSink::State
{
    /// A buffer or a texture.
    struct Object
    {
        std::unique_ptr<Buffer> buffer{};
        std::unique_ptr<Image> image{};
        std::unique_ptr<ImageView> view{};
        std::uint32_t generation = 0;
        bool alive = false;
        bool destroying = false;
        bool texture = false;
        bool sampled = false; // a texture uploaded before: in SHADER_SAMPLED_READ
        bool touched = false; // a texture in TRANSFER_DESTINATION during the open recording
        std::uint64_t bytes = 0;
    };

    /// A destruction waiting for submission @p fence.
    struct Pending
    {
        std::uint32_t index = 0;
        std::uint64_t fence = 0;
    };

    /// The staging and commands of a frame in flight.
    struct Region
    {
        std::unique_ptr<CommandPool> pool{};
        std::vector<std::unique_ptr<CommandBuffer>> command_buffers{};
        std::size_t used = 0;
        std::uint64_t fence = 0;
    };

    GraphicsGpuSinkDescription description{};
    Device* device = nullptr;
    Queue* queue = nullptr;
    std::string name_prefix{};
    std::vector<Object> objects{};
    std::vector<std::uint32_t> free_objects{};
    std::uint32_t fresh = 0;
    std::vector<Pending> pending{};
    std::unique_ptr<Buffer> staging{};
    std::span<std::byte> staging_memory{};
    std::vector<Region> regions{};
    std::unique_ptr<TimelineSemaphore> timeline{};
    std::optional<Recorder<QueueType::TRANSFER>> recorder{};
    CommandBuffer* recording = nullptr;
    std::vector<std::uint32_t> touched{};
    std::uint32_t region = 0;
    std::optional<std::uint64_t> frame{};
    std::uint64_t region_used = 0;
    bool region_usable = true;
    std::uint64_t submitted = 0;
    mutable std::uint64_t completed = 0;
    GpuSinkStatistics statistics{};

    /// The object @p index / @p generation names, if it is alive.
    [[nodiscard]] auto find(std::uint32_t index,
                            std::uint32_t generation,
                            bool texture) noexcept -> Object*
    {
        if (index >= objects.size())
        {
            return nullptr;
        }
        Object& object = objects[index];
        return object.alive && object.generation == generation && object.texture == texture ? &object : nullptr;
    }

    [[nodiscard]] auto find(std::uint32_t index,
                            std::uint32_t generation,
                            bool texture) const noexcept -> const Object*
    {
        return const_cast<State*>(this)->find(index, generation, texture);
    }

    /// A free slot of the table, or NO_ASSET_INDEX when maximum_objects are alive.
    auto take_slot() noexcept -> std::uint32_t
    {
        if (!free_objects.empty())
        {
            const std::uint32_t index = free_objects.back();
            free_objects.pop_back();
            return index;
        }
        return fresh < objects.size() ? fresh++ : NO_ASSET_INDEX;
    }

    /// The completed fence (the timeline's value; the last one read when reading fails).
    auto refresh_completed() const noexcept -> std::uint64_t
    {
        try
        {
            completed = std::max(completed, timeline->value());
        }
        catch (...)
        {
            // A lost device: the value stays where it was; the manager's assets wait (and the device's loss surfaces
            // elsewhere).
        }
        return completed;
    }

    /// Runs the destructions whose submissions completed (the device's deleter then waits for the GPU's other uses).
    void collect() noexcept
    {
        const std::uint64_t done = refresh_completed();
        std::erase_if(pending,
                      [&](const Pending& waiting)
                      {
                          if (waiting.fence > done)
                          {
                              return false;
                          }
                          Object& object = objects[waiting.index];
                          statistics.live_bytes -= object.bytes;
                          (object.texture ? statistics.live_textures : statistics.live_buffers) -= 1;
                          (object.texture ? statistics.textures_destroyed : statistics.buffers_destroyed) += 1;
                          --statistics.pending_destructions;
                          object.view.reset();
                          object.image.reset();
                          object.buffer.reset();
                          object.alive = false;
                          object.destroying = false;
                          free_objects.push_back(waiting.index);
                          return true;
                      });
    }

    /// Holds @p index's destruction until the submissions made so far (and the open recording's) completed.
    void defer_destruction(std::uint32_t index,
                           std::uint32_t generation,
                           bool texture) noexcept
    {
        Object* object = find(index, generation, texture);
        if (object == nullptr || object->destroying)
        {
            ++statistics.misuses;
            return;
        }
        object->destroying = true;
        ++statistics.pending_destructions;
        pending.push_back(Pending{.index = index, .fence = submitted + (recorder ? 1 : 0)});
        collect();
    }

    /// The open recording, begun on the region's next command buffer when there is none.
    auto recording_now() -> Recorder<QueueType::TRANSFER>&
    {
        if (!recorder)
        {
            Region& current = regions[region];
            if (current.used == current.command_buffers.size())
            {
                current.command_buffers.push_back(current.pool->allocate(CommandBufferLevel::PRIMARY, std::format("{} uploads", name_prefix)));
            }
            recording = current.command_buffers[current.used++].get();
            recorder.emplace(*recording);
        }
        return *recorder;
    }

    /// The whole range of texture @p object's image.
    [[nodiscard]] static auto whole(const Object& object) noexcept -> ImageSubresourceRange
    {
        return ImageSubresourceRange{.aspects = ImageAspect::COLOR,
                                     .base_mip_level = 0,
                                     .mip_level_count = object.image->mip_level_count(),
                                     .base_array_layer = 0,
                                     .array_layer_count = object.image->array_layer_count()};
    }
};

GraphicsGpuSink::GraphicsGpuSink(GraphicsGpuSinkDescription description)
    : m_state{std::make_unique<State>()}
{
    // Checked, then the staging buffer, a pool per region, the timeline.
    std::vector<std::string> problems;
    if (description.device == nullptr)
    {
        problems.emplace_back("no device (GraphicsGpuSinkDescription::device is nullptr)");
    }
    if (description.staging_bytes_per_frame == 0 || description.frames_in_flight == 0 || description.maximum_objects == 0)
    {
        problems.emplace_back("staging_bytes_per_frame, frames_in_flight and maximum_objects must be at least 1");
    }
    if (!problems.empty())
    {
        throw AssetManagerError({.subsystem = AssetSubsystem::GRAPHICS,
                                 .operation = "GraphicsGpuSink::GraphicsGpuSink",
                                 .problems = std::move(problems),
                                 .suggestion = "give the sink a device, some staging and at least one frame in flight"});
    }
    State& state = *m_state;
    state.description = description;
    state.device = description.device;
    state.queue = &description.device->queue(description.queue_type);
    state.name_prefix = std::string{description.debug_name};
    state.objects.resize(description.maximum_objects);
    state.free_objects.reserve(description.maximum_objects);
    state.pending.reserve(description.maximum_objects);
    state.touched.reserve(description.maximum_objects);
    const std::string staging_name = std::format("{} staging", state.name_prefix);
    state.staging = state.device->create_buffer({.size = description.staging_bytes_per_frame * description.frames_in_flight,
                                                 .usage = BufferUsage::TRANSFER_SOURCE,
                                                 .location = MemoryLocation::HOST_UPLOAD,
                                                 .bindless = false,
                                                 .debug_name = staging_name});
    state.staging_memory = state.staging->mapped_memory();
    state.regions.resize(description.frames_in_flight);
    for (std::uint32_t region = 0; region < description.frames_in_flight; ++region)
    {
        const std::string pool_name = std::format("{} upload pool {}", state.name_prefix, region);
        state.regions[region].pool = state.device->create_command_pool({.queue_type = description.queue_type, .debug_name = pool_name});
        state.regions[region].command_buffers.reserve(4);
    }
    const std::string timeline_name = std::format("{} uploads", state.name_prefix);
    state.timeline = state.device->create_timeline_semaphore({.initial_value = 0, .debug_name = timeline_name});
}

GraphicsGpuSink::~GraphicsGpuSink()
{
    // What was recorded submitted, every submission waited for, then everything released (objects first).
    State& state = *m_state;
    if (state.recorder)
    {
        static_cast<void>(submit());
    }
    try
    {
        if (state.timeline->wait(state.submitted, std::chrono::seconds{60}) != WaitStatus::SIGNALED)
        {
            log_message(LogSeverity::CRITICAL, ORIGIN, "the uploads did not complete within 60 s while the sink was destroyed");
        }
    }
    catch (...)
    {
        log_message(LogSeverity::CRITICAL, ORIGIN, "waiting for the uploads failed while the sink was destroyed (a lost device?)");
    }
    for (State::Object& object : state.objects)
    {
        object.view.reset();
        object.image.reset();
        object.buffer.reset();
    }
}

auto
GraphicsGpuSink::capabilities() const noexcept -> GpuSinkCapabilities
{
    return GpuSinkCapabilities{.staging_bytes_per_frame = m_state->description.staging_bytes_per_frame,
                               .staging_alignment = 16,
                               .frames_in_flight = m_state->description.frames_in_flight,
                               .sparse_textures = false};
}

void
GraphicsGpuSink::begin_frame(std::uint64_t frame) noexcept
{
    // A recording left open goes first; then this frame's region, reused only when its last copies completed. The frame
    // begun last again: nothing (several users of the sink each begin the frame).
    State& state = *m_state;
    if (state.frame == frame)
    {
        return;
    }
    state.frame = frame;
    if (state.recorder)
    {
        static_cast<void>(submit());
    }
    state.collect();
    state.region = static_cast<std::uint32_t>(frame % state.regions.size());
    State::Region& region = state.regions[state.region];
    state.region_used = 0;
    state.region_usable = region.fence <= state.completed;
    if (state.region_usable && region.used > 0)
    {
        try
        {
            region.pool->reset();
            region.used = 0;
        }
        catch (...)
        {
            state.region_usable = false;
        }
    }
}

auto
GraphicsGpuSink::create_buffer(const GpuBufferDescription& description) noexcept -> std::expected<GpuBufferHandle, AssetError>
{
    State& state = *m_state;
    if (description.size == 0)
    {
        ++state.statistics.creation_failures;
        return std::unexpected(AssetError{.code = AssetErrorCode::UPLOAD_FAILED, .message = "a buffer of 0 bytes"});
    }
    const std::uint32_t index = state.take_slot();
    if (index == NO_ASSET_INDEX)
    {
        ++state.statistics.creation_failures;
        return std::unexpected(AssetError{.code = AssetErrorCode::LIMIT_EXCEEDED, .message = "the sink holds maximum_objects objects"});
    }
    State::Object& object = state.objects[index];
    try
    {
        object.buffer = state.device->create_buffer({.size = description.size,
                                                     .usage = buffer_usage(description.usage),
                                                     .location = MemoryLocation::DEVICE_LOCAL,
                                                     .sharing = SharingMode::CONCURRENT,
                                                     .bindless = has_any(description.usage, GpuBufferUsage::STORAGE),
                                                     .debug_name = description.name.empty() ? std::string_view{state.name_prefix} : description.name});
    }
    catch (...)
    {
        state.free_objects.push_back(index);
        ++state.statistics.creation_failures;
        return std::unexpected(creation_error(std::current_exception()));
    }
    object.generation = object.generation >= MAXIMUM_HANDLE_GENERATION ? 1 : object.generation + 1;
    object.alive = true;
    object.destroying = false;
    object.texture = false;
    object.bytes = description.size;
    ++state.statistics.buffers_created;
    ++state.statistics.live_buffers;
    state.statistics.live_bytes += description.size;
    return GpuBufferHandle::create(handle_key(), index, object.generation);
}

auto
GraphicsGpuSink::create_texture(const GpuTextureDescription& description) noexcept -> std::expected<GpuTextureHandle, AssetError>
{
    // An image of the description's format and shape (cube: six layers per layer; volume: 3D), sampled, and its view of
    // every level and layer (registered in the bindless table).
    State& state = *m_state;
    const std::optional<Format> mapped = graphics_format(description.format);
    if (description.width == 0 || description.height == 0 || description.depth == 0 || !mapped)
    {
        ++state.statistics.creation_failures;
        return std::unexpected(AssetError{.code = AssetErrorCode::UPLOAD_FAILED, .message = "a texture of 0 texels or of an unknown format"});
    }
    if (has_any(description.flags, GpuTextureFlag::SPARSE))
    {
        ++state.statistics.creation_failures;
        return std::unexpected(AssetError{.code = AssetErrorCode::UPLOAD_FAILED, .message = "sparse textures come with virtual textures (AM6)"});
    }
    const std::uint32_t index = state.take_slot();
    if (index == NO_ASSET_INDEX)
    {
        ++state.statistics.creation_failures;
        return std::unexpected(AssetError{.code = AssetErrorCode::LIMIT_EXCEEDED, .message = "the sink holds maximum_objects objects"});
    }
    const Format format = *mapped;
    const bool cube = has_any(description.flags, GpuTextureFlag::CUBE);
    const bool volume = has_any(description.flags, GpuTextureFlag::VOLUME);
    const bool array = has_any(description.flags, GpuTextureFlag::ARRAY);
    const std::uint32_t layers = std::max(1U, description.layers) * (cube ? 6U : 1U);
    State::Object& object = state.objects[index];
    try
    {
        const std::string_view name = description.name.empty() ? std::string_view{state.name_prefix} : description.name;
        object.image = state.device->create_image({.dimension = volume ? ImageDimension::THREE_DIMENSIONAL : ImageDimension::TWO_DIMENSIONAL,
                                                   .format = format,
                                                   .extent = Extent{.width = description.width, .height = description.height, .depth = volume ? description.depth : 1},
                                                   .mip_level_count = std::max(1U, description.mip_levels),
                                                   .array_layer_count = layers,
                                                   .usage = ImageUsage::SAMPLED | ImageUsage::TRANSFER_DESTINATION | ImageUsage::TRANSFER_SOURCE,
                                                   .options = cube ? ImageCreationOption::CUBE_COMPATIBLE : ImageCreationOption::NONE,
                                                   .sharing = SharingMode::CONCURRENT,
                                                   .debug_name = name});
        const ImageViewType type = volume                    ? ImageViewType::THREE_DIMENSIONAL
                                   : cube && layers > 6      ? ImageViewType::CUBE_ARRAY
                                   : cube                    ? ImageViewType::CUBE
                                   : layers > 1 || array     ? ImageViewType::TWO_DIMENSIONAL_ARRAY
                                                             : ImageViewType::TWO_DIMENSIONAL;
        object.view = state.device->create_image_view({.image = object.image->handle(), .type = type, .debug_name = name});
    }
    catch (...)
    {
        object.view.reset();
        object.image.reset();
        state.free_objects.push_back(index);
        ++state.statistics.creation_failures;
        return std::unexpected(creation_error(std::current_exception()));
    }
    object.generation = object.generation >= MAXIMUM_HANDLE_GENERATION ? 1 : object.generation + 1;
    object.alive = true;
    object.destroying = false;
    object.texture = true;
    object.sampled = false;
    object.touched = false;
    object.bytes = texture_bytes(description, format);
    ++state.statistics.textures_created;
    ++state.statistics.live_textures;
    state.statistics.live_bytes += object.bytes;
    return GpuTextureHandle::create(handle_key(), index, object.generation);
}

void
GraphicsGpuSink::destroy(GpuBufferHandle buffer) noexcept
{
    m_state->defer_destruction(buffer.index(handle_key()), buffer.generation(handle_key()), false);
}

void
GraphicsGpuSink::destroy(GpuTextureHandle texture) noexcept
{
    m_state->defer_destruction(texture.index(handle_key()), texture.generation(handle_key()), true);
}

auto
GraphicsGpuSink::allocate_staging(std::uint64_t size,
                                  std::uint32_t alignment) noexcept -> std::optional<StagingAllocation>
{
    State& state = *m_state;
    const std::uint64_t capacity = state.description.staging_bytes_per_frame;
    const std::uint64_t offset = align_up(state.region_used, std::max<std::uint64_t>(alignment, 16));
    if (!state.region_usable || offset > capacity || size > capacity - offset)
    {
        ++state.statistics.staging_refusals;
        return std::nullopt;
    }
    state.region_used = offset + size;
    const std::uint64_t at = std::uint64_t{state.region} * capacity + offset;
    return StagingAllocation{.bytes = state.staging_memory.subspan(static_cast<std::size_t>(at), static_cast<std::size_t>(size)), .offset = at};
}

void
GraphicsGpuSink::copy_to_buffer(const StagingAllocation& source,
                                GpuBufferHandle destination,
                                std::uint64_t offset) noexcept
{
    State& state = *m_state;
    State::Object* object = state.find(destination.index(handle_key()), destination.generation(handle_key()), false);
    if (object == nullptr || object->destroying || offset > object->bytes || source.bytes.size() > object->bytes - offset)
    {
        ++state.statistics.misuses;
        return;
    }
    try
    {
        const std::array regions{BufferCopyRegion{.source_offset = source.offset, .destination_offset = offset, .size = source.bytes.size()}};
        state.recording_now().copy_buffer(state.staging->handle(), object->buffer->handle(), regions);
    }
    catch (...)
    {
        ++state.statistics.misuses;
        log_message(LogSeverity::CRITICAL, ORIGIN, "a copy into a buffer could not be recorded");
        return;
    }
    ++state.statistics.copies;
    state.statistics.bytes_copied += source.bytes.size();
}

void
GraphicsGpuSink::copy_to_texture(const StagingAllocation& source,
                                 GpuTextureHandle destination,
                                 const GpuTextureRegion& region) noexcept
{
    // The texture moved to TRANSFER_DESTINATION before its first copy of the recording (keeping what an earlier upload
    // wrote), then the copy.
    State& state = *m_state;
    State::Object* object = state.find(destination.index(handle_key()), destination.generation(handle_key()), true);
    if (object == nullptr || object->destroying || region.mip_level >= object->image->mip_level_count() || region.layer >= object->image->array_layer_count())
    {
        ++state.statistics.misuses;
        return;
    }
    try
    {
        Recorder<QueueType::TRANSFER>& recorder = state.recording_now();
        if (!object->touched)
        {
            const std::array barriers{image_barrier(object->image->handle(), object->sampled ? ResourceState::SHADER_SAMPLED_READ : ResourceState::UNDEFINED,
                                                    ResourceState::TRANSFER_DESTINATION, State::whole(*object))};
            recorder.barrier({.image_barriers = barriers});
            object->touched = true;
            state.touched.push_back(destination.index(handle_key()));
        }
        const std::array regions{BufferImageCopyRegion{
            .buffer_offset = source.offset,
            .image_subresource = ImageSubresourceLayers{.aspects = ImageAspect::COLOR, .mip_level = region.mip_level, .base_array_layer = region.layer, .array_layer_count = 1},
            .image_offset = Offset{.x = static_cast<std::int32_t>(region.x), .y = static_cast<std::int32_t>(region.y), .z = static_cast<std::int32_t>(region.z)},
            .image_extent = Extent{.width = region.width, .height = region.height, .depth = std::max(1U, region.depth)}}};
        recorder.copy_buffer_to_image(state.staging->handle(), object->image->handle(), ImageLayout::TRANSFER_DESTINATION, regions);
    }
    catch (...)
    {
        ++state.statistics.misuses;
        log_message(LogSeverity::CRITICAL, ORIGIN, "a copy into a texture could not be recorded");
        return;
    }
    ++state.statistics.copies;
    state.statistics.bytes_copied += source.bytes.size();
}

auto
GraphicsGpuSink::submit() noexcept -> GpuFence
{
    // The textures written moved to SHADER_SAMPLED_READ, the recording ended and submitted, signaling the next value.
    State& state = *m_state;
    if (!state.recorder)
    {
        return GpuFence{state.submitted};
    }
    PROFILE_SCOPE("Assets: GPU submit");
    try
    {
        for (const std::uint32_t index : state.touched)
        {
            State::Object& object = state.objects[index];
            const std::array barriers{image_barrier(object.image->handle(), ResourceState::TRANSFER_DESTINATION, ResourceState::SHADER_SAMPLED_READ, State::whole(object))};
            state.recorder->barrier({.image_barriers = barriers});
            object.touched = false;
            object.sampled = true;
        }
        state.touched.clear();
        state.recorder.reset();
        const std::array command_buffers{state.recording->handle()};
        const std::array signals{TimelineSemaphoreSignal{.semaphore = state.timeline->handle(), .value = state.submitted + 1}};
        const std::array batches{SubmitDescription{.command_buffers = command_buffers, .timeline_signals = signals}};
        state.queue->submit(batches);
    }
    catch (...)
    {
        // Not submitted: the fence is signaled from the CPU so nothing waits for ever; the copies are lost (logged).
        log_message(LogSeverity::CRITICAL, ORIGIN, "a submission of uploads failed: its copies are lost");
        state.recorder.reset();
        state.touched.clear();
        try
        {
            state.timeline->signal(state.submitted + 1);
        }
        catch (...)
        {
        }
    }
    state.recording = nullptr;
    ++state.submitted;
    ++state.statistics.submissions;
    state.regions[state.region].fence = state.submitted;
    return GpuFence{state.submitted};
}

auto
GraphicsGpuSink::completed() const noexcept -> GpuFence
{
    return GpuFence{m_state->refresh_completed()};
}

auto
GraphicsGpuSink::submitted() const noexcept -> GpuFence
{
    return GpuFence{m_state->submitted};
}

auto
GraphicsGpuSink::statistics() const noexcept -> GpuSinkStatistics
{
    return m_state->statistics;
}

auto
GraphicsGpuSink::buffer(GpuBufferHandle buffer) const noexcept -> Buffer*
{
    const State::Object* object = m_state->find(buffer.index(handle_key()), buffer.generation(handle_key()), false);
    return object != nullptr ? object->buffer.get() : nullptr;
}

auto
GraphicsGpuSink::image(GpuTextureHandle texture) const noexcept -> Image*
{
    const State::Object* object = m_state->find(texture.index(handle_key()), texture.generation(handle_key()), true);
    return object != nullptr ? object->image.get() : nullptr;
}

auto
GraphicsGpuSink::view(GpuTextureHandle texture) const noexcept -> ImageView*
{
    const State::Object* object = m_state->find(texture.index(handle_key()), texture.generation(handle_key()), true);
    return object != nullptr ? object->view.get() : nullptr;
}

auto
GraphicsGpuSink::shader_index(GpuTextureHandle texture) const noexcept -> std::uint32_t
{
    const ImageView* found = view(texture);
    return found != nullptr ? found->sampled_index().value() : 0;
}

auto
GraphicsGpuSink::shader_index(GpuBufferHandle handle) const noexcept -> std::uint32_t
{
    const Buffer* found = buffer(handle);
    return found != nullptr && found->bindless_index() ? found->bindless_index().value() : 0;
}

auto
GraphicsGpuSink::uploads_wait(PipelineStage stages) const noexcept -> TimelineSemaphoreWait
{
    return TimelineSemaphoreWait{.semaphore = m_state->timeline->handle(), .value = m_state->completed, .stages = stages};
}

auto
GraphicsGpuSink::submissions_wait(PipelineStage stages) const noexcept -> TimelineSemaphoreWait
{
    // The last submission's value: every submission signals the next one (a failed one is signaled from the CPU).
    return TimelineSemaphoreWait{.semaphore = m_state->timeline->handle(), .value = m_state->submitted, .stages = stages};
}

auto
GraphicsGpuSink::queue() const noexcept -> Queue&
{
    return *m_state->queue;
}

} // namespace gfx::assets
