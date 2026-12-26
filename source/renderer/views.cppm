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
export import gfx.renderer.records;
import :scene;

export namespace gfx::renderer
{

/// @brief Describes a view.
struct ViewDescription
{
    camera::CameraDescription camera{};        ///< Projection, orientation, position relative to camera_origin. Its clip conventions are
                                               ///< replaced: the renderer uses depth in [0, 1], reversed, and +Y down.
    WorldPoint camera_origin{};                ///< Added to camera.position (large worlds: keep camera.position small).
    Extent extent{.width = 1, .height = 1, .depth = 1}; ///< Size of the view's images.
    DebugView debug_view = DebugView::SHADED;  ///< What the view's color shows.
    CullingMode culling = CullingMode::FRUSTUM_AND_OCCLUSION; ///< How instances are culled.
    Vector3 ambient{.x = 0.2F, .y = 0.22F, .z = 0.25F};    ///< Uniform ambient radiance lighting every surface (linear; R6's sky replaces it).
    Vector3 background{.x = 0.18F, .y = 0.22F, .z = 0.3F}; ///< Radiance where nothing is drawn (linear).
    float exposure = 1.0F;                     ///< Exposure before tonemapping (SHADED): exposure_from_ev100() for physical light units.
    std::string_view debug_name = "view";      ///< Prefix of the view's passes and images.
};

/// @brief What a view's passes produced this frame, on the frame's graph.
struct ViewOutputs
{
    render_graph::GraphTexture output{};             ///< Display-referred color, RENDERER_OUTPUT_FORMAT (sRGB-encoded values).
    render_graph::GraphTexture color{};              ///< Linear shaded radiance (or the debug view), RENDERER_COLOR_FORMAT.
    render_graph::GraphTexture visibility{};         ///< Instance + 1 and triangle per pixel, RENDERER_VISIBILITY_FORMAT.
    render_graph::GraphTexture depth{};              ///< Reversed depth, RENDERER_DEPTH_FORMAT.
    render_graph::GraphTexture hierarchical_depth{}; ///< The farthest depth per region, every level (invalid without occlusion culling).
    render_graph::GraphTexture normal{};             ///< World shading normal and perceptual roughness after specular anti-aliasing (G-buffer).
    render_graph::GraphTexture base_color{};         ///< Base color and metallic (G-buffer).
    render_graph::GraphTexture emissive{};           ///< Emitted radiance and ambient occlusion (G-buffer).
    render_graph::GraphTexture specular{};           ///< The dielectric part's F0 and F90 (G-buffer).
    render_graph::GraphBuffer tiles{};               ///< Per shading model an indirect dispatch, then its tiles (RENDERER_TILE_HEADER_WORDS first).
    render_graph::GraphBuffer clusters{};            ///< The clusters' light lists (RENDERER_CLUSTER_WORDS each; the last: the directional lights).
    render_graph::GraphTexture dfg{};                ///< The DFG table the shading read (the frame's, shared by its views).
    render_graph::GraphBuffer counters{};            ///< RENDERER_COUNTER_WORDS words in RendererCounter order.
    render_graph::GraphBuffer visibility_bits{};     ///< One bit per instance slot: visible at the end of the frame (occlusion culling only).
    render_graph::GraphTexture sky_view{};           ///< The sky-view table around its camera (physical skies; else invalid).
    render_graph::GraphTexture aerial_perspective{}; ///< The aerial perspective volume of its view (physical skies with it; else invalid).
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
    std::array<std::uint32_t, RENDERER_SHADING_MODELS> tiles{}; ///< Classification tiles holding each shading model's pixels (ShadingModel order).
    std::uint32_t cluster_lights = 0;     ///< Light references in the clusters' lists.
    std::uint32_t cluster_overflows = 0;  ///< Clusters that dropped lights.
    std::array<std::uint32_t, RENDERER_DRAW_LISTS> first_phase_lists{};  ///< The first phase's draws per list (solid, solid double-sided, masked, masked double-sided).
    std::array<std::uint32_t, RENDERER_DRAW_LISTS> second_phase_lists{}; ///< The second phase's.
};

/// @brief The exposure that maps a scene metered at @p ev100 (exposure value at ISO 100) to the output (Lagarde: 1 / (1.2 × 2^EV)).
[[nodiscard]] inline auto
exposure_from_ev100(double ev100) noexcept -> float
{
    return static_cast<float>(1.0 / (1.2 * std::exp2(ev100)));
}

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
    std::uint32_t light_records = 0;        ///< Light records it uploaded.
    std::uint64_t geometry_bytes = 0;       ///< Geometry bytes it copied.
    std::uint32_t views = 0;                ///< Views it declared.
    std::uint64_t origin_moves = 0;         ///< Times the frame's origin moved since the renderer was made.
    bool atmosphere_tables_computed = false; ///< The frame computed the atmosphere's transmittance and multiple-scattering tables.
    bool environment_captured = false;      ///< The frame captured the environment (its levels, prefiltered levels and irradiance).
    bool reflection_probe_captured = false; ///< The frame captured a reflection probe (its slot: captured_reflection_probe).
    std::uint32_t captured_reflection_probe = 0; ///< The probe slot the frame captured.
    std::uint32_t shadow_cascades = 0;      ///< Shadow cascades the frame drew (0: no light casts shadows, or no view).
    std::uint32_t virtual_shadow_levels = 0; ///< Levels of the virtual shadow map the frame drew (0: none).
    std::uint32_t virtual_shadow_invalidations = 0; ///< Changed instances' spheres the frame's virtual shadow map invalidated pages under.
    bool virtual_shadow_reset = false;      ///< The frame reset every level of the virtual shadow map (pages drawn again when needed).
    std::uint64_t virtual_shadow_resets = 0; ///< Frames that reset every level since the renderer was made.
    std::uint64_t virtual_shadow_level_resets = 0; ///< Levels reset alone (their depth range moved with the camera) since then.
};

/// @brief What a frame's virtual shadow map did, read back from the GPU (VirtualShadowCounter order).
struct VirtualShadowCounters
{
    std::uint32_t requested_pages = 0;   ///< Pages the views needed.
    std::uint32_t mapped_pages = 0;      ///< Pages holding a physical page after the frame's allocation.
    std::uint32_t rendered_pages = 0;    ///< Pages drawn (newly needed, or under something that changed).
    std::uint32_t overflowed_pages = 0;  ///< Needed pages left without a physical page (read from a coarser level).
    std::uint32_t invalidated_pages = 0; ///< Mapped pages under a changed instance.
    std::uint32_t freed_pages = 0;       ///< Physical pages given back.
    std::uint32_t draws = 0;             ///< Draws of instances into levels.
    std::uint32_t overflowed_draws = 0;  ///< Draws dropped past a list's capacity.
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

    /// @brief The shadows' record of the last declared frame (flags 0: no light cast shadows, or no view was live).
    [[nodiscard]] auto shadow_constants() const noexcept -> const GpuShadow&;

    /// @brief The records of the last declared frame's shadow cascades (as many as the shadowed light has; empty without shadows).
    [[nodiscard]] auto shadow_cascade_constants() const noexcept -> std::span<const GpuShadowCascade>;

    /// @brief The virtual shadow map's record of the last declared frame (levels 0: no virtual shadow map).
    [[nodiscard]] auto virtual_shadow_constants() const noexcept -> const GpuVirtualShadow&;

    /// @brief The records of the last declared frame's virtual shadow map levels (empty without one).
    [[nodiscard]] auto virtual_shadow_level_constants() const noexcept -> std::span<const GpuVirtualShadowLevel>;

    /// @brief The virtual shadow map's counters of frame @p frame, read back from the GPU (valid as counters() are); std::nullopt
    ///        when that frame drew no virtual shadow map or its buffer was reused.
    [[nodiscard]] auto virtual_shadow_counters(std::uint64_t frame) const -> std::optional<VirtualShadowCounters>;

    /// @brief What the last declared frame did.
    [[nodiscard]] auto statistics() const noexcept -> const RendererStatistics&;

    /// @brief The DFG table (RENDERER_DFG_SIZE², RENDERER_DFG_FORMAT: the specular albedo's F0 and F90 parts in red and green),
    ///        computed on the GPU by the first declared frame; in ResourceState::SHADER_SAMPLED_READ between frames afterwards.
    [[nodiscard]] auto dfg_table() const noexcept -> const Image&;

    /// @brief Whether a declared frame has computed the DFG table.
    [[nodiscard]] auto dfg_table_ready() const noexcept -> bool;

    /// @brief The atmosphere's transmittance table (RENDERER_TRANSMITTANCE_WIDTH × RENDERER_TRANSMITTANCE_HEIGHT,
    ///        RENDERER_ATMOSPHERE_TABLE_FORMAT), computed by a frame of a physical sky when the atmosphere changed.
    [[nodiscard]] auto transmittance_table() const noexcept -> const Image&;

    /// @brief The atmosphere's multiple-scattering table (RENDERER_MULTIPLE_SCATTERING_SIZE², RENDERER_ATMOSPHERE_TABLE_FORMAT).
    [[nodiscard]] auto multiple_scattering_table() const noexcept -> const Image&;

    /// @brief The environment captured around the first view (RENDERER_ENVIRONMENT_SIZE², six layers, RENDERER_ENVIRONMENT_LEVELS
    ///        levels: each the mean of the one above), RENDERER_ENVIRONMENT_FORMAT.
    [[nodiscard]] auto environment_cube() const noexcept -> const Image&;

    /// @brief The environment's prefiltered cube (six layers, RENDERER_SPECULAR_LEVELS levels: level l for perceptual roughness
    ///        l / (levels − 1)).
    [[nodiscard]] auto specular_cube() const noexcept -> const Image&;

    /// @brief The environment's irradiance: RENDERER_SH_COEFFICIENTS spherical-harmonic RGB coefficients (four floats each), the
    ///        clamped cosine's convolution applied (irradiance(n) = Σ c_k Y_k(n)).
    [[nodiscard]] auto irradiance_buffer() const noexcept -> const Buffer&;

    /// @brief The reflection probes' prefiltered cubes (RENDERER_REFLECTION_PROBE_SIZE², six layers per probe slot,
    ///        RENDERER_SPECULAR_LEVELS levels).
    [[nodiscard]] auto reflection_probe_cubes() const noexcept -> const Image&;

    /// @brief The photometric profiles' tables (IES_TABLE_VALUES floats each, by profile slot), storage, read by the shading.
    [[nodiscard]] auto ies_tables() const noexcept -> const Buffer&;

    /// @brief The light records (GpuLight by slot), storage.
    [[nodiscard]] auto light_records() const noexcept -> const Buffer&;

    /// @brief The device.
    [[nodiscard]] auto device() const noexcept -> Device&;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace gfx::renderer
