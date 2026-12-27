/// @file scene.cppm
/// @brief What the renderer draws: meshes (geometry in the renderer's pool), materials and instances. A Scene is CPU state only;
///        the Renderer uploads what changed each frame (records through a scatter pass, geometry through copies) within the
///        budgets of its description.
///
/// @code
/// Scene& scene = renderer.scene();
/// const MeshHandle cube = scene.add_mesh({.vertices = vertices, .indices = indices, .debug_name = "cube"});
/// const MaterialHandle red = scene.add_material({.base_color = {.x = 0.8F, .y = 0.1F, .z = 0.1F, .w = 1.0F}});
/// const InstanceHandle box = scene.add_instance({.mesh = cube, .material = red, .transform = {.translation = {.x = 3.0}}});
/// scene.set_transform(box, {.translation = {.x = 3.5}}); // drawn there from the next frame, with last frame's place kept
/// @endcode
///
/// The sky and reflection probes (SkyDescription, ReflectionProbeDescription) are scene state too: the renderer captures probes and
/// renders the sky from them.
///
/// Steady frames allocate nothing: every list is reserved to its capacity when the scene is made. Adding a mesh copies its
/// vertices until they are uploaded. A Scene is not thread-safe: change it from one thread, between frames.
export module gfx.renderer:scene;

import std;
import gfx.core.math;
import gfx.core.types;
import gfx.renderer.enums;
import gfx.interface;
import gfx.renderer.handles;
export import gfx.renderer.records;
import :ies;
export import :tracing;
export import :atmosphere;

export namespace gfx::renderer
{

/// @brief A vertex as applications give it.
struct MeshVertex
{
    Vector3 position{};          ///< Position in the mesh's space.
    Vector3 normal{.y = 1.0F};   ///< Unit normal.
    Vector2 uv{};                ///< Texture coordinates.
    Vector4 tangent{};           ///< Unit tangent along +u (xyz) and the bitangent's sign (w, ±1: bitangent = w × cross(normal, tangent),
                                 ///< along +v); all zero on every vertex: generated from the positions and texture coordinates.
};

/// @brief Describes a mesh: triangles indexing vertices.
struct MeshDescription
{
    std::span<const MeshVertex> vertices{};    ///< The vertices (copied until uploaded).
    std::span<const std::uint32_t> indices{};  ///< Three per triangle, counter-clockwise seen from the front, each below the vertex count.
    std::string_view debug_name = "mesh";      ///< Named in errors.
};

/// @brief A texture coordinates' transform (KHR_texture_transform): scaled, rotated counter-clockwise (as seen with v down), then
///        offset — uv' = offset + rotation(rotation) × (scale × uv).
struct TextureTransform
{
    Vector2 offset{};                         ///< Added last.
    float rotation = 0.0F;                    ///< Radians.
    Vector2 scale{.x = 1.0F, .y = 1.0F};      ///< Applied first.
};

/// @brief A layer of a virtual texture streamed by the renderer's VirtualTextureSource (gfx::renderer_assets' TexturePageSource
///        gives it): its index in the source's page table and the layer.
struct VirtualTextureReference
{
    std::uint32_t texture = NO_VIRTUAL_TEXTURE; ///< Its index, or with `udim` the UDIM set's index in the source's set table (below
                                                ///< RENDERER_MAXIMUM_VIRTUAL_TEXTURES; NO_VIRTUAL_TEXTURE: none).
    std::uint32_t layer = 0;                    ///< The layer (below RENDERER_VIRTUAL_TEXTURE_LAYERS).
    bool udim = false;                          ///< `texture` names a UDIM set (RENDERER_TEXTURE_UDIM).
    bool runtime = false;                       ///< `texture` names a runtime virtual texture of the renderer (RENDERER_TEXTURE_RUNTIME;
                                                ///< Renderer::runtime_material_texture() fills the reference).
    bool repeating = false;                     ///< The texture repeats: its world-mapped offset is reduced to one turn when made
                                                ///< relative to the frame's origin (the coordinates stay exact anywhere).
};

/// @brief A material's texture: an image and a sampler by their bindless indices (the application owns both), or a virtual texture
///        and the sampler its pools are read with (linear, clamped, no mip levels), and the transform of the texture coordinates. Base
///        color and emissive images must have an sRGB format (the sampler decodes them), the others a linear one.
struct MaterialTexture
{
    SampledImageIndex image{};        ///< The image's view (invalid: no texture).
    SamplerIndex sampler{};           ///< The sampler.
    TextureTransform transform{};     ///< The texture coordinates' transform.
    VirtualTextureReference virtual_texture{}; ///< A virtual texture instead of the image (sampled through the frame's page table).
    TextureCoordinates coordinates = TextureCoordinates::MESH; ///< The coordinates it is read at (WORLD_XZ: not on a MASK material's base
                                                               ///< color, which the visibility pass tests with the mesh's coordinates).
};

/// @brief KHR_materials_clearcoat: a clear dielectric layer (F0 RENDERER_CLEARCOAT_F0) over the material (render-design.md R12b).
struct ClearcoatDescription
{
    float factor = 0.0F;       ///< How much coat, in [0, 1] (0: none); ExtensionTextureSlot::CLEARCOAT's red multiplies it.
    float roughness = 0.0F;    ///< Its perceptual roughness in [0, 1]; CLEARCOAT_ROUGHNESS's green multiplies it.
    float normal_scale = 1.0F; ///< Scales CLEARCOAT_NORMAL's X and Y (without that map the coat follows the geometric normal).
};

/// @brief KHR_materials_sheen: a velvet-like retroreflective layer (Charlie's distribution) over the material.
struct SheenDescription
{
    Vector3 color{};        ///< Its linear color, each channel in [0, 1] (black: none); SHEEN_COLOR's color multiplies it.
    float roughness = 0.0F; ///< Its perceptual roughness in [0, 1]; SHEEN_ROUGHNESS's alpha multiplies it.
};

/// @brief KHR_materials_anisotropy: the specular lobe stretched along a direction of the tangent plane.
struct AnisotropyDescription
{
    float strength = 0.0F; ///< In [0, 1] (0: isotropic); ANISOTROPY's blue multiplies it.
    float rotation = 0.0F; ///< Radians counter-clockwise from the tangent (ANISOTROPY's red and green give the direction; else the tangent).
};

/// @brief KHR_materials_iridescence: a thin film over the base whose interference colors its reflections.
struct IridescenceDescription
{
    float factor = 0.0F;                                          ///< In [0, 1] (0: none); IRIDESCENCE's red multiplies it.
    float ior = DEFAULT_IRIDESCENCE_IOR;                          ///< The film's index of refraction, at least 1.
    float thickness_minimum = DEFAULT_IRIDESCENCE_THICKNESS_MINIMUM; ///< Its thickness (nm) where IRIDESCENCE_THICKNESS's green is 0.
    float thickness_maximum = DEFAULT_IRIDESCENCE_THICKNESS_MAXIMUM; ///< Where it is 1, or the thickness without that texture.
};

/// @brief KHR_materials_volume: the medium under a transmissive surface (render-design.md R12b2).
struct VolumeDescription
{
    float thickness = 0.0F;            ///< In the instance's units (0: thin-walled, light leaves where it entered); THICKNESS's green multiplies it.
    float attenuation_distance = 0.0F; ///< The distance after which light keeps attenuation_color (0: no attenuation).
    Vector3 attenuation_color{.x = 1.0F, .y = 1.0F, .z = 1.0F}; ///< Linear, each channel in [0, 1].
};

/// @brief Describes a material (glTF's metallic-roughness model with KHR_materials_ior, _specular, _emissive_strength, _unlit,
///        _clearcoat, _sheen, _anisotropy, _iridescence and KHR_texture_transform; render-design.md R12b). A STANDARD material using
///        a clearcoat, a sheen, anisotropy or iridescence is shaded by the EXTENDED model; UNLIT materials ignore those.
struct MaterialDescription
{
    ShadingModel shading_model = ShadingModel::STANDARD;            ///< STANDARD or UNLIT.
    Vector4 base_color{.x = 1.0F, .y = 1.0F, .z = 1.0F, .w = 1.0F}; ///< Linear base color and opacity.
    Vector3 emissive{};                                              ///< Emitted radiance factor (linear).
    float emissive_strength = 1.0F;                                  ///< Multiplies emissive (KHR_materials_emissive_strength).
    float metallic = 0.0F;                                           ///< Metalness in [0, 1].
    float roughness = 0.5F;                                          ///< Perceptual roughness in [0, 1].
    float normal_scale = 1.0F;                                       ///< Scales the normal map's X and Y.
    float occlusion_strength = 1.0F;                                 ///< Blends the occlusion map in, in [0, 1].
    AlphaMode alpha_mode = AlphaMode::SOLID;                         ///< SOLID, MASK or BLEND (transparent: ordinary meshes only).
    float alpha_cutoff = 0.5F;                                       ///< MASK's threshold.
    bool double_sided = false;                                       ///< Drawn from both sides (back faces lit with the normal flipped).
    float ior = 1.5F;                                                ///< Index of refraction, at least 1 (KHR_materials_ior).
    float specular_factor = 1.0F;                                    ///< KHR_materials_specular's factor, in [0, 1].
    Vector3 specular_color{.x = 1.0F, .y = 1.0F, .z = 1.0F};         ///< KHR_materials_specular's color.
    std::array<MaterialTexture, MATERIAL_TEXTURE_SLOTS> textures{};  ///< By TextureSlot.
    ClearcoatDescription clearcoat{};                                ///< KHR_materials_clearcoat.
    SheenDescription sheen{};                                        ///< KHR_materials_sheen.
    AnisotropyDescription anisotropy{};                              ///< KHR_materials_anisotropy.
    IridescenceDescription iridescence{};                            ///< KHR_materials_iridescence.
    float transmission = 0.0F;                                       ///< KHR_materials_transmission's factor in [0, 1] (0: none);
                                                                     ///< TRANSMISSION's red multiplies it. Transmissive materials are
                                                                     ///< drawn by the views' transparency layers (render-design.md R12b2).
    VolumeDescription volume{};                                      ///< KHR_materials_volume (transmissive materials only).
    float dispersion = 0.0F;                                         ///< KHR_materials_dispersion: 20 / the Abbe number, at least 0.
    std::array<MaterialTexture, MATERIAL_EXTENSION_TEXTURE_SLOTS> extension_textures{}; ///< By ExtensionTextureSlot (read at the mesh's
                                                                     ///< coordinates; TRANSMISSION and THICKNESS arrive with R12b2).
};

/// @brief A directional light's shadows (render-design.md R7), drawn by one of two methods:
///
/// - ShadowMethod::CASCADES: cascaded shadow maps covering the first view's frustum up to @p distance — each cascade a sphere around
///   a slice of it, seen along the light, its texels fixed in the world so that edges do not crawl when the camera moves —, drawn
///   again every frame.
/// - ShadowMethod::VIRTUAL: a virtual shadow map — @p virtual_levels clipmap levels around the first view's camera, level l a window
///   of 16384² virtual texels across 2^l × @p virtual_radius meters each way, in pages of 128² texels. Each view asks for the pages
///   its pixels read (the level whose texels match the pixel's footprint); a page is drawn once into a physical page of a shared pool
///   and kept while nothing moves over it: an instance that moves, appears or goes draws again only the pages under its old and
///   new places.
///
/// Either way the map is filtered over @p filter_radius texels, and contact shadows are marched in each view's depth toward the
/// light (the small gaps a shadow map's bias leaves under objects). One directional light of a scene casts shadows at a time.
struct LightShadow
{
    bool enabled = false;                                 ///< Whether the light casts shadows (directional lights only).
    ShadowMethod method = ShadowMethod::CASCADES;         ///< Cascaded or virtual shadow maps.
    std::uint32_t cascades = DEFAULT_SHADOW_CASCADES;     ///< Cascades (1 to RENDERER_MAXIMUM_CASCADES).
    std::uint32_t resolution = DEFAULT_SHADOW_RESOLUTION; ///< Texels across each cascade (64 to 8192).
    float distance = DEFAULT_SHADOW_DISTANCE;             ///< Meters of view depth the cascades cover (beyond: lit).
    float split_blend = DEFAULT_SHADOW_SPLIT_BLEND;       ///< Where the cascades split: 0 uniformly in depth, 1 logarithmically.
    float depth_bias = 1.0F;                              ///< Receivers moved toward the light by this many texels of their cascade.
    float normal_bias = 1.5F;                             ///< Receivers moved along their normal by this many texels (grazing light).
    float filter_radius = 1.5F;                           ///< Radius of the filter softening edges (texels; 0: one bilinear comparison).
    float cascade_blend = 0.1F;                           ///< Share of a cascade's radius over which it fades into the next (0 to 0.5).
    bool contact_shadows = true;                          ///< Also march each pixel's ray toward the light through the view's depth.
    float contact_length = 0.25F;                         ///< Length of that ray (meters).
    std::uint32_t virtual_levels = DEFAULT_VIRTUAL_SHADOW_LEVELS; ///< Virtual shadow maps: levels (1 to RENDERER_MAXIMUM_VIRTUAL_LEVELS).
    float virtual_radius = DEFAULT_VIRTUAL_SHADOW_RADIUS; ///< Virtual shadow maps: half extent of the finest level (0.25 to 4096 m).

    /// @brief Equal members.
    [[nodiscard]] constexpr auto operator==(const LightShadow&) const noexcept -> bool = default;
};

/// @brief Describes a light in physical units (render-design.md A26).
struct LightDescription
{
    LightKind kind = LightKind::POINT;               ///< What it is.
    WorldPoint position{};                           ///< Its center (directional lights: unused).
    Vector3 direction{.y = -1.0F};                   ///< The direction its light travels: the spot's axis, area lights' facing side,
                                                     ///< the photometric profile's nadir, the sun's rays (normalized by the scene).
    Vector3 axis{.x = 1.0F};                         ///< Tube length, rectangle width, the profile's horizontal 0° (made perpendicular
                                                     ///< to the direction for rectangles, disks and profiles).
    Vector3 color{.x = 1.0F, .y = 1.0F, .z = 1.0F};  ///< Linear color (multiplies the intensity).
    float intensity = 1.0F;                          ///< Lux (directional), candela (point, spot: lumens / 4π), nits (area lights).
    float range = 0.0F;                              ///< Distance at which its light reaches 0 (0: where its peak falls to RENDERER_LIGHT_CUTOFF lux).
    float radius = 0.0F;                             ///< Sphere radius (point, spot), tube or disk radius; directional: angular radius (radians).
    float inner_cone_angle = 0.0F;                   ///< Spot: half-angle of full intensity (radians).
    float outer_cone_angle = 0.785398F;              ///< Spot: half-angle where its light ends (radians, above the inner one, at most π/2).
    float length = 0.0F;                             ///< Tube length.
    float width = 0.0F;                              ///< Rectangle width (along the axis).
    float height = 0.0F;                             ///< Rectangle height.
    IesProfileHandle ies_profile{};                  ///< Point and spot lights: the profile shaping its intensity (its peak = intensity).
    LightShadow shadow{};                            ///< Directional lights: its shadows.
};

/// @brief Describes an instance: a mesh drawn with a material.
struct InstanceDescription
{
    MeshHandle mesh{};              ///< What is drawn.
    MaterialHandle material{};      ///< How it looks.
    InstanceTransform transform{};  ///< Where.
    InstanceFlag flags = InstanceFlag::NONE; ///< Properties.
};

/// @brief Capacities of a scene.
struct SceneDescription
{
    std::uint32_t maximum_instances = DEFAULT_MAXIMUM_INSTANCES; ///< Instances at once.
    std::uint32_t maximum_meshes = DEFAULT_MAXIMUM_MESHES;       ///< Meshes at once.
    std::uint32_t maximum_materials = DEFAULT_MAXIMUM_MATERIALS; ///< Materials at once.
    std::uint32_t maximum_lights = DEFAULT_MAXIMUM_LIGHTS;       ///< Lights at once.
    std::uint32_t maximum_ies_profiles = DEFAULT_MAXIMUM_IES_PROFILES; ///< Photometric profiles at once.
    std::uint32_t maximum_reflection_probes = DEFAULT_MAXIMUM_REFLECTION_PROBES; ///< Reflection probes at once.
    std::uint32_t maximum_probe_volumes = DEFAULT_MAXIMUM_PROBE_VOLUMES; ///< Probe volumes at once.
    std::uint32_t maximum_probes = DEFAULT_MAXIMUM_PROBES;       ///< Probes of every probe volume together.
    std::uint32_t maximum_vertices = DEFAULT_MAXIMUM_VERTICES;   ///< Vertices of every mesh together.
    std::uint32_t maximum_indices = DEFAULT_MAXIMUM_INDICES;     ///< Indices of every mesh together.
    bool trace_hierarchies = false;                              ///< Each mesh gets a bounding volume hierarchy for the software tracer
                                                                 ///< (render-design.md R10b; the Renderer sets it when it traces rays).
    std::uint32_t maximum_trace_words = DEFAULT_MAXIMUM_TRACE_WORDS; ///< Words of every mesh's hierarchy together (with trace_hierarchies).
    std::uint32_t maximum_grading_luts = DEFAULT_MAXIMUM_GRADING_LUTS; ///< Grading LUTs at once.
    std::uint32_t grading_lut_size = DEFAULT_GRADING_LUT_SIZE;   ///< Texels along each side of every grading LUT (2 to
                                                                 ///< MAXIMUM_GRADING_LUT_SIZE).
};

/// @brief The bounds of a mesh, in its space.
struct MeshBounds
{
    Vector3 box_minimum{}; ///< Smallest corner of the bounding box.
    Vector3 box_maximum{}; ///< Largest corner.
    Vector3 center{};      ///< Center of the bounding sphere (the box's center).
    float radius = 0.0F;   ///< Radius of the bounding sphere.
};

/// @brief Describes a mesh of virtualized geometry (render-design.md R8): a mesh of a geometry whose clusters a
///        VirtualGeometrySource selects each frame (gfx::renderer_assets: a GeometryPageProvider's geometry), with its bounds. Its
///        instances are drawn cluster by cluster, from the source's buffers; the scene holds none of its triangles.
struct VirtualizedMeshDescription
{
    std::uint32_t geometry = 0;  ///< The geometry's index in its source (gfx::renderer_assets: its page-table index).
    std::uint32_t mesh = 0;      ///< The mesh in the geometry (below 2^24).
    MeshBounds bounds{};         ///< Its bounds in its space (instance culling, shadows' invalidation).
    MeshHandle proxy{};          ///< An ordinary mesh standing in for it where clusters are not drawn (ray tracing, R10; null: none;
                                 ///< gfx::renderer_assets' GeometryPageSource::proxy_mesh() makes one from the geometry's root pages).
    std::string_view debug_name{}; ///< Name in errors.
};

/// @brief What a scene holds.
struct SceneStatistics
{
    std::uint32_t meshes = 0;           ///< Live meshes.
    std::uint32_t virtualized_meshes = 0; ///< Live meshes of virtualized geometry (among the meshes).
    std::uint32_t meshes_pending = 0;   ///< Meshes whose geometry is not uploaded whole yet.
    std::uint32_t materials = 0;        ///< Live materials.
    std::uint32_t instances = 0;        ///< Live instances.
    std::uint32_t instance_slots = 0;   ///< Instance slots in use (the high-water mark the culling covers).
    std::uint32_t lights = 0;           ///< Live lights.
    std::uint32_t light_slots = 0;      ///< Light slots in use (the high-water mark the light culling covers).
    std::uint32_t ies_profiles = 0;     ///< Live photometric profiles.
    std::uint32_t reflection_probes = 0; ///< Live reflection probes.
    std::uint32_t reflection_probes_captured = 0; ///< Live reflection probes holding a capture.
    std::uint32_t probe_volumes = 0;     ///< Live probe volumes.
    std::uint32_t probes = 0;            ///< Their probes.
    std::uint32_t vertices = 0;         ///< Vertices of the live meshes.
    std::uint32_t indices = 0;          ///< Indices of the live meshes.
    std::uint32_t dirty_records = 0;    ///< Records waiting to be uploaded.
    std::uint32_t trace_words = 0;      ///< Words of the live meshes' hierarchies (SceneDescription::trace_hierarchies).
    std::uint32_t grading_luts = 0;     ///< Live grading LUTs.
};

/// @brief A copy of a frame's geometry upload: elements of the vertex or index pool, or profile tables, from the staging buffer.
struct GeometryCopy
{
    GeometryTarget target = GeometryTarget::VERTICES; ///< Where it goes.
    std::uint64_t staging_offset = 0;   ///< First byte in the staging buffer.
    std::uint64_t destination_offset = 0; ///< First byte in the destination buffer.
    std::uint64_t size = 0;             ///< Bytes.
};

/// @brief An instance's bounding sphere before or after a change of what casts shadows (it moved, appeared, went, changed its
///        material or flags).
struct CasterChange
{
    WorldPoint center{}; ///< The sphere's center.
    float radius = 0.0F; ///< Its radius.
};

/// @brief The shadow casters the last record upload changed: the bounding spheres of each changed instance before and after its
///        change (shadow maps kept across frames draw again what lies under them), or @p everything.
struct CasterChanges
{
    std::span<const CasterChange> spheres{}; ///< Before and after, for each instance that changed (none twice for one change).
    bool everything = false; ///< A mesh's or material's record was uploaded (what draws changed), or more changed than the list holds.
};

/// @brief Where a frame's record upload put each kind of record: tables of (slot, record words) entries.
struct RecordUploads
{
    std::uint32_t mesh_word = 0;        ///< First word of the mesh table.
    std::uint32_t mesh_count = 0;       ///< Mesh entries.
    std::uint32_t material_word = 0;    ///< First word of the material table.
    std::uint32_t material_count = 0;   ///< Material entries.
    std::uint32_t instance_word = 0;    ///< First word of the instance table.
    std::uint32_t instance_count = 0;   ///< Instance entries.
    std::uint32_t light_word = 0;       ///< First word of the light table.
    std::uint32_t light_count = 0;      ///< Light entries.
    std::uint64_t bytes = 0;            ///< Bytes written.
};

/// @brief The scene's sky (render-design.md R6): what lights surfaces from every direction and what is seen where nothing is drawn.
///
/// A physical sky is an atmosphere scattering the sun's light (gfx.renderer:atmosphere): the background shows it and the sun's
/// disk, the air between the camera and surfaces adds its light and dims theirs (aerial perspective), and the sun's light reaching
/// a surface is dimmed by the air above it — so the sun's light gives its color × illuminance **above** the atmosphere (about
/// 120 000 lux of white for Earth's sun; the ground then receives about 100 000 at noon, warmer and dimmer at sunrise). Without a
/// physical sky the environment is a constant radiance. Either way surfaces are lit by the environment captured around the
/// first view (a cube prefiltered for each roughness and an irradiance in spherical harmonics), within the reflection probes'
/// boxes by their captures. Without a sky (the default) views keep their ambient and background (ViewDescription).
struct SkyDescription
{
    bool enabled = false;                       ///< Whether the scene has a sky.
    bool physical = true;                       ///< The atmosphere scatters the sun's light (else the environment is constant_environment).
    AtmosphereDescription atmosphere{};         ///< The atmosphere of a physical sky.
    LightHandle sun{};                          ///< The directional light that is the sun (its direction and its color × illuminance
                                                ///< above the atmosphere, in lux; its angular radius the disk's); empty: no sun.
    bool sun_disk = true;                       ///< The background shows the sun's disk (physical skies).
    bool aerial_perspective = true;             ///< The air between the camera and surfaces scatters and absorbs (physical skies).
    Vector3 constant_environment{.x = 1.0F, .y = 1.0F, .z = 1.0F}; ///< The environment's radiance without a physical sky (linear).
    float environment_intensity = 1.0F;         ///< Scales the environment's lighting of surfaces (not the background).
};

/// @brief Describes a reflection probe: the surroundings captured at a point (by the renderer, from six views, once and again
///        when asked) light the reflections of surfaces inside its influence box, projected on its parallax box (the room's
///        walls: a reflection then lines up with what it reflects). Boxes are relative to the position.
struct ReflectionProbeDescription
{
    WorldPoint position{};                                               ///< Where it captures its surroundings.
    Vector3 influence_minimum{.x = -5.0F, .y = -5.0F, .z = -5.0F};       ///< The box it lights: smallest corner.
    Vector3 influence_maximum{.x = 5.0F, .y = 5.0F, .z = 5.0F};          ///< The box it lights: largest corner.
    Vector3 parallax_minimum{.x = -5.0F, .y = -5.0F, .z = -5.0F};        ///< The box reflected rays are projected on: smallest corner.
    Vector3 parallax_maximum{.x = 5.0F, .y = 5.0F, .z = 5.0F};           ///< The box reflected rays are projected on: largest corner.
    float blend_distance = 1.0F;                                         ///< Its weight rises from 0 at its influence box's faces to 1 this far inside.
    float intensity = 1.0F;                                              ///< Scales its radiance.
};

/// @brief Describes a probe volume (render-design.md R10d; DDGI, Majercik et al. 2019): a grid of probes, each tracing rays every
///        frame (with a tracer) into an octahedral map of the irradiance it receives and of the distances it sees; surfaces inside
///        the grid take their diffuse light from the eight probes around them (light bounces once more every frame). Lights the
///        diffuse term only (the specular term keeps the reflections').
struct ProbeVolumeDescription
{
    WorldPoint origin{};                                  ///< The first probe (the grid's smallest corner).
    Vector3 spacing{.x = 1.0F, .y = 1.0F, .z = 1.0F};     ///< Meters between neighboring probes along each axis.
    std::array<std::uint32_t, 3> counts{8, 4, 8};         ///< Probes along each axis (2 or more each).
    float hysteresis = DEFAULT_PROBE_HYSTERESIS;          ///< Share of a probe's last value kept each frame ([0, 1)).
    float normal_bias = 0.1F;                             ///< Meters a surface's lookup moves along its normal (keeps light from
                                                          ///< leaking through the surface it sits on).
    float view_bias = 0.1F;                               ///< Meters a surface's lookup moves toward the camera.
    float intensity = 1.0F;                               ///< Scales the irradiance it gives.
    Vector3 environment{};                                ///< Radiance its rays see leaving the scene when the scene has no sky.
};

/// @brief Meshes, materials, instances, lights and photometric profiles (see the module's documentation).
class Scene : private HandleIssuer
{
public:
    /// @param description Its capacities (zero capacities are refused).
    explicit Scene(const SceneDescription& description = {});
    ~Scene();

    Scene(const Scene&) = delete;
    auto operator=(const Scene&) -> Scene& = delete;
    Scene(Scene&&) noexcept;
    auto operator=(Scene&&) noexcept -> Scene&;

    /// @brief Adds a mesh; its geometry is uploaded over the next frames, and instances of it are drawn once it is whole.
    /// @throws InvalidUsageError for an empty mesh, an index count not a multiple of 3, an index past the vertices, a position
    ///         that is not finite, or a full pool (meshes, vertices or indices).
    auto add_mesh(const MeshDescription& description) -> MeshHandle;

    /// @brief Adds a mesh of virtualized geometry (drawn from the clusters a VirtualGeometrySource selects; the renderer draws none
    ///        without one). Removed by remove_mesh().
    /// @throws InvalidUsageError for bounds that are not finite or are inverted, a mesh index of 2^24 or more, or a full scene.
    auto add_virtualized_mesh(const VirtualizedMeshDescription& description) -> MeshHandle;

    /// @brief Removes a mesh. @throws InvalidUsageError while instances draw it or it is a virtualized mesh's proxy;
    ///        InvalidHandleError for a removed mesh.
    void remove_mesh(MeshHandle mesh);

    /// @brief The mesh standing for @p mesh where clusters are not drawn (ray tracing): @p mesh itself when ordinary, its proxy when
    ///        virtualized (null without one).
    [[nodiscard]] auto ray_tracing_mesh(MeshHandle mesh) const -> MeshHandle;

    /// @brief The bounds of @p mesh.
    [[nodiscard]] auto mesh_bounds(MeshHandle mesh) const -> MeshBounds;

    /// @brief Whether @p mesh's geometry is uploaded whole (its instances are drawn).
    [[nodiscard]] auto mesh_resident(MeshHandle mesh) const -> bool;

    /// @brief Adds a material. @throws InvalidUsageError when the material table is full or a value is out of range.
    auto add_material(const MaterialDescription& description) -> MaterialHandle;

    /// @brief Changes a material (drawn so from the next frame).
    void update_material(MaterialHandle material,
                         const MaterialDescription& description);

    /// @brief Removes a material. @throws InvalidUsageError while instances use it.
    void remove_material(MaterialHandle material);

    /// @brief Adds an instance. @throws InvalidUsageError when the instance table is full or the scale is not positive.
    auto add_instance(const InstanceDescription& description) -> InstanceHandle;

    /// @brief Moves an instance. With @p teleport, last frame's place is forgotten (no motion between the two).
    void set_transform(InstanceHandle instance,
                       const InstanceTransform& transform,
                       bool teleport = false);

    /// @brief Changes an instance's flags.
    void set_flags(InstanceHandle instance,
                   InstanceFlag flags);

    /// @brief Changes an instance's material.
    void set_material(InstanceHandle instance,
                      MaterialHandle material);

    /// @brief Removes an instance.
    void remove_instance(InstanceHandle instance);

    /// @brief Adds a photometric profile (its table is uploaded over the next frames; lights using it meanwhile shine without it).
    /// @throws InvalidUsageError when the profile table is full or the profile is empty.
    auto add_ies_profile(const IesProfile& profile) -> IesProfileHandle;

    /// @brief Removes a photometric profile. @throws InvalidUsageError while lights use it.
    void remove_ies_profile(IesProfileHandle profile);

    /// @brief Adds a grading LUT (render-design.md R11b): SceneDescription::grading_lut_size³ texels (red fastest, then green, then
    ///        blue; three floats each) holding, in grading_shaper()'s log2 encoding, the graded color of the color their coordinates
    ///        stand for in that encoding (identity_grading_lut() is the identity). Views naming it (ViewDescription::grading) grade
    ///        their exposed color with it once it is uploaded whole (in pieces over the next frames, within the geometry staging;
    ///        grading_lut_ready()).
    /// @throws InvalidUsageError when the table is full or the entries are not size³ × 3 finite values.
    auto add_grading_lut(std::span<const float> entries) -> GradingLutHandle;

    /// @brief Removes a grading LUT (views naming it must name another first).
    void remove_grading_lut(GradingLutHandle lut);

    /// @brief Whether @p lut is uploaded whole (views grade with it from this frame).
    [[nodiscard]] auto grading_lut_ready(GradingLutHandle lut) const -> bool;

    /// @brief Whether @p lut names a live grading LUT.
    [[nodiscard]] auto contains(GradingLutHandle lut) const noexcept -> bool;

    /// @brief Adds a light. @throws InvalidUsageError for values out of their range (see LightDescription), a second light casting
///        shadows, or a full light table.
    auto add_light(const LightDescription& description) -> LightHandle;

    /// @brief Changes a light (from the next frame).
    void update_light(LightHandle light,
                      const LightDescription& description);

    /// @brief Removes a light.
    void remove_light(LightHandle light);

    /// @brief A light's description.
    [[nodiscard]] auto light(LightHandle light) const -> const LightDescription&;

    /// @brief The light casting shadows (a directional light with LightShadow::enabled), or a null handle.
    [[nodiscard]] auto shadowed_light() const noexcept -> LightHandle;

    /// @brief Sets the sky (from the next frame). @throws InvalidUsageError for values out of their range, or a sun that is not a
    ///        live directional light.
    void set_sky(const SkyDescription& sky);

    /// @brief The sky.
    [[nodiscard]] auto sky() const noexcept -> const SkyDescription&;

    /// @brief Adds a reflection probe, captured by a coming frame (one probe a frame, in order of request).
    /// @throws InvalidUsageError for an empty box, values out of their range or a full probe table.
    auto add_reflection_probe(const ReflectionProbeDescription& description) -> ReflectionProbeHandle;

    /// @brief Changes a reflection probe; it is captured again.
    void update_reflection_probe(ReflectionProbeHandle probe,
                                 const ReflectionProbeDescription& description);

    /// @brief Asks for a reflection probe to be captured again (its surroundings changed); its old capture lights until then.
    void recapture_reflection_probe(ReflectionProbeHandle probe);

    /// @brief Removes a reflection probe.
    void remove_reflection_probe(ReflectionProbeHandle probe);

    /// @brief A reflection probe's description.
    [[nodiscard]] auto reflection_probe(ReflectionProbeHandle probe) const -> const ReflectionProbeDescription&;

    /// @brief Whether @p probe holds a capture (the shading uses it).
    [[nodiscard]] auto reflection_probe_captured(ReflectionProbeHandle probe) const -> bool;

    /// @brief Whether @p probe names a live reflection probe.
    [[nodiscard]] auto contains(ReflectionProbeHandle probe) const noexcept -> bool;

    /// @brief The slot of @p probe (its records and its cube in the probes' array).
    [[nodiscard]] auto slot(ReflectionProbeHandle probe) const -> std::uint32_t;

    /// @brief Whether @p light names a live light.
    [[nodiscard]] auto contains(LightHandle light) const noexcept -> bool;

    /// @brief The slot of @p light in the GPU's light records (the clusters list it).
    [[nodiscard]] auto slot(LightHandle light) const -> std::uint32_t;

    /// @brief The slot of @p profile in the GPU's profile tables.
    [[nodiscard]] auto slot(IesProfileHandle profile) const -> std::uint32_t;

    /// @brief The slot of @p lut in the GPU's grading table (its first float: slot × grading_lut_size³ × 3).
    [[nodiscard]] auto slot(GradingLutHandle lut) const -> std::uint32_t;

    /// @brief Whether @p instance names a live instance.
    [[nodiscard]] auto contains(InstanceHandle instance) const noexcept -> bool;

    /// @brief Whether @p mesh names a live mesh.
    [[nodiscard]] auto contains(MeshHandle mesh) const noexcept -> bool;

    /// @brief Whether @p material names a live material.
    [[nodiscard]] auto contains(MaterialHandle material) const noexcept -> bool;

    /// @brief An instance's transform.
    [[nodiscard]] auto transform(InstanceHandle instance) const -> const InstanceTransform&;

    /// @brief The slot of @p instance in the GPU's instance records (the visibility buffer names it plus one).
    [[nodiscard]] auto slot(InstanceHandle instance) const -> std::uint32_t;

    /// @brief The slot of @p mesh in the GPU's mesh records.
    [[nodiscard]] auto slot(MeshHandle mesh) const -> std::uint32_t;

    /// @brief The slot of @p material in the GPU's material records.
    [[nodiscard]] auto slot(MaterialHandle material) const -> std::uint32_t;

    /// @brief The scene's capacities.
    [[nodiscard]] auto description() const noexcept -> const SceneDescription&;

    /// @brief What the scene holds.
    [[nodiscard]] auto statistics() const noexcept -> SceneStatistics;

    // ------------------------------------------------------------------------------------- what the renderer uploads

    /// @brief Instance slots in use: the culling covers slots [0, instance_slots()).
    [[nodiscard]] auto instance_slots() const noexcept -> std::uint32_t;

    /// @brief Light slots in use: the light culling covers slots [0, light_slots()).
    [[nodiscard]] auto light_slots() const noexcept -> std::uint32_t;

    /// @brief Adds a probe volume (lit by the renderer's tracer; ignored without one).
    /// @throws InvalidUsageError for counts below 2, spacing that is not finite and positive, a hysteresis outside [0, 1), a bias,
    ///         intensity or environment that is negative or not finite, a full scene or too few probes left.
    auto add_probe_volume(const ProbeVolumeDescription& description) -> ProbeVolumeHandle;

    /// @brief Changes a probe volume (its probes start again).
    void update_probe_volume(ProbeVolumeHandle volume,
                             const ProbeVolumeDescription& description);

    /// @brief Removes a probe volume.
    void remove_probe_volume(ProbeVolumeHandle volume);

    /// @brief A probe volume's description.
    [[nodiscard]] auto probe_volume(ProbeVolumeHandle volume) const -> const ProbeVolumeDescription&;

    /// @brief Whether @p volume names a live probe volume of this scene.
    [[nodiscard]] auto contains(ProbeVolumeHandle volume) const noexcept -> bool;

    /// @brief The slot of a probe volume (its record's place).
    [[nodiscard]] auto slot(ProbeVolumeHandle volume) const -> std::uint32_t;

    /// @brief The first probe of a probe volume among every volume's (its blocks in the renderer's atlases).
    [[nodiscard]] auto first_probe(ProbeVolumeHandle volume) const -> std::uint32_t;

    /// @brief Probe volume slots in use: the renderer covers slots [0, probe_volume_slots()).
    [[nodiscard]] auto probe_volume_slots() const noexcept -> std::uint32_t;

    /// @brief Probes up to the last live volume's last (the renderer's passes cover probes [0, probe_count())).
    [[nodiscard]] auto probe_count() const noexcept -> std::uint32_t;

    /// @brief The record of probe volume slot @p volume_slot relative to @p origin, its rays turned by @p rotation; a free slot's is
    ///        zero. Its hysteresis is 0 until mark_probe_volume_updated() (a new or changed volume's probes start again).
    [[nodiscard]] auto probe_volume_record(std::uint32_t volume_slot,
                                           const WorldPoint& origin,
                                           std::uint32_t rays,
                                           const std::array<float, 4>& rotation) const -> GpuProbeVolume;

    /// @brief The renderer updated every live volume's probes this frame (they keep their hysteresis from now on).
    void mark_probe_volumes_updated() noexcept;

    /// @brief Reflection probe slots in use: the shading covers slots [0, reflection_probe_slots()).
    [[nodiscard]] auto reflection_probe_slots() const noexcept -> std::uint32_t;

    /// @brief The sky's record (its sun read from its light now).
    [[nodiscard]] auto atmosphere_record() const -> GpuAtmosphere;

    /// @brief The record of reflection probe slot @p probe_slot relative to @p origin (flags 0 for a free slot).
    [[nodiscard]] auto reflection_probe_record(std::uint32_t probe_slot,
                                               const WorldPoint& origin) const -> GpuReflectionProbe;

    /// @brief The slot of the probe waiting longest for its capture, if any.
    [[nodiscard]] auto next_reflection_probe_capture() const noexcept -> std::optional<std::uint32_t>;

    /// @brief Where reflection probe slot @p probe_slot captures.
    [[nodiscard]] auto reflection_probe_position(std::uint32_t probe_slot) const -> const WorldPoint&;

    /// @brief Records that the probe in @p probe_slot was captured by a declared frame (it leaves the queue; the shading uses it).
    void mark_reflection_probe_captured(std::uint32_t probe_slot) noexcept;

    /// @brief Marks every live instance and light to be uploaded again (the frame's origin moved).
    void mark_placed_dirty() noexcept;

    /// @brief Plans this frame's geometry upload: copies of up to @p staging.size() bytes, written into @p staging, appended to
    ///        @p copies. A mesh whose geometry is planned whole gets its record uploaded (drawn) in the same frame.
    void plan_geometry(std::span<std::byte> staging,
                       std::vector<GeometryCopy>& copies);

    /// @brief Writes this frame's record uploads into @p destination (mesh, material, instance, then light tables, up to its
    ///        size; what does not fit stays for the next frame), instances and lights relative to @p origin. Allocates nothing.
    auto write_records(std::span<std::byte> destination,
                       const WorldPoint& origin) -> RecordUploads;

    /// @brief What the last write_records() changed of the shadow casters (valid until the next one; at most
    ///        RENDERER_VIRTUAL_INVALIDATIONS spheres, more report CasterChanges::everything).
    [[nodiscard]] auto caster_changes() const noexcept -> CasterChanges;

    /// @brief The GPU record of @p instance relative to @p origin as this frame uploads it (tests compare culling with it).
    [[nodiscard]] auto instance_record(InstanceHandle instance,
                                       const WorldPoint& origin) const -> GpuInstance;

    /// @brief The GPU record of @p material for a frame whose origin is @p origin (slots read at the world's x and z hold offsets
    ///        relative to it).
    [[nodiscard]] auto material_record(MaterialHandle material,
                                       const WorldPoint& origin) const -> GpuMaterial;

    /// @brief The GPU record of @p mesh.
    [[nodiscard]] auto mesh_record(MeshHandle mesh) const -> GpuMesh;

    /// @brief The GPU record of @p material.
    [[nodiscard]] auto material_record(MaterialHandle material) const -> GpuMaterial;

    /// @brief Live materials shaded by the EXTENDED model (while there is one, views keep a G-buffer of material extensions).
    [[nodiscard]] auto extended_materials() const noexcept -> std::uint32_t;

    /// @brief Live transmissive materials (while there is one, views with transparency layers keep the opaque picture's levels).
    [[nodiscard]] auto transmissive_materials() const noexcept -> std::uint32_t;

    /// @brief The GPU record of @p light relative to @p origin as this frame uploads it.
    [[nodiscard]] auto light_record(LightHandle light,
                                    const WorldPoint& origin) const -> GpuLight;

    /// @brief The vertices of @p mesh as uploaded (tangents generated if they were), while its geometry waits for its upload;
    ///        empty once uploaded.
    [[nodiscard]] auto pending_vertices(MeshHandle mesh) const -> std::span<const GpuVertex>;

    /// @brief The table of @p profile as uploaded (IesProfile::resampled()).
    [[nodiscard]] auto ies_table(IesProfileHandle profile) const -> std::span<const float>;

    // ------------------------------------------------------------------------------------- what the tracers read (R10b)

    /// @brief Counts the changes of what is traced (instances added, removed, moved, shown or hidden; meshes uploaded whole): the
    ///        instances' hierarchy is built again when it moved, or when the frame's origin did.
    [[nodiscard]] auto trace_changes() const noexcept -> std::uint64_t;

    /// @brief The instances rays meet, relative to @p origin, into @p instances (cleared first; its storage reused): every live,
    ///        shown instance of a mesh uploaded whole (a virtualized mesh's instances through its proxy, none without one). Needs
    ///        SceneDescription::trace_hierarchies.
    void traced_instances(const WorldPoint& origin,
                          std::vector<TracedInstance>& instances) const;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace gfx::renderer
