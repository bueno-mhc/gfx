/// @file enums.cppm
/// @brief Every enumeration and constant of the renderer (docs/render-design.md). No other file of the library defines either;
///        the enumeration machinery (traits, verification, bitmask operators, spelling and parsing) comes from gfx.core.enums,
///        which this module re-exports. Generated GLSL (gfx/renderer/records.glsl, gfx_renderer_shader_records) defines the
///        constants and enumerators shaders use from these declarations.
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
    SCENE,  ///< Meshes, materials, instances and lights: what is drawn.
    VIEWS,  ///< Cameras and what each view renders.
    FRAME,  ///< The passes a frame declares on the render graph.
    DEVICE, ///< What the renderer needs of the device.
    LIGHTS, ///< Lights and their photometric profiles.
    SKY,    ///< The sky: the atmosphere, the sun, the environment lighting and reflection probes.
    SHADOWS, ///< Shadows: cascaded and virtual shadow maps, contact shadows.
    GEOMETRY, ///< Virtualized geometry and the sources selecting its clusters (gfx::renderer_assets).
    TEXTURES, ///< Virtual textures: streamed ones (their sources) and runtime ones (rendered on the GPU when asked for).
};

/// @brief What a view writes into its color: the shaded scene or one of the debug views.
enum class DebugView : std::uint8_t
{
    SHADED,             ///< The scene lit by its lights (physically based shading).
    BASE_COLOR,         ///< The materials' base color, unlit.
    NORMALS,            ///< World-space shading normals (normal maps applied), mapped from [-1, 1] to [0, 1].
    DEPTH,              ///< Distance from the camera, on a logarithmic scale (near white, far black).
    INSTANCES,          ///< A color per instance.
    TRIANGLES,          ///< A color per triangle of each instance.
    BARYCENTRICS,       ///< The barycentric coordinates the resolve rebuilt, as red, green and blue.
    CULLING_PHASE,      ///< Instances drawn by the first culling phase in green, by the second in orange.
    HIERARCHICAL_DEPTH, ///< The hierarchical depth the second phase tested against, level 3 (dark: far).
    ROUGHNESS,          ///< Perceptual roughness after specular anti-aliasing, gray.
    METALLIC,           ///< Metalness, gray.
    EMISSIVE,           ///< Emitted radiance, before exposure.
    OCCLUSION,          ///< The materials' ambient occlusion, gray.
    SHADING_MODEL,      ///< A color per shading model, as the classification sorted the tiles.
    LIGHT_COUNT,        ///< The lights of each pixel's cluster: black none, blue to red more (red: the cluster's limit).
    AERIAL_PERSPECTIVE, ///< The light the air adds between the camera and each surface, times the view's exposure (black without a physical sky).
    IRRADIANCE,         ///< The environment's irradiance at each pixel's normal divided by π, times the view's exposure (black without a sky).
    REFLECTIONS,        ///< The prefiltered environment each pixel reflects at its roughness (probes, then the sky), times the view's exposure.
    REFLECTION_PROBES,  ///< A color per reflection probe weighing on each pixel (the sky: black).
    SHADOW_CASCADES,    ///< A color per shadow cascade each pixel reads (dark: in shadow; gray: beyond the cascades).
    SHADOW_FACTOR,      ///< The shadowed light's visibility at each pixel, gray (white: lit), contact shadows included.
    SHADOW_PAGES,       ///< Virtual shadow maps: a color per virtual page each pixel reads (red: drawn this frame; gray: none).
    GEOMETRY_CLUSTERS,  ///< Virtualized geometry: a color per cluster (traditional meshes: a color per instance, darker).
    GEOMETRY_LEVELS,    ///< Virtualized geometry: a color per level of detail drawn, green (finest) to red (coarsest); traditional meshes gray.
    AMBIENT_OCCLUSION,  ///< The screen-space ambient occlusion each pixel's ambient light is multiplied by, gray (white: unoccluded or none).
    SCREEN_SPACE_REFLECTIONS, ///< The screen-space reflections' confidence (white: a hit used whole; black: none; ReflectionMethod::SCREEN_SPACE).
    PROBE_VOLUMES,      ///< The probe volumes' irradiance at each pixel's normal (E / π), times the view's exposure (black where no volume
                        ///< covers it, or without a tracer).
    TRANSPARENCY_LAYERS, ///< The transparency layers covering each pixel (gray: none; blue, green, yellow, orange, red: one to five and more)
                         ///< over the shaded picture's gray (render-design.md R12a).
    MATERIAL_EXTENSIONS, ///< The material extensions each pixel uses, shaded (render-design.md R12b): clearcoat red, sheen green, anisotropy
                         ///< blue, iridescence yellow, mixed by their factors over gray (no extension).
};

/// @brief How the shadowed light's shadows are drawn (render-design.md A28).
enum class ShadowMethod : std::uint8_t
{
    CASCADES, ///< Cascaded shadow maps around slices of the first view's frustum, drawn again every frame.
    VIRTUAL,  ///< Virtual shadow maps: a clipmap of 16384² virtual texels a level, in pages drawn when a view needs them, kept while
              ///< nothing moves over them (a moved instance draws again only the pages under its old and new places).
};

/// @brief How a view's ambient light is occluded (render-design.md A29).
enum class AmbientOcclusionMethod : std::uint8_t
{
    NONE,         ///< The materials' occlusion maps alone.
    SCREEN_SPACE, ///< Ground-truth ambient occlusion from the view's depth and normals (Jimenez et al. 2016), times the materials'.
    RAY_TRACED,   ///< Rays traced from each pixel through the scene within the radius (RENDERER_TRACED_OCCLUSION_RAYS a pixel, the 4 × 4
                  ///< blur's mean over 16 pixels), times the materials'; SCREEN_SPACE where the renderer traces no rays.
};

/// @brief Where a view's specular reflections of its surroundings come from (render-design.md A29).
enum class ReflectionMethod : std::uint8_t
{
    ENVIRONMENT,  ///< The reflection probes and the sky (or the ambient light) alone.
    SCREEN_SPACE, ///< Last frame's picture where a ray traced across the screen meets it, faded into the environment's elsewhere.
    RAY_TRACED,   ///< The mirror ray traced through the scene: what it meets lit by the shadowed light (with a shadow ray) and the
                  ///< environment's irradiance, faded into the environment's reflection with roughness; SCREEN_SPACE where the
                  ///< renderer traces no rays.
};

/// @brief Where a view's shadows of the shadowed light come from (render-design.md R10c).
enum class ShadowSource : std::uint8_t
{
    MAPS,       ///< The light's shadow maps (LightShadow::method) and its contact shadows.
    RAY_TRACED, ///< A ray per pixel toward the light within its angular radius (the 4 × 4 blur's mean over 16 pixels when it has one);
                ///< the maps where the renderer traces no rays.
};

/// @brief How a view's edges are anti-aliased and its render extent brought to its extent (render-design.md A30, R11a).
enum class AntiAliasingMethod : std::uint8_t
{
    NONE,     ///< One sample a pixel at its center; a render extent smaller than the extent is upsampled bilinearly (nearest for debug views).
    TEMPORAL, ///< Temporal anti-aliasing and upscaling: each frame's samples shifted by a Halton (2, 3) jitter, blended with last frame's
              ///< output reprojected by the motion vectors (SHADED only; path-traced views accumulate instead).
};

/// @brief How an SRGB output maps a view's exposed, scene-referred color to the display's [0, 1] (render-design.md A31, R11b). HDR
///        outputs map it with ITU-R BT.2390's display mapping instead (OutputEncoding).
enum class Tonemapper : std::uint8_t
{
    NONE,        ///< Clamped to [0, 1].
    ACES_FITTED, ///< Narkowicz's fit of the ACES reference rendering and output transforms (2015).
    AGX,         ///< AgX (Sobotka, as in Blender 4) through Wrensch's minimal fit (2023).
    PBR_NEUTRAL, ///< Khronos PBR Neutral (2024): colors below 0.76 kept, brighter ones compressed toward white.
};

/// @brief What a view's output image holds (render-design.md A31, R11b).
enum class OutputEncoding : std::uint8_t
{
    SRGB,  ///< RENDERER_OUTPUT_FORMAT: tonemapped, the sRGB transfer function (SDR displays).
    HDR10, ///< RENDERER_HDR10_FORMAT: cd/m² (1 = the display's paper white) brought within its peak luminance, BT.2020 primaries, PQ.
    SCRGB, ///< RENDERER_SCRGB_FORMAT: cd/m² brought within the peak, linear BT.709 primaries, 1 = 80 cd/m².
};

/// @brief How a view's exposure is chosen (render-design.md A31, R11b).
enum class ExposureMode : std::uint8_t
{
    MANUAL,    ///< ViewDescription::exposure.
    AUTOMATIC, ///< Metered each frame from a histogram of the view's luminance, adapted over time (AutomaticExposureDescription).
};

/// @brief The index of a virtual shadow map counter (VirtualShadowCounter order) in its counters.
enum class VirtualShadowCounter : std::uint8_t
{
    REQUESTED_PAGES,   ///< Pages the views needed this frame.
    MAPPED_PAGES,      ///< Pages with a physical page after this frame's allocation.
    RENDERED_PAGES,    ///< Pages drawn this frame (newly needed, or under something that moved).
    OVERFLOWED_PAGES,  ///< Needed pages left without a physical page (the pool was full): read from a coarser level.
    INVALIDATED_PAGES, ///< Mapped pages under an instance that moved, appeared or went (drawn again).
    FREED_PAGES,       ///< Physical pages given back (not needed for a while, or their level scrolled or was reset).
    DRAWS,             ///< Draws of instances into levels (each over a rectangle of pages).
    OVERFLOWED_DRAWS,  ///< Draws dropped past a list's capacity.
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
    CASTS_NO_SHADOW = 1U << 2,      ///< Not drawn into shadow maps (it receives shadows still).
};

/// @brief The index of a view's counter (RendererCounter order) in its counters.
enum class RendererCounter : std::uint8_t
{
    FIRST_PHASE_DRAWS,  ///< Instances drawn by the first phase (last frame's visible, in the frustum).
    SECOND_PHASE_DRAWS, ///< Instances drawn by the second phase (newly visible).
    TESTED,             ///< Live instances the culling tested.
    FRUSTUM_CULLED,     ///< Instances outside the view volume.
    OCCLUSION_CULLED,   ///< Instances in the view volume hidden behind what the first phase drew.
    VISIBLE,            ///< Instances visible at the end of the frame (the next frame's first phase).
    BACKGROUND_TILES,   ///< Classification tiles holding background pixels (ShadingModel order from here: BACKGROUND_TILES + model).
    UNLIT_TILES,        ///< Classification tiles holding unlit pixels.
    STANDARD_TILES,     ///< Classification tiles holding metallic-roughness pixels.
    EXTENDED_TILES,     ///< Classification tiles holding pixels of extended materials (clearcoat, sheen, anisotropy, iridescence).
    CLUSTER_LIGHTS,     ///< Light references the clusters list (the directional lights' list included).
    CLUSTER_OVERFLOWS,  ///< Clusters that dropped lights past RENDERER_CLUSTER_LIGHTS.
    GEOMETRY_CANDIDATES,       ///< Clusters of virtualized geometry the selection chose (also those past the candidates' capacity).
    GEOMETRY_FRUSTUM_CULLED,   ///< Candidate clusters outside the view volume.
    GEOMETRY_BACKFACE_CULLED,  ///< Candidate clusters facing wholly away from the camera (their backface cones).
    GEOMETRY_OCCLUSION_CULLED, ///< Candidate clusters hidden behind the hierarchical depth (both phases' tests failed).
    GEOMETRY_FIRST_PHASE,      ///< Clusters drawn by the first phase (not hidden behind last frame's hierarchical depth).
    GEOMETRY_SECOND_PHASE,     ///< Clusters drawn by the second phase (retried against this frame's).
    GEOMETRY_TRIANGLES,        ///< Triangles of the clusters drawn.
    GEOMETRY_SOFTWARE,         ///< Of the clusters drawn, those the software rasterizer drew (small on the view).
    TRANSPARENT_DRAWS,         ///< Transparent (BLEND) instances drawn by the transparency's layers (in the frustum, not hidden).
};

/// @brief How a material reflects light; the classification sorts tiles by it and shades each model with its own dispatch.
enum class ShadingModel : std::uint8_t
{
    BACKGROUND, ///< No surface: the view's background (pixels no instance covers; not a material's model).
    UNLIT,      ///< The base color and emission as they are (KHR_materials_unlit).
    STANDARD,   ///< Metallic-roughness: GGX specular with multiple-scattering compensation and energy-preserving diffuse.
    EXTENDED,   ///< STANDARD with glTF's clearcoat, sheen, anisotropy or iridescence (render-design.md R12b): the scene gives it to STANDARD
                ///< materials that use one of them — not a material description's value.
};

/// @brief How a material's opacity is used (glTF's alpha modes).
enum class AlphaMode : std::uint8_t
{
    SOLID, ///< Opacity ignored (glTF's OPAQUE: a windows.h macro).
    MASK,  ///< Opacity tested against the material's cutoff: below it, no surface (the visibility pass discards it).
    BLEND, ///< Blended over what is behind by its opacity (transparency: render-design.md R12a; traditional meshes only).
};

/// @brief The coordinates a material's texture is read at (both transformed by the slot's TextureTransform).
enum class TextureCoordinates : std::uint8_t
{
    MESH,     ///< The mesh's texture coordinates (glTF's TEXCOORD_0).
    WORLD_XZ, ///< The world's x and z in meters (a terrain's or a ground's layers; the scene keeps them exact far from the origin).
};

/// @brief A material's texture slots (glTF's metallic-roughness maps).
enum class TextureSlot : std::uint8_t
{
    BASE_COLOR,         ///< Base color (sRGB) and opacity: multiplies the factor.
    METALLIC_ROUGHNESS, ///< Roughness in green, metalness in blue (linear): multiply the factors.
    NORMAL,             ///< Tangent-space normal (linear, [0, 1] encoding), X and Y scaled by the normal scale.
    OCCLUSION,          ///< Ambient occlusion in red (linear), blended by the occlusion strength.
    EMISSIVE,           ///< Emitted color (sRGB): multiplies the emissive factor.
};

/// @brief A material's texture slots of glTF's KHR_materials_* extensions (render-design.md R12b), in the order of the assets'
///        MaterialTexture from its SPECULAR on; each multiplies its factor.
enum class ExtensionTextureSlot : std::uint8_t
{
    SPECULAR,              ///< KHR_materials_specular: the factor in alpha (linear).
    SPECULAR_COLOR,        ///< KHR_materials_specular: the color (sRGB).
    CLEARCOAT,             ///< KHR_materials_clearcoat: the factor in red (linear).
    CLEARCOAT_ROUGHNESS,   ///< KHR_materials_clearcoat: the roughness in green (linear).
    CLEARCOAT_NORMAL,      ///< KHR_materials_clearcoat: the coat's tangent-space normal (linear, [0, 1] encoding).
    SHEEN_COLOR,           ///< KHR_materials_sheen: the color (sRGB).
    SHEEN_ROUGHNESS,       ///< KHR_materials_sheen: the roughness in alpha (linear).
    TRANSMISSION,          ///< KHR_materials_transmission: the factor in red (linear; with R12b2's transmission).
    THICKNESS,             ///< KHR_materials_volume: the thickness in green (linear; with R12b2's transmission).
    ANISOTROPY,            ///< KHR_materials_anisotropy: the direction in red and green ([0, 1] encoding of [−1, 1]), the strength in blue.
    IRIDESCENCE,           ///< KHR_materials_iridescence: the factor in red (linear).
    IRIDESCENCE_THICKNESS, ///< KHR_materials_iridescence: the film's thickness in green, between its minimum (0) and maximum (1).
};

/// @brief The extensions a material record uses (its extension block's lobes and slots; render-design.md R12b). Bitmask.
enum class MaterialExtension : std::uint32_t
{
    NONE = 0,              ///< None: the record's extension block is not read.
    SPECULAR = 1U << 0,    ///< KHR_materials_specular's textures (the factor and color without textures are the core record's F0, F90).
    CLEARCOAT = 1U << 1,   ///< A clearcoat.
    SHEEN = 1U << 2,       ///< A sheen.
    ANISOTROPY = 1U << 3,  ///< An anisotropic specular lobe.
    IRIDESCENCE = 1U << 4, ///< A thin film over the base.
    TRANSMISSION = 1U << 5, ///< Light let through the surface (the scene behind it, refracted; render-design.md R12b2).
    VOLUME = 1U << 6,       ///< A thickness under a transmissive surface, with attenuation (KHR_materials_volume).
    DISPERSION = 1U << 7,   ///< An index of refraction spread over the colors (KHR_materials_dispersion).
};

/// @brief Where a frame's geometry copy goes (GeometryCopy).
enum class GeometryTarget : std::uint8_t
{
    VERTICES,          ///< The vertex pool.
    INDICES,           ///< The index pool.
    IES_TABLES,        ///< The photometric profiles' tables.
    TRACE_HIERARCHIES, ///< The trace pool: each mesh's bounding volume hierarchy (render-design.md R10b).
    GRADING_LUTS,      ///< The grading LUTs' table (render-design.md R11b).
};

/// @brief How a renderer traces rays (render-design.md R10): the scene keeps what its tracer reads, and the ray-traced effects use it.
enum class TraceMethod : std::uint8_t
{
    NONE,      ///< No rays: no hierarchies, no ray-traced effects.
    SOFTWARE,  ///< Bounding volume hierarchies the CPU builds (a mesh's when it is added, the instances' when they change), traversed by
               ///< compute shaders: every GPU.
    HARDWARE,  ///< Ray queries over acceleration structures (DeviceFeature::RAY_QUERY must be enabled).
    AUTOMATIC, ///< HARDWARE where the device enabled DeviceFeature::RAY_QUERY, else SOFTWARE.
};

/// @brief What a light is, in physical units (render-design.md A26).
enum class LightKind : std::uint8_t
{
    DIRECTIONAL, ///< Parallel light (the sun): illuminance in lux; an angular radius widens highlights.
    POINT,       ///< From a point or a sphere (radius): intensity in candela (lumens / 4π).
    SPOT,        ///< A point or sphere light limited to a cone: intensity in candela.
    TUBE,        ///< A segment with a radius (a capsule): luminance in nits over its surface.
    RECTANGLE,   ///< A one-sided rectangle: luminance in nits.
    DISK,        ///< A one-sided disk: luminance in nits.
};

// =================================================================================================
// Constants
// =================================================================================================

/// @brief Instances a renderer holds by default (SceneDescription::maximum_instances).
inline constexpr std::uint32_t DEFAULT_MAXIMUM_INSTANCES = 1U << 16U;

/// @brief Meshes a renderer holds by default.
inline constexpr std::uint32_t DEFAULT_MAXIMUM_MESHES = 1U << 12U;

/// @brief Materials a renderer holds by default.
inline constexpr std::uint32_t DEFAULT_MAXIMUM_MATERIALS = 1U << 12U;

/// @brief Lights a renderer holds by default.
inline constexpr std::uint32_t DEFAULT_MAXIMUM_LIGHTS = 1U << 12U;

/// @brief Photometric profiles a renderer holds by default.
inline constexpr std::uint32_t DEFAULT_MAXIMUM_IES_PROFILES = 64;

/// @brief Values of a photometric profile's table (IES_TABLE_VERTICAL × IES_TABLE_HORIZONTAL).
inline constexpr std::uint32_t IES_TABLE_VALUES = 2048;

/// @brief Views a renderer holds by default.
inline constexpr std::uint32_t DEFAULT_MAXIMUM_VIEWS = 8;

/// @brief Vertices of every mesh together, by default.
inline constexpr std::uint32_t DEFAULT_MAXIMUM_VERTICES = 1U << 20U;

/// @brief Indices of every mesh together, by default.
inline constexpr std::uint32_t DEFAULT_MAXIMUM_INDICES = 1U << 22U;

/// @brief Words of the trace pool (every mesh's bounding volume hierarchy: RENDERER_BVH_NODE_WORDS a node, then a word a triangle;
///        about 7.5 words a triangle), by default. Only a renderer that traces rays has the pool.
inline constexpr std::uint32_t DEFAULT_MAXIMUM_TRACE_WORDS = 1U << 24U;

/// @brief Record bytes a frame uploads at most, by default (what does not fit waits for the next frame).
inline constexpr std::uint64_t DEFAULT_RECORD_UPLOAD_BYTES = 4U * 1024U * 1024U;

/// @brief Geometry bytes a frame uploads at most, by default.
inline constexpr std::uint64_t DEFAULT_GEOMETRY_UPLOAD_BYTES = 16U * 1024U * 1024U;

/// @brief The render graph's frames in flight, by default.
inline constexpr std::uint32_t DEFAULT_RENDERER_FRAMES_IN_FLIGHT = 2;

/// @brief Spacing in meters of the grid the frame's origin snaps to (the first view's camera, rounded).
inline constexpr double RENDERER_ORIGIN_GRID = 1024.0;

/// @brief Words of a vertex (GpuVertex).
inline constexpr std::uint32_t RENDERER_VERTEX_WORDS = 6;

/// @brief Words of a mesh's record (GpuMesh).
inline constexpr std::uint32_t RENDERER_MESH_WORDS = 16;

/// @brief Words of a material's record (GpuMaterial): RENDERER_MATERIAL_EXTENSION_WORD words, then its extension block.
inline constexpr std::uint32_t RENDERER_MATERIAL_WORDS = 192;

/// @brief Word of a material's record where its extension block starts (GpuMaterialExtension; render-design.md R12b).
inline constexpr std::uint32_t RENDERER_MATERIAL_EXTENSION_WORD = 64;

/// @brief Word of the extension block where its texture slots start (ExtensionTextureSlot order).
inline constexpr std::uint32_t RENDERER_MATERIAL_EXTENSION_TEXTURES_WORD = 32;

/// @brief Words of a material's texture slot (GpuTextureSlot).
inline constexpr std::uint32_t RENDERER_TEXTURE_SLOT_WORDS = 8;

/// @brief Word of a material's record where its texture slots start (TextureSlot order).
inline constexpr std::uint32_t RENDERER_MATERIAL_TEXTURES_WORD = 20;

/// @brief Words of an instance's record (GpuInstance).
inline constexpr std::uint32_t RENDERER_INSTANCE_WORDS = 32;

/// @brief Words of a view's constants (GpuView).
inline constexpr std::uint32_t RENDERER_VIEW_WORDS = 128;

/// @brief Words of a light's record (GpuLight).
inline constexpr std::uint32_t RENDERER_LIGHT_WORDS = 24;

/// @brief Words of an indirect draw record (VkDrawIndexedIndirectCommand).
inline constexpr std::uint32_t RENDERER_DRAW_WORDS = 5;

/// @brief Draw lists of a culling phase: solid, solid double-sided, masked, masked double-sided (each its pipeline).
inline constexpr std::uint32_t RENDERER_DRAW_LISTS = 4;

/// @brief Words of a view's counters: RendererCounter, then the draw lists' counts from RENDERER_LIST_COUNTERS.
inline constexpr std::uint32_t RENDERER_COUNTER_WORDS = 32;

/// @brief First counter word of the draw lists' counts: the first phase's RENDERER_DRAW_LISTS, then the second phase's.
inline constexpr std::uint32_t RENDERER_LIST_COUNTERS = 24;

/// @brief Transparent draw lists (render-design.md R12a): single-sided, double-sided; they follow a culling pass's RENDERER_DRAW_LISTS.
inline constexpr std::uint32_t RENDERER_TRANSPARENT_LISTS = 2;

/// @brief First counter word of the transparent lists' counts (between RendererCounter and RENDERER_LIST_COUNTERS).
inline constexpr std::uint32_t RENDERER_TRANSPARENT_LIST_COUNTERS = 22;

/// @brief The most transparency layers a view peels (render-design.md R12a).
inline constexpr std::uint32_t RENDERER_MAXIMUM_TRANSPARENCY_LAYERS = 8;

/// @brief Transparency layers a view peels by default: the nearest four transparent surfaces at each pixel.
inline constexpr std::uint32_t DEFAULT_TRANSPARENCY_LAYERS = 4;

/// @brief Words of a cluster of virtualized geometry as a selection writes it for the renderer (GpuGeometryCluster).
inline constexpr std::uint32_t RENDERER_GEOMETRY_CLUSTER_WORDS = 12;

/// @brief Words before a candidate list's clusters: the clusters appended (word 0, also past the capacity), then three unused.
inline constexpr std::uint32_t RENDERER_CANDIDATE_HEADER_WORDS = 4;

/// @brief Words of a view's geometry-cluster lists before their entries: the indirect draws of each phase's lists (four words each:
///        vertices, instances, first vertex, first instance; the first phase's four lists, then the second phase's), from
///        RENDERER_GEOMETRY_MESH_TASKS_WORD the same lists' mesh tasks (four words each: workgroups, 1, 1, unused), from
///        RENDERER_GEOMETRY_SOFTWARE_WORD the software rasterizer's dispatch (its clusters, 1, 1, unused). The entries: each draw
///        list's region (the capacity each), then the software list's.
inline constexpr std::uint32_t RENDERER_GEOMETRY_LIST_HEADER_WORDS = 72;

/// @brief The lists' header word where their mesh tasks' indirect arguments start.
inline constexpr std::uint32_t RENDERER_GEOMETRY_MESH_TASKS_WORD = 32;

/// @brief The lists' header word of the software rasterizer's indirect dispatch (a workgroup per cluster).
inline constexpr std::uint32_t RENDERER_GEOMETRY_SOFTWARE_WORD = 64;

/// @brief Clusters a view's software rasterizer draws at most (a dispatch's workgroups; past it, clusters go to the hardware).
inline constexpr std::uint32_t RENDERER_MAXIMUM_SOFTWARE_CLUSTERS = 65535;

/// @brief Virtual textures (render-design.md R9): the renderer reads the page table a VirtualTextureSource names in this layout —
///        docs/asset-formats.md "Virtual-texture page tables" (gfx::renderer_assets checks each constant against the asset library's
///        at compile time): a header of RENDERER_VIRTUAL_TEXTURE_TABLE_HEADER_WORDS words (0: textures, 3: first texture record, 5: mip
///        bias), pool records, texture records, entries.
inline constexpr std::uint32_t RENDERER_VIRTUAL_TEXTURE_TABLE_HEADER_WORDS = 16;

/// @brief Words of a pool's record in a virtual-texture page table (0 slots across, 1 down, 3 stored tile size, 6–7 the layers'
///        size, from RENDERER_VIRTUAL_TEXTURE_POOL_IMAGES_WORD each layer's bindless image).
inline constexpr std::uint32_t RENDERER_VIRTUAL_TEXTURE_POOL_WORDS = 16;

/// @brief Word of a pool's record holding its first layer's bindless image index.
inline constexpr std::uint32_t RENDERER_VIRTUAL_TEXTURE_POOL_IMAGES_WORD = 8;

/// @brief Words of a texture's record in a virtual-texture page table (0 width, 1 height, 2 tile size, 3 levels, 4 pool, 5 address,
///        6 layers; from RENDERER_VIRTUAL_TEXTURE_LEVELS_WORD each level's first entry).
inline constexpr std::uint32_t RENDERER_VIRTUAL_TEXTURE_RECORD_WORDS = 32;

/// @brief Word of a texture's record holding its level 0's first entry.
inline constexpr std::uint32_t RENDERER_VIRTUAL_TEXTURE_LEVELS_WORD = 8;

/// @brief Texels of border around each tile's core in a pool slot.
inline constexpr std::uint32_t RENDERER_VIRTUAL_TEXTURE_BORDER = 4;

/// @brief A page-table entry mapping a slot (its level at RENDERER_VIRTUAL_PAGE_LEVEL_SHIFT, its slot below).
inline constexpr std::uint32_t RENDERER_VIRTUAL_PAGE_VALID = 0x80000000U;

/// @brief Shift of the mapped level in a page-table entry.
inline constexpr std::uint32_t RENDERER_VIRTUAL_PAGE_LEVEL_SHIFT = 24;

/// @brief The slot bits of a page-table entry.
inline constexpr std::uint32_t RENDERER_VIRTUAL_PAGE_SLOT_MASK = 0x00FFFFFFU;

/// @brief A texture record's address mode repeating the texture (0: clamped).
inline constexpr std::uint32_t RENDERER_VIRTUAL_TEXTURE_ADDRESS_WRAP = 1;

/// @brief Words of a streaming feedback buffer before its entries (appended, capacity, two reserved), then two words an entry: a
///        texture tile (texture | level << 16, x | y << 16) or, with RENDERER_FEEDBACK_GEOMETRY_TAG in the first word, a page of
///        virtualized geometry (geometry | tag, page).
inline constexpr std::uint32_t RENDERER_FEEDBACK_HEADER_WORDS = 4;

/// @brief Marks a streaming feedback entry as a geometry page.
inline constexpr std::uint32_t RENDERER_FEEDBACK_GEOMETRY_TAG = 0x80000000U;

/// @brief A material texture slot's image word naming a virtual texture: this flag | layer << RENDERER_VIRTUAL_TEXTURE_LAYER_SHIFT |
///        the texture's index (below 2^16).
inline constexpr std::uint32_t RENDERER_TEXTURE_VIRTUAL = 0x40000000U;

/// @brief Shift of the layer in a virtual texture slot's image word.
inline constexpr std::uint32_t RENDERER_VIRTUAL_TEXTURE_LAYER_SHIFT = 16;

/// @brief Layers of a virtual texture at most (the asset library's).
inline constexpr std::uint32_t RENDERER_VIRTUAL_TEXTURE_LAYERS = 4;

/// @brief Virtual textures a page table names at most (a slot's 16 bits).
inline constexpr std::uint32_t RENDERER_MAXIMUM_VIRTUAL_TEXTURES = 65536;

/// @brief Samples an anisotropic virtual-texture lookup takes at most along its footprint's major axis.
inline constexpr std::uint32_t RENDERER_MAXIMUM_ANISOTROPY = 8;

/// @brief Subtracted from a footprint's ratio of axes before it is rounded up to a count of samples, in 1/256ths: rounding errors of a
///        ratio that is a whole number (an isotropic surface seen head-on: 1) must not take one more sample at a finer level.
inline constexpr std::uint32_t RENDERER_ANISOTROPY_TOLERANCE_256THS = 1;

/// @brief Side of the square of pixels of which one writes a virtual texture's feedback each frame, in turn.
inline constexpr std::uint32_t RENDERER_FEEDBACK_PERIOD = 8;

/// @brief A virtual texture slot's image word naming a UDIM set of the source's set table (with RENDERER_TEXTURE_VIRTUAL; the low 16
///        bits are the set's index): the integer part of the texture coordinates picks the set's cell, the rest samples its texture.
inline constexpr std::uint32_t RENDERER_TEXTURE_UDIM = 0x20000000U;

/// @brief Words of a UDIM set table's header ([0] the sets it holds records of).
inline constexpr std::uint32_t RENDERER_UDIM_TABLE_HEADER_WORDS = 4;

/// @brief Words of a UDIM set's record in its table: the word of its first cell, columns, rows, one unused (its cells' texture
///        indices follow each other row after row; a missing cell names no texture of the page table).
inline constexpr std::uint32_t RENDERER_UDIM_SET_WORDS = 4;

/// @brief A virtual texture slot's image word naming a runtime virtual texture of the renderer (with RENDERER_TEXTURE_VIRTUAL; the low
///        16 bits are its index): sampled through the runtime textures' page table (GpuView::runtime_virtual_texture_table), its
///        feedback appended to the runtime textures' feedback.
inline constexpr std::uint32_t RENDERER_TEXTURE_RUNTIME = 0x10000000U;

/// @brief Texels a side of a runtime virtual texture at most.
inline constexpr std::uint32_t RENDERER_MAXIMUM_RUNTIME_TEXTURE_SIZE = 65536;

/// @brief Texels a side of a runtime virtual texture's tiles at least.
inline constexpr std::uint32_t RENDERER_MINIMUM_RUNTIME_TILE_SIZE = 16;

/// @brief Texels a side of a runtime virtual texture's tiles at most.
inline constexpr std::uint32_t RENDERER_MAXIMUM_RUNTIME_TILE_SIZE = 512;

/// @brief Texels a side of a runtime virtual texture's pool layer at most (its slots fill rows of it, then further layers).
inline constexpr std::uint32_t RENDERER_RUNTIME_POOL_SIZE = 4096;

/// @brief Frames a runtime virtual texture's tile stays resident at least after it was last sampled or rendered (and the frames its
///        feedback takes to come back).
inline constexpr std::uint32_t RENDERER_RUNTIME_PROTECTED_FRAMES = 4;

/// @brief Frames a runtime virtual texture's request is kept without being asked for again.
inline constexpr std::uint32_t RENDERER_RUNTIME_REQUEST_FRAMES = 30;

/// @brief Default triangles of a virtualized mesh's ray-tracing proxy at most (gfx::renderer_assets: the finest level of its root pages
///        within them).
inline constexpr std::uint32_t DEFAULT_PROXY_TRIANGLES = 4096;

/// @brief Default pixels a cluster's box spans at most on its view for the software rasterizer to draw it (0: never).
inline constexpr std::uint32_t DEFAULT_SOFTWARE_RASTERIZATION_PIXELS = 32;

/// @brief Words of a view's retried geometry clusters before their entries: their count, then the second phase's dispatch.
inline constexpr std::uint32_t RENDERER_GEOMETRY_RETRY_HEADER_WORDS = 4;

/// @brief Words of the virtual shadow map's cluster draws before the draws: each list's count (RENDERER_DRAW_LISTS words, then
///        unused ones up to 16).
inline constexpr std::uint32_t RENDERER_GEOMETRY_DRAW_HEADER_WORDS = 16;

/// @brief Triangles of a cluster of virtualized geometry at most (each cluster's draw has three vertices per triangle of the
///        largest: those past its own are degenerate).
inline constexpr std::uint32_t RENDERER_MAXIMUM_CLUSTER_TRIANGLES = 256;

/// @brief Bit of a visibility buffer's first word marking a cluster of virtualized geometry (the rest: its candidate plus one;
///        without it: the instance plus one).
inline constexpr std::uint32_t RENDERER_VISIBILITY_GEOMETRY_BIT = 0x80000000U;

/// @brief Default runtime virtual textures a renderer holds at most.
inline constexpr std::uint32_t DEFAULT_MAXIMUM_RUNTIME_TEXTURES = 16;

/// @brief Default entries of the runtime virtual textures' page table (a tile of every level of every texture each).
inline constexpr std::uint32_t DEFAULT_RUNTIME_TEXTURE_ENTRIES = 1U << 18U;

/// @brief Default feedback entries of runtime virtual textures a frame holds.
inline constexpr std::uint32_t DEFAULT_RUNTIME_FEEDBACK_CAPACITY = 16384;

/// @brief Default candidate clusters a view holds (a selection's clusters past it are dropped and counted).
inline constexpr std::uint32_t DEFAULT_MAXIMUM_GEOMETRY_CANDIDATES = 1U << 17U;

/// @brief Default triangles of a cluster at most (the geometry's cooking: GEOMETRY_CLUSTER_TRIANGLES).
inline constexpr std::uint32_t DEFAULT_CLUSTER_TRIANGLES = 128;

/// @brief Default error, in pixels, a view's virtualized geometry may show (its levels of detail chosen by it).
inline constexpr float DEFAULT_GEOMETRY_PIXEL_ERROR = 1.0F;

/// @brief A mesh's record flag: virtualized geometry (drawn as the clusters a VirtualGeometrySource selects, not by its indices).
inline constexpr std::uint32_t GPU_MESH_VIRTUALIZED = 1U;

/// @brief Invocations of a culling workgroup (an instance each).
inline constexpr std::uint32_t RENDERER_CULLING_WORKGROUP = 64;

/// @brief Width and height of the workgroups of per-pixel passes, and of the classification's tiles.
inline constexpr std::uint32_t RENDERER_IMAGE_WORKGROUP = 8;

/// @brief Texels across of the region of the hierarchical depth a box is tested against.
inline constexpr std::uint32_t RENDERER_OCCLUSION_TEXELS = 2;

/// @brief Levels of a hierarchical depth at most (views up to 32768 pixels across).
inline constexpr std::uint32_t MAXIMUM_HIERARCHICAL_DEPTH_LEVELS = 16;

/// @brief Clip-space w below which a box corner counts as behind the camera (the box is then never occluded).
inline constexpr float RENDERER_NEAR_W = 1.0e-5F;

/// @brief The level of the hierarchical depth the HIERARCHICAL_DEPTH view shows.
inline constexpr std::uint32_t RENDERER_DEBUG_DEPTH_LEVEL = 3;

/// @brief Entries along each axis (view cosine, roughness) of the DFG table.
inline constexpr std::uint32_t RENDERER_DFG_SIZE = 32;

/// @brief Importance samples of each entry of the DFG table (the GPU and the CPU reference alike).
inline constexpr std::uint32_t RENDERER_DFG_SAMPLES = 1024;

/// @brief Smallest perceptual roughness the lobes use (point lights' highlights stay finite in half floats).
inline constexpr double RENDERER_MINIMUM_ROUGHNESS = 0.045;

/// @brief Smallest view cosine the shading uses (grazing views).
inline constexpr double RENDERER_MINIMUM_COSINE = 1.0e-4;

/// @brief Smallest distance in meters a punctual light's falloff uses.
inline constexpr double RENDERER_MINIMUM_LIGHT_DISTANCE = 0.01;

/// @brief Screen-space variance of the specular anti-aliasing kernel (Tokuyoshi–Kaplanyan).
inline constexpr double RENDERER_SPECULAR_ANTIALIASING_VARIANCE = 0.15;

/// @brief Largest roughness² the specular anti-aliasing adds.
inline constexpr double RENDERER_SPECULAR_ANTIALIASING_THRESHOLD = 0.2;

/// @brief Clusters of a view across (light lists).
inline constexpr std::uint32_t RENDERER_CLUSTER_COLUMNS = 16;

/// @brief Clusters of a view down.
inline constexpr std::uint32_t RENDERER_CLUSTER_ROWS = 9;

/// @brief Clusters of a view in depth, spaced logarithmically from the near plane to RENDERER_CLUSTER_FAR.
inline constexpr std::uint32_t RENDERER_CLUSTER_SLICES = 24;

/// @brief Distance in meters of the last cluster slice's far side (farther pixels use the last slice).
inline constexpr double RENDERER_CLUSTER_FAR = 1000.0;

/// @brief Lights a cluster lists at most (more are dropped and counted, CLUSTER_OVERFLOWS; the LIGHT_COUNT view shows where).
inline constexpr std::uint32_t RENDERER_CLUSTER_LIGHTS = 128;

/// @brief Words of a cluster's list: its count, then RENDERER_CLUSTER_LIGHTS light slots in increasing order.
inline constexpr std::uint32_t RENDERER_CLUSTER_WORDS = 129;

/// @brief Illuminance in lux at which a light without a range stops (its range: where its peak falls to this).
inline constexpr double RENDERER_LIGHT_CUTOFF = 0.05;

/// @brief Invocations of the light culling's workgroups.
inline constexpr std::uint32_t RENDERER_LIGHT_WORKGROUP = 64;

/// @brief Vertical angles (0° to 180°) of a photometric profile's table as the shaders sample it.
inline constexpr std::uint32_t IES_TABLE_VERTICAL = 64;

/// @brief Horizontal angles (0° to 360°) of a photometric profile's table.
inline constexpr std::uint32_t IES_TABLE_HORIZONTAL = 32;

/// @brief Angles an IES file lists at most along each axis (more: refused).
inline constexpr std::uint32_t MAXIMUM_IES_ANGLES = 1024;

/// @brief Keyword lines of an IES file kept (the rest are skipped).
inline constexpr std::uint32_t MAXIMUM_IES_KEYWORDS = 64;

/// @brief Texture slots of a material (TextureSlot).
inline constexpr std::uint32_t MATERIAL_TEXTURE_SLOTS = 5;

/// @brief Texture slots of a material's extensions (ExtensionTextureSlot).
inline constexpr std::uint32_t MATERIAL_EXTENSION_TEXTURE_SLOTS = 12;

/// @brief The clearcoat's reflectance at normal incidence (KHR_materials_clearcoat: a dielectric of index of refraction 1.5).
inline constexpr double RENDERER_CLEARCOAT_F0 = 0.04;

/// @brief Steps along each axis (the light's cosine, its azimuth) of the grid the sheen albedo table sums the sheen lobe on.
inline constexpr std::uint32_t RENDERER_SHEEN_ALBEDO_STEPS = 64;

/// @brief KHR_materials_iridescence's defaults: the film's index of refraction and its thickness range (nanometers).
inline constexpr float DEFAULT_IRIDESCENCE_IOR = 1.3F;
inline constexpr float DEFAULT_IRIDESCENCE_THICKNESS_MINIMUM = 100.0F;
inline constexpr float DEFAULT_IRIDESCENCE_THICKNESS_MAXIMUM = 400.0F;

/// @brief A material texture naming no virtual texture (VirtualTextureReference).
inline constexpr std::uint32_t NO_VIRTUAL_TEXTURE = 0xFFFFFFFFU;

/// @brief A texture slot holding no texture (GpuMaterial).
inline constexpr std::uint32_t NO_TEXTURE = 0xFFFFFFFFU;

/// @brief A light without a photometric profile (GpuLight).
inline constexpr std::uint32_t NO_IES_PROFILE = 0xFFFFFFFFU;

/// @brief GpuInstance::flags: the slot holds a live, drawable instance.
inline constexpr std::uint32_t GPU_INSTANCE_LIVE = 1U;

/// @brief GpuInstance::flags: where InstanceFlag bits start.
inline constexpr std::uint32_t GPU_INSTANCE_FLAG_SHIFT = 8U;

/// @brief GpuView::flags: last frame's visibility bits are valid (the first phase draws them).
inline constexpr std::uint32_t GPU_VIEW_HISTORY_VALID = 1U;

/// @brief GpuView::flags: the projection is orthographic (rays parallel to camera_forward).
inline constexpr std::uint32_t GPU_VIEW_ORTHOGRAPHIC = 2U;

/// @brief Shading models the classification sorts tiles into (ShadingModel, BACKGROUND included).
inline constexpr std::uint32_t RENDERER_SHADING_MODELS = 4;

/// @brief Words before a view's tile lists: an indirect dispatch (x, y, z) per shading model.
inline constexpr std::uint32_t RENDERER_TILE_HEADER_WORDS = 16;

/// @brief The visibility buffer: instance + 1 and triangle per pixel.
inline constexpr Format RENDERER_VISIBILITY_FORMAT = Format::R32G32_UINT;

/// @brief Depth (reversed: 1 near, 0 far).
inline constexpr Format RENDERER_DEPTH_FORMAT = Format::D32_SFLOAT;

/// @brief The hierarchical depth (each texel the farthest depth below it).
inline constexpr Format RENDERER_HIERARCHICAL_DEPTH_FORMAT = Format::R32_SFLOAT;

/// @brief Linear color (scene-referred radiance, or a debug view).
inline constexpr Format RENDERER_COLOR_FORMAT = Format::R16G16B16A16_SFLOAT;

/// @brief The thin G-buffer's world shading normal and perceptual roughness.
inline constexpr Format RENDERER_NORMAL_FORMAT = Format::R16G16B16A16_SFLOAT;

/// @brief The thin G-buffer's base color and metalness.
inline constexpr Format RENDERER_BASE_COLOR_FORMAT = Format::R8G8B8A8_UNORM;

/// @brief The thin G-buffer's emitted radiance and ambient occlusion.
inline constexpr Format RENDERER_EMISSIVE_FORMAT = Format::R16G16B16A16_SFLOAT;

/// @brief The thin G-buffer's dielectric F0 (color) and F90.
inline constexpr Format RENDERER_SPECULAR_FORMAT = Format::R16G16B16A16_SFLOAT;

/// @brief The DFG table (red: the specular albedo's F0 part, green: its F90 part; blue: the sheen lobe's albedo, render-design.md R12b).
inline constexpr Format RENDERER_DFG_FORMAT = Format::R16G16B16A16_SFLOAT;

/// @brief The G-buffer's material extensions at the pixels of extended materials (render-design.md R12b): the sheen's color and
///        roughness (unorm8 × 4); the clearcoat's factor and roughness, the anisotropy's strength, the iridescence's factor (unorm8 × 4);
///        the clearcoat normal (octahedral snorm12 × 2, bits 0–23) and the film's thickness's low byte (half float); the anisotropy's
///        tangent (octahedral snorm12 × 2) and the thickness's high byte.
inline constexpr Format RENDERER_EXTENSION_FORMAT = Format::R32G32B32A32_UINT;
/// @brief A transparency layer's transmission target (render-design.md R12b2): the transmission factor and the thickness in the
///        instance's units at transmissive pixels.
inline constexpr Format RENDERER_TRANSMISSION_FORMAT = Format::R16G16_SFLOAT;
/// @brief KHR_materials_dispersion: the index of refraction's spread per unit of dispersion, (ior − 1) × this either side of green.
inline constexpr double RENDERER_DISPERSION_SPREAD = 0.025;

/// @brief The display-referred output (sRGB-encoded values).
inline constexpr Format RENDERER_OUTPUT_FORMAT = Format::R8G8B8A8_UNORM;

/// @brief Format of a view's motion vectors: x and y in render pixels (this frame's unjittered place minus last frame's), z and w 0.
inline constexpr Format RENDERER_MOTION_FORMAT = Format::R16G16B16A16_SFLOAT;

/// @brief A transparency layer's coverage (opacity) and the reactive mask (render-design.md R12a).
inline constexpr Format RENDERER_COVERAGE_FORMAT = Format::R32_SFLOAT;

/// @brief The transparency layers covering each pixel.
inline constexpr Format RENDERER_LAYER_COUNT_FORMAT = Format::R32_UINT;

/// @brief Format of a view's temporal output (its extent; the next frame's history).
inline constexpr Format RENDERER_TEMPORAL_FORMAT = Format::R16G16B16A16_SFLOAT;

/// @brief The current frame's share of temporal anti-aliasing's blend where a sample lies on the output pixel (less where the nearest
///        sample is farther: an upscaled output takes more history between samples).
inline constexpr float RENDERER_TEMPORAL_BLEND = 0.1F;

/// @brief The current frame's share of temporal anti-aliasing's blend (at a sample on the output pixel) where last frame's output is
///        read halfway between its texels: every such read blurs it a little, and repeated every frame the blur adds up, so a history
///        read between texels is kept for fewer frames (Jimenez's filmic SMAA T2x); read at a texel's center (still, or moving whole
///        pixels) it is exact and the share is RENDERER_TEMPORAL_BLEND, in between it is interpolated.
inline constexpr float RENDERER_TEMPORAL_RESAMPLED_BLEND = 0.4F;

/// @brief The current frame's share of temporal anti-aliasing's blend is at least the reactive mask times this (render-design.md R12a):
///        the mask is the share of the pixel transparent surfaces make that the motion vectors do not describe, and as in FSR 2 a mask
///        of 1 discards last frame's picture (measured: faint moving bars' trail 25 % fainter than with no mask, 12 % with 0.6).
inline constexpr float RENDERER_TEMPORAL_REACTIVE_SHARE = 1.0F;

/// @brief The coverage from which the nearest transparency layer's motion vectors replace the opaque surface's (render-design.md R12a):
///        temporal anti-aliasing and motion blur then follow the transparent surface, and the reactive mask keeps only the share of the
///        pixel that motion does not describe (the layers behind it).
inline constexpr float RENDERER_TRANSPARENCY_MOTION_COVERAGE = 0.5F;

/// @brief Standard deviation, in output pixels, of the Gaussian temporal anti-aliasing weighs this frame's samples by (their distance
///        to the output pixel's center): near a pixel's box, so a converged picture approaches the supersampled one (wider blurs it).
inline constexpr float RENDERER_TEMPORAL_FILTER_DEVIATION = 0.4F;

/// @brief Standard deviations of the neighborhood's colors (YCoCg) the history is clipped to (A30's neighborhood clipping).
inline constexpr float RENDERER_TEMPORAL_CLIP_GAMMA = 1.25F;

/// @brief Jitter phases at a render scale of 1 (Halton 2, 3); a scale s takes RENDERER_JITTER_PHASES / s² of them, at most
///        RENDERER_MAXIMUM_JITTER_PHASES (every output pixel sees samples near it).
inline constexpr std::uint32_t RENDERER_JITTER_PHASES = 8;

/// @brief The most jitter phases a view cycles through.
inline constexpr std::uint32_t RENDERER_MAXIMUM_JITTER_PHASES = 64;

/// @brief Format of a view's output when it encodes HDR10 (PQ, BT.2020).
inline constexpr Format RENDERER_HDR10_FORMAT = Format::A2B10G10R10_UNORM_PACK32;

/// @brief Format of a view's output when it encodes scRGB (linear BT.709, 1 = 80 cd/m²).
inline constexpr Format RENDERER_SCRGB_FORMAT = Format::R16G16B16A16_SFLOAT;

/// @brief Format of the bloom's levels.
inline constexpr Format RENDERER_BLOOM_FORMAT = Format::R16G16B16A16_SFLOAT;

/// @brief Bins of automatic exposure's histogram of log2 luminance.
inline constexpr std::uint32_t RENDERER_EXPOSURE_BINS = 256;

/// @brief Words of a view's exposure buffer: the exposure, its EV100, the EV100 it adapts toward, 1 once written.
inline constexpr std::uint32_t RENDERER_EXPOSURE_WORDS = 4;

/// @brief Levels of the bloom's chains by default (the first at half the view's extent).
inline constexpr std::uint32_t DEFAULT_BLOOM_LEVELS = 6;

/// @brief Most levels of the bloom's chains.
inline constexpr std::uint32_t RENDERER_MAXIMUM_BLOOM_LEVELS = 8;

/// @brief The luminance of an HDR output's paper white by default, cd/m² (ITU-R BT.2408's reference white).
inline constexpr float DEFAULT_PAPER_WHITE = 203.0F;

/// @brief The display's peak luminance HDR outputs are brought within by default, cd/m².
inline constexpr float DEFAULT_PEAK_LUMINANCE = 1000.0F;

/// @brief The luminance of PQ's largest signal (SMPTE ST 2084), cd/m².
inline constexpr float PQ_MAXIMUM_LUMINANCE = 10000.0F;

/// @brief The luminance scRGB's 1 stands for, cd/m².
inline constexpr float SCRGB_REFERENCE_WHITE = 80.0F;

/// @brief Texels along each side of a scene's grading LUTs by default.
inline constexpr std::uint32_t DEFAULT_GRADING_LUT_SIZE = 32;

/// @brief Most texels along each side of a grading LUT.
inline constexpr std::uint32_t MAXIMUM_GRADING_LUT_SIZE = 64;

/// @brief Grading LUTs a scene holds at once by default.
inline constexpr std::uint32_t DEFAULT_MAXIMUM_GRADING_LUTS = 2;

/// @brief Seconds between frames until Renderer::set_frame_time() says otherwise (automatic exposure's adaptation).
inline constexpr float DEFAULT_FRAME_SECONDS = 1.0F / 60.0F;

/// @brief Depth of field (render-design.md R11c): the side of the tiles whose largest circle of confusion sets each pixel's kernel
///        (from the 3 × 3 tiles around it), in shown pixels. At least the largest radius: every sample within it lies in those tiles.
inline constexpr std::uint32_t RENDERER_DEPTH_OF_FIELD_TILE = 32;

/// @brief Samples of the depth-of-field gather besides the pixel itself (a Vogel disk: depth_of_field_disk()).
inline constexpr std::uint32_t RENDERER_DEPTH_OF_FIELD_SAMPLES = 48;

/// @brief A sample is in front of a pixel when nearer than the pixel's distance less this fraction of it.
inline constexpr float RENDERER_DEPTH_OF_FIELD_DEPTH_MARGIN = 0.02F;

/// @brief The distance standing for the background (nothing drawn, or past it) in depth of field and motion blur, meters.
inline constexpr float RENDERER_DEPTH_OF_FIELD_FAR = 1.0e30F;

/// @brief The largest circle of confusion a view may ask for, pixels (its radius).
inline constexpr float RENDERER_MAXIMUM_DEPTH_OF_FIELD_RADIUS = 32.0F;

/// @brief Circles of confusion are clamped to this radius by default, pixels.
inline constexpr float DEFAULT_DEPTH_OF_FIELD_RADIUS = 16.0F;

/// @brief A camera's sensor height by default (full frame), meters: with the vertical field of view, the lens's focal length.
inline constexpr float DEFAULT_SENSOR_HEIGHT = 0.024F;

/// @brief The distance in focus by default, meters.
inline constexpr float DEFAULT_FOCUS_DISTANCE = 10.0F;

/// @brief Format of the circles of confusion (signed radius in shown pixels, linear distance in meters).
inline constexpr Format RENDERER_CIRCLE_OF_CONFUSION_FORMAT = Format::R32G32_SFLOAT;

/// @brief Motion blur (render-design.md R11c): the side of the tiles whose longest motion sets each pixel's direction (from the 3 × 3
///        tiles around it), in shown pixels. At least the largest radius.
inline constexpr std::uint32_t RENDERER_MOTION_BLUR_TILE = 32;

/// @brief Samples along the dominant motion, the pixel itself the middle one (N + 1 a power of two: the sample positions are exact).
inline constexpr std::uint32_t RENDERER_MOTION_BLUR_SAMPLES = 15;

/// @brief Motion blur's soft depth comparisons fall from 1 to 0 over this fraction of the pixel's distance.
inline constexpr float RENDERER_MOTION_BLUR_DEPTH_EXTENT = 0.02F;

/// @brief The longest half streak a view may ask for, pixels.
inline constexpr float RENDERER_MAXIMUM_MOTION_BLUR_RADIUS = 32.0F;

/// @brief Half streaks are clamped to this length by default, pixels.
inline constexpr float DEFAULT_MOTION_BLUR_RADIUS = 16.0F;

/// @brief Words of the atmosphere's record (GpuAtmosphere), after the views' constants.
inline constexpr std::uint32_t RENDERER_ATMOSPHERE_WORDS = 64;

/// @brief Entries of the atmosphere's transmittance table across (zenith cosines).
inline constexpr std::uint32_t RENDERER_TRANSMITTANCE_WIDTH = 256;

/// @brief Entries of the transmittance table down (altitudes).
inline constexpr std::uint32_t RENDERER_TRANSMITTANCE_HEIGHT = 64;

/// @brief Integration steps of each transmittance entry.
inline constexpr std::uint32_t RENDERER_TRANSMITTANCE_STEPS = 40;

/// @brief Entries of the multiple-scattering table along each axis (sun cosine, altitude).
inline constexpr std::uint32_t RENDERER_MULTIPLE_SCATTERING_SIZE = 32;

/// @brief Directions of a multiple-scattering entry along each axis of its grid on the sphere.
inline constexpr std::uint32_t RENDERER_MULTIPLE_SCATTERING_DIRECTION_SIDE = 8;

/// @brief Directions of a multiple-scattering entry (the grid: RENDERER_MULTIPLE_SCATTERING_DIRECTION_SIDE²).
inline constexpr std::uint32_t RENDERER_MULTIPLE_SCATTERING_DIRECTIONS = 64;

/// @brief Integration steps along each direction of a multiple-scattering entry.
inline constexpr std::uint32_t RENDERER_MULTIPLE_SCATTERING_STEPS = 20;

/// @brief Entries of a view's sky-view table across (azimuth from the sun).
inline constexpr std::uint32_t RENDERER_SKY_VIEW_WIDTH = 192;

/// @brief Entries of the sky-view table down (zenith angle, denser at the horizon).
inline constexpr std::uint32_t RENDERER_SKY_VIEW_HEIGHT = 108;

/// @brief Integration steps of each sky-view entry (and of each texel of the captured sky).
inline constexpr std::uint32_t RENDERER_SKY_VIEW_STEPS = 32;

/// @brief Froxels of a view's aerial perspective volume across and down.
inline constexpr std::uint32_t RENDERER_AERIAL_PERSPECTIVE_SIZE = 32;

/// @brief Slices of the aerial perspective volume in depth (quadratic to RENDERER_AERIAL_PERSPECTIVE_DEPTH).
inline constexpr std::uint32_t RENDERER_AERIAL_PERSPECTIVE_SLICES = 32;

/// @brief Distance in kilometers of the aerial perspective volume's last slice (farther: the last slice).
inline constexpr double RENDERER_AERIAL_PERSPECTIVE_DEPTH = 32.0;

/// @brief Integration steps between two slices of an aerial perspective column (each column is marched once, slice after slice).
inline constexpr std::uint32_t RENDERER_AERIAL_PERSPECTIVE_SEGMENT_STEPS = 2;

/// @brief Kilometers above the ground the multiple-scattering table starts (rays leave the ground).
inline constexpr double RENDERER_PLANET_RADIUS_OFFSET = 0.01;

/// @brief Texels across a face of the captured environment cube (level 0).
inline constexpr std::uint32_t RENDERER_ENVIRONMENT_SIZE = 64;

/// @brief Levels of the captured environment cube (64 to 1 texels).
inline constexpr std::uint32_t RENDERER_ENVIRONMENT_LEVELS = 7;

/// @brief Levels of a prefiltered cube (64 to 2 texels): level l holds perceptual roughness l / (levels − 1).
inline constexpr std::uint32_t RENDERER_SPECULAR_LEVELS = 6;

/// @brief GGX samples of each texel of a prefiltered cube (the GPU and the CPU reference alike).
inline constexpr std::uint32_t RENDERER_PREFILTER_SAMPLES = 128;

/// @brief The environment cube level the irradiance is projected from (16 texels across).
inline constexpr std::uint32_t RENDERER_IRRADIANCE_LEVEL = 2;

/// @brief Spherical-harmonic coefficients of an irradiance (orders 0 to 2).
inline constexpr std::uint32_t RENDERER_SH_COEFFICIENTS = 9;

/// @brief Words of an irradiance: RENDERER_SH_COEFFICIENTS RGB coefficients, four words each.
inline constexpr std::uint32_t RENDERER_IRRADIANCE_WORDS = 36;

/// @brief Invocations of the irradiance projection (one workgroup).
inline constexpr std::uint32_t RENDERER_IRRADIANCE_WORKGROUP = 256;

/// @brief Reflection probes a renderer holds by default.
inline constexpr std::uint32_t DEFAULT_MAXIMUM_REFLECTION_PROBES = 16;

/// @brief Texels across a face of a reflection probe's capture (level 0).
inline constexpr std::uint32_t RENDERER_REFLECTION_PROBE_SIZE = 128;

/// @brief Levels of a reflection probe's capture (128 to 1 texels).
inline constexpr std::uint32_t RENDERER_REFLECTION_PROBE_LEVELS = 8;

/// @brief Words of a reflection probe's record (GpuReflectionProbe).
inline constexpr std::uint32_t RENDERER_REFLECTION_PROBE_WORDS = 32;

/// @brief No light (GpuAtmosphere::sun_light without a sun).
inline constexpr std::uint32_t NO_LIGHT = 0xFFFFFFFFU;

/// @brief GpuView::flags: the scene has a sky (atmosphere tables, environment lighting).
inline constexpr std::uint32_t GPU_VIEW_SKY = 4U;

/// @brief GpuView::flags: a reflection probe's capture face (no aerial perspective, no probes).
inline constexpr std::uint32_t GPU_VIEW_CAPTURE = 8U;

/// @brief GpuAtmosphere::flags: the environment and the background are the atmosphere (else a constant radiance).
inline constexpr std::uint32_t GPU_SKY_ATMOSPHERE = 1U;

/// @brief GpuAtmosphere::flags: the air between the camera and surfaces scatters and absorbs.
inline constexpr std::uint32_t GPU_SKY_AERIAL_PERSPECTIVE = 2U;

/// @brief GpuAtmosphere::flags: the background shows the sun's disk.
inline constexpr std::uint32_t GPU_SKY_SUN_DISK = 4U;

/// @brief GpuReflectionProbe::flags: the slot holds a probe.
inline constexpr std::uint32_t GPU_PROBE_LIVE = 1U;

/// @brief GpuReflectionProbe::flags: its cube holds a capture (else the shading skips it).
inline constexpr std::uint32_t GPU_PROBE_CAPTURED = 2U;

/// @brief Cascades a shadowed directional light has at most.
inline constexpr std::uint32_t RENDERER_MAXIMUM_CASCADES = 4;

/// @brief Cascades of a shadowed directional light by default.
inline constexpr std::uint32_t DEFAULT_SHADOW_CASCADES = 4;

/// @brief Texels across a shadow cascade by default.
inline constexpr std::uint32_t DEFAULT_SHADOW_RESOLUTION = 2048;

/// @brief Meters from the camera the cascades cover by default.
inline constexpr float DEFAULT_SHADOW_DISTANCE = 100.0F;

/// @brief The cascades' split scheme by default: 0 uniform in depth, 1 logarithmic (Zhang's practical split scheme blends them).
inline constexpr float DEFAULT_SHADOW_SPLIT_BLEND = 0.75F;

/// @brief Words of the shadows' record (GpuShadow), followed by RENDERER_MAXIMUM_CASCADES cascade records.
inline constexpr std::uint32_t RENDERER_SHADOW_WORDS = 16;

/// @brief Words of a shadow cascade's record (GpuShadowCascade).
inline constexpr std::uint32_t RENDERER_SHADOW_CASCADE_WORDS = 32;

/// @brief Hardware-filtered taps across each axis of the shadow filter (a grid of 4 × 4 bilinear comparisons spanning the radius).
inline constexpr std::uint32_t RENDERER_SHADOW_FILTER_TAPS = 4;

/// @brief Steps of a contact shadow's march through the view's depth.
inline constexpr std::uint32_t RENDERER_CONTACT_SHADOW_STEPS = 16;

/// @brief Depth of the surfaces a contact shadow's ray may pass behind before it counts as blocked (times the step length).
inline constexpr float RENDERER_CONTACT_SHADOW_THICKNESS = 4.0F;

/// @brief Slices of the hemisphere ground-truth ambient occlusion integrates per pixel (each turned by the pixel's place in a 4 × 4
///        pattern, which the blur's 4 × 4 mean then covers).
inline constexpr std::uint32_t RENDERER_AO_SLICES = 4;

/// @brief Positions on each side of an ambient occlusion slice where its horizon is searched (spread quadratically over the radius).
inline constexpr std::uint32_t RENDERER_AO_STEPS = 8;

/// @brief Default radius (meters) within which ambient occlusion looks for occluders.
inline constexpr float DEFAULT_AMBIENT_OCCLUSION_RADIUS = 1.0F;

/// @brief Iterations of a screen-space reflection's hierarchical trace.
inline constexpr std::uint32_t RENDERER_SSR_ITERATIONS = 96;

/// @brief Perceptual roughness from which screen-space reflections fade out.
inline constexpr float RENDERER_SSR_ROUGHNESS_START = 0.25F;

/// @brief Perceptual roughness at which screen-space reflections are gone (the environment's alone).
inline constexpr float RENDERER_SSR_ROUGHNESS_END = 0.5F;

/// @brief Meters a screen-space reflection's ray may pass behind a surface and still hit it (plus RENDERER_SSR_THICKNESS_SLOPE of
///        the surface's distance): behind more, it passed behind a thin object.
inline constexpr float RENDERER_SSR_THICKNESS = 0.25F;

/// @brief Share of a surface's distance a screen-space reflection's ray may pass behind it besides RENDERER_SSR_THICKNESS.
inline constexpr float RENDERER_SSR_THICKNESS_SLOPE = 0.05F;

/// @brief Share of the screen near its edges over which screen-space reflections fade out.
inline constexpr float RENDERER_SSR_EDGE_FADE = 0.05F;

/// @brief Meters a screen-space reflection's ray is projected over (it stops at the screen's edges first); a ray-traced reflection's
///        reach too.
inline constexpr float RENDERER_SSR_MAXIMUM_DISTANCE = 1000.0F;

/// @brief Default probe volumes a scene holds at once (render-design.md R10d).
inline constexpr std::uint32_t DEFAULT_MAXIMUM_PROBE_VOLUMES = 4;

/// @brief Default probes of every probe volume together (the atlases hold a block per probe).
inline constexpr std::uint32_t DEFAULT_MAXIMUM_PROBES = 4096;

/// @brief Default rays a probe traces a frame.
inline constexpr std::uint32_t DEFAULT_PROBE_RAYS = 128;

/// @brief Most rays a probe traces a frame (the update keeps a probe's rays in shared memory).
inline constexpr std::uint32_t RENDERER_MAXIMUM_PROBE_RAYS = 256;

/// @brief Default share of a probe's last value kept each frame (its irradiance and distances).
inline constexpr float DEFAULT_PROBE_HYSTERESIS = 0.97F;

/// @brief Texels across a probe's irradiance block in its atlas (its octahedral map and a one-texel border).
inline constexpr std::uint32_t RENDERER_PROBE_IRRADIANCE_TEXELS = 8;

/// @brief Texels across a probe's distance block in its atlas (its octahedral map and a one-texel border).
inline constexpr std::uint32_t RENDERER_PROBE_DISTANCE_TEXELS = 16;

/// @brief Probes' blocks along a row of the probe atlases.
inline constexpr std::uint32_t RENDERER_PROBE_ATLAS_COLUMNS = 64;

/// @brief Exponent of the cosine weighting a ray's distance into a distance texel (sharper than the irradiance's cosine).
inline constexpr float RENDERER_PROBE_DISTANCE_EXPONENT = 50.0F;

/// @brief The share of a probe's rays that may meet back faces before the probe counts as inside geometry and lights nothing
/// (probe classification, as RTXGI's DDGI: a probe beside a wall's back sees around its edges and would leak through them).
inline constexpr float RENDERER_PROBE_BACKFACE_FRACTION = 0.25F;

/// @brief The distance a probe's ray records when it leaves the scene (also the reach of its trace).
inline constexpr float RENDERER_PROBE_MISS = 1.0e27F;

/// @brief Words of a probe volume's record (GpuProbeVolume).
inline constexpr std::uint32_t RENDERER_PROBE_VOLUME_WORDS = 24;

/// @brief GpuProbeVolume::flags: the slot holds a volume.
inline constexpr std::uint32_t GPU_PROBE_VOLUME_LIVE = 1U << 0U;

/// @brief GpuProbeVolume::flags: the volume's first frame (its probes start again: the probes' rays leave it out of last frame's
///        atlases, its update keeps nothing of them).
inline constexpr std::uint32_t GPU_PROBE_VOLUME_FRESH = 1U << 1U;

/// @brief Most bounces of a path the reference path tracer follows (render-design.md R10d).
inline constexpr std::uint32_t RENDERER_PATH_BOUNCES = 8;

/// @brief Bounces after which a path continues by Russian roulette.
inline constexpr std::uint32_t RENDERER_PATH_ROULETTE_BOUNCES = 3;

/// @brief Rays a pixel traces for ray-traced ambient occlusion (cosine-weighted; ray k of the pixel at place p of the 4 × 4 pattern
///        in stratum 16k + p of an 8 × 8 grid, so a 4 × 4 block covers each stratum once).
inline constexpr std::uint32_t RENDERER_TRACED_OCCLUSION_RAYS = 4;

/// @brief Meters a traced ray starts off its surface along the surface's normal (plus RENDERER_RAY_OFFSET_SLOPE of its distance
///        from the camera: the error of a position read back from the depth grows with it).
inline constexpr float RENDERER_RAY_OFFSET = 0.002F;

/// @brief Share of a surface's distance from the camera its traced rays start off it besides RENDERER_RAY_OFFSET.
inline constexpr float RENDERER_RAY_OFFSET_SLOPE = 1.0e-4F;

/// @brief Sine of the elevation above a pixel's tangent plane below which ambient occlusion takes a sample to lie in that plane:
///        such a point occludes nothing of the pixel's hemisphere. A sample read at a neighboring pixel's center lies beside the
///        slice it stands for, which raises the horizon a coplanar neighbor makes; this keeps a flat surface unoccluded.
inline constexpr float RENDERER_TANGENT_PLANE_TOLERANCE = 0.02F;

/// @brief Words of a bounding volume hierarchy's node as the software tracer reads it: its box's smallest corner, its first child or
///        primitive, its largest corner, its primitive count (0: an inner node, whose two children are adjacent).
inline constexpr std::uint32_t RENDERER_BVH_NODE_WORDS = 8;

/// @brief Bins per axis a hierarchy's build sorts its primitives into to find the split of least surface area cost.
inline constexpr std::uint32_t RENDERER_BVH_BINS = 16;

/// @brief Triangles a leaf of a mesh's hierarchy holds at most (unless the depth limit stops the split).
inline constexpr std::uint32_t RENDERER_BVH_LEAF_TRIANGLES = 4;

/// @brief Instances a leaf of the instances' hierarchy holds at most (unless the depth limit stops the split).
inline constexpr std::uint32_t RENDERER_BVH_LEAF_INSTANCES = 2;

/// @brief Depth of a hierarchy's deepest node: a traversal's stack of RENDERER_BVH_STACK entries holds every path.
inline constexpr std::uint32_t RENDERER_BVH_MAXIMUM_DEPTH = 30;

/// @brief Entries of a traversal's stack (a node popped pushes its two children: depth + 1 entries at most).
inline constexpr std::uint32_t RENDERER_BVH_STACK = RENDERER_BVH_MAXIMUM_DEPTH + 2;

/// @brief Factor a box's far slab distance is widened by in the tracers' box tests: 1 + 2γ₃ (Ize 2013, "Robust BVH ray traversal"),
///        so that rounding never loses a hit on a box's face.
inline constexpr float RENDERER_BVH_ROBUST_SCALE = 1.0000004F;

/// @brief Words of the trace scene's header: instances traced, then the words where its nodes, its order and its records start.
inline constexpr std::uint32_t RENDERER_TRACE_HEADER_WORDS = 4;

/// @brief Words of an instance's record in the trace scene: its inverse model rows (12, relative to the frame's origin), its slot, its
///        mesh's first node and first order word in the trace pool, its mesh's first vertex and first index, its mask (bit 0 every ray,
///        bit 1 shadow rays: it casts shadows), the traced mesh's slot (a hit's TraceHit::mesh), 1 reserved.
inline constexpr std::uint32_t RENDERER_TRACE_RECORD_WORDS = 20;

/// @brief Ray masks: rays of every kind, and shadow rays (instances casting no shadow are left out).
inline constexpr std::uint32_t RENDERER_TRACE_MASK_ALL = 1U;
inline constexpr std::uint32_t RENDERER_TRACE_MASK_SHADOW = 2U;

/// @brief Alignment of the hardware tracer's scratch regions: Vulkan's largest permitted minAccelerationStructureScratchOffsetAlignment.
inline constexpr std::uint64_t RENDERER_TRACE_SCRATCH_ALIGNMENT = 256;

/// @brief Scratch bytes the hardware tracer's bottom-level builds take in a frame (a mesh larger than it is built alone): meshes made
///        traceable together are built over several frames, their instances traced once their structures are.
inline constexpr std::uint64_t DEFAULT_TRACE_BUILD_SCRATCH_BYTES = std::uint64_t{32} << 20U;

/// @brief Slope-scaled depth bias of the shadow maps' casters, in the depth's largest slope across a texel (pushed away from the
/// light: a surface lit at a grazing angle compares its own texels' depth across the filter without shadowing itself).
inline constexpr float RENDERER_SHADOW_SLOPE_BIAS = 2.0F;

/// @brief Shadow maps' depth.
inline constexpr Format RENDERER_SHADOW_FORMAT = Format::D32_SFLOAT;

/// @brief GpuView::flags: a shadow cascade (depth only; no shading).
inline constexpr std::uint32_t GPU_VIEW_SHADOW = 16U;

/// @brief GpuShadow::flags: the shadowed light's shadows are drawn (the record is valid).
inline constexpr std::uint32_t GPU_SHADOW_ENABLED = 1U;

/// @brief GpuShadow::flags: contact shadows are marched in each view's depth.
inline constexpr std::uint32_t GPU_SHADOW_CONTACT = 2U;

/// @brief GpuShadow::flags: the shadows are a virtual shadow map (GpuVirtualShadow and its levels follow the cascades' records).
inline constexpr std::uint32_t GPU_SHADOW_VIRTUAL = 4U;

/// @brief Virtual shadow maps: texels across a page (virtual and physical).
inline constexpr std::uint32_t RENDERER_VIRTUAL_PAGE_TEXELS = 128;

/// @brief Virtual shadow maps: pages across a level (16384 virtual texels).
inline constexpr std::uint32_t RENDERER_VIRTUAL_LEVEL_PAGES = 128;

/// @brief Virtual shadow maps: entries of a level's page table (one per page).
inline constexpr std::uint32_t RENDERER_VIRTUAL_LEVEL_ENTRIES = RENDERER_VIRTUAL_LEVEL_PAGES * RENDERER_VIRTUAL_LEVEL_PAGES;

/// @brief Virtual shadow maps: physical pages across the pool (a 4096² depth image).
inline constexpr std::uint32_t RENDERER_VIRTUAL_POOL_PAGES_ACROSS = 32;

/// @brief Virtual shadow maps: physical pages in the pool.
inline constexpr std::uint32_t RENDERER_VIRTUAL_POOL_PAGES = RENDERER_VIRTUAL_POOL_PAGES_ACROSS * RENDERER_VIRTUAL_POOL_PAGES_ACROSS;

/// @brief Virtual shadow maps: the most levels of the clipmap.
inline constexpr std::uint32_t RENDERER_MAXIMUM_VIRTUAL_LEVELS = 12;

/// @brief Virtual shadow maps: the default levels (the coarsest covers 2^7 × the finest's radius around the camera).
inline constexpr std::uint32_t DEFAULT_VIRTUAL_SHADOW_LEVELS = 8;

/// @brief Virtual shadow maps: the default half extent of the finest level, in meters (its texel: 2 × it / 16384).
inline constexpr float DEFAULT_VIRTUAL_SHADOW_RADIUS = 4.0F;

/// @brief Virtual shadow maps: pages across a block of a level's render mask (the culling skips levels whose blocks draw nothing).
inline constexpr std::uint32_t RENDERER_VIRTUAL_BLOCK_PAGES = 8;

/// @brief Virtual shadow maps: blocks across a level's render mask.
inline constexpr std::uint32_t RENDERER_VIRTUAL_LEVEL_BLOCKS = RENDERER_VIRTUAL_LEVEL_PAGES / RENDERER_VIRTUAL_BLOCK_PAGES;

/// @brief Virtual shadow maps: frames a page no view needs keeps its physical page (all of them go when the pool ran short).
inline constexpr std::uint32_t RENDERER_VIRTUAL_RETAIN_FRAMES = 30;

/// @brief Virtual shadow maps: bounding spheres of changed instances a frame invalidates pages under (more: every level is reset).
inline constexpr std::uint32_t RENDERER_VIRTUAL_INVALIDATIONS = 1024;

/// @brief Virtual shadow maps: draws a draw list holds a frame (an instance into a level, over a rectangle of pages).
inline constexpr std::uint32_t RENDERER_VIRTUAL_LIST_DRAWS = 16384;

/// @brief Virtual shadow maps: words of a page table entry: physical page and GPU_VIRTUAL_PAGE_* flags, world page x, world page y,
///        the last frame a view needed it.
inline constexpr std::uint32_t RENDERER_VIRTUAL_PAGE_WORDS = 4;

/// @brief Virtual shadow maps: words of the record (GpuVirtualShadow), followed by RENDERER_MAXIMUM_VIRTUAL_LEVELS level records.
inline constexpr std::uint32_t RENDERER_VIRTUAL_SHADOW_WORDS = 16;

/// @brief Virtual shadow maps: words of a level's record (GpuVirtualShadowLevel).
inline constexpr std::uint32_t RENDERER_VIRTUAL_LEVEL_WORDS = 16;

/// @brief Virtual shadow maps: meters added to the half depth range of each level (4 × its radius): casters nearer the light than
///        the range are clamped onto its near end, so the range need only hold the receivers.
inline constexpr float RENDERER_VIRTUAL_DEPTH_SLACK = 64.0F;

/// @brief A page table entry's first word: the physical page (the low 16 bits) and these flags.
inline constexpr std::uint32_t GPU_VIRTUAL_PAGE_PHYSICAL_MASK = 0xFFFFU;
/// @brief The entry holds a physical page (drawn by the end of the frame that gave it).
inline constexpr std::uint32_t GPU_VIRTUAL_PAGE_MAPPED = 1U << 16;
/// @brief The page is cleared and drawn this frame.
inline constexpr std::uint32_t GPU_VIRTUAL_PAGE_RENDER = 1U << 17;
/// @brief Something that moved over the page: drawn again this frame.
inline constexpr std::uint32_t GPU_VIRTUAL_PAGE_DIRTY = 1U << 18;
/// @brief A view needs the page this frame.
inline constexpr std::uint32_t GPU_VIRTUAL_PAGE_REQUESTED = 1U << 19;

/// @brief GpuVirtualShadow::flags: every level is reset this frame (pages freed, drawn again when needed).
inline constexpr std::uint32_t GPU_VIRTUAL_RESET = 1U;

/// @brief GpuVirtualShadowLevel::flags: the level is reset this frame (its depth range moved).
inline constexpr std::uint32_t GPU_VIRTUAL_LEVEL_RESET = 1U;

/// @brief The virtual shadow maps' state buffer: words of its header (counts, the counters, the clears' indirect draw).
inline constexpr std::uint32_t RENDERER_VIRTUAL_STATE_HEADER_WORDS = 32;
/// @brief State word: physical pages on the free stack.
inline constexpr std::uint32_t RENDERER_VIRTUAL_STATE_FREE = 0;
/// @brief State word: pages taken off the free stack this frame (the allocation's counter).
inline constexpr std::uint32_t RENDERER_VIRTUAL_STATE_TAKEN = 1;
/// @brief State word: allocation requests this frame.
inline constexpr std::uint32_t RENDERER_VIRTUAL_STATE_REQUESTS = 2;
/// @brief State word: pages drawn this frame (the render list's length).
inline constexpr std::uint32_t RENDERER_VIRTUAL_STATE_RENDERS = 3;
/// @brief State word: 1 when the last frame left needed pages without a physical page (unneeded pages are then all freed).
inline constexpr std::uint32_t RENDERER_VIRTUAL_STATE_SHORT = 4;
/// @brief State word: the first counter (VirtualShadowCounter order).
inline constexpr std::uint32_t RENDERER_VIRTUAL_STATE_COUNTERS = 8;
/// @brief State word: the clears' indirect draw (vertex count, instance count, first vertex, first instance).
inline constexpr std::uint32_t RENDERER_VIRTUAL_STATE_CLEAR_DRAW = 20;
/// @brief State word: the draw lists' counts (RENDERER_DRAW_LISTS words).
inline constexpr std::uint32_t RENDERER_VIRTUAL_STATE_LIST_COUNTS = 24;
/// @brief State word: the free stack (RENDERER_VIRTUAL_POOL_PAGES words), then the allocation requests, then the render list (each
///        RENDERER_VIRTUAL_POOL_PAGES words), then the render masks (RENDERER_MAXIMUM_VIRTUAL_LEVELS × blocks² words).
inline constexpr std::uint32_t RENDERER_VIRTUAL_STATE_FREE_STACK = RENDERER_VIRTUAL_STATE_HEADER_WORDS;
/// @brief State word: the allocation requests (entry indices).
inline constexpr std::uint32_t RENDERER_VIRTUAL_STATE_REQUEST_LIST = RENDERER_VIRTUAL_STATE_FREE_STACK + RENDERER_VIRTUAL_POOL_PAGES;
/// @brief State word: the render list (entry indices of the pages drawn this frame).
inline constexpr std::uint32_t RENDERER_VIRTUAL_STATE_RENDER_LIST = RENDERER_VIRTUAL_STATE_REQUEST_LIST + RENDERER_VIRTUAL_POOL_PAGES;
/// @brief State word: the levels' render masks (a word per block: 1 when a page of the block is drawn this frame).
inline constexpr std::uint32_t RENDERER_VIRTUAL_STATE_MASKS = RENDERER_VIRTUAL_STATE_RENDER_LIST + RENDERER_VIRTUAL_POOL_PAGES;
/// @brief Words of the virtual shadow maps' state buffer.
inline constexpr std::uint32_t RENDERER_VIRTUAL_STATE_WORDS =
    RENDERER_VIRTUAL_STATE_MASKS + RENDERER_MAXIMUM_VIRTUAL_LEVELS * RENDERER_VIRTUAL_LEVEL_BLOCKS * RENDERER_VIRTUAL_LEVEL_BLOCKS;
/// @brief Words of a virtual shadow draw's description: instance slot, level, first page x, first page y, pages across.
inline constexpr std::uint32_t RENDERER_VIRTUAL_DRAW_INFO_WORDS = 5;

/// @brief The atmosphere's tables (transmittance, multiple scattering, sky view) and the aerial perspective volume.
inline constexpr Format RENDERER_ATMOSPHERE_TABLE_FORMAT = Format::R16G16B16A16_SFLOAT;

/// @brief Environment cubes (the captured sky, reflection probes, their prefiltered levels).
inline constexpr Format RENDERER_ENVIRONMENT_FORMAT = Format::R16G16B16A16_SFLOAT;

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
        EnumeratorName{renderer::RendererSubsystem::LIGHTS, "LIGHTS"},
        EnumeratorName{renderer::RendererSubsystem::SKY, "SKY"},
        EnumeratorName{renderer::RendererSubsystem::SHADOWS, "SHADOWS"},
        EnumeratorName{renderer::RendererSubsystem::GEOMETRY, "GEOMETRY"},
        EnumeratorName{renderer::RendererSubsystem::TEXTURES, "TEXTURES"},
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
        EnumeratorName{renderer::DebugView::ROUGHNESS, "ROUGHNESS"},
        EnumeratorName{renderer::DebugView::METALLIC, "METALLIC"},
        EnumeratorName{renderer::DebugView::EMISSIVE, "EMISSIVE"},
        EnumeratorName{renderer::DebugView::OCCLUSION, "OCCLUSION"},
        EnumeratorName{renderer::DebugView::SHADING_MODEL, "SHADING_MODEL"},
        EnumeratorName{renderer::DebugView::LIGHT_COUNT, "LIGHT_COUNT"},
        EnumeratorName{renderer::DebugView::AERIAL_PERSPECTIVE, "AERIAL_PERSPECTIVE"},
        EnumeratorName{renderer::DebugView::IRRADIANCE, "IRRADIANCE"},
        EnumeratorName{renderer::DebugView::REFLECTIONS, "REFLECTIONS"},
        EnumeratorName{renderer::DebugView::REFLECTION_PROBES, "REFLECTION_PROBES"},
        EnumeratorName{renderer::DebugView::SHADOW_CASCADES, "SHADOW_CASCADES"},
        EnumeratorName{renderer::DebugView::SHADOW_FACTOR, "SHADOW_FACTOR"},
        EnumeratorName{renderer::DebugView::SHADOW_PAGES, "SHADOW_PAGES"},
        EnumeratorName{renderer::DebugView::GEOMETRY_CLUSTERS, "GEOMETRY_CLUSTERS"},
        EnumeratorName{renderer::DebugView::GEOMETRY_LEVELS, "GEOMETRY_LEVELS"},
        EnumeratorName{renderer::DebugView::AMBIENT_OCCLUSION, "AMBIENT_OCCLUSION"},
        EnumeratorName{renderer::DebugView::SCREEN_SPACE_REFLECTIONS, "SCREEN_SPACE_REFLECTIONS"},
        EnumeratorName{renderer::DebugView::PROBE_VOLUMES, "PROBE_VOLUMES"},
        EnumeratorName{renderer::DebugView::TRANSPARENCY_LAYERS, "TRANSPARENCY_LAYERS"},
        EnumeratorName{renderer::DebugView::MATERIAL_EXTENSIONS, "MATERIAL_EXTENSIONS"},
    };
};

template<>
struct EnumerationTraits<renderer::ShadowMethod>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::ShadowMethod::CASCADES, "CASCADES"},
        EnumeratorName{renderer::ShadowMethod::VIRTUAL, "VIRTUAL"},
    };
};

template<>
struct EnumerationTraits<renderer::TraceMethod>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::TraceMethod::NONE, "NONE"},
        EnumeratorName{renderer::TraceMethod::SOFTWARE, "SOFTWARE"},
        EnumeratorName{renderer::TraceMethod::HARDWARE, "HARDWARE"},
        EnumeratorName{renderer::TraceMethod::AUTOMATIC, "AUTOMATIC"},
    };
};

template<>
struct EnumerationTraits<renderer::AmbientOcclusionMethod>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::AmbientOcclusionMethod::NONE, "NONE"},
        EnumeratorName{renderer::AmbientOcclusionMethod::SCREEN_SPACE, "SCREEN_SPACE"},
        EnumeratorName{renderer::AmbientOcclusionMethod::RAY_TRACED, "RAY_TRACED"},
    };
};

template<>
struct EnumerationTraits<renderer::ReflectionMethod>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::ReflectionMethod::ENVIRONMENT, "ENVIRONMENT"},
        EnumeratorName{renderer::ReflectionMethod::SCREEN_SPACE, "SCREEN_SPACE"},
        EnumeratorName{renderer::ReflectionMethod::RAY_TRACED, "RAY_TRACED"},
    };
};

template<>
struct EnumerationTraits<renderer::AntiAliasingMethod>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::AntiAliasingMethod::NONE, "NONE"},
        EnumeratorName{renderer::AntiAliasingMethod::TEMPORAL, "TEMPORAL"},
    };
};

template<>
struct EnumerationTraits<renderer::Tonemapper>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::Tonemapper::NONE, "NONE"},
        EnumeratorName{renderer::Tonemapper::ACES_FITTED, "ACES_FITTED"},
        EnumeratorName{renderer::Tonemapper::AGX, "AGX"},
        EnumeratorName{renderer::Tonemapper::PBR_NEUTRAL, "PBR_NEUTRAL"},
    };
};

template<>
struct EnumerationTraits<renderer::OutputEncoding>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::OutputEncoding::SRGB, "SRGB"},
        EnumeratorName{renderer::OutputEncoding::HDR10, "HDR10"},
        EnumeratorName{renderer::OutputEncoding::SCRGB, "SCRGB"},
    };
};

template<>
struct EnumerationTraits<renderer::ExposureMode>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::ExposureMode::MANUAL, "MANUAL"},
        EnumeratorName{renderer::ExposureMode::AUTOMATIC, "AUTOMATIC"},
    };
};

template<>
struct EnumerationTraits<renderer::ShadowSource>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::ShadowSource::MAPS, "MAPS"},
        EnumeratorName{renderer::ShadowSource::RAY_TRACED, "RAY_TRACED"},
    };
};

template<>
struct EnumerationTraits<renderer::VirtualShadowCounter>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::VirtualShadowCounter::REQUESTED_PAGES, "REQUESTED_PAGES"},
        EnumeratorName{renderer::VirtualShadowCounter::MAPPED_PAGES, "MAPPED_PAGES"},
        EnumeratorName{renderer::VirtualShadowCounter::RENDERED_PAGES, "RENDERED_PAGES"},
        EnumeratorName{renderer::VirtualShadowCounter::OVERFLOWED_PAGES, "OVERFLOWED_PAGES"},
        EnumeratorName{renderer::VirtualShadowCounter::INVALIDATED_PAGES, "INVALIDATED_PAGES"},
        EnumeratorName{renderer::VirtualShadowCounter::FREED_PAGES, "FREED_PAGES"},
        EnumeratorName{renderer::VirtualShadowCounter::DRAWS, "DRAWS"},
        EnumeratorName{renderer::VirtualShadowCounter::OVERFLOWED_DRAWS, "OVERFLOWED_DRAWS"},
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
        EnumeratorName{renderer::InstanceFlag::CASTS_NO_SHADOW, "CASTS_NO_SHADOW"},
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
        EnumeratorName{renderer::RendererCounter::BACKGROUND_TILES, "BACKGROUND_TILES"},
        EnumeratorName{renderer::RendererCounter::UNLIT_TILES, "UNLIT_TILES"},
        EnumeratorName{renderer::RendererCounter::STANDARD_TILES, "STANDARD_TILES"},
        EnumeratorName{renderer::RendererCounter::EXTENDED_TILES, "EXTENDED_TILES"},
        EnumeratorName{renderer::RendererCounter::CLUSTER_LIGHTS, "CLUSTER_LIGHTS"},
        EnumeratorName{renderer::RendererCounter::CLUSTER_OVERFLOWS, "CLUSTER_OVERFLOWS"},
        EnumeratorName{renderer::RendererCounter::GEOMETRY_CANDIDATES, "GEOMETRY_CANDIDATES"},
        EnumeratorName{renderer::RendererCounter::GEOMETRY_FRUSTUM_CULLED, "GEOMETRY_FRUSTUM_CULLED"},
        EnumeratorName{renderer::RendererCounter::GEOMETRY_BACKFACE_CULLED, "GEOMETRY_BACKFACE_CULLED"},
        EnumeratorName{renderer::RendererCounter::GEOMETRY_OCCLUSION_CULLED, "GEOMETRY_OCCLUSION_CULLED"},
        EnumeratorName{renderer::RendererCounter::GEOMETRY_FIRST_PHASE, "GEOMETRY_FIRST_PHASE"},
        EnumeratorName{renderer::RendererCounter::GEOMETRY_SECOND_PHASE, "GEOMETRY_SECOND_PHASE"},
        EnumeratorName{renderer::RendererCounter::GEOMETRY_TRIANGLES, "GEOMETRY_TRIANGLES"},
        EnumeratorName{renderer::RendererCounter::GEOMETRY_SOFTWARE, "GEOMETRY_SOFTWARE"},
        EnumeratorName{renderer::RendererCounter::TRANSPARENT_DRAWS, "TRANSPARENT_DRAWS"},
    };
};

template<>
struct EnumerationTraits<renderer::ShadingModel>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::ShadingModel::BACKGROUND, "BACKGROUND"},
        EnumeratorName{renderer::ShadingModel::UNLIT, "UNLIT"},
        EnumeratorName{renderer::ShadingModel::STANDARD, "STANDARD"},
        EnumeratorName{renderer::ShadingModel::EXTENDED, "EXTENDED"},
    };
};

template<>
struct EnumerationTraits<renderer::AlphaMode>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::AlphaMode::SOLID, "SOLID"},
        EnumeratorName{renderer::AlphaMode::MASK, "MASK"},
        EnumeratorName{renderer::AlphaMode::BLEND, "BLEND"},
    };
};

template<>
struct EnumerationTraits<renderer::TextureCoordinates>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::TextureCoordinates::MESH, "MESH"},
        EnumeratorName{renderer::TextureCoordinates::WORLD_XZ, "WORLD_XZ"},
    };
};

template<>
struct EnumerationTraits<renderer::TextureSlot>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::TextureSlot::BASE_COLOR, "BASE_COLOR"},
        EnumeratorName{renderer::TextureSlot::METALLIC_ROUGHNESS, "METALLIC_ROUGHNESS"},
        EnumeratorName{renderer::TextureSlot::NORMAL, "NORMAL"},
        EnumeratorName{renderer::TextureSlot::OCCLUSION, "OCCLUSION"},
        EnumeratorName{renderer::TextureSlot::EMISSIVE, "EMISSIVE"},
    };
};

template<>
struct EnumerationTraits<renderer::ExtensionTextureSlot>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::ExtensionTextureSlot::SPECULAR, "SPECULAR"},
        EnumeratorName{renderer::ExtensionTextureSlot::SPECULAR_COLOR, "SPECULAR_COLOR"},
        EnumeratorName{renderer::ExtensionTextureSlot::CLEARCOAT, "CLEARCOAT"},
        EnumeratorName{renderer::ExtensionTextureSlot::CLEARCOAT_ROUGHNESS, "CLEARCOAT_ROUGHNESS"},
        EnumeratorName{renderer::ExtensionTextureSlot::CLEARCOAT_NORMAL, "CLEARCOAT_NORMAL"},
        EnumeratorName{renderer::ExtensionTextureSlot::SHEEN_COLOR, "SHEEN_COLOR"},
        EnumeratorName{renderer::ExtensionTextureSlot::SHEEN_ROUGHNESS, "SHEEN_ROUGHNESS"},
        EnumeratorName{renderer::ExtensionTextureSlot::TRANSMISSION, "TRANSMISSION"},
        EnumeratorName{renderer::ExtensionTextureSlot::THICKNESS, "THICKNESS"},
        EnumeratorName{renderer::ExtensionTextureSlot::ANISOTROPY, "ANISOTROPY"},
        EnumeratorName{renderer::ExtensionTextureSlot::IRIDESCENCE, "IRIDESCENCE"},
        EnumeratorName{renderer::ExtensionTextureSlot::IRIDESCENCE_THICKNESS, "IRIDESCENCE_THICKNESS"},
    };
};

template<>
struct EnumerationTraits<renderer::MaterialExtension>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::MaterialExtension::SPECULAR, "SPECULAR"},
        EnumeratorName{renderer::MaterialExtension::CLEARCOAT, "CLEARCOAT"},
        EnumeratorName{renderer::MaterialExtension::SHEEN, "SHEEN"},
        EnumeratorName{renderer::MaterialExtension::ANISOTROPY, "ANISOTROPY"},
        EnumeratorName{renderer::MaterialExtension::IRIDESCENCE, "IRIDESCENCE"},
        EnumeratorName{renderer::MaterialExtension::TRANSMISSION, "TRANSMISSION"},
        EnumeratorName{renderer::MaterialExtension::VOLUME, "VOLUME"},
        EnumeratorName{renderer::MaterialExtension::DISPERSION, "DISPERSION"},
    };
};

template<>
struct EnumerationTraits<renderer::GeometryTarget>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::GeometryTarget::VERTICES, "VERTICES"},
        EnumeratorName{renderer::GeometryTarget::INDICES, "INDICES"},
        EnumeratorName{renderer::GeometryTarget::IES_TABLES, "IES_TABLES"},
        EnumeratorName{renderer::GeometryTarget::TRACE_HIERARCHIES, "TRACE_HIERARCHIES"},
        EnumeratorName{renderer::GeometryTarget::GRADING_LUTS, "GRADING_LUTS"},
    };
};

template<>
struct EnumerationTraits<renderer::LightKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{renderer::LightKind::DIRECTIONAL, "DIRECTIONAL"},
        EnumeratorName{renderer::LightKind::POINT, "POINT"},
        EnumeratorName{renderer::LightKind::SPOT, "SPOT"},
        EnumeratorName{renderer::LightKind::TUBE, "TUBE"},
        EnumeratorName{renderer::LightKind::RECTANGLE, "RECTANGLE"},
        EnumeratorName{renderer::LightKind::DISK, "DISK"},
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
static_assert(verify<renderer::ShadingModel>(), "EnumerationTraits<ShadingModel>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::AlphaMode>(), "EnumerationTraits<AlphaMode>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::TextureCoordinates>(), "EnumerationTraits<TextureCoordinates>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::TextureSlot>(), "EnumerationTraits<TextureSlot>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::ExtensionTextureSlot>(), "EnumerationTraits<ExtensionTextureSlot>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::MaterialExtension>(), "EnumerationTraits<MaterialExtension>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::GeometryTarget>(), "EnumerationTraits<GeometryTarget>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::LightKind>(), "EnumerationTraits<LightKind>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::TraceMethod>(), "EnumerationTraits<TraceMethod>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::AmbientOcclusionMethod>(), "EnumerationTraits<AmbientOcclusionMethod>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::ReflectionMethod>(), "EnumerationTraits<ReflectionMethod>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::AntiAliasingMethod>(), "EnumerationTraits<AntiAliasingMethod>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::ShadowSource>(), "EnumerationTraits<ShadowSource>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::Tonemapper>(), "EnumerationTraits<Tonemapper>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::OutputEncoding>(), "EnumerationTraits<OutputEncoding>::NAMES is out of sync with the enumeration");
static_assert(verify<renderer::ExposureMode>(), "EnumerationTraits<ExposureMode>::NAMES is out of sync with the enumeration");

} // namespace gfx::enumeration_verification
