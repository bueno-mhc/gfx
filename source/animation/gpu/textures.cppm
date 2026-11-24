/// @file textures.cppm
/// @brief Texture-based animation (part of gfx.animation.gpu): clips baked into textures the application's shaders read
///        (gfx/animation/bone_texture.glsl), so that characters played from them cost no CPU work per frame.
///        - BoneTexture: per frame (at a fixed sample rate), per palette entry, the skinning matrix as three RGBA32F texels.
///        - VertexAnimationTexture: per frame, per vertex, the skinned position (RGBA32F; the encoded normal's bits in w).
///        - MorphTargetTexture: per morph target (an array layer), per vertex, the position delta.
///        - TexturePlayback: instances {texture, start, rate, looping} in a GPU buffer; the shader finds the frame on its own
///          (gfx_bone_texture_frame(), whose every operation BoneTexture::frame_at() repeats on the CPU).
///        Each samples on the CPU when made and keeps its texels (the CPU reference); record_upload() copies them to the GPU
///        once. Sizes are checked against the device (BackendCapabilityError naming the limit).
export module gfx.animation.gpu:textures;

import std;
import gfx.enums;
import gfx.errors;
import gfx.handles;
import gfx.interface;
import gfx.animation;

export namespace gfx::animation
{

/// @brief How a clip is baked.
struct BakeDescription
{
    float sample_rate = 30.0F;           ///< Frames per second of the texture (its last frame is the clip's end).
    std::uint32_t maximum_width = 4096;  ///< Vertex textures: texels per row (vertices wrap onto further rows).
    std::string_view debug_name = "baked animation"; ///< Names its image.
};

/// @brief A texture baked on the CPU, uploaded once (the base of the three kinds).
class BakedTexture
{
public:
    BakedTexture(const BakedTexture&) = delete;
    auto operator=(const BakedTexture&) -> BakedTexture& = delete;
    BakedTexture(BakedTexture&&) noexcept;
    auto operator=(BakedTexture&&) noexcept -> BakedTexture&;
    ~BakedTexture();

    /// @brief Records the copy of its texels to the GPU (the first call only), leaving it SHADER_SAMPLED_READ.
    void record_upload(ComputeRecorder& recorder);

    /// @brief Records the upload on a graphics queue.
    void record_upload(GraphicsRecorder& recorder);

    /// @brief Whether record_upload() was recorded.
    [[nodiscard]] auto uploaded() const noexcept -> bool;

    /// @brief Its bindless sampled image (2D, or a 2D array for morph targets).
    [[nodiscard]] auto image_index() const noexcept -> SampledImageIndex;

    /// @brief A nearest, clamping sampler's bindless index (texelFetch needs one).
    [[nodiscard]] auto sampler_index() const noexcept -> SamplerIndex;

    /// @brief Texels per row, rows (per layer), layers.
    [[nodiscard]] auto width() const noexcept -> std::uint32_t;
    [[nodiscard]] auto height() const noexcept -> std::uint32_t;
    [[nodiscard]] auto layers() const noexcept -> std::uint32_t;

    /// @brief The texels (RGBA floats, row by row, layer by layer): the CPU reference of what shaders read.
    [[nodiscard]] auto texels() const noexcept -> std::span<const float>;

protected:
    struct State;
    BakedTexture(Device& device,
                 std::uint32_t width,
                 std::uint32_t height,
                 std::uint32_t layers,
                 bool array,
                 std::vector<float> texels,
                 std::string_view debug_name,
                 std::string_view operation);
    template<QueueType Q>
    void upload_on(Recorder<Q>& recorder);

    std::unique_ptr<State> m_state;
};

/// @brief A clip's skinning matrices: texel (3 × entry + row, frame).
class BoneTexture final : public BakedTexture
{
public:
    /// @brief Bakes @p clip of @p skeleton for @p skin at @p description's rate.
    /// @throws BackendCapabilityError when the frames or the palette do not fit the device's largest image.
    BoneTexture(Device& device,
                const ClipView& clip,
                const SkeletonView& skeleton,
                const SkinView& skin,
                const BakeDescription& description = {});

    /// @brief Frames (rows), the last at the clip's end.
    [[nodiscard]] auto frame_count() const noexcept -> std::uint32_t
    {
        return m_frame_count;
    }

    /// @brief Palette entries.
    [[nodiscard]] auto joint_count() const noexcept -> std::uint32_t
    {
        return m_joint_count;
    }

    /// @brief Frames per second.
    [[nodiscard]] auto sample_rate() const noexcept -> float
    {
        return m_sample_rate;
    }

    /// @brief The clip loops.
    [[nodiscard]] auto looping() const noexcept -> bool
    {
        return m_looping;
    }

    /// @brief Row @p row of entry @p joint at the fractional @p frame, blended as the shader blends (a + (b − a) × t).
    [[nodiscard]] auto row(float frame,
                           std::uint32_t joint,
                           std::uint32_t row) const noexcept -> Vector4;

    /// @brief The fractional frame a playback started at @p start (seconds) at @p rate shows at @p now, wrapped when the clip
    ///        loops, clamped otherwise: gfx_bone_texture_frame()'s operations in its order, the same bits.
    [[nodiscard]] auto frame_at(float now,
                                float start,
                                float rate) const noexcept -> float;

private:
    std::uint32_t m_frame_count = 0;
    std::uint32_t m_joint_count = 0;
    float m_sample_rate = 0.0F;
    bool m_looping = true;
};

/// @brief A clip's skinned vertices: texel (vertex mod width, frame × rows per frame + vertex / width).
class VertexAnimationTexture final : public BakedTexture
{
public:
    /// @brief Bakes @p mesh skinned by @p clip of @p skeleton through @p skin.
    /// @throws BackendCapabilityError when the frames' rows do not fit the device's largest image.
    VertexAnimationTexture(Device& device,
                           const SkinnedMeshView& mesh,
                           const ClipView& clip,
                           const SkeletonView& skeleton,
                           const SkinView& skin,
                           const BakeDescription& description = {});

    /// @brief Frames.
    [[nodiscard]] auto frame_count() const noexcept -> std::uint32_t
    {
        return m_frame_count;
    }

    /// @brief Rows per frame.
    [[nodiscard]] auto rows_per_frame() const noexcept -> std::uint32_t
    {
        return m_rows_per_frame;
    }

private:
    std::uint32_t m_frame_count = 0;
    std::uint32_t m_rows_per_frame = 0;
};

/// @brief A mesh's morph targets: layer = target, texel (vertex mod width, vertex / width) = the position delta.
class MorphTargetTexture final : public BakedTexture
{
public:
    /// @brief Bakes @p mesh's morph targets.
    /// @throws BackendCapabilityError when the targets or the vertices do not fit the device's largest array image.
    MorphTargetTexture(Device& device,
                       const SkinnedMeshView& mesh,
                       const BakeDescription& description = {});
};

/// @brief A character played from a bone texture (std430, read by shaders: 8 words).
struct PlaybackInstance
{
    std::uint32_t image = 0;        ///< BoneTexture::image_index().
    std::uint32_t sampler = 0;      ///< BoneTexture::sampler_index().
    std::uint32_t frame_count = 0;  ///< BoneTexture::frame_count().
    float sample_rate = 30.0F;      ///< BoneTexture::sample_rate().
    float start_time = 0.0F;        ///< The application's time when the clip's start plays.
    float rate = 1.0F;              ///< Playback rate.
    std::uint32_t looping = 1;      ///< 1: wraps.
    std::uint32_t joint_count = 0;  ///< Palette entries.
};

/// @brief Instances of texture playback in a GPU buffer, one region per frame in flight; only what changes is written.
class TexturePlayback
{
public:
    /// @brief Room for @p capacity instances.
    TexturePlayback(Device& device,
                    std::uint32_t capacity,
                    std::uint32_t frames_in_flight);
    ~TexturePlayback();
    TexturePlayback(const TexturePlayback&) = delete;
    auto operator=(const TexturePlayback&) -> TexturePlayback& = delete;

    /// @brief An instance playing @p texture from @p start_time at @p rate; its index (nullopt: full).
    auto add(const BoneTexture& texture,
             float start_time,
             float rate = 1.0F) -> std::optional<std::uint32_t>;

    /// @brief An instance playing nothing yet (set() gives it a clip); its index (nullopt: full).
    auto add_instance() -> std::optional<std::uint32_t>;

    /// @brief Changes instance @p index (a new clip or start: no other CPU work). Instances may be set from several threads at
    ///        once (each by one thread), not during begin_frame().
    void set(std::uint32_t index,
             const PlaybackInstance& instance) noexcept;

    /// @brief Instance @p index.
    [[nodiscard]] auto instance(std::uint32_t index) const noexcept -> const PlaybackInstance&;

    /// @brief Starts frame @p frame: its region receives the instances changed since that region was last written.
    void begin_frame(std::uint64_t frame) noexcept;

    /// @brief The buffer shaders read this frame (instance i at word first_word + 8 i).
    [[nodiscard]] auto buffer_index() const noexcept -> StorageBufferIndex;

    /// @brief This frame's region's first word.
    [[nodiscard]] auto first_word() const noexcept -> std::uint32_t;

    /// @brief Instances.
    [[nodiscard]] auto size() const noexcept -> std::uint32_t;

    /// @brief Instances written into the region by the last begin_frame().
    [[nodiscard]] auto written() const noexcept -> std::uint32_t;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace gfx::animation
