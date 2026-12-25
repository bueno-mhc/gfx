/// @file views.cppm
/// @brief The Renderer: a Scene, the views that look at it, and the passes a frame declares on the application's render graph.
///
/// @code
/// gfx::renderer::Renderer renderer{device, {.frames_in_flight = 2}};
/// const ViewHandle main = renderer.add_view({.camera = camera, .extent = {.width = 1920, .height = 1080, .depth = 1}});
/// // every frame
/// graph.begin_frame(...);
/// renderer.declare(graph);                                  // uploads, culling, visibility, resolve, output of every view
/// const ViewOutputs& outputs = renderer.outputs(main);      // blit outputs.output to the swapchain, add the UI, ...
/// graph.execute({.frame_signal = timeline.frame_signal()});
/// @endcode
///
/// A frame of a view: a culling pass (frustum, then two phases with occlusion: last frame's visible instances, the hierarchical
/// depth of what they left, the others tested against it), indirect draws into the visibility buffer (instance and triangle per
/// pixel, reversed depth), a resolve that rebuilds each pixel's triangle, barycentrics and derivatives into a thin G-buffer and
/// the shaded color (or a debug view), and an output pass (exposure, tonemapping, sRGB encoding). Culling changes no pixel: the
/// tests compare culled frames with frames drawing every instance.
///
/// The renderer owns no device and no graph: it takes the application's Device& (graphics queue) and declares passes on the
/// graph the application executes. It needs indirect draws with a count read from a buffer and a first instance
/// (DeviceFeature::DRAW_INDIRECT_COUNT, MULTI_DRAW_INDIRECT, DRAW_INDIRECT_FIRST_INSTANCE) and the primitive id in fragment
/// shaders (DeviceFeature::GEOMETRY_SHADER); a device without them is refused with a BackendCapabilityError.
export module gfx.renderer:views;

import std;
import gfx.core.math;
import gfx.core.types;
import gfx.camera.interface;
import gfx.interface;
import gfx.render_graph;
import gfx.renderer.enums;
import gfx.renderer.handles;
import :records;
import :scene;

export namespace gfx::renderer
{

/// @brief The light the SHADED view uses until R5's lights (a directional light and a uniform ambient term).
struct PreviewLight
{
    Vector3 direction{.x = 0.4F, .y = 0.8F, .z = 0.45F}; ///< Toward the light (normalized by the renderer).
    float intensity = 2.5F;                              ///< Its intensity.
    Vector3 color{.x = 1.0F, .y = 0.97F, .z = 0.92F};    ///< Its color (linear).
    float ambient = 0.3F;                                ///< Uniform ambient light.
};

/// @brief Describes a view.
struct ViewDescription
{
    camera::CameraDescription camera{};        ///< Projection, orientation, position relative to camera_origin. Its clip conventions are
                                               ///< replaced: the renderer uses depth in [0, 1], reversed, and +Y down.
    WorldPoint camera_origin{};                ///< Added to camera.position (large worlds: keep camera.position small).
    Extent extent{.width = 1, .height = 1, .depth = 1}; ///< Size of the view's images.
    DebugView debug_view = DebugView::SHADED;  ///< What the resolve writes.
    CullingMode culling = CullingMode::FRUSTUM_AND_OCCLUSION; ///< How instances are culled.
    PreviewLight light{};                      ///< The SHADED view's light.
    Vector3 background{.x = 0.18F, .y = 0.22F, .z = 0.3F}; ///< Color where nothing is drawn (linear).
    float exposure = 1.0F;                     ///< Exposure before tonemapping (SHADED).
    std::string_view debug_name = "view";      ///< Prefix of the view's passes and images.
};

/// @brief What a view's passes produced this frame, on the frame's graph.
struct ViewOutputs
{
    render_graph::GraphTexture output{};             ///< Display-referred color, RENDERER_OUTPUT_FORMAT (sRGB-encoded values).
    render_graph::GraphTexture color{};              ///< Linear shaded color (or the debug view), RENDERER_COLOR_FORMAT.
    render_graph::GraphTexture visibility{};         ///< Instance + 1 and triangle per pixel, RENDERER_VISIBILITY_FORMAT.
    render_graph::GraphTexture depth{};              ///< Reversed depth, RENDERER_DEPTH_FORMAT.
    render_graph::GraphTexture hierarchical_depth{}; ///< The farthest depth per region, every level (invalid without occlusion culling).
    render_graph::GraphTexture normal{};             ///< World normal and roughness (thin G-buffer).
    render_graph::GraphTexture base_color{};         ///< Base color and metallic (thin G-buffer).
    render_graph::GraphBuffer counters{};            ///< RENDERER_COUNTER_WORDS words in RendererCounter order.
    render_graph::GraphBuffer visibility_bits{};     ///< One bit per instance slot: visible at the end of the frame (occlusion culling only).
};

/// @brief A view's counters of one frame (RendererCounter).
struct ViewCounters
{
    std::uint32_t first_phase_draws = 0;  ///< Instances the first phase drew.
    std::uint32_t second_phase_draws = 0; ///< Instances the second phase drew.
    std::uint32_t tested = 0;             ///< Live instances tested (second phase, or the single pass).
    std::uint32_t frustum_culled = 0;     ///< Outside the view volume.
    std::uint32_t occlusion_culled = 0;   ///< Hidden behind what the first phase drew.
    std::uint32_t visible = 0;            ///< Visible at the end of the frame.
};

/// @brief Describes a renderer.
struct RendererDescription
{
    SceneDescription scene{};                                        ///< The scene's capacities.
    std::uint32_t maximum_views = DEFAULT_MAXIMUM_VIEWS;             ///< Views at once.
    std::uint32_t frames_in_flight = DEFAULT_RENDERER_FRAMES_IN_FLIGHT; ///< The render graph's frames in flight (counters are kept per frame in flight).
    std::uint64_t record_upload_bytes = DEFAULT_RECORD_UPLOAD_BYTES; ///< Scene records a frame uploads at most.
    std::uint64_t geometry_upload_bytes = DEFAULT_GEOMETRY_UPLOAD_BYTES; ///< Mesh geometry a frame uploads at most.
    std::string_view debug_name = "renderer";                        ///< Prefix of its objects' names.
};

/// @brief What the renderer did in its last declared frame.
struct RendererStatistics
{
    std::uint64_t frame = 0;                ///< The last declared frame.
    std::uint64_t record_bytes = 0;         ///< Scene record bytes it uploaded.
    std::uint32_t mesh_records = 0;         ///< Mesh records it uploaded.
    std::uint32_t material_records = 0;     ///< Material records it uploaded.
    std::uint32_t instance_records = 0;     ///< Instance records it uploaded.
    std::uint64_t geometry_bytes = 0;       ///< Geometry bytes it copied.
    std::uint32_t views = 0;                ///< Views it declared.
    std::uint64_t origin_moves = 0;         ///< Times the frame's origin moved since the renderer was made.
};

/// @brief The renderer (see the module's documentation).
class Renderer : private HandleIssuer
{
public:
    /// @param device      The application's device (its graphics queue runs every pass).
    /// @param description Capacities and budgets.
    /// @throws BackendCapabilityError when the device lacks a feature the renderer needs.
    explicit Renderer(Device& device,
                      const RendererDescription& description = {});
    ~Renderer();

    Renderer(const Renderer&) = delete;
    auto operator=(const Renderer&) -> Renderer& = delete;
    Renderer(Renderer&&) = delete;
    auto operator=(Renderer&&) -> Renderer& = delete;

    /// @brief What it draws.
    [[nodiscard]] auto scene() noexcept -> Scene&;

    /// @brief What it draws.
    [[nodiscard]] auto scene() const noexcept -> const Scene&;

    /// @brief Adds a view. @throws InvalidUsageError for a zero extent or when every view slot is taken.
    auto add_view(const ViewDescription& description) -> ViewHandle;

    /// @brief Changes a view (from the next declared frame).
    void update_view(ViewHandle view,
                     const ViewDescription& description);

    /// @brief Removes a view.
    void remove_view(ViewHandle view);

    /// @brief A view's description.
    [[nodiscard]] auto view(ViewHandle view) const -> const ViewDescription&;

    /// @brief Declares the frame on @p graph (between its begin_frame and execute): the scene's uploads, then every view's passes.
    ///        The scene must not change between this call and the graph's execution.
    void declare(render_graph::RenderGraph& graph);

    /// @brief What @p view's passes produced in the last declared frame.
    [[nodiscard]] auto outputs(ViewHandle view) const -> const ViewOutputs&;

    /// @brief @p view's counters of frame @p frame, read back from the GPU: valid once that frame's GPU work finished (frame N −
    ///        frames_in_flight has once frame N was begun: the graph waits for it) and while at most frames_in_flight frames were
    ///        declared after it; std::nullopt when frame @p frame's buffer was reused or the view did not render that frame.
    [[nodiscard]] auto counters(ViewHandle view,
                                std::uint64_t frame) const -> std::optional<ViewCounters>;

    /// @brief The frame's origin: instances and cameras are uploaded relative to it.
    [[nodiscard]] auto origin() const noexcept -> const WorldPoint&;

    /// @brief The view constants @p view was given in the last declared frame (tests check the culling against them).
    [[nodiscard]] auto view_constants(ViewHandle view) const -> const GpuView&;

    /// @brief What the last declared frame did.
    [[nodiscard]] auto statistics() const noexcept -> const RendererStatistics&;

    /// @brief The device.
    [[nodiscard]] auto device() const noexcept -> Device&;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace gfx::renderer
