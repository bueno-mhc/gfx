/// @file views.cpp
/// @brief The Renderer: pipelines and the GPU scene's buffers, views, and the passes a frame declares on the render graph: uploads,
///        culling into four draw lists, the visibility buffer, the lights' clusters, the resolve into the G-buffer classifying tiles,
///        one shading dispatch per shading model, the output, the counters; the sky's tables, environment and probe captures.
module;

#include <stddef.h> // offsetof (macros are not exported by modules)

module gfx.renderer;

import std;
import gfx.core.math;
import gfx.core.types;
import gfx.camera.interface;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.render_graph;
import gfx.renderer.enums;
import gfx.renderer.errors;
import gfx.renderer.handles;
import gfx.renderer.shaders;

namespace gfx::renderer
{

using namespace gfx::render_graph;

namespace
{

// Push constants of each shader (shaders/renderer_*.comp, .vert).
struct ScatterPush
{
    std::uint32_t upload{0};
    std::uint32_t upload_word{0};
    std::uint32_t destination{0};
    std::uint32_t record_words{0};
    std::uint32_t count{0};
};

struct PreparePush
{
    std::uint32_t counters{0};
    std::uint32_t bits{0};
    std::uint32_t bit_words{0};
    std::uint32_t tiles{0};
};

struct CullPush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t instances{0};
    std::uint32_t meshes{0};
    std::uint32_t draws{0};
    std::uint32_t counters{0};
    std::uint32_t previous_bits{0};
    std::uint32_t current_bits{0};
    std::uint32_t depth{0};
    std::uint32_t mode{0};
    std::uint32_t materials{0};
    std::uint32_t list_capacity{0};
};

struct LightsPush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t lights{0};
    std::uint32_t clusters{0};
    std::uint32_t counters{0};
};

struct DfgPush
{
    std::uint32_t table{0};
};

struct ShadePush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t materials{0};
    std::uint32_t lights{0};
    std::uint32_t clusters{0};
    std::uint32_t tiles{0};
    std::uint32_t visibility{0};
    std::uint32_t depth{0};
    std::uint32_t normal{0};
    std::uint32_t base_color{0};
    std::uint32_t emissive{0};
    std::uint32_t specular{0};
    std::uint32_t dfg{0};
    std::uint32_t color{0};
    std::uint32_t tile_count{0};
    std::uint32_t transmittance{0};
    std::uint32_t sky_view{0};
    std::uint32_t aerial_perspective{0};
    std::uint32_t irradiance{0};
    std::uint32_t environment{0};
    std::uint32_t probes{0};
    std::uint32_t shadow_map{0};
    std::uint32_t virtual_pages{0};
    std::uint32_t candidates{0};
    std::uint32_t ambient_occlusion{NO_TEXTURE};
    std::uint32_t reflections{NO_TEXTURE};
    std::uint32_t shadow_rays{NO_TEXTURE};
    std::uint32_t probe_irradiance{NO_TEXTURE};
    std::uint32_t probe_distance{NO_TEXTURE};
    std::uint32_t extension{NO_TEXTURE};           // the material extensions (sampled unsigned; render-design.md R12b)
    std::uint32_t transmission{NO_TEXTURE};        // a layer's transmission and thickness (render-design.md R12b2)
    std::uint32_t transmission_levels{NO_TEXTURE}; // the opaque picture's levels seen through transmissive surfaces
};
static_assert(sizeof(ShadePush) <= 128, "push constants are at most 128 bytes");

// renderer_probes.glsl's push constants (render-design.md R10d).
struct ProbePush
{
    std::uint32_t constants{0};
    std::uint32_t volume_word{0};
    std::uint32_t volume_count{0};
    std::uint32_t probe_count{0};
    std::uint32_t rays{0};
    std::uint32_t ray_buffer{0};
    std::uint32_t mode{0};
    std::uint32_t scene{0};
    std::uint32_t pool{0};
    std::uint32_t vertices{0};
    std::uint32_t indices{0};
    std::uint32_t structure{0};
    std::uint32_t instances{0};
    std::uint32_t materials{0};
    std::uint32_t meshes{0};
    std::uint32_t lights{0};
    std::uint32_t ies_tables{0};
    std::uint32_t irradiance{0};
    std::uint32_t distance{0};
    std::uint32_t linear_sampler{0};
    std::uint32_t environment{NO_TEXTURE};
    std::uint32_t transmittance{0};
    std::uint32_t light_count{0};
    std::uint32_t atmosphere_word{NO_TEXTURE};
    std::uint32_t first_probe{0};
    std::uint32_t sky_irradiance{NO_TEXTURE};
    float origin_height{0.0F};
};
static_assert(sizeof(ProbePush) <= 128, "push constants are at most 128 bytes");

// renderer_probes.glsl's modes.
constexpr std::uint32_t PROBE_RAYS_MODE = 0;
constexpr std::uint32_t PROBE_UPDATE_MODE = 1;
constexpr std::uint32_t PROBE_CLEAR_MODE = 2;
constexpr std::uint32_t PROBE_WORKGROUP = 64;
constexpr std::uint32_t MAXIMUM_WORKGROUPS = 65535; // a dispatch's workgroups along x everywhere (Intel's limit)

// renderer_path.glsl's push constants.
struct PathPush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t previous{0};
    std::uint32_t accumulation{0};
    std::uint32_t color{0};
    std::uint32_t sample_index{0};
    std::uint32_t scene{0};
    std::uint32_t pool{0};
    std::uint32_t vertices{0};
    std::uint32_t indices{0};
    std::uint32_t structure{0};
    std::uint32_t instances{0};
    std::uint32_t materials{0};
    std::uint32_t meshes{0};
    std::uint32_t lights{0};
    std::uint32_t light_count{0};
    std::uint32_t ies_tables{0};
    std::uint32_t dfg{0};
    std::uint32_t environment{NO_TEXTURE};
    std::uint32_t atmosphere_word{NO_TEXTURE};
    std::uint32_t transmittance{0};
    float origin_height{0.0F};
};
static_assert(sizeof(PathPush) <= 128, "push constants are at most 128 bytes");

// renderer_traced.glsl's push constants.
struct TracedPush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t depth{0};
    std::uint32_t normal{0};
    std::uint32_t target{0};
    std::uint32_t mode{0};
    std::uint32_t scene{0};
    std::uint32_t pool{0};
    std::uint32_t vertices{0};
    std::uint32_t indices{0};
    std::uint32_t structure{0};
    std::uint32_t instances{0};
    std::uint32_t materials{0};
    std::uint32_t meshes{0};
    std::uint32_t lights{0};
    std::uint32_t ies_tables{0};
    std::uint32_t dfg{0};
    std::uint32_t irradiance{NO_TEXTURE};
    std::uint32_t transmittance{0};
    std::uint32_t shadow_word{0};
    std::uint32_t atmosphere_word{0};
};
static_assert(sizeof(TracedPush) <= 128, "push constants are at most 128 bytes");

// renderer_traced.glsl's modes.
constexpr std::uint32_t TRACED_SHADOW_MODE = 0;
constexpr std::uint32_t TRACED_OCCLUSION_MODE = 1;
constexpr std::uint32_t TRACED_REFLECTION_MODE = 2;

struct AmbientOcclusionPush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t depth{0};
    std::uint32_t normal{0};
    std::uint32_t source{0};
    std::uint32_t target{0};
    std::uint32_t mode{0};
};

struct ReflectionPush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t depth{0};
    std::uint32_t normal{0};
    std::uint32_t nearest{0};
    std::uint32_t levels{0};
    std::uint32_t history{0};
    std::uint32_t history_valid{0};
    std::uint32_t sampler_index{0};
    std::uint32_t target{0};
    std::uint32_t history_width{0};  // last frame's render extent: the part of `history` it wrote
    std::uint32_t history_height{0};
};

struct VirtualMarkPush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t depth{0};
    std::uint32_t normal{0};
    std::uint32_t pages{0};
    std::uint32_t shadow_word{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
};

/// The page table pass's modes (renderer_virtual_pages.comp).
enum class VirtualPagesMode : std::uint32_t
{
    BEGIN,
    INVALIDATE,
    UPDATE,
    ALLOCATE,
    FINISH,
};

struct VirtualPagesPush
{
    std::uint32_t constants{0};
    std::uint32_t pages{0};
    std::uint32_t state{0};
    std::uint32_t shadow_word{0};
    std::uint32_t mode{0};
};

struct VirtualCullPush
{
    std::uint32_t constants{0};
    std::uint32_t instances{0};
    std::uint32_t meshes{0};
    std::uint32_t materials{0};
    std::uint32_t state{0};
    std::uint32_t draws{0};
    std::uint32_t descriptions{0};
    std::uint32_t shadow_word{0};
    std::uint32_t instance_slots{0};
};

struct VirtualShadowPush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t instances{0};
    std::uint32_t vertices{0};
    std::uint32_t materials{0};
    std::uint32_t pages{0};
    std::uint32_t descriptions{0};
    std::uint32_t shadow_word{0};
};

/// renderer_virtual_geometry.vert's push constants (the masked lists' fragment shader shares the first five words).
struct VirtualGeometryShadowPush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t instances{0};
    std::uint32_t candidates{0};
    std::uint32_t materials{0};
    std::uint32_t pages{0};
    std::uint32_t descriptions{0};
    std::uint32_t shadow_word{0};
};
static_assert(offsetof(VirtualGeometryShadowPush, materials) == offsetof(VirtualShadowPush, materials), "the masked fragment shader reads the materials there");

/// renderer_virtual_geometry_cull.comp's push constants.
struct VirtualGeometryCullPush
{
    std::uint32_t constants{0};
    std::uint32_t instances{0};
    std::uint32_t candidates{0};
    std::uint32_t materials{0};
    std::uint32_t state{0};
    std::uint32_t draws{0};
    std::uint32_t descriptions{0};
    std::uint32_t arguments{0};
    std::uint32_t shadow_word{0};
    std::uint32_t mode{0};
    std::uint32_t capacity{0};
};

struct VirtualClearPush
{
    std::uint32_t pages{0};
    std::uint32_t state{0};
};

/// The atmosphere pass's modes (renderer_atmosphere.comp).
enum class AtmosphereMode : std::uint32_t
{
    TRANSMITTANCE,
    MULTIPLE_SCATTERING,
    SKY_VIEW,
    AERIAL_PERSPECTIVE,
    ENVIRONMENT,
};

struct AtmospherePush
{
    std::uint32_t mode{0};
    std::uint32_t constants{0};
    std::uint32_t atmosphere_word{0};
    std::uint32_t view_word{0};
    std::uint32_t transmittance{0};
    std::uint32_t multiple_scattering{0};
    std::uint32_t destination{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
};

/// The environment pass's modes (renderer_environment.comp).
enum class EnvironmentMode : std::uint32_t
{
    DOWNSAMPLE,
    PREFILTER,
    STORE,
};

struct EnvironmentPush
{
    std::uint32_t mode{0};
    std::uint32_t source{0};
    std::uint32_t destination{0};
    std::uint32_t first_layer{0};
    std::uint32_t source_size{0};
    std::uint32_t source_levels{0};
    std::uint32_t size{0};
    std::uint32_t level{0};
    std::uint32_t roughness_levels{0};
    std::uint32_t face{0};
};

struct IrradiancePush
{
    std::uint32_t source{0};
    std::uint32_t size{0};
    std::uint32_t destination{0};
};

/// The views a reflection probe's capture renders (one per cube face), after the application's view slots.
constexpr std::uint32_t CAPTURE_FACES = 6;

/// Each cube face's camera: its forward axis and its up axis (Vulkan's faces +X, −X, +Y, −Y, +Z, −Z; a camera's image is the
/// mirror of the face left to right, undone when it is stored).
constexpr std::array<std::pair<Vector3, Vector3>, CAPTURE_FACES> FACE_AXES{
    std::pair{Vector3{.x = 1.0F}, Vector3{.y = 1.0F}},  std::pair{Vector3{.x = -1.0F}, Vector3{.y = 1.0F}},
    std::pair{Vector3{.y = 1.0F}, Vector3{.z = -1.0F}}, std::pair{Vector3{.y = -1.0F}, Vector3{.z = 1.0F}},
    std::pair{Vector3{.z = 1.0F}, Vector3{.y = 1.0F}},  std::pair{Vector3{.z = -1.0F}, Vector3{.y = 1.0F}},
};

/// Where a capture view sees nothing (meters).
constexpr float CAPTURE_FAR_PLANE = 10000.0F;
constexpr float CAPTURE_NEAR_PLANE = 0.05F;

/// Whether @p a and @p b describe the same atmosphere (the tables' parameters: everything before the sun).
[[nodiscard]] auto
same_atmosphere(const GpuAtmosphere& a,
                const GpuAtmosphere& b) noexcept -> bool
{
    return std::memcmp(&a, &b, offsetof(GpuAtmosphere, sun_light)) == 0;
}

/// The camera orientation looking at cube face @p face.
[[nodiscard]] auto
face_orientation(std::uint32_t face) noexcept -> Quaternion
{
    const auto [forward, up] = FACE_AXES[face];
    return Quaternion::from_rotation_matrix(Matrix3{.columns = {cross(forward, up), up, -forward}});
}

struct DepthPyramidPush
{
    std::uint32_t source{0};
    std::uint32_t destination{0};
    std::uint32_t source_width{0};
    std::uint32_t source_height{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t mode{0};
};

struct VisibilityPush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t instances{0};
    std::uint32_t vertices{0};
    std::uint32_t materials{0};
};

/// The visibility pass's clusters of virtualized geometry (materials where the masked fragment shader reads them).
struct GeometryVisibilityPush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t instances{0};
    std::uint32_t candidates{0};
    std::uint32_t materials{0};
    std::uint32_t lists{0};
};
static_assert(offsetof(GeometryVisibilityPush, materials) == offsetof(VisibilityPush, materials), "the masked fragment shader reads the materials there");

/// The culling of the clusters of virtualized geometry (renderer_geometry_cull.comp).
struct GeometryCullPush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t instances{0};
    std::uint32_t materials{0};
    std::uint32_t candidates{0};
    std::uint32_t lists{0};
    std::uint32_t retry{0};
    std::uint32_t arguments{0};
    std::uint32_t counters{0};
    std::uint32_t depth{0};
    std::uint32_t mode{0};
    std::uint32_t capacity{0};
    std::uint32_t cluster_triangles{0};
    std::uint32_t flags{0};
    std::uint32_t software_pixels{0};
};

/// renderer_geometry.mesh's push constants (GeometryVisibilityPush, then the phase's list).
struct GeometryMeshPush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t instances{0};
    std::uint32_t candidates{0};
    std::uint32_t materials{0};
    std::uint32_t lists{0};
    std::uint32_t list{0};
};
static_assert(offsetof(GeometryMeshPush, materials) == offsetof(VisibilityPush, materials), "the masked fragment shader reads the materials there");

/// renderer_geometry_raster.glsl's push constants.
struct GeometryRasterPush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t instances{0};
    std::uint32_t candidates{0};
    std::uint32_t materials{0};
    std::uint32_t lists{0};
    std::uint32_t raster{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t mode{0};
    std::uint32_t capacity{0};
    std::uint32_t marks{0};
    std::uint32_t tiles{0};
    std::uint32_t tiles_across{0};
};

/// renderer_geometry_merge.vert/.frag's push constants.
struct GeometryMergePush
{
    std::uint32_t raster{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t marks{0};
    std::uint32_t tiles{0};
    std::uint32_t tiles_across{0};
};

/// The software rasterizer's tiles (pixels a side).
constexpr std::uint32_t SOFTWARE_TILE_SIZE = 8;

/// GeometryCullPush::mode and flags.
constexpr std::uint32_t GEOMETRY_CULL_CLEAR = 0;
constexpr std::uint32_t GEOMETRY_CULL_ARGUMENTS = 1;
constexpr std::uint32_t GEOMETRY_CULL_FIRST = 2;
constexpr std::uint32_t GEOMETRY_CULL_SECOND = 3;
constexpr std::uint32_t GEOMETRY_TEST_DEPTH = 1;
constexpr std::uint32_t GEOMETRY_FRUSTUM = 2;
constexpr std::uint32_t GEOMETRY_BACKFACE = 4;
constexpr std::uint32_t GEOMETRY_OCCLUSION = 8;
constexpr std::uint32_t GEOMETRY_SHARED = 16; // the candidates are the first view's (shadows): neither cleared nor their phases written
constexpr std::uint32_t GEOMETRY_SOFTWARE = 32; // small clusters of solid materials to the software rasterizer

struct ResolvePush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t instances{0};
    std::uint32_t meshes{0};
    std::uint32_t materials{0};
    std::uint32_t vertices{0};
    std::uint32_t indices{0};
    std::uint32_t visibility{0};
    std::uint32_t color{0};
    std::uint32_t normal{0};
    std::uint32_t base_color{0};
    std::uint32_t previous_bits{0};
    std::uint32_t depth_pyramid{0};
    std::uint32_t has_depth_pyramid{0};
    std::uint32_t emissive{0};
    std::uint32_t specular{0};
    std::uint32_t tiles{0};
    std::uint32_t counters{0};
    std::uint32_t tile_count{0};
    std::uint32_t candidates{0};
    std::uint32_t feedback{NO_TEXTURE};
    std::uint32_t runtime_feedback{NO_TEXTURE};
    std::uint32_t motion{0};
    std::uint32_t coverage{NO_TEXTURE};
    std::uint32_t extension{NO_TEXTURE}; // the material extensions (render-design.md R12b; NO_TEXTURE: none)
    std::uint32_t transmission{NO_TEXTURE}; // a layer's transmission and thickness (render-design.md R12b2; NO_TEXTURE: none)
};

// renderer_transparency_peel.frag's push constants (renderer_visibility.vert reads the first five).
struct PeelPush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t instances{0};
    std::uint32_t vertices{0};
    std::uint32_t materials{0};
    std::uint32_t opaque_depth{0};
    std::uint32_t previous_depth{NO_TEXTURE};
};

// renderer_transparency.comp's push constants.
struct TransparencyPush
{
    std::uint32_t color{0};
    std::uint32_t coverage{0};
    std::uint32_t accumulation{0};
    std::uint32_t layers{0};
    std::uint32_t output_image{0};
    std::uint32_t reactive{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t mode{0};
    std::uint32_t first{0};
    std::uint32_t debug_layers{0};
    std::uint32_t opaque_motion{0};
    std::uint32_t layer_motion{0};
    std::uint32_t motion{0};
    std::uint32_t opaque_depth{0};
    std::uint32_t layer_depth{0};
    std::uint32_t depth{0};
};
static_assert(sizeof(TransparencyPush) <= 128, "push constants are at most 128 bytes");

struct OutputPush
{
    std::uint32_t color{0};
    std::uint32_t output_image{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    float exposure{1.0F};
    std::uint32_t exposure_buffer{NO_TEXTURE}; // automatic exposure's buffer (NO_TEXTURE: exposure)
    std::uint32_t color_width{0};  // the color's extent (the render extent, or the extent after temporal upscaling)
    std::uint32_t color_height{0};
    std::uint32_t linear_sampler{0};
    std::uint32_t flags{0};        // OUTPUT_* below; the tonemapper and the encoding in their bits
    float paper_white{DEFAULT_PAPER_WHITE};
    float peak_luminance{DEFAULT_PEAK_LUMINANCE};
    std::uint32_t bloom{NO_TEXTURE};
    std::uint32_t bloom_width{0};
    std::uint32_t bloom_height{0};
    float bloom_scale{0.0F};
    float bloom_intensity{0.0F};
    std::uint32_t grading{NO_TEXTURE};
    std::uint32_t grading_first{0};
    std::uint32_t grading_size{0};
    float vignette{0.0F};
    float chromatic{0.0F};
    float grain{0.0F};
    std::uint32_t frame{0};
};
static_assert(sizeof(OutputPush) <= 128);

// renderer_output.comp's flags.
constexpr std::uint32_t OUTPUT_BILINEAR = 1;
constexpr std::uint32_t OUTPUT_DEBUG = 2;
constexpr std::uint32_t OUTPUT_TONEMAPPER_SHIFT = 4;
constexpr std::uint32_t OUTPUT_ENCODING_SHIFT = 8;

// renderer_exposure.comp's push constants.
struct ExposurePush
{
    std::uint32_t color{0};
    std::uint32_t histogram{0};
    std::uint32_t previous{NO_TEXTURE};
    std::uint32_t exposure{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    float minimum_log2{0.0F};
    float maximum_log2{0.0F};
    float low{0.0F};
    float high{0.0F};
    float compensation{0.0F};
    float minimum_ev100{0.0F};
    float maximum_ev100{0.0F};
    float to_light{0.0F};
    float to_dark{0.0F};
    float seconds{0.0F};
    std::uint32_t mode{0};
};
static_assert(sizeof(ExposurePush) <= 128);

// renderer_bloom.comp's push constants.
struct BloomPush
{
    std::uint32_t source{0};
    std::uint32_t destination{0};
    std::uint32_t finer{0};
    std::uint32_t linear_sampler{0};
    std::uint32_t source_width{0};
    std::uint32_t source_height{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t exposure_buffer{NO_TEXTURE};
    float exposure{1.0F};
    std::uint32_t mode{0};
};

// The tile passes of depth of field and motion blur run a workgroup of 8 × 8 a tile, each invocation a block of the tile.
static_assert(RENDERER_DEPTH_OF_FIELD_TILE % 8 == 0 && RENDERER_MOTION_BLUR_TILE % 8 == 0);
static_assert(RENDERER_MAXIMUM_DEPTH_OF_FIELD_RADIUS <= static_cast<float>(RENDERER_DEPTH_OF_FIELD_TILE));
static_assert(RENDERER_MAXIMUM_MOTION_BLUR_RADIUS <= static_cast<float>(RENDERER_MOTION_BLUR_TILE));

// renderer_depth_of_field.comp's push constants.
struct DepthOfFieldPush
{
    std::uint32_t color{0};
    std::uint32_t depth{0};
    std::uint32_t circles{0};
    std::uint32_t tiles{0};
    std::uint32_t output_image{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t render_width{0};
    std::uint32_t render_height{0};
    float depth_a{0.0F};
    float depth_b{0.0F};
    float depth_c{0.0F};
    float depth_e{0.0F};
    float circle_scale{0.0F};
    float focus{0.0F};
    float maximum_radius{0.0F};
    std::uint32_t mode{0};
};

// renderer_motion_blur.comp's push constants.
struct MotionBlurPush
{
    std::uint32_t color{0};
    std::uint32_t motion{0};
    std::uint32_t depth{0};
    std::uint32_t tiles{0};
    std::uint32_t output_image{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t render_width{0};
    std::uint32_t render_height{0};
    float depth_a{0.0F};
    float depth_b{0.0F};
    float depth_c{0.0F};
    float depth_e{0.0F};
    float velocity_scale{0.0F};
    float maximum_radius{0.0F};
    std::uint32_t mode{0};
};

// renderer_temporal.comp's push constants.
struct TemporalPush
{
    std::uint32_t color{0};
    std::uint32_t depth{0};
    std::uint32_t motion{0};
    std::uint32_t history{0};
    std::uint32_t output_image{0};
    std::uint32_t linear_sampler{0};
    std::uint32_t render_width{0};
    std::uint32_t render_height{0};
    std::uint32_t output_width{0};
    std::uint32_t output_height{0};
    float jitter_x{0.0F};
    float jitter_y{0.0F};
    std::uint32_t history_valid{0};
    std::uint32_t reactive{NO_TEXTURE};
};
static_assert(sizeof(TemporalPush) <= 128, "push constants are at most 128 bytes");

constexpr std::uint32_t CULL_SINGLE = 0;
constexpr std::uint32_t CULL_FIRST_PHASE = 1;
constexpr std::uint32_t CULL_SECOND_PHASE = 2;
constexpr std::uint64_t DRAW_BYTES = std::uint64_t{RENDERER_DRAW_WORDS} * 4;
constexpr std::uint64_t COUNTER_BYTES = std::uint64_t{RENDERER_COUNTER_WORDS} * 4;

/// The bytes of a classification's tiles buffer for a view of @p extent: the header, then each shading model's list of the view
/// extent's tiles (each list holds the render extent's: a render scale changes no declaration).
[[nodiscard]] constexpr auto tile_buffer_bytes(Extent extent) noexcept -> std::uint64_t
{
    const std::uint64_t tiles = std::uint64_t{(extent.width + RENDERER_IMAGE_WORKGROUP - 1) / RENDERER_IMAGE_WORKGROUP} *
                                ((extent.height + RENDERER_IMAGE_WORKGROUP - 1) / RENDERER_IMAGE_WORKGROUP);
    return (std::uint64_t{RENDERER_TILE_HEADER_WORDS} + std::uint64_t{RENDERER_SHADING_MODELS} * tiles) * 4;
}
constexpr std::uint32_t CLUSTER_COUNT = RENDERER_CLUSTER_COLUMNS * RENDERER_CLUSTER_ROWS * RENDERER_CLUSTER_SLICES;
constexpr std::uint64_t CLUSTER_BYTES = std::uint64_t{CLUSTER_COUNT + 1} * RENDERER_CLUSTER_WORDS * 4;
constexpr std::uint64_t IES_TABLE_BYTES = std::uint64_t{IES_TABLE_VALUES} * 4;

// The classification's tile counters follow the shading models' order.
static_assert(std::to_underlying(RendererCounter::UNLIT_TILES) - std::to_underlying(RendererCounter::BACKGROUND_TILES) == std::to_underlying(ShadingModel::UNLIT));
static_assert(std::to_underlying(RendererCounter::STANDARD_TILES) - std::to_underlying(RendererCounter::BACKGROUND_TILES) == std::to_underlying(ShadingModel::STANDARD));
static_assert(std::to_underlying(RendererCounter::EXTENDED_TILES) - std::to_underlying(RendererCounter::BACKGROUND_TILES) == std::to_underlying(ShadingModel::EXTENDED));
static_assert(RENDERER_TRANSPARENT_LIST_COUNTERS >= ENUMERATOR_COUNT<RendererCounter> &&
              RENDERER_TRANSPARENT_LIST_COUNTERS + RENDERER_TRANSPARENT_LISTS <= RENDERER_LIST_COUNTERS);
static_assert(RENDERER_SHADING_MODELS == ENUMERATOR_COUNT<ShadingModel> && RENDERER_SHADING_MODELS * 3 <= RENDERER_TILE_HEADER_WORDS);
static_assert(RENDERER_CLUSTER_WORDS == RENDERER_CLUSTER_LIGHTS + 1 && IES_TABLE_VALUES == IES_TABLE_VERTICAL * IES_TABLE_HORIZONTAL);
static_assert(RENDERER_LIST_COUNTERS >= ENUMERATOR_COUNT<RendererCounter> && RENDERER_LIST_COUNTERS + 2 * RENDERER_DRAW_LISTS <= RENDERER_COUNTER_WORDS);

/// The visibility pipelines' order: the draw list index (masked × 2 + double-sided).
constexpr std::array<std::string_view, RENDERER_DRAW_LISTS> SHADOW_LIST_NAMES{"renderer: shadow map (solid)", "renderer: shadow map (solid, double-sided)",
                                                                             "renderer: shadow map (masked)", "renderer: shadow map (masked, double-sided)"};

constexpr std::array<std::string_view, RENDERER_DRAW_LISTS> VIRTUAL_LIST_NAMES{
    "renderer: virtual shadow map (solid)", "renderer: virtual shadow map (solid, double-sided)", "renderer: virtual shadow map (masked)",
    "renderer: virtual shadow map (masked, double-sided)"};

constexpr std::array<std::string_view, RENDERER_DRAW_LISTS> GEOMETRY_MESH_LIST_NAMES{
    "renderer: visibility of mesh-shaded clusters (solid)", "renderer: visibility of mesh-shaded clusters (solid, double-sided)",
    "renderer: visibility of mesh-shaded clusters (masked)", "renderer: visibility of mesh-shaded clusters (masked, double-sided)"};

constexpr std::array<std::string_view, RENDERER_DRAW_LISTS> SHADOW_GEOMETRY_LIST_NAMES{
    "renderer: shadow map of clusters (solid)", "renderer: shadow map of clusters (solid, double-sided)", "renderer: shadow map of clusters (masked)",
    "renderer: shadow map of clusters (masked, double-sided)"};

constexpr std::array<std::string_view, RENDERER_DRAW_LISTS> VIRTUAL_GEOMETRY_LIST_NAMES{
    "renderer: virtual shadow map of clusters (solid)", "renderer: virtual shadow map of clusters (solid, double-sided)",
    "renderer: virtual shadow map of clusters (masked)", "renderer: virtual shadow map of clusters (masked, double-sided)"};

constexpr std::array<std::string_view, RENDERER_DRAW_LISTS> LIST_NAMES{"renderer: visibility (solid)", "renderer: visibility (solid, double-sided)",
                                                                        "renderer: visibility (masked)", "renderer: visibility (masked, double-sided)"};

constexpr std::array<std::string_view, RENDERER_DRAW_LISTS> GEOMETRY_LIST_NAMES{
    "renderer: visibility of clusters (solid)", "renderer: visibility of clusters (solid, double-sided)", "renderer: visibility of clusters (masked)",
    "renderer: visibility of clusters (masked, double-sided)"};

/// Workgroups of @p size covering @p count.
[[nodiscard]] constexpr auto
groups(std::uint32_t count,
       std::uint32_t size) noexcept -> std::uint32_t
{
    return (count + size - 1) / size;
}

/// The frame's buffers every view reads.
/// What the sky's passes made this frame (invalid without a sky).
struct SkyInputs
{
    bool enabled{false};
    bool physical{false};
    GraphTexture transmittance{};       ///< The transmittance table (physical skies).
    GraphTexture multiple_scattering{}; ///< The multiple-scattering table (physical skies).
    GraphTexture environment{};         ///< The captured environment cube, every level.
    GraphTexture specular{};            ///< Its prefiltered levels.
    GraphBuffer irradiance{};           ///< Its irradiance in spherical harmonics.
    GraphTexture probe_captures{};      ///< The probes' captured cubes.
    GraphTexture probes{};              ///< The probes' prefiltered cubes.
};

struct FrameInputs
{
    SkyInputs sky{};
    GraphBuffer constants{};
    GraphBuffer vertices{};
    GraphBuffer indices{};
    GraphBuffer meshes{};
    GraphBuffer materials{};
    GraphBuffer instances{};
    GraphBuffer lights{};
    GraphBuffer ies_tables{};
    GraphBuffer grading_luts{}; // the scene's grading LUTs
    GraphBuffer trace_pool{}; // the meshes' hierarchies (software tracer; invalid: no rays)
    GraphTexture dfg{};
    GraphTexture shadow_map{}; // the shadowed light's cascades, a depth layer each, or the virtual shadow map's pool (invalid: no shadows)
    GraphBuffer virtual_pages{}; // the virtual shadow map's page table (invalid: no virtual shadow map)
};

/// What a view's geometry passes left for its shading (declare_view_geometry, then declare_view_shading once the frame's shadows
/// are declared: a virtual shadow map's pages need every view's depth first).
struct ViewGeometry
{
    GraphBuffer geometry_candidates{}; // virtualized geometry's selected clusters (invalid: none this frame)
    GraphBuffer geometry_lists{};
    GraphTexture visibility{};
    GraphTexture depth{};
    GraphTexture pyramid{};
    GraphTexture normal{};
    GraphTexture base_color{};
    GraphTexture emissive{};
    GraphTexture specular{};
    GraphTexture extension{};      // the material extensions (render-design.md R12b; invalid: no extended material in the scene)
    GraphTexture motion{};         // motion vectors (render pixels: this frame's unjittered place minus last frame's)
    GraphTexture color{};
    GraphTexture previous_color{}; // last frame's shaded color (screen-space reflections with a history; else invalid)
    GraphTexture sky_view{};
    GraphTexture aerial_perspective{};
    GraphBuffer tiles{};
    GraphBuffer counters{};
    GraphBuffer clusters{};
    GraphBuffer current_bits{};
    GraphBuffer transparent_draws{}; // the culling pass holding the transparent lists (render-design.md R12a)
    std::uint32_t view_word{0};
    std::uint32_t tile_count{0};
};

/// A transparency layer's passes (render-design.md R12a), in their order.
enum class TransparencyPass : std::uint8_t
{
    PREPARE,
    PEEL,
    RESOLVE,
    SHADE,
    ACCUMULATE,
};
constexpr std::uint32_t TRANSPARENCY_LAYER_PASSES = 5;

/// The names of a view's passes and images (kept: the graph copies names, but the strings are made once per view).
enum class ViewName : std::uint8_t
{
    PREPARE,
    CULL,
    VISIBILITY,
    DEPTH_PYRAMID_0,
    CULL_SECOND,
    VISIBILITY_SECOND,
    LIGHTS,
    RESOLVE,
    SHADE,
    OUTPUT,
    COUNTERS,
    HISTORY,
    SKY_VIEW,
    AERIAL_PERSPECTIVE,
    SHADOW_MAP,
    SHADOW_PAGES,
    GEOMETRY_CLEAR,
    GEOMETRY_ARGUMENTS,
    GEOMETRY_CULLING,
    GEOMETRY_CULLING_SECOND,
    PYRAMID_HISTORY,
    SOFTWARE_CLEAR,
    SOFTWARE_DEPTHS,
    SOFTWARE_PAYLOADS,
    SOFTWARE_MERGE,
    AMBIENT_OCCLUSION,
    AMBIENT_OCCLUSION_BLUR,
    REFLECTIONS,
    COLOR_HISTORY,
    TRACED_SHADOWS,
    TRACED_SHADOWS_BLUR,
    PATH,
    PATH_HISTORY,
    TEMPORAL,
    TEMPORAL_HISTORY,
    EXPOSURE_CLEAR,
    EXPOSURE_HISTOGRAM,
    EXPOSURE,
    EXPOSURE_HISTORY,
    CIRCLES_OF_CONFUSION,
    DEPTH_OF_FIELD_TILES,
    DEPTH_OF_FIELD,
    MOTION_BLUR_TILES,
    MOTION_BLUR,
    TRANSPARENCY_COMPOSITE,
    COUNT,
};

} // namespace

struct Renderer::State : private HandleIssuer
{
    struct ViewSlot
    {
        std::uint32_t generation{0};
        bool live{false};
        ViewDescription description{};
        std::string name{};
        std::array<std::string, std::to_underlying(ViewName::COUNT)> names{};
        std::array<std::string, MAXIMUM_HIERARCHICAL_DEPTH_LEVELS> pyramid_names{};
        std::array<std::string, MAXIMUM_HIERARCHICAL_DEPTH_LEVELS> nearest_names{};
        std::array<std::string, MAXIMUM_HIERARCHICAL_DEPTH_LEVELS> transmission_level_names{};
        std::array<std::string, RENDERER_MAXIMUM_BLOOM_LEVELS> bloom_down_names{};
        std::array<std::string, RENDERER_MAXIMUM_BLOOM_LEVELS> bloom_up_names{};
        std::array<std::string, std::size_t{RENDERER_MAXIMUM_TRANSPARENCY_LAYERS} * TRANSPARENCY_LAYER_PASSES> transparency_names{};
        bool has_previous{false};
        Extent render_extent{.width = 1, .height = 1, .depth = 1};          // this frame's (the extent × the render scale)
        Extent previous_render_extent{.width = 0, .height = 0, .depth = 1}; // last frame's (0: none)
        WorldPoint previous_camera{};
        Quaternion previous_orientation{};
        camera::CameraProjection previous_projection{camera::PerspectiveProjection{}};
        GpuView constants{};
        std::vector<std::unique_ptr<Buffer>> readbacks{};
        std::vector<std::uint64_t> readback_frames{};
        ViewOutputs outputs{};
        ViewGeometry geometry{};
        bool geometry_declared{false};
        bool declared{false};
        bool capture{false}; // a reflection probe's face: no output, no counters, no aerial perspective, no probes
        bool shadow{false};  // a shadow cascade: culled and drawn into the shadow map's layer, nothing else
        // The software rasterizer's raster buffer (kept: zero where nothing is drawn; made for the view's extent, cleared once).
        std::unique_ptr<Buffer> software_raster{};
        Extent software_raster_extent{};
        bool software_raster_clean{false};
        // The path tracer: samples the accumulation holds after this frame, and what the view saw when they started.
        std::uint32_t path_samples{0};
        GpuView path_view{};
    };

    Device& device;
    RendererDescription description;
    Scene scene;
    std::vector<std::unique_ptr<ShaderModule>> modules{};
    std::unique_ptr<ComputePipeline> scatter{};
    std::unique_ptr<ComputePipeline> prepare{};
    std::unique_ptr<ComputePipeline> cull{};
    std::unique_ptr<ComputePipeline> depth_pyramid{};
    std::unique_ptr<ComputePipeline> transmission_levels_pipeline{}; // the opaque picture's levels (render-design.md R12b2)
    std::unique_ptr<ComputePipeline> resolve{};
    std::unique_ptr<ComputePipeline> output{};
    std::unique_ptr<ComputePipeline> temporal{};
    std::unique_ptr<ComputePipeline> exposure{};
    std::unique_ptr<ComputePipeline> bloom{};
    std::unique_ptr<ComputePipeline> depth_of_field{};
    std::unique_ptr<ComputePipeline> motion_blur{};
    std::unique_ptr<ComputePipeline> lights_cull{};
    std::unique_ptr<ComputePipeline> dfg{};
    std::array<std::unique_ptr<ComputePipeline>, RENDERER_SHADING_MODELS> shade{};
    std::unique_ptr<ComputePipeline> atmosphere{};
    std::unique_ptr<ComputePipeline> environment{};
    std::unique_ptr<ComputePipeline> irradiance{};
    std::unique_ptr<ComputePipeline> occlusion_pipeline{};
    std::unique_ptr<ComputePipeline> reflection_pipeline{};
    std::unique_ptr<ComputePipeline> traced_pipeline{}; // ray-traced effects (render-design.md R10c; none without a tracer)
    std::unique_ptr<ComputePipeline> probe_pipeline{};  // probe volumes (render-design.md R10d; none without a tracer)
    std::unique_ptr<ComputePipeline> path_pipeline{};   // the reference path tracer (none without a tracer)
    // The probe volumes' atlases (kept across frames; cleared on their first frame), the frame's records and atlases after its update.
    std::unique_ptr<Image> probe_irradiance_atlas{};
    std::unique_ptr<Image> probe_distance_atlas{};
    bool probe_atlases_written{false};
    std::vector<GpuProbeVolume> volume_constants{};
    GraphTexture probe_irradiance{};
    GraphTexture probe_distance{};
    // Whether what the path tracer sees changed this frame (records, geometry, the sky): accumulations start again.
    bool scene_changed{true};
    GpuAtmosphere path_atmosphere{};
    std::array<std::unique_ptr<GraphicsPipeline>, RENDERER_DRAW_LISTS> visibility{};
    std::array<std::unique_ptr<GraphicsPipeline>, RENDERER_TRANSPARENT_LISTS> transparency_peel{}; // single-sided, double-sided
    std::unique_ptr<ComputePipeline> transparency{};
    // Virtualized geometry: the source selecting the clusters, their culling and visibility pipelines.
    VirtualGeometrySource* geometry_source{nullptr};
    VirtualTextureSource* texture_source{nullptr};
    VirtualTextureFrame texture_frame{};  // this frame's (declared before the views)
    std::unique_ptr<RuntimeTextures> runtime_textures{}; // made by the first runtime texture
    std::unique_ptr<ComputePipeline> geometry_cull{};
    std::array<std::unique_ptr<GraphicsPipeline>, RENDERER_DRAW_LISTS> geometry_visibility{};
    // Mesh shading (devices with mesh shaders enabled) and the software rasterizer of small clusters (64-bit atomics where enabled).
    std::array<std::unique_ptr<GraphicsPipeline>, RENDERER_DRAW_LISTS> geometry_mesh_visibility{};
    std::unique_ptr<ComputePipeline> geometry_raster{};
    std::unique_ptr<GraphicsPipeline> geometry_merge{};
    bool geometry_raster_wide{false};
    std::array<std::unique_ptr<GraphicsPipeline>, RENDERER_DRAW_LISTS> shadow_pipelines{};
    std::array<std::unique_ptr<GraphicsPipeline>, RENDERER_DRAW_LISTS> shadow_geometry_pipelines{};
    std::unique_ptr<Sampler> shadow_sampler{};
    std::unique_ptr<Sampler> linear_sampler{};
    // The view whose clusters of virtualized geometry cast this frame's shadows (the first view: its cut), when it has any.
    GraphBuffer shadow_clusters{};
    GpuShadow shadow_constants{};
    std::array<GpuShadowCascade, RENDERER_MAXIMUM_CASCADES> cascade_constants{};
    // Virtual shadow maps: the pipelines; the page table, the state (counts, free stack, lists, masks) and the pool, made at the first
    // frame drawing one; what the pages were drawn for (a change of light, levels or radius resets every level; a level's depth range
    // moving resets it).
    std::unique_ptr<ComputePipeline> virtual_mark{};
    std::unique_ptr<ComputePipeline> virtual_pages{};
    std::unique_ptr<ComputePipeline> virtual_cull{};
    std::unique_ptr<GraphicsPipeline> virtual_clear{};
    std::array<std::unique_ptr<GraphicsPipeline>, RENDERER_DRAW_LISTS> virtual_pipelines{};
    std::unique_ptr<ComputePipeline> virtual_geometry_cull{};
    std::array<std::unique_ptr<GraphicsPipeline>, RENDERER_DRAW_LISTS> virtual_geometry_pipelines{};
    std::unique_ptr<Buffer> virtual_page_table{};
    std::unique_ptr<Buffer> virtual_state{};
    std::unique_ptr<Image> virtual_pool{};
    std::vector<std::unique_ptr<Buffer>> virtual_readbacks{};
    std::vector<std::uint64_t> virtual_readback_frames{};
    bool virtual_written{false};  // the page table, state and pool hold the pages of the last frame (else: cleared, every level reset)
    bool virtual_imported{false}; // they were used by a frame (their state between frames is known)
    bool virtual_active{false};   // this frame draws a virtual shadow map
    GpuVirtualShadow virtual_constants{};
    std::array<GpuVirtualShadowLevel, RENDERER_MAXIMUM_VIRTUAL_LEVELS> virtual_level_constants{};
    std::vector<std::array<float, 4>> virtual_invalidations{};
    std::array<float, 3> virtual_key_direction{};
    std::uint32_t virtual_key_levels{0};
    float virtual_key_radius{0.0F};
    std::array<double, RENDERER_MAXIMUM_VIRTUAL_LEVELS> virtual_depth_centers{};
    std::unique_ptr<Buffer> vertices{};
    std::unique_ptr<Buffer> indices{};
    std::unique_ptr<Buffer> meshes{};
    std::unique_ptr<Buffer> materials{};
    std::unique_ptr<Buffer> instances{};
    std::unique_ptr<Buffer> lights{};
    std::unique_ptr<Buffer> ies_tables{};
    std::unique_ptr<Buffer> grading_luts{};
    float frame_seconds{DEFAULT_FRAME_SECONDS};
    std::unique_ptr<Image> dfg_table{};
    bool dfg_ready{false};
    // The sky's images: the atmosphere's tables (remade when its parameters change), the environment captured around the first
    // view (remade when the sky or that camera changes) and the reflection probes' cubes.
    std::unique_ptr<Image> transmittance_table{};
    std::unique_ptr<Image> multiple_scattering_table{};
    std::unique_ptr<Image> environment_cube{};
    std::unique_ptr<Image> specular_cube{};
    std::unique_ptr<Buffer> irradiance_buffer{};
    std::unique_ptr<Image> probe_captures{};
    std::unique_ptr<Image> probe_cubes{};
    bool tables_valid{false};
    GpuAtmosphere tables_key{};
    bool environment_valid{false};
    GpuAtmosphere environment_key{};
    std::array<float, 3> environment_camera{};
    bool environment_images_written{false};
    bool probe_images_written{false};
    GpuAtmosphere atmosphere_constants{};
    std::vector<GpuReflectionProbe> probe_constants{};
    std::optional<std::uint32_t> capturing{}; // the probe slot this frame captures
    GraphTexture capture_sky_view{};           // the sky-view table the probe's six faces share (it depends on the place alone)
    std::uint64_t probe_captures_done{0};
    std::uint64_t environment_captures{0};
    std::uint64_t table_computations{0};
    std::vector<std::string> environment_level_names{};
    std::vector<std::string> probe_level_names{};
    std::vector<ViewSlot> views{};
    std::vector<std::byte> record_staging{};
    std::vector<std::byte> geometry_staging{};
    std::vector<GeometryCopy> copies{};
    std::vector<BufferCopyRegion> vertex_regions{};
    std::vector<BufferCopyRegion> index_regions{};
    std::vector<BufferCopyRegion> ies_regions{};
    std::vector<BufferCopyRegion> grading_regions{};
    std::vector<BufferCopyRegion> trace_regions{};
    // The tracer (render-design.md R10b): the meshes' hierarchies in the trace pool, the instances' rebuilt when something traced
    // changed (an origin move marks every instance), written into the frame's trace scene when a pass reads it.
    TraceMethod tracing{TraceMethod::NONE};
    std::unique_ptr<Buffer> trace_pool{};
    TraceSceneBuilder trace_builder{};
    std::vector<TracedInstance> trace_instances{};
    std::uint64_t trace_built_changes{~std::uint64_t{0}};
    TraceInputs trace{};
    // The hardware tracer: an acceleration structure per traced mesh slot, built once its mesh is whole (DEFAULT_TRACE_BUILD_SCRATCH_BYTES
    // of builds a frame), and the top level's copies — frames_in_flight + 1: the copy a frame builds was last traced by a frame that
    // finished (frame N − frames_in_flight − 1: the graph waited for it before frame N − 1 ran) — each built again when what is traced
    // changed since it was (trace_version).
    struct BottomLevel
    {
        std::unique_ptr<Buffer> storage{};
        std::unique_ptr<AccelerationStructure> structure{};
        std::uint64_t address{0};
        std::uint32_t generation{0};
        bool made{false};
        bool built{false};
        std::uint64_t planned_frame{~std::uint64_t{0}};
        TriangleGeometry geometry{};
        std::uint64_t scratch_size{0};
    };
    struct TopLevel
    {
        std::unique_ptr<Buffer> storage{};
        std::unique_ptr<AccelerationStructure> structure{};
        std::uint64_t version{~std::uint64_t{0}};
    };
    std::vector<BottomLevel> bottom_levels{};
    std::vector<std::uint32_t> bottom_builds{};          // mesh slots built this frame
    std::vector<AccelerationStructureBuildDescription> build_descriptions{};
    std::vector<TopLevel> top_levels{};
    std::vector<AccelerationStructureInstance> top_instances{};
    std::uint64_t top_scratch_size{0};
    std::unique_ptr<Buffer> trace_scratch{};
    std::uint64_t trace_scratch_size{0};
    std::uint64_t trace_version{0};
    std::uint32_t top_level_current{0};
    bool top_level_build{false};
    bool bottom_levels_waiting{false};
    std::vector<GpuView> view_constants{};
    RecordUploads uploads{};
    std::uint64_t geometry_bytes{0};
    std::uint32_t instance_slots{0};
    std::uint32_t light_slots{0};
    WorldPoint origin{};
    bool origin_set{false};
    bool buffers_cleared{false};
    RendererStatistics statistics{};

    State(Device& owner,
          const RendererDescription& renderer)
        : device{owner}
        , description{renderer}
        , scene{traced_scene(owner, renderer)}
    {
    }

    /// The tracer the renderer uses: AUTOMATIC resolved by the device's features, HARDWARE refused without ray queries.
    [[nodiscard]] static auto resolve_tracing(const Device& device,
                                              TraceMethod method) -> TraceMethod
    {
        const bool ray_queries = device.enabled(DeviceFeature::RAY_QUERY);
        if (method == TraceMethod::HARDWARE && !ray_queries)
        {
            throw_unsupported(RendererSubsystem::FRAME, "Renderer::Renderer", "TraceMethod::HARDWARE",
                              "the device was created without DeviceFeature::RAY_QUERY",
                              "request DeviceFeature::RAY_QUERY when the physical device supports it, or use TraceMethod::SOFTWARE or AUTOMATIC");
        }
        return method == TraceMethod::AUTOMATIC ? (ray_queries ? TraceMethod::HARDWARE : TraceMethod::SOFTWARE) : method;
    }

    /// The scene's description: with hierarchies when the renderer traces rays in software.
    [[nodiscard]] static auto traced_scene(const Device& device,
                                           const RendererDescription& renderer) -> SceneDescription
    {
        SceneDescription scene = renderer.scene;
        scene.trace_hierarchies = resolve_tracing(device, renderer.tracing) == TraceMethod::SOFTWARE;
        return scene;
    }

    [[nodiscard]] static constexpr auto trace_align(std::uint64_t value,
                                                    std::uint64_t alignment) noexcept -> std::uint64_t
    {
        return (value + alignment - 1) / alignment * alignment;
    }

    /// The hardware tracer's plan of frame @p frame: acceleration structures made for meshes traced first (or whose slot holds another
    /// mesh), the builds this frame's scratch holds, and the top level's records when this frame's copy is out of date.
    void plan_acceleration_structures(std::uint64_t frame,
                                      bool instances_changed)
    {
        bottom_builds.clear();
        top_level_build = false;
        statistics.bottom_levels_built = 0;
        statistics.bottom_levels_waiting = 0;
        statistics.top_level_built = false;
        if (instances_changed || bottom_levels_waiting)
        {
            bottom_levels_waiting = false;
            std::uint64_t scratch = 0;
            for (const TracedInstance& instance : trace_instances)
            {
                BottomLevel& level = bottom_levels[instance.mesh];
                if (!level.made || level.generation != instance.mesh_generation)
                {
                    // A mesh traced first, or another mesh in a slot: its structure made (the old one released once the GPU is done).
                    level.geometry = {.vertex_buffer = vertices->handle(),
                                      .vertex_offset = std::uint64_t{instance.first_vertex} * sizeof(GpuVertex),
                                      .vertex_format = Format::R32G32B32_SFLOAT,
                                      .vertex_stride = sizeof(GpuVertex),
                                      .vertex_count = instance.vertex_count,
                                      .index_buffer = indices->handle(),
                                      .index_offset = std::uint64_t{instance.first_index} * 4,
                                      .index_type = IndexType::UNSIGNED_INTEGER_32,
                                      .index_count = instance.index_count,
                                      .options = GeometryOption::OPAQUE_GEOMETRY};
                    const AccelerationStructureBuildSizes sizes =
                        device.acceleration_structure_build_sizes({.type = AccelerationStructureType::BOTTOM_LEVEL, .triangles = std::span{&level.geometry, 1}});
                    level.storage = device.create_buffer({.size = sizes.structure_size,
                                                          .usage = BufferUsage::ACCELERATION_STRUCTURE_STORAGE | BufferUsage::SHADER_DEVICE_ADDRESS,
                                                          .location = MemoryLocation::DEVICE_LOCAL,
                                                          .bindless = false,
                                                          .debug_name = "renderer: mesh acceleration structure"});
                    level.structure = device.create_acceleration_structure({.type = AccelerationStructureType::BOTTOM_LEVEL,
                                                                            .buffer = level.storage->handle(),
                                                                            .size = sizes.structure_size,
                                                                            .bindless = false,
                                                                            .debug_name = "renderer: mesh acceleration structure"});
                    level.address = level.structure->device_address();
                    level.scratch_size = sizes.build_scratch_size;
                    level.generation = instance.mesh_generation;
                    level.made = true;
                    level.built = false;
                }
                if (level.built || level.planned_frame == frame)
                {
                    continue;
                }
                // Built this frame when the frame's scratch holds it (the first build always: a mesh larger than the budget alone).
                const std::uint64_t needed = trace_align(level.scratch_size, RENDERER_TRACE_SCRATCH_ALIGNMENT);
                if (!bottom_builds.empty() && scratch + needed > description.trace_build_scratch_bytes)
                {
                    bottom_levels_waiting = true;
                    ++statistics.bottom_levels_waiting;
                    level.planned_frame = frame;
                    continue;
                }
                level.planned_frame = frame;
                level.built = true; // its build is recorded this frame (the pass writes the top level: never culled)
                scratch += needed;
                bottom_builds.push_back(instance.mesh);
            }
            if (!bottom_builds.empty())
            {
                ++trace_version; // the top level holds more instances from now on
            }
            statistics.bottom_levels_built = static_cast<std::uint32_t>(bottom_builds.size());
        }
        if (instances_changed)
        {
            ++trace_version;
        }

        // This frame's copy of the top level, built again when out of date: an instance a mesh's built structure (or built this frame).
        top_level_current = static_cast<std::uint32_t>(frame % top_levels.size());
        TopLevel& top = top_levels[top_level_current];
        if (top.version != trace_version)
        {
            top_level_build = true;
            statistics.top_level_built = true;
            top.version = trace_version;
            top_instances.clear();
            for (const TracedInstance& instance : trace_instances)
            {
                const BottomLevel& level = bottom_levels[instance.mesh];
                if (!level.built)
                {
                    continue;
                }
                // Front faces as the software tracer's without a flip: Vulkan's ray queries name the side a counterclockwise triangle
                // faces (seen from where the ray starts) its front (tracing_gpu_test.cpp compares the two).
                // The traced mesh's slot in the binding-table offset (unused by ray queries): a hit's TraceHit::mesh.
                top_instances.push_back(make_instance(level.address, instance.model, instance.slot, instance.mask, instance.mesh,
                                                      AccelerationStructureInstanceOption::FORCE_OPAQUE_GEOMETRY));
            }
        }

        // The scratch: this frame's bottom-level builds, then the top level's.
        std::uint64_t scratch = top_level_build ? trace_align(top_scratch_size, RENDERER_TRACE_SCRATCH_ALIGNMENT) : 0;
        for (const std::uint32_t slot : bottom_builds)
        {
            scratch += trace_align(bottom_levels[slot].scratch_size, RENDERER_TRACE_SCRATCH_ALIGNMENT);
        }
        if (scratch > trace_scratch_size)
        {
            trace_scratch = device.create_buffer({.size = scratch,
                                                  .usage = BufferUsage::STORAGE | BufferUsage::SHADER_DEVICE_ADDRESS,
                                                  .location = MemoryLocation::DEVICE_LOCAL,
                                                  .bindless = false,
                                                  .debug_name = "renderer: acceleration structure scratch"});
            trace_scratch_size = scratch;
        }
    }

    /// The hardware tracer's pass: this frame's bottom-level builds, then this frame's copy of the top level; @p vertices and
    /// @p indices are the pools after this frame's geometry copies.
    auto declare_acceleration_structures(RenderGraph& graph,
                                         GraphBuffer vertex_pool,
                                         GraphBuffer index_pool) -> GraphAccelerationStructure
    {
        TopLevel& top = top_levels[top_level_current];
        const GraphAccelerationStructure imported = graph.import_acceleration_structure(
            {.acceleration_structure = top.structure->handle(), .bindless_index = top.structure->bindless_index()});
        if (!top_level_build)
        {
            return imported;
        }
        struct Instances
        {
            GraphBuffer records{};
        };
        const std::uint64_t record_bytes = std::uint64_t{std::max(description.scene.maximum_instances, 1U)} * sizeof(AccelerationStructureInstance);
        const Instances& written = graph.add_host_pass<Instances>(
            "renderer: trace instances",
            [&](PassBuilder& pass, Instances& data)
            {
                data.records = pass.write(pass.create_buffer({.size = record_bytes, .location = MemoryLocation::HOST_UPLOAD, .debug_name = "renderer: trace instances"}),
                                          ResourceState::HOST_WRITE);
            },
            [this](const Instances& data, PassContext& context)
            {
                std::memcpy(context.mapped_memory(data.records).data(), top_instances.data(), top_instances.size() * sizeof(AccelerationStructureInstance));
            });
        struct Structures
        {
            GraphBuffer records{};
            GraphBuffer vertices{};
            GraphBuffer indices{};
            GraphAccelerationStructure top{};
        };
        const Structures& built = graph.add_compute_pass<Structures>(
            "renderer: acceleration structures",
            [&](PassBuilder& pass, Structures& data)
            {
                data.records = written.records;
                pass.read(data.records, ResourceState::ACCELERATION_STRUCTURE_BUILD_INPUT);
                if (!bottom_builds.empty())
                {
                    data.vertices = vertex_pool;
                    data.indices = index_pool;
                    pass.read(data.vertices, ResourceState::ACCELERATION_STRUCTURE_BUILD_INPUT);
                    pass.read(data.indices, ResourceState::ACCELERATION_STRUCTURE_BUILD_INPUT);
                }
                data.top = pass.write(imported, ResourceState::ACCELERATION_STRUCTURE_WRITE);
            },
            [this](const Structures& data, PassContext& context, ComputeRecorder& recorder)
            {
                // The scratch is the renderer's own: earlier frames' builds on this queue are done with it before these start.
                constexpr GlobalMemoryBarrier SCRATCH{.source_stages = PipelineStage::ACCELERATION_STRUCTURE_BUILD,
                                                      .source_access = MemoryAccess::ACCELERATION_STRUCTURE_READ | MemoryAccess::ACCELERATION_STRUCTURE_WRITE,
                                                      .destination_stages = PipelineStage::ACCELERATION_STRUCTURE_BUILD,
                                                      .destination_access = MemoryAccess::ACCELERATION_STRUCTURE_READ | MemoryAccess::ACCELERATION_STRUCTURE_WRITE};
                recorder.barrier({.memory_barriers = std::span{&SCRATCH, 1}});
                std::uint64_t offset = 0;
                build_descriptions.clear();
                for (const std::uint32_t slot : bottom_builds)
                {
                    BottomLevel& level = bottom_levels[slot];
                    build_descriptions.push_back({.type = AccelerationStructureType::BOTTOM_LEVEL,
                                                  .triangles = std::span{&level.geometry, 1},
                                                  .destination = level.structure->handle(),
                                                  .scratch_buffer = trace_scratch->handle(),
                                                  .scratch_offset = offset});
                    offset += trace_align(level.scratch_size, RENDERER_TRACE_SCRATCH_ALIGNMENT);
                }
                if (!build_descriptions.empty())
                {
                    recorder.build_acceleration_structures(build_descriptions);
                    // The meshes' structures are read by the top level's build (and every later frame's: the barrier's first scope is
                    // everything this queue ran before it).
                    recorder.barrier({.memory_barriers = std::span{&SCRATCH, 1}});
                }
                const AccelerationStructureBuildDescription top_build{.type = AccelerationStructureType::TOP_LEVEL,
                                                                      .instances = {.buffer = context.buffer(data.records),
                                                                                    .count = static_cast<std::uint32_t>(top_instances.size())},
                                                                      .destination = context.acceleration_structure(data.top),
                                                                      .scratch_buffer = trace_scratch->handle(),
                                                                      .scratch_offset = offset};
                recorder.build_acceleration_structures(std::span{&top_build, 1});
            });
        return built.top;
    }

    template<class Tag>
    [[nodiscard]] static auto make(std::uint32_t index,
                                   std::uint32_t generation) noexcept -> Handle<Tag>
    {
        return Handle<Tag>::create(handle_key(), index, generation);
    }

    auto resolve_view(ViewHandle view,
                      std::string_view operation) -> ViewSlot&
    {
        if (!view.is_valid())
        {
            throw_invalid_handle(RendererSubsystem::VIEWS, operation, ViewTag::NAME, "the handle is null");
        }
        const std::uint32_t index = view.index(handle_key());
        if (index >= views.size() || !views[index].live || views[index].generation != view.generation(handle_key()))
        {
            throw_invalid_handle(RendererSubsystem::VIEWS, operation, ViewTag::NAME, std::format("{} names no live view of this renderer", view));
        }
        return views[index];
    }

    [[nodiscard]] auto bit_words() const noexcept -> std::uint32_t
    {
        return (description.scene.maximum_instances + 31) / 32;
    }

    /// The view slot of shadow cascade @p cascade (after the application's views and the capture views).
    [[nodiscard]] auto cascade_slot(std::uint32_t cascade) const noexcept -> std::uint32_t
    {
        return description.maximum_views + CAPTURE_FACES + cascade;
    }

    /// The first word of the atmosphere's record in the frame's constants (after every view's: capture views and cascades too).
    [[nodiscard]] auto atmosphere_word() const noexcept -> std::uint32_t
    {
        return (description.maximum_views + CAPTURE_FACES + RENDERER_MAXIMUM_CASCADES) * RENDERER_VIEW_WORDS;
    }

    /// The first word of the reflection probes' records in the frame's constants.
    [[nodiscard]] auto probe_word() const noexcept -> std::uint32_t
    {
        return atmosphere_word() + RENDERER_ATMOSPHERE_WORDS;
    }

    /// The first word of the shadows' record in the frame's constants (its cascades' records follow it).
    [[nodiscard]] auto shadow_word() const noexcept -> std::uint32_t
    {
        return probe_word() + description.scene.maximum_reflection_probes * RENDERER_REFLECTION_PROBE_WORDS;
    }

    /// The first word of the virtual shadow map's record (after the cascades'), its levels' records following it, then the changed
    /// instances' spheres (gfx/renderer/virtual_shadows.glsl).
    [[nodiscard]] auto virtual_word() const noexcept -> std::uint32_t
    {
        return shadow_word() + RENDERER_SHADOW_WORDS + RENDERER_MAXIMUM_CASCADES * RENDERER_SHADOW_CASCADE_WORDS;
    }

    /// The first word of the probe volumes' records (after the virtual shadow map's block).
    [[nodiscard]] auto volume_word() const noexcept -> std::uint32_t
    {
        return virtual_word() + RENDERER_VIRTUAL_SHADOW_WORDS + RENDERER_MAXIMUM_VIRTUAL_LEVELS * RENDERER_VIRTUAL_LEVEL_WORDS +
               RENDERER_VIRTUAL_INVALIDATIONS * 4;
    }

    /// The bytes of the frame's constants.
    [[nodiscard]] auto constant_bytes() const noexcept -> std::uint64_t
    {
        return (std::uint64_t{volume_word()} + std::uint64_t{description.scene.maximum_probe_volumes} * RENDERER_PROBE_VOLUME_WORDS) * 4;
    }

    /// The camera of @p description from the planet's center, in kilometers (the planet's surface at the world's y = 0).
    [[nodiscard]] auto planet_camera(const ViewDescription& view) const noexcept -> std::array<float, 3>
    {
        const WorldPoint world = camera_world(view);
        return {static_cast<float>(world.x * 0.001), static_cast<float>(world.y * 0.001 + scene.sky().atmosphere.bottom_radius),
                static_cast<float>(world.z * 0.001)};
    }

    // ------------------------------------------------------------------------------------------------- views

    void name_view(ViewSlot& slot)
    {
        slot.name.assign(slot.description.debug_name);
        static constexpr std::array<std::string_view, std::to_underlying(ViewName::COUNT)> SUFFIXES{
            "prepare culling", "cull", "visibility", "depth pyramid 0", "cull (second phase)", "visibility (second phase)",
            "light clusters", "resolve", "shade", "output", "counters", "visibility bits", "sky view", "aerial perspective", "shadow map",
            "shadow pages", "clear cluster lists", "cluster culling arguments", "cull clusters", "cull clusters (second phase)", "depth pyramid history",
            "software rasterizer tiles", "software rasterizer depths", "software rasterizer payloads", "software rasterizer merge",
            "ambient occlusion", "ambient occlusion blur", "reflections", "color history", "traced shadows", "traced shadows blur", "path tracing",
            "path accumulation", "temporal anti-aliasing", "temporal history", "clear exposure histogram", "exposure histogram", "exposure",
            "exposure history", "circles of confusion", "depth of field tiles", "depth of field", "motion blur tiles", "motion blur",
            "transparency composite"};
        for (std::size_t index = 0; index < SUFFIXES.size(); ++index)
        {
            slot.names[index] = std::format("{}: {}", slot.name, SUFFIXES[index]);
        }
        for (std::uint32_t level = 0; level < MAXIMUM_HIERARCHICAL_DEPTH_LEVELS; ++level)
        {
            slot.pyramid_names[level] = std::format("{}: depth pyramid {}", slot.name, level);
            slot.nearest_names[level] = std::format("{}: nearest depth {}", slot.name, level);
            slot.transmission_level_names[level] = std::format("{}: transmission level {}", slot.name, level);
        }
        for (std::uint32_t level = 0; level < RENDERER_MAXIMUM_BLOOM_LEVELS; ++level)
        {
            slot.bloom_down_names[level] = std::format("{}: bloom down {}", slot.name, level);
            slot.bloom_up_names[level] = std::format("{}: bloom up {}", slot.name, level);
        }
        static constexpr std::array<std::string_view, TRANSPARENCY_LAYER_PASSES> LAYER_SUFFIXES{"prepare", "peel", "resolve", "shade", "accumulate"};
        for (std::uint32_t layer = 0; layer < RENDERER_MAXIMUM_TRANSPARENCY_LAYERS; ++layer)
        {
            for (std::uint32_t kind = 0; kind < TRANSPARENCY_LAYER_PASSES; ++kind)
            {
                slot.transparency_names[layer * TRANSPARENCY_LAYER_PASSES + kind] =
                    std::format("{}: transparency layer {} {}", slot.name, layer, LAYER_SUFFIXES[kind]);
            }
        }
        // The history's key names the slot: two views never share one.
        slot.names[std::to_underlying(ViewName::HISTORY)] =
            std::format("gfx::renderer view {} ({}) visibility bits", static_cast<std::size_t>(&slot - views.data()), slot.name);
        slot.names[std::to_underlying(ViewName::PYRAMID_HISTORY)] =
            std::format("gfx::renderer view {} ({}) depth pyramid", static_cast<std::size_t>(&slot - views.data()), slot.name);
        slot.names[std::to_underlying(ViewName::COLOR_HISTORY)] =
            std::format("gfx::renderer view {} ({}) color", static_cast<std::size_t>(&slot - views.data()), slot.name);
        slot.names[std::to_underlying(ViewName::TEMPORAL_HISTORY)] =
            std::format("gfx::renderer view {} ({}) temporal", static_cast<std::size_t>(&slot - views.data()), slot.name);
        slot.names[std::to_underlying(ViewName::EXPOSURE_HISTORY)] =
            std::format("gfx::renderer view {} ({}) exposure", static_cast<std::size_t>(&slot - views.data()), slot.name);
    }

    static auto check_view(const ViewDescription& description,
                                         std::string_view operation) -> void
    {
        if (description.extent.width == 0 || description.extent.height == 0)
        {
            throw_invalid_usage(RendererSubsystem::VIEWS, operation, std::format("view '{}' has a zero extent", description.debug_name),
                                "give the view a width and a height of at least 1");
        }
        if (!(std::isfinite(description.render_scale) && description.render_scale > 0.0F && description.render_scale <= 1.0F))
        {
            throw_invalid_usage(RendererSubsystem::VIEWS, operation,
                                std::format("view '{}' asks for a render scale of {}", description.debug_name, description.render_scale),
                                "give render_scale a number in (0, 1]: the view renders at its extent times it");
        }
        if (hierarchical_depth_levels(description.extent.width, description.extent.height) > MAXIMUM_HIERARCHICAL_DEPTH_LEVELS)
        {
            throw_invalid_usage(RendererSubsystem::VIEWS, operation,
                                std::format("view '{}' is {} × {}: larger than the renderer's hierarchical depth holds", description.debug_name,
                                            description.extent.width, description.extent.height),
                                "use views at most 32768 texels on a side");
        }
        if (description.ambient_occlusion != AmbientOcclusionMethod::NONE &&
            !(std::isfinite(description.ambient_occlusion_radius) && description.ambient_occlusion_radius > 0.0F))
        {
            throw_invalid_usage(RendererSubsystem::VIEWS, operation,
                                std::format("view '{}' asks for ambient occlusion within {} m", description.debug_name, description.ambient_occlusion_radius),
                                "give ambient_occlusion_radius a positive, finite number of meters");
        }
        // Post-processing and the display (render-design.md R11b): every problem at once.
        std::string problems{};
        const auto problem = [&problems](std::string_view text)
        {
            problems += problems.empty() ? "" : "; ";
            problems += text;
        };
        const AutomaticExposureDescription& metering = description.automatic_exposure;
        const auto finite = [](std::initializer_list<float> values) { return std::ranges::all_of(values, [](float value) { return std::isfinite(value); }); };
        if (!finite({metering.compensation, metering.minimum_ev100, metering.maximum_ev100, metering.low_fraction, metering.high_fraction,
                     metering.adaptation_to_light, metering.adaptation_to_dark}) ||
            !(metering.minimum_ev100 < metering.maximum_ev100) || !(metering.low_fraction >= 0.0F && metering.low_fraction < metering.high_fraction &&
                                                                    metering.high_fraction <= 1.0F) ||
            !(metering.adaptation_to_light >= 0.0F && metering.adaptation_to_dark >= 0.0F))
        {
            problem("its automatic exposure needs finite values, minimum_ev100 < maximum_ev100, 0 ≤ low_fraction < high_fraction ≤ 1 and rates of 0 or more");
        }
        if (!(std::isfinite(description.bloom.intensity) && description.bloom.intensity >= 0.0F && description.bloom.intensity <= 1.0F) ||
            description.bloom.levels == 0 || description.bloom.levels > RENDERER_MAXIMUM_BLOOM_LEVELS)
        {
            problem(std::format("its bloom needs an intensity in [0, 1] and 1 to {} levels", RENDERER_MAXIMUM_BLOOM_LEVELS));
        }
        const LensDescription& lens = description.lens;
        if (!(std::isfinite(lens.vignette) && lens.vignette >= 0.0F && lens.vignette < 1.0F) ||
            !(std::isfinite(lens.chromatic_aberration) && lens.chromatic_aberration >= 0.0F) || !(std::isfinite(lens.grain) && lens.grain >= 0.0F && lens.grain <= 1.0F))
        {
            problem("its lens needs a vignette in [0, 1), a chromatic aberration of 0 or more pixels and a grain in [0, 1]");
        }
        if (!(std::isfinite(description.display.paper_white) && description.display.paper_white > 0.0F) ||
            !(std::isfinite(description.display.peak_luminance) && description.display.peak_luminance >= description.display.paper_white &&
              description.display.peak_luminance <= PQ_MAXIMUM_LUMINANCE))
        {
            problem(std::format("its display needs a positive paper white and a peak luminance from it to {} cd/m²", PQ_MAXIMUM_LUMINANCE));
        }
        // Depth of field and motion blur (render-design.md R11c).
        const DepthOfFieldDescription& lens_blur = description.depth_of_field;
        if (!(std::isfinite(lens_blur.f_number) && lens_blur.f_number >= 0.0F))
        {
            problem("its depth of field needs an f-number of 0 (none) or more");
        }
        else if (lens_blur.f_number > 0.0F)
        {
            const auto* const perspective = std::get_if<camera::PerspectiveProjection>(&description.camera.projection);
            if (perspective == nullptr)
            {
                problem("its depth of field needs a perspective camera (a lens)");
            }
            else if (!finite({lens_blur.focus_distance, lens_blur.sensor_height, lens_blur.maximum_radius}) || !(lens_blur.sensor_height > 0.0F) ||
                     !(lens_blur.focus_distance > focal_length(perspective->vertical_field_of_view, lens_blur.sensor_height)) ||
                     !(lens_blur.maximum_radius >= 1.0F && lens_blur.maximum_radius <= RENDERER_MAXIMUM_DEPTH_OF_FIELD_RADIUS))
            {
                problem(std::format("its depth of field needs a positive sensor height, a focus distance beyond the focal length and a maximum "
                                    "radius of 1 to {} pixels",
                                    RENDERER_MAXIMUM_DEPTH_OF_FIELD_RADIUS));
            }
        }
        if (description.transparency.layers > RENDERER_MAXIMUM_TRANSPARENCY_LAYERS)
        {
            problem(std::format("its transparency peels {} layers (at most {})", description.transparency.layers, RENDERER_MAXIMUM_TRANSPARENCY_LAYERS));
        }
        const MotionBlurDescription& streaks = description.motion_blur;
        if (!(std::isfinite(streaks.shutter) && streaks.shutter >= 0.0F && streaks.shutter <= 1.0F) ||
            !(std::isfinite(streaks.maximum_radius) && streaks.maximum_radius >= 1.0F && streaks.maximum_radius <= RENDERER_MAXIMUM_MOTION_BLUR_RADIUS))
        {
            problem(std::format("its motion blur needs a shutter in [0, 1] and a maximum radius of 1 to {} pixels", RENDERER_MAXIMUM_MOTION_BLUR_RADIUS));
        }
        if (!problems.empty())
        {
            throw_invalid_usage(RendererSubsystem::VIEWS, operation, std::format("view '{}': {}", description.debug_name, problems),
                                "give the view's post-processing and display values in their ranges (ViewDescription's documentation)");
        }
    }

    /// The checks of @p view that need the device and the scene: its output's format is a storage image the device writes, its
    /// grading LUT is the scene's.
    void check_view_resources(const ViewDescription& view,
                              std::string_view operation) const
    {
        const Format format = output_format(view.display.encoding);
        if (!has_all(device.physical_device().format_support(format).optimal_tiling_usage, ImageUsage::STORAGE | ImageUsage::SAMPLED))
        {
            throw_unsupported(RendererSubsystem::VIEWS, operation, std::format("{} output images", view.display.encoding),
                              std::format("the device cannot write {} storage images", format), "ask for another OutputEncoding");
        }
        if (view.grading.is_valid() && !scene.contains(view.grading))
        {
            throw_invalid_usage(RendererSubsystem::VIEWS, operation,
                                std::format("view '{}' names a grading LUT the scene does not hold", view.debug_name),
                                "name a LUT Scene::add_grading_lut() made and did not remove, or none");
        }
    }

    /// The camera of @p slot relative to the frame's origin, in the renderer's clip conventions.
    [[nodiscard]] auto relative_camera(const WorldPoint& world,
                                       const Quaternion& orientation,
                                       const camera::CameraProjection& projection) const -> camera::CameraDescription
    {
        return {.projection = projection,
                .clip = {.depth_range = physics::DepthRange::ZERO_TO_ONE, .reversed_depth = true, .y_axis = camera::NormalizedDeviceYAxis::DOWN},
                .position = world.relative_to(origin),
                .orientation = orientation};
    }

    [[nodiscard]] static auto camera_world(const ViewDescription& description) noexcept -> WorldPoint
    {
        return description.camera_origin + description.camera.position;
    }

    /// The constants of @p slot for this frame (history validity set by the caller).
    void make_constants(ViewSlot& slot,
                        std::uint64_t frame)
    {
        const ViewDescription& view = slot.description;
        const WorldPoint world = camera_world(view);
        const camera::CameraDescription current = relative_camera(world, view.camera.orientation, view.camera.projection);
        const Extent extent = slot.render_extent;
        // Temporal anti-aliasing shifts the samples: clip x, y + jitter × 2 / extent × w moves every point by the jitter (in render pixels),
        // so a pixel center samples the unjittered place (pixel + 0.5) − jitter. Path-traced, capture and shadow views do not jitter.
        const bool jitters = view.anti_aliasing == AntiAliasingMethod::TEMPORAL && !view.path_tracing && !slot.capture && !slot.shadow;
        const std::array<float, 2> jitter = jitters ? temporal_jitter(frame, view.render_scale) : std::array<float, 2>{0.0F, 0.0F};
        Matrix4 jitter_matrix{};
        jitter_matrix.columns[3] = Vector4{.x = 2.0F * jitter[0] / static_cast<float>(extent.width),
                                           .y = 2.0F * jitter[1] / static_cast<float>(extent.height),
                                           .z = 0.0F,
                                           .w = 1.0F};
        const Matrix4 view_projection = jitter_matrix * camera::view_projection_matrix(current);
        const camera::CameraDescription previous = slot.has_previous
                                                       ? relative_camera(slot.previous_camera, slot.previous_orientation, slot.previous_projection)
                                                       : current;
        const physics::Frustum frustum = camera::camera_frustum(view_projection, current.clip);

        GpuView constants{};
        constants.view_projection = matrix_array(view_projection);
        constants.previous_view_projection = matrix_array(camera::view_projection_matrix(previous));
        constants.inverse_view_projection = matrix_array(inverse(view_projection));
        for (std::size_t plane = 0; plane < 6; ++plane)
        {
            constants.planes[plane * 4 + 0] = frustum.planes[plane].normal.x;
            constants.planes[plane * 4 + 1] = frustum.planes[plane].normal.y;
            constants.planes[plane * 4 + 2] = frustum.planes[plane].normal.z;
            constants.planes[plane * 4 + 3] = -frustum.planes[plane].distance;
        }
        constants.camera_position = {current.position.x, current.position.y, current.position.z};
        const float near_plane = std::visit([](const auto& projection) { return projection.near_plane; }, view.camera.projection);
        constants.near_plane = near_plane;
        const Vector3 forward = normalized(gfx::rotate(view.camera.orientation, Vector3{.z = -1.0F}));
        constants.camera_forward = {forward.x, forward.y, forward.z};
        const Vector3 right = normalized(gfx::rotate(view.camera.orientation, Vector3{.x = 1.0F}));
        const Vector3 down = normalized(gfx::rotate(view.camera.orientation, Vector3{.y = -1.0F}));
        constants.camera_right = {right.x, right.y, right.z};
        constants.camera_down = {down.x, down.y, down.z};
        constants.ambient_occlusion_radius = view.ambient_occlusion_radius;
        // Cluster slices: logarithmic in view depth from the near plane (at least 1 cm) to RENDERER_CLUSTER_FAR.
        const auto cluster_near = static_cast<float>(std::max(static_cast<double>(near_plane), 0.01));
        const auto cluster_far = static_cast<float>(std::max(RENDERER_CLUSTER_FAR, static_cast<double>(cluster_near) * 2.0));
        constants.cluster_near = cluster_near;
        constants.cluster_far = cluster_far;
        constants.cluster_scale = static_cast<float>(RENDERER_CLUSTER_SLICES / std::log(static_cast<double>(cluster_far) / cluster_near));
        constants.width = extent.width;
        constants.height = extent.height;
        constants.jitter_x = jitter[0];
        constants.jitter_y = jitter[1];
        constants.hierarchical_depth_levels = hierarchical_depth_levels(extent.width, extent.height);
        // The transparency layers' debug view is the shaded picture to every shader but the composite (render-design.md R12a).
        constants.debug_view = std::to_underlying(view.debug_view == DebugView::TRANSPARENCY_LAYERS ? DebugView::SHADED : view.debug_view);
        constants.ambient = {view.ambient.x, view.ambient.y, view.ambient.z};
        constants.background = {view.background.x, view.background.y, view.background.z};
        constants.exposure = view.exposure;
        constants.frame = static_cast<std::uint32_t>(frame);
        constants.flags = std::holds_alternative<camera::OrthographicProjection>(view.camera.projection) ? GPU_VIEW_ORTHOGRAPHIC : 0U;
        constants.culling = std::to_underlying(view.culling);
        constants.instance_slots = instance_slots;
        constants.light_slots = light_slots;
        constants.tile_columns = (extent.width + RENDERER_IMAGE_WORKGROUP - 1) / RENDERER_IMAGE_WORKGROUP;
        constants.tile_rows = (extent.height + RENDERER_IMAGE_WORKGROUP - 1) / RENDERER_IMAGE_WORKGROUP;
        if (scene.sky().enabled)
        {
            constants.flags |= GPU_VIEW_SKY;
            constants.planet_camera = planet_camera(view);
            constants.reflection_probes = slot.capture ? 0U : scene.reflection_probe_slots();
        }
        if (slot.capture)
        {
            constants.flags |= GPU_VIEW_CAPTURE;
        }
        constants.virtual_texture_table = texture_frame.page_table;
        constants.virtual_texture_sets = texture_frame.sets;
        constants.runtime_virtual_texture_table = runtime_textures != nullptr ? runtime_textures->frame().table : NO_TEXTURE;
        slot.constants = constants;
    }

    // ------------------------------------------------------------------------------------------------- frame passes

    auto declare_inputs(RenderGraph& graph) -> FrameInputs
    {
        const auto import = [&graph](Buffer& buffer)
        {
            ImportedBuffer imported = ImportedBuffer::of(buffer);
            imported.initial_state = ResourceState::SHADER_STORAGE_READ;
            imported.final_state = ResourceState::SHADER_STORAGE_READ;
            return graph.import_buffer(imported);
        };
        FrameInputs inputs{};
        inputs.vertices = import(*vertices);
        inputs.indices = import(*indices);
        inputs.meshes = import(*meshes);
        inputs.materials = import(*materials);
        inputs.instances = import(*instances);
        inputs.lights = import(*lights);
        inputs.ies_tables = import(*ies_tables);
        inputs.grading_luts = import(*grading_luts);
        inputs.trace_pool = trace_pool != nullptr ? import(*trace_pool) : GraphBuffer{};

        // The DFG table: computed by the first frame, sampled ever after.
        ImportedTexture table = ImportedTexture::of(*dfg_table);
        table.initial_state = dfg_ready ? ResourceState::SHADER_SAMPLED_READ : ResourceState::UNDEFINED;
        table.final_state = ResourceState::SHADER_SAMPLED_READ;
        inputs.dfg = graph.import_texture(table);
        if (!dfg_ready)
        {
            struct Table
            {
                GraphTexture table{};
            };
            const Table& computed = graph.add_compute_pass<Table>(
                "renderer: DFG table", [&](PassBuilder& pass, Table& data) { data.table = pass.write(inputs.dfg, ResourceState::COMPUTE_SHADER_STORAGE_WRITE); },
                [this](const Table& data, PassContext& context, ComputeRecorder& recorder)
                {
                    recorder.bind_pipeline(dfg->handle());
                    recorder.push_constants(DfgPush{.table = context.storage_index(data.table).value()});
                    recorder.dispatch(groups(RENDERER_DFG_SIZE, RENDERER_IMAGE_WORKGROUP), groups(RENDERER_DFG_SIZE, RENDERER_IMAGE_WORKGROUP));
                });
            inputs.dfg = computed.table;
            dfg_ready = true;
        }

        // The host pass: this frame's view constants, record uploads and geometry staging, copied from what declare() prepared.
        struct FrameData
        {
            GraphBuffer constants{};
            GraphBuffer uploads{};
            GraphBuffer staging{};
            GraphBuffer trace{};
        };
        const bool geometry = !copies.empty();
        const std::uint64_t constants_size = constant_bytes();
        const FrameData& frame_data = graph.add_host_pass<FrameData>(
            "renderer: frame data",
            [&](PassBuilder& pass, FrameData& data)
            {
                data.constants = pass.write(pass.create_buffer({.size = constants_size, .location = MemoryLocation::HOST_UPLOAD, .debug_name = "renderer: view constants"}),
                                            ResourceState::HOST_WRITE);
                data.uploads = pass.write(pass.create_buffer({.size = description.record_upload_bytes,
                                                              .location = MemoryLocation::HOST_UPLOAD,
                                                              .debug_name = "renderer: record uploads"}),
                                          ResourceState::HOST_WRITE);
                if (geometry)
                {
                    data.staging = pass.write(pass.create_buffer({.size = description.geometry_upload_bytes,
                                                                  .location = MemoryLocation::HOST_UPLOAD,
                                                                  .debug_name = "renderer: geometry staging"}),
                                              ResourceState::HOST_WRITE);
                }
                if (tracing == TraceMethod::SOFTWARE)
                {
                    data.trace = pass.write(pass.create_buffer({.size = TraceSceneBuilder::words_for(description.scene.maximum_instances) * 4,
                                                                .location = MemoryLocation::HOST_UPLOAD,
                                                                .debug_name = "renderer: trace scene"}),
                                            ResourceState::HOST_WRITE);
                }
            },
            [this](const FrameData& data, PassContext& context)
            {
                const std::span<std::byte> constants = context.mapped_memory(data.constants);
                std::memcpy(constants.data(), view_constants.data(), view_constants.size() * sizeof(GpuView));
                std::memcpy(constants.data() + std::size_t{atmosphere_word()} * 4, &atmosphere_constants, sizeof(GpuAtmosphere));
                std::memcpy(constants.data() + std::size_t{probe_word()} * 4, probe_constants.data(), probe_constants.size() * sizeof(GpuReflectionProbe));
                std::memcpy(constants.data() + std::size_t{shadow_word()} * 4, &shadow_constants, sizeof(GpuShadow));
                std::memcpy(constants.data() + (std::size_t{shadow_word()} + RENDERER_SHADOW_WORDS) * 4, cascade_constants.data(),
                            cascade_constants.size() * sizeof(GpuShadowCascade));
                std::byte* const virtual_records = constants.data() + std::size_t{virtual_word()} * 4;
                std::memcpy(virtual_records, &virtual_constants, sizeof(GpuVirtualShadow));
                std::memcpy(virtual_records + sizeof(GpuVirtualShadow), virtual_level_constants.data(),
                            virtual_level_constants.size() * sizeof(GpuVirtualShadowLevel));
                if (!virtual_invalidations.empty())
                {
                    std::memcpy(virtual_records + sizeof(GpuVirtualShadow) + virtual_level_constants.size() * sizeof(GpuVirtualShadowLevel),
                                virtual_invalidations.data(), virtual_invalidations.size() * sizeof(std::array<float, 4>));
                }
                std::memcpy(constants.data() + std::size_t{volume_word()} * 4, volume_constants.data(), volume_constants.size() * sizeof(GpuProbeVolume));
                if (uploads.bytes != 0)
                {
                    std::memcpy(context.mapped_memory(data.uploads).data(), record_staging.data(), uploads.bytes);
                }
                // The trace scene: written when a pass of the frame traces rays (else it has no memory).
                const std::span<std::byte> trace_memory = data.trace.is_valid() ? context.mapped_memory(data.trace) : std::span<std::byte>{};
                if (!trace_memory.empty())
                {
                    const std::span<const std::uint32_t> words = trace_builder.words();
                    std::memcpy(trace_memory.data(), words.data(), words.size_bytes());
                }
                if (data.staging.is_valid() && geometry_bytes != 0)
                {
                    std::memcpy(context.mapped_memory(data.staging).data(), geometry_staging.data(), geometry_bytes);
                }
            });
        inputs.constants = frame_data.constants;

        // The first frame clears the record buffers: slots never written read as dead instances and empty meshes.
        if (!buffers_cleared)
        {
            struct Clear
            {
                GraphBuffer meshes{};
                GraphBuffer materials{};
                GraphBuffer instances{};
                GraphBuffer lights{};
            };
            const Clear& cleared = graph.add_transfer_pass<Clear>(
                "renderer: clear scene records",
                [&](PassBuilder& pass, Clear& data)
                {
                    data.meshes = pass.write(inputs.meshes, ResourceState::TRANSFER_DESTINATION);
                    data.materials = pass.write(inputs.materials, ResourceState::TRANSFER_DESTINATION);
                    data.instances = pass.write(inputs.instances, ResourceState::TRANSFER_DESTINATION);
                    data.lights = pass.write(inputs.lights, ResourceState::TRANSFER_DESTINATION);
                },
                [](const Clear& data, PassContext& context, TransferRecorder& recorder)
                {
                    for (const GraphBuffer buffer : {data.meshes, data.materials, data.instances, data.lights})
                    {
                        recorder.fill_buffer(context.buffer(buffer), 0, WHOLE_SIZE, 0);
                    }
                });
            inputs.meshes = cleared.meshes;
            inputs.materials = cleared.materials;
            inputs.instances = cleared.instances;
            inputs.lights = cleared.lights;
            buffers_cleared = true;
        }

        // Geometry: copies from the staging buffer into the pool.
        if (geometry)
        {
            struct Copy
            {
                GraphBuffer staging{};
                GraphBuffer vertices{};
                GraphBuffer indices{};
                GraphBuffer ies_tables{};
                GraphBuffer grading_luts{};
                GraphBuffer trace_pool{};
            };
            const Copy& copied = graph.add_transfer_pass<Copy>(
                "renderer: geometry upload",
                [&](PassBuilder& pass, Copy& data)
                {
                    data.staging = frame_data.staging;
                    pass.read(data.staging, ResourceState::TRANSFER_SOURCE);
                    data.vertices = vertex_regions.empty() ? inputs.vertices : pass.write(inputs.vertices, ResourceState::TRANSFER_DESTINATION);
                    data.indices = index_regions.empty() ? inputs.indices : pass.write(inputs.indices, ResourceState::TRANSFER_DESTINATION);
                    data.ies_tables = ies_regions.empty() ? inputs.ies_tables : pass.write(inputs.ies_tables, ResourceState::TRANSFER_DESTINATION);
                    data.grading_luts = grading_regions.empty() ? inputs.grading_luts : pass.write(inputs.grading_luts, ResourceState::TRANSFER_DESTINATION);
                    data.trace_pool = trace_regions.empty() ? inputs.trace_pool : pass.write(inputs.trace_pool, ResourceState::TRANSFER_DESTINATION);
                },
                [this](const Copy& data, PassContext& context, TransferRecorder& recorder)
                {
                    if (!vertex_regions.empty())
                    {
                        recorder.copy_buffer(context.buffer(data.staging), context.buffer(data.vertices), vertex_regions);
                    }
                    if (!index_regions.empty())
                    {
                        recorder.copy_buffer(context.buffer(data.staging), context.buffer(data.indices), index_regions);
                    }
                    if (!ies_regions.empty())
                    {
                        recorder.copy_buffer(context.buffer(data.staging), context.buffer(data.ies_tables), ies_regions);
                    }
                    if (!grading_regions.empty())
                    {
                        recorder.copy_buffer(context.buffer(data.staging), context.buffer(data.grading_luts), grading_regions);
                    }
                    if (!trace_regions.empty())
                    {
                        recorder.copy_buffer(context.buffer(data.staging), context.buffer(data.trace_pool), trace_regions);
                    }
                });
            inputs.vertices = copied.vertices;
            inputs.indices = copied.indices;
            inputs.ies_tables = copied.ies_tables;
            inputs.grading_luts = copied.grading_luts;
            inputs.trace_pool = copied.trace_pool;
        }
        trace = {.method = tracing,
                 .scene = frame_data.trace,
                 .pool = inputs.trace_pool,
                 .vertices = inputs.vertices,
                 .indices = inputs.indices,
                 .instances = inputs.instances,
                 .instance_count = tracing != TraceMethod::NONE ? static_cast<std::uint32_t>(trace_instances.size()) : 0U};
        if (tracing == TraceMethod::HARDWARE)
        {
            trace.structure = declare_acceleration_structures(graph, inputs.vertices, inputs.indices);
            trace.structure_index = top_levels[top_level_current].structure->bindless_index();
        }

        // Records: scattered from the upload table into the GPU scene (always declared: a steady topology).
        struct Scatter
        {
            GraphBuffer uploads{};
            GraphBuffer meshes{};
            GraphBuffer materials{};
            GraphBuffer instances{};
            GraphBuffer lights{};
        };
        const Scatter& scattered = graph.add_compute_pass<Scatter>(
            "renderer: scene records",
            [&](PassBuilder& pass, Scatter& data)
            {
                data.uploads = frame_data.uploads;
                pass.read(data.uploads, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                data.meshes = pass.read_write(inputs.meshes, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.materials = pass.read_write(inputs.materials, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.instances = pass.read_write(inputs.instances, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.lights = pass.read_write(inputs.lights, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
            },
            [this](const Scatter& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(scatter->handle());
                const std::uint32_t upload = context.storage_index(data.uploads).value();
                const auto dispatch = [&](GraphBuffer destination, std::uint32_t word, std::uint32_t count, std::uint32_t record_words)
                {
                    if (count == 0)
                    {
                        return;
                    }
                    recorder.push_constants(ScatterPush{.upload = upload,
                                                        .upload_word = word,
                                                        .destination = context.storage_index(destination).value(),
                                                        .record_words = record_words,
                                                        .count = count});
                    recorder.dispatch(groups(count * record_words, RENDERER_CULLING_WORKGROUP));
                };
                dispatch(data.meshes, uploads.mesh_word, uploads.mesh_count, RENDERER_MESH_WORDS);
                dispatch(data.materials, uploads.material_word, uploads.material_count, RENDERER_MATERIAL_WORDS);
                dispatch(data.instances, uploads.instance_word, uploads.instance_count, RENDERER_INSTANCE_WORDS);
                dispatch(data.lights, uploads.light_word, uploads.light_count, RENDERER_LIGHT_WORDS);
            });
        inputs.meshes = scattered.meshes;
        inputs.materials = scattered.materials;
        inputs.instances = scattered.instances;
        inputs.lights = scattered.lights;
        return inputs;
    }

    // ------------------------------------------------------------------------------------------------- the sky

    /// The sky's frame passes: the atmosphere's tables when its parameters changed, the environment captured around the camera of
    /// view @p environment_view when the sky or that camera changed (its mip levels, prefiltered levels and irradiance), and the
    /// imports of the probes' cubes.
    auto declare_sky(RenderGraph& graph,
                     const FrameInputs& inputs,
                     std::optional<std::size_t> environment_view) -> SkyInputs
    {
        SkyInputs sky{};
        sky.enabled = true;
        sky.physical = (atmosphere_constants.flags & GPU_SKY_ATMOSPHERE) != 0;
        const auto import_texture = [&graph](Image& image, bool written)
        {
            ImportedTexture imported = ImportedTexture::of(image);
            imported.initial_state = written ? ResourceState::SHADER_SAMPLED_READ : ResourceState::UNDEFINED;
            imported.final_state = ResourceState::SHADER_SAMPLED_READ;
            return graph.import_texture(imported);
        };
        const std::uint32_t sky_word = atmosphere_word();

        // A pass of the atmosphere shader writing @p destination (sampling up to two tables).
        struct AtmospherePass
        {
            GraphBuffer constants{};
            GraphTexture transmittance{};
            GraphTexture multiple_scattering{};
            GraphTexture destination{};
            AtmosphereMode mode{AtmosphereMode::TRANSMITTANCE};
            std::uint32_t view_word{0};
            std::uint32_t width{0};
            std::uint32_t height{0};
            std::uint32_t layers{1};
        };
        const auto atmosphere_pass = [&](std::string_view name, AtmosphereMode mode, GraphTexture transmittance, GraphTexture multiple_scattering,
                                         GraphTexture destination, TextureRange range, std::uint32_t view_word, std::uint32_t width, std::uint32_t height,
                                         std::uint32_t layers) -> GraphTexture
        {
            const AtmospherePass& made = graph.add_compute_pass<AtmospherePass>(
                name,
                [&](PassBuilder& pass, AtmospherePass& data)
                {
                    data.mode = mode;
                    data.view_word = view_word;
                    data.width = width;
                    data.height = height;
                    data.layers = layers;
                    data.constants = inputs.constants;
                    pass.read(inputs.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    if (transmittance.is_valid())
                    {
                        data.transmittance = transmittance;
                        pass.read(transmittance, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    }
                    if (multiple_scattering.is_valid())
                    {
                        data.multiple_scattering = multiple_scattering;
                        pass.read(multiple_scattering, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    }
                    data.destination = pass.write(destination, ResourceState::COMPUTE_SHADER_STORAGE_WRITE, range);
                },
                [this, sky_word](const AtmospherePass& data, PassContext& context, ComputeRecorder& recorder)
                {
                    recorder.bind_pipeline(atmosphere->handle());
                    recorder.push_constants(AtmospherePush{
                        .mode = std::to_underlying(data.mode),
                        .constants = context.storage_index(data.constants).value(),
                        .atmosphere_word = sky_word,
                        .view_word = data.view_word,
                        .transmittance = data.transmittance.is_valid() ? context.sampled_index(data.transmittance).value() : 0U,
                        .multiple_scattering = data.multiple_scattering.is_valid() ? context.sampled_index(data.multiple_scattering).value() : 0U,
                        .destination = context.storage_index(data.destination).value(),
                        .width = data.width,
                        .height = data.height});
                    recorder.dispatch(groups(data.width, RENDERER_IMAGE_WORKGROUP), groups(data.height, RENDERER_IMAGE_WORKGROUP), data.layers);
                });
            return made.destination;
        };

        // The atmosphere's tables: transmittance, then multiple scattering from it.
        if (sky.physical)
        {
            sky.transmittance = import_texture(*transmittance_table, tables_valid);
            sky.multiple_scattering = import_texture(*multiple_scattering_table, tables_valid);
            if (!tables_valid || !same_atmosphere(tables_key, atmosphere_constants))
            {
                sky.transmittance = atmosphere_pass("renderer: transmittance table", AtmosphereMode::TRANSMITTANCE, {}, {}, sky.transmittance,
                                                    TextureRange::all(), 0, RENDERER_TRANSMITTANCE_WIDTH, RENDERER_TRANSMITTANCE_HEIGHT, 1);
                sky.multiple_scattering = atmosphere_pass("renderer: multiple-scattering table", AtmosphereMode::MULTIPLE_SCATTERING, sky.transmittance, {},
                                                          sky.multiple_scattering, TextureRange::all(), 0, RENDERER_MULTIPLE_SCATTERING_SIZE,
                                                          RENDERER_MULTIPLE_SCATTERING_SIZE, 1);
                tables_valid = true;
                tables_key = atmosphere_constants;
                statistics.atmosphere_tables_computed = true;
            }
        }

        // The environment around the first view's camera: level 0 captured, the levels below averaged, prefiltered, projected.
        sky.environment = import_texture(*environment_cube, environment_images_written);
        sky.specular = import_texture(*specular_cube, environment_images_written);
        ImportedBuffer irradiance_import = ImportedBuffer::of(*irradiance_buffer);
        irradiance_import.initial_state = environment_images_written ? ResourceState::SHADER_STORAGE_READ : ResourceState::UNDEFINED;
        irradiance_import.final_state = ResourceState::SHADER_STORAGE_READ;
        sky.irradiance = graph.import_buffer(irradiance_import);
        if (environment_view)
        {
            const std::array<float, 3> camera = planet_camera(views[*environment_view].description);
            if (!environment_valid || std::memcmp(&environment_key, &atmosphere_constants, sizeof(GpuAtmosphere)) != 0 || camera != environment_camera)
            {
                sky.environment = atmosphere_pass("renderer: environment capture", AtmosphereMode::ENVIRONMENT, sky.transmittance, sky.multiple_scattering,
                                                  sky.environment, TextureRange::mip(0), static_cast<std::uint32_t>(*environment_view * RENDERER_VIEW_WORDS),
                                                  RENDERER_ENVIRONMENT_SIZE, RENDERER_ENVIRONMENT_SIZE, 6);
                sky.environment = cube_levels(graph, sky.environment, RENDERER_ENVIRONMENT_SIZE, RENDERER_ENVIRONMENT_LEVELS, 0, environment_level_names);
                sky.specular = prefilter_pass(graph, "renderer: environment prefilter", sky.environment, sky.specular, RENDERER_ENVIRONMENT_SIZE,
                                              RENDERER_ENVIRONMENT_LEVELS, 0);
                sky.irradiance = irradiance_pass(graph, sky.environment, sky.irradiance);
                environment_valid = true;
                environment_key = atmosphere_constants;
                environment_camera = camera;
                statistics.environment_captured = true;
            }
        }

        // The probes' cubes.
        sky.probe_captures = import_texture(*probe_captures, probe_images_written);
        sky.probes = import_texture(*probe_cubes, probe_images_written);
        if (!probe_images_written)
        {
            // Before the first frame that drew with the sky the array holds nothing: cleared, so that the shading may read every
            // layer (it uses only the captured probes' layers).
            struct Clear
            {
                GraphTexture probes{};
            };
            const Clear& cleared = graph.add_compute_pass<Clear>(
                "renderer: reflection probes cleared",
                [&](PassBuilder& pass, Clear& data) { data.probes = pass.write(sky.probes, ResourceState::TRANSFER_DESTINATION, TextureRange::all()); },
                [](const Clear& data, PassContext& context, ComputeRecorder& recorder)
                { recorder.clear_color_image(context.image(data.probes), ImageLayout::TRANSFER_DESTINATION, {0.0F, 0.0F, 0.0F, 0.0F}); });
            sky.probes = cleared.probes;
        }
        return sky;
    }

    /// The layers [@p first_layer, @p first_layer + 6) of level @p level of a cube array.
    [[nodiscard]] static constexpr auto cube_range(std::uint32_t level,
                                                   std::uint32_t first_layer) noexcept -> TextureRange
    {
        return {.base_mip_level = level, .mip_level_count = 1, .base_array_layer = first_layer, .array_layer_count = 6};
    }

    /// The levels 1 to @p levels − 1 of the cube at layer @p first_layer of @p cube (@p size texels across at level 0), each the
    /// mean of the level above: one pass per level.
    auto cube_levels(RenderGraph& graph,
                     GraphTexture cube,
                     std::uint32_t size,
                     std::uint32_t levels,
                     std::uint32_t first_layer,
                     const std::vector<std::string>& names) -> GraphTexture
    {
        struct Level
        {
            GraphTexture source{};
            GraphTexture destination{};
            std::uint32_t level{0};
            std::uint32_t first_layer{0};
            std::uint32_t size{0};
        };
        for (std::uint32_t level = 1; level < levels; ++level)
        {
            const Level& made = graph.add_compute_pass<Level>(
                names[level],
                [&](PassBuilder& pass, Level& data)
                {
                    data.level = level;
                    data.first_layer = first_layer;
                    data.size = std::max(size >> level, 1U);
                    data.source = cube;
                    pass.read(cube, ResourceState::COMPUTE_SHADER_SAMPLED_READ, cube_range(level - 1, first_layer));
                    data.destination = pass.write(cube, ResourceState::COMPUTE_SHADER_STORAGE_WRITE, cube_range(level, first_layer));
                },
                [this](const Level& data, PassContext& context, ComputeRecorder& recorder)
                {
                    recorder.bind_pipeline(environment->handle());
                    recorder.push_constants(EnvironmentPush{.mode = std::to_underlying(EnvironmentMode::DOWNSAMPLE),
                                                            .source = context.sampled_index(data.source, TextureRange::mip(data.level - 1)).value(),
                                                            .destination = context.storage_index(data.destination, data.level).value(),
                                                            .first_layer = data.first_layer,
                                                            .size = data.size,
                                                            .level = data.level});
                    recorder.dispatch(groups(data.size, RENDERER_IMAGE_WORKGROUP), groups(data.size, RENDERER_IMAGE_WORKGROUP), 6);
                });
            cube = made.destination;
        }
        return cube;
    }

    /// The prefiltered levels (RENDERER_SPECULAR_LEVELS, roughness level / (levels − 1)) of the cube at layer @p first_layer of
    /// @p source (@p size texels across at level 0, @p source_levels levels) into @p destination (same size, same layers).
    auto prefilter_pass(RenderGraph& graph,
                        std::string_view name,
                        GraphTexture source,
                        GraphTexture destination,
                        std::uint32_t size,
                        std::uint32_t source_levels,
                        std::uint32_t first_layer) -> GraphTexture
    {
        struct Prefilter
        {
            GraphTexture source{};
            GraphTexture destination{};
            std::uint32_t size{0};
            std::uint32_t source_levels{0};
            std::uint32_t first_layer{0};
        };
        const Prefilter& made = graph.add_compute_pass<Prefilter>(
            name,
            [&](PassBuilder& pass, Prefilter& data)
            {
                data.size = size;
                data.source_levels = source_levels;
                data.first_layer = first_layer;
                data.source = source;
                pass.read(source, ResourceState::COMPUTE_SHADER_SAMPLED_READ,
                          {.base_mip_level = 0, .mip_level_count = source_levels, .base_array_layer = first_layer, .array_layer_count = 6});
                data.destination = pass.write(destination, ResourceState::COMPUTE_SHADER_STORAGE_WRITE,
                                              {.base_mip_level = 0, .mip_level_count = RENDERER_SPECULAR_LEVELS, .base_array_layer = first_layer,
                                               .array_layer_count = 6});
            },
            [this](const Prefilter& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(environment->handle());
                const std::uint32_t source_index = context.sampled_index(data.source, TextureRange::all()).value();
                for (std::uint32_t level = 0; level < RENDERER_SPECULAR_LEVELS; ++level)
                {
                    const std::uint32_t level_size = std::max(data.size >> level, 1U);
                    recorder.push_constants(EnvironmentPush{.mode = std::to_underlying(EnvironmentMode::PREFILTER),
                                                            .source = source_index,
                                                            .destination = context.storage_index(data.destination, level).value(),
                                                            .first_layer = data.first_layer,
                                                            .source_size = data.size,
                                                            .source_levels = data.source_levels,
                                                            .size = level_size,
                                                            .level = level,
                                                            .roughness_levels = RENDERER_SPECULAR_LEVELS});
                    recorder.dispatch(groups(level_size, RENDERER_IMAGE_WORKGROUP), groups(level_size, RENDERER_IMAGE_WORKGROUP), 6);
                }
            });
        return made.destination;
    }

    /// The irradiance of the environment cube @p environment into @p irradiance (spherical harmonics).
    auto irradiance_pass(RenderGraph& graph,
                         GraphTexture source,
                         GraphBuffer destination) -> GraphBuffer
    {
        struct Irradiance
        {
            GraphTexture source{};
            GraphBuffer destination{};
        };
        const Irradiance& made = graph.add_compute_pass<Irradiance>(
            "renderer: environment irradiance",
            [&](PassBuilder& pass, Irradiance& data)
            {
                data.source = source;
                pass.read(source, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::mip(RENDERER_IRRADIANCE_LEVEL));
                data.destination = pass.write(destination, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
            },
            [this](const Irradiance& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(irradiance->handle());
                recorder.push_constants(IrradiancePush{.source = context.sampled_index(data.source, TextureRange::mip(RENDERER_IRRADIANCE_LEVEL)).value(),
                                                       .size = RENDERER_ENVIRONMENT_SIZE,
                                                       .destination = context.storage_index(data.destination).value()});
                recorder.dispatch(1);
            });
        return made.destination;
    }

    /// Stores the six capture views' colors into probe slot @p probe's cube, then its levels and its prefiltered levels.
    auto store_probe(RenderGraph& graph,
                     SkyInputs& sky,
                     std::uint32_t probe) -> void
    {
        struct Store
        {
            std::array<GraphTexture, CAPTURE_FACES> colors{};
            GraphTexture destination{};
            std::uint32_t first_layer{0};
        };
        const std::uint32_t first_layer = probe * 6;
        const Store& stored = graph.add_compute_pass<Store>(
            "renderer: reflection probe store",
            [&](PassBuilder& pass, Store& data)
            {
                data.first_layer = first_layer;
                for (std::uint32_t face = 0; face < CAPTURE_FACES; ++face)
                {
                    data.colors[face] = views[description.maximum_views + face].outputs.color;
                    pass.read(data.colors[face], ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                }
                data.destination = pass.write(sky.probe_captures, ResourceState::COMPUTE_SHADER_STORAGE_WRITE, cube_range(0, first_layer));
            },
            [this](const Store& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(environment->handle());
                for (std::uint32_t face = 0; face < CAPTURE_FACES; ++face)
                {
                    recorder.push_constants(EnvironmentPush{.mode = std::to_underlying(EnvironmentMode::STORE),
                                                            .source = context.sampled_index(data.colors[face]).value(),
                                                            .destination = context.storage_index(data.destination, 0).value(),
                                                            .first_layer = data.first_layer,
                                                            .size = RENDERER_REFLECTION_PROBE_SIZE,
                                                            .face = face});
                    recorder.dispatch(groups(RENDERER_REFLECTION_PROBE_SIZE, RENDERER_IMAGE_WORKGROUP), groups(RENDERER_REFLECTION_PROBE_SIZE, RENDERER_IMAGE_WORKGROUP));
                }
            });
        sky.probe_captures = cube_levels(graph, stored.destination, RENDERER_REFLECTION_PROBE_SIZE, RENDERER_REFLECTION_PROBE_LEVELS, first_layer,
                                         probe_level_names);
        sky.probes = prefilter_pass(graph, "renderer: reflection probe prefilter", sky.probe_captures, sky.probes, RENDERER_REFLECTION_PROBE_SIZE,
                                    RENDERER_REFLECTION_PROBE_LEVELS, first_layer);
    }

    /// Makes the capture views look from probe slot @p probe's position.
    void aim_capture_views(std::uint32_t probe)
    {
        const WorldPoint& position = scene.reflection_probe_position(probe);
        for (std::uint32_t face = 0; face < CAPTURE_FACES; ++face)
        {
            ViewSlot& slot = views[description.maximum_views + face];
            slot.description.camera = {.projection = camera::PerspectiveProjection{.vertical_field_of_view = std::numbers::pi_v<float> / 2.0F,
                                                                                   .aspect_ratio = 1.0F,
                                                                                   .near_plane = CAPTURE_NEAR_PLANE,
                                                                                   .far_plane = CAPTURE_FAR_PLANE},
                                       .orientation = face_orientation(face)};
            slot.description.camera_origin = position;
            slot.has_previous = false;
        }
    }

    /// A culling pass (mode CULL_SINGLE, CULL_FIRST_PHASE or CULL_SECOND_PHASE) writing new draw records.
    struct CullResult
    {
        GraphBuffer draws{};
        GraphBuffer counters{};
        GraphBuffer bits{};
    };

    auto cull_pass(RenderGraph& graph,
                   ViewSlot& slot,
                   const FrameInputs& inputs,
                   std::uint32_t mode,
                   GraphBuffer counters,
                   GraphBuffer previous_bits,
                   GraphBuffer current_bits,
                   GraphTexture pyramid) -> CullResult
    {
        struct Cull
        {
            FrameInputs inputs{};
            GraphBuffer draws{};
            GraphBuffer counters{};
            GraphBuffer previous_bits{};
            GraphBuffer current_bits{};
            GraphTexture pyramid{};
            std::uint32_t mode{0};
            std::uint32_t view_word{0};
        };
        const std::string_view name = slot.names[std::to_underlying(mode == CULL_SECOND_PHASE ? ViewName::CULL_SECOND : ViewName::CULL)];
        const auto view_word = static_cast<std::uint32_t>(static_cast<std::size_t>(&slot - views.data()) * RENDERER_VIEW_WORDS);
        const Cull& made = graph.add_compute_pass<Cull>(
            name,
            [&](PassBuilder& pass, Cull& data)
            {
                data.inputs = inputs;
                data.mode = mode;
                data.view_word = view_word;
                pass.read(inputs.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(inputs.instances, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(inputs.meshes, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(inputs.materials, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                if (previous_bits.is_valid())
                {
                    data.previous_bits = previous_bits;
                    pass.read(previous_bits, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                if (current_bits.is_valid())
                {
                    data.current_bits = pass.read_write(current_bits, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                }
                if (pyramid.is_valid())
                {
                    data.pyramid = pyramid;
                    pass.read(pyramid, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::all());
                }
                data.counters = pass.read_write(counters, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.draws = pass.write(pass.create_buffer({.size = std::uint64_t{RENDERER_DRAW_LISTS + RENDERER_TRANSPARENT_LISTS} *
                                                                       description.scene.maximum_instances * DRAW_BYTES,
                                                            .debug_name = "renderer: draws"}),
                                        ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
            },
            [this](const Cull& data, PassContext& context, ComputeRecorder& recorder)
            {
                if (instance_slots == 0)
                {
                    return;
                }
                recorder.bind_pipeline(cull->handle());
                recorder.push_constants(CullPush{.constants = context.storage_index(data.inputs.constants).value(),
                                                 .view_word = data.view_word,
                                                 .instances = context.storage_index(data.inputs.instances).value(),
                                                 .meshes = context.storage_index(data.inputs.meshes).value(),
                                                 .draws = context.storage_index(data.draws).value(),
                                                 .counters = context.storage_index(data.counters).value(),
                                                 .previous_bits = data.previous_bits.is_valid() ? context.storage_index(data.previous_bits).value() : 0U,
                                                 .current_bits = data.current_bits.is_valid() ? context.storage_index(data.current_bits).value() : 0U,
                                                 .depth = data.pyramid.is_valid() ? context.sampled_index(data.pyramid, TextureRange::all()).value() : 0U,
                                                 .mode = data.mode,
                                                 .materials = context.storage_index(data.inputs.materials).value(),
                                                 .list_capacity = description.scene.maximum_instances});
                recorder.dispatch(groups(instance_slots, RENDERER_CULLING_WORKGROUP));
            });
        return {.draws = made.draws, .counters = made.counters, .bits = made.current_bits};
    }

    struct VisibilityTargets
    {
        GraphTexture visibility{};
        GraphTexture depth{};
    };

    /// A view's virtualized geometry this frame: the selection's candidates, the lists the culling fills (indirect draws, then
    /// entries), the clusters the first phase retries, the first phase's dispatch.
    struct GeometryBuffers
    {
        GraphBuffer candidates{};
        GraphBuffer lists{};
        GraphBuffer retry{};
        GraphBuffer arguments{};
        GraphBuffer counters{};
    };

    /// The clusters a visibility pass draws: phase @p phase's lists.
    struct GeometryDraws
    {
        GraphBuffer candidates{};
        GraphBuffer lists{};
        std::uint32_t phase{0};
    };

    /// The visibility pass drawing @p draws (count at word @p counter of @p counters), and @p geometry's clusters, into new targets,
    /// or into @p keep's.
    auto visibility_pass(RenderGraph& graph,
                         ViewSlot& slot,
                         const FrameInputs& inputs,
                         GraphBuffer draws,
                         GraphBuffer counters,
                         std::uint32_t first_counter,
                         std::optional<VisibilityTargets> keep,
                         std::optional<GeometryDraws> geometry = std::nullopt) -> VisibilityTargets
    {
        struct Visibility
        {
            FrameInputs inputs{};
            GraphBuffer draws{};
            GraphBuffer counters{};
            VisibilityTargets targets{};
            std::optional<GeometryDraws> geometry{};
            std::uint32_t counter{0};
            std::uint32_t view_word{0};
            Extent area{};
        };
        // Images at the view's extent (render-design.md A13: a render scale changes no image); rasterized within the render extent.
        const Extent extent = slot.render_extent;
        const TextureSize size = TextureSize::absolute(slot.description.extent.width, slot.description.extent.height);
        const std::string_view name = slot.names[std::to_underlying(keep ? ViewName::VISIBILITY_SECOND : ViewName::VISIBILITY)];
        const auto view_word = static_cast<std::uint32_t>(static_cast<std::size_t>(&slot - views.data()) * RENDERER_VIEW_WORDS);
        const Visibility& made = graph.add_raster_pass<Visibility>(
            name,
            [&](PassBuilder& pass, Visibility& data)
            {
                data.inputs = inputs;
                data.counter = first_counter;
                data.view_word = view_word;
                data.area = extent;
                data.draws = draws;
                data.counters = counters;
                pass.read(draws, ResourceState::INDIRECT_ARGUMENT);
                pass.read(counters, ResourceState::INDIRECT_ARGUMENT);
                pass.read(inputs.constants, ResourceState::VERTEX_SHADER_STORAGE_READ);
                pass.read(inputs.instances, ResourceState::VERTEX_SHADER_STORAGE_READ);
                pass.read(inputs.vertices, ResourceState::VERTEX_SHADER_STORAGE_READ);
                pass.read(inputs.materials, ResourceState::SHADER_STORAGE_READ);
                pass.read(inputs.indices, ResourceState::INDEX_BUFFER);
                if (geometry)
                {
                    // Read by the vertex shader, or by the mesh shader (any shader stage).
                    const ResourceState read = geometry_mesh_visibility[0] ? ResourceState::SHADER_STORAGE_READ : ResourceState::VERTEX_SHADER_STORAGE_READ;
                    data.geometry = geometry;
                    pass.read(geometry->lists, ResourceState::INDIRECT_ARGUMENT);
                    pass.read(geometry->lists, read);
                    pass.read(geometry->candidates, read);
                    if (geometry_mesh_visibility[0])
                    {
                        pass.read(inputs.constants, ResourceState::SHADER_STORAGE_READ);
                        pass.read(inputs.instances, ResourceState::SHADER_STORAGE_READ);
                    }
                }
                if (keep)
                {
                    data.targets.visibility = pass.color_attachment(keep->visibility, 0, Load::keep());
                    data.targets.depth = pass.depth_attachment(keep->depth, Load::keep());
                }
                else
                {
                    data.targets.visibility = pass.color_attachment(
                        pass.create_texture({.format = RENDERER_VISIBILITY_FORMAT, .size = size, .debug_name = "renderer: visibility"}), 0,
                        Load::clear({0.0F, 0.0F, 0.0F, 0.0F}));
                    data.targets.depth = pass.depth_attachment(pass.create_texture({.format = RENDERER_DEPTH_FORMAT, .size = size, .debug_name = "renderer: depth"}),
                                                               Load::clear_depth(0.0F));
                }
            },
            [this](const Visibility& data, PassContext& context, RenderingCommands& commands)
            {
                set_render_area(commands, data.area);
                if (instance_slots == 0)
                {
                    return;
                }
                commands.bind_index_buffer(context.buffer(data.inputs.indices), 0, IndexType::UNSIGNED_INTEGER_32);
                const VisibilityPush push{.constants = context.storage_index(data.inputs.constants).value(),
                                          .view_word = data.view_word,
                                          .instances = context.storage_index(data.inputs.instances).value(),
                                          .vertices = context.storage_index(data.inputs.vertices).value(),
                                          .materials = context.storage_index(data.inputs.materials).value()};
                // One draw per list (each its pipeline: culled or not, alpha-tested or not), its count from the culling.
                const std::uint64_t list_bytes = std::uint64_t{description.scene.maximum_instances} * DRAW_BYTES;
                for (std::uint32_t list = 0; list < RENDERER_DRAW_LISTS; ++list)
                {
                    commands.bind_pipeline(visibility[list]->handle());
                    commands.push_constants(push);
                    commands.draw_indexed_indirect_count(
                        {.buffer = context.buffer(data.draws), .offset = list * list_bytes, .draw_count = instance_slots, .stride = static_cast<std::uint32_t>(DRAW_BYTES)},
                        {.buffer = context.buffer(data.counters), .offset = std::uint64_t{data.counter + list} * 4, .maximum_draw_count = instance_slots});
                }
                // The clusters of virtualized geometry: per list one draw, an instance per cluster.
                if (data.geometry)
                {
                    const GeometryVisibilityPush geometry_push{.constants = push.constants,
                                                               .view_word = push.view_word,
                                                               .instances = push.instances,
                                                               .candidates = context.storage_index(data.geometry->candidates).value(),
                                                               .materials = push.materials,
                                                               .lists = context.storage_index(data.geometry->lists).value()};
                    for (std::uint32_t list = 0; list < RENDERER_DRAW_LISTS; ++list)
                    {
                        const std::uint32_t phase_list = data.geometry->phase * RENDERER_DRAW_LISTS + list;
                        if (geometry_mesh_visibility[list])
                        {
                            // A workgroup per cluster: the list's mesh tasks.
                            commands.bind_pipeline(geometry_mesh_visibility[list]->handle());
                            commands.push_constants(GeometryMeshPush{.constants = geometry_push.constants,
                                                                     .view_word = geometry_push.view_word,
                                                                     .instances = geometry_push.instances,
                                                                     .candidates = geometry_push.candidates,
                                                                     .materials = geometry_push.materials,
                                                                     .lists = geometry_push.lists,
                                                                     .list = phase_list});
                            commands.draw_mesh_tasks_indirect({.buffer = context.buffer(data.geometry->lists),
                                                               .offset = (std::uint64_t{RENDERER_GEOMETRY_MESH_TASKS_WORD} + std::uint64_t{phase_list} * 4) * 4,
                                                               .draw_count = 1,
                                                               .stride = 16});
                            continue;
                        }
                        commands.bind_pipeline(geometry_visibility[list]->handle());
                        commands.push_constants(geometry_push);
                        commands.draw_indirect({.buffer = context.buffer(data.geometry->lists), .offset = std::uint64_t{phase_list} * 16, .draw_count = 1, .stride = 16});
                    }
                }
            });
        return made.targets;
    }

    /// The view's geometry buffers cleared, the source's selection, and the first phase's dispatch over its candidates.
    auto declare_geometry_selection(RenderGraph& graph,
                                    ViewSlot& slot,
                                    const FrameInputs& inputs,
                                    GraphBuffer counters) -> GeometryBuffers
    {
        struct Clear
        {
            GraphBuffer candidates{};
            GraphBuffer lists{};
            GraphBuffer retry{};
        };
        const std::uint32_t capacity = description.maximum_geometry_candidates;
        const Clear& cleared = graph.add_compute_pass<Clear>(
            slot.names[std::to_underlying(ViewName::GEOMETRY_CLEAR)],
            [&](PassBuilder& pass, Clear& data)
            {
                data.candidates = pass.write(
                    pass.create_buffer({.size = (std::uint64_t{RENDERER_CANDIDATE_HEADER_WORDS} + std::uint64_t{capacity} * RENDERER_GEOMETRY_CLUSTER_WORDS) * 4,
                                        .debug_name = "renderer: cluster candidates"}),
                    ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                data.lists = pass.write(
                    pass.create_buffer({.size = (std::uint64_t{RENDERER_GEOMETRY_LIST_HEADER_WORDS} + std::uint64_t{RENDERER_DRAW_LISTS + 1} * capacity) * 4,
                                        .debug_name = "renderer: cluster lists"}),
                    ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                data.retry = pass.write(pass.create_buffer({.size = (std::uint64_t{RENDERER_GEOMETRY_RETRY_HEADER_WORDS} + capacity) * 4,
                                                            .debug_name = "renderer: retried clusters"}),
                                        ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
            },
            [this, capacity](const Clear& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(geometry_cull->handle());
                recorder.push_constants(GeometryCullPush{.candidates = context.storage_index(data.candidates).value(),
                                                         .lists = context.storage_index(data.lists).value(),
                                                         .retry = context.storage_index(data.retry).value(),
                                                         .mode = GEOMETRY_CULL_CLEAR,
                                                         .capacity = capacity,
                                                         .cluster_triangles = description.cluster_triangles});
                recorder.dispatch(1);
            });

        // The source's selection for this view, from its camera.
        const ViewDescription& view = slot.description;
        const auto view_word = static_cast<std::uint32_t>(static_cast<std::size_t>(&slot - views.data()) * RENDERER_VIEW_WORDS);
        const float cotangent = std::visit(
            []<class Projection>(const Projection& projection)
            {
                if constexpr (std::same_as<Projection, camera::PerspectiveProjection>)
                {
                    return 1.0F / std::tan(projection.vertical_field_of_view * 0.5F);
                }
                else
                {
                    return 1.0F; // orthographic: chosen as a 90° perspective would (render-design.md §E R8)
                }
            },
            view.camera.projection);
        const VirtualGeometrySelection selection{
            .constants = inputs.constants,
            .instances = inputs.instances,
            .meshes = inputs.meshes,
            .candidates = cleared.candidates,
            .view_word = view_word,
            .instance_slots = instance_slots,
            .capacity = capacity,
            .view_height = slot.render_extent.height,
            .lod_scale = cotangent * static_cast<float>(slot.render_extent.height) * 0.5F / std::max(view.geometry_pixel_error, 1.0e-3F),
            .near_distance = std::max(slot.constants.near_plane, 1.0e-3F),
            .frame = graph.frame(),
            .name = slot.name};
        const GraphBuffer selected = geometry_source->declare_selection(graph, selection);

        // The first phase's dispatch over the kept candidates.
        struct Arguments
        {
            GraphBuffer candidates{};
            GraphBuffer arguments{};
            GraphBuffer counters{};
        };
        const Arguments& argued = graph.add_compute_pass<Arguments>(
            slot.names[std::to_underlying(ViewName::GEOMETRY_ARGUMENTS)],
            [&](PassBuilder& pass, Arguments& data)
            {
                data.candidates = selected;
                pass.read(selected, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                data.arguments = pass.write(pass.create_buffer({.size = 16, .debug_name = "renderer: cluster culling dispatch"}),
                                            ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                data.counters = pass.read_write(counters, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
            },
            [this, capacity](const Arguments& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(geometry_cull->handle());
                recorder.push_constants(GeometryCullPush{.candidates = context.storage_index(data.candidates).value(),
                                                         .arguments = context.storage_index(data.arguments).value(),
                                                         .counters = context.storage_index(data.counters).value(),
                                                         .mode = GEOMETRY_CULL_ARGUMENTS,
                                                         .capacity = capacity});
                recorder.dispatch(1);
            });
        return {.candidates = selected, .lists = cleared.lists, .retry = cleared.retry, .arguments = argued.arguments, .counters = argued.counters};
    }

    /// Whether the software rasterizer draws @p slot's small clusters (user views; not shadow cascades nor a probe's faces).
    [[nodiscard]] auto software_rasterized(const ViewSlot& slot) const -> bool
    {
        return geometry_raster != nullptr && !slot.capture && !slot.shadow;
    }

    /// The software rasterizer's passes over @p geometry's software list (render-design.md R8c): its raster buffer cleared, the
    /// depths (and, with 32-bit atomics, the payloads where they won) rasterized, then merged into @p targets through the depth test.
    auto software_rasterizer_passes(RenderGraph& graph,
                                    ViewSlot& slot,
                                    const FrameInputs& inputs,
                                    const GeometryBuffers& geometry,
                                    VisibilityTargets targets) -> VisibilityTargets
    {
        const std::uint32_t width = slot.constants.width;
        const std::uint32_t height = slot.constants.height;

        // The view's raster buffer: two words a pixel, then a word a tile; made when the extent changes (in steady frames, never),
        // cleared once, then kept zero by the merge, which clears what it reads. Sized for the view's extent, laid out by the render
        // extent: as the buffer is zero after every frame, the layout may change from a frame to the next (a new render scale) without a
        // new buffer or a clear.
        const Extent extent = slot.render_extent;
        const std::uint32_t tiles_across = (extent.width + SOFTWARE_TILE_SIZE - 1) / SOFTWARE_TILE_SIZE;
        const std::uint32_t marks = extent.width * extent.height * 2;
        const Extent full = slot.description.extent;
        const std::uint32_t full_tiles = ((full.width + SOFTWARE_TILE_SIZE - 1) / SOFTWARE_TILE_SIZE) * ((full.height + SOFTWARE_TILE_SIZE - 1) / SOFTWARE_TILE_SIZE);
        if (!slot.software_raster || slot.software_raster_extent.width != full.width || slot.software_raster_extent.height != full.height)
        {
            slot.software_raster = device.create_buffer({.size = (std::uint64_t{full.width} * full.height * 2 + full_tiles) * 4,
                                                         .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_DESTINATION,
                                                         .debug_name = "renderer: software raster"});
            slot.software_raster_extent = full;
            slot.software_raster_clean = false;
        }
        ImportedBuffer imported = ImportedBuffer::of(*slot.software_raster);
        imported.initial_state = ResourceState::SHADER_STORAGE_READ_WRITE;
        imported.final_state = ResourceState::SHADER_STORAGE_READ_WRITE;
        GraphBuffer raster = graph.import_buffer(imported);
        const bool clear = !slot.software_raster_clean;
        slot.software_raster_clean = true;

        // The frame's tiles: the merge's draw (six vertices; an instance per tile listed), then the list.
        struct Tiles
        {
            GraphBuffer raster{};
            GraphBuffer tiles{};
            bool clear{false};
        };
        const Tiles& listed = graph.add_transfer_pass<Tiles>(
            slot.names[std::to_underlying(ViewName::SOFTWARE_CLEAR)],
            [&](PassBuilder& pass, Tiles& data)
            {
                data.clear = clear;
                data.tiles = pass.write(pass.create_buffer({.size = (std::uint64_t{full_tiles} + 4) * 4, .debug_name = "renderer: software rasterizer tiles"}),
                                        ResourceState::TRANSFER_DESTINATION);
                data.raster = clear ? pass.write(raster, ResourceState::TRANSFER_DESTINATION) : GraphBuffer{};
            },
            [](const Tiles& data, PassContext& context, TransferRecorder& recorder)
            {
                recorder.fill_buffer(context.buffer(data.tiles), 0, 4, 6);
                recorder.fill_buffer(context.buffer(data.tiles), 4, 12, 0);
                if (data.clear)
                {
                    recorder.fill_buffer(context.buffer(data.raster), 0, WHOLE_SIZE, 0);
                }
            });
        if (clear)
        {
            raster = listed.raster;
        }
        GraphBuffer tiles = listed.tiles;
        struct Raster
        {
            FrameInputs inputs{};
            GraphBuffer candidates{};
            GraphBuffer lists{};
            GraphBuffer raster{};
            GraphBuffer tiles{};
            std::uint32_t view_word{0};
            std::uint32_t mode{0};
        };
        const std::uint32_t view_word = static_cast<std::uint32_t>(static_cast<std::size_t>(&slot - views.data()) * RENDERER_VIEW_WORDS);
        for (std::uint32_t mode = 0; mode < (geometry_raster_wide ? 1U : 2U); ++mode)
        {
            const Raster& rasterized = graph.add_compute_pass<Raster>(
                slot.names[std::to_underlying(mode == 0 ? ViewName::SOFTWARE_DEPTHS : ViewName::SOFTWARE_PAYLOADS)],
                [&](PassBuilder& pass, Raster& data)
                {
                    data.inputs = inputs;
                    data.view_word = view_word;
                    data.mode = mode;
                    data.candidates = geometry.candidates;
                    data.lists = geometry.lists;
                    for (const GraphBuffer buffer : {inputs.constants, inputs.instances, inputs.materials, geometry.candidates, geometry.lists})
                    {
                        pass.read(buffer, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    }
                    pass.read(geometry.lists, ResourceState::INDIRECT_ARGUMENT);
                    data.raster = pass.read_write(raster, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                    data.tiles = pass.read_write(tiles, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                },
                [this, width, height, marks, tiles_across](const Raster& data, PassContext& context, ComputeRecorder& recorder)
                {
                    recorder.bind_pipeline(geometry_raster->handle());
                    recorder.push_constants(GeometryRasterPush{.constants = context.storage_index(data.inputs.constants).value(),
                                                               .view_word = data.view_word,
                                                               .instances = context.storage_index(data.inputs.instances).value(),
                                                               .candidates = context.storage_index(data.candidates).value(),
                                                               .materials = context.storage_index(data.inputs.materials).value(),
                                                               .lists = context.storage_index(data.lists).value(),
                                                               .raster = context.storage_index(data.raster).value(),
                                                               .width = width,
                                                               .height = height,
                                                               .mode = data.mode,
                                                               .capacity = description.maximum_geometry_candidates,
                                                               .marks = marks,
                                                               .tiles = context.storage_index(data.tiles).value(),
                                                               .tiles_across = tiles_across});
                    recorder.dispatch_indirect(context.buffer(data.lists), std::uint64_t{RENDERER_GEOMETRY_SOFTWARE_WORD} * 4);
                });
            raster = rasterized.raster;
            tiles = rasterized.tiles;
        }

        // The merge: a quad per tile listed (an indirect draw), each pixel read and cleared.
        struct Merge
        {
            GraphBuffer raster{};
            GraphBuffer tiles{};
            VisibilityTargets targets{};
            GeometryMergePush push{};
            Extent area{};
        };
        const Merge& merged = graph.add_raster_pass<Merge>(
            slot.names[std::to_underlying(ViewName::SOFTWARE_MERGE)],
            [&](PassBuilder& pass, Merge& data)
            {
                data.push = {.width = width, .height = height, .marks = marks, .tiles_across = tiles_across};
                data.area = extent;
                data.raster = pass.read_write(raster, ResourceState::SHADER_STORAGE_READ_WRITE);
                data.tiles = tiles;
                pass.read(tiles, ResourceState::SHADER_STORAGE_READ);
                pass.read(tiles, ResourceState::INDIRECT_ARGUMENT);
                data.targets.visibility = pass.color_attachment(targets.visibility, 0, Load::keep());
                data.targets.depth = pass.depth_attachment(targets.depth, Load::keep());
            },
            [this](const Merge& data, PassContext& context, RenderingCommands& commands)
            {
                set_render_area(commands, data.area);
                GeometryMergePush push = data.push;
                push.raster = context.storage_index(data.raster).value();
                push.tiles = context.storage_index(data.tiles).value();
                commands.bind_pipeline(geometry_merge->handle());
                commands.push_constants(push);
                commands.draw_indirect({.buffer = context.buffer(data.tiles), .offset = 0, .draw_count = 1, .stride = 16});
            });
        return merged.targets;
    }

    /// A culling pass of the view's clusters: the first phase (or the single pass: mode GEOMETRY_CULL_FIRST without occlusion) or
    /// the second (GEOMETRY_CULL_SECOND, against this frame's @p pyramid). The first phase with occlusion tests against last frame's
    /// @p pyramid when valid, else retries every cluster.
    auto geometry_cull_pass(RenderGraph& graph,
                            ViewSlot& slot,
                            const FrameInputs& inputs,
                            std::uint32_t mode,
                            const GeometryBuffers& geometry,
                            GraphTexture pyramid) -> GeometryBuffers
    {
        struct Cull
        {
            FrameInputs inputs{};
            GeometryBuffers geometry{};
            GraphTexture pyramid{};
            std::uint32_t mode{0};
            std::uint32_t flags{0};
            std::uint32_t view_word{0};
        };
        const CullingMode culling = slot.description.culling;
        std::uint32_t flags = culling == CullingMode::NONE ? 0U : GEOMETRY_FRUSTUM | GEOMETRY_BACKFACE;
        if (culling == CullingMode::FRUSTUM_AND_OCCLUSION)
        {
            flags |= GEOMETRY_OCCLUSION | (pyramid.is_valid() ? GEOMETRY_TEST_DEPTH : 0U);
        }
        if (software_rasterized(slot))
        {
            flags |= GEOMETRY_SOFTWARE;
        }
        const std::uint32_t capacity = description.maximum_geometry_candidates;
        const Cull& made = graph.add_compute_pass<Cull>(
            slot.names[std::to_underlying(mode == GEOMETRY_CULL_SECOND ? ViewName::GEOMETRY_CULLING_SECOND : ViewName::GEOMETRY_CULLING)],
            [&](PassBuilder& pass, Cull& data)
            {
                data.inputs = inputs;
                data.mode = mode;
                data.flags = flags;
                data.view_word = static_cast<std::uint32_t>(static_cast<std::size_t>(&slot - views.data()) * RENDERER_VIEW_WORDS);
                data.geometry = geometry;
                pass.read(inputs.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(inputs.instances, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(inputs.materials, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                data.geometry.candidates = pass.read_write(geometry.candidates, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.geometry.lists = pass.read_write(geometry.lists, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.geometry.counters = pass.read_write(geometry.counters, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                if (mode == GEOMETRY_CULL_SECOND)
                {
                    pass.read(geometry.retry, ResourceState::INDIRECT_ARGUMENT);
                    pass.read(geometry.retry, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                else
                {
                    pass.read(geometry.arguments, ResourceState::INDIRECT_ARGUMENT);
                    data.geometry.retry = pass.read_write(geometry.retry, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                }
                if (pyramid.is_valid())
                {
                    data.pyramid = pyramid;
                    pass.read(pyramid, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::all());
                }
            },
            [this, capacity](const Cull& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(geometry_cull->handle());
                recorder.push_constants(GeometryCullPush{.constants = context.storage_index(data.inputs.constants).value(),
                                                         .view_word = data.view_word,
                                                         .instances = context.storage_index(data.inputs.instances).value(),
                                                         .materials = context.storage_index(data.inputs.materials).value(),
                                                         .candidates = context.storage_index(data.geometry.candidates).value(),
                                                         .lists = context.storage_index(data.geometry.lists).value(),
                                                         .retry = context.storage_index(data.geometry.retry).value(),
                                                         .counters = context.storage_index(data.geometry.counters).value(),
                                                         .depth = data.pyramid.is_valid() ? context.sampled_index(data.pyramid, TextureRange::all()).value() : 0U,
                                                         .mode = data.mode,
                                                         .capacity = capacity,
                                                         .cluster_triangles = description.cluster_triangles,
                                                         .flags = data.flags,
                                                         .software_pixels = description.software_rasterization_pixels});
                if (data.mode == GEOMETRY_CULL_SECOND)
                {
                    recorder.dispatch_indirect(context.buffer(data.geometry.retry), 4);
                }
                else
                {
                    recorder.dispatch_indirect(context.buffer(data.geometry.arguments), 0);
                }
            });
        return made.geometry;
    }

    /// Sets @p commands' viewport and scissor to @p area at the attachments' corner (a view's render extent).
    static void set_render_area(RenderingCommands& commands,
                                Extent area)
    {
        commands.set_viewport({.x = 0.0F,
                               .y = 0.0F,
                               .width = static_cast<float>(area.width),
                               .height = static_cast<float>(area.height),
                               .minimum_depth = 0.0F,
                               .maximum_depth = 1.0F});
        commands.set_scissor({.x = 0, .y = 0, .width = area.width, .height = area.height});
    }

    /// The hierarchical depth of a view of @p extent.
    static auto pyramid_description(Extent extent) -> GraphTextureDescription
    {
        return {.format = RENDERER_HIERARCHICAL_DEPTH_FORMAT,
                .size = TextureSize::absolute(extent.width, extent.height),
                .mip_level_count = hierarchical_depth_levels(extent.width, extent.height),
                .debug_name = "renderer: depth pyramid"};
    }

    /// The opaque picture @p color's levels, seen through transmissive surfaces (render-design.md R12b2): level 0 a copy, each level the
    /// mean of the one above, every level of the view's extent's image within the render extent's corner.
    auto transmission_level_passes(RenderGraph& graph,
                                   ViewSlot& slot,
                                   GraphTexture color) -> GraphTexture
    {
        struct Level
        {
            GraphTexture source{};
            GraphTexture destination{};
            std::uint32_t level{0};
            Extent area{};
        };
        const Extent extent = slot.render_extent;
        const std::uint32_t levels = hierarchical_depth_levels(slot.description.extent.width, slot.description.extent.height);
        GraphTexture picture = graph.create_texture({.format = RENDERER_COLOR_FORMAT,
                                                     .size = TextureSize::absolute(slot.description.extent.width, slot.description.extent.height),
                                                     .mip_level_count = levels,
                                                     .debug_name = "renderer: transmission levels"});
        for (std::uint32_t level = 0; level < levels; ++level)
        {
            const Level& made = graph.add_compute_pass<Level>(
                slot.transmission_level_names[level],
                [&](PassBuilder& pass, Level& data)
                {
                    data.level = level;
                    data.area = extent;
                    data.source = level == 0 ? color : picture;
                    pass.read(data.source, ResourceState::COMPUTE_SHADER_SAMPLED_READ, level == 0 ? TextureRange::mip(0) : TextureRange::mip(level - 1));
                    data.destination = pass.write(picture, ResourceState::COMPUTE_SHADER_STORAGE_WRITE, TextureRange::mip(level));
                },
                [this](const Level& data, PassContext& context, ComputeRecorder& recorder)
                {
                    const std::uint32_t source_level = data.level == 0 ? 0 : data.level - 1;
                    const std::uint32_t width = std::max(data.area.width >> data.level, 1U);
                    const std::uint32_t height = std::max(data.area.height >> data.level, 1U);
                    recorder.bind_pipeline(transmission_levels_pipeline->handle());
                    recorder.push_constants(DepthPyramidPush{.source = context.sampled_index(data.source, TextureRange::mip(source_level)).value(),
                                                             .destination = context.storage_index(data.destination, data.level).value(),
                                                             .source_width = std::max(data.area.width >> source_level, 1U),
                                                             .source_height = std::max(data.area.height >> source_level, 1U),
                                                             .width = width,
                                                             .height = height,
                                                             .mode = data.level == 0 ? 0U : 1U});
                    recorder.dispatch(groups(width, RENDERER_IMAGE_WORKGROUP), groups(height, RENDERER_IMAGE_WORKGROUP));
                });
            picture = made.destination;
        }
        return picture;
    }

    /// The hierarchical depth of @p depth into @p target (a history's this frame's version; invalid: a new texture): the farthest depth
    /// of each region, or with @p nearest the nearest (screen-space reflections).
    auto depth_pyramid_passes(RenderGraph& graph,
                              ViewSlot& slot,
                              GraphTexture depth,
                              GraphTexture target = {},
                              bool nearest = false) -> GraphTexture
    {
        struct Level
        {
            GraphTexture source{};
            GraphTexture destination{};
            std::uint32_t level{0};
            std::uint32_t reduction{1};
            Extent area{}; // the render extent (level 0's)
        };
        // Every level of the image (the view's extent's), each within the render extent's (levels past the render extent's last are its
        // 1 × 1 farthest depth again): readers read the whole image.
        const Extent extent = slot.render_extent;
        const std::uint32_t levels = hierarchical_depth_levels(slot.description.extent.width, slot.description.extent.height);
        GraphTextureDescription pyramid_texture = pyramid_description(slot.description.extent);
        pyramid_texture.debug_name = nearest ? "renderer: nearest depth" : pyramid_texture.debug_name;
        GraphTexture pyramid = target.is_valid() ? target : graph.create_texture(pyramid_texture);
        const std::uint32_t reduction = nearest ? 2U : 1U;
        for (std::uint32_t level = 0; level < levels; ++level)
        {
            const Level& made = graph.add_compute_pass<Level>(
                nearest ? slot.nearest_names[level] : slot.pyramid_names[level],
                [&](PassBuilder& pass, Level& data)
                {
                    data.level = level;
                    data.reduction = reduction;
                    data.area = extent;
                    data.source = level == 0 ? depth : pyramid;
                    pass.read(data.source, ResourceState::COMPUTE_SHADER_SAMPLED_READ, level == 0 ? TextureRange::mip(0) : TextureRange::mip(level - 1));
                    data.destination = pass.write(pyramid, ResourceState::COMPUTE_SHADER_STORAGE_WRITE, TextureRange::mip(level));
                },
                [this](const Level& data, PassContext& context, ComputeRecorder& recorder)
                {
                    const std::uint32_t source_level = data.level == 0 ? 0 : data.level - 1;
                    const std::uint32_t source_width = std::max(data.area.width >> source_level, 1U);
                    const std::uint32_t source_height = std::max(data.area.height >> source_level, 1U);
                    const std::uint32_t width = std::max(data.area.width >> data.level, 1U);
                    const std::uint32_t height = std::max(data.area.height >> data.level, 1U);
                    recorder.bind_pipeline(depth_pyramid->handle());
                    recorder.push_constants(DepthPyramidPush{.source = context.sampled_index(data.source, TextureRange::mip(source_level)).value(),
                                                             .destination = context.storage_index(data.destination, data.level).value(),
                                                             .source_width = source_width,
                                                             .source_height = source_height,
                                                             .width = width,
                                                             .height = height,
                                                             .mode = data.level == 0 ? 0U : data.reduction});
                    recorder.dispatch(groups(width, RENDERER_IMAGE_WORKGROUP), groups(height, RENDERER_IMAGE_WORKGROUP));
                });
            pyramid = made.destination;
        }
        return pyramid;
    }

    /// The shadowed light's cascades (render-design.md R7): spheres around slices of the first view's frustum, each culled and drawn
    /// (depth only, clamped) into a layer of the shadow map the shading reads; the shadows' records for the frame's constants.
    /// Nothing (and no record) when no light casts shadows or no view is live.
    /// A shadow cascade's clusters of virtualized geometry.
    struct ShadowClusters
    {
        GraphBuffer lists{};
        GraphBuffer counters{};
    };

    /// The first view's clusters (shadow_clusters) a shadow cascade draws: its lists cleared with the dispatch over the candidates,
    /// then each candidate in the cascade's frustum and facing the light kept (no occlusion; the candidates are the first view's,
    /// neither cleared nor their phases written). @p counters is the cascade's, counted into.
    auto shadow_cluster_passes(RenderGraph& graph,
                               ViewSlot& slot,
                               const FrameInputs& inputs,
                               GraphBuffer counters) -> ShadowClusters
    {
        struct Clear
        {
            GraphBuffer candidates{};
            GraphBuffer lists{};
            GraphBuffer retry{};
            GraphBuffer arguments{};
            GraphBuffer counters{};
        };
        const std::uint32_t capacity = description.maximum_geometry_candidates;
        const Clear& cleared = graph.add_compute_pass<Clear>(
            slot.names[std::to_underlying(ViewName::GEOMETRY_CLEAR)],
            [&](PassBuilder& pass, Clear& data)
            {
                data.candidates = shadow_clusters;
                pass.read(shadow_clusters, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                data.lists = pass.write(
                    pass.create_buffer({.size = (std::uint64_t{RENDERER_GEOMETRY_LIST_HEADER_WORDS} + std::uint64_t{RENDERER_DRAW_LISTS} * capacity) * 4,
                                        .debug_name = "renderer: shadow cluster lists"}),
                    ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                // Nothing is retried without occlusion: the clear's retried count only.
                data.retry = pass.write(pass.create_buffer({.size = std::uint64_t{RENDERER_GEOMETRY_RETRY_HEADER_WORDS} * 4, .debug_name = "renderer: shadow retried clusters"}),
                                        ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                data.arguments = pass.write(pass.create_buffer({.size = 16, .debug_name = "renderer: shadow cluster culling dispatch"}),
                                            ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                data.counters = pass.read_write(counters, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
            },
            [this, capacity](const Clear& data, PassContext& context, ComputeRecorder& recorder)
            {
                // Two dispatches writing different buffers (the lists, the dispatch): no barrier between them.
                recorder.bind_pipeline(geometry_cull->handle());
                recorder.push_constants(GeometryCullPush{.candidates = context.storage_index(data.candidates).value(),
                                                         .lists = context.storage_index(data.lists).value(),
                                                         .retry = context.storage_index(data.retry).value(),
                                                         .mode = GEOMETRY_CULL_CLEAR,
                                                         .capacity = capacity,
                                                         .cluster_triangles = description.cluster_triangles,
                                                         .flags = GEOMETRY_SHARED});
                recorder.dispatch(1);
                recorder.push_constants(GeometryCullPush{.candidates = context.storage_index(data.candidates).value(),
                                                         .arguments = context.storage_index(data.arguments).value(),
                                                         .counters = context.storage_index(data.counters).value(),
                                                         .mode = GEOMETRY_CULL_ARGUMENTS,
                                                         .capacity = capacity});
                recorder.dispatch(1);
            });
        struct Cull
        {
            FrameInputs inputs{};
            GraphBuffer candidates{};
            GraphBuffer lists{};
            GraphBuffer arguments{};
            GraphBuffer counters{};
            std::uint32_t view_word{0};
        };
        const Cull& culled = graph.add_compute_pass<Cull>(
            slot.names[std::to_underlying(ViewName::GEOMETRY_CULLING)],
            [&](PassBuilder& pass, Cull& data)
            {
                data.inputs = inputs;
                data.view_word = static_cast<std::uint32_t>(static_cast<std::size_t>(&slot - views.data()) * RENDERER_VIEW_WORDS);
                data.candidates = shadow_clusters;
                data.arguments = cleared.arguments;
                pass.read(inputs.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(inputs.instances, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(inputs.materials, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(shadow_clusters, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(cleared.arguments, ResourceState::INDIRECT_ARGUMENT);
                data.lists = pass.read_write(cleared.lists, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.counters = pass.read_write(cleared.counters, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
            },
            [this, capacity](const Cull& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(geometry_cull->handle());
                recorder.push_constants(GeometryCullPush{.constants = context.storage_index(data.inputs.constants).value(),
                                                         .view_word = data.view_word,
                                                         .instances = context.storage_index(data.inputs.instances).value(),
                                                         .materials = context.storage_index(data.inputs.materials).value(),
                                                         .candidates = context.storage_index(data.candidates).value(),
                                                         .lists = context.storage_index(data.lists).value(),
                                                         .counters = context.storage_index(data.counters).value(),
                                                         .mode = GEOMETRY_CULL_FIRST,
                                                         .capacity = capacity,
                                                         .cluster_triangles = description.cluster_triangles,
                                                         .flags = GEOMETRY_FRUSTUM | GEOMETRY_BACKFACE | GEOMETRY_SHARED});
                recorder.dispatch_indirect(context.buffer(data.arguments), 0);
            });
        return {.lists = culled.lists, .counters = culled.counters};
    }

    auto declare_shadows(RenderGraph& graph,
                         const FrameInputs& inputs,
                         std::optional<std::size_t> first_view) -> GraphTexture
    {
        shadow_constants = GpuShadow{};
        shadow_clusters = {};
        cascade_constants.fill(GpuShadowCascade{});
        statistics.shadow_cascades = 0;
        virtual_active = false;
        virtual_constants = GpuVirtualShadow{};
        virtual_level_constants.fill(GpuVirtualShadowLevel{});
        virtual_invalidations.clear();
        statistics.virtual_shadow_levels = 0;
        statistics.virtual_shadow_invalidations = 0;
        statistics.virtual_shadow_reset = false;
        const LightHandle light = scene.shadowed_light();
        if (!light.is_valid() || !first_view)
        {
            return {};
        }
        const LightDescription& shadowed = scene.light(light);
        const LightShadow& shadow = shadowed.shadow;
        // Every view that shades this frame traces its shadows (render-design.md R10c): the light is shadowed, no map is drawn (a
        // probe's capture views read the maps).
        bool maps_read = capturing.has_value();
        for (std::size_t index = 0; index < description.maximum_views; ++index)
        {
            maps_read = maps_read || (views[index].live && !traces_shadows(views[index]));
        }
        if (!maps_read)
        {
            shadow_constants.flags = GPU_SHADOW_ENABLED;
            shadow_constants.light = light.index(handle_key());
            return {};
        }
        const ViewDescription& view = views[*first_view].description;
        // The first view's clusters of virtualized geometry cast the shadows (its cut: the level of detail it draws; its candidates
        // are not culled to its frustum, render-design.md §E R8).
        shadow_clusters = views[*first_view].geometry_declared ? views[*first_view].geometry.geometry_candidates : GraphBuffer{};
        if (shadow.method == ShadowMethod::VIRTUAL)
        {
            prepare_virtual_shadows(graph.frame(), light, shadowed, view);
            return {};
        }

        // The first view's slices: the depths the cascades split it at, and the smallest sphere around each slice.
        const WorldPoint camera = camera_world(view);
        const Vector3 forward = normalized(gfx::rotate(view.camera.orientation, Vector3{.z = -1.0F}));
        const Vector3 right = normalized(gfx::rotate(view.camera.orientation, Vector3{.x = 1.0F}));
        const Vector3 up = normalized(gfx::rotate(view.camera.orientation, Vector3{.y = 1.0F}));
        double near_depth = 0.0;
        double far_depth = 0.0;
        double half_width = 0.0;
        double half_height = 0.0;
        double axis_x = 0.0;
        double axis_y = 0.0;
        const auto* perspective = std::get_if<camera::PerspectiveProjection>(&view.camera.projection);
        if (perspective != nullptr)
        {
            near_depth = std::max(static_cast<double>(perspective->near_plane), 0.01);
            far_depth = std::min(static_cast<double>(perspective->far_plane), static_cast<double>(shadow.distance));
            half_height = std::tan(0.5 * static_cast<double>(perspective->vertical_field_of_view));
            half_width = half_height * static_cast<double>(perspective->aspect_ratio);
        }
        else
        {
            const auto& orthographic = std::get<camera::OrthographicProjection>(view.camera.projection);
            near_depth = static_cast<double>(orthographic.near_plane);
            far_depth = std::min(static_cast<double>(orthographic.far_plane), near_depth + static_cast<double>(shadow.distance));
            half_width = 0.5 * static_cast<double>(orthographic.right - orthographic.left);
            half_height = 0.5 * static_cast<double>(orthographic.top - orthographic.bottom);
            axis_x = 0.5 * static_cast<double>(orthographic.right + orthographic.left);
            axis_y = 0.5 * static_cast<double>(orthographic.top + orthographic.bottom);
        }
        far_depth = std::max(far_depth, near_depth * 1.001 + 0.001);
        const std::array<double, RENDERER_MAXIMUM_CASCADES + 1> splits = shadowing::cascade_splits(near_depth, far_depth, shadow.cascades, shadow.split_blend);
        const shadowing::LightBasis basis = shadowing::light_basis({.x = -shadowed.direction.x, .y = -shadowed.direction.y, .z = -shadowed.direction.z});
        // The texels the shading needs around a point it reads from a cascade (renderer_shade.comp's room: the filter, a bilinear
        // texel and a half for the rasterization, the biases).
        const double margin = static_cast<double>(shadow.filter_radius) + 1.5 + static_cast<double>(shadow.normal_bias) + static_cast<double>(shadow.depth_bias);

        // Each cascade's record and its view's constants (culled as an orthographic view along the light, no near plane).
        for (std::uint32_t cascade = 0; cascade < shadow.cascades; ++cascade)
        {
            const shadowing::SliceSphere sphere = perspective != nullptr
                                                      ? shadowing::perspective_slice_sphere(splits[cascade], splits[cascade + 1], half_width, half_height)
                                                      : shadowing::orthographic_slice_sphere(splits[cascade], splits[cascade + 1], half_width, half_height);
            const WorldPoint center = camera + (forward * static_cast<float>(sphere.depth) + right * static_cast<float>(axis_x) + up * static_cast<float>(axis_y));
            const shadowing::CascadeFit fit = shadowing::fit_cascade(center, sphere.radius, basis, shadow.resolution, margin);
            cascade_constants[cascade] = shadowing::cascade_record(fit, basis, origin);
            GpuView constants{};
            constants.view_projection = cascade_constants[cascade].view_projection;
            constants.previous_view_projection = cascade_constants[cascade].view_projection;
            constants.planes = shadowing::cascade_planes(fit, basis, origin);
            const GpuShadowCascade& record = cascade_constants[cascade];
            constants.camera_position = {record.center[0] + static_cast<float>(basis.toward.x * fit.radius),
                                         record.center[1] + static_cast<float>(basis.toward.y * fit.radius),
                                         record.center[2] + static_cast<float>(basis.toward.z * fit.radius)};
            constants.camera_forward = {-static_cast<float>(basis.toward.x), -static_cast<float>(basis.toward.y), -static_cast<float>(basis.toward.z)};
            constants.width = shadow.resolution;
            constants.height = shadow.resolution;
            constants.flags = GPU_VIEW_SHADOW | GPU_VIEW_ORTHOGRAPHIC;
            constants.culling = std::to_underlying(CullingMode::FRUSTUM);
            constants.instance_slots = instance_slots;
            constants.frame = static_cast<std::uint32_t>(graph.frame());
            view_constants[cascade_slot(cascade)] = constants;
        }
        shadow_constants.flags = GPU_SHADOW_ENABLED | (shadow.contact_shadows ? GPU_SHADOW_CONTACT : 0U);
        shadow_constants.light = light.index(handle_key());
        shadow_constants.cascades = shadow.cascades;
        shadow_constants.resolution = shadow.resolution;
        shadow_constants.depth_bias = shadow.depth_bias;
        shadow_constants.normal_bias = shadow.normal_bias;
        shadow_constants.filter_radius = shadow.filter_radius;
        shadow_constants.cascade_blend = shadow.cascade_blend;
        shadow_constants.light_direction = {static_cast<float>(basis.toward.x), static_cast<float>(basis.toward.y), static_cast<float>(basis.toward.z)};
        shadow_constants.contact_length = shadow.contact_length;
        statistics.shadow_cascades = shadow.cascades;

        // The cascades' culling counters, cleared.
        struct Counters
        {
            std::array<GraphBuffer, RENDERER_MAXIMUM_CASCADES> counters{};
            std::uint32_t cascades{0};
        };
        const Counters& cleared = graph.add_transfer_pass<Counters>(
            "renderer: shadow counters",
            [&](PassBuilder& pass, Counters& data)
            {
                data.cascades = shadow.cascades;
                for (std::uint32_t cascade = 0; cascade < shadow.cascades; ++cascade)
                {
                    data.counters[cascade] = pass.write(pass.create_buffer({.size = COUNTER_BYTES, .debug_name = "renderer: shadow counters"}),
                                                        ResourceState::TRANSFER_DESTINATION);
                }
            },
            [](const Counters& data, PassContext& context, TransferRecorder& recorder)
            {
                for (std::uint32_t cascade = 0; cascade < data.cascades; ++cascade)
                {
                    recorder.fill_buffer(context.buffer(data.counters[cascade]), 0, COUNTER_BYTES, 0);
                }
            });

        // Each layer: the cascade's culling, then its depth drawn (clamped: casters between the sphere and the light keep their
        // shadow). The map has at least two layers (its views are arrays); a layer without a cascade is cleared only.
        struct ShadowDraw
        {
            FrameInputs inputs{};
            GraphBuffer draws{};
            GraphBuffer counters{};
            GraphBuffer clusters{};
            GraphBuffer cluster_lists{};
            GraphTexture map{};
            std::uint32_t view_word{0};
        };
        const std::uint32_t layers = std::max(shadow.cascades, 2U);
        GraphTexture map{};
        for (std::uint32_t layer = 0; layer < layers; ++layer)
        {
            ViewSlot& slot = views[cascade_slot(layer)];
            CullResult culled{};
            if (layer < shadow.cascades)
            {
                culled = cull_pass(graph, slot, inputs, CULL_SINGLE, cleared.counters[layer], {}, {}, {});
            }
            ShadowClusters clusters{};
            if (layer < shadow.cascades && shadow_clusters.is_valid())
            {
                clusters = shadow_cluster_passes(graph, slot, inputs, culled.counters);
                culled.counters = clusters.counters;
            }
            const ShadowDraw& drawn = graph.add_raster_pass<ShadowDraw>(
                slot.names[std::to_underlying(ViewName::SHADOW_MAP)],
                [&](PassBuilder& pass, ShadowDraw& data)
                {
                    data.inputs = inputs;
                    data.view_word = cascade_slot(layer) * RENDERER_VIEW_WORDS;
                    if (culled.draws.is_valid())
                    {
                        data.draws = culled.draws;
                        data.counters = culled.counters;
                        pass.read(culled.draws, ResourceState::INDIRECT_ARGUMENT);
                        pass.read(culled.counters, ResourceState::INDIRECT_ARGUMENT);
                        pass.read(inputs.constants, ResourceState::VERTEX_SHADER_STORAGE_READ);
                        pass.read(inputs.instances, ResourceState::VERTEX_SHADER_STORAGE_READ);
                        pass.read(inputs.vertices, ResourceState::VERTEX_SHADER_STORAGE_READ);
                        pass.read(inputs.materials, ResourceState::SHADER_STORAGE_READ);
                        pass.read(inputs.indices, ResourceState::INDEX_BUFFER);
                    }
                    if (clusters.lists.is_valid())
                    {
                        data.clusters = shadow_clusters;
                        data.cluster_lists = clusters.lists;
                        pass.read(shadow_clusters, ResourceState::VERTEX_SHADER_STORAGE_READ);
                        pass.read(clusters.lists, ResourceState::INDIRECT_ARGUMENT);
                        pass.read(clusters.lists, ResourceState::VERTEX_SHADER_STORAGE_READ);
                    }
                    const GraphTexture target = map.is_valid() ? map
                                                               : pass.create_texture({.format = RENDERER_SHADOW_FORMAT,
                                                                                      .size = TextureSize::absolute(shadow.resolution, shadow.resolution),
                                                                                      .array_layer_count = layers,
                                                                                      .debug_name = "renderer: shadow map"});
                    data.map = pass.depth_attachment(target, Load::clear_depth(0.0F),
                                                     TextureRange{.base_mip_level = 0, .mip_level_count = 1, .base_array_layer = layer, .array_layer_count = 1});
                },
                [this](const ShadowDraw& data, PassContext& context, RenderingCommands& commands)
                {
                    if (!data.draws.is_valid() || instance_slots == 0)
                    {
                        return;
                    }
                    commands.bind_index_buffer(context.buffer(data.inputs.indices), 0, IndexType::UNSIGNED_INTEGER_32);
                    const VisibilityPush push{.constants = context.storage_index(data.inputs.constants).value(),
                                              .view_word = data.view_word,
                                              .instances = context.storage_index(data.inputs.instances).value(),
                                              .vertices = context.storage_index(data.inputs.vertices).value(),
                                              .materials = context.storage_index(data.inputs.materials).value()};
                    const std::uint64_t list_bytes = std::uint64_t{description.scene.maximum_instances} * DRAW_BYTES;
                    for (std::uint32_t list = 0; list < RENDERER_DRAW_LISTS; ++list)
                    {
                        commands.bind_pipeline(shadow_pipelines[list]->handle());
                        commands.push_constants(push);
                        commands.draw_indexed_indirect_count(
                            {.buffer = context.buffer(data.draws), .offset = list * list_bytes, .draw_count = instance_slots, .stride = static_cast<std::uint32_t>(DRAW_BYTES)},
                            {.buffer = context.buffer(data.counters), .offset = std::uint64_t{RENDERER_LIST_COUNTERS + list} * 4, .maximum_draw_count = instance_slots});
                    }
                    // The clusters of virtualized geometry the cascade keeps: per list one draw, an instance per cluster.
                    if (data.cluster_lists.is_valid())
                    {
                        const GeometryVisibilityPush geometry_push{.constants = push.constants,
                                                                   .view_word = push.view_word,
                                                                   .instances = push.instances,
                                                                   .candidates = context.storage_index(data.clusters).value(),
                                                                   .materials = push.materials,
                                                                   .lists = context.storage_index(data.cluster_lists).value()};
                        for (std::uint32_t list = 0; list < RENDERER_DRAW_LISTS; ++list)
                        {
                            commands.bind_pipeline(shadow_geometry_pipelines[list]->handle());
                            commands.push_constants(geometry_push);
                            commands.draw_indirect({.buffer = context.buffer(data.cluster_lists), .offset = std::uint64_t{list} * 16, .draw_count = 1, .stride = 16});
                        }
                    }
                });
            map = drawn.map;
        }
        return map;
    }

    /// The virtual shadow map's records for this frame: the light's basis; each level's window around the first view's camera,
    /// snapped to its page grid, and depth range (kept while the camera stays within half of it along the light: a move resets the
    /// level); the changed instances' spheres. A change of light, levels or finest radius, a mesh's or material's record uploaded,
    /// too many changes, or the first frame (nothing held) resets every level.
    void prepare_virtual_shadows(std::uint64_t frame,
                                 LightHandle light,
                                 const LightDescription& shadowed,
                                 const ViewDescription& view)
    {
        const LightShadow& shadow = shadowed.shadow;
        const shadowing::LightBasis basis = shadowing::light_basis({.x = -shadowed.direction.x, .y = -shadowed.direction.y, .z = -shadowed.direction.z});
        const shading::Double3 down{.x = -basis.up.x, .y = -basis.up.y, .z = -basis.up.z};
        const std::array<float, 3> direction{shadowed.direction.x, shadowed.direction.y, shadowed.direction.z};
        const CasterChanges changes = scene.caster_changes();
        const bool reset = !virtual_written || direction != virtual_key_direction || shadow.virtual_levels != virtual_key_levels ||
                           shadow.virtual_radius != virtual_key_radius || changes.everything;
        virtual_key_direction = direction;
        virtual_key_levels = shadow.virtual_levels;
        virtual_key_radius = shadow.virtual_radius;

        const WorldPoint camera = camera_world(view);
        const auto along = [](const WorldPoint& point, const shading::Double3& axis) { return point.x * axis.x + point.y * axis.y + point.z * axis.z; };
        for (std::uint32_t level = 0; level < shadow.virtual_levels; ++level)
        {
            const double radius = static_cast<double>(shadow.virtual_radius) * std::ldexp(1.0, static_cast<int>(level));
            const double page = 2.0 * radius / RENDERER_VIRTUAL_LEVEL_PAGES;
            const double texel = page / RENDERER_VIRTUAL_PAGE_TEXELS;
            const auto first_page = [page](double coordinate)
            { return static_cast<std::int64_t>(std::floor(coordinate / page + 0.5)) - std::int64_t{RENDERER_VIRTUAL_LEVEL_PAGES / 2}; };
            const std::int64_t first_x = first_page(along(camera, basis.right));
            const std::int64_t first_y = first_page(along(camera, down));
            const double depth = along(camera, basis.toward);
            bool level_reset = false;
            if (reset || std::abs(depth - virtual_depth_centers[level]) > 2.0 * radius)
            {
                level_reset = !reset;
                virtual_depth_centers[level] = std::round(depth / radius) * radius;
            }
            const double half_range = 4.0 * radius + static_cast<double>(RENDERER_VIRTUAL_DEPTH_SLACK);
            GpuVirtualShadowLevel& record = virtual_level_constants[level];
            record.origin = {static_cast<float>(static_cast<double>(first_x) * page - along(origin, basis.right)),
                             static_cast<float>(static_cast<double>(first_y) * page - along(origin, down))};
            record.depth_center = static_cast<float>(virtual_depth_centers[level] - along(origin, basis.toward));
            record.depth_scale = static_cast<float>(1.0 / (2.0 * half_range));
            record.texel_size = static_cast<float>(texel);
            record.inverse_texel_size = static_cast<float>(1.0 / texel);
            record.first_page_x = static_cast<std::int32_t>(first_x);
            record.first_page_y = static_cast<std::int32_t>(first_y);
            record.flags = level_reset ? GPU_VIRTUAL_LEVEL_RESET : 0U;
            record.radius = static_cast<float>(radius);
            statistics.virtual_shadow_level_resets += level_reset ? 1U : 0U;
        }
        virtual_constants.right = {static_cast<float>(basis.right.x), static_cast<float>(basis.right.y), static_cast<float>(basis.right.z)};
        virtual_constants.levels = shadow.virtual_levels;
        virtual_constants.down = {static_cast<float>(down.x), static_cast<float>(down.y), static_cast<float>(down.z)};
        virtual_constants.first_radius = shadow.virtual_radius;
        virtual_constants.frame = static_cast<std::uint32_t>(frame);
        virtual_constants.flags = reset ? GPU_VIRTUAL_RESET : 0U;
        virtual_constants.retain_frames = RENDERER_VIRTUAL_RETAIN_FRAMES;
        if (!reset)
        {
            for (const CasterChange& change : changes.spheres)
            {
                const Vector3 center = change.center.relative_to(origin);
                virtual_invalidations.push_back({center.x, center.y, center.z, change.radius});
            }
        }
        virtual_constants.invalidations = static_cast<std::uint32_t>(virtual_invalidations.size());

        shadow_constants.flags = GPU_SHADOW_ENABLED | GPU_SHADOW_VIRTUAL | (shadow.contact_shadows ? GPU_SHADOW_CONTACT : 0U);
        shadow_constants.light = light.index(handle_key());
        shadow_constants.depth_bias = shadow.depth_bias;
        shadow_constants.normal_bias = shadow.normal_bias;
        shadow_constants.filter_radius = shadow.filter_radius;
        shadow_constants.light_direction = {static_cast<float>(basis.toward.x), static_cast<float>(basis.toward.y), static_cast<float>(basis.toward.z)};
        shadow_constants.contact_length = shadow.contact_length;
        virtual_active = true;
        statistics.virtual_shadow_levels = shadow.virtual_levels;
        statistics.virtual_shadow_invalidations = virtual_constants.invalidations;
        statistics.virtual_shadow_reset = reset;
        statistics.virtual_shadow_resets += reset ? 1U : 0U;
    }

    /// The virtual shadow map's frame passes, after every view's geometry: each view asks for the pages its pixels read, the page
    /// table frees, keeps and gives pages, the instances are culled into the pages drawn this frame, those pages are cleared and
    /// drawn into the pool, and the counters are read back. Gives the shading the pool and the page table.
    void declare_virtual_shadows(RenderGraph& graph,
                                 FrameInputs& inputs)
    {
        if (!virtual_page_table)
        {
            virtual_page_table = device.create_buffer({.size = std::uint64_t{RENDERER_MAXIMUM_VIRTUAL_LEVELS} * RENDERER_VIRTUAL_LEVEL_ENTRIES * RENDERER_VIRTUAL_PAGE_WORDS * 4,
                                                       .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_DESTINATION | BufferUsage::TRANSFER_SOURCE,
                                                       .location = MemoryLocation::DEVICE_LOCAL,
                                                       .debug_name = "renderer: virtual shadow page table"});
            virtual_state = device.create_buffer({.size = std::uint64_t{RENDERER_VIRTUAL_STATE_WORDS} * 4,
                                                  .usage = BufferUsage::STORAGE | BufferUsage::INDIRECT | BufferUsage::TRANSFER_DESTINATION | BufferUsage::TRANSFER_SOURCE,
                                                  .location = MemoryLocation::DEVICE_LOCAL,
                                                  .debug_name = "renderer: virtual shadow state"});
            const std::uint32_t pool_texels = RENDERER_VIRTUAL_POOL_PAGES_ACROSS * RENDERER_VIRTUAL_PAGE_TEXELS;
            virtual_pool = device.create_image({.format = RENDERER_SHADOW_FORMAT,
                                                .extent = {.width = pool_texels, .height = pool_texels, .depth = 1},
                                                .usage = ImageUsage::SAMPLED | ImageUsage::DEPTH_STENCIL_ATTACHMENT,
                                                .debug_name = "renderer: virtual shadow pool"});
        }
        const auto import_buffer = [&graph, this](Buffer& buffer)
        {
            ImportedBuffer imported = ImportedBuffer::of(buffer);
            imported.initial_state = virtual_imported ? ResourceState::SHADER_STORAGE_READ : ResourceState::UNDEFINED;
            imported.final_state = ResourceState::SHADER_STORAGE_READ;
            return graph.import_buffer(imported);
        };
        GraphBuffer pages = import_buffer(*virtual_page_table);
        GraphBuffer state = import_buffer(*virtual_state);
        ImportedTexture pool_import = ImportedTexture::of(*virtual_pool);
        pool_import.initial_state = virtual_imported ? ResourceState::SHADER_SAMPLED_READ : ResourceState::UNDEFINED;
        pool_import.final_state = ResourceState::SHADER_SAMPLED_READ;
        const GraphTexture pool = graph.import_texture(pool_import);
        // Its first frame clears the pool (contents undefined until then); later frames keep it (a reset clears the pages it draws).
        const Load pool_load = virtual_imported ? Load::keep() : Load::clear_depth(0.0F);
        virtual_imported = true;

        // Nothing held (the first frame, or the first after frames without a virtual shadow map): the page table and state cleared.
        if (!virtual_written)
        {
            struct Cleared
            {
                GraphBuffer pages{};
                GraphBuffer state{};
            };
            const Cleared& cleared = graph.add_transfer_pass<Cleared>(
                "renderer: virtual shadow map cleared",
                [&](PassBuilder& pass, Cleared& data)
                {
                    data.pages = pass.write(pages, ResourceState::TRANSFER_DESTINATION);
                    data.state = pass.write(state, ResourceState::TRANSFER_DESTINATION);
                },
                [](const Cleared& data, PassContext& context, TransferRecorder& recorder)
                {
                    recorder.fill_buffer(context.buffer(data.pages), 0, WHOLE_SIZE, 0);
                    recorder.fill_buffer(context.buffer(data.state), 0, WHOLE_SIZE, 0);
                });
            pages = cleared.pages;
            state = cleared.state;
        }

        // Each view asks for the pages its pixels read.
        struct Mark
        {
            GraphBuffer constants{};
            GraphBuffer pages{};
            GraphTexture depth{};
            GraphTexture normal{};
            std::uint32_t view_word{0};
            std::uint32_t width{0};
            std::uint32_t height{0};
        };
        for (ViewSlot& slot : views)
        {
            if (!slot.geometry_declared)
            {
                continue;
            }
            const Mark& marked = graph.add_compute_pass<Mark>(
                slot.names[std::to_underlying(ViewName::SHADOW_PAGES)],
                [&](PassBuilder& pass, Mark& data)
                {
                    data.constants = inputs.constants;
                    data.depth = slot.geometry.depth;
                    data.normal = slot.geometry.normal;
                    data.view_word = slot.geometry.view_word;
                    data.width = slot.render_extent.width;
                    data.height = slot.render_extent.height;
                    pass.read(inputs.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    pass.read(slot.geometry.depth, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    pass.read(slot.geometry.normal, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    data.pages = pass.read_write(pages, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                },
                [this](const Mark& data, PassContext& context, ComputeRecorder& recorder)
                {
                    recorder.bind_pipeline(virtual_mark->handle());
                    recorder.push_constants(VirtualMarkPush{.constants = context.storage_index(data.constants).value(),
                                                            .view_word = data.view_word,
                                                            .depth = context.sampled_index(data.depth).value(),
                                                            .normal = context.sampled_index(data.normal).value(),
                                                            .pages = context.storage_index(data.pages).value(),
                                                            .shadow_word = shadow_word(),
                                                            .width = data.width,
                                                            .height = data.height});
                    recorder.dispatch(groups(data.width, RENDERER_IMAGE_WORKGROUP), groups(data.height, RENDERER_IMAGE_WORKGROUP));
                });
            pages = marked.pages;
        }

        // The page table's frame: begin, invalidate, update, allocate, finish (in one pass, a barrier between the steps).
        struct Pages
        {
            GraphBuffer constants{};
            GraphBuffer pages{};
            GraphBuffer state{};
            std::uint32_t invalidations{0};
            std::uint32_t levels{0};
        };
        const Pages& updated = graph.add_compute_pass<Pages>(
            "renderer: virtual shadow pages",
            [&](PassBuilder& pass, Pages& data)
            {
                data.constants = inputs.constants;
                data.invalidations = virtual_constants.invalidations;
                data.levels = virtual_constants.levels;
                pass.read(inputs.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                data.pages = pass.read_write(pages, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.state = pass.read_write(state, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
            },
            [this](const Pages& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(virtual_pages->handle());
                VirtualPagesPush push{.constants = context.storage_index(data.constants).value(),
                                      .pages = context.storage_index(data.pages).value(),
                                      .state = context.storage_index(data.state).value(),
                                      .shadow_word = shadow_word()};
                const std::array between{GlobalMemoryBarrier{.source_stages = PipelineStage::COMPUTE_SHADER,
                                                             .source_access = MemoryAccess::SHADER_STORAGE_WRITE,
                                                             .destination_stages = PipelineStage::COMPUTE_SHADER,
                                                             .destination_access = MemoryAccess::SHADER_STORAGE_READ | MemoryAccess::SHADER_STORAGE_WRITE}};
                const auto step = [&](VirtualPagesMode mode, std::uint32_t x, std::uint32_t y, bool barrier)
                {
                    push.mode = std::to_underlying(mode);
                    recorder.push_constants(push);
                    recorder.dispatch(x, y);
                    if (barrier)
                    {
                        recorder.barrier({.memory_barriers = between});
                    }
                };
                step(VirtualPagesMode::BEGIN, 1, 1, true);
                if (data.invalidations != 0)
                {
                    step(VirtualPagesMode::INVALIDATE, data.invalidations, data.levels, true);
                }
                step(VirtualPagesMode::UPDATE, groups(RENDERER_MAXIMUM_VIRTUAL_LEVELS * RENDERER_VIRTUAL_LEVEL_ENTRIES, RENDERER_CULLING_WORKGROUP), 1, true);
                step(VirtualPagesMode::ALLOCATE, groups(RENDERER_VIRTUAL_POOL_PAGES, RENDERER_CULLING_WORKGROUP), 1, true);
                step(VirtualPagesMode::FINISH, 1, 1, false);
            });

        // The instances culled into the pages drawn this frame.
        struct Cull
        {
            FrameInputs inputs{};
            GraphBuffer state{};
            GraphBuffer draws{};
            GraphBuffer descriptions{};
            std::uint32_t count{0};
        };
        constexpr std::uint64_t VIRTUAL_DRAWS = std::uint64_t{RENDERER_DRAW_LISTS} * RENDERER_VIRTUAL_LIST_DRAWS;
        const Cull& culled = graph.add_compute_pass<Cull>(
            "renderer: virtual shadow culling",
            [&](PassBuilder& pass, Cull& data)
            {
                data.inputs = inputs;
                data.count = virtual_constants.levels * instance_slots;
                for (const GraphBuffer buffer : {inputs.constants, inputs.instances, inputs.meshes, inputs.materials})
                {
                    pass.read(buffer, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                data.state = pass.read_write(updated.state, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.draws = pass.write(pass.create_buffer({.size = VIRTUAL_DRAWS * DRAW_BYTES, .debug_name = "renderer: virtual shadow draws"}),
                                        ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                data.descriptions = pass.write(pass.create_buffer({.size = VIRTUAL_DRAWS * RENDERER_VIRTUAL_DRAW_INFO_WORDS * 4,
                                                                   .debug_name = "renderer: virtual shadow draw descriptions"}),
                                               ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
            },
            [this](const Cull& data, PassContext& context, ComputeRecorder& recorder)
            {
                if (data.count == 0)
                {
                    return;
                }
                recorder.bind_pipeline(virtual_cull->handle());
                recorder.push_constants(VirtualCullPush{.constants = context.storage_index(data.inputs.constants).value(),
                                                        .instances = context.storage_index(data.inputs.instances).value(),
                                                        .meshes = context.storage_index(data.inputs.meshes).value(),
                                                        .materials = context.storage_index(data.inputs.materials).value(),
                                                        .state = context.storage_index(data.state).value(),
                                                        .draws = context.storage_index(data.draws).value(),
                                                        .descriptions = context.storage_index(data.descriptions).value(),
                                                        .shadow_word = shadow_word(),
                                                        .instance_slots = instance_slots});
                recorder.dispatch(groups(data.count, RENDERER_CULLING_WORKGROUP));
            });

        // The first view's clusters of virtualized geometry culled into the pages drawn this frame: the lists' counts cleared with
        // the dispatch (a level and candidate an invocation), then each cluster's draw over its pages.
        struct ClusterClear
        {
            FrameInputs inputs{};
            GraphBuffer candidates{};
            GraphBuffer draws{};
            GraphBuffer arguments{};
        };
        struct ClusterCull
        {
            FrameInputs inputs{};
            GraphBuffer candidates{};
            GraphBuffer state{};
            GraphBuffer draws{};
            GraphBuffer descriptions{};
            GraphBuffer arguments{};
        };
        GraphBuffer cluster_state = culled.state;
        GraphBuffer cluster_draws{};
        GraphBuffer cluster_descriptions{};
        if (shadow_clusters.is_valid())
        {
            const std::uint32_t capacity = description.maximum_geometry_candidates;
            const ClusterClear& cluster_cleared = graph.add_compute_pass<ClusterClear>(
                "renderer: virtual shadow clusters cleared",
                [&](PassBuilder& pass, ClusterClear& data)
                {
                    data.inputs = inputs;
                    data.candidates = shadow_clusters;
                    pass.read(inputs.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    pass.read(shadow_clusters, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    data.draws = pass.write(pass.create_buffer({.size = (std::uint64_t{RENDERER_GEOMETRY_DRAW_HEADER_WORDS} + VIRTUAL_DRAWS * 4) * 4,
                                                                .debug_name = "renderer: virtual shadow cluster draws"}),
                                            ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                    data.arguments = pass.write(pass.create_buffer({.size = 16, .debug_name = "renderer: virtual shadow cluster culling dispatch"}),
                                                ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                },
                [this, capacity](const ClusterClear& data, PassContext& context, ComputeRecorder& recorder)
                {
                    recorder.bind_pipeline(virtual_geometry_cull->handle());
                    recorder.push_constants(VirtualGeometryCullPush{.constants = context.storage_index(data.inputs.constants).value(),
                                                                    .candidates = context.storage_index(data.candidates).value(),
                                                                    .draws = context.storage_index(data.draws).value(),
                                                                    .arguments = context.storage_index(data.arguments).value(),
                                                                    .shadow_word = shadow_word(),
                                                                    .mode = 0,
                                                                    .capacity = capacity});
                    recorder.dispatch(1);
                });
            const ClusterCull& cluster_culled = graph.add_compute_pass<ClusterCull>(
                "renderer: virtual shadow cluster culling",
                [&](PassBuilder& pass, ClusterCull& data)
                {
                    data.inputs = inputs;
                    data.candidates = shadow_clusters;
                    data.arguments = cluster_cleared.arguments;
                    for (const GraphBuffer buffer : {inputs.constants, inputs.instances, inputs.materials, shadow_clusters})
                    {
                        pass.read(buffer, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    }
                    pass.read(cluster_cleared.arguments, ResourceState::INDIRECT_ARGUMENT);
                    data.state = pass.read_write(culled.state, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                    data.draws = pass.read_write(cluster_cleared.draws, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                    data.descriptions = pass.write(pass.create_buffer({.size = VIRTUAL_DRAWS * RENDERER_VIRTUAL_DRAW_INFO_WORDS * 4,
                                                                       .debug_name = "renderer: virtual shadow cluster draw descriptions"}),
                                                   ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                },
                [this, capacity](const ClusterCull& data, PassContext& context, ComputeRecorder& recorder)
                {
                    recorder.bind_pipeline(virtual_geometry_cull->handle());
                    recorder.push_constants(VirtualGeometryCullPush{.constants = context.storage_index(data.inputs.constants).value(),
                                                                    .instances = context.storage_index(data.inputs.instances).value(),
                                                                    .candidates = context.storage_index(data.candidates).value(),
                                                                    .materials = context.storage_index(data.inputs.materials).value(),
                                                                    .state = context.storage_index(data.state).value(),
                                                                    .draws = context.storage_index(data.draws).value(),
                                                                    .descriptions = context.storage_index(data.descriptions).value(),
                                                                    .shadow_word = shadow_word(),
                                                                    .mode = 1,
                                                                    .capacity = capacity});
                    recorder.dispatch_indirect(context.buffer(data.arguments), 0);
                });
            cluster_state = cluster_culled.state;
            cluster_draws = cluster_culled.draws;
            cluster_descriptions = cluster_culled.descriptions;
        }

        // The pages drawn this frame: cleared, then every draw over them.
        struct Draw
        {
            FrameInputs inputs{};
            GraphBuffer pages{};
            GraphBuffer state{};
            GraphBuffer draws{};
            GraphBuffer descriptions{};
            GraphBuffer clusters{};
            GraphBuffer cluster_draws{};
            GraphBuffer cluster_descriptions{};
            GraphTexture pool{};
        };
        const Draw& drawn = graph.add_raster_pass<Draw>(
            "renderer: virtual shadow map",
            [&](PassBuilder& pass, Draw& data)
            {
                data.inputs = inputs;
                data.pages = updated.pages;
                data.state = cluster_state;
                data.draws = culled.draws;
                data.descriptions = culled.descriptions;
                pass.read(culled.draws, ResourceState::INDIRECT_ARGUMENT);
                pass.read(cluster_state, ResourceState::INDIRECT_ARGUMENT);
                pass.read(cluster_state, ResourceState::VERTEX_SHADER_STORAGE_READ);
                if (cluster_draws.is_valid())
                {
                    data.clusters = shadow_clusters;
                    data.cluster_draws = cluster_draws;
                    data.cluster_descriptions = cluster_descriptions;
                    pass.read(shadow_clusters, ResourceState::VERTEX_SHADER_STORAGE_READ);
                    pass.read(cluster_draws, ResourceState::INDIRECT_ARGUMENT);
                    pass.read(cluster_descriptions, ResourceState::VERTEX_SHADER_STORAGE_READ);
                }
                pass.read(updated.pages, ResourceState::VERTEX_SHADER_STORAGE_READ);
                pass.read(culled.descriptions, ResourceState::VERTEX_SHADER_STORAGE_READ);
                pass.read(inputs.constants, ResourceState::VERTEX_SHADER_STORAGE_READ);
                pass.read(inputs.instances, ResourceState::VERTEX_SHADER_STORAGE_READ);
                pass.read(inputs.vertices, ResourceState::VERTEX_SHADER_STORAGE_READ);
                pass.read(inputs.materials, ResourceState::SHADER_STORAGE_READ);
                pass.read(inputs.indices, ResourceState::INDEX_BUFFER);
                data.pool = pass.depth_attachment(pool, pool_load);
            },
            [this](const Draw& data, PassContext& context, RenderingCommands& commands)
            {
                const std::uint32_t pages_index = context.storage_index(data.pages).value();
                const BufferHandle state_buffer = context.buffer(data.state);
                commands.bind_pipeline(virtual_clear->handle());
                commands.push_constants(VirtualClearPush{.pages = pages_index, .state = context.storage_index(data.state).value()});
                commands.draw_indirect({.buffer = state_buffer, .offset = std::uint64_t{RENDERER_VIRTUAL_STATE_CLEAR_DRAW} * 4, .draw_count = 1});
                if (instance_slots == 0)
                {
                    return;
                }
                commands.bind_index_buffer(context.buffer(data.inputs.indices), 0, IndexType::UNSIGNED_INTEGER_32);
                const VirtualShadowPush push{.constants = context.storage_index(data.inputs.constants).value(),
                                             .view_word = 0,
                                             .instances = context.storage_index(data.inputs.instances).value(),
                                             .vertices = context.storage_index(data.inputs.vertices).value(),
                                             .materials = context.storage_index(data.inputs.materials).value(),
                                             .pages = pages_index,
                                             .descriptions = context.storage_index(data.descriptions).value(),
                                             .shadow_word = shadow_word()};
                constexpr std::uint64_t LIST_BYTES = std::uint64_t{RENDERER_VIRTUAL_LIST_DRAWS} * DRAW_BYTES;
                for (std::uint32_t list = 0; list < RENDERER_DRAW_LISTS; ++list)
                {
                    commands.bind_pipeline(virtual_pipelines[list]->handle());
                    commands.push_constants(push);
                    commands.draw_indexed_indirect_count(
                        {.buffer = context.buffer(data.draws), .offset = list * LIST_BYTES, .draw_count = RENDERER_VIRTUAL_LIST_DRAWS, .stride = static_cast<std::uint32_t>(DRAW_BYTES)},
                        {.buffer = state_buffer, .offset = std::uint64_t{RENDERER_VIRTUAL_STATE_LIST_COUNTS + list} * 4, .maximum_draw_count = RENDERER_VIRTUAL_LIST_DRAWS});
                }
                // The clusters of virtualized geometry over their pages: per list its draws (counts before them in the same buffer).
                if (data.cluster_draws.is_valid())
                {
                    const VirtualGeometryShadowPush geometry_push{.constants = push.constants,
                                                                  .instances = push.instances,
                                                                  .candidates = context.storage_index(data.clusters).value(),
                                                                  .materials = push.materials,
                                                                  .pages = pages_index,
                                                                  .descriptions = context.storage_index(data.cluster_descriptions).value(),
                                                                  .shadow_word = push.shadow_word};
                    const BufferHandle draws = context.buffer(data.cluster_draws);
                    constexpr std::uint64_t CLUSTER_LIST_BYTES = std::uint64_t{RENDERER_VIRTUAL_LIST_DRAWS} * 16;
                    for (std::uint32_t list = 0; list < RENDERER_DRAW_LISTS; ++list)
                    {
                        commands.bind_pipeline(virtual_geometry_pipelines[list]->handle());
                        commands.push_constants(geometry_push);
                        commands.draw_indirect_count(
                            {.buffer = draws, .offset = std::uint64_t{RENDERER_GEOMETRY_DRAW_HEADER_WORDS} * 4 + list * CLUSTER_LIST_BYTES, .draw_count = RENDERER_VIRTUAL_LIST_DRAWS, .stride = 16},
                            {.buffer = draws, .offset = std::uint64_t{list} * 4, .maximum_draw_count = RENDERER_VIRTUAL_LIST_DRAWS});
                    }
                }
            });

        // The counters, into this frame's read-back buffer.
        const std::size_t readback_index = graph.frame() % virtual_readbacks.size();
        ImportedBuffer readback = ImportedBuffer::of(*virtual_readbacks[readback_index]);
        readback.initial_state = ResourceState::UNDEFINED;
        readback.final_state = ResourceState::HOST_READ;
        const GraphBuffer readback_buffer = graph.import_buffer(readback);
        struct CopyCounters
        {
            GraphBuffer state{};
            GraphBuffer readback{};
        };
        graph.add_transfer_pass<CopyCounters>(
            "renderer: virtual shadow counters",
            [&](PassBuilder& pass, CopyCounters& data)
            {
                data.state = cluster_state;
                pass.read(cluster_state, ResourceState::TRANSFER_SOURCE);
                data.readback = pass.write(readback_buffer, ResourceState::TRANSFER_DESTINATION);
            },
            [](const CopyCounters& data, PassContext& context, TransferRecorder& recorder)
            {
                const std::array regions{BufferCopyRegion{.source_offset = std::uint64_t{RENDERER_VIRTUAL_STATE_COUNTERS} * 4,
                                                          .size = std::uint64_t{ENUMERATOR_COUNT<VirtualShadowCounter>} * 4}};
                recorder.copy_buffer(context.buffer(data.state), context.buffer(data.readback), regions);
            });
        virtual_readback_frames[readback_index] = graph.frame();

        inputs.shadow_map = drawn.pool;
        inputs.virtual_pages = updated.pages;
        virtual_written = true;
    }

    void declare_view_geometry(RenderGraph& graph,
                               ViewSlot& slot,
                               const FrameInputs& inputs)
    {
        const ViewDescription& view = slot.description;
        slot.render_extent = render_extent(view.extent, view.render_scale);
        const Extent extent = slot.render_extent;
        const TextureSize size = TextureSize::absolute(view.extent.width, view.extent.height);
        const bool occlusion = view.culling == CullingMode::FRUSTUM_AND_OCCLUSION;
        const auto view_index = static_cast<std::size_t>(&slot - views.data());

        // History of the visibility bits (occlusion culling only).
        History<GraphBuffer> history{};
        if (occlusion)
        {
            history = graph.history_buffer(slot.names[std::to_underlying(ViewName::HISTORY)],
                                           {.size = std::uint64_t{bit_words()} * 4, .debug_name = "renderer: visibility bits"});
        }
        make_constants(slot, graph.frame());
        slot.constants.flags |= history.previous_valid ? GPU_VIEW_HISTORY_VALID : 0U;
        view_constants[view_index] = slot.constants;
        const GraphBuffer previous_bits = history.previous_valid ? history.previous : GraphBuffer{};

        // Prepare: counters, the tiles' dispatches (and this frame's bits) cleared.
        struct Prepare
        {
            GraphBuffer counters{};
            GraphBuffer bits{};
            GraphBuffer tiles{};
        };
        const std::uint32_t bit_word_count = occlusion ? bit_words() : 0U;
        // Each list holds the render extent's tiles; the buffer the view extent's (a render scale changes no declaration).
        const std::uint32_t tile_count = slot.constants.tile_columns * slot.constants.tile_rows;
        const std::uint64_t tile_bytes = tile_buffer_bytes(view.extent);
        const Prepare& prepared = graph.add_compute_pass<Prepare>(
            slot.names[std::to_underlying(ViewName::PREPARE)],
            [&](PassBuilder& pass, Prepare& data)
            {
                data.counters = pass.write(pass.create_buffer({.size = COUNTER_BYTES, .debug_name = "renderer: counters"}), ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                data.tiles = pass.write(pass.create_buffer({.size = tile_bytes, .debug_name = "renderer: tiles"}),
                                        ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                if (occlusion)
                {
                    data.bits = pass.write(history.current, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                }
            },
            [this, bit_word_count](const Prepare& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(prepare->handle());
                recorder.push_constants(PreparePush{.counters = context.storage_index(data.counters).value(),
                                                    .bits = data.bits.is_valid() ? context.storage_index(data.bits).value() : 0U,
                                                    .bit_words = bit_word_count,
                                                    .tiles = context.storage_index(data.tiles).value()});
                recorder.dispatch(groups(std::max({RENDERER_COUNTER_WORDS, bit_word_count, RENDERER_TILE_HEADER_WORDS}), RENDERER_CULLING_WORKGROUP));
            });

        // The lights' clusters: each froxel lists the lights reaching it, the last list the directional lights.
        struct Lights
        {
            GraphBuffer constants{};
            GraphBuffer lights{};
            GraphBuffer clusters{};
            GraphBuffer counters{};
            std::uint32_t view_word{0};
        };
        const auto view_word = static_cast<std::uint32_t>(view_index * RENDERER_VIEW_WORDS);
        const Lights& lit = graph.add_compute_pass<Lights>(
            slot.names[std::to_underlying(ViewName::LIGHTS)],
            [&](PassBuilder& pass, Lights& data)
            {
                data.view_word = view_word;
                data.constants = inputs.constants;
                data.lights = inputs.lights;
                pass.read(inputs.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(inputs.lights, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                data.counters = pass.read_write(prepared.counters, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.clusters = pass.write(pass.create_buffer({.size = CLUSTER_BYTES, .debug_name = "renderer: clusters"}), ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
            },
            [this](const Lights& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(lights_cull->handle());
                recorder.push_constants(LightsPush{.constants = context.storage_index(data.constants).value(),
                                                   .view_word = data.view_word,
                                                   .lights = context.storage_index(data.lights).value(),
                                                   .clusters = context.storage_index(data.clusters).value(),
                                                   .counters = context.storage_index(data.counters).value()});
                recorder.dispatch(CLUSTER_COUNT + 1);
            });

        // The sky around this view's camera: the sky-view table (the background) and the aerial perspective volume.
        struct SkyPass
        {
            GraphBuffer constants{};
            GraphTexture transmittance{};
            GraphTexture multiple_scattering{};
            GraphTexture destination{};
            AtmosphereMode mode{AtmosphereMode::SKY_VIEW};
            std::uint32_t view_word{0};
            std::uint32_t width{0};
            std::uint32_t height{0};
        };
        const auto sky_pass = [&](ViewName name, AtmosphereMode mode, const GraphTextureDescription& texture, std::uint32_t width, std::uint32_t height)
        {
            const std::uint32_t sky_word = atmosphere_word();
            const SkyPass& made = graph.add_compute_pass<SkyPass>(
                slot.names[std::to_underlying(name)],
                [&](PassBuilder& pass, SkyPass& data)
                {
                    data.mode = mode;
                    data.view_word = view_word;
                    data.width = width;
                    data.height = height;
                    data.constants = inputs.constants;
                    data.transmittance = inputs.sky.transmittance;
                    data.multiple_scattering = inputs.sky.multiple_scattering;
                    pass.read(inputs.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    pass.read(inputs.sky.transmittance, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    pass.read(inputs.sky.multiple_scattering, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    data.destination = pass.write(pass.create_texture(texture), ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                },
                [this, sky_word](const SkyPass& data, PassContext& context, ComputeRecorder& recorder)
                {
                    recorder.bind_pipeline(atmosphere->handle());
                    recorder.push_constants(AtmospherePush{.mode = std::to_underlying(data.mode),
                                                           .constants = context.storage_index(data.constants).value(),
                                                           .atmosphere_word = sky_word,
                                                           .view_word = data.view_word,
                                                           .transmittance = context.sampled_index(data.transmittance).value(),
                                                           .multiple_scattering = context.sampled_index(data.multiple_scattering).value(),
                                                           .destination = context.storage_index(data.destination).value(),
                                                           .width = data.width,
                                                           .height = data.height});
                    recorder.dispatch(groups(data.width, RENDERER_IMAGE_WORKGROUP), groups(data.height, RENDERER_IMAGE_WORKGROUP));
                });
            return made.destination;
        };
        GraphTexture sky_view{};
        GraphTexture aerial_perspective{};
        if (inputs.sky.enabled && inputs.sky.physical)
        {
            // The table is in the camera's frame of the planet (up, the sun's azimuth): a probe's six faces, at one place, share it.
            if (slot.capture && capture_sky_view.is_valid())
            {
                sky_view = capture_sky_view;
            }
            else
            {
                sky_view = sky_pass(ViewName::SKY_VIEW, AtmosphereMode::SKY_VIEW,
                                    {.format = RENDERER_ATMOSPHERE_TABLE_FORMAT,
                                     .size = TextureSize::absolute(RENDERER_SKY_VIEW_WIDTH, RENDERER_SKY_VIEW_HEIGHT),
                                     .debug_name = "renderer: sky view"},
                                    RENDERER_SKY_VIEW_WIDTH, RENDERER_SKY_VIEW_HEIGHT);
                if (slot.capture)
                {
                    capture_sky_view = sky_view;
                }
            }
            if ((atmosphere_constants.flags & GPU_SKY_AERIAL_PERSPECTIVE) != 0 && !slot.capture)
            {
                aerial_perspective = sky_pass(ViewName::AERIAL_PERSPECTIVE, AtmosphereMode::AERIAL_PERSPECTIVE,
                                              {.dimension = ImageDimension::THREE_DIMENSIONAL,
                                               .format = RENDERER_ATMOSPHERE_TABLE_FORMAT,
                                               .size = TextureSize::absolute(Extent{.width = RENDERER_AERIAL_PERSPECTIVE_SIZE,
                                                                                    .height = RENDERER_AERIAL_PERSPECTIVE_SIZE,
                                                                                    .depth = RENDERER_AERIAL_PERSPECTIVE_SLICES}),
                                               .debug_name = "renderer: aerial perspective"},
                                              RENDERER_AERIAL_PERSPECTIVE_SIZE, RENDERER_AERIAL_PERSPECTIVE_SIZE);
            }
        }

        // Virtualized geometry: the source's selection of clusters, then their first phase (with occlusion: against last frame's
        // hierarchical depth, kept from frame to frame).
        const bool geometry_active = geometry_source != nullptr && scene.statistics().virtualized_meshes > 0;
        GeometryBuffers geometry{};
        History<GraphTexture> pyramid_history{};
        GraphBuffer first_counters = lit.counters;
        if (geometry_active)
        {
            if (occlusion)
            {
                pyramid_history = graph.history_texture(slot.names[std::to_underlying(ViewName::PYRAMID_HISTORY)], pyramid_description(view.extent));
            }
            geometry = declare_geometry_selection(graph, slot, inputs, lit.counters);
            // Last frame's pyramid is laid out by last frame's render extent: used only when it is this frame's.
            const bool previous_pyramid = pyramid_history.previous_valid && (slot.constants.flags & GPU_VIEW_HISTORY_VALID) != 0 &&
                                          slot.previous_render_extent.width == extent.width && slot.previous_render_extent.height == extent.height;
            geometry = geometry_cull_pass(graph, slot, inputs, GEOMETRY_CULL_FIRST, geometry, previous_pyramid ? pyramid_history.previous : GraphTexture{});
            first_counters = geometry.counters;
        }

        // First phase (or the single pass), its draws.
        const CullResult first = cull_pass(graph, slot, inputs, occlusion ? CULL_FIRST_PHASE : CULL_SINGLE, first_counters, previous_bits, {}, {});
        const auto geometry_draws = [&](std::uint32_t phase) -> std::optional<GeometryDraws>
        {
            if (!geometry_active)
            {
                return std::nullopt;
            }
            return GeometryDraws{.candidates = geometry.candidates, .lists = geometry.lists, .phase = phase};
        };
        VisibilityTargets targets = visibility_pass(graph, slot, inputs, first.draws, first.counters, RENDERER_LIST_COUNTERS, std::nullopt, geometry_draws(0));
        GraphBuffer counters = first.counters;
        GraphBuffer current_bits{};
        GraphBuffer transparent_draws = first.draws; // the single pass's (the second phase's with occlusion)
        GraphTexture pyramid{};
        if (occlusion)
        {
            // The hierarchical depth of what the first phase drew; the second phase tests every instance, and the clusters the first
            // phase hid, against it.
            pyramid = depth_pyramid_passes(graph, slot, targets.depth, pyramid_history.current);
            const CullResult second = cull_pass(graph, slot, inputs, CULL_SECOND_PHASE, counters, previous_bits, prepared.bits, pyramid);
            counters = second.counters;
            if (geometry_active)
            {
                geometry.counters = counters;
                geometry = geometry_cull_pass(graph, slot, inputs, GEOMETRY_CULL_SECOND, geometry, pyramid);
                counters = geometry.counters;
            }
            targets = visibility_pass(graph, slot, inputs, second.draws, counters, RENDERER_LIST_COUNTERS + RENDERER_DRAW_LISTS, targets, geometry_draws(1));
            current_bits = second.bits;
            transparent_draws = second.draws;
        }
        if (geometry_active && software_rasterized(slot))
        {
            // The small clusters both phases handed to the software rasterizer (not in the hierarchical depth: fewer occluders, never a
            // wrong cull).
            targets = software_rasterizer_passes(graph, slot, inputs, geometry, targets);
        }

        // Resolve: the G-buffer, the tiles of each shading model, and the debug views made of the G-buffer.
        struct Resolve
        {
            FrameInputs inputs{};
            GraphTexture visibility{};
            GraphTexture pyramid{};
            GraphBuffer previous_bits{};
            GraphBuffer tiles{};
            GraphBuffer counters{};
            GraphTexture color{};
            GraphTexture normal{};
            GraphTexture base_color{};
            GraphTexture emissive{};
            GraphTexture specular{};
            GraphTexture extension{};
            GraphTexture motion{};
            GraphBuffer candidates{};
            GraphBuffer feedback{};
            GraphBuffer runtime_feedback{};
            std::uint32_t view_word{0};
            std::uint32_t width{0};
            std::uint32_t height{0};
            std::uint32_t tile_count{0};
        };
        // Screen-space reflections read last frame's shaded color: the view's color is then a history.
        History<GraphTexture> color_history{};
        const bool screen_reflections = reflection_method(slot) == ReflectionMethod::SCREEN_SPACE && !slot.capture && !slot.shadow;
        if (screen_reflections)
        {
            color_history = graph.history_texture(slot.names[std::to_underlying(ViewName::COLOR_HISTORY)],
                                                  {.format = RENDERER_COLOR_FORMAT, .size = size, .debug_name = "renderer: color"});
        }
        const bool writes_feedback = texture_frame.feedback && !slot.capture && !slot.shadow;
        const GraphBuffer feedback = writes_feedback ? texture_source->feedback(graph) : GraphBuffer{};
        // The material extensions only while the scene holds an extended material (render-design.md R12b).
        const bool extended_materials = scene.extended_materials() > 0;
        const bool writes_runtime_feedback = runtime_textures != nullptr && runtime_textures->frame().feedback.is_valid() && !slot.capture && !slot.shadow;
        const Resolve& resolved = graph.add_compute_pass<Resolve>(
            slot.names[std::to_underlying(ViewName::RESOLVE)],
            [&](PassBuilder& pass, Resolve& data)
            {
                data.inputs = inputs;
                data.view_word = view_word;
                data.width = extent.width;
                data.height = extent.height;
                data.tile_count = tile_count;
                data.visibility = targets.visibility;
                pass.read(targets.visibility, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                for (const GraphBuffer buffer : {inputs.constants, inputs.instances, inputs.meshes, inputs.materials, inputs.vertices, inputs.indices})
                {
                    pass.read(buffer, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                if (previous_bits.is_valid())
                {
                    data.previous_bits = previous_bits;
                    pass.read(previous_bits, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                if (pyramid.is_valid())
                {
                    data.pyramid = pyramid;
                    pass.read(pyramid, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::all());
                }
                data.tiles = pass.read_write(prepared.tiles, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.counters = pass.read_write(counters, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                if (geometry_active)
                {
                    data.candidates = geometry.candidates;
                    pass.read(geometry.candidates, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                if (writes_feedback)
                {
                    data.feedback = pass.read_write(feedback, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                }
                if (runtime_textures != nullptr)
                {
                    // The runtime textures' pools as this frame's tiles left them, and their feedback.
                    for (const GraphTexture pool : runtime_textures->frame().pools)
                    {
                        if (pool.is_valid())
                        {
                            pass.read(pool, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::all());
                        }
                    }
                    if (writes_runtime_feedback)
                    {
                        data.runtime_feedback = pass.read_write(runtime_textures->frame().feedback, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                    }
                }
                const auto target = [&](Format format, std::string_view name)
                { return pass.write(pass.create_texture({.format = format, .size = size, .debug_name = name}), ResourceState::COMPUTE_SHADER_STORAGE_WRITE); };
                data.color = screen_reflections ? pass.write(color_history.current, ResourceState::COMPUTE_SHADER_STORAGE_WRITE)
                                                : target(RENDERER_COLOR_FORMAT, "renderer: color");
                data.normal = target(RENDERER_NORMAL_FORMAT, "renderer: normal");
                data.base_color = target(RENDERER_BASE_COLOR_FORMAT, "renderer: base color");
                data.emissive = target(RENDERER_EMISSIVE_FORMAT, "renderer: emissive");
                data.specular = target(RENDERER_SPECULAR_FORMAT, "renderer: specular");
                data.motion = target(RENDERER_MOTION_FORMAT, "renderer: motion");
                if (extended_materials)
                {
                    data.extension = target(RENDERER_EXTENSION_FORMAT, "renderer: material extensions");
                }
            },
            [this](const Resolve& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(resolve->handle());
                recorder.push_constants(ResolvePush{.constants = context.storage_index(data.inputs.constants).value(),
                                                    .view_word = data.view_word,
                                                    .instances = context.storage_index(data.inputs.instances).value(),
                                                    .meshes = context.storage_index(data.inputs.meshes).value(),
                                                    .materials = context.storage_index(data.inputs.materials).value(),
                                                    .vertices = context.storage_index(data.inputs.vertices).value(),
                                                    .indices = context.storage_index(data.inputs.indices).value(),
                                                    .visibility = context.sampled_index(data.visibility).value(),
                                                    .color = context.storage_index(data.color).value(),
                                                    .normal = context.storage_index(data.normal).value(),
                                                    .base_color = context.storage_index(data.base_color).value(),
                                                    .previous_bits = data.previous_bits.is_valid() ? context.storage_index(data.previous_bits).value() : 0U,
                                                    .depth_pyramid = data.pyramid.is_valid() ? context.sampled_index(data.pyramid, TextureRange::all()).value() : 0U,
                                                    .has_depth_pyramid = data.pyramid.is_valid() ? 1U : 0U,
                                                    .emissive = context.storage_index(data.emissive).value(),
                                                    .specular = context.storage_index(data.specular).value(),
                                                    .tiles = context.storage_index(data.tiles).value(),
                                                    .counters = context.storage_index(data.counters).value(),
                                                    .tile_count = data.tile_count,
                                                    .candidates = data.candidates.is_valid() ? context.storage_index(data.candidates).value() : 0U,
                                                    .feedback = data.feedback.is_valid() ? context.storage_index(data.feedback).value() : NO_TEXTURE,
                                                    .runtime_feedback = data.runtime_feedback.is_valid() ? context.storage_index(data.runtime_feedback).value()
                                                                                                         : NO_TEXTURE,
                                                    .motion = context.storage_index(data.motion).value(),
                                                    .extension = data.extension.is_valid() ? context.storage_index(data.extension).value() : NO_TEXTURE});
                recorder.dispatch(groups(data.width, RENDERER_IMAGE_WORKGROUP), groups(data.height, RENDERER_IMAGE_WORKGROUP));
            });
        if (writes_feedback)
        {
            texture_source->feedback_written(graph, resolved.feedback);
        }
        if (writes_runtime_feedback)
        {
            runtime_textures->feedback_written(resolved.runtime_feedback);
        }

        slot.geometry = ViewGeometry{.geometry_candidates = geometry.candidates,
                                     .geometry_lists = geometry.lists,
                                     .visibility = targets.visibility,
                                     .depth = targets.depth,
                                     .pyramid = pyramid,
                                     .normal = resolved.normal,
                                     .base_color = resolved.base_color,
                                     .emissive = resolved.emissive,
                                     .specular = resolved.specular,
                                     .extension = resolved.extension,
                                     .motion = resolved.motion,
                                     .color = resolved.color,
                                     .previous_color = screen_reflections && color_history.previous_valid ? color_history.previous : GraphTexture{},
                                     .sky_view = sky_view,
                                     .aerial_perspective = aerial_perspective,
                                     .tiles = resolved.tiles,
                                     .counters = resolved.counters,
                                     .clusters = lit.clusters,
                                     .current_bits = current_bits,
                                     .transparent_draws = transparent_draws,
                                     .view_word = view_word,
                                     .tile_count = tile_count};
        slot.geometry_declared = true;
    }

    /// A view's shading, output and counters (after the frame's shadows: a virtual shadow map's pages need every view's geometry).
    // Whether view `slot` traces rays (a tracer, and a view of the application's).
    [[nodiscard]] auto traces_rays(const ViewSlot& slot) const noexcept -> bool
    {
        return tracing != TraceMethod::NONE && !slot.capture && !slot.shadow;
    }

    // A view's reflections as drawn: RAY_TRACED falls back to SCREEN_SPACE without rays (render-design.md R10c).
    [[nodiscard]] auto reflection_method(const ViewSlot& slot) const noexcept -> ReflectionMethod
    {
        const ReflectionMethod method = slot.description.reflections;
        return method == ReflectionMethod::RAY_TRACED && !traces_rays(slot) ? ReflectionMethod::SCREEN_SPACE : method;
    }

    // A view's ambient occlusion as drawn: RAY_TRACED falls back to SCREEN_SPACE without rays.
    [[nodiscard]] auto occlusion_method(const ViewSlot& slot) const noexcept -> AmbientOcclusionMethod
    {
        const AmbientOcclusionMethod method = slot.description.ambient_occlusion;
        return method == AmbientOcclusionMethod::RAY_TRACED && !traces_rays(slot) ? AmbientOcclusionMethod::SCREEN_SPACE : method;
    }

    // Whether a view traces its shadows (else the maps).
    [[nodiscard]] auto traces_shadows(const ViewSlot& slot) const noexcept -> bool
    {
        return slot.description.shadows == ShadowSource::RAY_TRACED && traces_rays(slot);
    }

    // A pass of renderer_traced.glsl over view `slot` in mode `mode`, written into a new texture of format `format`.
    auto declare_traced_pass(RenderGraph& graph,
                             const ViewSlot& slot,
                             const FrameInputs& inputs,
                             ViewName name,
                             std::uint32_t mode,
                             Format format,
                             std::string_view debug_name) -> GraphTexture
    {
        struct Traced
        {
            FrameInputs inputs{};
            TraceInputs trace{};
            GraphTexture depth{};
            GraphTexture normal{};
            GraphTexture target{};
            std::uint32_t view_word{0};
            std::uint32_t mode{0};
        };
        const ViewGeometry& geometry = slot.geometry;
        const Extent extent = slot.render_extent;
        const Traced& traced = graph.add_compute_pass<Traced>(
            slot.names[std::to_underlying(name)],
            [&](PassBuilder& pass, Traced& data)
            {
                data.inputs = inputs;
                data.trace = trace;
                data.view_word = geometry.view_word;
                data.mode = mode;
                data.depth = geometry.depth;
                data.normal = geometry.normal;
                pass.read(inputs.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(geometry.depth, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                pass.read(geometry.normal, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                if (trace.method == TraceMethod::HARDWARE)
                {
                    pass.read(trace.structure, ResourceState::ACCELERATION_STRUCTURE_READ);
                }
                else
                {
                    pass.read(trace.scene, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    pass.read(trace.pool, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                pass.read(inputs.vertices, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(inputs.indices, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(inputs.lights, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                if (mode == TRACED_REFLECTION_MODE)
                {
                    pass.read(inputs.instances, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    pass.read(inputs.materials, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    pass.read(inputs.meshes, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    pass.read(inputs.ies_tables, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    pass.read(inputs.dfg, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    if (inputs.sky.enabled)
                    {
                        pass.read(inputs.sky.irradiance, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    }
                    if (inputs.sky.physical)
                    {
                        pass.read(inputs.sky.transmittance, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    }
                }
                data.target = pass.write(pass.create_texture({.format = format,
                                                              .size = TextureSize::absolute(slot.description.extent.width, slot.description.extent.height),
                                                              .debug_name = debug_name}),
                                         ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
            },
            [this, extent](const Traced& data, PassContext& context, ComputeRecorder& recorder)
            {
                const FrameInputs& frame = data.inputs;
                TracedPush push{.constants = context.storage_index(frame.constants).value(),
                                .view_word = data.view_word,
                                .depth = context.sampled_index(data.depth).value(),
                                .normal = context.sampled_index(data.normal).value(),
                                .target = context.storage_index(data.target).value(),
                                .mode = data.mode,
                                .vertices = context.storage_index(frame.vertices).value(),
                                .indices = context.storage_index(frame.indices).value(),
                                .lights = context.storage_index(frame.lights).value(),
                                .shadow_word = shadow_word(),
                                .atmosphere_word = atmosphere_word()};
                if (data.trace.method == TraceMethod::HARDWARE)
                {
                    push.structure = data.trace.structure_index.value();
                }
                else
                {
                    push.scene = context.storage_index(data.trace.scene).value();
                    push.pool = context.storage_index(data.trace.pool).value();
                }
                if (data.mode == TRACED_REFLECTION_MODE)
                {
                    push.instances = context.storage_index(frame.instances).value();
                    push.materials = context.storage_index(frame.materials).value();
                    push.meshes = context.storage_index(frame.meshes).value();
                    push.ies_tables = context.storage_index(frame.ies_tables).value();
                    push.dfg = context.sampled_index(frame.dfg).value();
                    push.irradiance = frame.sky.enabled ? context.storage_index(frame.sky.irradiance).value() : NO_TEXTURE;
                    push.transmittance = frame.sky.physical ? context.sampled_index(frame.sky.transmittance).value() : 0U;
                }
                recorder.bind_pipeline(traced_pipeline->handle());
                recorder.push_constants(push);
                recorder.dispatch(groups(extent.width, RENDERER_IMAGE_WORKGROUP), groups(extent.height, RENDERER_IMAGE_WORKGROUP));
            });
        return traced.target;
    }

    /// The probe volumes' passes (render-design.md R10d): their atlases imported (cleared on their first frame), every probe's rays
    /// (their hits lit by last frame's atlases: light bounces once more each frame), then each probe's texels blended in; the shading
    /// of every view reads what the update left (probe_irradiance, probe_distance).
    void declare_probe_volumes(RenderGraph& graph,
                               const FrameInputs& inputs)
    {
        probe_irradiance = {};
        probe_distance = {};
        statistics.probes_updated = 0;
        statistics.probe_atlases_cleared = false;
        const std::uint32_t probes = scene.probe_count();
        if (probe_pipeline == nullptr || probe_irradiance_atlas == nullptr || probes == 0)
        {
            return;
        }
        const auto import_atlas = [&graph, this](Image& image)
        {
            ImportedTexture imported = ImportedTexture::of(image);
            imported.initial_state = probe_atlases_written ? ResourceState::SHADER_SAMPLED_READ : ResourceState::UNDEFINED;
            imported.final_state = ResourceState::SHADER_SAMPLED_READ;
            return graph.import_texture(imported);
        };
        GraphTexture irradiance_texture = import_atlas(*probe_irradiance_atlas);
        GraphTexture distance_texture = import_atlas(*probe_distance_atlas);
        if (!probe_atlases_written)
        {
            // Their first frame: zeroed (the rays and the shading then read finite values everywhere).
            struct Clear
            {
                GraphTexture irradiance{};
                GraphTexture distance{};
                std::uint32_t texels{0};
            };
            const Clear& cleared = graph.add_compute_pass<Clear>(
                "renderer: probe atlases cleared",
                [&](PassBuilder& pass, Clear& data)
                {
                    data.irradiance = pass.write(irradiance_texture, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                    data.distance = pass.write(distance_texture, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                    data.texels = probe_distance_atlas->extent().width * probe_distance_atlas->extent().height;
                },
                [this](const Clear& data, PassContext& context, ComputeRecorder& recorder)
                {
                    recorder.bind_pipeline(probe_pipeline->handle());
                    recorder.push_constants(ProbePush{.mode = PROBE_CLEAR_MODE,
                                                      .irradiance = context.storage_index(data.irradiance).value(),
                                                      .distance = context.storage_index(data.distance).value()});
                    const std::uint32_t workgroups = groups(data.texels, PROBE_WORKGROUP);
                    const std::uint32_t across = std::min(workgroups, MAXIMUM_WORKGROUPS);
                    recorder.dispatch(across, groups(workgroups, across), 1);
                });
            irradiance_texture = cleared.irradiance;
            distance_texture = cleared.distance;
            probe_atlases_written = true;
            statistics.probe_atlases_cleared = true;
        }

        // Every probe's rays.
        struct Rays
        {
            FrameInputs inputs{};
            TraceInputs trace{};
            GraphTexture irradiance{};
            GraphTexture distance{};
            GraphBuffer rays{};
            std::uint32_t probes{0};
            std::uint32_t light_count{0};
        };
        const std::uint64_t ray_bytes = std::uint64_t{description.scene.maximum_probes} * description.probe_rays * 16;
        const Rays& traced = graph.add_compute_pass<Rays>(
            "renderer: probe rays",
            [&](PassBuilder& pass, Rays& data)
            {
                data.inputs = inputs;
                data.trace = trace;
                data.probes = probes;
                data.light_count = light_slots;
                data.irradiance = irradiance_texture;
                data.distance = distance_texture;
                pass.read(irradiance_texture, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                pass.read(distance_texture, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                for (const GraphBuffer buffer : {inputs.constants, inputs.vertices, inputs.indices, inputs.instances, inputs.materials, inputs.meshes, inputs.lights,
                                                 inputs.ies_tables})
                {
                    pass.read(buffer, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                if (trace.method == TraceMethod::HARDWARE)
                {
                    pass.read(trace.structure, ResourceState::ACCELERATION_STRUCTURE_READ);
                }
                else
                {
                    pass.read(trace.scene, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    pass.read(trace.pool, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                if (inputs.sky.enabled)
                {
                    pass.read(inputs.sky.irradiance, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    pass.read(inputs.sky.specular, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::all());
                }
                if (inputs.sky.physical)
                {
                    pass.read(inputs.sky.transmittance, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                }
                data.rays = pass.write(pass.create_buffer({.size = ray_bytes, .debug_name = "renderer: probe rays"}), ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
            },
            [this](const Rays& data, PassContext& context, ComputeRecorder& recorder)
            {
                const FrameInputs& frame = data.inputs;
                ProbePush push{.constants = context.storage_index(frame.constants).value(),
                               .volume_word = volume_word(),
                               .volume_count = scene.probe_volume_slots(),
                               .probe_count = data.probes,
                               .rays = description.probe_rays,
                               .ray_buffer = context.storage_index(data.rays).value(),
                               .mode = PROBE_RAYS_MODE,
                               .vertices = context.storage_index(frame.vertices).value(),
                               .indices = context.storage_index(frame.indices).value(),
                               .instances = context.storage_index(frame.instances).value(),
                               .materials = context.storage_index(frame.materials).value(),
                               .meshes = context.storage_index(frame.meshes).value(),
                               .lights = context.storage_index(frame.lights).value(),
                               .ies_tables = context.storage_index(frame.ies_tables).value(),
                               .irradiance = context.sampled_index(data.irradiance).value(),
                               .distance = context.sampled_index(data.distance).value(),
                               .linear_sampler = linear_sampler->bindless_index().value(),
                               .environment = frame.sky.enabled ? context.sampled_index(frame.sky.specular, TextureRange::all()).value() : NO_TEXTURE,
                               .transmittance = frame.sky.physical ? context.sampled_index(frame.sky.transmittance).value() : 0U,
                               .light_count = data.light_count,
                               .atmosphere_word = frame.sky.enabled ? atmosphere_word() : NO_TEXTURE,
                               .sky_irradiance = frame.sky.enabled ? context.storage_index(frame.sky.irradiance).value() : NO_TEXTURE,
                               .origin_height = static_cast<float>(origin.y)};
                if (data.trace.method == TraceMethod::HARDWARE)
                {
                    push.structure = data.trace.structure_index.value();
                }
                else
                {
                    push.scene = context.storage_index(data.trace.scene).value();
                    push.pool = context.storage_index(data.trace.pool).value();
                }
                recorder.bind_pipeline(probe_pipeline->handle());
                recorder.push_constants(push);
                // A row of at most MAXIMUM_WORKGROUPS workgroups, as many rows as needed (the shader numbers the rays row after row).
                const std::uint32_t workgroups = groups(data.probes * description.probe_rays, PROBE_WORKGROUP);
                const std::uint32_t across = std::min(workgroups, MAXIMUM_WORKGROUPS);
                recorder.dispatch(across, groups(workgroups, across), 1);
            });

        // Each probe's texels: a workgroup a probe.
        struct Update
        {
            GraphBuffer constants{};
            GraphBuffer rays{};
            GraphTexture irradiance{};
            GraphTexture distance{};
            std::uint32_t probes{0};
        };
        const Update& updated = graph.add_compute_pass<Update>(
            "renderer: probe update",
            [&](PassBuilder& pass, Update& data)
            {
                data.constants = inputs.constants;
                data.probes = probes;
                pass.read(inputs.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                data.rays = traced.rays;
                pass.read(traced.rays, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                data.irradiance = pass.read_write(irradiance_texture, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.distance = pass.read_write(distance_texture, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
            },
            [this](const Update& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(probe_pipeline->handle());
                for (std::uint32_t first = 0; first < data.probes; first += MAXIMUM_WORKGROUPS)
                {
                    recorder.push_constants(ProbePush{.constants = context.storage_index(data.constants).value(),
                                                      .volume_word = volume_word(),
                                                      .volume_count = scene.probe_volume_slots(),
                                                      .probe_count = data.probes,
                                                      .rays = description.probe_rays,
                                                      .ray_buffer = context.storage_index(data.rays).value(),
                                                      .mode = PROBE_UPDATE_MODE,
                                                      .irradiance = context.storage_index(data.irradiance).value(),
                                                      .distance = context.storage_index(data.distance).value(),
                                                      .first_probe = first});
                    recorder.dispatch(std::min(data.probes - first, MAXIMUM_WORKGROUPS), 1, 1);
                }
            });
        probe_irradiance = updated.irradiance;
        probe_distance = updated.distance;
        statistics.probes_updated = probes;
        scene.mark_probe_volumes_updated();
    }

    // The ambient occlusion blur (renderer_ambient_occlusion.comp mode 1) of `source` over view `slot`: the mean over each pixel's
    // 4 × 4 block on its plane.
    auto declare_blur_pass(RenderGraph& graph,
                           const ViewSlot& slot,
                           const FrameInputs& inputs,
                           ViewName name,
                           GraphTexture source,
                           std::string_view debug_name) -> GraphTexture
    {
        struct Blur
        {
            GraphBuffer constants{};
            GraphTexture depth{};
            GraphTexture normal{};
            GraphTexture source{};
            GraphTexture target{};
            std::uint32_t view_word{0};
        };
        const ViewGeometry& geometry = slot.geometry;
        const Extent extent = slot.render_extent;
        const Blur& blurred = graph.add_compute_pass<Blur>(
            slot.names[std::to_underlying(name)],
            [&](PassBuilder& pass, Blur& data)
            {
                data.constants = inputs.constants;
                data.view_word = geometry.view_word;
                data.depth = geometry.depth;
                data.normal = geometry.normal;
                data.source = source;
                pass.read(inputs.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(geometry.depth, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                pass.read(geometry.normal, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                pass.read(source, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                data.target = pass.write(pass.create_texture({.format = Format::R32_SFLOAT,
                                                              .size = TextureSize::absolute(slot.description.extent.width, slot.description.extent.height),
                                                              .debug_name = debug_name}),
                                         ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
            },
            [this, extent](const Blur& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(occlusion_pipeline->handle());
                recorder.push_constants(AmbientOcclusionPush{.constants = context.storage_index(data.constants).value(),
                                                             .view_word = data.view_word,
                                                             .depth = context.sampled_index(data.depth).value(),
                                                             .normal = context.sampled_index(data.normal).value(),
                                                             .source = context.sampled_index(data.source).value(),
                                                             .target = context.storage_index(data.target).value(),
                                                             .mode = 1});
                recorder.dispatch(groups(extent.width, RENDERER_IMAGE_WORKGROUP), groups(extent.height, RENDERER_IMAGE_WORKGROUP));
            });
        return blurred.target;
    }

    void declare_view_shading(RenderGraph& graph,
                              ViewSlot& slot,
                              const FrameInputs& inputs)
    {
        const ViewGeometry& geometry = slot.geometry;
        const ViewDescription& view = slot.description;
        const Extent extent = slot.render_extent;
        const TextureSize size = TextureSize::absolute(view.extent.width, view.extent.height);
        const std::uint32_t view_word = geometry.view_word;
        const std::uint32_t tile_count = geometry.tile_count;
        const GraphTexture sky_view = geometry.sky_view;
        const GraphTexture aerial_perspective = geometry.aerial_perspective;
        const GraphTexture pyramid = geometry.pyramid;
        const GraphBuffer current_bits = geometry.current_bits;

        // Ray-traced shadows (render-design.md R10c): a ray per pixel toward the shadowed light, blurred over the pattern's 4 × 4
        // strata of its disk when it has an angular radius.
        GraphTexture traced_shadows{};
        GraphTexture traced_shadow_rays{};
        if (traces_shadows(slot) && (shadow_constants.flags & GPU_SHADOW_ENABLED) != 0U)
        {
            traced_shadow_rays = declare_traced_pass(graph, slot, inputs, ViewName::TRACED_SHADOWS, TRACED_SHADOW_MODE, Format::R32_SFLOAT, "renderer: shadow rays");
            traced_shadows = scene.light(scene.shadowed_light()).radius > 0.0F
                                 ? declare_blur_pass(graph, slot, inputs, ViewName::TRACED_SHADOWS_BLUR, traced_shadow_rays, "renderer: traced shadows")
                                 : traced_shadow_rays;
        }

        // Ambient occlusion: the horizons (screen space) or the rays (ray traced), then the blur over the pattern's 4 × 4 turns.
        GraphTexture ambient_occlusion{};
        GraphTexture ambient_occlusion_horizons{};
        if (occlusion_method(slot) == AmbientOcclusionMethod::RAY_TRACED)
        {
            ambient_occlusion_horizons = declare_traced_pass(graph, slot, inputs, ViewName::AMBIENT_OCCLUSION, TRACED_OCCLUSION_MODE, Format::R32_SFLOAT,
                                                             "renderer: ambient occlusion rays");
            ambient_occlusion = declare_blur_pass(graph, slot, inputs, ViewName::AMBIENT_OCCLUSION_BLUR, ambient_occlusion_horizons, "renderer: ambient occlusion");
        }
        else if (occlusion_method(slot) == AmbientOcclusionMethod::SCREEN_SPACE)
        {
            struct Occlusion
            {
                GraphBuffer constants{};
                GraphTexture depth{};
                GraphTexture normal{};
                GraphTexture source{};
                GraphTexture target{};
                std::uint32_t view_word{0};
                std::uint32_t mode{0};
            };
            for (std::uint32_t mode = 0; mode < 2; ++mode)
            {
                const Occlusion& made = graph.add_compute_pass<Occlusion>(
                    slot.names[std::to_underlying(mode == 0 ? ViewName::AMBIENT_OCCLUSION : ViewName::AMBIENT_OCCLUSION_BLUR)],
                    [&](PassBuilder& pass, Occlusion& data)
                    {
                        data.constants = inputs.constants;
                        data.view_word = view_word;
                        data.mode = mode;
                        pass.read(inputs.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                        data.depth = geometry.depth;
                        data.normal = geometry.normal;
                        pass.read(geometry.depth, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                        pass.read(geometry.normal, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                        if (mode == 1)
                        {
                            data.source = ambient_occlusion_horizons;
                            pass.read(ambient_occlusion_horizons, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                        }
                        data.target = pass.write(pass.create_texture({.format = Format::R32_SFLOAT,
                                                                      .size = size,
                                                                      .debug_name = mode == 0 ? "renderer: ambient occlusion horizons"
                                                                                              : "renderer: ambient occlusion"}),
                                                 ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                    },
                    [this, extent](const Occlusion& data, PassContext& context, ComputeRecorder& recorder)
                    {
                        recorder.bind_pipeline(occlusion_pipeline->handle());
                        recorder.push_constants(AmbientOcclusionPush{.constants = context.storage_index(data.constants).value(),
                                                                     .view_word = data.view_word,
                                                                     .depth = context.sampled_index(data.depth).value(),
                                                                     .normal = context.sampled_index(data.normal).value(),
                                                                     .source = data.source.is_valid() ? context.sampled_index(data.source).value() : 0U,
                                                                     .target = context.storage_index(data.target).value(),
                                                                     .mode = data.mode});
                        recorder.dispatch(groups(extent.width, RENDERER_IMAGE_WORKGROUP), groups(extent.height, RENDERER_IMAGE_WORKGROUP));
                    });
                (mode == 0 ? ambient_occlusion_horizons : ambient_occlusion) = made.target;
            }
        }

        // Reflections: the mirror ray traced through the scene, or screen-space reflections (the nearest depths' hierarchy, then the
        // trace against last frame's color).
        GraphTexture reflections_found{};
        GraphTexture nearest_depth{};
        if (reflection_method(slot) == ReflectionMethod::RAY_TRACED)
        {
            reflections_found = declare_traced_pass(graph, slot, inputs, ViewName::REFLECTIONS, TRACED_REFLECTION_MODE, RENDERER_COLOR_FORMAT, "renderer: reflections");
        }
        else if (reflection_method(slot) == ReflectionMethod::SCREEN_SPACE && !slot.capture)
        {
            nearest_depth = depth_pyramid_passes(graph, slot, geometry.depth, {}, true);
            struct Reflections
            {
                GraphBuffer constants{};
                GraphTexture depth{};
                GraphTexture normal{};
                GraphTexture nearest{};
                GraphTexture history{};
                GraphTexture target{};
                std::uint32_t view_word{0};
            };
            const Reflections& traced = graph.add_compute_pass<Reflections>(
                slot.names[std::to_underlying(ViewName::REFLECTIONS)],
                [&](PassBuilder& pass, Reflections& data)
                {
                    data.constants = inputs.constants;
                    data.view_word = view_word;
                    pass.read(inputs.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    data.depth = geometry.depth;
                    data.normal = geometry.normal;
                    data.nearest = nearest_depth;
                    pass.read(geometry.depth, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    pass.read(geometry.normal, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    pass.read(nearest_depth, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::all());
                    if (geometry.previous_color.is_valid())
                    {
                        data.history = geometry.previous_color;
                        pass.read(geometry.previous_color, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    }
                    data.target = pass.write(pass.create_texture({.format = RENDERER_COLOR_FORMAT, .size = size, .debug_name = "renderer: reflections"}),
                                             ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                },
                [this, extent, history_extent = slot.previous_render_extent](const Reflections& data, PassContext& context, ComputeRecorder& recorder)
                {
                    recorder.bind_pipeline(reflection_pipeline->handle());
                    recorder.push_constants(ReflectionPush{.constants = context.storage_index(data.constants).value(),
                                                           .view_word = data.view_word,
                                                           .depth = context.sampled_index(data.depth).value(),
                                                           .normal = context.sampled_index(data.normal).value(),
                                                           .nearest = context.sampled_index(data.nearest, TextureRange::all()).value(),
                                                           .levels = hierarchical_depth_levels(extent.width, extent.height),
                                                           .history = data.history.is_valid() ? context.sampled_index(data.history).value() : 0U,
                                                           .history_valid = data.history.is_valid() ? 1U : 0U,
                                                           .sampler_index = linear_sampler->bindless_index().value(),
                                                           .target = context.storage_index(data.target).value(),
                                                           .history_width = history_extent.width,
                                                           .history_height = history_extent.height});
                    recorder.dispatch(groups(extent.width, RENDERER_IMAGE_WORKGROUP), groups(extent.height, RENDERER_IMAGE_WORKGROUP));
                });
            reflections_found = traced.target;
        }

        // Shade: one indirect dispatch per shading model over its tiles (background, unlit, metallic-roughness).
        struct Shade
        {
            FrameInputs inputs{};
            GraphBuffer clusters{};
            GraphBuffer tiles{};
            GraphTexture visibility{};
            GraphTexture depth{};
            GraphTexture normal{};
            GraphTexture base_color{};
            GraphTexture emissive{};
            GraphTexture specular{};
            GraphTexture extension{};
            GraphTexture color{};
            GraphTexture sky_view{};
            GraphTexture aerial_perspective{};
            GraphTexture ambient_occlusion{};
            GraphTexture reflections{};
            GraphTexture shadow_rays{};
            GraphTexture probe_irradiance{};
            GraphTexture probe_distance{};
            GraphBuffer candidates{};
            std::uint32_t view_word{0};
            std::uint32_t tile_count{0};
        };
        const Shade& shaded = graph.add_compute_pass<Shade>(
            slot.names[std::to_underlying(ViewName::SHADE)],
            [&](PassBuilder& pass, Shade& data)
            {
                data.inputs = inputs;
                data.view_word = view_word;
                data.tile_count = tile_count;
                for (const GraphBuffer buffer : {inputs.constants, inputs.instances, inputs.materials, inputs.lights, inputs.ies_tables})
                {
                    pass.read(buffer, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                data.clusters = geometry.clusters;
                pass.read(geometry.clusters, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                if (geometry.geometry_candidates.is_valid())
                {
                    data.candidates = geometry.geometry_candidates;
                    pass.read(geometry.geometry_candidates, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                data.tiles = geometry.tiles;
                pass.read(geometry.tiles, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(geometry.tiles, ResourceState::INDIRECT_ARGUMENT);
                data.visibility = geometry.visibility;
                data.depth = geometry.depth;
                data.normal = geometry.normal;
                data.base_color = geometry.base_color;
                data.emissive = geometry.emissive;
                data.specular = geometry.specular;
                for (const GraphTexture texture : {geometry.visibility, geometry.depth, geometry.normal, geometry.base_color, geometry.emissive, geometry.specular})
                {
                    pass.read(texture, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                }
                if (geometry.extension.is_valid())
                {
                    data.extension = geometry.extension;
                    pass.read(geometry.extension, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                }
                pass.read(inputs.dfg, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                if (inputs.sky.enabled)
                {
                    if (inputs.sky.physical)
                    {
                        pass.read(inputs.sky.transmittance, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                        data.sky_view = sky_view;
                        pass.read(sky_view, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    }
                    if (aerial_perspective.is_valid())
                    {
                        data.aerial_perspective = aerial_perspective;
                        pass.read(aerial_perspective, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    }
                    pass.read(inputs.sky.irradiance, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    pass.read(inputs.sky.specular, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::all());
                    pass.read(inputs.sky.probes, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::all());
                }
                if (inputs.shadow_map.is_valid())
                {
                    pass.read(inputs.shadow_map, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::all());
                }
                if (inputs.virtual_pages.is_valid())
                {
                    pass.read(inputs.virtual_pages, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                if (ambient_occlusion.is_valid())
                {
                    data.ambient_occlusion = ambient_occlusion;
                    pass.read(ambient_occlusion, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                }
                if (reflections_found.is_valid())
                {
                    data.reflections = reflections_found;
                    pass.read(reflections_found, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                }
                if (traced_shadows.is_valid())
                {
                    data.shadow_rays = traced_shadows;
                    pass.read(traced_shadows, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                }
                if (probe_irradiance.is_valid())
                {
                    data.probe_irradiance = probe_irradiance;
                    data.probe_distance = probe_distance;
                    pass.read(probe_irradiance, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    pass.read(probe_distance, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                }
                data.color = pass.read_write(geometry.color, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
            },
            [this](const Shade& data, PassContext& context, ComputeRecorder& recorder)
            {
                const SkyInputs& sky = data.inputs.sky;
                const ShadePush push{.constants = context.storage_index(data.inputs.constants).value(),
                                     .view_word = data.view_word,
                                     .materials = context.storage_index(data.inputs.materials).value(),
                                     .lights = context.storage_index(data.inputs.lights).value(),
                                     .clusters = context.storage_index(data.clusters).value(),
                                     .tiles = context.storage_index(data.tiles).value(),
                                     .visibility = context.sampled_index(data.visibility).value(),
                                     .depth = context.sampled_index(data.depth).value(),
                                     .normal = context.sampled_index(data.normal).value(),
                                     .base_color = context.sampled_index(data.base_color).value(),
                                     .emissive = context.sampled_index(data.emissive).value(),
                                     .specular = context.sampled_index(data.specular).value(),
                                     .dfg = context.sampled_index(data.inputs.dfg).value(),
                                     .color = context.storage_index(data.color).value(),
                                     .tile_count = data.tile_count,
                                     .transmittance = sky.physical ? context.sampled_index(sky.transmittance).value() : 0U,
                                     .sky_view = data.sky_view.is_valid() ? context.sampled_index(data.sky_view).value() : 0U,
                                     .aerial_perspective = data.aerial_perspective.is_valid() ? context.sampled_index(data.aerial_perspective).value() : 0U,
                                     .irradiance = sky.enabled ? context.storage_index(sky.irradiance).value() : 0U,
                                     .environment = sky.enabled ? context.sampled_index(sky.specular, TextureRange::all()).value() : 0U,
                                     .probes = sky.enabled ? context.sampled_index(sky.probes, TextureRange::all()).value() : 0U,
                                     .shadow_map = data.inputs.shadow_map.is_valid() ? context.sampled_index(data.inputs.shadow_map, TextureRange::all()).value() : 0U,
                                     .virtual_pages = data.inputs.virtual_pages.is_valid() ? context.storage_index(data.inputs.virtual_pages).value() : 0U,
                                     .candidates = data.candidates.is_valid() ? context.storage_index(data.candidates).value() : 0U,
                                     .ambient_occlusion = data.ambient_occlusion.is_valid() ? context.sampled_index(data.ambient_occlusion).value() : NO_TEXTURE,
                                     .reflections = data.reflections.is_valid() ? context.sampled_index(data.reflections).value() : NO_TEXTURE,
                                     .shadow_rays = data.shadow_rays.is_valid() ? context.sampled_index(data.shadow_rays).value() : NO_TEXTURE,
                                     .probe_irradiance = data.probe_irradiance.is_valid() ? context.sampled_index(data.probe_irradiance).value() : NO_TEXTURE,
                                     .probe_distance = data.probe_distance.is_valid() ? context.sampled_index(data.probe_distance).value() : NO_TEXTURE,
                                     .extension = data.extension.is_valid() ? context.sampled_index(data.extension).value() : NO_TEXTURE};
                for (std::uint32_t model = 0; model < RENDERER_SHADING_MODELS; ++model)
                {
                    recorder.bind_pipeline(shade[model]->handle());
                    recorder.push_constants(push);
                    recorder.dispatch_indirect(context.buffer(data.tiles), std::uint64_t{model} * 3 * 4);
                }
            });

        GraphTexture color = shaded.color;

        // Transparency (render-design.md R12a): the transparent instances the culling listed, peeled into layers — layer k the nearest
        // transparent surface at each pixel nearer than the opaque one and farther than layer k − 1's —, each resolved and shaded by the
        // opaque passes' pipelines (its own G-buffer and tiles; no screen-space occlusion, reflections or traced shadows: those are the
        // opaque surfaces'), then accumulated front to back and composited over the opaque color.
        // Not in capture views (reflection probes), nor in path-traced ones (the paths replace the color).
        const bool shows_transparency = view.debug_view == DebugView::SHADED || view.debug_view == DebugView::TRANSPARENCY_LAYERS;
        const std::uint32_t transparency_layers =
            shows_transparency && !slot.capture && !(view.path_tracing && traces_rays(slot)) && geometry.transparent_draws.is_valid() ? view.transparency.layers : 0U;
        GraphTexture opaque_color{};
        GraphTexture reactive{};
        GraphTexture layer_count{};
        GraphTexture scene_motion = geometry.motion; // what the temporal anti-aliasing and motion blur follow
        GraphTexture scene_depth = geometry.depth;   // the depth that goes with it
        GraphTexture first_layer_motion{};
        std::array<GraphTexture, RENDERER_MAXIMUM_TRANSPARENCY_LAYERS> layer_visibility{};
        std::array<GraphTexture, RENDERER_MAXIMUM_TRANSPARENCY_LAYERS> layer_depth{};
        std::array<GraphTexture, RENDERER_MAXIMUM_TRANSPARENCY_LAYERS> layer_color{};
        std::array<GraphTexture, RENDERER_MAXIMUM_TRANSPARENCY_LAYERS> layer_coverage{};
        GraphTexture transmission_levels{};
        if (transparency_layers > 0)
        {
            opaque_color = color;
            if (scene.transmissive_materials() > 0)
            {
                transmission_levels = transmission_level_passes(graph, slot, color);
            }
            GraphTexture accumulation{};
            const auto layer_name = [&](std::uint32_t layer, TransparencyPass kind) -> std::string_view
            { return slot.transparency_names[layer * TRANSPARENCY_LAYER_PASSES + std::to_underlying(kind)]; };
            for (std::uint32_t layer = 0; layer < transparency_layers; ++layer)
            {
                // The layer's tiles and counters cleared (the opaque view's are left as they are).
                struct LayerPrepare
                {
                    GraphBuffer counters{};
                    GraphBuffer tiles{};
                };
                const LayerPrepare& cleared = graph.add_compute_pass<LayerPrepare>(
                    layer_name(layer, TransparencyPass::PREPARE),
                    [&](PassBuilder& pass, LayerPrepare& data)
                    {
                        data.counters = pass.write(pass.create_buffer({.size = COUNTER_BYTES, .debug_name = "renderer: transparency counters"}),
                                                   ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                        data.tiles = pass.write(pass.create_buffer({.size = tile_buffer_bytes(view.extent), .debug_name = "renderer: transparency tiles"}),
                                                ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                    },
                    [this](const LayerPrepare& data, PassContext& context, ComputeRecorder& recorder)
                    {
                        recorder.bind_pipeline(prepare->handle());
                        recorder.push_constants(PreparePush{.counters = context.storage_index(data.counters).value(),
                                                            .bits = 0,
                                                            .bit_words = 0,
                                                            .tiles = context.storage_index(data.tiles).value()});
                        recorder.dispatch(groups(std::max(RENDERER_COUNTER_WORDS, RENDERER_TILE_HEADER_WORDS), RENDERER_CULLING_WORKGROUP));
                    });

                // Peel: the nearest transparent fragments between the opaque surface and the layer before.
                struct Peel
                {
                    FrameInputs inputs{};
                    GraphBuffer draws{};
                    GraphBuffer counters{};
                    GraphTexture opaque_depth{};
                    GraphTexture previous_depth{};
                    GraphTexture visibility{};
                    GraphTexture depth{};
                    std::uint32_t view_word{0};
                    Extent area{};
                };
                const GraphTexture previous_depth = layer == 0 ? GraphTexture{} : layer_depth[layer - 1];
                const Peel& peeled = graph.add_raster_pass<Peel>(
                    layer_name(layer, TransparencyPass::PEEL),
                    [&](PassBuilder& pass, Peel& data)
                    {
                        data.inputs = inputs;
                        data.view_word = view_word;
                        data.area = extent;
                        data.draws = geometry.transparent_draws;
                        data.counters = geometry.counters;
                        pass.read(geometry.transparent_draws, ResourceState::INDIRECT_ARGUMENT);
                        pass.read(geometry.counters, ResourceState::INDIRECT_ARGUMENT);
                        pass.read(inputs.constants, ResourceState::VERTEX_SHADER_STORAGE_READ);
                        pass.read(inputs.instances, ResourceState::VERTEX_SHADER_STORAGE_READ);
                        pass.read(inputs.vertices, ResourceState::VERTEX_SHADER_STORAGE_READ);
                        pass.read(inputs.materials, ResourceState::SHADER_STORAGE_READ);
                        pass.read(inputs.indices, ResourceState::INDEX_BUFFER);
                        data.opaque_depth = geometry.depth;
                        pass.read(geometry.depth, ResourceState::FRAGMENT_SHADER_SAMPLED_READ);
                        if (previous_depth.is_valid())
                        {
                            data.previous_depth = previous_depth;
                            pass.read(previous_depth, ResourceState::FRAGMENT_SHADER_SAMPLED_READ);
                        }
                        data.visibility = pass.color_attachment(
                            pass.create_texture({.format = RENDERER_VISIBILITY_FORMAT, .size = size, .debug_name = "renderer: transparency visibility"}), 0,
                            Load::clear({0.0F, 0.0F, 0.0F, 0.0F}));
                        data.depth = pass.depth_attachment(
                            pass.create_texture({.format = RENDERER_DEPTH_FORMAT, .size = size, .debug_name = "renderer: transparency depth"}),
                            Load::clear_depth(0.0F));
                    },
                    [this](const Peel& data, PassContext& context, RenderingCommands& commands)
                    {
                        set_render_area(commands, data.area);
                        if (instance_slots == 0)
                        {
                            return;
                        }
                        commands.bind_index_buffer(context.buffer(data.inputs.indices), 0, IndexType::UNSIGNED_INTEGER_32);
                        const PeelPush push{.constants = context.storage_index(data.inputs.constants).value(),
                                            .view_word = data.view_word,
                                            .instances = context.storage_index(data.inputs.instances).value(),
                                            .vertices = context.storage_index(data.inputs.vertices).value(),
                                            .materials = context.storage_index(data.inputs.materials).value(),
                                            .opaque_depth = context.sampled_index(data.opaque_depth).value(),
                                            .previous_depth = data.previous_depth.is_valid() ? context.sampled_index(data.previous_depth).value() : NO_TEXTURE};
                        const std::uint64_t list_bytes = std::uint64_t{description.scene.maximum_instances} * DRAW_BYTES;
                        for (std::uint32_t list = 0; list < RENDERER_TRANSPARENT_LISTS; ++list)
                        {
                            commands.bind_pipeline(transparency_peel[list]->handle());
                            commands.push_constants(push);
                            commands.draw_indexed_indirect_count({.buffer = context.buffer(data.draws),
                                                                  .offset = (RENDERER_DRAW_LISTS + list) * list_bytes,
                                                                  .draw_count = instance_slots,
                                                                  .stride = static_cast<std::uint32_t>(DRAW_BYTES)},
                                                                 {.buffer = context.buffer(data.counters),
                                                                  .offset = std::uint64_t{RENDERER_TRANSPARENT_LIST_COUNTERS + list} * 4,
                                                                  .maximum_draw_count = instance_slots});
                        }
                    });
                layer_visibility[layer] = peeled.visibility;
                layer_depth[layer] = peeled.depth;

                // Resolve: the layer's G-buffer, coverage and tiles (its motion is thrown away: the opaque surface's is the view's).
                struct LayerResolve
                {
                    FrameInputs inputs{};
                    GraphTexture visibility{};
                    GraphBuffer tiles{};
                    GraphBuffer counters{};
                    GraphTexture color{};
                    GraphTexture normal{};
                    GraphTexture base_color{};
                    GraphTexture emissive{};
                    GraphTexture specular{};
                    GraphTexture motion{};
                    GraphTexture coverage{};
                    GraphTexture extension{};
                    GraphTexture transmission{};
                    std::uint32_t view_word{0};
                    std::uint32_t width{0};
                    std::uint32_t height{0};
                    std::uint32_t tile_count{0};
                };
                const LayerResolve& resolved = graph.add_compute_pass<LayerResolve>(
                    layer_name(layer, TransparencyPass::RESOLVE),
                    [&](PassBuilder& pass, LayerResolve& data)
                    {
                        data.inputs = inputs;
                        data.view_word = view_word;
                        data.width = extent.width;
                        data.height = extent.height;
                        data.tile_count = tile_count;
                        data.visibility = peeled.visibility;
                        pass.read(peeled.visibility, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                        for (const GraphBuffer buffer : {inputs.constants, inputs.instances, inputs.meshes, inputs.materials, inputs.vertices, inputs.indices})
                        {
                            pass.read(buffer, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                        }
                        data.tiles = pass.read_write(cleared.tiles, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                        data.counters = pass.read_write(cleared.counters, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                        const auto target = [&](Format format, std::string_view name)
                        { return pass.write(pass.create_texture({.format = format, .size = size, .debug_name = name}), ResourceState::COMPUTE_SHADER_STORAGE_WRITE); };
                        data.color = target(RENDERER_COLOR_FORMAT, "renderer: transparency color");
                        data.normal = target(RENDERER_NORMAL_FORMAT, "renderer: transparency normal");
                        data.base_color = target(RENDERER_BASE_COLOR_FORMAT, "renderer: transparency base color");
                        data.emissive = target(RENDERER_EMISSIVE_FORMAT, "renderer: transparency emissive");
                        data.specular = target(RENDERER_SPECULAR_FORMAT, "renderer: transparency specular");
                        data.motion = target(RENDERER_MOTION_FORMAT, "renderer: transparency motion");
                        data.coverage = target(RENDERER_COVERAGE_FORMAT, "renderer: transparency coverage");
                        if (geometry.extension.is_valid())
                        {
                            data.extension = target(RENDERER_EXTENSION_FORMAT, "renderer: transparency material extensions");
                        }
                        if (transmission_levels.is_valid())
                        {
                            data.transmission = target(RENDERER_TRANSMISSION_FORMAT, "renderer: transparency transmission");
                        }
                    },
                    [this](const LayerResolve& data, PassContext& context, ComputeRecorder& recorder)
                    {
                        recorder.bind_pipeline(resolve->handle());
                        recorder.push_constants(ResolvePush{.constants = context.storage_index(data.inputs.constants).value(),
                                                            .view_word = data.view_word,
                                                            .instances = context.storage_index(data.inputs.instances).value(),
                                                            .meshes = context.storage_index(data.inputs.meshes).value(),
                                                            .materials = context.storage_index(data.inputs.materials).value(),
                                                            .vertices = context.storage_index(data.inputs.vertices).value(),
                                                            .indices = context.storage_index(data.inputs.indices).value(),
                                                            .visibility = context.sampled_index(data.visibility).value(),
                                                            .color = context.storage_index(data.color).value(),
                                                            .normal = context.storage_index(data.normal).value(),
                                                            .base_color = context.storage_index(data.base_color).value(),
                                                            .previous_bits = 0U,
                                                            .depth_pyramid = 0U,
                                                            .has_depth_pyramid = 0U,
                                                            .emissive = context.storage_index(data.emissive).value(),
                                                            .specular = context.storage_index(data.specular).value(),
                                                            .tiles = context.storage_index(data.tiles).value(),
                                                            .counters = context.storage_index(data.counters).value(),
                                                            .tile_count = data.tile_count,
                                                            .candidates = 0U,
                                                            .feedback = NO_TEXTURE,
                                                            .runtime_feedback = NO_TEXTURE,
                                                            .motion = context.storage_index(data.motion).value(),
                                                            .coverage = context.storage_index(data.coverage).value(),
                                                            .extension = data.extension.is_valid() ? context.storage_index(data.extension).value()
                                                                                                   : NO_TEXTURE,
                                                            .transmission = data.transmission.is_valid() ? context.storage_index(data.transmission).value()
                                                                                                         : NO_TEXTURE});
                        recorder.dispatch(groups(data.width, RENDERER_IMAGE_WORKGROUP), groups(data.height, RENDERER_IMAGE_WORKGROUP));
                    });

                // Shade: the lit shading models over the layer's tiles (no background: where the layer has no surface its color is not
                // read).
                struct LayerShade
                {
                    FrameInputs inputs{};
                    GraphBuffer clusters{};
                    GraphBuffer tiles{};
                    GraphTexture visibility{};
                    GraphTexture depth{};
                    GraphTexture normal{};
                    GraphTexture base_color{};
                    GraphTexture emissive{};
                    GraphTexture specular{};
                    GraphTexture color{};
                    GraphTexture sky_view{};
                    GraphTexture aerial_perspective{};
                    GraphTexture probe_irradiance{};
                    GraphTexture probe_distance{};
                    GraphTexture extension{};
                    GraphTexture transmission{};
                    GraphTexture transmission_levels{};
                    std::uint32_t view_word{0};
                    std::uint32_t tile_count{0};
                };
                const LayerShade& layer_shaded = graph.add_compute_pass<LayerShade>(
                    layer_name(layer, TransparencyPass::SHADE),
                    [&](PassBuilder& pass, LayerShade& data)
                    {
                        data.inputs = inputs;
                        data.view_word = view_word;
                        data.tile_count = tile_count;
                        for (const GraphBuffer buffer : {inputs.constants, inputs.instances, inputs.materials, inputs.lights, inputs.ies_tables})
                        {
                            pass.read(buffer, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                        }
                        data.clusters = geometry.clusters;
                        pass.read(geometry.clusters, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                        data.tiles = resolved.tiles;
                        pass.read(resolved.tiles, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                        pass.read(resolved.tiles, ResourceState::INDIRECT_ARGUMENT);
                        data.visibility = peeled.visibility;
                        data.depth = peeled.depth;
                        data.normal = resolved.normal;
                        data.base_color = resolved.base_color;
                        data.emissive = resolved.emissive;
                        data.specular = resolved.specular;
                        for (const GraphTexture texture : {peeled.visibility, peeled.depth, resolved.normal, resolved.base_color, resolved.emissive, resolved.specular})
                        {
                            pass.read(texture, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                        }
                        if (resolved.extension.is_valid())
                        {
                            data.extension = resolved.extension;
                            pass.read(resolved.extension, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                        }
                        if (resolved.transmission.is_valid())
                        {
                            data.transmission = resolved.transmission;
                            data.transmission_levels = transmission_levels;
                            pass.read(resolved.transmission, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                            pass.read(transmission_levels, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                        }
                        pass.read(inputs.dfg, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                        if (inputs.sky.enabled)
                        {
                            if (inputs.sky.physical)
                            {
                                pass.read(inputs.sky.transmittance, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                                data.sky_view = sky_view;
                                pass.read(sky_view, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                            }
                            if (aerial_perspective.is_valid())
                            {
                                data.aerial_perspective = aerial_perspective;
                                pass.read(aerial_perspective, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                            }
                            pass.read(inputs.sky.irradiance, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                            pass.read(inputs.sky.specular, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::all());
                            pass.read(inputs.sky.probes, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::all());
                        }
                        if (inputs.shadow_map.is_valid())
                        {
                            pass.read(inputs.shadow_map, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::all());
                        }
                        if (inputs.virtual_pages.is_valid())
                        {
                            pass.read(inputs.virtual_pages, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                        }
                        if (probe_irradiance.is_valid())
                        {
                            data.probe_irradiance = probe_irradiance;
                            data.probe_distance = probe_distance;
                            pass.read(probe_irradiance, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                            pass.read(probe_distance, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                        }
                        data.color = pass.read_write(resolved.color, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                    },
                    [this](const LayerShade& data, PassContext& context, ComputeRecorder& recorder)
                    {
                        const SkyInputs& sky = data.inputs.sky;
                        const ShadePush push{.constants = context.storage_index(data.inputs.constants).value(),
                                             .view_word = data.view_word,
                                             .materials = context.storage_index(data.inputs.materials).value(),
                                             .lights = context.storage_index(data.inputs.lights).value(),
                                             .clusters = context.storage_index(data.clusters).value(),
                                             .tiles = context.storage_index(data.tiles).value(),
                                             .visibility = context.sampled_index(data.visibility).value(),
                                             .depth = context.sampled_index(data.depth).value(),
                                             .normal = context.sampled_index(data.normal).value(),
                                             .base_color = context.sampled_index(data.base_color).value(),
                                             .emissive = context.sampled_index(data.emissive).value(),
                                             .specular = context.sampled_index(data.specular).value(),
                                             .dfg = context.sampled_index(data.inputs.dfg).value(),
                                             .color = context.storage_index(data.color).value(),
                                             .tile_count = data.tile_count,
                                             .transmittance = sky.physical ? context.sampled_index(sky.transmittance).value() : 0U,
                                             .sky_view = data.sky_view.is_valid() ? context.sampled_index(data.sky_view).value() : 0U,
                                             .aerial_perspective = data.aerial_perspective.is_valid() ? context.sampled_index(data.aerial_perspective).value() : 0U,
                                             .irradiance = sky.enabled ? context.storage_index(sky.irradiance).value() : 0U,
                                             .environment = sky.enabled ? context.sampled_index(sky.specular, TextureRange::all()).value() : 0U,
                                             .probes = sky.enabled ? context.sampled_index(sky.probes, TextureRange::all()).value() : 0U,
                                             .shadow_map = data.inputs.shadow_map.is_valid() ? context.sampled_index(data.inputs.shadow_map, TextureRange::all()).value() : 0U,
                                             .virtual_pages = data.inputs.virtual_pages.is_valid() ? context.storage_index(data.inputs.virtual_pages).value() : 0U,
                                             .candidates = 0U,
                                             .ambient_occlusion = NO_TEXTURE,
                                             .reflections = NO_TEXTURE,
                                             .shadow_rays = NO_TEXTURE,
                                             .probe_irradiance = data.probe_irradiance.is_valid() ? context.sampled_index(data.probe_irradiance).value() : NO_TEXTURE,
                                             .probe_distance = data.probe_distance.is_valid() ? context.sampled_index(data.probe_distance).value() : NO_TEXTURE,
                                             .extension = data.extension.is_valid() ? context.sampled_index(data.extension).value() : NO_TEXTURE,
                                             .transmission = data.transmission.is_valid() ? context.sampled_index(data.transmission).value() : NO_TEXTURE,
                                             .transmission_levels = data.transmission_levels.is_valid()
                                                                        ? context.sampled_index(data.transmission_levels, TextureRange::all()).value()
                                                                        : NO_TEXTURE};
                        for (std::uint32_t model = std::to_underlying(ShadingModel::UNLIT); model < RENDERER_SHADING_MODELS; ++model)
                        {
                            recorder.bind_pipeline(shade[model]->handle());
                            recorder.push_constants(push);
                            recorder.dispatch_indirect(context.buffer(data.tiles), std::uint64_t{model} * 3 * 4);
                        }
                    });
                layer_color[layer] = layer_shaded.color;
                layer_coverage[layer] = resolved.coverage;
                if (layer == 0)
                {
                    first_layer_motion = resolved.motion;
                }

                // Accumulate the layer front to back.
                struct Accumulate
                {
                    GraphTexture color{};
                    GraphTexture coverage{};
                    GraphTexture accumulation{};
                    GraphTexture count{};
                    TransparencyPush push{};
                };
                const Accumulate& accumulated = graph.add_compute_pass<Accumulate>(
                    layer_name(layer, TransparencyPass::ACCUMULATE),
                    [&](PassBuilder& pass, Accumulate& data)
                    {
                        data.color = layer_shaded.color;
                        data.coverage = resolved.coverage;
                        pass.read(layer_shaded.color, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                        pass.read(resolved.coverage, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                        if (layer == 0)
                        {
                            data.accumulation = pass.write(pass.create_texture({.format = Format::R32G32B32A32_SFLOAT, .size = size, .debug_name = "renderer: transparency accumulation"}),
                                                           ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                            data.count = pass.write(pass.create_texture({.format = RENDERER_LAYER_COUNT_FORMAT, .size = size, .debug_name = "renderer: transparency layers"}),
                                                    ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                        }
                        else
                        {
                            data.accumulation = pass.read_write(accumulation, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                            data.count = pass.read_write(layer_count, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                        }
                        data.push = {.width = extent.width, .height = extent.height, .mode = 0, .first = layer == 0 ? 1U : 0U};
                    },
                    [this](const Accumulate& data, PassContext& context, ComputeRecorder& recorder)
                    {
                        TransparencyPush push = data.push;
                        push.color = context.sampled_index(data.color).value();
                        push.coverage = context.sampled_index(data.coverage).value();
                        push.accumulation = context.storage_index(data.accumulation).value();
                        push.layers = context.storage_index(data.count).value();
                        recorder.bind_pipeline(transparency->handle());
                        recorder.push_constants(push);
                        recorder.dispatch(groups(push.width, RENDERER_IMAGE_WORKGROUP), groups(push.height, RENDERER_IMAGE_WORKGROUP));
                    });
                accumulation = accumulated.accumulation;
                layer_count = accumulated.count;
            }

            // Composite: the accumulation over the opaque color; the reactive mask.
            struct Composite
            {
                GraphTexture opaque{};
                GraphTexture accumulation{};
                GraphTexture count{};
                GraphTexture output{};
                GraphTexture reactive{};
                GraphTexture coverage{};
                GraphTexture opaque_motion{};
                GraphTexture layer_motion{};
                GraphTexture motion{};
                GraphTexture opaque_depth{};
                GraphTexture layer_depth{};
                GraphTexture depth{};
                TransparencyPush push{};
            };
            const Composite& composited = graph.add_compute_pass<Composite>(
                slot.names[std::to_underlying(ViewName::TRANSPARENCY_COMPOSITE)],
                [&](PassBuilder& pass, Composite& data)
                {
                    data.opaque = color;
                    pass.read(color, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    data.accumulation = accumulation;
                    data.count = layer_count;
                    pass.read(accumulation, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    pass.read(layer_count, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    data.output = pass.write(pass.create_texture({.format = RENDERER_COLOR_FORMAT, .size = size, .debug_name = "renderer: transparency composite"}),
                                             ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                    data.reactive = pass.write(pass.create_texture({.format = RENDERER_COVERAGE_FORMAT, .size = size, .debug_name = "renderer: reactive"}),
                                               ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                    data.coverage = layer_coverage[0];
                    data.opaque_motion = geometry.motion;
                    data.layer_motion = first_layer_motion;
                    for (const GraphTexture texture : {layer_coverage[0], geometry.motion, first_layer_motion})
                    {
                        pass.read(texture, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    }
                    data.motion = pass.write(pass.create_texture({.format = RENDERER_MOTION_FORMAT, .size = size, .debug_name = "renderer: scene motion"}),
                                             ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                    data.opaque_depth = geometry.depth;
                    data.layer_depth = layer_depth[0];
                    pass.read(geometry.depth, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    pass.read(layer_depth[0], ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    data.depth = pass.write(pass.create_texture({.format = Format::R32_SFLOAT, .size = size, .debug_name = "renderer: scene depth"}),
                                            ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                    data.push = {.width = extent.width,
                                 .height = extent.height,
                                 .mode = 1,
                                 .debug_layers = view.debug_view == DebugView::TRANSPARENCY_LAYERS ? 1U : 0U};
                },
                [this](const Composite& data, PassContext& context, ComputeRecorder& recorder)
                {
                    TransparencyPush push = data.push;
                    push.color = context.sampled_index(data.opaque).value();
                    push.accumulation = context.storage_index(data.accumulation).value();
                    push.layers = context.storage_index(data.count).value();
                    push.output_image = context.storage_index(data.output).value();
                    push.reactive = context.storage_index(data.reactive).value();
                    push.coverage = context.sampled_index(data.coverage).value();
                    push.opaque_motion = context.sampled_index(data.opaque_motion).value();
                    push.layer_motion = context.sampled_index(data.layer_motion).value();
                    push.motion = context.storage_index(data.motion).value();
                    push.opaque_depth = context.sampled_index(data.opaque_depth).value();
                    push.layer_depth = context.sampled_index(data.layer_depth).value();
                    push.depth = context.storage_index(data.depth).value();
                    recorder.bind_pipeline(transparency->handle());
                    recorder.push_constants(push);
                    recorder.dispatch(groups(push.width, RENDERER_IMAGE_WORKGROUP), groups(push.height, RENDERER_IMAGE_WORKGROUP));
                });
            color = composited.output;
            reactive = composited.reactive;
            scene_motion = composited.motion;
            scene_depth = composited.depth;
        }

        // The reference path tracer (render-design.md R10d): a path a pixel a frame, their running mean replacing the shaded color.
        GraphTexture path_accumulation{};
        std::uint32_t path_samples = 0;
        if (view.path_tracing && traces_rays(slot))
        {
            const History<GraphTexture> history = graph.history_texture(slot.names[std::to_underlying(ViewName::PATH_HISTORY)],
                                                                        {.format = Format::R32G32B32A32_SFLOAT, .size = size, .debug_name = "renderer: path accumulation"});
            // The accumulation starts again when what the view sees changed: its constants (the camera, the extent, the debug view — not the
            // frame number, last frame's matrices or the history flag), the scene's records or geometry, or the sky.
            GpuView seen = slot.constants;
            seen.frame = 0;
            seen.previous_view_projection = {};
            seen.flags &= ~GPU_VIEW_HISTORY_VALID;
            const bool same = history.previous_valid && slot.path_samples > 0 && !scene_changed && std::memcmp(&seen, &slot.path_view, sizeof(GpuView)) == 0;
            slot.path_view = seen;
            slot.path_samples = same ? slot.path_samples + 1 : 1;
            struct Path
            {
                FrameInputs inputs{};
                TraceInputs trace{};
                GraphTexture previous{};
                GraphTexture accumulation{};
                GraphTexture color{};
                std::uint32_t view_word{0};
                std::uint32_t sample_index{0};
                std::uint32_t light_count{0};
            };
            const Path& traced = graph.add_compute_pass<Path>(
                slot.names[std::to_underlying(ViewName::PATH)],
                [&](PassBuilder& pass, Path& data)
                {
                    data.inputs = inputs;
                    data.trace = trace;
                    data.view_word = view_word;
                    data.sample_index = slot.path_samples - 1;
                    data.light_count = slot.constants.light_slots;
                    for (const GraphBuffer buffer : {inputs.constants, inputs.vertices, inputs.indices, inputs.instances, inputs.materials, inputs.meshes,
                                                     inputs.lights, inputs.ies_tables})
                    {
                        pass.read(buffer, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    }
                    if (trace.method == TraceMethod::HARDWARE)
                    {
                        pass.read(trace.structure, ResourceState::ACCELERATION_STRUCTURE_READ);
                    }
                    else
                    {
                        pass.read(trace.scene, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                        pass.read(trace.pool, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    }
                    pass.read(inputs.dfg, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    if (inputs.sky.enabled)
                    {
                        pass.read(inputs.sky.specular, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::all());
                    }
                    if (inputs.sky.physical)
                    {
                        pass.read(inputs.sky.transmittance, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    }
                    if (data.sample_index > 0)
                    {
                        data.previous = history.previous;
                        pass.read(history.previous, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    }
                    data.accumulation = pass.write(history.current, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                    data.color = pass.read_write(shaded.color, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                },
                [this, extent](const Path& data, PassContext& context, ComputeRecorder& recorder)
                {
                    const FrameInputs& frame = data.inputs;
                    PathPush push{.constants = context.storage_index(frame.constants).value(),
                                  .view_word = data.view_word,
                                  .previous = data.previous.is_valid() ? context.sampled_index(data.previous).value() : 0U,
                                  .accumulation = context.storage_index(data.accumulation).value(),
                                  .color = context.storage_index(data.color).value(),
                                  .sample_index = data.sample_index,
                                  .vertices = context.storage_index(frame.vertices).value(),
                                  .indices = context.storage_index(frame.indices).value(),
                                  .instances = context.storage_index(frame.instances).value(),
                                  .materials = context.storage_index(frame.materials).value(),
                                  .meshes = context.storage_index(frame.meshes).value(),
                                  .lights = context.storage_index(frame.lights).value(),
                                  .light_count = data.light_count,
                                  .ies_tables = context.storage_index(frame.ies_tables).value(),
                                  .dfg = context.sampled_index(frame.dfg).value(),
                                  .environment = frame.sky.enabled ? context.sampled_index(frame.sky.specular, TextureRange::all()).value() : NO_TEXTURE,
                                  .atmosphere_word = frame.sky.enabled ? atmosphere_word() : NO_TEXTURE,
                                  .transmittance = frame.sky.physical ? context.sampled_index(frame.sky.transmittance).value() : 0U,
                                  .origin_height = static_cast<float>(origin.y)};
                    if (data.trace.method == TraceMethod::HARDWARE)
                    {
                        push.structure = data.trace.structure_index.value();
                    }
                    else
                    {
                        push.scene = context.storage_index(data.trace.scene).value();
                        push.pool = context.storage_index(data.trace.pool).value();
                    }
                    recorder.bind_pipeline(path_pipeline->handle());
                    recorder.push_constants(push);
                    recorder.dispatch(groups(extent.width, RENDERER_IMAGE_WORKGROUP), groups(extent.height, RENDERER_IMAGE_WORKGROUP));
                });
            color = traced.color;
            path_accumulation = traced.accumulation;
            path_samples = slot.path_samples;
        }
        else
        {
            slot.path_samples = 0;
        }

        if (slot.capture)
        {
            slot.outputs = ViewOutputs{.color = shaded.color,
                                       .visibility = geometry.visibility,
                                       .depth = geometry.depth,
                                       .normal = geometry.normal,
                                       .base_color = geometry.base_color,
                                       .emissive = geometry.emissive,
                                       .specular = geometry.specular,
                                       .material_extensions = geometry.extension,
                                       .tiles = geometry.tiles,
                                       .clusters = geometry.clusters,
                                       .dfg = inputs.dfg,
                                       .counters = geometry.counters,
                                       .sky_view = sky_view};
            slot.declared = true;
            return;
        }

        // Temporal anti-aliasing and upscaling (render-design.md R11a): the shaded color (render extent) and last frame's output (the
        // view's extent) into this frame's output. Path-traced views accumulate instead; debug views show the render extent's values.
        const Extent output_extent = view.extent;
        const TextureSize output_size = size;
        GraphTexture temporal_output{};
        if (view.anti_aliasing == AntiAliasingMethod::TEMPORAL && !view.path_tracing && view.debug_view == DebugView::SHADED)
        {
            const History<GraphTexture> history = graph.history_texture(slot.names[std::to_underlying(ViewName::TEMPORAL_HISTORY)],
                                                                        {.format = RENDERER_TEMPORAL_FORMAT, .size = output_size,
                                                                         .debug_name = "renderer: temporal"});
            struct Temporal
            {
                GraphTexture color{};
                GraphTexture depth{};
                GraphTexture motion{};
                GraphTexture history{};
                GraphTexture output{};
                GraphTexture reactive{};
                TemporalPush push{};
            };
            const Temporal& blended = graph.add_compute_pass<Temporal>(
                slot.names[std::to_underlying(ViewName::TEMPORAL)],
                [&](PassBuilder& pass, Temporal& data)
                {
                    data.color = color;
                    data.depth = scene_depth;
                    data.motion = scene_motion;
                    pass.read(color, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    pass.read(scene_depth, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    pass.read(scene_motion, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    if (reactive.is_valid())
                    {
                        data.reactive = reactive;
                        pass.read(reactive, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    }
                    if (history.previous_valid)
                    {
                        data.history = history.previous;
                        pass.read(history.previous, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    }
                    data.output = pass.write(history.current, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                    data.push = {.render_width = extent.width,
                                 .render_height = extent.height,
                                 .output_width = output_extent.width,
                                 .output_height = output_extent.height,
                                 .jitter_x = slot.constants.jitter_x,
                                 .jitter_y = slot.constants.jitter_y,
                                 .history_valid = history.previous_valid ? 1U : 0U};
                },
                [this](const Temporal& data, PassContext& context, ComputeRecorder& recorder)
                {
                    TemporalPush push = data.push;
                    push.color = context.sampled_index(data.color).value();
                    push.depth = context.sampled_index(data.depth).value();
                    push.motion = context.sampled_index(data.motion).value();
                    push.history = data.history.is_valid() ? context.sampled_index(data.history).value() : push.color;
                    push.output_image = context.storage_index(data.output).value();
                    push.linear_sampler = linear_sampler->bindless_index().value();
                    push.reactive = data.reactive.is_valid() ? context.sampled_index(data.reactive).value() : NO_TEXTURE;
                    recorder.bind_pipeline(temporal->handle());
                    recorder.push_constants(push);
                    recorder.dispatch(groups(push.output_width, RENDERER_IMAGE_WORKGROUP), groups(push.output_height, RENDERER_IMAGE_WORKGROUP));
                });
            temporal_output = blended.output;
        }

        // The post chain (render-design.md R11b) works on the color the output shows: the temporal output (the view's extent), else
        // the color (its render extent's corner). SHADED views only: debug views show their values.
        GraphTexture shown = temporal_output.is_valid() ? temporal_output : color;
        const Extent shown_extent = temporal_output.is_valid() ? output_extent : extent;
        const bool post = view.debug_view == DebugView::SHADED;

        // Depth of field and motion blur (render-design.md R11c) on the shown color, in its corner of view-sized images; the depth and
        // the motion vectors are the render extent's (a shown pixel reads the render pixel under it). Linear distances from the
        // projection's z and w rows: (depth × a + b) / (depth × c + e), the signs chosen so the denominator is positive.
        const std::array<float, 4> distance_rows = [&]
        {
            const Matrix4 projection = camera::projection_matrix(relative_camera(camera_world(view), view.camera.orientation, view.camera.projection));
            std::array<float, 4> rows{-projection.columns[3].w, projection.columns[3].z, -projection.columns[2].w, projection.columns[2].z};
            if (rows[2] * 0.5F + rows[3] < 0.0F)
            {
                for (float& value : rows)
                {
                    value = -value;
                }
            }
            return rows;
        }();
        GraphTexture circles{};
        GraphTexture focused{};
        if (post && view.depth_of_field.f_number > 0.0F)
        {
            const DepthOfFieldDescription& lens_blur = view.depth_of_field;
            const auto& perspective = std::get<camera::PerspectiveProjection>(view.camera.projection);
            const float focal = focal_length(perspective.vertical_field_of_view, lens_blur.sensor_height);
            const DepthOfFieldPush base{.width = shown_extent.width,
                                        .height = shown_extent.height,
                                        .render_width = extent.width,
                                        .render_height = extent.height,
                                        .depth_a = distance_rows[0],
                                        .depth_b = distance_rows[1],
                                        .depth_c = distance_rows[2],
                                        .depth_e = distance_rows[3],
                                        .circle_scale = circle_of_confusion_scale(focal, lens_blur.f_number, lens_blur.focus_distance,
                                                                                  static_cast<float>(shown_extent.height) / lens_blur.sensor_height),
                                        .focus = lens_blur.focus_distance,
                                        .maximum_radius = lens_blur.maximum_radius};
            const std::uint32_t tiles_wide = groups(shown_extent.width, RENDERER_DEPTH_OF_FIELD_TILE);
            const std::uint32_t tiles_high = groups(shown_extent.height, RENDERER_DEPTH_OF_FIELD_TILE);
            struct Circles
            {
                GraphTexture depth{};
                GraphTexture circles{};
                DepthOfFieldPush push{};
            };
            const Circles& measured = graph.add_compute_pass<Circles>(
                slot.names[std::to_underlying(ViewName::CIRCLES_OF_CONFUSION)],
                [&](PassBuilder& pass, Circles& data)
                {
                    data.depth = geometry.depth;
                    pass.read(geometry.depth, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    data.circles = pass.write(pass.create_texture({.format = RENDERER_CIRCLE_OF_CONFUSION_FORMAT,
                                                                   .size = output_size,
                                                                   .debug_name = "renderer: circles of confusion"}),
                                              ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                    data.push = base;
                    data.push.mode = 0;
                },
                [this](const Circles& data, PassContext& context, ComputeRecorder& recorder)
                {
                    DepthOfFieldPush push = data.push;
                    push.depth = context.sampled_index(data.depth).value();
                    push.circles = context.storage_index(data.circles).value();
                    recorder.bind_pipeline(depth_of_field->handle());
                    recorder.push_constants(push);
                    recorder.dispatch(groups(push.width, RENDERER_IMAGE_WORKGROUP), groups(push.height, RENDERER_IMAGE_WORKGROUP));
                });
            struct Tiles
            {
                GraphTexture circles{};
                GraphTexture tiles{};
                DepthOfFieldPush push{};
            };
            const Tiles& reduced = graph.add_compute_pass<Tiles>(
                slot.names[std::to_underlying(ViewName::DEPTH_OF_FIELD_TILES)],
                [&](PassBuilder& pass, Tiles& data)
                {
                    data.circles = measured.circles;
                    pass.read(measured.circles, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    data.tiles = pass.write(pass.create_texture({.format = Format::R32_SFLOAT,
                                                                 .size = TextureSize::absolute(tiles_wide, tiles_high),
                                                                 .debug_name = "renderer: depth of field tiles"}),
                                            ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                    data.push = base;
                    data.push.mode = 1;
                },
                [this](const Tiles& data, PassContext& context, ComputeRecorder& recorder)
                {
                    DepthOfFieldPush push = data.push;
                    push.circles = context.sampled_index(data.circles).value();
                    push.tiles = context.storage_index(data.tiles).value();
                    recorder.bind_pipeline(depth_of_field->handle());
                    recorder.push_constants(push);
                    // A workgroup a tile.
                    recorder.dispatch(groups(push.width, RENDERER_DEPTH_OF_FIELD_TILE), groups(push.height, RENDERER_DEPTH_OF_FIELD_TILE));
                });
            struct Gather
            {
                GraphTexture color{};
                GraphTexture circles{};
                GraphTexture tiles{};
                GraphTexture output{};
                DepthOfFieldPush push{};
            };
            const Gather& gathered = graph.add_compute_pass<Gather>(
                slot.names[std::to_underlying(ViewName::DEPTH_OF_FIELD)],
                [&](PassBuilder& pass, Gather& data)
                {
                    data.color = shown;
                    pass.read(shown, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::mip(0));
                    data.circles = measured.circles;
                    pass.read(measured.circles, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    data.tiles = reduced.tiles;
                    pass.read(reduced.tiles, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    data.output = pass.write(pass.create_texture({.format = RENDERER_TEMPORAL_FORMAT, .size = output_size, .debug_name = "renderer: depth of field"}),
                                             ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                    data.push = base;
                    data.push.mode = 2;
                },
                [this](const Gather& data, PassContext& context, ComputeRecorder& recorder)
                {
                    DepthOfFieldPush push = data.push;
                    push.color = context.sampled_index(data.color, TextureRange::mip(0)).value();
                    push.circles = context.sampled_index(data.circles).value();
                    push.tiles = context.sampled_index(data.tiles).value();
                    push.output_image = context.storage_index(data.output).value();
                    recorder.bind_pipeline(depth_of_field->handle());
                    recorder.push_constants(push);
                    recorder.dispatch(groups(push.width, RENDERER_IMAGE_WORKGROUP), groups(push.height, RENDERER_IMAGE_WORKGROUP));
                });
            circles = measured.circles;
            focused = gathered.output;
            shown = focused;
        }
        GraphTexture blurred{};
        if (post && view.motion_blur.shutter > 0.0F)
        {
            const MotionBlurPush base{.width = shown_extent.width,
                                      .height = shown_extent.height,
                                      .render_width = extent.width,
                                      .render_height = extent.height,
                                      .depth_a = distance_rows[0],
                                      .depth_b = distance_rows[1],
                                      .depth_c = distance_rows[2],
                                      .depth_e = distance_rows[3],
                                      .velocity_scale = view.motion_blur.shutter * 0.5F * static_cast<float>(shown_extent.width) /
                                                        static_cast<float>(extent.width),
                                      .maximum_radius = view.motion_blur.maximum_radius};
            const std::uint32_t tiles_wide = groups(shown_extent.width, RENDERER_MOTION_BLUR_TILE);
            const std::uint32_t tiles_high = groups(shown_extent.height, RENDERER_MOTION_BLUR_TILE);
            struct Tiles
            {
                GraphTexture motion{};
                GraphTexture tiles{};
                MotionBlurPush push{};
            };
            const Tiles& reduced = graph.add_compute_pass<Tiles>(
                slot.names[std::to_underlying(ViewName::MOTION_BLUR_TILES)],
                [&](PassBuilder& pass, Tiles& data)
                {
                    data.motion = scene_motion;
                    pass.read(scene_motion, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    data.tiles = pass.write(pass.create_texture({.format = Format::R32G32_SFLOAT,
                                                                 .size = TextureSize::absolute(tiles_wide, tiles_high),
                                                                 .debug_name = "renderer: motion blur tiles"}),
                                            ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                    data.push = base;
                    data.push.mode = 0;
                },
                [this](const Tiles& data, PassContext& context, ComputeRecorder& recorder)
                {
                    MotionBlurPush push = data.push;
                    push.motion = context.sampled_index(data.motion).value();
                    push.tiles = context.storage_index(data.tiles).value();
                    recorder.bind_pipeline(motion_blur->handle());
                    recorder.push_constants(push);
                    // A workgroup a tile.
                    recorder.dispatch(groups(push.width, RENDERER_MOTION_BLUR_TILE), groups(push.height, RENDERER_MOTION_BLUR_TILE));
                });
            struct Gather
            {
                GraphTexture color{};
                GraphTexture motion{};
                GraphTexture depth{};
                GraphTexture tiles{};
                GraphTexture output{};
                MotionBlurPush push{};
            };
            const Gather& gathered = graph.add_compute_pass<Gather>(
                slot.names[std::to_underlying(ViewName::MOTION_BLUR)],
                [&](PassBuilder& pass, Gather& data)
                {
                    data.color = shown;
                    pass.read(shown, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::mip(0));
                    data.motion = scene_motion;
                    pass.read(scene_motion, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    data.depth = scene_depth;
                    pass.read(scene_depth, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    data.tiles = reduced.tiles;
                    pass.read(reduced.tiles, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    data.output = pass.write(pass.create_texture({.format = RENDERER_TEMPORAL_FORMAT, .size = output_size, .debug_name = "renderer: motion blur"}),
                                             ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                    data.push = base;
                    data.push.mode = 1;
                },
                [this](const Gather& data, PassContext& context, ComputeRecorder& recorder)
                {
                    MotionBlurPush push = data.push;
                    push.color = context.sampled_index(data.color, TextureRange::mip(0)).value();
                    push.motion = context.sampled_index(data.motion).value();
                    push.depth = context.sampled_index(data.depth).value();
                    push.tiles = context.sampled_index(data.tiles).value();
                    push.output_image = context.storage_index(data.output).value();
                    recorder.bind_pipeline(motion_blur->handle());
                    recorder.push_constants(push);
                    recorder.dispatch(groups(push.width, RENDERER_IMAGE_WORKGROUP), groups(push.height, RENDERER_IMAGE_WORKGROUP));
                });
            blurred = gathered.output;
            shown = blurred;
        }

        // Automatic exposure: the shown color's histogram of log2 luminance, then the metered EV100, adapted from last frame's.
        GraphBuffer exposure_buffer{};
        GraphBuffer exposure_histogram{};
        if (post && view.exposure_mode == ExposureMode::AUTOMATIC)
        {
            const History<GraphBuffer> history = graph.history_buffer(slot.names[std::to_underlying(ViewName::EXPOSURE_HISTORY)],
                                                                      {.size = std::uint64_t{RENDERER_EXPOSURE_WORDS} * 4, .debug_name = "renderer: exposure"});
            const AutomaticExposureDescription& metering = view.automatic_exposure;
            // EV100 = log2 L + log2(100 / 12.5): the histogram covers the luminances of the metered range.
            const ExposurePush base{.width = shown_extent.width,
                                    .height = shown_extent.height,
                                    .minimum_log2 = metering.minimum_ev100 - 3.0F,
                                    .maximum_log2 = metering.maximum_ev100 - 3.0F,
                                    .low = metering.low_fraction,
                                    .high = metering.high_fraction,
                                    .compensation = metering.compensation,
                                    .minimum_ev100 = metering.minimum_ev100,
                                    .maximum_ev100 = metering.maximum_ev100,
                                    .to_light = metering.adaptation_to_light,
                                    .to_dark = metering.adaptation_to_dark,
                                    .seconds = frame_seconds};
            struct Clear
            {
                GraphBuffer histogram{};
            };
            const Clear& cleared = graph.add_transfer_pass<Clear>(
                slot.names[std::to_underlying(ViewName::EXPOSURE_CLEAR)],
                [&](PassBuilder& pass, Clear& data)
                {
                    data.histogram = pass.write(pass.create_buffer({.size = std::uint64_t{RENDERER_EXPOSURE_BINS} * 4, .debug_name = "renderer: exposure histogram"}),
                                                ResourceState::TRANSFER_DESTINATION);
                },
                [](const Clear& data, PassContext& context, TransferRecorder& recorder)
                {
                    recorder.fill_buffer(context.buffer(data.histogram), 0, WHOLE_SIZE, 0);
                });
            struct Histogram
            {
                GraphTexture color{};
                GraphBuffer histogram{};
                ExposurePush push{};
            };
            const Histogram& counted = graph.add_compute_pass<Histogram>(
                slot.names[std::to_underlying(ViewName::EXPOSURE_HISTOGRAM)],
                [&](PassBuilder& pass, Histogram& data)
                {
                    data.color = shown;
                    data.push = base;
                    pass.read(shown, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                    data.histogram = pass.read_write(cleared.histogram, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                },
                [this](const Histogram& data, PassContext& context, ComputeRecorder& recorder)
                {
                    ExposurePush push = data.push;
                    push.color = context.sampled_index(data.color).value();
                    push.histogram = context.storage_index(data.histogram).value();
                    push.mode = 0;
                    recorder.bind_pipeline(exposure->handle());
                    recorder.push_constants(push);
                    recorder.dispatch(groups(push.width, 16), groups(push.height, 16));
                });
            struct Meter
            {
                GraphBuffer histogram{};
                GraphBuffer previous{};
                GraphBuffer exposure{};
                ExposurePush push{};
            };
            const Meter& metered = graph.add_compute_pass<Meter>(
                slot.names[std::to_underlying(ViewName::EXPOSURE)],
                [&](PassBuilder& pass, Meter& data)
                {
                    data.histogram = counted.histogram;
                    data.push = base;
                    pass.read(counted.histogram, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    if (history.previous_valid)
                    {
                        data.previous = history.previous;
                        pass.read(history.previous, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                    }
                    data.exposure = pass.write(history.current, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                },
                [this](const Meter& data, PassContext& context, ComputeRecorder& recorder)
                {
                    ExposurePush push = data.push;
                    push.histogram = context.storage_index(data.histogram).value();
                    push.previous = data.previous.is_valid() ? context.storage_index(data.previous).value() : NO_TEXTURE;
                    push.exposure = context.storage_index(data.exposure).value();
                    push.mode = 1;
                    recorder.bind_pipeline(exposure->handle());
                    recorder.push_constants(push);
                    recorder.dispatch(1, 1, 1);
                });
            exposure_buffer = metered.exposure;
            exposure_histogram = counted.histogram;
        }

        // Bloom: Bjørge's dual filter. The down chain from half the view's extent (each level valid in its corner: the shown color's
        // valid size halved each level), then the up chain back to its first level, each the down level plus the coarser up level.
        GraphTexture bloomed{};
        Extent bloom_extent{};
        std::uint32_t bloom_levels = 0;
        if (post && view.bloom.intensity > 0.0F)
        {
            const Extent half{.width = std::max(view.extent.width / 2, 1U), .height = std::max(view.extent.height / 2, 1U), .depth = 1};
            bloom_levels = std::min(view.bloom.levels, hierarchical_depth_levels(half.width, half.height));
            const auto valid = [&](std::uint32_t level)
            {
                return Extent{.width = std::max(shown_extent.width >> (level + 1), 1U), .height = std::max(shown_extent.height >> (level + 1), 1U), .depth = 1};
            };
            GraphTexture down = graph.create_texture({.format = RENDERER_BLOOM_FORMAT,
                                                      .size = TextureSize::absolute(half.width, half.height),
                                                      .mip_level_count = bloom_levels,
                                                      .debug_name = "renderer: bloom down"});
            struct Level
            {
                GraphTexture source{};
                GraphTexture finer{};
                GraphTexture destination{};
                GraphBuffer exposure{};
                std::uint32_t source_level{0};
                std::uint32_t level{0};
                BloomPush push{};
            };
            for (std::uint32_t level = 0; level < bloom_levels; ++level)
            {
                const Level& made = graph.add_compute_pass<Level>(
                    slot.bloom_down_names[level],
                    [&](PassBuilder& pass, Level& data)
                    {
                        const Extent source = level == 0 ? shown_extent : valid(level - 1);
                        const Extent destination = valid(level);
                        data.level = level;
                        data.source_level = level == 0 ? 0 : level - 1;
                        data.source = level == 0 ? shown : down;
                        pass.read(data.source, ResourceState::COMPUTE_SHADER_SAMPLED_READ, level == 0 ? TextureRange::mip(0) : TextureRange::mip(level - 1));
                        if (level == 0 && exposure_buffer.is_valid())
                        {
                            data.exposure = exposure_buffer;
                            pass.read(exposure_buffer, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                        }
                        data.destination = pass.write(down, ResourceState::COMPUTE_SHADER_STORAGE_WRITE, TextureRange::mip(level));
                        data.push = {.source_width = source.width,
                                     .source_height = source.height,
                                     .width = destination.width,
                                     .height = destination.height,
                                     .exposure = view.exposure,
                                     .mode = level == 0 ? 0U : 1U};
                    },
                    [this](const Level& data, PassContext& context, ComputeRecorder& recorder)
                    {
                        BloomPush push = data.push;
                        push.source = context.sampled_index(data.source, TextureRange::mip(data.source_level)).value();
                        push.destination = context.storage_index(data.destination, data.level).value();
                        push.linear_sampler = linear_sampler->bindless_index().value();
                        push.exposure_buffer = data.exposure.is_valid() ? context.storage_index(data.exposure).value() : NO_TEXTURE;
                        recorder.bind_pipeline(bloom->handle());
                        recorder.push_constants(push);
                        recorder.dispatch(groups(push.width, RENDERER_IMAGE_WORKGROUP), groups(push.height, RENDERER_IMAGE_WORKGROUP));
                    });
                down = made.destination;
            }
            GraphTexture up = down;
            std::uint32_t up_level = bloom_levels - 1; // the coarsest up level is the coarsest down level
            if (bloom_levels > 1)
            {
                GraphTexture chain = graph.create_texture({.format = RENDERER_BLOOM_FORMAT,
                                                           .size = TextureSize::absolute(half.width, half.height),
                                                           .mip_level_count = bloom_levels - 1,
                                                           .debug_name = "renderer: bloom up"});
                for (std::uint32_t step = 0; step + 1 < bloom_levels; ++step)
                {
                    const std::uint32_t level = bloom_levels - 2 - step;
                    const GraphTexture coarser = up;
                    const std::uint32_t coarser_level = up_level;
                    const Level& made = graph.add_compute_pass<Level>(
                        slot.bloom_up_names[level],
                        [&](PassBuilder& pass, Level& data)
                        {
                            const Extent source = valid(level + 1);
                            const Extent destination = valid(level);
                            data.level = level;
                            data.source_level = coarser_level;
                            data.source = coarser;
                            data.finer = down;
                            pass.read(coarser, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::mip(coarser_level));
                            pass.read(down, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::mip(level));
                            data.destination = pass.write(chain, ResourceState::COMPUTE_SHADER_STORAGE_WRITE, TextureRange::mip(level));
                            data.push = {.source_width = source.width,
                                         .source_height = source.height,
                                         .width = destination.width,
                                         .height = destination.height,
                                         .mode = 2};
                        },
                        [this](const Level& data, PassContext& context, ComputeRecorder& recorder)
                        {
                            BloomPush push = data.push;
                            push.source = context.sampled_index(data.source, TextureRange::mip(data.source_level)).value();
                            push.finer = context.sampled_index(data.finer, TextureRange::mip(data.level)).value();
                            push.destination = context.storage_index(data.destination, data.level).value();
                            push.linear_sampler = linear_sampler->bindless_index().value();
                            recorder.bind_pipeline(bloom->handle());
                            recorder.push_constants(push);
                            recorder.dispatch(groups(push.width, RENDERER_IMAGE_WORKGROUP), groups(push.height, RENDERER_IMAGE_WORKGROUP));
                        });
                    chain = made.destination;
                    up = chain;
                    up_level = level;
                }
            }
            bloomed = up;
            bloom_extent = valid(0);
        }

        // Output: the post chain's last steps and the display's encoding, at the view's extent.
        struct Output
        {
            GraphTexture color{};
            GraphTexture bloom{};
            GraphBuffer exposure{};
            GraphBuffer grading{};
            GraphTexture output{};
            OutputPush push{};
        };
        if (view.grading.is_valid() && !scene.contains(view.grading))
        {
            throw_invalid_usage(RendererSubsystem::VIEWS, "Renderer::declare",
                                std::format("view '{}' names a grading LUT the scene no longer holds", slot.name),
                                "name another grading LUT, or none, before removing it");
        }
        const bool grading = post && view.grading.is_valid() && scene.grading_lut_ready(view.grading);
        const Output& outputted = graph.add_compute_pass<Output>(
            slot.names[std::to_underlying(ViewName::OUTPUT)],
            [&](PassBuilder& pass, Output& data)
            {
                data.color = shown;
                pass.read(shown, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                if (bloomed.is_valid())
                {
                    data.bloom = bloomed;
                    pass.read(bloomed, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::mip(0));
                }
                if (exposure_buffer.is_valid())
                {
                    data.exposure = exposure_buffer;
                    pass.read(exposure_buffer, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                if (grading)
                {
                    data.grading = inputs.grading_luts;
                    pass.read(inputs.grading_luts, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                data.output = pass.write(pass.create_texture({.format = output_format(view.display.encoding), .size = output_size, .debug_name = "renderer: output"}),
                                         ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                const std::uint32_t lut_size = description.scene.grading_lut_size;
                data.push = {.width = output_extent.width,
                             .height = output_extent.height,
                             .exposure = view.exposure,
                             .color_width = shown_extent.width,
                             .color_height = shown_extent.height,
                             .flags = (post ? OUTPUT_BILINEAR : OUTPUT_DEBUG) | (static_cast<std::uint32_t>(view.tonemapper) << OUTPUT_TONEMAPPER_SHIFT) |
                                      (static_cast<std::uint32_t>(view.display.encoding) << OUTPUT_ENCODING_SHIFT),
                             .paper_white = view.display.paper_white,
                             .peak_luminance = view.display.peak_luminance,
                             .bloom_width = bloom_extent.width,
                             .bloom_height = bloom_extent.height,
                             .bloom_scale = bloom_levels == 0 ? 0.0F : 1.0F / static_cast<float>(bloom_levels),
                             .bloom_intensity = view.bloom.intensity,
                             .grading_first = grading ? scene.slot(view.grading) * lut_size * lut_size * lut_size * 3 : 0U,
                             .grading_size = lut_size,
                             .vignette = post ? view.lens.vignette : 0.0F,
                             .chromatic = post ? view.lens.chromatic_aberration : 0.0F,
                             .grain = post ? view.lens.grain : 0.0F,
                             .frame = static_cast<std::uint32_t>(graph.frame())};
            },
            [this](const Output& data, PassContext& context, ComputeRecorder& recorder)
            {
                OutputPush push = data.push;
                push.color = context.sampled_index(data.color).value();
                push.output_image = context.storage_index(data.output).value();
                push.linear_sampler = linear_sampler->bindless_index().value();
                push.bloom = data.bloom.is_valid() ? context.sampled_index(data.bloom, TextureRange::mip(0)).value() : NO_TEXTURE;
                push.exposure_buffer = data.exposure.is_valid() ? context.storage_index(data.exposure).value() : NO_TEXTURE;
                push.grading = data.grading.is_valid() ? context.storage_index(data.grading).value() : NO_TEXTURE;
                recorder.bind_pipeline(output->handle());
                recorder.push_constants(push);
                recorder.dispatch(groups(push.width, RENDERER_IMAGE_WORKGROUP), groups(push.height, RENDERER_IMAGE_WORKGROUP));
            });

        // Counters: copied into this frame's read-back buffer.
        const std::size_t readback_index = graph.frame() % slot.readbacks.size();
        Buffer& readback = *slot.readbacks[readback_index];
        ImportedBuffer imported = ImportedBuffer::of(readback);
        imported.initial_state = ResourceState::UNDEFINED;
        imported.final_state = ResourceState::HOST_READ;
        const GraphBuffer readback_buffer = graph.import_buffer(imported);
        struct CopyCounters
        {
            GraphBuffer counters{};
            GraphBuffer readback{};
        };
        graph.add_transfer_pass<CopyCounters>(
            slot.names[std::to_underlying(ViewName::COUNTERS)],
            [&](PassBuilder& pass, CopyCounters& data)
            {
                data.counters = geometry.counters;
                pass.read(geometry.counters, ResourceState::TRANSFER_SOURCE);
                data.readback = pass.write(readback_buffer, ResourceState::TRANSFER_DESTINATION);
            },
            [](const CopyCounters& data, PassContext& context, TransferRecorder& recorder)
            {
                const std::array regions{BufferCopyRegion{.size = COUNTER_BYTES}};
                recorder.copy_buffer(context.buffer(data.counters), context.buffer(data.readback), regions);
            });
        slot.readback_frames[readback_index] = graph.frame();

        slot.outputs = ViewOutputs{.output = outputted.output,
                                   .exposure = exposure_buffer,
                                   .exposure_histogram = exposure_histogram,
                                   .bloom = bloomed,
                                   .color = color,
                                   .visibility = geometry.visibility,
                                   .depth = geometry.depth,
                                   .hierarchical_depth = pyramid,
                                   .normal = geometry.normal,
                                   .base_color = geometry.base_color,
                                   .emissive = geometry.emissive,
                                   .specular = geometry.specular,
                                   .material_extensions = geometry.extension,
                                   .tiles = geometry.tiles,
                                   .clusters = geometry.clusters,
                                   .dfg = inputs.dfg,
                                   .counters = geometry.counters,
                                   .visibility_bits = current_bits,
                                   .sky_view = sky_view,
                                   .aerial_perspective = aerial_perspective,
                                   .geometry_candidates = geometry.geometry_candidates,
                                   .geometry_lists = geometry.geometry_lists,
                                   .ambient_occlusion = ambient_occlusion,
                                   .ambient_occlusion_horizons = ambient_occlusion_horizons,
                                   .reflections = reflections_found,
                                   .nearest_depth = nearest_depth,
                                   .traced_shadows = traced_shadows,
                                   .traced_shadow_rays = traced_shadows == traced_shadow_rays ? GraphTexture{} : traced_shadow_rays,
                                   .probe_irradiance = probe_irradiance,
                                   .probe_distance = probe_distance,
                                   .path_accumulation = path_accumulation,
                                   .path_samples = path_samples,
                                   .motion = scene_motion,
                                   .temporal = temporal_output,
                                   .render_extent = extent,
                                   .circles_of_confusion = circles,
                                   .depth_of_field = focused,
                                   .motion_blur = blurred,
                                   .opaque_color = opaque_color,
                                   .transmission_levels = transmission_levels,
                                   .reactive = reactive,
                                   .transparency_layers = layer_count,
                                   .layer_visibility = layer_visibility,
                                   .layer_depth = layer_depth,
                                   .layer_color = layer_color,
                                   .layer_coverage = layer_coverage};
        slot.declared = true;

        // This frame's camera and render extent are the next frame's previous.
        slot.previous_render_extent = extent;
        slot.previous_camera = camera_world(view);
        slot.previous_orientation = view.camera.orientation;
        slot.previous_projection = view.camera.projection;
        slot.has_previous = true;
    }
};

// ===================================================================================================== Renderer

Renderer::Renderer(Device& device,
                   const RendererDescription& description)
{
    constexpr std::string_view OPERATION = "Renderer::Renderer";
    // What the passes need of the device.
    static constexpr std::array<std::pair<DeviceFeature, std::string_view>, 6> NEEDED{
        std::pair{DeviceFeature::DEPTH_CLAMP, "shadow maps clamp the depth of casters between a cascade and the light"},
        std::pair{DeviceFeature::SHADER_CLIP_DISTANCE, "virtual shadow maps cut each draw at its page's edges with clip distances"},
        std::pair{DeviceFeature::DRAW_INDIRECT_COUNT, "the culling's draws are indirect, their count read from a buffer"},
        std::pair{DeviceFeature::MULTI_DRAW_INDIRECT, "one indirect command draws every instance the culling kept"},
        std::pair{DeviceFeature::DRAW_INDIRECT_FIRST_INSTANCE, "each draw record names its instance as its first instance"},
        std::pair{DeviceFeature::GEOMETRY_SHADER, "the visibility pass writes the primitive id from its fragment shader"},
    };
    for (const auto& [feature, reason] : NEEDED)
    {
        if (!device.enabled(feature))
        {
            throw_unsupported(RendererSubsystem::DEVICE, OPERATION, to_string(feature),
                              std::format("the device does not enable {}: {}", to_string(feature), reason),
                              "use a device that offers it (every desktop GPU does); request it in DeviceDescription when it is not automatic");
        }
    }
    if (description.maximum_views == 0 || description.frames_in_flight == 0 || description.record_upload_bytes < 1024 ||
        description.geometry_upload_bytes < 1024)
    {
        throw_invalid_usage(RendererSubsystem::DEVICE, OPERATION,
                            "maximum_views and frames_in_flight must be at least 1, the upload budgets at least 1 KiB",
                            "keep the RendererDescription defaults or give positive values");
    }
    if (description.probe_rays == 0 || description.probe_rays > RENDERER_MAXIMUM_PROBE_RAYS)
    {
        throw_invalid_usage(RendererSubsystem::DEVICE, OPERATION,
                            std::format("probe_rays must be in [1, {}] (given {})", RENDERER_MAXIMUM_PROBE_RAYS, description.probe_rays),
                            "keep the RendererDescription default, or give at most RENDERER_MAXIMUM_PROBE_RAYS rays a probe");
    }
    if (description.maximum_geometry_candidates == 0 || description.maximum_geometry_candidates >= (1U << 30U) || description.cluster_triangles == 0 ||
        description.cluster_triangles > RENDERER_MAXIMUM_CLUSTER_TRIANGLES)
    {
        throw_invalid_usage(RendererSubsystem::DEVICE, OPERATION,
                            std::format("maximum_geometry_candidates must be in [1, 2^30) and cluster_triangles in [1, {}] (given {} and {})",
                                        RENDERER_MAXIMUM_CLUSTER_TRIANGLES, description.maximum_geometry_candidates, description.cluster_triangles),
                            "keep the RendererDescription defaults, or give the largest cluster of the geometry drawn");
    }

    m_state = std::make_unique<State>(device, description);
    State& state = *m_state;

    // Pipelines.
    const auto module = [&state](const ShaderModuleDescription& shader) -> ShaderModuleHandle
    {
        state.modules.push_back(state.device.create_shader_module(shader));
        return state.modules.back()->handle();
    };
    const auto compute = [&](const ShaderModuleDescription& shader, std::string_view name)
    {
        return state.device.create_compute_pipeline({.shader = module(shader), .debug_name = name});
    };
    state.scatter = compute(shaders::renderer_scatter_comp, "renderer: scatter");
    state.prepare = compute(shaders::renderer_prepare_comp, "renderer: prepare culling");
    state.cull = compute(shaders::renderer_cull_comp, "renderer: cull");
    state.depth_pyramid = compute(shaders::renderer_depth_pyramid_comp, "renderer: depth pyramid");
    state.transmission_levels_pipeline = compute(shaders::renderer_transmission_levels_comp, "renderer: transmission levels");
    state.resolve = compute(shaders::renderer_resolve_comp, "renderer: resolve");
    state.output = compute(shaders::renderer_output_comp, "renderer: output");
    state.temporal = compute(shaders::renderer_temporal_comp, "renderer: temporal anti-aliasing");
    state.exposure = compute(shaders::renderer_exposure_comp, "renderer: exposure");
    state.bloom = compute(shaders::renderer_bloom_comp, "renderer: bloom");
    state.depth_of_field = compute(shaders::renderer_depth_of_field_comp, "renderer: depth of field");
    state.motion_blur = compute(shaders::renderer_motion_blur_comp, "renderer: motion blur");
    state.transparency = compute(shaders::renderer_transparency_comp, "renderer: transparency");
    state.lights_cull = compute(shaders::renderer_lights_comp, "renderer: light clusters");
    state.dfg = compute(shaders::renderer_dfg_comp, "renderer: DFG table");
    state.atmosphere = compute(shaders::renderer_atmosphere_comp, "renderer: atmosphere");
    state.environment = compute(shaders::renderer_environment_comp, "renderer: environment");
    state.irradiance = compute(shaders::renderer_irradiance_comp, "renderer: irradiance");
    state.occlusion_pipeline = compute(shaders::renderer_ambient_occlusion_comp, "renderer: ambient occlusion");
    state.reflection_pipeline = compute(shaders::renderer_reflections_comp, "renderer: reflections");
    // The shading pipelines: one per shading model, the model a specialization constant (no divergent branch on it), and the constants'
    // places and the linear sampler (the probe atlases) as more.
    state.linear_sampler = device.create_sampler({.magnification_filter = Filter::LINEAR,
                                                  .minification_filter = Filter::LINEAR,
                                                  .mipmap_mode = SamplerMipmapMode::NEAREST,
                                                  .address_mode_u = SamplerAddressMode::CLAMP_TO_EDGE,
                                                  .address_mode_v = SamplerAddressMode::CLAMP_TO_EDGE,
                                                  .address_mode_w = SamplerAddressMode::CLAMP_TO_EDGE,
                                                  .debug_name = "renderer: linear clamped"});
    state.shadow_sampler = device.create_sampler({.magnification_filter = Filter::LINEAR,
                                                  .minification_filter = Filter::LINEAR,
                                                  .mipmap_mode = SamplerMipmapMode::NEAREST,
                                                  .address_mode_u = SamplerAddressMode::CLAMP_TO_EDGE,
                                                  .address_mode_v = SamplerAddressMode::CLAMP_TO_EDGE,
                                                  .address_mode_w = SamplerAddressMode::CLAMP_TO_EDGE,
                                                  .compare_operation = CompareOperation::GREATER_OR_EQUAL,
                                                  .debug_name = "renderer: shadow comparison"});
    // The visibility pipelines, one per draw list: back faces culled or not, alpha tested or not; the same for the clusters of
    // virtualized geometry (vertex pulling, an instance per cluster).
    static constexpr std::array VISIBILITY_FORMATS{RENDERER_VISIBILITY_FORMAT};
    const ShaderModuleHandle visibility_vertex = module(shaders::renderer_visibility_vert);
    const ShaderModuleHandle geometry_vertex = module(shaders::renderer_geometry_vert);
    const ShaderModuleHandle visibility_solid = module(shaders::renderer_visibility_frag);
    const ShaderModuleHandle visibility_masked = module(shaders::renderer_visibility_masked_frag);
    for (std::uint32_t list = 0; list < RENDERER_DRAW_LISTS; ++list)
    {
        const bool masked = list >= 2;
        const bool double_sided = (list & 1U) != 0;
        GraphicsPipelineState visibility_state{.rasterization = {.cull_mode = double_sided ? CullMode::NONE : CullMode::BACK},
                                               .depth_stencil = {.depth_test = true, .depth_write = true, .depth_compare = CompareOperation::GREATER},
                                               .debug_name = LIST_NAMES[list]};
        state.visibility[list] = device.create_graphics_pipeline({.vertex_shader = visibility_vertex,
                                                                  .fragment_shader = masked ? visibility_masked : visibility_solid,
                                                                  .color_formats = VISIBILITY_FORMATS,
                                                                  .depth_format = RENDERER_DEPTH_FORMAT,
                                                                  .state = visibility_state});
        visibility_state.debug_name = GEOMETRY_LIST_NAMES[list];
        state.geometry_visibility[list] = device.create_graphics_pipeline({.vertex_shader = geometry_vertex,
                                                                           .fragment_shader = masked ? visibility_masked : visibility_solid,
                                                                           .color_formats = VISIBILITY_FORMATS,
                                                                           .depth_format = RENDERER_DEPTH_FORMAT,
                                                                           .state = visibility_state});
    }
    const ShaderModuleHandle transparency_peel = module(shaders::renderer_transparency_peel_frag);
    for (std::uint32_t list = 0; list < RENDERER_TRANSPARENT_LISTS; ++list)
    {
        state.transparency_peel[list] = device.create_graphics_pipeline(
            {.vertex_shader = visibility_vertex,
             .fragment_shader = transparency_peel,
             .color_formats = VISIBILITY_FORMATS,
             .depth_format = RENDERER_DEPTH_FORMAT,
             .state = {.rasterization = {.cull_mode = list == 1 ? CullMode::NONE : CullMode::BACK},
                       .depth_stencil = {.depth_test = true, .depth_write = true, .depth_compare = CompareOperation::GREATER},
                       .debug_name = list == 1 ? "renderer: transparency peel (double-sided)" : "renderer: transparency peel"}});
    }
    state.geometry_cull = compute(shaders::renderer_geometry_cull_comp, "renderer: cull clusters");
    if (description.geometry_mesh_shading && device.enabled(DeviceFeature::MESH_SHADER))
    {
        // Mesh shading: the same fragment shaders and states as vertex pulling.
        const ShaderModuleHandle geometry_mesh = module(shaders::renderer_geometry_mesh);
        for (std::uint32_t list = 0; list < RENDERER_DRAW_LISTS; ++list)
        {
            const bool masked = list >= 2;
            const bool double_sided = (list & 1U) != 0;
            state.geometry_mesh_visibility[list] = device.create_graphics_pipeline(
                {.fragment_shader = masked ? visibility_masked : visibility_solid,
                 .mesh_shader = geometry_mesh,
                 .color_formats = VISIBILITY_FORMATS,
                 .depth_format = RENDERER_DEPTH_FORMAT,
                 .state = {.rasterization = {.cull_mode = double_sided ? CullMode::NONE : CullMode::BACK},
                           .depth_stencil = {.depth_test = true, .depth_write = true, .depth_compare = CompareOperation::GREATER},
                           .debug_name = GEOMETRY_MESH_LIST_NAMES[list]}});
        }
    }
    if (description.software_rasterization_pixels > 0)
    {
        // The software rasterizer: one pass with 64-bit atomics where enabled, else two; its merge through the depth test.
        state.geometry_raster_wide = description.wide_software_rasterization && device.enabled(DeviceFeature::SHADER_INTEGER64_ATOMICS);
        state.geometry_raster = compute(state.geometry_raster_wide ? shaders::renderer_geometry_raster_wide_comp : shaders::renderer_geometry_raster_comp,
                                        "renderer: software rasterizer");
        state.geometry_merge = device.create_graphics_pipeline(
            {.vertex_shader = module(shaders::renderer_geometry_merge_vert),
             .fragment_shader = module(shaders::renderer_geometry_merge_frag),
             .color_formats = VISIBILITY_FORMATS,
             .depth_format = RENDERER_DEPTH_FORMAT,
             .state = {.rasterization = {.cull_mode = CullMode::NONE},
                       .depth_stencil = {.depth_test = true, .depth_write = true, .depth_compare = CompareOperation::GREATER},
                       .debug_name = "renderer: software rasterizer merge"}});
    }
    state.statistics.geometry_mesh_shading = state.geometry_mesh_visibility[0] != nullptr;
    state.statistics.wide_software_rasterization = state.geometry_raster != nullptr && state.geometry_raster_wide;

    // The shadow maps' pipelines, one per draw list: depth only (alpha tested for the masked lists), depth clamped and biased.
    const ShaderModuleHandle shadow_masked = module(shaders::renderer_shadow_masked_frag);
    for (std::uint32_t list = 0; list < RENDERER_DRAW_LISTS; ++list)
    {
        const bool masked = list >= 2;
        const bool double_sided = (list & 1U) != 0;
        GraphicsPipelineState shadow_state{.rasterization = {.cull_mode = double_sided ? CullMode::NONE : CullMode::BACK,
                                                             .depth_clamp = true,
                                                             .depth_bias = true,
                                                             .depth_bias_slope = -RENDERER_SHADOW_SLOPE_BIAS}, // reversed depth: away from the light is smaller
                                           .depth_stencil = {.depth_test = true, .depth_write = true, .depth_compare = CompareOperation::GREATER},
                                           .debug_name = SHADOW_LIST_NAMES[list]};
        state.shadow_pipelines[list] = device.create_graphics_pipeline({.vertex_shader = visibility_vertex,
                                                                        .fragment_shader = masked ? shadow_masked : ShaderModuleHandle{},
                                                                        .depth_format = RENDERER_SHADOW_FORMAT,
                                                                        .state = shadow_state});
        shadow_state.debug_name = SHADOW_GEOMETRY_LIST_NAMES[list];
        state.shadow_geometry_pipelines[list] = device.create_graphics_pipeline({.vertex_shader = geometry_vertex,
                                                                                 .fragment_shader = masked ? shadow_masked : ShaderModuleHandle{},
                                                                                 .depth_format = RENDERER_SHADOW_FORMAT,
                                                                                 .state = shadow_state});
    }
    // The virtual shadow map's passes: pages requested, the page table's frame, the culling, the clears and one pipeline per list.
    state.virtual_mark = compute(shaders::renderer_virtual_mark_comp, "renderer: virtual shadow pages requested");
    state.virtual_pages = compute(shaders::renderer_virtual_pages_comp, "renderer: virtual shadow page table");
    state.virtual_cull = compute(shaders::renderer_virtual_cull_comp, "renderer: virtual shadow culling");
    state.virtual_clear = device.create_graphics_pipeline(
        {.vertex_shader = module(shaders::renderer_virtual_clear_vert),
         .depth_format = RENDERER_SHADOW_FORMAT,
         .state = {.rasterization = {.cull_mode = CullMode::NONE},
                   .depth_stencil = {.depth_test = true, .depth_write = true, .depth_compare = CompareOperation::ALWAYS},
                   .debug_name = "renderer: virtual shadow clears"}});
    state.virtual_geometry_cull = compute(shaders::renderer_virtual_geometry_cull_comp, "renderer: virtual shadow cluster culling");
    const ShaderModuleHandle virtual_vertex = module(shaders::renderer_virtual_shadow_vert);
    const ShaderModuleHandle virtual_geometry_vertex = module(shaders::renderer_virtual_geometry_vert);
    for (std::uint32_t list = 0; list < RENDERER_DRAW_LISTS; ++list)
    {
        const bool masked = list >= 2;
        const bool double_sided = (list & 1U) != 0;
        GraphicsPipelineState virtual_state{.rasterization = {.cull_mode = double_sided ? CullMode::NONE : CullMode::BACK,
                                                              .depth_clamp = true,
                                                              .depth_bias = true,
                                                              .depth_bias_slope = -RENDERER_SHADOW_SLOPE_BIAS},
                                            .depth_stencil = {.depth_test = true, .depth_write = true, .depth_compare = CompareOperation::GREATER},
                                            .debug_name = VIRTUAL_LIST_NAMES[list]};
        state.virtual_pipelines[list] = device.create_graphics_pipeline({.vertex_shader = virtual_vertex,
                                                                         .fragment_shader = masked ? shadow_masked : ShaderModuleHandle{},
                                                                         .depth_format = RENDERER_SHADOW_FORMAT,
                                                                         .state = virtual_state});
        virtual_state.debug_name = VIRTUAL_GEOMETRY_LIST_NAMES[list];
        state.virtual_geometry_pipelines[list] = device.create_graphics_pipeline({.vertex_shader = virtual_geometry_vertex,
                                                                                  .fragment_shader = masked ? shadow_masked : ShaderModuleHandle{},
                                                                                  .depth_format = RENDERER_SHADOW_FORMAT,
                                                                                  .state = virtual_state});
    }
    for (std::uint32_t index = 0; index <= description.frames_in_flight; ++index)
    {
        state.virtual_readbacks.push_back(device.create_buffer({.size = std::uint64_t{ENUMERATOR_COUNT<VirtualShadowCounter>} * 4,
                                                                .usage = BufferUsage::TRANSFER_DESTINATION,
                                                                .location = MemoryLocation::HOST_READBACK,
                                                                .bindless = false,
                                                                .debug_name = "renderer: virtual shadow counters read back"}));
    }
    state.virtual_readback_frames.assign(description.frames_in_flight + 1, 0);
    state.virtual_invalidations.reserve(RENDERER_VIRTUAL_INVALIDATIONS);

    // The GPU scene's buffers.
    const SceneDescription& scene = description.scene;
    const auto buffer = [&device](std::uint64_t size, BufferUsage usage, std::string_view name)
    {
        return device.create_buffer({.size = size, .usage = usage, .location = MemoryLocation::DEVICE_LOCAL, .debug_name = name});
    };
    constexpr BufferUsage RECORDS = BufferUsage::STORAGE | BufferUsage::TRANSFER_DESTINATION;
    // The tracer (render-design.md R10b): hierarchies in the trace pool (software), or the pools as acceleration structures' inputs and
    // the top level's copies (hardware).
    state.tracing = State::resolve_tracing(device, description.tracing);
    if (state.tracing != TraceMethod::NONE)
    {
        state.traced_pipeline = compute(state.tracing == TraceMethod::HARDWARE ? shaders::renderer_traced_rays_comp : shaders::renderer_traced_comp,
                                        "renderer: traced effects");
        // Probe volumes (render-design.md R10d): the passes and the atlases, a block a probe (kept across frames).
        state.probe_pipeline = compute(state.tracing == TraceMethod::HARDWARE ? shaders::renderer_probes_rays_comp : shaders::renderer_probes_comp,
                                       "renderer: probe volumes");
        state.path_pipeline = compute(state.tracing == TraceMethod::HARDWARE ? shaders::renderer_path_rays_comp : shaders::renderer_path_comp,
                                      "renderer: path tracer");
        if (scene.maximum_probes != 0 && scene.maximum_probe_volumes != 0)
        {
            const auto atlas = [&device, &scene](std::uint32_t block, std::string_view name)
            {
                const std::array<std::uint32_t, 2> texels = probe_atlas_extent(scene.maximum_probes, block);
                return device.create_image({.format = Format::R16G16B16A16_SFLOAT,
                                            .extent = {.width = texels[0], .height = texels[1], .depth = 1},
                                            .usage = ImageUsage::SAMPLED | ImageUsage::STORAGE | ImageUsage::TRANSFER_SOURCE,
                                            .debug_name = name});
            };
            state.probe_irradiance_atlas = atlas(RENDERER_PROBE_IRRADIANCE_TEXELS, "renderer: probe irradiance");
            state.probe_distance_atlas = atlas(RENDERER_PROBE_DISTANCE_TEXELS, "renderer: probe distances");
        }
    }
    const bool hardware_rays = state.tracing == TraceMethod::HARDWARE;
    constexpr BufferUsage BUILD_INPUT = BufferUsage::ACCELERATION_STRUCTURE_BUILD_INPUT | BufferUsage::SHADER_DEVICE_ADDRESS;
    state.vertices = buffer(std::uint64_t{scene.maximum_vertices} * sizeof(GpuVertex), hardware_rays ? RECORDS | BUILD_INPUT : RECORDS, "renderer: vertices");
    state.statistics.tracing = state.tracing;
    if (state.tracing != TraceMethod::NONE)
    {
        state.trace_builder.reserve(scene.maximum_instances);
        state.trace_instances.reserve(scene.maximum_instances);
    }
    if (state.tracing == TraceMethod::SOFTWARE)
    {
        state.trace_pool = buffer(std::uint64_t{scene.maximum_trace_words} * 4, RECORDS, "renderer: trace pool");
    }
    if (hardware_rays)
    {
        state.bottom_levels.resize(scene.maximum_meshes);
        state.bottom_builds.reserve(scene.maximum_meshes);
        state.build_descriptions.reserve(scene.maximum_meshes);
        state.top_instances.reserve(scene.maximum_instances);
        const AccelerationStructureBuildSizes top_sizes = device.acceleration_structure_build_sizes(
            {.type = AccelerationStructureType::TOP_LEVEL, .instances = {.count = std::max(scene.maximum_instances, 1U)}});
        state.top_scratch_size = top_sizes.build_scratch_size;
        for (std::uint32_t copy = 0; copy <= description.frames_in_flight; ++copy)
        {
            State::TopLevel& top = state.top_levels.emplace_back();
            top.storage = device.create_buffer({.size = top_sizes.structure_size,
                                                .usage = BufferUsage::ACCELERATION_STRUCTURE_STORAGE | BufferUsage::SHADER_DEVICE_ADDRESS,
                                                .location = MemoryLocation::DEVICE_LOCAL,
                                                .bindless = false,
                                                .debug_name = "renderer: top-level acceleration structure"});
            top.structure = device.create_acceleration_structure({.type = AccelerationStructureType::TOP_LEVEL,
                                                                  .buffer = top.storage->handle(),
                                                                  .size = top_sizes.structure_size,
                                                                  .debug_name = "renderer: top-level acceleration structure"});
        }
    }
    state.indices = buffer(std::uint64_t{scene.maximum_indices} * 4,
                           hardware_rays ? RECORDS | BufferUsage::INDEX | BUILD_INPUT : RECORDS | BufferUsage::INDEX,
                           "renderer: indices");
    state.meshes = buffer(std::uint64_t{scene.maximum_meshes} * sizeof(GpuMesh), RECORDS, "renderer: mesh records");
    state.materials = buffer(std::uint64_t{scene.maximum_materials} * sizeof(GpuMaterial), RECORDS, "renderer: material records");
    state.instances = buffer(std::uint64_t{scene.maximum_instances} * sizeof(GpuInstance), RECORDS, "renderer: instance records");
    state.lights = buffer(std::uint64_t{scene.maximum_lights} * sizeof(GpuLight), RECORDS, "renderer: light records");
    state.ies_tables = buffer(std::uint64_t{scene.maximum_ies_profiles} * IES_TABLE_BYTES, RECORDS, "renderer: photometric tables");
    state.grading_luts = buffer(std::max(std::uint64_t{scene.maximum_grading_luts} * scene.grading_lut_size * scene.grading_lut_size * scene.grading_lut_size * 3 * 4,
                                         std::uint64_t{16}),
                                RECORDS, "renderer: grading LUTs");
    state.dfg_table = device.create_image({.format = RENDERER_DFG_FORMAT,
                                           .extent = {.width = RENDERER_DFG_SIZE, .height = RENDERER_DFG_SIZE, .depth = 1},
                                           .usage = ImageUsage::SAMPLED | ImageUsage::STORAGE | ImageUsage::TRANSFER_SOURCE | ImageUsage::TRANSFER_DESTINATION,
                                           .debug_name = "renderer: DFG table"});
    // The shading pipelines (after the scene's buffers: their photometric tables and instances are specialization constants, their
    // bindless indices fixed for the renderer's life — the push constants are full; render-design.md R12b2).
    const ShaderModuleHandle shade_module = module(shaders::renderer_shade_comp);
    const ShaderModuleHandle shade_extended_module = module(shaders::renderer_shade_extended_comp);
    static constexpr std::array<std::string_view, RENDERER_SHADING_MODELS> SHADE_NAMES{"renderer: shade (background)", "renderer: shade (unlit)",
                                                                                       "renderer: shade (standard)", "renderer: shade (extended)"};
    for (std::uint32_t model = 0; model < RENDERER_SHADING_MODELS; ++model)
    {
        const std::array constants{specialization_constant(0, model),
                                   specialization_constant(1, state.atmosphere_word()),
                                   specialization_constant(2, state.probe_word()),
                                   specialization_constant(3, state.shadow_word()),
                                   specialization_constant(4, state.volume_word()),
                                   specialization_constant(5, std::max(description.scene.maximum_probe_volumes, 1U)),
                                   specialization_constant(6, state.linear_sampler->bindless_index().value()),
                                   specialization_constant(7, state.shadow_sampler->bindless_index().value()),
                                   specialization_constant(8, state.ies_tables->bindless_index().value()),
                                   specialization_constant(9, state.instances->bindless_index().value())};
        const bool extended = model == std::to_underlying(ShadingModel::EXTENDED);
        state.shade[model] = device.create_compute_pipeline(
            {.shader = extended ? shade_extended_module : shade_module, .specialization_constants = constants, .debug_name = SHADE_NAMES[model]});
    }
    // The sky's images.
    const auto image = [&device](std::uint32_t width, std::uint32_t height, std::uint32_t layers, std::uint32_t levels, Format format, std::string_view name)
    {
        return device.create_image({.format = format,
                                    .extent = {.width = width, .height = height, .depth = 1},
                                    .mip_level_count = levels,
                                    .array_layer_count = layers,
                                    .usage = ImageUsage::SAMPLED | ImageUsage::STORAGE | ImageUsage::TRANSFER_SOURCE | ImageUsage::TRANSFER_DESTINATION,
                                    .debug_name = name});
    };
    state.transmittance_table = image(RENDERER_TRANSMITTANCE_WIDTH, RENDERER_TRANSMITTANCE_HEIGHT, 1, 1, RENDERER_ATMOSPHERE_TABLE_FORMAT,
                                      "renderer: transmittance table");
    state.multiple_scattering_table = image(RENDERER_MULTIPLE_SCATTERING_SIZE, RENDERER_MULTIPLE_SCATTERING_SIZE, 1, 1, RENDERER_ATMOSPHERE_TABLE_FORMAT,
                                            "renderer: multiple-scattering table");
    state.environment_cube = image(RENDERER_ENVIRONMENT_SIZE, RENDERER_ENVIRONMENT_SIZE, 6, RENDERER_ENVIRONMENT_LEVELS, RENDERER_ENVIRONMENT_FORMAT,
                                   "renderer: environment");
    state.specular_cube = image(RENDERER_ENVIRONMENT_SIZE, RENDERER_ENVIRONMENT_SIZE, 6, RENDERER_SPECULAR_LEVELS, RENDERER_ENVIRONMENT_FORMAT,
                                "renderer: prefiltered environment");
    const std::uint32_t probe_layers = 6 * scene.maximum_reflection_probes;
    state.probe_captures = image(RENDERER_REFLECTION_PROBE_SIZE, RENDERER_REFLECTION_PROBE_SIZE, probe_layers, RENDERER_REFLECTION_PROBE_LEVELS,
                                 RENDERER_ENVIRONMENT_FORMAT, "renderer: reflection probe captures");
    state.probe_cubes = image(RENDERER_REFLECTION_PROBE_SIZE, RENDERER_REFLECTION_PROBE_SIZE, probe_layers, RENDERER_SPECULAR_LEVELS,
                              RENDERER_ENVIRONMENT_FORMAT, "renderer: reflection probes");
    state.irradiance_buffer = device.create_buffer({.size = std::uint64_t{RENDERER_IRRADIANCE_WORDS} * 4,
                                                    .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE,
                                                    .location = MemoryLocation::DEVICE_LOCAL,
                                                    .debug_name = "renderer: environment irradiance"});
    for (std::uint32_t level = 0; level < RENDERER_ENVIRONMENT_LEVELS; ++level)
    {
        state.environment_level_names.push_back(std::format("renderer: environment level {}", level));
    }
    for (std::uint32_t level = 0; level < RENDERER_REFLECTION_PROBE_LEVELS; ++level)
    {
        state.probe_level_names.push_back(std::format("renderer: reflection probe level {}", level));
    }

    // CPU staging, reserved once (steady frames allocate nothing).
    state.views.resize(description.maximum_views + CAPTURE_FACES + RENDERER_MAXIMUM_CASCADES);
    state.view_constants.resize(description.maximum_views + CAPTURE_FACES + RENDERER_MAXIMUM_CASCADES);
    state.probe_constants.resize(scene.maximum_reflection_probes);
    state.volume_constants.resize(scene.maximum_probe_volumes);
    // The capture views (a reflection probe's six faces), after the application's.
    static constexpr std::array<std::string_view, CAPTURE_FACES> FACE_NAMES{"probe capture +X", "probe capture -X", "probe capture +Y",
                                                                            "probe capture -Y", "probe capture +Z", "probe capture -Z"};
    for (std::uint32_t face = 0; face < CAPTURE_FACES; ++face)
    {
        State::ViewSlot& slot = state.views[description.maximum_views + face];
        slot.capture = true;
        slot.description = {.extent = {.width = RENDERER_REFLECTION_PROBE_SIZE, .height = RENDERER_REFLECTION_PROBE_SIZE, .depth = 1},
                            .culling = CullingMode::FRUSTUM,
                            .exposure = 1.0F,
                            .debug_name = FACE_NAMES[face]};
        state.name_view(slot);
        slot.description.debug_name = slot.name;
    }
    // The shadow cascades' views, after the capture views.
    static constexpr std::array<std::string_view, RENDERER_MAXIMUM_CASCADES> CASCADE_NAMES{"shadow cascade 0", "shadow cascade 1", "shadow cascade 2",
                                                                                          "shadow cascade 3"};
    for (std::uint32_t cascade = 0; cascade < RENDERER_MAXIMUM_CASCADES; ++cascade)
    {
        State::ViewSlot& slot = state.views[state.cascade_slot(cascade)];
        slot.shadow = true;
        slot.description = {.extent = {.width = 1, .height = 1, .depth = 1}, .culling = CullingMode::FRUSTUM, .debug_name = CASCADE_NAMES[cascade]};
        state.name_view(slot);
        slot.description.debug_name = slot.name;
    }
    state.record_staging.resize(description.record_upload_bytes);
    state.geometry_staging.resize(description.geometry_upload_bytes);
    state.copies.reserve(256);
    state.vertex_regions.reserve(256);
    state.index_regions.reserve(256);
    state.ies_regions.reserve(scene.maximum_ies_profiles);
    state.grading_regions.reserve(std::max(scene.maximum_grading_luts, 1U));
}

Renderer::~Renderer() = default;

auto
Renderer::scene() noexcept -> Scene&
{
    return m_state->scene;
}

auto
Renderer::scene() const noexcept -> const Scene&
{
    return m_state->scene;
}

void
Renderer::set_virtual_texture_source(VirtualTextureSource* source) noexcept
{
    m_state->texture_source = source;
}

void
VirtualGeometrySource::finish_frame(RenderGraph& /*graph*/)
{
}

void
Renderer::set_virtual_geometry_source(VirtualGeometrySource* source) noexcept
{
    m_state->geometry_source = source;
}

auto
Renderer::add_view(const ViewDescription& description) -> ViewHandle
{
    State& state = *m_state;
    State::check_view(description, "Renderer::add_view");
    state.check_view_resources(description, "Renderer::add_view");
    const std::span<State::ViewSlot> user_views = std::span{state.views}.first(state.description.maximum_views);
    const auto free = std::ranges::find_if(user_views, [](const State::ViewSlot& slot) { return !slot.live; });
    if (free == user_views.end())
    {
        throw_invalid_usage(RendererSubsystem::VIEWS, "Renderer::add_view", std::format("the renderer holds its {} views already", user_views.size()),
                            "remove views no longer drawn, or raise RendererDescription::maximum_views");
    }
    State::ViewSlot& slot = *free;
    slot.live = true;
    slot.generation = slot.generation >= MAXIMUM_HANDLE_GENERATION ? 1U : slot.generation + 1U;
    slot.description = description;
    slot.has_previous = false;
    slot.declared = false;
    state.name_view(slot);
    slot.description.debug_name = slot.name;
    if (slot.readbacks.empty())
    {
        // One more than the frames in flight: after frame N is declared, frame N − frames_in_flight (finished: the graph waited for
        // it before frame N) still has its own buffer.
        for (std::uint32_t index = 0; index <= state.description.frames_in_flight; ++index)
        {
            slot.readbacks.push_back(state.device.create_buffer({.size = COUNTER_BYTES,
                                                                 .usage = BufferUsage::TRANSFER_DESTINATION,
                                                                 .location = MemoryLocation::HOST_READBACK,
                                                                 .bindless = false,
                                                                 .debug_name = "renderer: counters read back"}));
        }
    }
    slot.readback_frames.assign(state.description.frames_in_flight + 1, 0);
    return State::make<ViewTag>(static_cast<std::uint32_t>(free - user_views.begin()), slot.generation);
}

void
Renderer::update_view(ViewHandle view,
                      const ViewDescription& description)
{
    State& state = *m_state;
    State::ViewSlot& slot = state.resolve_view(view, "Renderer::update_view");
    State::check_view(description, "Renderer::update_view");
    state.check_view_resources(description, "Renderer::update_view");
    const bool renamed = description.debug_name != slot.name;
    slot.description = description;
    if (renamed)
    {
        state.name_view(slot);
    }
    slot.description.debug_name = slot.name;
}

void
Renderer::remove_view(ViewHandle view)
{
    State::ViewSlot& slot = m_state->resolve_view(view, "Renderer::remove_view");
    slot.live = false;
    slot.declared = false;
}

auto
Renderer::add_runtime_texture(const RuntimeTextureDescription& description) -> RuntimeTextureHandle
{
    State& state = *m_state;
    if (state.runtime_textures == nullptr)
    {
        if (state.description.maximum_runtime_textures == 0 || state.description.maximum_runtime_textures > RENDERER_MAXIMUM_VIRTUAL_TEXTURES)
        {
            throw_invalid_usage(RendererSubsystem::TEXTURES, "Renderer::add_runtime_texture",
                                std::format("the renderer holds {} runtime textures (RendererDescription::maximum_runtime_textures; at most {})",
                                            state.description.maximum_runtime_textures, RENDERER_MAXIMUM_VIRTUAL_TEXTURES),
                                "make the renderer with maximum_runtime_textures between 1 and RENDERER_MAXIMUM_VIRTUAL_TEXTURES");
        }
        state.runtime_textures = std::make_unique<RuntimeTextures>(state.device, state.description.maximum_runtime_textures,
                                                                   state.description.runtime_texture_entries,
                                                                   state.description.runtime_feedback_capacity, state.description.frames_in_flight);
    }
    return state.runtime_textures->add(description);
}

namespace
{

[[noreturn]] void
throw_no_runtime_texture(std::string_view operation)
{
    throw_invalid_handle(RendererSubsystem::TEXTURES, operation, RuntimeTextureTag::NAME, "the renderer holds no runtime texture");
}

} // namespace

void
Renderer::remove_runtime_texture(RuntimeTextureHandle texture)
{
    if (m_state->runtime_textures == nullptr)
    {
        throw_no_runtime_texture("Renderer::remove_runtime_texture");
    }
    m_state->runtime_textures->remove(texture);
}

void
Renderer::invalidate_runtime_texture(RuntimeTextureHandle texture,
                                     Vector2 minimum,
                                     Vector2 maximum)
{
    if (m_state->runtime_textures == nullptr)
    {
        throw_no_runtime_texture("Renderer::invalidate_runtime_texture");
    }
    m_state->runtime_textures->invalidate(texture, minimum, maximum);
}

auto
Renderer::runtime_texture_statistics(RuntimeTextureHandle texture) const -> RuntimeTextureStatistics
{
    if (m_state->runtime_textures == nullptr)
    {
        throw_no_runtime_texture("Renderer::runtime_texture_statistics");
    }
    return m_state->runtime_textures->statistics(texture);
}

auto
Renderer::runtime_material_texture(RuntimeTextureHandle texture,
                                   const TextureTransform& transform,
                                   TextureCoordinates coordinates) const -> MaterialTexture
{
    constexpr std::string_view OPERATION = "Renderer::runtime_material_texture";
    if (m_state->runtime_textures == nullptr)
    {
        throw_no_runtime_texture(OPERATION);
    }
    const RuntimeTextures& textures = *m_state->runtime_textures;
    return {.sampler = textures.sampler(),
            .transform = transform,
            .virtual_texture = {.texture = textures.index_of(texture, OPERATION), .layer = 0, .udim = false, .runtime = true,
                                .repeating = textures.wraps(texture)},
            .coordinates = coordinates};
}

auto
Renderer::runtime_texture_page_table() const noexcept -> std::span<const std::uint32_t>
{
    return m_state->runtime_textures != nullptr ? m_state->runtime_textures->words() : std::span<const std::uint32_t>{};
}

auto
Renderer::view(ViewHandle view) const -> const ViewDescription&
{
    return m_state->resolve_view(view, "Renderer::view").description;
}

void
Renderer::declare(RenderGraph& graph)
{
    State& state = *m_state;
    const std::uint64_t frame = graph.frame();
    if (graph.render_scale() != 1.0F)
    {
        throw_invalid_usage(RendererSubsystem::VIEWS, "Renderer::declare",
                            std::format("the graph's render scale is {}: the renderer's passes size their work by each view's render extent",
                                        graph.render_scale()),
                            "leave the graph's render scale at 1 and give each view a ViewDescription::render_scale instead");
    }

    // The frame's origin: the first live view's camera snapped to the grid; moving it uploads every instance again.
    const std::span<State::ViewSlot> user_views = std::span{state.views}.first(state.description.maximum_views);
    const auto first_view = std::ranges::find_if(user_views, [](const State::ViewSlot& slot) { return slot.live; });
    if (first_view != user_views.end())
    {
        const WorldPoint origin = State::camera_world(first_view->description).snapped(RENDERER_ORIGIN_GRID);
        if (!state.origin_set || !(origin == state.origin))
        {
            if (state.origin_set)
            {
                state.scene.mark_placed_dirty();
                ++state.statistics.origin_moves;
            }
            state.origin = origin;
            state.origin_set = true;
        }
    }

    // What this frame uploads: geometry first (a mesh planned whole gets its record in the same frame), then records.
    state.copies.clear();
    state.vertex_regions.clear();
    state.index_regions.clear();
    state.ies_regions.clear();
    state.grading_regions.clear();
    state.trace_regions.clear();
    state.scene.plan_geometry(state.geometry_staging, state.copies);
    state.geometry_bytes = 0;
    for (const GeometryCopy& copy : state.copies)
    {
        std::vector<BufferCopyRegion>& regions = copy.target == GeometryTarget::INDICES             ? state.index_regions
                                                 : copy.target == GeometryTarget::VERTICES           ? state.vertex_regions
                                                 : copy.target == GeometryTarget::TRACE_HIERARCHIES ? state.trace_regions
                                                 : copy.target == GeometryTarget::GRADING_LUTS      ? state.grading_regions
                                                                                                     : state.ies_regions;
        regions.push_back({.source_offset = copy.staging_offset, .destination_offset = copy.destination_offset, .size = copy.size});
        state.geometry_bytes = std::max(state.geometry_bytes, copy.staging_offset + copy.size);
    }
    state.uploads = state.scene.write_records(state.record_staging, state.origin);
    state.instance_slots = state.scene.instance_slots();
    state.light_slots = state.scene.light_slots();

    // The instances' hierarchy, built again when something traced changed (an origin move marks every instance: counted too); the host
    // pass copies its words.
    state.statistics.trace_scene_built = false;
    if (state.tracing != TraceMethod::NONE &&
        state.scene.trace_changes() != state.trace_built_changes)
    {
        state.scene.traced_instances(state.origin, state.trace_instances);
        if (state.tracing == TraceMethod::SOFTWARE)
        {
            (void)state.trace_builder.build(state.trace_instances);
        }
        state.trace_built_changes = state.scene.trace_changes();
        state.statistics.trace_scene_built = true;
    }
    state.statistics.traced_instances = static_cast<std::uint32_t>(state.trace_instances.size());
    if (state.tracing == TraceMethod::HARDWARE)
    {
        state.plan_acceleration_structures(frame, state.statistics.trace_scene_built);
    }

    // The sky's records, and the reflection probe this frame captures (with a sky and a view: one a frame, oldest request first).
    const bool sky = state.scene.sky().enabled;
    state.statistics.atmosphere_tables_computed = false;
    state.statistics.environment_captured = false;
    state.statistics.reflection_probe_captured = false;
    state.atmosphere_constants = state.scene.atmosphere_record();
    for (std::uint32_t probe = 0; probe < state.probe_constants.size(); ++probe)
    {
        state.probe_constants[probe] = state.scene.reflection_probe_record(probe, state.origin);
    }
    // The probe volumes' records, their rays turned anew each frame.
    const std::array<float, 4> ray_rotation = probe_ray_rotation(frame);
    for (std::uint32_t volume = 0; volume < state.volume_constants.size(); ++volume)
    {
        state.volume_constants[volume] = state.scene.probe_volume_record(volume, state.origin, state.description.probe_rays, ray_rotation);
    }
    // What the path tracer sees changed: records, geometry or the sky (accumulations start again).
    state.scene_changed = state.uploads.bytes != 0 || !state.copies.empty() ||
                          std::memcmp(&state.atmosphere_constants, &state.path_atmosphere, sizeof(GpuAtmosphere)) != 0;
    state.path_atmosphere = state.atmosphere_constants;
    const bool has_view = first_view != user_views.end();
    state.capturing = sky && has_view ? state.scene.next_reflection_probe_capture() : std::nullopt;
    if (state.capturing)
    {
        state.aim_capture_views(*state.capturing);
    }

    // The frame's passes, the sky's, then each view's (a probe's capture views last). The virtual textures' page table and feedback
    // first: the views' constants name the table, their resolves append to the feedback.
    state.texture_frame = state.texture_source != nullptr ? state.texture_source->declare_frame(graph) : VirtualTextureFrame{};
    if (state.runtime_textures != nullptr)
    {
        state.runtime_textures->declare_frame(graph); // tiles rendered before the views sample them
    }
    std::ranges::fill(state.view_constants, GpuView{});
    FrameInputs inputs = state.declare_inputs(graph);
    if (sky)
    {
        inputs.sky = state.declare_sky(graph, inputs, has_view ? std::optional<std::size_t>{static_cast<std::size_t>(first_view - user_views.begin())}
                                                               : std::nullopt);
    }
    // Every view's geometry, the shadow maps (the cascades draw the first view's clusters of virtualized geometry; the virtual shadow
    // map's pages need every view's depth), then every view's shading.
    for (State::ViewSlot& slot : state.views)
    {
        slot.declared = false;
        slot.geometry_declared = false;
    }
    std::uint32_t declared_views = 0;
    for (State::ViewSlot& slot : user_views)
    {
        if (slot.live)
        {
            state.declare_view_geometry(graph, slot, inputs);
            ++declared_views;
        }
    }
    const std::span<State::ViewSlot> capture_views = std::span{state.views}.subspan(state.description.maximum_views, CAPTURE_FACES);
    if (state.capturing)
    {
        state.capture_sky_view = {};
        for (State::ViewSlot& slot : capture_views)
        {
            state.declare_view_geometry(graph, slot, inputs);
        }
    }
    inputs.shadow_map = state.declare_shadows(graph, inputs, has_view ? std::optional<std::size_t>{static_cast<std::size_t>(first_view - user_views.begin())}
                                                                      : std::nullopt);
    if (state.virtual_active)
    {
        state.declare_virtual_shadows(graph, inputs);
    }
    else
    {
        state.virtual_written = false; // the scene's changes are not followed meanwhile: the next virtual shadow map starts again
    }
    // The probe volumes, lit by the shadowed light the shadows' record names, before any view's shading reads them.
    state.declare_probe_volumes(graph, inputs);
    for (State::ViewSlot& slot : user_views)
    {
        if (slot.live)
        {
            state.declare_view_shading(graph, slot, inputs);
        }
    }
    if (state.capturing)
    {
        for (State::ViewSlot& slot : capture_views)
        {
            state.declare_view_shading(graph, slot, inputs);
        }
        state.store_probe(graph, inputs.sky, *state.capturing);
        state.scene.mark_reflection_probe_captured(*state.capturing);
        state.statistics.reflection_probe_captured = true;
        state.statistics.captured_reflection_probe = *state.capturing;
    }
    if (sky && declared_views > 0)
    {
        // Every sky image was read (so put in its final state) by this frame's shading.
        state.environment_images_written = true;
        state.probe_images_written = true;
    }
    if (state.geometry_source != nullptr)
    {
        state.geometry_source->finish_frame(graph);
    }
    if (state.texture_source != nullptr)
    {
        state.texture_source->finish_frame(graph);
    }
    if (state.runtime_textures != nullptr)
    {
        state.runtime_textures->finish_frame(graph);
    }

    state.statistics.frame = frame;
    state.statistics.record_bytes = state.uploads.bytes;
    state.statistics.mesh_records = state.uploads.mesh_count;
    state.statistics.material_records = state.uploads.material_count;
    state.statistics.instance_records = state.uploads.instance_count;
    state.statistics.light_records = state.uploads.light_count;
    state.statistics.geometry_bytes = state.geometry_bytes;
    state.statistics.views = declared_views;
}

auto
Renderer::trace_inputs() const noexcept -> const TraceInputs&
{
    return m_state->trace;
}

void
Renderer::set_frame_time(float seconds)
{
    if (!(std::isfinite(seconds) && seconds >= 0.0F))
    {
        throw_invalid_usage(RendererSubsystem::VIEWS, "Renderer::set_frame_time", std::format("{} s between frames", seconds),
                            "give the time since the last frame: a finite number of seconds, 0 or more");
    }
    m_state->frame_seconds = seconds;
}

auto
Renderer::outputs(ViewHandle view) const -> const ViewOutputs&
{
    const State::ViewSlot& slot = m_state->resolve_view(view, "Renderer::outputs");
    if (!slot.declared)
    {
        throw_invalid_usage(RendererSubsystem::FRAME, "Renderer::outputs", std::format("view '{}' was not declared in the last frame", slot.name),
                            "call Renderer::declare() with the view live before asking for its outputs");
    }
    return slot.outputs;
}

auto
Renderer::counters(ViewHandle view,
                   std::uint64_t frame) const -> std::optional<ViewCounters>
{
    const State::ViewSlot& slot = m_state->resolve_view(view, "Renderer::counters");
    const std::size_t index = frame % slot.readbacks.size();
    if (slot.readback_frames[index] != frame || frame == 0)
    {
        return std::nullopt;
    }
    Buffer& readback = *slot.readbacks[index];
    readback.invalidate_mapped_range();
    std::array<std::uint32_t, RENDERER_COUNTER_WORDS> words{};
    std::memcpy(words.data(), readback.mapped_memory().data(), sizeof(words));
    ViewCounters counters{.first_phase_draws = words[std::to_underlying(RendererCounter::FIRST_PHASE_DRAWS)],
                          .second_phase_draws = words[std::to_underlying(RendererCounter::SECOND_PHASE_DRAWS)],
                          .tested = words[std::to_underlying(RendererCounter::TESTED)],
                          .frustum_culled = words[std::to_underlying(RendererCounter::FRUSTUM_CULLED)],
                          .occlusion_culled = words[std::to_underlying(RendererCounter::OCCLUSION_CULLED)],
                          .visible = words[std::to_underlying(RendererCounter::VISIBLE)],
                          .cluster_lights = words[std::to_underlying(RendererCounter::CLUSTER_LIGHTS)],
                          .cluster_overflows = words[std::to_underlying(RendererCounter::CLUSTER_OVERFLOWS)]};
    for (std::uint32_t model = 0; model < RENDERER_SHADING_MODELS; ++model)
    {
        counters.tiles[model] = words[std::to_underlying(RendererCounter::BACKGROUND_TILES) + model];
    }
    counters.geometry_candidates = words[std::to_underlying(RendererCounter::GEOMETRY_CANDIDATES)];
    counters.geometry_frustum_culled = words[std::to_underlying(RendererCounter::GEOMETRY_FRUSTUM_CULLED)];
    counters.geometry_backface_culled = words[std::to_underlying(RendererCounter::GEOMETRY_BACKFACE_CULLED)];
    counters.geometry_occlusion_culled = words[std::to_underlying(RendererCounter::GEOMETRY_OCCLUSION_CULLED)];
    counters.geometry_first_phase = words[std::to_underlying(RendererCounter::GEOMETRY_FIRST_PHASE)];
    counters.geometry_second_phase = words[std::to_underlying(RendererCounter::GEOMETRY_SECOND_PHASE)];
    counters.geometry_triangles = words[std::to_underlying(RendererCounter::GEOMETRY_TRIANGLES)];
    counters.geometry_software = words[std::to_underlying(RendererCounter::GEOMETRY_SOFTWARE)];
    counters.transparent_draws = words[std::to_underlying(RendererCounter::TRANSPARENT_DRAWS)];
    for (std::uint32_t list = 0; list < RENDERER_DRAW_LISTS; ++list)
    {
        counters.first_phase_lists[list] = words[RENDERER_LIST_COUNTERS + list];
        counters.second_phase_lists[list] = words[RENDERER_LIST_COUNTERS + RENDERER_DRAW_LISTS + list];
    }
    return counters;
}

auto
Renderer::origin() const noexcept -> const WorldPoint&
{
    return m_state->origin;
}

auto
Renderer::view_constants(ViewHandle view) const -> const GpuView&
{
    return m_state->resolve_view(view, "Renderer::view_constants").constants;
}

auto
Renderer::shadow_constants() const noexcept -> const GpuShadow&
{
    return m_state->shadow_constants;
}

auto
Renderer::shadow_cascade_constants() const noexcept -> std::span<const GpuShadowCascade>
{
    return std::span{m_state->cascade_constants}.first(m_state->statistics.shadow_cascades);
}

auto
Renderer::virtual_shadow_constants() const noexcept -> const GpuVirtualShadow&
{
    return m_state->virtual_constants;
}

auto
Renderer::virtual_shadow_level_constants() const noexcept -> std::span<const GpuVirtualShadowLevel>
{
    return std::span{m_state->virtual_level_constants}.first(m_state->statistics.virtual_shadow_levels);
}

auto
Renderer::virtual_shadow_counters(std::uint64_t frame) const -> std::optional<VirtualShadowCounters>
{
    const State& state = *m_state;
    const std::size_t index = frame % state.virtual_readbacks.size();
    if (frame == 0 || state.virtual_readback_frames[index] != frame)
    {
        return std::nullopt;
    }
    Buffer& readback = *state.virtual_readbacks[index];
    readback.invalidate_mapped_range();
    std::array<std::uint32_t, ENUMERATOR_COUNT<VirtualShadowCounter>> words{};
    std::memcpy(words.data(), readback.mapped_memory().data(), sizeof(words));
    const auto word = [&words](VirtualShadowCounter counter) { return words[std::to_underlying(counter)]; };
    return VirtualShadowCounters{.requested_pages = word(VirtualShadowCounter::REQUESTED_PAGES),
                                 .mapped_pages = word(VirtualShadowCounter::MAPPED_PAGES),
                                 .rendered_pages = word(VirtualShadowCounter::RENDERED_PAGES),
                                 .overflowed_pages = word(VirtualShadowCounter::OVERFLOWED_PAGES),
                                 .invalidated_pages = word(VirtualShadowCounter::INVALIDATED_PAGES),
                                 .freed_pages = word(VirtualShadowCounter::FREED_PAGES),
                                 .draws = word(VirtualShadowCounter::DRAWS),
                                 .overflowed_draws = word(VirtualShadowCounter::OVERFLOWED_DRAWS)};
}

auto
Renderer::statistics() const noexcept -> const RendererStatistics&
{
    return m_state->statistics;
}

auto
Renderer::device() const noexcept -> Device&
{
    return m_state->device;
}

auto
Renderer::dfg_table() const noexcept -> const Image&
{
    return *m_state->dfg_table;
}

auto
Renderer::dfg_table_ready() const noexcept -> bool
{
    return m_state->dfg_ready;
}

auto
Renderer::transmittance_table() const noexcept -> const Image&
{
    return *m_state->transmittance_table;
}

auto
Renderer::multiple_scattering_table() const noexcept -> const Image&
{
    return *m_state->multiple_scattering_table;
}

auto
Renderer::environment_cube() const noexcept -> const Image&
{
    return *m_state->environment_cube;
}

auto
Renderer::specular_cube() const noexcept -> const Image&
{
    return *m_state->specular_cube;
}

auto
Renderer::irradiance_buffer() const noexcept -> const Buffer&
{
    return *m_state->irradiance_buffer;
}

auto
Renderer::reflection_probe_cubes() const noexcept -> const Image&
{
    return *m_state->probe_cubes;
}

auto
Renderer::ies_tables() const noexcept -> const Buffer&
{
    return *m_state->ies_tables;
}

auto
Renderer::light_records() const noexcept -> const Buffer&
{
    return *m_state->lights;
}

} // namespace gfx::renderer
