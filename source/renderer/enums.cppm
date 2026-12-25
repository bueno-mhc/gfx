/// @file enums.cppm
/// @brief Every enumeration and constant of the renderer (docs/render-design.md). No other file of the library defines either;
///        the enumeration machinery (traits, verification, bitmask operators, spelling and parsing) comes from gfx.core.enums,
///        which this module re-exports.
///
/// Conventions: enumerators and constants use SCREAMING_SNAKE_CASE and full words; names that platform headers define as macros
/// are avoided, which a CTest test checks.
export module gfx.renderer.enums;

import std;
export import gfx.core.enums;
import gfx.enums;

export namespace gfx::renderer
{

// The bitmask operators and helpers of gfx, found by argument-dependent lookup for the bitmask enumerations of this namespace too.
using gfx::operator|;
using gfx::operator&;
using gfx::operator^;
using gfx::operator~;
using gfx::operator|=;
using gfx::operator&=;
using gfx::operator^=;
using gfx::has_all;
using gfx::has_any;
using gfx::is_empty;
using gfx::to_string;

// =================================================================================================
// Enumerations
// =================================================================================================

/// @brief A part of the renderer, named by its errors ("[gfx::renderer::SCENE] ...").
enum class RendererSubsystem : std::uint8_t
{
    SCENE,   ///< Meshes, materials and instances: what is drawn.
    VIEWS,   ///< Cameras and what each view renders.
    FRAME,   ///< The passes a frame declares on the render graph.
    DEVICE,  ///< What the renderer needs of the device.
};

/// @brief What a view's resolve pass writes into its color: the shaded scene or one of the debug views.
enum class DebugView : std::uint8_t
{
    SHADED,              ///< The scene lit by the view's preview light (the physically based shading arrives in R5).
    BASE_COLOR,          ///< The materials' base color, unlit.
    NORMALS,             ///< World-space normals, mapped from [-1, 1] to [0, 1].
    DEPTH,               ///< Distance from the camera, on a logarithmic scale (near white, far black).
    INSTANCES,           ///< A color per instance.
    TRIANGLES,           ///< A color per triangle of each instance.
    BARYCENTRICS,        ///< The barycentric coordinates the resolve rebuilt, as red, green and blue.
    CULLING_PHASE,       ///< Instances drawn by the first culling phase in green, by the second in orange.
    HIERARCHICAL_DEPTH,  ///< The hierarchical depth the second phase tested against, level 3 (dark: far).
};

/// @brief How a view culls instances before drawing them.
enum class CullingMode : std::uint8_t
{
    NONE,                  ///< Every live instance is drawn (the reference the culled images are checked against).
    FRUSTUM,               ///< Instances outside the view volume are not drawn.
    FRUSTUM_AND_OCCLUSION, ///< Two phases: last frame's visible instances first, then the others tested against the depth they left.
};

/// @brief Properties of an instance.
enum class InstanceFlag : std::uint32_t
{
    NONE = 0,                       ///< No property.
    HIDDEN = 1U << 0,               ///< Not drawn (kept in the scene, its slot and records too).
    NO_OCCLUSION_CULLING = 1U << 1, ///< Never culled by occlusion (frustum culling still applies).
};

// =================================================================================================
// Constants
// =================================================================================================

/// @brief Instances a renderer holds by default (RendererDescription::maximum_instances).
inline constexpr std::uint32_t DEFAULT_MAXIMUM_INSTANCES = 1U << 16U;

/// @brief Meshes a renderer holds by default (RendererDescription::maximum_meshes).
inline constexpr std::uint32_t DEFAULT_MAXIMUM_MESHES = 1U << 12U;

/// @brief Materials a renderer holds by default (RendererDescription::maximum_materials).
inline constexpr std::uint32_t DEFAULT_MAXIMUM_MATERIALS = 1U << 12U;

/// @brief Views a renderer holds by default (RendererDescription::maximum_views).
inline constexpr std::uint32_t DEFAULT_MAXIMUM_VIEWS = 8;

/// @brief Vertices of the geometry pool by default (RendererDescription::maximum_vertices).
inline constexpr std::uint32_t DEFAULT_MAXIMUM_VERTICES = 1U << 20U;

/// @brief Indices of the geometry pool by default (RendererDescription::maximum_indices).
inline constexpr std::uint32_t DEFAULT_MAXIMUM_INDICES = 1U << 22U;

/// @brief Bytes of scene records (instances, materials, meshes) a frame uploads at most by default; what does not fit waits for
///        the next frame (RendererDescription::record_upload_bytes).
inline constexpr std::uint64_t DEFAULT_RECORD_UPLOAD_BYTES = 4U * 1024U * 1024U;

/// @brief Bytes of mesh geometry a frame uploads at most by default; larger meshes take several frames and are drawn once
///        whole (RendererDescription::geometry_upload_bytes).
inline constexpr std::uint64_t DEFAULT_GEOMETRY_UPLOAD_BYTES = 16U * 1024U * 1024U;

/// @brief Frames the CPU records ahead of the GPU by default (the render graph's frames in flight).
inline constexpr std::uint32_t DEFAULT_RENDERER_FRAMES_IN_FLIGHT = 2;

/// @brief The grid the frame's origin snaps to, in meters: instances and cameras are uploaded relative to it (large worlds), and
///        moving it re-uploads every instance.
inline constexpr double RENDERER_ORIGIN_GRID = 1024.0;

/// @brief 32-bit words of a vertex in the geometry pool: position (3 floats), octahedral normal (2 × snorm16), UV (2 × half).
inline constexpr std::uint32_t RENDERER_VERTEX_WORDS = 5;

/// @brief 32-bit words of a mesh record (gfx.renderer:records, shaders/include/gfx/renderer/scene.glsl).
inline constexpr std::uint32_t RENDERER_MESH_WORDS = 16;

/// @brief 32-bit words of a material record.
inline constexpr std::uint32_t RENDERER_MATERIAL_WORDS = 16;

/// @brief 32-bit words of an instance record.
inline constexpr std::uint32_t RENDERER_INSTANCE_WORDS = 32;

/// @brief 32-bit words of a view's constants.
inline constexpr std::uint32_t RENDERER_VIEW_WORDS = 96;

/// @brief 32-bit words of an indirect indexed draw record (index count, instance count, first index, vertex offset, first instance).
inline constexpr std::uint32_t RENDERER_DRAW_WORDS = 5;

/// @brief Words of a view's counters: draws of each phase, then the statistics (RendererCounter order).
inline constexpr std::uint32_t RENDERER_COUNTER_WORDS = 8;

/// @brief Invocations of a workgroup of the culling and scatter passes.
inline constexpr std::uint32_t RENDERER_CULLING_WORKGROUP = 64;

/// @brief Side of the square workgroups of the image passes (hierarchical depth, resolve, output).
inline constexpr std::uint32_t RENDERER_IMAGE_WORKGROUP = 8;

/// @brief Most texels per axis the occlusion test reads at the level it chooses (it reads at most this squared).
inline constexpr std::uint32_t RENDERER_OCCLUSION_TEXELS = 2;

/// @brief Most levels of a view's hierarchical depth (a 32768-texel side needs 16).
inline constexpr std::uint32_t MAXIMUM_HIERARCHICAL_DEPTH_LEVELS = 16;

/// @brief A clip-space w at or below which a box corner counts as at or behind the camera (the box is then never occluded).
inline constexpr float RENDERER_NEAR_W = 1.0e-5F;

/// @brief The level of the hierarchical depth the HIERARCHICAL_DEPTH debug view shows.
inline constexpr std::uint32_t RENDERER_DEBUG_DEPTH_LEVEL = 3;

/// @brief The format of the visibility buffer: the instance plus one (0: nothing drawn) and the triangle of each pixel.
inline constexpr Format RENDERER_VISIBILITY_FORMAT = Format::R32G32_UINT;

/// @brief The format of the depth buffer (reversed: 1 near, 0 far).
inline constexpr Format RENDERER_DEPTH_FORMAT = Format::D32_SFLOAT;

/// @brief The format of the hierarchical depth (the farthest depth of the texels each texel covers).
inline constexpr Format RENDERER_HIERARCHICAL_DEPTH_FORMAT = Format::R32_SFLOAT;

/// @brief The format of the shaded color (linear, scene-referred).
inline constexpr Format RENDERER_COLOR_FORMAT = Format::R16G16B16A16_SFLOAT;

/// @brief The format of the thin G-buffer's normal and roughness (world normal xyz, roughness w).
inline constexpr Format RENDERER_NORMAL_FORMAT = Format::R16G16B16A16_SFLOAT;

/// @brief The format of the thin G-buffer's base color and metallic (base color rgb, metallic a).
inline constexpr Format RENDERER_BASE_COLOR_FORMAT = Format::R8G8B8A8_UNORM;

/// @brief The format of a view's output: display-referred color, sRGB-encoded values in a UNORM image (stores allowed).
inline constexpr Format RENDERER_OUTPUT_FORMAT = Format::R8G8B8A8_UNORM;

/// @brief The index of a view's counter (RendererCounter order) in its counters.
enum class RendererCounter : std::uint8_t
{
    FIRST_PHASE_DRAWS,  ///< Instances drawn by the first phase (last frame's visible, in the frustum).
    SECOND_PHASE_DRAWS, ///< Instances drawn by the second phase (newly visible).
    TESTED,             ///< Live instances the culling tested.
    FRUSTUM_CULLED,     ///< Instances outside the view volume.
    OCCLUSION_CULLED,   ///< Instances in the view volume hidden behind what the first phase drew.
    VISIBLE,            ///< Instances visible at the end of the frame (the next frame's first phase).
};

} // namespace gfx::renderer

namespace gfx
{

template<>
struct EnumerationTraits<renderer::RendererSubsystem>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::string_view BACKEND_LIBRARY = "gfx::renderer"; ///< Errors name these subsystems "gfx::renderer::<NAME>".
    static constexpr std::array NAMES{
        EnumeratorName{renderer::RendererSubsystem::SCENE, "SCENE"},
        EnumeratorName{renderer::RendererSubsystem::VIEWS, "VIEWS"},
        EnumeratorName{renderer::RendererSubsystem::FRAME, "FRAME"},
        EnumeratorName{renderer::RendererSubsystem::DEVICE, "DEVICE"},
    };
};

template<>
struct EnumerationTraits<renderer::DebugView>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::DebugView::SHADED, "SHADED"},
        EnumeratorName{renderer::DebugView::BASE_COLOR, "BASE_COLOR"},
        EnumeratorName{renderer::DebugView::NORMALS, "NORMALS"},
        EnumeratorName{renderer::DebugView::DEPTH, "DEPTH"},
        EnumeratorName{renderer::DebugView::INSTANCES, "INSTANCES"},
        EnumeratorName{renderer::DebugView::TRIANGLES, "TRIANGLES"},
        EnumeratorName{renderer::DebugView::BARYCENTRICS, "BARYCENTRICS"},
        EnumeratorName{renderer::DebugView::CULLING_PHASE, "CULLING_PHASE"},
        EnumeratorName{renderer::DebugView::HIERARCHICAL_DEPTH, "HIERARCHICAL_DEPTH"},
    };
};

template<>
struct EnumerationTraits<renderer::CullingMode>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::CullingMode::NONE, "NONE"},
        EnumeratorName{renderer::CullingMode::FRUSTUM, "FRUSTUM"},
        EnumeratorName{renderer::CullingMode::FRUSTUM_AND_OCCLUSION, "FRUSTUM_AND_OCCLUSION"},
    };
};

template<>
struct EnumerationTraits<renderer::InstanceFlag>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::InstanceFlag::HIDDEN, "HIDDEN"},
        EnumeratorName{renderer::InstanceFlag::NO_OCCLUSION_CULLING, "NO_OCCLUSION_CULLING"},
    };
};

template<>
struct EnumerationTraits<renderer::RendererCounter>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::RendererCounter::FIRST_PHASE_DRAWS, "FIRST_PHASE_DRAWS"},
        EnumeratorName{renderer::RendererCounter::SECOND_PHASE_DRAWS, "SECOND_PHASE_DRAWS"},
        EnumeratorName{renderer::RendererCounter::TESTED, "TESTED"},
        EnumeratorName{renderer::RendererCounter::FRUSTUM_CULLED, "FRUSTUM_CULLED"},
        EnumeratorName{renderer::RendererCounter::OCCLUSION_CULLED, "OCCLUSION_CULLED"},
        EnumeratorName{renderer::RendererCounter::VISIBLE, "VISIBLE"},
    };
};

} // namespace gfx

namespace gfx::enumeration_verification
{

static_assert(verify<renderer::RendererSubsystem>(), "EnumerationTraits<RendererSubsystem>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::DebugView>(), "EnumerationTraits<DebugView>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::CullingMode>(), "EnumerationTraits<CullingMode>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::InstanceFlag>(), "EnumerationTraits<InstanceFlag>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::RendererCounter>(), "EnumerationTraits<RendererCounter>::NAMES is out of sync with the enumeration");

} // namespace gfx::enumeration_verification
