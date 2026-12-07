/// @file graphics.cppm
/// @brief `import gfx.assets.graphics;` — the asset libraries' bridge to the graphics library: GraphicsGpuSink, the GpuSink
///        of gfx::assets over a gfx Device. Asset types upload through it as through any sink; the renderer then finds
///        their gfx objects (buffer(), image(), view() and their bindless indices) from the handles the types keep. And
///        VirtualTextureFeedbackReadback, the buffers virtual-texture feedback is written to and read back from (AM6.3).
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
/// an asset only once its copies completed, and that wait gives the memory dependency to the application's queue; those that
/// read what was submitted this frame (the providers' page-table copies) wait on submissions_wait().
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

    /// @brief The bindless sampled-image index of @p texture's view (0 when it does not exist).
    [[nodiscard]] auto shader_index(GpuTextureHandle texture) const noexcept -> std::uint32_t override;

    /// @brief The bindless storage-buffer index of @p buffer (made with GpuBufferUsage::STORAGE), or 0.
    [[nodiscard]] auto shader_index(GpuBufferHandle buffer) const noexcept -> std::uint32_t override;

    /// @brief The gfx buffer @p buffer names (nullptr when it does not exist).
    [[nodiscard]] auto buffer(GpuBufferHandle buffer) const noexcept -> Buffer*;

    /// @brief The gfx image @p texture names (nullptr when it does not exist).
    [[nodiscard]] auto image(GpuTextureHandle texture) const noexcept -> Image*;

    /// @brief The view of every level and layer of @p texture (bindless: its sampled index), or nullptr.
    [[nodiscard]] auto view(GpuTextureHandle texture) const noexcept -> ImageView*;

    /// @brief The wait an application's submission adds before it uses uploaded objects: the sink's timeline at the last
    ///        value seen completed (already reached: the wait costs nothing and orders the copies' writes before @p stages).
    [[nodiscard]] auto uploads_wait(PipelineStage stages = PipelineStage::ALL_COMMANDS) const noexcept -> TimelineSemaphoreWait;

    /// @brief The wait a submission adds before it reads what the sink's submissions made so far write, done or not: the
    ///        sink's timeline at submitted(). A VirtualTextureProvider or GeometryPageProvider writes the page-table copy a
    ///        frame reads in its update() of that frame: the frame's submission waits with this (uploads_wait() orders only
    ///        copies seen completed — what the asset manager's published assets need — and would let the frame read the
    ///        copy while the transfer queue writes it).
    [[nodiscard]] auto submissions_wait(PipelineStage stages = PipelineStage::ALL_COMMANDS) const noexcept -> TimelineSemaphoreWait;

    /// @brief The queue copies run on.
    [[nodiscard]] auto queue() const noexcept -> Queue&;

private:
    struct State;

private:
    std::unique_ptr<State> m_state;
};

/// @brief How a VirtualTextureFeedbackReadback is made.
struct VirtualTextureFeedbackDescription
{
    Device* device = nullptr;                                     ///< Where its buffers are made (required; outlives it).
    std::uint32_t capacity = 1U << 14U;                           ///< Entries a frame's shaders write at most (more are counted, not written).
    std::uint32_t frames_in_flight = 2;                           ///< Buffer pairs: frame n uses pair n % frames_in_flight.
    std::string_view debug_name = "virtual texture feedback";     ///< Prefix of its buffers' debug names.
};

/// @brief The feedback buffers shaders append to (gfx_virtual_texture_feedback() of gfx/assets/virtual_texture.glsl) and their
///        readback, one pair per frame in flight: a device-local storage buffer (four header words — the entries appended,
///        also past the capacity, the capacity, two reserved — then two words per entry: docs/asset-formats.md
///        "Virtual-texture feedback buffers") and a host-readable copy.
///
/// @code
/// VirtualTextureFeedbackReadback feedback{{.device = &device, .capacity = 16384, .frames_in_flight = 2}};
/// // frame n, after waiting for frame n − 2 (FrameTimeline):
/// provider.submit_feedback(feedback.entries(n - 2));     // what frame n − 2's shaders asked for
/// provider.update(n);
/// feedback.record_reset(recorder, n);                     // before the frame's shaders
/// ...                                                     // shaders: gfx_virtual_texture_feedback(feedback.shader_index(n), tile)
/// feedback.record_readback(recorder, n);                  // after them
/// @endcode
///
/// The pair of frame n is reused by frame n + frames_in_flight: record_reset() of a frame only once the frame that used its pair
/// before completed, and read entries() of a frame after its commands completed and before its pair is reset. The readback
/// copies the whole buffer (header + capacity × 8 bytes). Threading: one thread at a time.
class VirtualTextureFeedbackReadback
{
public:
    /// @throws AssetManagerError (VIRTUAL_TEXTURE) when the description cannot work; graphics errors propagate.
    explicit VirtualTextureFeedbackReadback(VirtualTextureFeedbackDescription description);
    ~VirtualTextureFeedbackReadback();

    VirtualTextureFeedbackReadback(const VirtualTextureFeedbackReadback&) = delete;
    auto operator=(const VirtualTextureFeedbackReadback&) -> VirtualTextureFeedbackReadback& = delete;

    /// @brief The bindless storage-buffer index frame @p frame's shaders append to.
    [[nodiscard]] auto shader_index(std::uint64_t frame) const noexcept -> std::uint32_t;

    /// @brief The device buffer frame @p frame's shaders append to.
    [[nodiscard]] auto buffer(std::uint64_t frame) const noexcept -> BufferHandle;

    /// @brief The host-readable buffer frame @p frame's feedback is copied into.
    [[nodiscard]] auto readback_buffer(std::uint64_t frame) const noexcept -> BufferHandle;

    /// @brief Entries a frame's shaders write at most.
    [[nodiscard]] auto capacity() const noexcept -> std::uint32_t;

    /// @brief Buffer pairs.
    [[nodiscard]] auto frames_in_flight() const noexcept -> std::uint32_t;

    /// @brief Bytes of each buffer (header and entries).
    [[nodiscard]] auto buffer_bytes() const noexcept -> std::uint64_t;

    /// @brief Records, before frame @p frame's shaders: its buffer's header written (no entries, the capacity), then made
    ///        visible to shaders of any stage.
    template<QueueType Type>
        requires (has_any(Recorder<Type>::CAPABILITIES, QueueCapability::TRANSFER))
    void record_reset(Recorder<Type>& recorder,
                      std::uint64_t frame)
    {
        const BufferHandle device = buffer(frame);
        recorder.fill_buffer(device, 0, sizeof(std::uint32_t), 0);
        recorder.fill_buffer(device, sizeof(std::uint32_t), sizeof(std::uint32_t), capacity());
        const std::array barriers{buffer_barrier(device, ResourceState::TRANSFER_DESTINATION, ResourceState::SHADER_STORAGE_READ_WRITE)};
        recorder.barrier(BarrierBatch{.buffer_barriers = barriers});
    }

    /// @brief Records, after frame @p frame's shaders: its buffer copied into its host-readable buffer, then made visible to
    ///        the CPU.
    template<QueueType Type>
        requires (has_any(Recorder<Type>::CAPABILITIES, QueueCapability::TRANSFER))
    void record_readback(Recorder<Type>& recorder,
                         std::uint64_t frame)
    {
        const BufferHandle device = buffer(frame);
        const BufferHandle host = readback_buffer(frame);
        const std::array before{buffer_barrier(device, ResourceState::SHADER_STORAGE_READ_WRITE, ResourceState::TRANSFER_SOURCE)};
        recorder.barrier(BarrierBatch{.buffer_barriers = before});
        const std::array regions{BufferCopyRegion{.size = buffer_bytes()}};
        recorder.copy_buffer(device, host, regions);
        const std::array after{buffer_barrier(host, ResourceState::TRANSFER_DESTINATION, ResourceState::HOST_READ)};
        recorder.barrier(BarrierBatch{.buffer_barriers = after});
    }

    /// @brief The entries frame @p frame's shaders wrote (at most capacity()), once its commands completed: valid until the
    ///        frame's pair is reset.
    [[nodiscard]] auto entries(std::uint64_t frame) -> std::span<const VirtualTextureFeedback>;

    /// @brief The same entries read as virtualized-geometry feedback (gfx_geometry_feedback() of gfx/assets/geometry.glsl
    ///        writes (geometry index, page) in the same two words), for GeometryPageProvider::submit_feedback(): one readback
    ///        can serve virtual textures or geometry, not both at once.
    [[nodiscard]] auto geometry_entries(std::uint64_t frame) -> std::span<const GeometryFeedback>;

    /// @brief The entries frame @p frame's shaders appended, also those past the capacity (dropped), once its commands
    ///        completed.
    [[nodiscard]] auto appended(std::uint64_t frame) -> std::uint32_t;

private:
    struct State;

private:
    std::unique_ptr<State> m_state;
};

} // namespace gfx::assets
