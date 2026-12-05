/// @file graphics.cppm
/// @brief `import gfx.assets.graphics;` — the asset libraries' bridge to the graphics library: GraphicsGpuSink, the GpuSink
///        of gfx::assets over a gfx Device. Asset types upload through it as through any sink; the renderer then finds
///        their gfx objects (buffer(), image(), view() and their bindless indices) from the handles the types keep.
///
/// @code
/// GraphicsGpuSink sink{{.device = &device, .queue_type = QueueType::TRANSFER}};
/// AssetManager manager{{.source = &packs, .jobs = &scheduler, .gpu = &sink}};
/// ...
/// manager.pump(frame);                                  // uploads recorded and submitted on the sink's queue
/// const TimelineSemaphoreWait uploads = sink.uploads_wait(PipelineStage::ALL_COMMANDS);
/// graphics_queue.submit({{.command_buffers = frame_commands, .timeline_waits = std::span{&uploads, 1}}});
/// const Buffer* vertices = sink.buffer(manager.get(mesh).vertices);   // READY assets' copies are done on the GPU
/// @endcode
///
/// Texture formats are Vulkan formats (TextureFormat, as KTX2 stores them), mapped to the graphics library's Format by name.
///
/// **How it works.** Buffers and textures are made on the device with CONCURRENT sharing (any queue family uses them without
/// ownership transfers), as copy sources and destinations (uploads, readbacks, moves; textures also sampled), storage
/// buffers and textures' views registered in the bindless table. Staging is one persistently mapped HOST_UPLOAD buffer split into
/// a region per frame in flight; a frame's region is reused only once the copies of the frame that last used it completed
/// (otherwise allocate_staging() refuses: the uploads wait a frame). Copies are recorded into command buffers of a pool per
/// region, on the sink's queue (a transfer queue by default, which the graphics queue of a GPU with one queue family is);
/// textures are moved to TRANSFER_DESTINATION before their first copy of a submission and to SHADER_SAMPLED_READ when it is
/// submitted. Each submission signals the sink's timeline semaphore with the next fence value; completed() is that
/// semaphore's value. Objects destroyed wait for the submissions made before (then the device's deleter waits for the GPU's
/// other uses). The application's submissions that use uploaded objects wait on uploads_wait(): the asset manager publishes
/// an asset only once its copies completed, and that wait gives the memory dependency to the application's queue.
///
/// **Threading.** As every GpuSink: one thread (the asset manager's owning thread). Not built here: sparse page commits
/// (virtual textures, AM6) and GPU timestamps of the uploads (AM10).
export module gfx.assets.graphics;

export import gfx.assets;
export import gfx.interface;
import std;
import gfx.core.handles;
import gfx.enums;
import gfx.handles;

export namespace gfx::assets
{

/// @brief What a GraphicsGpuSink is made on.
struct GraphicsGpuSinkDescription
{
    Device* device = nullptr;                                         ///< Where objects are made (required; outlives the sink).
    QueueType queue_type = QueueType::TRANSFER;                       ///< The queue copies run on (the device's first of the type).
    std::uint64_t staging_bytes_per_frame = 16ULL * 1024ULL * 1024ULL; ///< Staging memory a frame may use.
    std::uint32_t frames_in_flight = 2;                               ///< Staging regions (each reused once its copies completed).
    std::uint32_t maximum_objects = 65536;                            ///< Buffers and textures alive at once.
    std::string_view debug_name = "assets";                           ///< Prefix of its objects' debug names.
};

/// @brief The GpuSink over a gfx Device (see the file's description).
class GraphicsGpuSink final : public GpuSink, private HandleIssuer
{
public:
    /// @throws AssetManagerError when the description cannot work (no device, no staging, no frames); graphics errors
    ///         (no queue of the type, out of memory) propagate.
    explicit GraphicsGpuSink(GraphicsGpuSinkDescription description);

    /// @brief Submits what was recorded, waits until every submission completed, destroys every object.
    ~GraphicsGpuSink() override;

    GraphicsGpuSink(const GraphicsGpuSink&) = delete;
    auto operator=(const GraphicsGpuSink&) -> GraphicsGpuSink& = delete;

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

    /// @brief The gfx buffer @p buffer names (nullptr when it does not exist).
    [[nodiscard]] auto buffer(GpuBufferHandle buffer) const noexcept -> Buffer*;

    /// @brief The gfx image @p texture names (nullptr when it does not exist).
    [[nodiscard]] auto image(GpuTextureHandle texture) const noexcept -> Image*;

    /// @brief The view of every level and layer of @p texture (bindless: its sampled index), or nullptr.
    [[nodiscard]] auto view(GpuTextureHandle texture) const noexcept -> ImageView*;

    /// @brief The wait an application's submission adds before it uses uploaded objects: the sink's timeline at the last
    ///        value seen completed (already reached: the wait costs nothing and orders the copies' writes before @p stages).
    [[nodiscard]] auto uploads_wait(PipelineStage stages = PipelineStage::ALL_COMMANDS) const noexcept -> TimelineSemaphoreWait;

    /// @brief The queue copies run on.
    [[nodiscard]] auto queue() const noexcept -> Queue&;

private:
    struct State;

private:
    std::unique_ptr<State> m_state;
};

} // namespace gfx::assets
