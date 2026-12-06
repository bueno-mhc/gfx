/// @file gpu.cppm
/// @brief Where assets put their GPU parts: the GpuSink interface (buffers and textures made, staging memory, copies,
///        submissions with fences, destruction deferred until the GPU is done), the GpuUploadContext an asset type's
///        upload() receives (the frame's upload budget applied), and two sinks without a GPU: NullGpuSink (everything
///        completes at once; tools, servers, tests) and SimulatedGpuSink (fence latency in frames, a staging budget per
///        frame, injected creation failures, a record of every object: chaos and allocation tests). AM3's
///        GraphicsGpuSink implements the interface over gfx's graphics library.
///
/// **Threading.** A sink is driven by one thread: the asset manager's owning thread (pump() calls begin_frame(), the
/// types' upload() and release_gpu(), submit() and completed()). Handles it gives are valid until destroyed; destroy()
/// takes effect once every submission made before it has completed on the GPU.
///
/// **Several users.** The asset manager and a VirtualTextureProvider may share a sink: each calls begin_frame() with the
/// frame (the second call of a frame does nothing) and submits its own copies (submit() follows submitted(), whoever
/// submitted last).
///
/// An uploadable asset type:
/// @code
/// struct Mesh
/// {
///     static constexpr std::string_view ASSET_TYPE_NAME = "Mesh";
///     static auto decode(const DecodeInput& input) -> std::expected<Mesh, AssetError>;
///     static auto placeholder() -> Mesh;
///     auto upload(GpuUploadContext& context) noexcept -> UploadResult;   // owning thread, until it returns DONE
///     void release_gpu(GpuSink& sink) noexcept;                          // owning thread, before the payload goes
///     auto memory_bytes() const noexcept -> std::uint64_t;               // optional: CPU memory it holds
///     std::vector<std::byte> vertices;
///     GpuBufferHandle buffer{};
/// };
/// @endcode
export module gfx.assets.core:gpu;

import std;
import gfx.core.handles;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;

export namespace gfx::assets
{

/// @brief A GPU buffer to make.
struct GpuBufferDescription
{
    std::uint64_t size = 0;                        ///< Bytes (more than 0).
    GpuBufferUsage usage = GpuBufferUsage::NONE;   ///< How it is used (besides as a copy destination).
    std::string_view name{};                       ///< For debuggers (may be empty).
};

/// @brief A GPU texture to make.
struct GpuTextureDescription
{
    std::uint32_t width = 1;                   ///< Texels.
    std::uint32_t height = 1;                  ///< Texels.
    std::uint32_t depth = 1;                   ///< Texels (VOLUME textures).
    std::uint32_t layers = 1;                  ///< Array layers (cube textures: 6 per cube).
    std::uint32_t mip_levels = 1;              ///< Mip levels.
    TextureFormat format = TextureFormat::UNDEFINED; ///< The texel format (a Vulkan format: the graphics bridge maps it).
    GpuTextureFlag flags = GpuTextureFlag::NONE; ///< Cube, volume, sparse, sampled as an array.
    std::string_view name{};                   ///< For debuggers (may be empty).
};

/// @brief The block of a texture format: texels per block across and down, bytes per block (uncompressed formats: 1 × 1).
struct TextureFormatBlock
{
    std::uint32_t width = 1;  ///< Texels across.
    std::uint32_t height = 1; ///< Texels down.
    std::uint32_t bytes = 0;  ///< Bytes (0: UNDEFINED).
};

/// @brief The block of @p format.
[[nodiscard]] constexpr auto
texture_format_block(TextureFormat format) noexcept -> TextureFormatBlock
{
    switch (format)
    {
        case TextureFormat::R8_UNORM:
            return {.bytes = 1};
        case TextureFormat::R8G8_UNORM:
        case TextureFormat::R16_UNORM:
        case TextureFormat::R16_SFLOAT:
            return {.bytes = 2};
        case TextureFormat::R8G8B8A8_UNORM:
        case TextureFormat::R8G8B8A8_SRGB:
        case TextureFormat::R16G16_UNORM:
        case TextureFormat::R16G16_SFLOAT:
        case TextureFormat::R32_SFLOAT:
            return {.bytes = 4};
        case TextureFormat::R16G16B16A16_UNORM:
        case TextureFormat::R16G16B16A16_SFLOAT:
        case TextureFormat::R32G32_SFLOAT:
            return {.bytes = 8};
        case TextureFormat::R32G32B32A32_SFLOAT:
            return {.bytes = 16};
        case TextureFormat::BC1_RGBA_UNORM_BLOCK:
        case TextureFormat::BC1_RGBA_SRGB_BLOCK:
        case TextureFormat::BC4_UNORM_BLOCK:
        case TextureFormat::BC4_SNORM_BLOCK:
            return {.width = 4, .height = 4, .bytes = 8};
        case TextureFormat::BC2_UNORM_BLOCK:
        case TextureFormat::BC2_SRGB_BLOCK:
        case TextureFormat::BC3_UNORM_BLOCK:
        case TextureFormat::BC3_SRGB_BLOCK:
        case TextureFormat::BC5_UNORM_BLOCK:
        case TextureFormat::BC5_SNORM_BLOCK:
        case TextureFormat::BC6H_UFLOAT_BLOCK:
        case TextureFormat::BC6H_SFLOAT_BLOCK:
        case TextureFormat::BC7_UNORM_BLOCK:
        case TextureFormat::BC7_SRGB_BLOCK:
        case TextureFormat::ASTC_4x4_UNORM_BLOCK:
        case TextureFormat::ASTC_4x4_SRGB_BLOCK:
            return {.width = 4, .height = 4, .bytes = 16};
        case TextureFormat::UNDEFINED:
            break;
    }
    return {.bytes = 0};
}

/// @brief Bytes of a @p width × @p height × @p depth image in @p format (whole blocks).
[[nodiscard]] constexpr auto
texture_level_bytes(TextureFormat format,
                    std::uint32_t width,
                    std::uint32_t height,
                    std::uint32_t depth = 1) noexcept -> std::uint64_t
{
    const TextureFormatBlock block = texture_format_block(format);
    return (std::uint64_t{width} + block.width - 1) / block.width * ((std::uint64_t{height} + block.height - 1) / block.height) * depth * block.bytes;
}

/// @brief Where in a texture a copy lands.
struct GpuTextureRegion
{
    std::uint32_t mip_level = 0; ///< The mip level.
    std::uint32_t layer = 0;     ///< The array layer.
    std::uint32_t x = 0;         ///< First texel.
    std::uint32_t y = 0;         ///< First texel.
    std::uint32_t z = 0;         ///< First texel.
    std::uint32_t width = 0;     ///< Texels.
    std::uint32_t height = 0;    ///< Texels.
    std::uint32_t depth = 1;     ///< Texels.
};

/// @brief CPU-writable staging memory a copy reads from: valid until the sink's next submit().
struct StagingAllocation
{
    std::span<std::byte> bytes{}; ///< Where to write.
    std::uint64_t offset = 0;     ///< Where it is in the sink's staging memory (the sink's meaning).
};

/// @brief A point in a sink's submissions: passed once the GPU finished every copy submitted up to it.
struct GpuFence
{
    std::uint64_t value = 0; ///< Submissions count from 1; 0 = before the first.

    [[nodiscard]] constexpr auto operator<=>(const GpuFence&) const noexcept = default;
};

/// @brief What a sink can do.
struct GpuSinkCapabilities
{
    std::uint64_t staging_bytes_per_frame = 0; ///< Staging memory a frame may use (0: no limit of its own).
    std::uint32_t staging_alignment = 16;      ///< Alignment its staging allocations need at least.
    std::uint32_t frames_in_flight = 2;        ///< Frames whose copies may be in flight at once.
    bool sparse_textures = false;              ///< Whether SPARSE textures can be made (virtual textures, AM6).
};

/// @brief What a sink did.
struct GpuSinkStatistics
{
    std::uint64_t buffers_created = 0;      ///< Buffers made.
    std::uint64_t textures_created = 0;     ///< Textures made.
    std::uint64_t buffers_destroyed = 0;    ///< Buffers destroyed (once the GPU was done with them).
    std::uint64_t textures_destroyed = 0;   ///< Textures destroyed (once the GPU was done with them).
    std::uint64_t creation_failures = 0;    ///< Objects that could not be made.
    std::uint64_t copies = 0;               ///< Copies recorded.
    std::uint64_t bytes_copied = 0;         ///< Bytes of those copies.
    std::uint64_t submissions = 0;          ///< submit() calls that submitted copies.
    std::uint64_t staging_refusals = 0;     ///< Staging allocations refused (the frame's staging used up).
    std::uint64_t misuses = 0;              ///< Calls naming an object that does not exist (double destruction, stale handle).
    std::uint32_t live_buffers = 0;         ///< Buffers alive (pending destruction included).
    std::uint32_t live_textures = 0;        ///< Textures alive (pending destruction included).
    std::uint32_t pending_destructions = 0; ///< Destructions waiting for the GPU.
    std::uint64_t live_bytes = 0;           ///< Bytes of the live buffers and textures (texture bytes as the sink counts them).
};

/// @brief Where assets' GPU parts go (see the file's description).
class GpuSink
{
public:
    virtual ~GpuSink() = default;

    /// @brief What it can do.
    [[nodiscard]] virtual auto capabilities() const noexcept -> GpuSinkCapabilities = 0;

    /// @brief A new frame: the staging of frames whose copies completed is reused, destructions the GPU is done with run.
    ///        Calling it again with the frame it began last does nothing (several users of one sink each begin the frame).
    virtual void begin_frame(std::uint64_t frame) noexcept = 0;

    /// @brief Makes a buffer, or says why it cannot (OUT_OF_MEMORY, LIMIT_EXCEEDED, UPLOAD_FAILED).
    [[nodiscard]] virtual auto create_buffer(const GpuBufferDescription& description) noexcept -> std::expected<GpuBufferHandle, AssetError> = 0;

    /// @brief Makes a texture, or says why it cannot.
    [[nodiscard]] virtual auto create_texture(const GpuTextureDescription& description) noexcept -> std::expected<GpuTextureHandle, AssetError> = 0;

    /// @brief Destroys @p buffer once every submission made so far completed.
    virtual void destroy(GpuBufferHandle buffer) noexcept = 0;

    /// @brief Destroys @p texture once every submission made so far completed.
    virtual void destroy(GpuTextureHandle texture) noexcept = 0;

    /// @brief @p size bytes of staging memory aligned to @p alignment, valid until the next submit(); std::nullopt when this
    ///        frame's staging is used up (try next frame).
    [[nodiscard]] virtual auto allocate_staging(std::uint64_t size,
                                                std::uint32_t alignment) noexcept -> std::optional<StagingAllocation> = 0;

    /// @brief Records a copy of @p source into @p destination at @p offset (executed by the next submit()).
    virtual void copy_to_buffer(const StagingAllocation& source,
                                GpuBufferHandle destination,
                                std::uint64_t offset) noexcept = 0;

    /// @brief Records a copy of @p source into @p region of @p destination (rows tightly packed).
    virtual void copy_to_texture(const StagingAllocation& source,
                                 GpuTextureHandle destination,
                                 const GpuTextureRegion& region) noexcept = 0;

    /// @brief Submits the copies recorded since the last submit(): the fence that passes when they are done — the previous
    ///        fence plus one (the asset manager counts on it) — or the last fence again when nothing was recorded.
    [[nodiscard]] virtual auto submit() noexcept -> GpuFence = 0;

    /// @brief The last fence passed.
    [[nodiscard]] virtual auto completed() const noexcept -> GpuFence = 0;

    /// @brief The last fence submit() returned (0 before the first submission): the next submission's fence is one more.
    [[nodiscard]] virtual auto submitted() const noexcept -> GpuFence = 0;

    /// @brief What it did.
    [[nodiscard]] virtual auto statistics() const noexcept -> GpuSinkStatistics = 0;

    /// @brief The index shaders reach @p texture by — a graphics sink: its view's bindless sampled-image index —, written
    ///        into tables the GPU reads (virtual-texture page tables); 0 when the sink has none or @p texture does not exist.
    [[nodiscard]] virtual auto shader_index(GpuTextureHandle /*texture*/) const noexcept -> std::uint32_t
    {
        return 0;
    }

    /// @brief The index shaders reach @p buffer by — a graphics sink: its bindless storage-buffer index (buffers made with
    ///        GpuBufferUsage::STORAGE) —, written into tables the GPU reads (geometry page tables); 0 when the sink has none or
    ///        @p buffer does not exist.
    [[nodiscard]] virtual auto shader_index(GpuBufferHandle /*buffer*/) const noexcept -> std::uint32_t
    {
        return 0;
    }

protected:
    GpuSink() = default;
    GpuSink(const GpuSink&) = default;
    GpuSink(GpuSink&&) = default;
    auto operator=(const GpuSink&) -> GpuSink& = default;
    auto operator=(GpuSink&&) -> GpuSink& = default;
};

/// @brief What an asset type's upload() reports.
struct UploadResult
{
    UploadStatus status = UploadStatus::DONE; ///< Finished, not yet, or failed.
    std::uint64_t gpu_bytes = 0;              ///< GPU memory the asset holds now (counted against the GPU budgets).
    AssetError error{};                       ///< Why it failed (status FAILED; code UPLOAD_FAILED when NONE).
};

/// @brief What upload() works with: the sink, with this frame's upload budget applied to staging. Made by the manager.
class GpuUploadContext
{
public:
    /// @brief A context over @p sink allowing @p staging_bytes of staging this frame (0: no limit).
    GpuUploadContext(GpuSink& sink,
                     std::uint64_t frame,
                     std::uint64_t staging_bytes) noexcept
        : m_sink{&sink}
        , m_frame{frame}
        , m_budget{staging_bytes}
    {
    }

    /// @brief The sink.
    [[nodiscard]] auto sink() const noexcept -> GpuSink&
    {
        return *m_sink;
    }

    /// @brief The frame being pumped.
    [[nodiscard]] auto frame() const noexcept -> std::uint64_t
    {
        return m_frame;
    }

    /// @brief The asset being uploaded.
    [[nodiscard]] auto guid() const noexcept -> AssetGuid
    {
        return m_guid;
    }

    /// @brief Staging memory within this frame's upload budget (the first allocation of a frame is never refused by the
    ///        budget, so an asset larger than it still uploads): std::nullopt means return UploadStatus::DEFERRED.
    [[nodiscard]] auto allocate_staging(std::uint64_t size,
                                        std::uint32_t alignment = 16) noexcept -> std::optional<StagingAllocation>
    {
        if (m_budget != 0 && m_used != 0 && m_used + size > m_budget)
        {
            m_refused = true;
            return std::nullopt;
        }
        std::optional<StagingAllocation> allocation = m_sink->allocate_staging(size, alignment);
        if (!allocation)
        {
            m_refused = true;
            return std::nullopt;
        }
        m_used += size;
        return allocation;
    }

    /// @brief Records a copy into a buffer (see GpuSink::copy_to_buffer()).
    void copy_to_buffer(const StagingAllocation& source,
                        GpuBufferHandle destination,
                        std::uint64_t offset = 0) noexcept
    {
        m_sink->copy_to_buffer(source, destination, offset);
        m_recorded = true;
    }

    /// @brief Records a copy into a texture (see GpuSink::copy_to_texture()).
    void copy_to_texture(const StagingAllocation& source,
                         GpuTextureHandle destination,
                         const GpuTextureRegion& region) noexcept
    {
        m_sink->copy_to_texture(source, destination, region);
        m_recorded = true;
    }

    /// @brief Makes a buffer (see GpuSink::create_buffer()).
    [[nodiscard]] auto create_buffer(const GpuBufferDescription& description) noexcept -> std::expected<GpuBufferHandle, AssetError>
    {
        return m_sink->create_buffer(description);
    }

    /// @brief Makes a texture (see GpuSink::create_texture()).
    [[nodiscard]] auto create_texture(const GpuTextureDescription& description) noexcept -> std::expected<GpuTextureHandle, AssetError>
    {
        return m_sink->create_texture(description);
    }

    /// @brief The largest staging allocation that can ever succeed (the sink's staging per frame): a copy larger than it
    ///        must be split (buffer ranges; texture regions of rows).
    [[nodiscard]] auto largest_staging() const noexcept -> std::uint64_t
    {
        const std::uint64_t sink = m_sink->capabilities().staging_bytes_per_frame;
        return sink == 0 ? std::numeric_limits<std::uint64_t>::max() : sink;
    }

    /// @brief Staging bytes used this frame.
    [[nodiscard]] auto staging_used() const noexcept -> std::uint64_t
    {
        return m_used;
    }

    /// @brief Whether a staging allocation was refused this frame (the budget, or the sink's own staging).
    [[nodiscard]] auto refused() const noexcept -> bool
    {
        return m_refused;
    }

    /// @brief Whether copies were recorded since the last begin_asset() (the manager's).
    [[nodiscard]] auto recorded() const noexcept -> bool
    {
        return m_recorded;
    }

    /// @brief The manager names the asset uploaded next (and forgets whether copies were recorded).
    void begin_asset(AssetGuid guid) noexcept
    {
        m_guid = guid;
        m_recorded = false;
    }

private:
    GpuSink* m_sink = nullptr;
    std::uint64_t m_frame = 0;
    std::uint64_t m_budget = 0;
    std::uint64_t m_used = 0;
    AssetGuid m_guid{};
    bool m_recorded = false;
    bool m_refused = false;
};

/// @brief A sink without a GPU: objects are numbers, copies are counted, every submission completes at once. Staging is a
///        CPU buffer reused each frame.
class NullGpuSink final : public GpuSink, private HandleIssuer
{
public:
    /// @param staging_bytes Staging memory per frame (allocated once).
    explicit NullGpuSink(std::uint64_t staging_bytes = 16ULL * 1024ULL * 1024ULL);
    ~NullGpuSink() override;

    [[nodiscard]] auto capabilities() const noexcept -> GpuSinkCapabilities override;
    void begin_frame(std::uint64_t frame) noexcept override;
    [[nodiscard]] auto create_buffer(const GpuBufferDescription& description) noexcept -> std::expected<GpuBufferHandle, AssetError> override;
    [[nodiscard]] auto create_texture(const GpuTextureDescription& description) noexcept -> std::expected<GpuTextureHandle, AssetError> override;
    void destroy(GpuBufferHandle buffer) noexcept override;
    void destroy(GpuTextureHandle texture) noexcept override;
    [[nodiscard]] auto allocate_staging(std::uint64_t size,
                                        std::uint32_t alignment) noexcept -> std::optional<StagingAllocation> override;
    void copy_to_buffer(const StagingAllocation& source,
                        GpuBufferHandle destination,
                        std::uint64_t offset) noexcept override;
    void copy_to_texture(const StagingAllocation& source,
                         GpuTextureHandle destination,
                         const GpuTextureRegion& region) noexcept override;
    [[nodiscard]] auto submit() noexcept -> GpuFence override;
    [[nodiscard]] auto completed() const noexcept -> GpuFence override;
    [[nodiscard]] auto submitted() const noexcept -> GpuFence override;
    [[nodiscard]] auto statistics() const noexcept -> GpuSinkStatistics override;

private:
    std::vector<std::byte> m_staging{};
    std::uint64_t m_staging_used = 0;
    std::optional<std::uint64_t> m_frame{};
    std::uint32_t m_next_object = 0;
    std::uint64_t m_fence = 0;
    bool m_recorded = false;
    GpuSinkStatistics m_statistics{};
};

/// @brief How a SimulatedGpuSink behaves.
struct SimulatedGpuSinkDescription
{
    std::uint64_t staging_bytes_per_frame = 16ULL * 1024ULL * 1024ULL; ///< Staging a frame may use.
    std::uint32_t frames_in_flight = 2;                                ///< Frames of staging (each reused once its copies completed).
    std::uint32_t fence_latency_frames = 2;                            ///< A submission completes this many begin_frame() calls later.
    std::uint32_t maximum_objects = 65536;                             ///< Buffers and textures alive at once (more: LIMIT_EXCEEDED).
    std::uint64_t memory_bytes = 0;                                    ///< GPU memory (0: no limit); more: OUT_OF_MEMORY.
    std::uint32_t fail_every_creation = 0;                             ///< Every Nth creation fails with UPLOAD_FAILED (0: none).
    bool keep_buffer_contents = false;                                 ///< Buffers keep the bytes copied into them (tests read them back).
    bool keep_texture_contents = false;                                ///< 2D textures of one level keep the blocks copied into them.
};

/// @brief A sink without a GPU that behaves like one in time and limits (see the file's description). Records misuse
///        (destroying twice, copying into what does not exist) in its statistics instead of failing.
class SimulatedGpuSink final : public GpuSink, private HandleIssuer
{
public:
    explicit SimulatedGpuSink(SimulatedGpuSinkDescription description = {});
    ~SimulatedGpuSink() override;

    [[nodiscard]] auto capabilities() const noexcept -> GpuSinkCapabilities override;
    void begin_frame(std::uint64_t frame) noexcept override;
    [[nodiscard]] auto create_buffer(const GpuBufferDescription& description) noexcept -> std::expected<GpuBufferHandle, AssetError> override;
    [[nodiscard]] auto create_texture(const GpuTextureDescription& description) noexcept -> std::expected<GpuTextureHandle, AssetError> override;
    void destroy(GpuBufferHandle buffer) noexcept override;
    void destroy(GpuTextureHandle texture) noexcept override;
    [[nodiscard]] auto allocate_staging(std::uint64_t size,
                                        std::uint32_t alignment) noexcept -> std::optional<StagingAllocation> override;
    void copy_to_buffer(const StagingAllocation& source,
                        GpuBufferHandle destination,
                        std::uint64_t offset) noexcept override;
    void copy_to_texture(const StagingAllocation& source,
                         GpuTextureHandle destination,
                         const GpuTextureRegion& region) noexcept override;
    [[nodiscard]] auto submit() noexcept -> GpuFence override;
    [[nodiscard]] auto completed() const noexcept -> GpuFence override;
    [[nodiscard]] auto submitted() const noexcept -> GpuFence override;
    [[nodiscard]] auto statistics() const noexcept -> GpuSinkStatistics override;

    /// @brief A number per live texture: its slot plus one (0 when @p texture does not exist), so tests see which texture a
    ///        table names.
    [[nodiscard]] auto shader_index(GpuTextureHandle texture) const noexcept -> std::uint32_t override;

    /// @brief A number per live buffer: its slot plus one (0 when @p buffer does not exist).
    [[nodiscard]] auto shader_index(GpuBufferHandle buffer) const noexcept -> std::uint32_t override;

    /// @brief The bytes copied into @p buffer so far (keep_buffer_contents only; empty otherwise or when it does not exist).
    [[nodiscard]] auto contents(GpuBufferHandle buffer) const noexcept -> std::span<const std::byte>;

    /// @brief The blocks copied into @p texture so far (keep_texture_contents, textures of depth 1 and one mip level only;
    ///        empty otherwise): layer after layer, each its rows of blocks (texture_level_bytes() of a layer) — the bytes a
    ///        copy into the whole of every layer would read.
    [[nodiscard]] auto contents(GpuTextureHandle texture) const noexcept -> std::span<const std::byte>;

    /// @brief Whether @p buffer exists (made and not yet destroyed by the GPU's progress).
    [[nodiscard]] auto exists(GpuBufferHandle buffer) const noexcept -> bool;

    /// @brief Whether @p texture exists.
    [[nodiscard]] auto exists(GpuTextureHandle texture) const noexcept -> bool;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace gfx::assets
