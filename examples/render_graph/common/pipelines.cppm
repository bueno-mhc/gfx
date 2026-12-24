/// @file pipelines.cppm
/// @brief The seven pipelines of the render graph examples, each declared as passes of a gfx::render_graph::RenderGraph:
///        pixel-art 3D, toon, cinematic (bloom, depth of field, motion blur), retro (CRT, chromatic aberration, vignette,
///        grain), heat haze with dissolving objects, particles simulated on the asynchronous compute queue, and four views
///        of one scene. Each ends in an output texture the caller reads back or presents.
export module render_graph_examples.pipelines;

import std;
import gfx;
import gfx.render_graph;
import render_graph_examples.scene;

export namespace render_graph_examples
{

/// @brief The examples' pipelines.
enum class Pipeline : std::uint8_t
{
    PIXEL_ART,  ///< Quarter resolution, quantized colors with an ordered dither, outlines, nearest upscale.
    TOON,       ///< Cel shading (light bands, hard highlight, rim) inked along depth and normal edges.
    CINEMATIC,  ///< Depth of field, motion blur, bloom (a mip chain down and up), ACES tonemapping.
    RETRO,      ///< Half resolution shown on a CRT: curvature, chromatic aberration, scanlines, grille, vignette, grain.
    HEAT_HAZE,  ///< Objects dissolving with glowing edges; hot air over the glowing sphere distorting what is behind it.
    PARTICLES,  ///< A particle fountain simulated on the asynchronous compute queue, drawn into the scene, bloomed.
    MULTI_VIEW, ///< Four views of the scene (orbit, top, side, chase), each its own passes, into the four quarters.
};

/// @brief Every pipeline, in order.
inline constexpr std::array PIPELINES{Pipeline::PIXEL_ART, Pipeline::TOON,      Pipeline::CINEMATIC, Pipeline::RETRO,
                                      Pipeline::HEAT_HAZE, Pipeline::PARTICLES, Pipeline::MULTI_VIEW};

/// @brief The pipeline's name on command lines and in file names (pixel_art, toon, ...).
[[nodiscard]] auto pipeline_name(Pipeline pipeline) noexcept -> std::string_view;

/// @brief The pipeline's title (window title, reports).
[[nodiscard]] auto pipeline_title(Pipeline pipeline) noexcept -> std::string_view;

/// @brief The pipeline named @p name.
[[nodiscard]] auto find_pipeline(std::string_view name) noexcept -> std::optional<Pipeline>;

/// @brief The format of the pipelines' output (sRGB-encoded colors in UNORM texels).
inline constexpr gfx::Format OUTPUT_FORMAT = gfx::Format::R8G8B8A8_UNORM;

/// @brief Particles of the fountain.
inline constexpr std::uint32_t PARTICLE_COUNT = 4096;

/// @brief The pipelines' shaders, pipeline objects, sampler and scene geometry, and the declaration of their passes.
class ExamplePipelines
{
public:
    /// @brief Makes the shaders and pipelines on @p device.
    explicit ExamplePipelines(gfx::Device& device);
    ~ExamplePipelines();
    ExamplePipelines(const ExamplePipelines&) = delete;
    auto operator=(const ExamplePipelines&) -> ExamplePipelines& = delete;

    /// @brief Declares the passes of @p pipeline for frame @p frame into @p graph (after RenderGraph::begin_frame() and with
    ///        the output's size as the graph's reference extent).
    /// @return The output texture (OUTPUT_FORMAT, the reference extent), written last by a compute pass.
    auto declare(gfx::render_graph::RenderGraph& graph,
                 Pipeline pipeline,
                 std::uint64_t frame) -> gfx::render_graph::GraphTexture;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace render_graph_examples
