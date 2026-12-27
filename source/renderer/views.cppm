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
///
/// Virtualized geometry (render-design.md R8): meshes added by Scene::add_virtualized_mesh() are drawn as clusters a
/// VirtualGeometrySource selects for each view (gfx::renderer_assets selects them from a GeometryPageProvider's streamed pages: the
/// renderer does not depend on the asset library). The renderer culls each candidate cluster (frustum, backface cone, and two
/// phases of occlusion: last frame's hierarchical depth seen through last frame's matrices, then this frame's for those it hid),
/// draws the visible ones by vertex pulling (an instance per cluster) into the same visibility buffer, and resolves them as it
/// resolves meshes, with tangents made per triangle from its texture coordinates.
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
import :runtime_textures;

export namespace gfx::renderer
{

/// @brief Automatic exposure (render-design.md R11b): each frame a histogram of the log2 luminance of the view's color, the mean of
///        the pixels between two fractions of it metered, the EV100 it calls for adapted toward from last frame's.
struct AutomaticExposureDescription
{
    float compensation = 0.0F;        ///< Stops added to the metered picture's brightness (positive: brighter).
    float minimum_ev100 = -6.0F;      ///< The darkest scene metered, EV100 (also the histogram's range).
    float maximum_ev100 = 18.0F;      ///< The brightest, EV100.
    float low_fraction = 0.4F;        ///< Pixels darker than this fraction of them are not metered.
    float high_fraction = 0.9F;       ///< Pixels brighter than this fraction of them are not metered.
    float adaptation_to_light = 3.0F; ///< Rate per second toward a brighter scene (1 − e^(−rate × seconds) of the way each frame).
    float adaptation_to_dark = 1.0F;  ///< Rate per second toward a darker scene.
};

/// @brief Bloom (render-design.md R11b): the dual filter's levels of the view's color, mixed into it — energy kept, no threshold.
struct BloomDescription
{
    float intensity = 0.0F;                    ///< The bloom's share of each pixel, in [0, 1] (0: no bloom, no pass).
    std::uint32_t levels = DEFAULT_BLOOM_LEVELS; ///< Levels of its chains, 1 to RENDERER_MAXIMUM_BLOOM_LEVELS (more: wider).
};

/// @brief Lens effects (render-design.md R11b).
struct LensDescription
{
    float vignette = 0.0F;             ///< The corners' darkening in [0, 1) (the cos⁴ law of the angle from the axis; 0: none).
    float chromatic_aberration = 0.0F; ///< How far red and blue are moved apart at the corners, in output pixels (0: none).
    float grain = 0.0F;                ///< Film grain's relative amplitude, in [0, 1] (a new pattern each frame; 0: none).
};

/// @brief Depth of field (render-design.md R11c): a thin lens focused at a distance blurs every point by its circle of confusion.
struct DepthOfFieldDescription
{
    float f_number = 0.0F;                                 ///< The aperture's f-number (2.8: wide open; 0: no depth of field, no pass).
    float focus_distance = DEFAULT_FOCUS_DISTANCE;         ///< Meters from the camera to the plane in focus (beyond the focal length).
    float sensor_height = DEFAULT_SENSOR_HEIGHT;           ///< The sensor's height, meters: with the camera's vertical field of view,
                                                           ///< the lens's focal length (sensor_height / 2 / tan(fov / 2)).
    float maximum_radius = DEFAULT_DEPTH_OF_FIELD_RADIUS;  ///< Circles of confusion clamped to this radius, pixels (1 to
                                                           ///< RENDERER_MAXIMUM_DEPTH_OF_FIELD_RADIUS).
};

/// @brief Motion blur (render-design.md R11c): what moves smears over the shutter's time.
struct MotionBlurDescription
{
    float shutter = 0.0F;                               ///< The fraction of the frame the shutter is open, in [0, 1] (0.5: a 180°
                                                        ///< shutter; 0: no motion blur, no pass).
    float maximum_radius = DEFAULT_MOTION_BLUR_RADIUS;  ///< Half streaks clamped to this length, pixels (1 to
                                                        ///< RENDERER_MAXIMUM_MOTION_BLUR_RADIUS).
};

/// @brief Transparency (render-design.md R12a): the transparent (BLEND) surfaces in front of the opaque ones, peeled into layers (the
///        nearest at each pixel first), each resolved and shaded as the opaque surfaces are, and composited front to back.
struct TransparencyDescription
{
    std::uint32_t layers = DEFAULT_TRANSPARENCY_LAYERS; ///< Layers peeled (0 to RENDERER_MAXIMUM_TRANSPARENCY_LAYERS; 0: transparent
                                                        ///< surfaces not drawn): at each pixel the nearest so many transparent
                                                        ///< surfaces are seen, those behind them not.
};

/// @brief What the view's output encodes for (render-design.md R11b).
struct DisplayDescription
{
    OutputEncoding encoding = OutputEncoding::SRGB; ///< The output's format and transfer function.
    float paper_white = DEFAULT_PAPER_WHITE;        ///< HDR outputs: the luminance of an exposed 1, cd/m².
    float peak_luminance = DEFAULT_PEAK_LUMINANCE;  ///< HDR outputs: the display's brightest white, cd/m² (at least paper_white).
};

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
    float geometry_pixel_error = DEFAULT_GEOMETRY_PIXEL_ERROR; ///< Virtualized geometry: the error (pixels) its levels of detail may show.
    AmbientOcclusionMethod ambient_occlusion = AmbientOcclusionMethod::NONE; ///< How the ambient light is occluded.
    float ambient_occlusion_radius = DEFAULT_AMBIENT_OCCLUSION_RADIUS;       ///< Meters within which ambient occlusion looks for occluders.
    ReflectionMethod reflections = ReflectionMethod::ENVIRONMENT;            ///< Where specular reflections come from.
    ShadowSource shadows = ShadowSource::MAPS;                               ///< Where the shadowed light's shadows come from.
    AntiAliasingMethod anti_aliasing = AntiAliasingMethod::NONE;             ///< How edges are anti-aliased and the render extent brought
                                                                             ///< to the extent.
    float render_scale = 1.0F;                                               ///< Dynamic resolution, in (0, 1]: the view renders at
                                                                             ///< max(1, round(extent × render_scale)) (render_extent())
                                                                             ///< in its images' corner, its output at its extent (upscaled
                                                                             ///< by temporal anti-aliasing, else bilinearly). It may
                                                                             ///< change every frame: the images keep the view's extent,
                                                                             ///< so nothing compiles or is allocated.
    bool path_tracing = false;                                               ///< The reference path tracer draws the view (render-design.md
                                                                             ///< R10d; with a tracer): its color is the mean of a path a
                                                                             ///< pixel a frame since the camera, the scene or the sky last
                                                                             ///< changed (ViewOutputs::path_samples).
    ExposureMode exposure_mode = ExposureMode::MANUAL;                       ///< Whether exposure is metered (SHADED views).
    AutomaticExposureDescription automatic_exposure{};                       ///< How it is metered and adapted (ExposureMode::AUTOMATIC).
    Tonemapper tonemapper = Tonemapper::ACES_FITTED;                         ///< SRGB outputs: how the exposed color maps to [0, 1].
    BloomDescription bloom{};                                                ///< Bloom (SHADED views).
    LensDescription lens{};                                                  ///< Vignetting, chromatic aberration, grain (SHADED views).
    GradingLutHandle grading{};                                              ///< The scene's grading LUT the exposed color goes through
                                                                             ///< (SHADED views, once uploaded; null: none).
    DisplayDescription display{};                                            ///< What the output encodes for.
    DepthOfFieldDescription depth_of_field{};                                ///< Depth of field (SHADED views with a perspective camera).
    MotionBlurDescription motion_blur{};                                     ///< Motion blur (SHADED views).
    TransparencyDescription transparency{};                                  ///< Transparent surfaces (SHADED and TRANSPARENCY_LAYERS views).
    std::string_view debug_name = "view";      ///< Prefix of the view's passes and images.
};

/// @brief What a VirtualGeometrySource's selection for one view reads and writes, on the frame's graph.
struct VirtualGeometrySelection
{
    render_graph::GraphBuffer constants{};  ///< The frame's constants (the view's GpuView at view_word: camera, frustum, matrices).
    render_graph::GraphBuffer instances{};  ///< The instances' records (GpuInstance; RENDERER_INSTANCE_WORDS each).
    render_graph::GraphBuffer meshes{};     ///< The meshes' records (GpuMesh; virtualized ones carry their geometry and mesh).
    render_graph::GraphBuffer candidates{}; ///< Where the selected clusters go: word 0 counts them (cleared to 0 by the renderer; count
                                            ///< every cluster, also past the capacity), GpuGeometryCluster records from word
                                            ///< RENDERER_CANDIDATE_HEADER_WORDS. The selection's passes read-write it.
    std::uint32_t view_word = 0;            ///< The view's first word in constants.
    std::uint32_t instance_slots = 0;       ///< Instance slots in use (the instances to look at).
    std::uint32_t capacity = 0;             ///< Clusters the candidates hold.
    std::uint32_t view_height = 0;          ///< The view's height in pixels.
    float lod_scale = 0.0F;                 ///< An error e at distance d is small enough when e × lod_scale ≤ d (from the view's
                                            ///< projection, height and geometry_pixel_error).
    float near_distance = 0.0F;             ///< Distances below it count as it (the view's near plane).
    std::uint64_t frame = 0;                ///< The graph's frame.
    std::string_view name{};                ///< The view's name (prefix of the selection's pass names).
};

/// @brief Selects, each frame and for each view, the clusters of virtualized geometry the renderer culls and draws: every cluster of
///        each live instance of a virtualized mesh fine enough for the view at its level of detail (the cut), whether in the view's
///        frustum or not (shadows and captures draw them too). gfx::renderer_assets's GeometryPageSource selects them from a
///        GeometryPageProvider. The source's buffers holding the clusters' vertices are read by the renderer's passes through their
///        bindless indices: their uploads must be finished (or waited for by the frame's execution) when the frame runs.
class VirtualGeometrySource
{
public:
    virtual ~VirtualGeometrySource() = default;

    /// @brief Declares on @p graph the passes writing @p selection's candidates (between the renderer's clearing of them and its
    ///        culling); returns the candidates as its last pass left them (the version the renderer's culling reads).
    virtual auto declare_selection(render_graph::RenderGraph& graph,
                                   const VirtualGeometrySelection& selection) -> render_graph::GraphBuffer = 0;

    /// @brief Called once a frame after every view's passes are declared (feedback read back, for instance). Does nothing by default.
    virtual void finish_frame(render_graph::RenderGraph& graph);
};

/// @brief What a frame's views read and write to sample virtual textures (VirtualTextureSource::declare_frame()).
struct VirtualTextureFrame
{
    std::uint32_t page_table = NO_TEXTURE; ///< Storage index of the page table the frame reads (NO_TEXTURE: none this frame).
    std::uint32_t sets = NO_TEXTURE;       ///< Storage index of the UDIM set table the frame reads (RENDERER_UDIM_* layout; NO_TEXTURE:
                                           ///< none).
    bool feedback = false;                 ///< Whether the resolves append the tiles they want to the source's feedback().
};

/// @brief Streams the virtual textures materials name (VirtualTextureReference): the page table a frame samples through, in the layout
///        of the RENDERER_VIRTUAL_* constants, whose pools' bindless images it names, and the feedback the frame writes.
///        gfx::renderer_assets's TexturePageSource streams them from a VirtualTextureProvider. The page table and the pools are read
///        through their bindless indices: their writes must be finished (or waited for by the frame's execution) when the frame runs.
class VirtualTextureSource
{
public:
    virtual ~VirtualTextureSource() = default;

    /// @brief Declares on @p graph what the frame's views read and write (once a frame, before them).
    virtual auto declare_frame(render_graph::RenderGraph& graph) -> VirtualTextureFrame = 0;

    /// @brief The frame's feedback buffer as its last writer left it (the RENDERER_FEEDBACK_HEADER_WORDS layout: appended, capacity,
    ///        then two words an entry); a resolve appends to it, then hands the version it left to feedback_written(). Other writers
    ///        (a GeometryPageSource sharing the buffer) may append between resolves: ask before each.
    virtual auto feedback(render_graph::RenderGraph& graph) -> render_graph::GraphBuffer = 0;

    /// @brief The version of the frame's feedback a resolve left.
    virtual void feedback_written(render_graph::RenderGraph& graph,
                                  render_graph::GraphBuffer version) = 0;

    /// @brief Called once a frame after every view's resolve.
    virtual void finish_frame(render_graph::RenderGraph& graph) = 0;
};

/// @brief What a view's passes produced this frame, on the frame's graph. Every screen image has the view's extent; below a render scale
///        of 1, those made at the render extent (all but output and temporal) hold the frame in their corner of render_extent texels
///        and leave the rest as it was (render-design.md A13: a render scale changes no image, no plan and no allocation).
struct ViewOutputs
{
    render_graph::GraphTexture output{};             ///< Display-referred color in output_format(DisplayDescription::encoding).
    render_graph::GraphBuffer exposure{};            ///< Automatic exposure: RENDERER_EXPOSURE_WORDS floats (the exposure, its EV100, the
                                                     ///< EV100 it adapts toward, 1); invalid with a manual exposure.
    render_graph::GraphBuffer exposure_histogram{};  ///< Automatic exposure: the frame's RENDERER_EXPOSURE_BINS counts (invalid otherwise).
    render_graph::GraphTexture bloom{};              ///< The bloom's finest up level as the output read it, RENDERER_BLOOM_FORMAT, half the
                                                     ///< view's extent, valid in its corner (invalid without bloom).
    render_graph::GraphTexture color{};              ///< Linear shaded radiance (or the debug view), RENDERER_COLOR_FORMAT.
    render_graph::GraphTexture visibility{};         ///< Instance + 1 and triangle per pixel, RENDERER_VISIBILITY_FORMAT.
    render_graph::GraphTexture depth{};              ///< Reversed depth, RENDERER_DEPTH_FORMAT.
    render_graph::GraphTexture hierarchical_depth{}; ///< The farthest depth per region, every level (invalid without occlusion culling).
    render_graph::GraphTexture normal{};             ///< World shading normal and perceptual roughness after specular anti-aliasing (G-buffer).
    render_graph::GraphTexture base_color{};         ///< Base color and metallic (G-buffer).
    render_graph::GraphTexture emissive{};           ///< Emitted radiance and ambient occlusion (G-buffer).
    render_graph::GraphTexture specular{};           ///< The dielectric part's F0 and F90 (G-buffer).
    render_graph::GraphTexture material_extensions{}; ///< Extended materials' clearcoat, sheen, anisotropy and iridescence at their pixels,
                                                     ///< RENDERER_EXTENSION_FORMAT (render-design.md R12b; invalid while the scene holds no
                                                     ///< extended material).
    render_graph::GraphBuffer tiles{};               ///< Per shading model an indirect dispatch, then its tiles (RENDERER_TILE_HEADER_WORDS first).
    render_graph::GraphBuffer clusters{};            ///< The clusters' light lists (RENDERER_CLUSTER_WORDS each; the last: the directional lights).
    render_graph::GraphTexture dfg{};                ///< The DFG table the shading read (the frame's, shared by its views).
    render_graph::GraphBuffer counters{};            ///< RENDERER_COUNTER_WORDS words in RendererCounter order.
    render_graph::GraphBuffer visibility_bits{};     ///< One bit per instance slot: visible at the end of the frame (occlusion culling only).
    render_graph::GraphTexture sky_view{};           ///< The sky-view table around its camera (physical skies; else invalid).
    render_graph::GraphTexture aerial_perspective{}; ///< The aerial perspective volume of its view (physical skies with it; else invalid).
    render_graph::GraphBuffer geometry_candidates{}; ///< Virtualized geometry: the selection's clusters (VirtualGeometrySelection's
                                                     ///< layout; invalid when nothing selected clusters).
    render_graph::GraphBuffer geometry_lists{};      ///< Virtualized geometry: the indirect draws (RENDERER_GEOMETRY_LIST_HEADER_WORDS),
                                                     ///< then the clusters each list drew (candidate indices; a list's capacity each).
    render_graph::GraphTexture ambient_occlusion{};  ///< Ambient occlusion (screen-space or ray-traced) as the shading read it, R32_SFLOAT
                                                     ///< (invalid: none).
    render_graph::GraphTexture ambient_occlusion_horizons{}; ///< Its horizons' pass (screen space) or its rays (ray traced) before the
                                                     ///< blur, R32_SFLOAT (invalid: none).
    render_graph::GraphTexture reflections{};        ///< Screen-space or ray-traced reflections: radiance and confidence,
                                                     ///< RENDERER_COLOR_FORMAT (invalid: none).
    render_graph::GraphTexture nearest_depth{};      ///< The nearest depth per region the reflections traced, every level (invalid: none).
    render_graph::GraphTexture traced_shadows{};     ///< Ray-traced shadows of the shadowed light as the shading read them, R32_SFLOAT
                                                     ///< (1 unblocked; invalid: the maps or no shadowed light).
    render_graph::GraphTexture traced_shadow_rays{}; ///< The shadow rays before the blur, R32_SFLOAT (invalid: none or no blur).
    render_graph::GraphTexture probe_irradiance{};   ///< The probe volumes' irradiance atlas as the frame's update left it (invalid: no volumes).
    render_graph::GraphTexture probe_distance{};     ///< Their distance atlas (mean distance, mean squared distance).
    render_graph::GraphTexture path_accumulation{};  ///< The path tracer's sums (radiance, samples), R32G32B32A32_SFLOAT (invalid: no path tracing).
    std::uint32_t path_samples = 0;                  ///< Paths a pixel the color averages (0: no path tracing).
    render_graph::GraphTexture motion{};             ///< Motion vectors (render pixels: this frame's unjittered place minus last frame's),
                                                     ///< RENDERER_MOTION_FORMAT, the render extent: the opaque surfaces', or the first
                                                     ///< transparency layer's where its coverage reaches RENDERER_TRANSPARENCY_MOTION_COVERAGE
                                                     ///< (what temporal anti-aliasing and motion blur read).
    render_graph::GraphTexture temporal{};           ///< Temporal anti-aliasing's output (the view's extent), RENDERER_TEMPORAL_FORMAT
                                                     ///< (invalid without it).
    Extent render_extent{};                          ///< The extent the view rendered at (the G-buffer's, the color's).
    render_graph::GraphTexture circles_of_confusion{}; ///< Depth of field: each shown pixel's signed circle of confusion (pixels; negative in
                                                     ///< front of the focus) and linear distance (meters), RENDERER_CIRCLE_OF_CONFUSION_FORMAT,
                                                     ///< valid in the shown corner (invalid without depth of field).
    render_graph::GraphTexture depth_of_field{};     ///< Depth of field's color, RENDERER_TEMPORAL_FORMAT, the shown corner (invalid: none).
    render_graph::GraphTexture motion_blur{};        ///< Motion blur's color, RENDERER_TEMPORAL_FORMAT, the shown corner (invalid: none).
    render_graph::GraphTexture opaque_color{};       ///< The opaque surfaces' shaded color before transparency (invalid: no layer drawn;
                                                     ///< color is then the same).
    render_graph::GraphTexture transmission_levels{}; ///< The opaque picture's levels transmissive surfaces see through (render-design.md
                                                     ///< R12b2; invalid while the scene holds no transmissive material or no layer is drawn).
    render_graph::GraphTexture reactive{};           ///< The transparent surfaces' total opacity per pixel (1 − Π (1 − coverage)),
                                                     ///< RENDERER_COVERAGE_FORMAT (invalid: no layer).
    render_graph::GraphTexture transparency_layers{}; ///< The layers covering each pixel, RENDERER_LAYER_COUNT_FORMAT (invalid: no layer).
    std::array<render_graph::GraphTexture, RENDERER_MAXIMUM_TRANSPARENCY_LAYERS> layer_visibility{}; ///< Each layer's visibility buffer
                                                     ///< (as `visibility`; invalid past the view's layers).
    std::array<render_graph::GraphTexture, RENDERER_MAXIMUM_TRANSPARENCY_LAYERS> layer_depth{};     ///< Each layer's depth.
    std::array<render_graph::GraphTexture, RENDERER_MAXIMUM_TRANSPARENCY_LAYERS> layer_color{};     ///< Each layer's shaded color (as
                                                     ///< `color`; where its coverage is 0, undefined).
    std::array<render_graph::GraphTexture, RENDERER_MAXIMUM_TRANSPARENCY_LAYERS> layer_coverage{};  ///< Each layer's coverage (the
                                                     ///< material's opacity; 0 where the layer has no surface), RENDERER_COVERAGE_FORMAT.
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
    std::uint32_t geometry_candidates = 0;       ///< Clusters of virtualized geometry the selection chose (also past the capacity).
    std::uint32_t geometry_frustum_culled = 0;   ///< Of them, outside the view volume.
    std::uint32_t geometry_backface_culled = 0;  ///< Of them, facing wholly away.
    std::uint32_t geometry_occlusion_culled = 0; ///< Of them, hidden behind the hierarchical depth.
    std::uint32_t geometry_first_phase = 0;      ///< Clusters the first phase drew.
    std::uint32_t geometry_second_phase = 0;     ///< Clusters the second phase drew.
    std::uint32_t geometry_triangles = 0;        ///< Triangles of the clusters drawn.
    std::uint32_t geometry_software = 0;         ///< Of the clusters drawn, those the software rasterizer drew.
    std::uint32_t transparent_draws = 0;         ///< Transparent instances the transparency's layers drew (render-design.md R12a).
};

/// @brief The radical inverse of @p index in base @p base (the Halton sequence's @p index-th element, in [0, 1)).
[[nodiscard]] constexpr auto halton(std::uint32_t index,
                                    std::uint32_t base) noexcept -> double
{
    double result = 0.0;
    double fraction = 1.0;
    while (index > 0)
    {
        fraction /= base;
        result += fraction * (index % base);
        index /= base;
    }
    return result;
}

/// @brief The jitter phases a view at render scale @p render_scale cycles through: RENDERER_JITTER_PHASES / scale², rounded, at most
///        RENDERER_MAXIMUM_JITTER_PHASES.
[[nodiscard]] constexpr auto jitter_phases(float render_scale) noexcept -> std::uint32_t
{
    const double phases = static_cast<double>(RENDERER_JITTER_PHASES) / (static_cast<double>(render_scale) * render_scale);
    return phases >= RENDERER_MAXIMUM_JITTER_PHASES ? RENDERER_MAXIMUM_JITTER_PHASES : std::max<std::uint32_t>(static_cast<std::uint32_t>(phases + 0.5), 1);
}

/// @brief Frame @p frame's jitter (render pixels, each in (−0.5, 0.5)) of a temporally anti-aliased view at render scale
///        @p render_scale: Halton (2, 3) from index 1, cycling through jitter_phases() phases. Its pixel centers sample the unjittered
///        place (pixel + 0.5) − jitter.
[[nodiscard]] constexpr auto temporal_jitter(std::uint64_t frame,
                                             float render_scale) noexcept -> std::array<float, 2>
{
    const auto index = static_cast<std::uint32_t>(frame % jitter_phases(render_scale)) + 1;
    return {static_cast<float>(halton(index, 2) - 0.5), static_cast<float>(halton(index, 3) - 0.5)};
}

/// @brief The extent a view of extent @p extent renders at with render scale @p render_scale: each side rounded, at least 1.
[[nodiscard]] constexpr auto render_extent(Extent extent,
                                           float render_scale) noexcept -> Extent
{
    const auto scaled = [render_scale](std::uint32_t side)
    { return std::max<std::uint32_t>(static_cast<std::uint32_t>(static_cast<double>(side) * render_scale + 0.5), 1); };
    return {.width = scaled(extent.width), .height = scaled(extent.height), .depth = 1};
}

/// @brief The format of a view's output for @p encoding.
[[nodiscard]] constexpr auto
output_format(OutputEncoding encoding) noexcept -> Format
{
    return encoding == OutputEncoding::HDR10 ? RENDERER_HDR10_FORMAT : encoding == OutputEncoding::SCRGB ? RENDERER_SCRGB_FORMAT : RENDERER_OUTPUT_FORMAT;
}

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
    std::uint32_t maximum_geometry_candidates = DEFAULT_MAXIMUM_GEOMETRY_CANDIDATES; ///< Clusters of virtualized geometry a view's selection holds.
    std::uint32_t cluster_triangles = DEFAULT_CLUSTER_TRIANGLES;     ///< Triangles of a cluster of virtualized geometry at most (up to
                                                                     ///< RENDERER_MAXIMUM_CLUSTER_TRIANGLES; the geometry's cooking).
    bool geometry_mesh_shading = true;                               ///< Mesh shaders draw the clusters of virtualized geometry when the
                                                                     ///< device enabled DeviceFeature::MESH_SHADER (else vertex pulling).
    std::uint32_t software_rasterization_pixels = DEFAULT_SOFTWARE_RASTERIZATION_PIXELS; ///< Clusters of solid materials whose box spans
                                                                     ///< at most this many pixels on a user view are rasterized in
                                                                     ///< software (with 64-bit atomics when the device enabled
                                                                     ///< DeviceFeature::SHADER_INTEGER64_ATOMICS and
                                                                     ///< wide_software_rasterization); 0: never.
    bool wide_software_rasterization = true;                         ///< The software rasterizer uses 64-bit atomics when the device
                                                                     ///< enabled them (one pass; else two with 32-bit atomics).
    std::uint32_t maximum_runtime_textures = DEFAULT_MAXIMUM_RUNTIME_TEXTURES; ///< Runtime virtual textures at once (below
                                                                     ///< RENDERER_MAXIMUM_VIRTUAL_TEXTURES; 0: none).
    std::uint32_t runtime_texture_entries = DEFAULT_RUNTIME_TEXTURE_ENTRIES; ///< Entries of their page table (a tile of a level each).
    std::uint32_t runtime_feedback_capacity = DEFAULT_RUNTIME_FEEDBACK_CAPACITY; ///< Feedback entries of theirs a frame holds.
    TraceMethod tracing = TraceMethod::NONE;                         ///< How rays are traced (render-design.md R10): the scene keeps what
                                                                     ///< the software tracer reads (SceneDescription::trace_hierarchies);
                                                                     ///< HARDWARE needs DeviceFeature::RAY_QUERY enabled.
    std::uint64_t trace_build_scratch_bytes = DEFAULT_TRACE_BUILD_SCRATCH_BYTES; ///< The hardware tracer's bottom-level builds' scratch
                                                                     ///< a frame (a larger mesh is built alone).
    std::uint32_t probe_rays = DEFAULT_PROBE_RAYS;                   ///< Rays a probe of a probe volume traces a frame (1 to
                                                                     ///< RENDERER_MAXIMUM_PROBE_RAYS).
    std::string_view debug_name = "renderer";                        ///< Prefix of its objects' names.
};

/// @brief What the renderer's tracer reads in a declared frame (Renderer::trace_inputs()), for passes tracing rays through
///        gfx/renderer/tracing.glsl: its TraceSources are these buffers' bindless storage indices (and the top level's index).
struct TraceInputs
{
    TraceMethod method = TraceMethod::NONE;     ///< The tracer (SOFTWARE or HARDWARE; NONE: no rays this frame).
    render_graph::GraphBuffer scene{};          ///< The trace scene (software): header, the instances' hierarchy, order, records.
    render_graph::GraphBuffer pool{};           ///< The meshes' hierarchies (software).
    render_graph::GraphBuffer vertices{};       ///< The scene's vertex pool.
    render_graph::GraphBuffer indices{};        ///< The scene's index pool.
    render_graph::GraphBuffer instances{};      ///< The scene's instance records (a hit's instance).
    render_graph::GraphAccelerationStructure structure{}; ///< The frame's top-level acceleration structure (hardware): read it in
                                                ///< ACCELERATION_STRUCTURE_READ.
    AccelerationStructureIndex structure_index{}; ///< Its bindless index (TraceSources::structure).
    std::uint32_t instance_count = 0;           ///< Instances traced this frame.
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
    bool geometry_mesh_shading = false;     ///< Mesh shaders draw the clusters of virtualized geometry (else vertex pulling).
    bool wide_software_rasterization = false; ///< The software rasterizer uses 64-bit atomics (one pass; else two with 32-bit ones).
    TraceMethod tracing = TraceMethod::NONE; ///< The tracer the renderer uses (TraceMethod::AUTOMATIC resolved).
    std::uint32_t traced_instances = 0;     ///< Instances the frame's rays meet.
    bool trace_scene_built = false;         ///< The instances' hierarchy was built again this frame (something traced changed).
    std::uint32_t bottom_levels_built = 0;  ///< Meshes' acceleration structures built this frame (hardware).
    std::uint32_t bottom_levels_waiting = 0;///< Traced meshes whose acceleration structures wait for a later frame's scratch (hardware).
    bool top_level_built = false;           ///< The frame's top-level acceleration structure was built (hardware: what is traced changed
                                            ///< since this copy was last built).
    std::uint32_t probes_updated = 0;       ///< Probes of the probe volumes the frame traced and updated (0: none, or no tracer).
    bool probe_atlases_cleared = false;     ///< The frame cleared the probe atlases (their first frame).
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

    /// @brief Sets what selects the clusters of virtualized meshes (nullptr: they are not drawn). The source must outlive the frames
    ///        declared with it.
    void set_virtual_geometry_source(VirtualGeometrySource* source) noexcept;

    /// @brief The source streaming the virtual textures materials name (nullptr: virtual textures sample as 0). It must outlive the
    ///        renderer or be replaced first.
    void set_virtual_texture_source(VirtualTextureSource* source) noexcept;

    /// @brief Adds a runtime virtual texture (gfx.renderer:runtime_textures): its tiles are rendered by its producer when views
    ///        sample them, during the frames' declare(). Refused, every problem at once, past the description's limits or
    ///        RendererDescription::maximum_runtime_textures / runtime_texture_entries.
    auto add_runtime_texture(const RuntimeTextureDescription& description) -> RuntimeTextureHandle;

    /// @brief Removes a runtime virtual texture (its pool goes once the GPU is done with it; materials naming it read 0).
    void remove_runtime_texture(RuntimeTextureHandle texture);

    /// @brief Renders again, in the next frames, the resident tiles reading the region from @p minimum to @p maximum (texture
    ///        coordinates; a repeating texture's region may cross its edges) whose content changed; the others keep their texels.
    void invalidate_runtime_texture(RuntimeTextureHandle texture,
                                    Vector2 minimum,
                                    Vector2 maximum);

    /// @brief What a runtime virtual texture holds and did.
    [[nodiscard]] auto runtime_texture_statistics(RuntimeTextureHandle texture) const -> RuntimeTextureStatistics;

    /// @brief A material slot reading @p texture at @p coordinates transformed by @p transform (the runtime textures' sampler).
    [[nodiscard]] auto runtime_material_texture(RuntimeTextureHandle texture,
                                                const TextureTransform& transform = {},
                                                TextureCoordinates coordinates = TextureCoordinates::MESH) const -> MaterialTexture;

    /// @brief The runtime virtual textures' page table as the next frame's copy holds it (empty before the first texture).
    [[nodiscard]] auto runtime_texture_page_table() const noexcept -> std::span<const std::uint32_t>;

    /// @brief Declares the frame on @p graph (between its begin_frame and execute): the scene's uploads, then every view's passes.
    ///        The scene must not change between this call and the graph's execution.
    void declare(render_graph::RenderGraph& graph);

    /// @brief The time since the last frame (automatic exposure adapts over it), from the next declared frame (DEFAULT_FRAME_SECONDS
    ///        until set). @throws InvalidUsageError for a negative or non-finite time.
    void set_frame_time(float seconds);

    /// @brief What @p view's passes produced in the last declared frame.
    [[nodiscard]] auto outputs(ViewHandle view) const -> const ViewOutputs&;

    /// @brief What the tracer reads in the last declared frame (TraceInputs::method NONE when the renderer traces no rays).
    [[nodiscard]] auto trace_inputs() const noexcept -> const TraceInputs&;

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
