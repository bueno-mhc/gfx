/// @file graph.cppm
/// @brief RenderGraph, PassBuilder and PassContext.
///
/// A frame: begin_frame(), resources imported or created, passes added (each declares its accesses in a setup callable run
/// at once, and stores an execute callable recorded later), compile() (validation, culling, ordering, queues, barriers,
/// lifetimes, aliasing; the plan is cached while the topology does not change), then execute() (R2).
///
/// The execute callable of each kind of pass is checked at compile time:
/// - RASTER: `execute(PassContext&, RenderingCommands&)` — the graph begins the rendering pass from the declared attachments;
/// - GRAPHICS: `execute(PassContext&, GraphicsRecorder&)`;
/// - COMPUTE, ASYNC_COMPUTE, RAY_TRACING: `execute(PassContext&, ComputeRecorder&)` (on whichever queue the pass runs);
/// - TRANSFER, ASYNC_TRANSFER: `execute(PassContext&, TransferRecorder&)`;
/// - HOST: `execute(PassContext&)`.
/// Callables are stored by value in a per-frame arena: no std::function, no allocation once the arena reached the frame's size.
export module gfx.render_graph:graph;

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

export namespace gfx::render_graph
{

class RenderGraph;
struct RenderGraphState;

/// @brief Declares the accesses of the pass being added; handed to its setup callable.
///
/// Reads name the version they read; writes return the next version, which later passes read. A write discards the previous
/// contents of the subresources it covers (WRITE); read_write() keeps and modifies them. Attachments are writes of the
/// texture (or read and write, with Load::keep()).
class PassBuilder
{
public:
    PassBuilder(const PassBuilder&) = delete;
    PassBuilder(PassBuilder&&) = delete;
    auto operator=(const PassBuilder&) -> PassBuilder& = delete;
    auto operator=(PassBuilder&&) -> PassBuilder& = delete;
    ~PassBuilder() = default;

    /// @brief The pass being declared.
    [[nodiscard]] auto pass() const noexcept -> GraphPass;

    /// @brief Creates a transient texture (version 0: nothing written yet).
    auto create_texture(const GraphTextureDescription& description) -> GraphTexture;

    /// @brief Creates a transient buffer (version 0: nothing written yet).
    auto create_buffer(const GraphBufferDescription& description) -> GraphBuffer;

    /// @brief Creates a transient acceleration structure (version 0: nothing built yet).
    auto create_acceleration_structure(const GraphAccelerationStructureDescription& description) -> GraphAccelerationStructure;

    /// @brief Reads @p range of @p texture in @p state (a reading state).
    void read(GraphTexture texture, ResourceState state, TextureRange range = {});

    /// @brief Writes @p range of @p texture in @p state (a writing state), discarding its previous contents.
    /// @return The version this write makes.
    auto write(GraphTexture texture, ResourceState state, TextureRange range = {}) -> GraphTexture;

    /// @brief Reads and writes @p range of @p texture in @p state (a writing state), keeping its previous contents.
    /// @return The version this write makes.
    auto read_write(GraphTexture texture, ResourceState state, TextureRange range = {}) -> GraphTexture;

    /// @brief Reads @p range of @p buffer in @p state.
    void read(GraphBuffer buffer, ResourceState state, BufferRange range = {});

    /// @brief Writes @p range of @p buffer in @p state, discarding its previous contents.
    auto write(GraphBuffer buffer, ResourceState state, BufferRange range = {}) -> GraphBuffer;

    /// @brief Reads and writes @p range of @p buffer in @p state, keeping its previous contents.
    auto read_write(GraphBuffer buffer, ResourceState state, BufferRange range = {}) -> GraphBuffer;

    /// @brief Reads @p structure (traced by shaders, or the source of a copy or update).
    void read(GraphAccelerationStructure structure, ResourceState state = ResourceState::ACCELERATION_STRUCTURE_READ);

    /// @brief Builds or updates @p structure.
    auto write(GraphAccelerationStructure structure, ResourceState state = ResourceState::ACCELERATION_STRUCTURE_WRITE)
        -> GraphAccelerationStructure;

    /// @brief Renders into @p texture as color attachment @p location (raster passes); @p range must name one mip level.
    /// @return The version the pass makes.
    auto color_attachment(GraphTexture texture, std::uint32_t location, Load load = Load::discard(), TextureRange range = TextureRange::mip(0))
        -> GraphTexture;

    /// @brief Resolves color attachment @p location (multisampled) into @p texture (single-sampled) at the end of the pass.
    auto resolve_attachment(GraphTexture texture, std::uint32_t location, ResolveMode mode = ResolveMode::AVERAGE,
                            TextureRange range = TextureRange::mip(0)) -> GraphTexture;

    /// @brief Renders into @p texture as the depth/stencil attachment, tested and written.
    auto depth_attachment(GraphTexture texture, Load load = Load::discard(), TextureRange range = TextureRange::mip(0)) -> GraphTexture;

    /// @brief Uses @p texture as the depth/stencil attachment, tested but not written.
    void depth_attachment_read_only(GraphTexture texture, TextureRange range = TextureRange::mip(0));

    /// @brief Keeps the pass even when nothing reads what it writes (it has effects the graph does not see).
    void side_effect();

    /// @brief Orders the pass after @p other (no data dependency: culling may still remove @p other).
    void depends_on(GraphPass other);

private:
    friend class RenderGraph;

    PassBuilder(RenderGraph& graph, std::uint32_t pass) noexcept;

private:
    RenderGraph* m_graph{};
    std::uint32_t m_pass{};
};

/// @brief What a pass's execute callable may use: the physical resources behind the handles it declared.
///
/// Every lookup checks (at ValidationLevel::COMMANDS) that the pass declared the resource, and throws a RenderGraphError
/// (UNDECLARED_ACCESS) naming the pass and the resource otherwise.
class PassContext
{
public:
    PassContext(const PassContext&) = delete;
    PassContext(PassContext&&) = delete;
    auto operator=(const PassContext&) -> PassContext& = delete;
    auto operator=(PassContext&&) -> PassContext& = delete;
    ~PassContext() = default;

    /// @brief The frame being recorded.
    [[nodiscard]] auto frame() const noexcept -> std::uint64_t;

    /// @brief The pass's name.
    [[nodiscard]] auto pass_name() const noexcept -> std::string_view;

    /// @brief The image behind @p texture.
    [[nodiscard]] auto image(GraphTexture texture) const -> ImageHandle;

    /// @brief A view of @p range of @p texture (every subresource by default).
    [[nodiscard]] auto view(GraphTexture texture, TextureRange range = {}) const -> ImageViewHandle;

    /// @brief The bindless sampled index of @p texture (every subresource), for shaders.
    [[nodiscard]] auto sampled_index(GraphTexture texture) const -> SampledImageIndex;

    /// @brief The bindless storage index of mip level @p level of @p texture, for shaders.
    [[nodiscard]] auto storage_index(GraphTexture texture, std::uint32_t level = 0) const -> StorageImageIndex;

    /// @brief The extent of mip level 0 of @p texture.
    [[nodiscard]] auto extent(GraphTexture texture) const -> Extent;

    /// @brief The buffer behind @p buffer.
    [[nodiscard]] auto buffer(GraphBuffer buffer) const -> BufferHandle;

    /// @brief The bindless storage index of @p buffer, for shaders.
    [[nodiscard]] auto storage_index(GraphBuffer buffer) const -> StorageBufferIndex;

    /// @brief The mapped memory of a host-visible @p buffer (host passes write uploads through it).
    [[nodiscard]] auto mapped_memory(GraphBuffer buffer) const -> std::span<std::byte>;

    /// @brief The acceleration structure behind @p structure.
    [[nodiscard]] auto acceleration_structure(GraphAccelerationStructure structure) const -> AccelerationStructureHandle;

    /// @brief The area a raster pass renders.
    [[nodiscard]] auto render_area() const noexcept -> Rectangle;

private:
    friend class RenderGraph;
    friend struct RenderGraphState;

    PassContext(RenderGraphState& state, std::uint32_t position) noexcept;

private:
    RenderGraphState* m_state{};
    std::uint32_t m_position{};
};

/// @brief Calls a stored execute callable: the commands are RenderingCommands, GraphicsRecorder, ComputeRecorder or
///        TransferRecorder by the pass's kind (null for host passes).
using ExecuteThunk = void (*)(void* callable, PassContext& context, void* commands);

/// @brief Destroys a stored execute callable.
using DestroyThunk = void (*)(void* callable) noexcept;

/// @brief The commands a pass of kind @p Kind records with (host passes record none: their callables take the context only).
template<PassKind Kind>
using PassCommands = std::conditional_t<
    Kind == PassKind::RASTER, RenderingCommands,
    std::conditional_t<Kind == PassKind::GRAPHICS, GraphicsRecorder,
                       std::conditional_t<Kind == PassKind::TRANSFER || Kind == PassKind::ASYNC_TRANSFER, TransferRecorder,
                                          std::conditional_t<Kind == PassKind::HOST, PassContext, ComputeRecorder>>>>;

/// @brief An execute callable a pass of kind @p Kind accepts.
template<class Execute, PassKind Kind>
concept PassExecute = (Kind == PassKind::HOST && std::invocable<Execute&, PassContext&>) ||
                      (Kind != PassKind::HOST && requires(Execute& execute, PassContext& context, PassCommands<Kind>& commands) {
                          std::invoke(execute, context, commands);
                      });

/// @brief A setup callable: it declares the pass's accesses.
template<class Setup>
concept PassSetup = std::invocable<Setup&, PassBuilder&>;

/// @brief The render graph: declare a frame's passes and resources, compile, execute.
class RenderGraph : private HandleIssuer
{
public:
    /// @brief Creates a graph recording for @p device.
    /// @throws InvalidUsageError when frames_in_flight is 0.
    explicit RenderGraph(Device& device, const RenderGraphDescription& description = {});

    ~RenderGraph();

    RenderGraph(const RenderGraph&) = delete;
    RenderGraph(RenderGraph&&) = delete;
    auto operator=(const RenderGraph&) -> RenderGraph& = delete;
    auto operator=(RenderGraph&&) -> RenderGraph& = delete;

    /// @brief Starts declaring frame @p frame (frames numbered from 1, increasing): the previous frame's declarations and
    ///        execute callables are released (the compiled plan is kept for the cache).
    /// @throws InvalidUsageError when @p frame is 0 or not greater than the previous frame.
    void begin_frame(std::uint64_t frame);

    /// @brief The frame being declared.
    [[nodiscard]] auto frame() const noexcept -> std::uint64_t;

    /// @brief Sets the extent relative texture sizes scale (the output's size); takes effect at the next compilation.
    void set_reference_extent(Extent extent);

    /// @brief The extent relative texture sizes scale.
    [[nodiscard]] auto reference_extent() const noexcept -> Extent;

    /// @brief Changes the compiler's switches (the next compilation uses them).
    void set_options(const RenderGraphOptions& options);

    /// @brief The compiler's switches.
    [[nodiscard]] auto options() const noexcept -> const RenderGraphOptions&;

    /// @brief Creates a transient texture outside any pass.
    auto create_texture(const GraphTextureDescription& description) -> GraphTexture;

    /// @brief Creates a transient buffer outside any pass.
    auto create_buffer(const GraphBufferDescription& description) -> GraphBuffer;

    /// @brief Creates a transient acceleration structure outside any pass.
    auto create_acceleration_structure(const GraphAccelerationStructureDescription& description) -> GraphAccelerationStructure;

    /// @brief Imports a texture the application owns for this frame.
    auto import_texture(const ImportedTexture& texture) -> GraphTexture;

    /// @brief Imports a buffer the application owns for this frame.
    auto import_buffer(const ImportedBuffer& buffer) -> GraphBuffer;

    /// @brief Imports an acceleration structure the application owns for this frame.
    auto import_acceleration_structure(const ImportedAccelerationStructure& structure) -> GraphAccelerationStructure;

    /// @brief A texture kept from frame to frame under @p key: this frame's version and last frame's.
    auto history_texture(std::string_view key, const GraphTextureDescription& description) -> History<GraphTexture>;

    /// @brief A buffer kept from frame to frame under @p key: this frame's version and last frame's.
    auto history_buffer(std::string_view key, const GraphBufferDescription& description) -> History<GraphBuffer>;

    /// @brief Adds a pass of kind @p Kind: @p setup runs now and declares its accesses; @p execute is stored and recorded
    ///        when the frame executes.
    template<PassKind Kind, PassSetup Setup, PassExecute<Kind> Execute>
    auto add_pass(std::string_view name, Setup&& setup, Execute&& execute) -> GraphPass
    {
        using Callable = std::decay_t<Execute>; // functions are kept as pointers
        const std::uint32_t pass = begin_pass(name, Kind);
        PassBuilder builder{*this, pass};
        std::invoke(setup, builder);
        void* storage = allocate_callable(sizeof(Callable), alignof(Callable));
        ::new (storage) Callable(std::forward<Execute>(execute));
        DestroyThunk destroy = nullptr;
        if constexpr (!std::is_trivially_destructible_v<Callable>)
        {
            destroy = &destroy_callable<Callable>;
        }
        end_pass(pass, &invoke_callable<Callable, Kind>, destroy, storage);
        return GraphPass::create(handle_key(), pass);
    }

    /// @brief Adds a rendering pass: `execute(PassContext&, RenderingCommands&)`.
    template<PassSetup Setup, PassExecute<PassKind::RASTER> Execute>
    auto add_raster_pass(std::string_view name, Setup&& setup, Execute&& execute) -> GraphPass
    {
        return add_pass<PassKind::RASTER>(name, std::forward<Setup>(setup), std::forward<Execute>(execute));
    }

    /// @brief Adds graphics-queue work outside rendering passes: `execute(PassContext&, GraphicsRecorder&)`.
    template<PassSetup Setup, PassExecute<PassKind::GRAPHICS> Execute>
    auto add_graphics_pass(std::string_view name, Setup&& setup, Execute&& execute) -> GraphPass
    {
        return add_pass<PassKind::GRAPHICS>(name, std::forward<Setup>(setup), std::forward<Execute>(execute));
    }

    /// @brief Adds compute work on the graphics queue: `execute(PassContext&, ComputeRecorder&)`.
    template<PassSetup Setup, PassExecute<PassKind::COMPUTE> Execute>
    auto add_compute_pass(std::string_view name, Setup&& setup, Execute&& execute) -> GraphPass
    {
        return add_pass<PassKind::COMPUTE>(name, std::forward<Setup>(setup), std::forward<Execute>(execute));
    }

    /// @brief Adds compute work for the asynchronous compute queue: `execute(PassContext&, ComputeRecorder&)`.
    template<PassSetup Setup, PassExecute<PassKind::ASYNC_COMPUTE> Execute>
    auto add_async_compute_pass(std::string_view name, Setup&& setup, Execute&& execute) -> GraphPass
    {
        return add_pass<PassKind::ASYNC_COMPUTE>(name, std::forward<Setup>(setup), std::forward<Execute>(execute));
    }

    /// @brief Adds copies on the graphics queue: `execute(PassContext&, TransferRecorder&)`.
    template<PassSetup Setup, PassExecute<PassKind::TRANSFER> Execute>
    auto add_transfer_pass(std::string_view name, Setup&& setup, Execute&& execute) -> GraphPass
    {
        return add_pass<PassKind::TRANSFER>(name, std::forward<Setup>(setup), std::forward<Execute>(execute));
    }

    /// @brief Adds copies for the transfer queue: `execute(PassContext&, TransferRecorder&)`.
    template<PassSetup Setup, PassExecute<PassKind::ASYNC_TRANSFER> Execute>
    auto add_async_transfer_pass(std::string_view name, Setup&& setup, Execute&& execute) -> GraphPass
    {
        return add_pass<PassKind::ASYNC_TRANSFER>(name, std::forward<Setup>(setup), std::forward<Execute>(execute));
    }

    /// @brief Adds ray tracing work on the graphics queue: `execute(PassContext&, ComputeRecorder&)`.
    template<PassSetup Setup, PassExecute<PassKind::RAY_TRACING> Execute>
    auto add_ray_tracing_pass(std::string_view name, Setup&& setup, Execute&& execute) -> GraphPass
    {
        return add_pass<PassKind::RAY_TRACING>(name, std::forward<Setup>(setup), std::forward<Execute>(execute));
    }

    /// @brief Adds CPU work run while the frame is recorded: `execute(PassContext&)`.
    template<PassSetup Setup, PassExecute<PassKind::HOST> Execute>
    auto add_host_pass(std::string_view name, Setup&& setup, Execute&& execute) -> GraphPass
    {
        return add_pass<PassKind::HOST>(name, std::forward<Setup>(setup), std::forward<Execute>(execute));
    }

    /// @brief Compiles the frame's declarations (or takes the cached plan when the topology did not change).
    /// @throws RenderGraphError listing every problem found.
    auto compile() -> const CompiledGraph&;

    /// @brief The last compiled plan.
    /// @throws InvalidUsageError when nothing was compiled yet.
    [[nodiscard]] auto compiled() const -> const CompiledGraph&;

    /// @brief The topology key of the frame's declarations so far.
    [[nodiscard]] auto topology_key() const -> std::uint64_t;

    /// @brief Numbers about the last compilation and the frames executed.
    [[nodiscard]] auto statistics() const noexcept -> const RenderGraphStatistics&;

    /// @brief The last compiled plan as a Mermaid flowchart: passes by queue (culled ones dashed), resources with their
    ///        lifetimes and heap places, accesses, barrier counts.
    [[nodiscard]] auto mermaid() const -> std::string;

    /// @brief The last compiled plan as a Graphviz digraph (the same content as mermaid()).
    [[nodiscard]] auto graphviz() const -> std::string;

    /// @brief The device the graph records for.
    [[nodiscard]] auto device() const noexcept -> Device&;

private:
    friend class PassBuilder;
    friend class PassContext;

    auto begin_pass(std::string_view name, PassKind kind) -> std::uint32_t;
    void end_pass(std::uint32_t pass, ExecuteThunk invoke, DestroyThunk destroy, void* callable);
    auto allocate_callable(std::size_t size, std::size_t alignment) -> void*;

    template<class Callable, PassKind Kind>
    static void invoke_callable(void* callable, PassContext& context, void* commands)
    {
        Callable& function = *static_cast<Callable*>(callable);
        if constexpr (Kind == PassKind::HOST)
        {
            (void)commands;
            std::invoke(function, context);
        }
        else
        {
            std::invoke(function, context, *static_cast<PassCommands<Kind>*>(commands));
        }
    }

    template<class Callable>
    static void destroy_callable(void* callable) noexcept
    {
        static_cast<Callable*>(callable)->~Callable();
    }

private:
    std::unique_ptr<RenderGraphState> m_state{};
};

} // namespace gfx::render_graph
