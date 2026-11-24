// Texture-based animation: baking on the CPU (sample_clip, local_to_model, skinning_matrices, skin_vertices), RGBA32F images
// with a nearest clamping sampler, one upload each, and the playback instances' buffer.
module gfx.animation.gpu;

import std;
import gfx.enums;
import gfx.errors;
import gfx.handles;
import gfx.interface;
import gfx.animation;

namespace gfx::animation
{

namespace
{

/// Frames baked for @p duration at about @p rate (at least two; the last at the clip's end) and the exact rate they give.
auto
frames_for(float duration,
           float rate) noexcept -> std::pair<std::uint32_t, float>
{
    const auto frames = static_cast<std::uint32_t>(std::max(2.0F, std::ceil(duration * std::max(rate, 1.0F)) + 1.0F));
    return {frames, duration > 0.0F ? static_cast<float>(frames - 1) / duration : 1.0F};
}

/// Refuses an image of @p width × @p height × @p layers the device cannot hold (before anything is baked for it).
void
require_image_fits(Device& device,
                   std::uint32_t width,
                   std::uint32_t height,
                   std::uint32_t layers,
                   std::string_view operation)
{
    const DeviceLimits& limits = device.physical_device().properties().limits;
    if (width > limits.maximum_image_dimension || height > limits.maximum_image_dimension || layers > limits.maximum_image_array_layers)
    {
        throw BackendCapabilityError({.backend = AnimationSubsystem::TEXTURE_ANIMATION,
                                      .operation = std::string{operation},
                                      .capability = std::format("a {}×{} image of {} layers", width, height, layers),
                                      .reason = std::format("'{}' allows images of at most {} texels a side and {} layers", device.physical_device().properties().name,
                                                            limits.maximum_image_dimension, limits.maximum_image_array_layers),
                                      .suggestion = "bake fewer frames (a lower sample rate), split the clip, or use fewer vertices per texture"});
    }
}

/// The skinning matrices of @p clip at @p time into @p palette (scratch from @p pose, @p model, @p cursor).
void
sample_palette(const ClipView& clip,
               const SkeletonView& skeleton,
               const SkinView& skin,
               float time,
               std::vector<std::uint32_t>& cursor,
               std::vector<SoaJointTransform>& pose,
               std::vector<AffineMatrix>& model,
               std::vector<AffineMatrix>& palette)
{
    sample_clip(clip, skeleton, time, cursor, pose);
    local_to_model(skeleton, pose, model);
    skinning_matrices(model, skin, palette);
}

} // namespace

// ================================================================================================= BakedTexture

struct BakedTexture::State
{
    Device* device = nullptr;
    std::unique_ptr<Image> image{};
    std::unique_ptr<ImageView> view{};
    std::unique_ptr<Sampler> sampler{};
    std::unique_ptr<Buffer> staging{};
    std::vector<float> texels{};
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t layers = 0;
    bool uploaded = false;
};

BakedTexture::BakedTexture(Device& device,
                           std::uint32_t width,
                           std::uint32_t height,
                           std::uint32_t layers,
                           bool array,
                           std::vector<float> texels,
                           std::string_view debug_name,
                           std::string_view operation)
    : m_state{std::make_unique<State>()}
{
    // The device's largest image (the bakes checked it before sampling anything).
    require_image_fits(device, width, height, layers, operation);
    State& state = *m_state;
    state.device = &device;
    state.width = width;
    state.height = height;
    state.layers = layers;
    state.texels = std::move(texels);
    state.image = device.create_image({.format = Format::R32G32B32A32_SFLOAT,
                                       .extent = {.width = width, .height = height},
                                       .array_layer_count = layers,
                                       .usage = ImageUsage::SAMPLED | ImageUsage::TRANSFER_DESTINATION,
                                       .debug_name = debug_name});
    state.view = device.create_image_view({.image = state.image->handle(),
                                           .type = array ? ImageViewType::TWO_DIMENSIONAL_ARRAY : ImageViewType::TWO_DIMENSIONAL,
                                           .debug_name = debug_name});
    state.sampler = device.create_sampler({.magnification_filter = Filter::NEAREST,
                                           .minification_filter = Filter::NEAREST,
                                           .mipmap_mode = SamplerMipmapMode::NEAREST,
                                           .address_mode_u = SamplerAddressMode::CLAMP_TO_EDGE,
                                           .address_mode_v = SamplerAddressMode::CLAMP_TO_EDGE,
                                           .address_mode_w = SamplerAddressMode::CLAMP_TO_EDGE});
    const std::span<const std::byte> bytes = std::as_bytes(std::span{state.texels});
    state.staging = device.create_buffer({.size = bytes.size(), .usage = BufferUsage::TRANSFER_SOURCE, .location = MemoryLocation::HOST_UPLOAD,
                                          .debug_name = "baked animation staging"});
    std::ranges::copy(bytes, state.staging->mapped_memory().begin());
    state.staging->flush_mapped_range();
}

BakedTexture::BakedTexture(BakedTexture&&) noexcept = default;
auto BakedTexture::operator=(BakedTexture&&) noexcept -> BakedTexture& = default;
BakedTexture::~BakedTexture() = default;

template<QueueType Q>
void
BakedTexture::upload_on(Recorder<Q>& recorder)
{
    State& state = *m_state;
    if (state.uploaded)
    {
        return;
    }
    const std::array start{image_barrier(state.image->handle(), ResourceState::UNDEFINED, ResourceState::TRANSFER_DESTINATION)};
    recorder.barrier({.image_barriers = start});
    const std::array regions{BufferImageCopyRegion{.image_subresource = {.array_layer_count = state.layers},
                                                   .image_extent = {.width = state.width, .height = state.height}}};
    recorder.copy_buffer_to_image(state.staging->handle(), state.image->handle(), ImageLayout::TRANSFER_DESTINATION, regions);
    const std::array finish{image_barrier(state.image->handle(), ResourceState::TRANSFER_DESTINATION, ResourceState::SHADER_SAMPLED_READ)};
    recorder.barrier({.image_barriers = finish});
    state.uploaded = true;
}

void
BakedTexture::record_upload(ComputeRecorder& recorder)
{
    upload_on(recorder);
}

void
BakedTexture::record_upload(GraphicsRecorder& recorder)
{
    upload_on(recorder);
}

auto
BakedTexture::uploaded() const noexcept -> bool
{
    return m_state->uploaded;
}

auto
BakedTexture::image_index() const noexcept -> SampledImageIndex
{
    return m_state->view->sampled_index();
}

auto
BakedTexture::sampler_index() const noexcept -> SamplerIndex
{
    return m_state->sampler->bindless_index();
}

auto
BakedTexture::width() const noexcept -> std::uint32_t
{
    return m_state->width;
}

auto
BakedTexture::height() const noexcept -> std::uint32_t
{
    return m_state->height;
}

auto
BakedTexture::layers() const noexcept -> std::uint32_t
{
    return m_state->layers;
}

auto
BakedTexture::texels() const noexcept -> std::span<const float>
{
    return m_state->texels;
}

// ================================================================================================= Bone textures

namespace
{

/// The texels of a bone texture: per frame, per entry, its three rows.
auto
bone_texels(Device& device,
            const ClipView& clip,
            const SkeletonView& skeleton,
            const SkinView& skin,
            std::uint32_t frames,
            float rate) -> std::vector<float>
{
    require_image_fits(device, skin.size() * 3, frames, 1, "BoneTexture::BoneTexture");
    std::vector<float> texels(std::size_t{frames} * skin.size() * 12);
    std::vector<std::uint32_t> cursor(clip.track_count());
    std::vector<SoaJointTransform> pose(soa_group_count(skeleton.joint_count()));
    std::vector<AffineMatrix> model(skeleton.joint_count());
    std::vector<AffineMatrix> palette(skin.size());
    for (std::uint32_t frame = 0; frame < frames; ++frame)
    {
        const float time = std::min(static_cast<float>(frame) / rate, clip.duration());
        sample_palette(clip, skeleton, skin, time, cursor, pose, model, palette);
        for (std::uint32_t entry = 0; entry < skin.size(); ++entry)
        {
            for (std::uint32_t row = 0; row < 3; ++row)
            {
                const Vector4& values = palette[entry].rows[row];
                const std::size_t at = ((std::size_t{frame} * skin.size() + entry) * 3 + row) * 4;
                texels[at] = values.x;
                texels[at + 1] = values.y;
                texels[at + 2] = values.z;
                texels[at + 3] = values.w;
            }
        }
    }
    return texels;
}

} // namespace

BoneTexture::BoneTexture(Device& device,
                         const ClipView& clip,
                         const SkeletonView& skeleton,
                         const SkinView& skin,
                         const BakeDescription& description)
    : BakedTexture{device,
                   skin.size() * 3,
                   frames_for(clip.duration(), description.sample_rate).first,
                   1,
                   false,
                   bone_texels(device, clip, skeleton, skin, frames_for(clip.duration(), description.sample_rate).first,
                               frames_for(clip.duration(), description.sample_rate).second),
                   description.debug_name,
                   "BoneTexture::BoneTexture"}
    , m_frame_count{frames_for(clip.duration(), description.sample_rate).first}
    , m_joint_count{skin.size()}
    , m_sample_rate{frames_for(clip.duration(), description.sample_rate).second}
    , m_looping{clip.loop_mode() == LoopMode::LOOP}
{
}

auto
BoneTexture::row(float frame,
                 std::uint32_t joint,
                 std::uint32_t row_index) const noexcept -> Vector4
{
    // As gfx_bone_texture_row(): the two frames around, a + (b − a) × t component by component.
    const float clamped = std::clamp(frame, 0.0F, static_cast<float>(m_frame_count - 1));
    const auto first = static_cast<std::uint32_t>(std::floor(clamped));
    const std::uint32_t second = std::min(first + 1, m_frame_count - 1);
    const float fraction = clamped - static_cast<float>(first);
    const std::span<const float> values = texels();
    const auto texel = [&](std::uint32_t at_frame, std::size_t component) {
        return values[((std::size_t{at_frame} * m_joint_count + joint) * 3 + row_index) * 4 + component];
    };
    const auto blend = [&](std::size_t component) {
        const float difference = texel(second, component) - texel(first, component);
        const float scaled = difference * fraction;
        return texel(first, component) + scaled;
    };
    return {.x = blend(0), .y = blend(1), .z = blend(2), .w = blend(3)};
}

auto
BoneTexture::frame_at(float now,
                      float start,
                      float rate) const noexcept -> float
{
    // As gfx_bone_texture_frame(): (now − start) × rate × sample rate, wrapped into [0, frames) for a looping clip (the turns
    // from a division, then corrected by one turn either way), clamped otherwise.
    const auto frames = static_cast<float>(m_frame_count - 1);
    const float elapsed = now - start;
    const float played = elapsed * rate;
    const float frame = played * m_sample_rate;
    if (!m_looping)
    {
        return std::clamp(frame, 0.0F, frames);
    }
    const float turns = std::floor(frame / frames);
    const float turned = turns * frames;
    float wrapped = frame - turned;
    if (wrapped < 0.0F)
    {
        wrapped = wrapped + frames;
    }
    if (wrapped >= frames)
    {
        wrapped = wrapped - frames;
    }
    return wrapped;
}

// ================================================================================================= Vertex animation textures

namespace
{

/// Texels per row and rows per frame of @p vertices vertices wrapped at @p maximum_width.
auto
wrap(std::uint32_t vertices,
     std::uint32_t maximum_width) noexcept -> std::pair<std::uint32_t, std::uint32_t>
{
    const std::uint32_t width = std::clamp<std::uint32_t>(vertices, 1, std::max(1U, maximum_width));
    return {width, (vertices + width - 1) / width};
}

auto
vertex_texels(Device& device,
              const SkinnedMeshView& mesh,
              const ClipView& clip,
              const SkeletonView& skeleton,
              const SkinView& skin,
              std::uint32_t frames,
              float rate,
              std::uint32_t width,
              std::uint32_t rows) -> std::vector<float>
{
    require_image_fits(device, width, frames * rows, 1, "VertexAnimationTexture::VertexAnimationTexture");
    std::vector<float> texels(std::size_t{frames} * rows * width * 4, 0.0F);
    std::vector<std::uint32_t> cursor(clip.track_count());
    std::vector<SoaJointTransform> pose(soa_group_count(skeleton.joint_count()));
    std::vector<AffineMatrix> model(skeleton.joint_count());
    std::vector<AffineMatrix> palette(skin.size());
    std::vector<SkinnedVertex> vertices(mesh.vertex_count());
    for (std::uint32_t frame = 0; frame < frames; ++frame)
    {
        const float time = std::min(static_cast<float>(frame) / rate, clip.duration());
        sample_palette(clip, skeleton, skin, time, cursor, pose, model, palette);
        skin_vertices(mesh, palette, {}, 0, vertices);
        for (std::uint32_t vertex = 0; vertex < mesh.vertex_count(); ++vertex)
        {
            const std::size_t at = ((std::size_t{frame} * rows + vertex / width) * width + vertex % width) * 4;
            texels[at] = vertices[vertex].position.x;
            texels[at + 1] = vertices[vertex].position.y;
            texels[at + 2] = vertices[vertex].position.z;
            texels[at + 3] = std::bit_cast<float>(vertices[vertex].normal);
        }
    }
    return texels;
}

} // namespace

VertexAnimationTexture::VertexAnimationTexture(Device& device,
                                               const SkinnedMeshView& mesh,
                                               const ClipView& clip,
                                               const SkeletonView& skeleton,
                                               const SkinView& skin,
                                               const BakeDescription& description)
    : BakedTexture{device,
                   wrap(mesh.vertex_count(), description.maximum_width).first,
                   frames_for(clip.duration(), description.sample_rate).first * wrap(mesh.vertex_count(), description.maximum_width).second,
                   1,
                   false,
                   vertex_texels(device, mesh, clip, skeleton, skin, frames_for(clip.duration(), description.sample_rate).first,
                                 frames_for(clip.duration(), description.sample_rate).second, wrap(mesh.vertex_count(), description.maximum_width).first,
                                 wrap(mesh.vertex_count(), description.maximum_width).second),
                   description.debug_name,
                   "VertexAnimationTexture::VertexAnimationTexture"}
    , m_frame_count{frames_for(clip.duration(), description.sample_rate).first}
    , m_rows_per_frame{wrap(mesh.vertex_count(), description.maximum_width).second}
{
}

// ================================================================================================= Morph-target textures

namespace
{

auto
morph_texels(Device& device,
             const SkinnedMeshView& mesh,
             std::uint32_t width,
             std::uint32_t rows) -> std::vector<float>
{
    const SkinnedMeshView::Parts& parts = mesh.parts();
    const std::uint32_t layers = std::max(1U, parts.morph_target_count);
    require_image_fits(device, width, rows, layers, "MorphTargetTexture::MorphTargetTexture");
    std::vector<float> texels(std::size_t{layers} * rows * width * 4, 0.0F);
    for (std::uint32_t vertex = 0; vertex < parts.vertex_count && !parts.morph_offsets.empty(); ++vertex)
    {
        for (std::uint32_t entry = parts.morph_offsets[vertex]; entry < parts.morph_offsets[vertex + 1]; ++entry)
        {
            const MorphDelta& delta = parts.morph_deltas[entry];
            const std::size_t at = ((std::size_t{delta.target} * rows + vertex / width) * width + vertex % width) * 4;
            texels[at] = delta.position.x;
            texels[at + 1] = delta.position.y;
            texels[at + 2] = delta.position.z;
        }
    }
    return texels;
}

} // namespace

MorphTargetTexture::MorphTargetTexture(Device& device,
                                       const SkinnedMeshView& mesh,
                                       const BakeDescription& description)
    : BakedTexture{device,
                   wrap(mesh.vertex_count(), description.maximum_width).first,
                   wrap(mesh.vertex_count(), description.maximum_width).second,
                   std::max(1U, mesh.parts().morph_target_count),
                   true,
                   morph_texels(device, mesh, wrap(mesh.vertex_count(), description.maximum_width).first, wrap(mesh.vertex_count(), description.maximum_width).second),
                   description.debug_name,
                   "MorphTargetTexture::MorphTargetTexture"}
{
}

// ================================================================================================= Playback

struct TexturePlayback::State
{
    std::unique_ptr<Buffer> buffer{};
    std::vector<PlaybackInstance> instances{};
    std::vector<std::uint64_t> changed{};
    std::vector<std::uint64_t> region_written{};
    std::uint32_t capacity = 0;
    std::uint32_t frames_in_flight = 1;
    std::uint32_t count = 0;
    std::atomic<std::uint64_t> stamp{0};
    std::uint32_t region = 0;
    std::uint32_t written = 0;
};

TexturePlayback::TexturePlayback(Device& device,
                                 std::uint32_t capacity,
                                 std::uint32_t frames_in_flight)
    : m_state{std::make_unique<State>()}
{
    State& state = *m_state;
    state.capacity = std::max(1U, capacity);
    state.frames_in_flight = std::max(1U, frames_in_flight);
    state.instances.resize(state.capacity);
    state.changed.assign(state.capacity, 0);
    state.region_written.assign(state.frames_in_flight, 0);
    state.buffer = device.create_buffer({.size = std::uint64_t{state.capacity} * sizeof(PlaybackInstance) * state.frames_in_flight,
                                         .usage = BufferUsage::STORAGE,
                                         .location = MemoryLocation::HOST_UPLOAD,
                                         .debug_name = "texture playback instances"});
}

TexturePlayback::~TexturePlayback() = default;

auto
TexturePlayback::add(const BoneTexture& texture,
                     float start_time,
                     float rate) -> std::optional<std::uint32_t>
{
    State& state = *m_state;
    if (state.count >= state.capacity)
    {
        return std::nullopt;
    }
    const std::uint32_t index = state.count++;
    set(index, {.image = texture.image_index().value(),
                .sampler = texture.sampler_index().value(),
                .frame_count = texture.frame_count(),
                .sample_rate = texture.sample_rate(),
                .start_time = start_time,
                .rate = rate,
                .looping = texture.looping() ? 1U : 0U,
                .joint_count = texture.joint_count()});
    return index;
}

auto
TexturePlayback::add_instance() -> std::optional<std::uint32_t>
{
    State& state = *m_state;
    if (state.count >= state.capacity)
    {
        return std::nullopt;
    }
    const std::uint32_t index = state.count++;
    set(index, {});
    return index;
}

void
TexturePlayback::set(std::uint32_t index,
                     const PlaybackInstance& instance) noexcept
{
    State& state = *m_state;
    if (index < state.capacity)
    {
        state.instances[index] = instance;
        state.changed[index] = state.stamp.fetch_add(1, std::memory_order_relaxed) + 1;
    }
}

auto
TexturePlayback::instance(std::uint32_t index) const noexcept -> const PlaybackInstance&
{
    return m_state->instances[index];
}

void
TexturePlayback::begin_frame(std::uint64_t frame) noexcept
{
    // The region of this frame receives what changed since it was last written.
    State& state = *m_state;
    state.region = static_cast<std::uint32_t>(frame % state.frames_in_flight);
    const std::uint64_t since = state.region_written[state.region];
    const std::span<std::byte> memory = state.buffer->mapped_memory();
    state.written = 0;
    for (std::uint32_t index = 0; index < state.count; ++index)
    {
        if (state.changed[index] > since)
        {
            std::memcpy(memory.data() + (std::size_t{state.region} * state.capacity + index) * sizeof(PlaybackInstance), &state.instances[index], sizeof(PlaybackInstance));
            ++state.written;
        }
    }
    state.region_written[state.region] = state.stamp.load(std::memory_order_relaxed);
    if (state.written > 0)
    {
        state.buffer->flush_mapped_range();
    }
}

auto
TexturePlayback::buffer_index() const noexcept -> StorageBufferIndex
{
    return m_state->buffer->bindless_index();
}

auto
TexturePlayback::first_word() const noexcept -> std::uint32_t
{
    return m_state->region * m_state->capacity * static_cast<std::uint32_t>(sizeof(PlaybackInstance) / 4);
}

auto
TexturePlayback::size() const noexcept -> std::uint32_t
{
    return m_state->count;
}

auto
TexturePlayback::written() const noexcept -> std::uint32_t
{
    return m_state->written;
}

} // namespace gfx::animation
