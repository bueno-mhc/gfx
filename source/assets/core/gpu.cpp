// The sinks without a GPU: NullGpuSink (numbers and counts) and SimulatedGpuSink (objects in a table with generations,
// staging regions per frame in flight, submissions completing a set number of frames later, deferred destruction,
// injected failures). Both reserve their memory at construction: driving them allocates nothing (except the contents
// SimulatedGpuSink keeps when asked to).
module gfx.assets.core;

import std;
import gfx.core.enums;
import gfx.core.handles;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;

namespace gfx::assets
{

namespace
{

/// @p value rounded up to a multiple of @p alignment (a power of two, or 0/1 for none).
constexpr auto
align_up(std::uint64_t value,
         std::uint32_t alignment) noexcept -> std::uint64_t
{
    return alignment <= 1 ? value : (value + alignment - 1) / alignment * alignment;
}

/// The bytes a texture holds (every mip level, layer and face; 4 bytes a texel when its format is UNDEFINED).
constexpr auto
texture_bytes(const GpuTextureDescription& description) noexcept -> std::uint64_t
{
    const TextureFormat format = description.format == TextureFormat::UNDEFINED ? TextureFormat::R8G8B8A8_UNORM : description.format;
    std::uint64_t total = 0;
    for (std::uint32_t level = 0; level < std::max(1U, description.mip_levels); ++level)
    {
        total += texture_level_bytes(format, std::max(1U, description.width >> level), std::max(1U, description.height >> level), std::max(1U, description.depth >> level));
    }
    const std::uint32_t faces = has_any(description.flags, GpuTextureFlag::CUBE) ? 6 : 1;
    return total * std::max(1U, description.layers) * faces;
}

} // namespace

// ================================================================================================= NullGpuSink

NullGpuSink::NullGpuSink(std::uint64_t staging_bytes)
    : m_staging(static_cast<std::size_t>(staging_bytes))
{
}

NullGpuSink::~NullGpuSink() = default;

auto
NullGpuSink::capabilities() const noexcept -> GpuSinkCapabilities
{
    return GpuSinkCapabilities{.staging_bytes_per_frame = m_staging.size(), .staging_alignment = 16, .frames_in_flight = 1, .sparse_textures = false};
}

void
NullGpuSink::begin_frame(std::uint64_t frame) noexcept
{
    if (m_frame == frame)
    {
        return;
    }
    m_frame = frame;
    m_staging_used = 0;
}

auto
NullGpuSink::create_buffer(const GpuBufferDescription& description) noexcept -> std::expected<GpuBufferHandle, AssetError>
{
    if (description.size == 0)
    {
        ++m_statistics.creation_failures;
        return std::unexpected(AssetError{.code = AssetErrorCode::UPLOAD_FAILED, .message = "a buffer of 0 bytes"});
    }
    ++m_statistics.buffers_created;
    ++m_statistics.live_buffers;
    m_statistics.live_bytes += description.size;
    const std::uint32_t index = m_next_object++ & MAXIMUM_HANDLE_INDEX;
    return GpuBufferHandle::create(handle_key(), index, 1);
}

auto
NullGpuSink::create_texture(const GpuTextureDescription& description) noexcept -> std::expected<GpuTextureHandle, AssetError>
{
    if (description.width == 0 || description.height == 0 || description.depth == 0)
    {
        ++m_statistics.creation_failures;
        return std::unexpected(AssetError{.code = AssetErrorCode::UPLOAD_FAILED, .message = "a texture of 0 texels"});
    }
    ++m_statistics.textures_created;
    ++m_statistics.live_textures;
    m_statistics.live_bytes += texture_bytes(description);
    const std::uint32_t index = m_next_object++ & MAXIMUM_HANDLE_INDEX;
    return GpuTextureHandle::create(handle_key(), index, 1);
}

void
NullGpuSink::destroy(GpuBufferHandle buffer) noexcept
{
    if (!buffer || m_statistics.live_buffers == 0)
    {
        ++m_statistics.misuses;
        return;
    }
    ++m_statistics.buffers_destroyed;
    --m_statistics.live_buffers;
}

void
NullGpuSink::destroy(GpuTextureHandle texture) noexcept
{
    if (!texture || m_statistics.live_textures == 0)
    {
        ++m_statistics.misuses;
        return;
    }
    ++m_statistics.textures_destroyed;
    --m_statistics.live_textures;
}

auto
NullGpuSink::allocate_staging(std::uint64_t size,
                              std::uint32_t alignment) noexcept -> std::optional<StagingAllocation>
{
    const std::uint64_t offset = align_up(m_staging_used, alignment);
    if (offset > m_staging.size() || size > m_staging.size() - offset)
    {
        ++m_statistics.staging_refusals;
        return std::nullopt;
    }
    m_staging_used = offset + size;
    return StagingAllocation{.bytes = std::span{m_staging}.subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(size)), .offset = offset};
}

void
NullGpuSink::copy_to_buffer(const StagingAllocation& source,
                            GpuBufferHandle destination,
                            [[maybe_unused]] std::uint64_t offset) noexcept
{
    if (!destination)
    {
        ++m_statistics.misuses;
        return;
    }
    ++m_statistics.copies;
    m_statistics.bytes_copied += source.bytes.size();
    m_recorded = true;
}

void
NullGpuSink::copy_to_texture(const StagingAllocation& source,
                             GpuTextureHandle destination,
                             [[maybe_unused]] const GpuTextureRegion& region) noexcept
{
    if (!destination)
    {
        ++m_statistics.misuses;
        return;
    }
    ++m_statistics.copies;
    m_statistics.bytes_copied += source.bytes.size();
    m_recorded = true;
}

auto
NullGpuSink::submit() noexcept -> GpuFence
{
    if (m_recorded)
    {
        ++m_fence;
        ++m_statistics.submissions;
        m_recorded = false;
    }
    return GpuFence{m_fence};
}

auto
NullGpuSink::completed() const noexcept -> GpuFence
{
    return GpuFence{m_fence};
}

auto
NullGpuSink::submitted() const noexcept -> GpuFence
{
    return GpuFence{m_fence};
}

auto
NullGpuSink::statistics() const noexcept -> GpuSinkStatistics
{
    return m_statistics;
}

// ================================================================================================= SimulatedGpuSink

struct SimulatedGpuSink::State
{
    /// A buffer or texture.
    struct Object
    {
        std::uint32_t generation = 0;
        bool alive = false;
        bool destroying = false;
        bool texture = false;
        std::uint64_t bytes = 0;
        std::vector<std::byte> contents{};
        GpuTextureDescription texture_description{}; // name dropped: only sizes and the format
    };

    /// A destruction waiting for @p fence.
    struct Pending
    {
        std::uint32_t index = 0;
        std::uint64_t fence = 0;
    };

    /// A submission completing at the begin_frame() of frame @p completes.
    struct Submission
    {
        std::uint64_t fence = 0;
        std::uint64_t completes = 0;
    };

    SimulatedGpuSinkDescription description{};
    std::vector<Object> objects{};
    std::vector<std::uint32_t> free_objects{};
    std::uint32_t fresh = 0;
    std::vector<Pending> pending{};
    std::vector<Submission> submissions{};
    std::vector<std::byte> staging{};
    std::vector<std::uint64_t> region_fences{};
    std::uint64_t frame = 0;
    bool frame_begun = false;
    std::uint32_t region = 0;
    std::uint64_t region_used = 0;
    bool region_usable = true;
    std::uint64_t fence = 0;
    std::uint64_t completed = 0;
    std::uint64_t creations = 0;
    bool recorded = false;
    GpuSinkStatistics statistics{};

    /// The object @p index / @p generation names, if it exists.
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

    /// A free object slot, or why there is none.
    [[nodiscard]] auto make(std::uint64_t bytes,
                            bool texture,
                            const GpuTextureDescription& texture_description = {}) noexcept -> std::expected<std::pair<std::uint32_t, std::uint32_t>, AssetError>
    {
        ++creations;
        if (description.fail_every_creation != 0 && creations % description.fail_every_creation == 0)
        {
            ++statistics.creation_failures;
            return std::unexpected(AssetError{.code = AssetErrorCode::UPLOAD_FAILED, .message = "creation failure injected by SimulatedGpuSink"});
        }
        if (description.memory_bytes != 0 && statistics.live_bytes + bytes > description.memory_bytes)
        {
            ++statistics.creation_failures;
            return std::unexpected(AssetError{.code = AssetErrorCode::OUT_OF_MEMORY, .message = "the simulated GPU memory is full"});
        }
        std::uint32_t index = 0;
        if (!free_objects.empty())
        {
            index = free_objects.back();
            free_objects.pop_back();
        }
        else if (fresh < objects.size())
        {
            index = fresh++;
        }
        else
        {
            ++statistics.creation_failures;
            return std::unexpected(AssetError{.code = AssetErrorCode::LIMIT_EXCEEDED, .message = "the simulated GPU holds maximum_objects objects"});
        }
        Object& object = objects[index];
        object.generation = object.generation >= MAXIMUM_HANDLE_GENERATION ? 1 : object.generation + 1;
        object.alive = true;
        object.destroying = false;
        object.texture = texture;
        object.bytes = bytes;
        object.texture_description = texture_description;
        object.texture_description.name = {};
        const bool kept_texture = description.keep_texture_contents && texture && texture_description.depth == 1 && texture_description.mip_levels == 1 &&
                                  texture_format_block(texture_description.format).bytes != 0;
        if ((description.keep_buffer_contents && !texture) || kept_texture)
        {
            try
            {
                object.contents.assign(static_cast<std::size_t>(bytes), std::byte{0});
            }
            catch (...)
            {
                object.contents.clear();
            }
        }
        statistics.live_bytes += bytes;
        (texture ? statistics.live_textures : statistics.live_buffers) += 1;
        (texture ? statistics.textures_created : statistics.buffers_created) += 1;
        return std::pair{index, object.generation};
    }

    /// Destroys @p object's slot @p index once every submission so far completed.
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
        if (pending.size() == pending.capacity())
        {
            // More destructions pending than objects can exist: impossible (each object is destroyed once).
            ++statistics.misuses;
            return;
        }
        pending.push_back(Pending{.index = index, .fence = fence + (recorded ? 1 : 0)});
        collect();
    }

    /// Runs the destructions whose fence passed.
    void collect() noexcept
    {
        std::erase_if(pending,
                      [&](const Pending& waiting)
                      {
                          if (waiting.fence > completed)
                          {
                              return false;
                          }
                          Object& object = objects[waiting.index];
                          statistics.live_bytes -= object.bytes;
                          (object.texture ? statistics.live_textures : statistics.live_buffers) -= 1;
                          (object.texture ? statistics.textures_destroyed : statistics.buffers_destroyed) += 1;
                          --statistics.pending_destructions;
                          object.alive = false;
                          object.destroying = false;
                          object.contents.clear();
                          free_objects.push_back(waiting.index);
                          return true;
                      });
    }
};

SimulatedGpuSink::SimulatedGpuSink(SimulatedGpuSinkDescription description)
    : m_state{std::make_unique<State>()}
{
    State& state = *m_state;
    state.description = description;
    state.description.frames_in_flight = std::max(1U, description.frames_in_flight);
    state.objects.resize(description.maximum_objects);
    state.free_objects.reserve(description.maximum_objects);
    state.pending.reserve(description.maximum_objects);
    state.submissions.reserve(4096);
    state.staging.resize(static_cast<std::size_t>(description.staging_bytes_per_frame * state.description.frames_in_flight));
    state.region_fences.assign(state.description.frames_in_flight, 0);
}

SimulatedGpuSink::~SimulatedGpuSink() = default;

auto
SimulatedGpuSink::capabilities() const noexcept -> GpuSinkCapabilities
{
    return GpuSinkCapabilities{.staging_bytes_per_frame = m_state->description.staging_bytes_per_frame,
                               .staging_alignment = 16,
                               .frames_in_flight = m_state->description.frames_in_flight,
                               .sparse_textures = false};
}

void
SimulatedGpuSink::begin_frame(std::uint64_t frame) noexcept
{
    // Submissions due by this frame complete; destructions they allowed run; this frame's staging region is reused only
    // when the copies of its last frame completed (otherwise the frame has no staging: the GPU is behind).
    State& state = *m_state;
    if (state.frame_begun && state.frame == frame)
    {
        return;
    }
    state.frame_begun = true;
    state.frame = frame;
    std::erase_if(state.submissions,
                  [&](const State::Submission& submission)
                  {
                      if (submission.completes > frame)
                      {
                          return false;
                      }
                      state.completed = std::max(state.completed, submission.fence);
                      return true;
                  });
    state.collect();
    state.region = static_cast<std::uint32_t>(frame % state.description.frames_in_flight);
    state.region_used = 0;
    state.region_usable = state.region_fences[state.region] <= state.completed;
}

auto
SimulatedGpuSink::create_buffer(const GpuBufferDescription& description) noexcept -> std::expected<GpuBufferHandle, AssetError>
{
    if (description.size == 0)
    {
        ++m_state->statistics.creation_failures;
        return std::unexpected(AssetError{.code = AssetErrorCode::UPLOAD_FAILED, .message = "a buffer of 0 bytes"});
    }
    const auto made = m_state->make(description.size, false);
    if (!made)
    {
        return std::unexpected(made.error());
    }
    return GpuBufferHandle::create(handle_key(), made->first, made->second);
}

auto
SimulatedGpuSink::create_texture(const GpuTextureDescription& description) noexcept -> std::expected<GpuTextureHandle, AssetError>
{
    if (description.width == 0 || description.height == 0 || description.depth == 0)
    {
        ++m_state->statistics.creation_failures;
        return std::unexpected(AssetError{.code = AssetErrorCode::UPLOAD_FAILED, .message = "a texture of 0 texels"});
    }
    const auto made = m_state->make(texture_bytes(description), true, description);
    if (!made)
    {
        return std::unexpected(made.error());
    }
    return GpuTextureHandle::create(handle_key(), made->first, made->second);
}

void
SimulatedGpuSink::destroy(GpuBufferHandle buffer) noexcept
{
    m_state->defer_destruction(buffer.index(handle_key()), buffer.generation(handle_key()), false);
}

void
SimulatedGpuSink::destroy(GpuTextureHandle texture) noexcept
{
    m_state->defer_destruction(texture.index(handle_key()), texture.generation(handle_key()), true);
}

auto
SimulatedGpuSink::allocate_staging(std::uint64_t size,
                                   std::uint32_t alignment) noexcept -> std::optional<StagingAllocation>
{
    State& state = *m_state;
    const std::uint64_t offset = align_up(state.region_used, alignment);
    if (!state.region_usable || offset > state.description.staging_bytes_per_frame || size > state.description.staging_bytes_per_frame - offset)
    {
        ++state.statistics.staging_refusals;
        return std::nullopt;
    }
    state.region_used = offset + size;
    const std::uint64_t at = std::uint64_t{state.region} * state.description.staging_bytes_per_frame + offset;
    return StagingAllocation{.bytes = std::span{state.staging}.subspan(static_cast<std::size_t>(at), static_cast<std::size_t>(size)), .offset = at};
}

void
SimulatedGpuSink::copy_to_buffer(const StagingAllocation& source,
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
    if (!object->contents.empty())
    {
        std::ranges::copy(source.bytes, object->contents.begin() + static_cast<std::ptrdiff_t>(offset));
    }
    ++state.statistics.copies;
    state.statistics.bytes_copied += source.bytes.size();
    state.recorded = true;
}

void
SimulatedGpuSink::copy_to_texture(const StagingAllocation& source,
                                  GpuTextureHandle destination,
                                  const GpuTextureRegion& region) noexcept
{
    State& state = *m_state;
    State::Object* object = state.find(destination.index(handle_key()), destination.generation(handle_key()), true);
    if (object == nullptr || object->destroying)
    {
        ++state.statistics.misuses;
        return;
    }
    if (!object->contents.empty())
    {
        // Rows of whole blocks into the layer's rows of blocks; a region outside the texture, not on block boundaries, or
        // larger than the staging is a misuse (nothing copied).
        const GpuTextureDescription& texture = object->texture_description;
        const TextureFormatBlock block = texture_format_block(texture.format);
        const std::uint64_t blocks_across = (std::uint64_t{texture.width} + block.width - 1) / block.width;
        const std::uint64_t layer_bytes = texture_level_bytes(texture.format, texture.width, texture.height);
        const std::uint64_t rows = (std::uint64_t{region.height} + block.height - 1) / block.height;
        const std::uint64_t row_bytes = (std::uint64_t{region.width} + block.width - 1) / block.width * block.bytes;
        const bool inside = region.mip_level == 0 && region.z == 0 && region.depth == 1 && region.layer < texture.layers &&
                            std::uint64_t{region.x} + region.width <= texture.width && std::uint64_t{region.y} + region.height <= texture.height &&
                            region.x % block.width == 0 && region.y % block.height == 0 && rows * row_bytes <= source.bytes.size();
        if (!inside)
        {
            ++state.statistics.misuses;
            return;
        }
        for (std::uint64_t row = 0; row < rows; ++row)
        {
            const std::uint64_t at = region.layer * layer_bytes + ((region.y / block.height + row) * blocks_across + region.x / block.width) * block.bytes;
            std::ranges::copy(source.bytes.subspan(static_cast<std::size_t>(row * row_bytes), static_cast<std::size_t>(row_bytes)),
                              object->contents.begin() + static_cast<std::ptrdiff_t>(at));
        }
    }
    ++state.statistics.copies;
    state.statistics.bytes_copied += source.bytes.size();
    state.recorded = true;
}

auto
SimulatedGpuSink::submit() noexcept -> GpuFence
{
    State& state = *m_state;
    if (!state.recorded)
    {
        return GpuFence{state.fence};
    }
    state.recorded = false;
    ++state.fence;
    ++state.statistics.submissions;
    state.region_fences[state.region] = state.fence;
    if (state.description.fence_latency_frames == 0 || state.submissions.size() == state.submissions.capacity())
    {
        // Completes at once (no latency, or too many submissions waiting to be tracked).
        state.completed = state.fence;
        state.collect();
    }
    else
    {
        state.submissions.push_back(State::Submission{.fence = state.fence, .completes = state.frame + state.description.fence_latency_frames});
    }
    return GpuFence{state.fence};
}

auto
SimulatedGpuSink::completed() const noexcept -> GpuFence
{
    return GpuFence{m_state->completed};
}

auto
SimulatedGpuSink::submitted() const noexcept -> GpuFence
{
    return GpuFence{m_state->fence};
}

auto
SimulatedGpuSink::statistics() const noexcept -> GpuSinkStatistics
{
    return m_state->statistics;
}

auto
SimulatedGpuSink::contents(GpuBufferHandle buffer) const noexcept -> std::span<const std::byte>
{
    State::Object* object = m_state->find(buffer.index(handle_key()), buffer.generation(handle_key()), false);
    return object != nullptr ? std::span<const std::byte>{object->contents} : std::span<const std::byte>{};
}

auto
SimulatedGpuSink::contents(GpuTextureHandle texture) const noexcept -> std::span<const std::byte>
{
    State::Object* object = m_state->find(texture.index(handle_key()), texture.generation(handle_key()), true);
    return object != nullptr ? std::span<const std::byte>{object->contents} : std::span<const std::byte>{};
}

auto
SimulatedGpuSink::exists(GpuBufferHandle buffer) const noexcept -> bool
{
    return m_state->find(buffer.index(handle_key()), buffer.generation(handle_key()), false) != nullptr;
}

auto
SimulatedGpuSink::exists(GpuTextureHandle texture) const noexcept -> bool
{
    return m_state->find(texture.index(handle_key()), texture.generation(handle_key()), true) != nullptr;
}

auto
SimulatedGpuSink::shader_index(GpuTextureHandle texture) const noexcept -> std::uint32_t
{
    return exists(texture) ? texture.index(handle_key()) + 1 : 0;
}

auto
SimulatedGpuSink::shader_index(GpuBufferHandle buffer) const noexcept -> std::uint32_t
{
    return exists(buffer) ? buffer.index(handle_key()) + 1 : 0;
}

} // namespace gfx::assets
