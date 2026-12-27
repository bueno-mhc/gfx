/// @file records.cppm
/// @brief The renderer's GPU records, each described once (records::*: GpuRecordLayout, whose GLSL gfx_renderer_shader_records
///        writes at build time into gfx/renderer/records.glsl) and mirrored by a C++ structure static_asserted against the
///        description, the vertex packing, and positions in double precision for large worlds.
module;

#include <stddef.h> // offsetof (macros are not exported by modules)

export module gfx.renderer.records;

import std;
export import gfx.core.gpu_records;
import gfx.core.math;
export import gfx.core.types;
export import gfx.renderer.enums;

export namespace gfx::renderer
{

/// @brief The depth-of-field gather's sample offsets on the unit disk (render-design.md R11c): a Vogel disk, sample k at the radius
///        √((k + ½) / N) and the angle k × the golden angle, computed in double and rounded to float. The shaders read these same
///        floats (records.glsl's RENDERER_DEPTH_OF_FIELD_DISK, written from this function), so the CPU and every GPU sample the same
///        pixels.
[[nodiscard]] inline auto
depth_of_field_disk() -> std::array<std::array<float, 2>, RENDERER_DEPTH_OF_FIELD_SAMPLES>
{
    constexpr double GOLDEN_ANGLE = 2.39996322972865332;
    std::array<std::array<float, 2>, RENDERER_DEPTH_OF_FIELD_SAMPLES> disk{};
    for (std::uint32_t index = 0; index < RENDERER_DEPTH_OF_FIELD_SAMPLES; ++index)
    {
        const double radius = std::sqrt((static_cast<double>(index) + 0.5) / RENDERER_DEPTH_OF_FIELD_SAMPLES);
        const double angle = static_cast<double>(index) * GOLDEN_ANGLE;
        disk[index] = {static_cast<float>(radius * std::cos(angle)), static_cast<float>(radius * std::sin(angle))};
    }
    return disk;
}

} // namespace gfx::renderer

export namespace gfx::renderer
{

/// @brief A point of the world in double precision: instances and cameras are placed with it, and the renderer uploads them
///        relative to the frame's origin (RENDERER_ORIGIN_GRID) in single precision.
struct WorldPoint
{
    double x = 0.0; ///< East (+X).
    double y = 0.0; ///< Up (+Y).
    double z = 0.0; ///< South (+Z).

    /// @brief Equal coordinates (exactly).
    [[nodiscard]] constexpr auto operator==(const WorldPoint&) const noexcept -> bool = default;

    /// @brief The point at @p offset from this one.
    [[nodiscard]] constexpr auto operator+(Vector3 offset) const noexcept -> WorldPoint
    {
        return {.x = x + offset.x, .y = y + offset.y, .z = z + offset.z};
    }

    /// @brief This point relative to @p origin, in single precision (computed in double, then rounded once).
    [[nodiscard]] constexpr auto relative_to(const WorldPoint& origin) const noexcept -> Vector3
    {
        return {.x = static_cast<float>(x - origin.x), .y = static_cast<float>(y - origin.y), .z = static_cast<float>(z - origin.z)};
    }

    /// @brief The point of the grid of @p cell meters nearest to this one.
    [[nodiscard]] constexpr auto snapped(double cell) const noexcept -> WorldPoint
    {
        const auto snap = [cell](double value) { return value >= 0.0 ? static_cast<double>(static_cast<std::int64_t>(value / cell + 0.5)) * cell
                                                                      : -static_cast<double>(static_cast<std::int64_t>(-value / cell + 0.5)) * cell; };
        return {.x = snap(x), .y = snap(y), .z = snap(z)};
    }
};

/// @brief Where an instance is: a translation in double precision, a rotation and a scale per axis (applied first).
struct InstanceTransform
{
    WorldPoint translation{};   ///< Where the mesh's origin goes.
    Quaternion rotation{};      ///< The rotation, applied after the scale (a unit quaternion).
    Vector3 scale{.x = 1.0F, .y = 1.0F, .z = 1.0F}; ///< Scale along the mesh's axes, applied first (each greater than 0).

    /// @brief Equal members (exactly).
    [[nodiscard]] constexpr auto operator==(const InstanceTransform&) const noexcept -> bool = default;

    /// @brief The transform of @p transform (no scale).
    [[nodiscard]] static constexpr auto from(const Transform& transform) noexcept -> InstanceTransform
    {
        return {.translation = {.x = transform.position.x, .y = transform.position.y, .z = transform.position.z}, .rotation = transform.orientation};
    }
};

/// @brief A vertex in the geometry pool (RENDERER_VERTEX_WORDS words).
struct GpuVertex
{
    std::array<float, 3> position{}; ///< Position in the mesh's space.
    std::uint32_t normal = 0;        ///< Unit normal, octahedral, two snorm16 (x low): pack_octahedral_normal().
    std::uint32_t tangent = 0;       ///< Unit tangent, octahedral, two snorm15 (x in bits 0–14, y in 15–29), bit 31 set when the
                                     ///< bitangent is −cross(normal, tangent): pack_octahedral_tangent().
    std::uint32_t uv = 0;            ///< Texture coordinates, two halves (u low).
};

/// @brief A mesh's record (RENDERER_MESH_WORDS words).
struct GpuMesh
{
    std::uint32_t first_index = 0;           ///< First index in the pool's index buffer.
    std::uint32_t index_count = 0;           ///< Indices (0 until the mesh's geometry is uploaded whole: not drawn).
    std::uint32_t first_vertex = 0;          ///< Added to every index (the draws' vertex offset).
    std::uint32_t vertex_count = 0;          ///< Vertices.
    std::array<float, 3> center{};           ///< Center of the bounding sphere, in the mesh's space.
    float radius = 0.0F;                     ///< Radius of the bounding sphere.
    std::array<float, 3> box_minimum{};      ///< Smallest corner of the bounding box.
    std::uint32_t flags = 0;                 ///< GPU_MESH_* bits (0–7); virtualized geometry: its mesh in the geometry (8–31).
    std::array<float, 3> box_maximum{};      ///< Largest corner of the bounding box.
    std::uint32_t virtualized_geometry = 0;  ///< Virtualized geometry: the geometry's index in its VirtualGeometrySource.
};

/// @brief A cluster of virtualized geometry (RENDERER_GEOMETRY_CLUSTER_WORDS words), as a VirtualGeometrySource's selection writes
///        it for the renderer: where its vertices and triangles are, its culling sphere and backface cone. Its vertices are words of
///        a buffer: a position (three floats, the mesh's space), then an octahedral unit normal (two snorm16, x low; when the normal
///        bit is set), then texture coordinates (two halves, u low; when the texture-coordinates bit is set); its triangles a word
///        each, three 8-bit indices of its vertices (bits 0–7, 8–15, 16–23).
struct GpuGeometryCluster
{
    std::uint32_t instance = 0;       ///< The instance's slot.
    std::uint32_t vertex_buffer = 0;  ///< Bindless storage index of the buffer holding its vertices and triangles.
    std::uint32_t vertices_word = 0;  ///< Its first vertex's word in that buffer.
    std::uint32_t triangles_word = 0; ///< Its first triangle's word in that buffer.
    std::uint32_t counts = 0;         ///< Triangles (bits 0–8), vertices (9–17), words of a vertex (18–21), a normal word (bit 22), a
                                      ///< texture-coordinates word (bit 23), its level of detail (24–31, 0 the finest).
    std::uint32_t cone = 0;           ///< Its backface cone: the axis's x, y, z snorm8 (bits 0–23), the cutoff's snorm8 (24–31); 0: none.
    std::uint32_t identity = 0;       ///< A number naming it (the debug views' colors).
    std::uint32_t phase = 0;          ///< The culling phase that drew it (1 or 2; written by the renderer's culling: the selection writes 0).
    std::array<float, 3> center{};    ///< Its culling sphere's center (the mesh's space).
    float radius = 0.0F;              ///< Its culling sphere's radius.
};

/// @brief A material's texture slot (RENDERER_TEXTURE_SLOT_WORDS words): the image and sampler by their bindless indices, and the
///        texture coordinates' transform (KHR_texture_transform as an affine map: u' = a u + b v + c, v' = d u + e v + f).
struct GpuTextureSlot
{
    std::uint32_t image_index = NO_TEXTURE;                 ///< Bindless sampled-image index (NO_TEXTURE: the slot is empty).
    std::uint32_t sampler_index = 0;                        ///< Bindless sampler index.
    std::array<float, 3> transform_u{1.0F, 0.0F, 0.0F};     ///< a, b, c.
    std::array<float, 3> transform_v{0.0F, 1.0F, 0.0F};     ///< d, e, f.
};

/// @brief A material's extension block (RENDERER_MATERIAL_WORDS − RENDERER_MATERIAL_EXTENSION_WORD words; render-design.md R12b): the
///        values of glTF's KHR_materials_specular textures, _clearcoat, _sheen, _anisotropy and _iridescence, read only for the
///        extensions the material's flags name (zero otherwise).
struct GpuMaterialExtension
{
    std::array<float, 3> specular_color{1.0F, 1.0F, 1.0F}; ///< KHR_materials_specular's color (linear).
    float specular_reflectance = 0.04F;                    ///< ((ior − 1) / (ior + 1))²: F0 = min(reflectance × color, 1) × factor.
    float clearcoat = 0.0F;                                ///< The coat's factor.
    float clearcoat_roughness = 0.0F;                      ///< The coat's perceptual roughness.
    float clearcoat_normal_scale = 1.0F;                   ///< Scales the coat's normal map's X and Y.
    float sheen_roughness = 0.0F;                          ///< The sheen's perceptual roughness.
    std::array<float, 3> sheen_color{};                    ///< The sheen's color (linear).
    float anisotropy = 0.0F;                               ///< The anisotropy's strength in [0, 1].
    float anisotropy_cosine = 1.0F;                        ///< Cosine of the anisotropy's rotation (counter-clockwise from the tangent).
    float anisotropy_sine = 0.0F;                          ///< Its sine.
    float iridescence = 0.0F;                              ///< The film's factor.
    float iridescence_ior = DEFAULT_IRIDESCENCE_IOR;       ///< The film's index of refraction.
    float iridescence_thickness_minimum = DEFAULT_IRIDESCENCE_THICKNESS_MINIMUM; ///< Its thickness where the thickness texture reads 0 (nm).
    float iridescence_thickness_maximum = DEFAULT_IRIDESCENCE_THICKNESS_MAXIMUM; ///< Where it reads 1, or with no texture (nm).
    float transmission = 0.0F;                             ///< KHR_materials_transmission's factor.
    float thickness = 0.0F;                                ///< KHR_materials_volume's thickness (the instance's units; 0: thin-walled).
    float attenuation_distance = 0.0F;                     ///< The distance light travels before keeping attenuation_color (0: none).
    std::array<float, 3> attenuation_color{1.0F, 1.0F, 1.0F}; ///< What remains of the light after attenuation_distance (linear).
    float dispersion = 0.0F;                               ///< KHR_materials_dispersion (20 / Abbe number).
    std::array<std::uint32_t, 7> reserved{};               ///< Unused (0).
    std::array<GpuTextureSlot, MATERIAL_EXTENSION_TEXTURE_SLOTS> textures{}; ///< By ExtensionTextureSlot.
};

/// @brief A material's record (RENDERER_MATERIAL_WORDS words): the values the resolve and the visibility pass read, derived by the
///        Scene from a MaterialDescription.
struct GpuMaterial
{
    std::array<float, 4> base_color{1.0F, 1.0F, 1.0F, 1.0F}; ///< Linear base color and opacity.
    std::array<float, 3> emissive{};                          ///< Emitted radiance (linear, the factor times the strength).
    float alpha_cutoff = 0.5F;                                ///< MASK's threshold.
    float metallic = 0.0F;                                    ///< Metalness in [0, 1].
    float roughness = 0.5F;                                   ///< Perceptual roughness in [0, 1].
    float normal_scale = 1.0F;                                ///< Scales the normal map's X and Y.
    float occlusion_strength = 1.0F;                          ///< Blends the occlusion map in.
    std::array<float, 3> dielectric_f0{0.04F, 0.04F, 0.04F};  ///< Reflectance at normal incidence of the non-metallic part.
    float dielectric_f90 = 1.0F;                              ///< Reflectance at grazing incidence of the non-metallic part.
    std::uint32_t flags = 0;                                  ///< ShadingModel (bits 0–7), AlphaMode (8–15), double-sided (bit 16),
                                                              ///< the slots read at the world's x and z (bits 17–21, by TextureSlot),
                                                              ///< the MaterialExtension bits (22–29).
    float ior = 1.5F;                                         ///< Index of refraction (dielectric_f0 is derived from it).
    float specular_factor = 1.0F;                             ///< KHR_materials_specular's factor (dielectric_f90).
    std::uint32_t reserved0 = 0;                              ///< Unused (0).
    std::array<GpuTextureSlot, MATERIAL_TEXTURE_SLOTS> textures{}; ///< By TextureSlot.
    std::array<std::uint32_t, 4> reserved1{};                 ///< Unused (0).
    GpuMaterialExtension extension{};                         ///< The extension block (from RENDERER_MATERIAL_EXTENSION_WORD).
};

/// @brief An instance's record (RENDERER_INSTANCE_WORDS words). The model matrices are relative to the frame's origin, three
///        rows of four (rotation × scale, then the translation in the last column).
struct GpuInstance
{
    std::array<float, 12> model{};          ///< This frame's model matrix (rows 0, 1, 2).
    std::array<float, 12> previous_model{}; ///< Last frame's model matrix, relative to this frame's origin.
    std::uint32_t mesh = 0;                 ///< The mesh's slot.
    std::uint32_t material = 0;             ///< The material's slot.
    std::uint32_t flags = 0;                ///< GPU_INSTANCE_LIVE, InstanceFlag bits shifted by GPU_INSTANCE_FLAG_SHIFT.
    float maximum_scale = 1.0F;             ///< The largest scale factor (bounding sphere radius × it).
    std::array<std::uint32_t, 4> reserved{};///< Unused (0).
};

/// @brief A view's constants (RENDERER_VIEW_WORDS words), relative to the frame's origin. Matrices are column-major.
struct GpuView
{
    std::array<float, 16> view_projection{};          ///< View-projection (reversed depth, [0, 1], +Y down).
    std::array<float, 16> previous_view_projection{}; ///< Last frame's, relative to this frame's origin.
    std::array<float, 16> inverse_view_projection{};  ///< The inverse of view_projection (clusters, positions from depth).
    std::array<float, 24> planes{};                   ///< The six frustum planes (inward normal xyz, w): inside when dot(n, p) + w ≥ 0.
    std::array<float, 3> camera_position{};           ///< The camera's position.
    float near_plane = 0.0F;                          ///< Distance of the near plane.
    std::array<float, 3> camera_forward{};            ///< The unit direction the camera looks along.
    float cluster_scale = 0.0F;                       ///< Slices per unit of log(distance): slice = log(depth / cluster_near) × it.
    std::uint32_t width = 0;                          ///< Width of the view's render extent (its images' corner the passes work in).
    std::uint32_t height = 0;                         ///< Height of the view's render extent.
    std::uint32_t hierarchical_depth_levels = 0;      ///< Levels of the hierarchical depth.
    std::uint32_t debug_view = 0;                     ///< DebugView.
    std::array<float, 3> ambient{};                   ///< Uniform ambient radiance (linear; until R6's sky).
    float exposure = 1.0F;                            ///< Exposure applied before tonemapping.
    std::array<float, 3> background{};                ///< Radiance where nothing is drawn (linear).
    std::uint32_t frame = 0;                          ///< The frame (low 32 bits).
    std::uint32_t flags = 0;                          ///< GPU_VIEW_* bits.
    std::uint32_t culling = 0;                        ///< CullingMode.
    std::uint32_t instance_slots = 0;                 ///< Instance slots in use (the culling's invocations).
    std::uint32_t light_slots = 0;                    ///< Light slots in use (the light culling's range).
    float cluster_near = 0.0F;                        ///< View depth where the first cluster slice starts (the near plane).
    float cluster_far = 0.0F;                         ///< View depth where the last cluster slice ends.
    std::uint32_t tile_columns = 0;                   ///< Classification tiles across (RENDERER_IMAGE_WORKGROUP pixels each).
    std::uint32_t tile_rows = 0;                      ///< Classification tiles down.
    std::array<float, 3> planet_camera{};             ///< The camera's position from the planet's center, in kilometers (the sky).
    std::uint32_t reflection_probes = 0;              ///< Reflection probe slots the shading considers (0: none, capture views).
    std::uint32_t virtual_texture_table = NO_TEXTURE; ///< Storage index of the virtual textures' page table (NO_TEXTURE: none).
    std::uint32_t virtual_texture_sets = NO_TEXTURE;  ///< Storage index of the virtual textures' UDIM set table (NO_TEXTURE: none).
    std::uint32_t runtime_virtual_texture_table = NO_TEXTURE; ///< Storage index of the runtime virtual textures' page table (NO_TEXTURE: none).
    std::array<float, 3> camera_right{};              ///< The camera's unit right axis (the screen's +x).
    float ambient_occlusion_radius = 0.0F;            ///< Meters within which ambient occlusion looks for occluders.
    std::array<float, 3> camera_down{};               ///< The camera's unit downward axis (the screen's +y).
    float jitter_x = 0.0F;                            ///< This frame's jitter (render pixels): pixel centers sample the unjittered place
    float jitter_y = 0.0F;                            ///< (pixel + 0.5) − jitter (temporal anti-aliasing; else 0).
    std::array<std::uint32_t, 12> reserved{};         ///< Unused (0).
};

/// @brief A light's record (RENDERER_LIGHT_WORDS words), relative to the frame's origin, in the light kind's physical unit.
struct GpuLight
{
    std::array<float, 3> position{};          ///< Its center (directional lights: unused).
    float range = 0.0F;                       ///< Distance at which its falloff reaches 0 (directional lights: unused).
    std::array<float, 3> direction{0.0F, -1.0F, 0.0F}; ///< Unit direction its light travels (spot axis, area lights' facing).
    std::uint32_t kind = 0;                   ///< LightKind (bits 0–7).
    std::array<float, 3> intensity{};         ///< Color × intensity: lux (directional), candela (point, spot), nits (area).
    float radius = 0.0F;                      ///< Sphere or tube radius, disk radius; directional: angular radius (radians).
    float spot_scale = 0.0F;                  ///< Spot falloff: clamp(cos × scale + offset)².
    float spot_offset = 1.0F;                 ///< Spot falloff's offset (point lights: scale 0, offset 1).
    std::uint32_t ies_profile = NO_IES_PROFILE; ///< Slot of its photometric profile.
    std::uint32_t reserved0 = 0;              ///< Unused (0).
    std::array<float, 3> axis{1.0F, 0.0F, 0.0F}; ///< Unit tangent: tube length, rectangle width, IES horizontal angle 0°.
    float half_length = 0.0F;                 ///< Tube half length, rectangle half width.
    float half_height = 0.0F;                 ///< Rectangle half height.
    std::array<std::uint32_t, 3> reserved1{}; ///< Unused (0).
};

/// @brief The sky's record (RENDERER_ATMOSPHERE_WORDS words, after the views' constants): the atmosphere in kilometers and per
///        kilometer (AtmosphereDescription), the sun, and what the sky shows.
struct GpuAtmosphere
{
    float bottom_radius = 0.0F;                       ///< The planet's radius (km).
    float top_radius = 0.0F;                          ///< Where the atmosphere ends (km).
    float rayleigh_scale_height = 0.0F;               ///< Rayleigh density falls by e every this many km.
    float mie_scale_height = 0.0F;                    ///< Mie density falls by e every this many km.
    std::array<float, 3> rayleigh_scattering{};       ///< At the ground (/km).
    float mie_anisotropy = 0.0F;                      ///< The Mie phase function's g.
    std::array<float, 3> mie_scattering{};            ///< At the ground (/km).
    float ozone_center = 0.0F;                        ///< Altitude of the ozone layer's peak (km).
    std::array<float, 3> mie_absorption{};            ///< At the ground (/km).
    float ozone_half_width = 0.0F;                    ///< The ozone layer's density falls to 0 this far from its peak (km).
    std::array<float, 3> ozone_absorption{};          ///< At the layer's peak (/km).
    float multiple_scattering_factor = 0.0F;          ///< Scales the multiple-scattering term.
    std::array<float, 3> ground_albedo{};             ///< The ground's diffuse albedo.
    std::uint32_t sun_light = NO_LIGHT;               ///< Slot of the directional light that is the sun (NO_LIGHT: none).
    std::array<float, 3> sun_direction{0.0F, 1.0F, 0.0F}; ///< Unit direction toward the sun.
    float sun_angular_radius = 0.0F;                  ///< The sun disk's angular radius (radians).
    std::array<float, 3> sun_illuminance{};           ///< The sun's color × illuminance above the atmosphere (lux).
    std::uint32_t flags = 0;                          ///< GPU_SKY_* bits.
    std::array<float, 3> constant_environment{};      ///< The environment's radiance without GPU_SKY_ATMOSPHERE (linear).
    float environment_intensity = 1.0F;               ///< Scales the environment lighting (diffuse and specular).
    std::array<std::uint32_t, 28> reserved{};         ///< Unused (0).
};

/// @brief A reflection probe's record (RENDERER_REFLECTION_PROBE_WORDS words), relative to the frame's origin: where it was
///        captured, the box it lights (fading over its blend distance) and the box its captured surroundings are projected on.
struct GpuReflectionProbe
{
    std::array<float, 3> position{};          ///< The capture point.
    std::uint32_t layer = 0;                  ///< Its cube in the probes' array (first of six layers: 6 × layer).
    std::array<float, 3> influence_minimum{}; ///< The box it lights: smallest corner.
    float blend_distance = 0.0F;              ///< Its weight rises from 0 at the box's faces to 1 this far inside.
    std::array<float, 3> influence_maximum{}; ///< The box it lights: largest corner.
    float intensity = 1.0F;                   ///< Scales its radiance.
    std::array<float, 3> parallax_minimum{};  ///< The box reflected rays are intersected with: smallest corner.
    std::uint32_t flags = 0;                  ///< GPU_PROBE_* bits.
    std::array<float, 3> parallax_maximum{};  ///< The parallax box's largest corner.
    std::uint32_t reserved0 = 0;              ///< Unused (0).
    std::array<std::uint32_t, 12> reserved{}; ///< Unused (0).
};

/// @brief A probe volume's record (RENDERER_PROBE_VOLUME_WORDS words, after the virtual shadow map's block), relative to the frame's
///        origin (render-design.md R10d).
struct GpuProbeVolume
{
    std::array<float, 3> origin{};     ///< The first probe (the grid's smallest corner).
    std::uint32_t first_probe = 0;     ///< Its first probe among every volume's (its blocks in the atlases).
    std::array<float, 3> spacing{};    ///< Meters between neighboring probes along each axis.
    std::uint32_t rays = 0;            ///< Rays a probe traces a frame.
    std::uint32_t count_x = 0;         ///< Probes along x.
    std::uint32_t count_y = 0;         ///< Probes along y.
    std::uint32_t count_z = 0;         ///< Probes along z.
    std::uint32_t flags = 0;           ///< GPU_PROBE_VOLUME_* bits.
    float hysteresis = 0.0F;           ///< Share of a probe's last value kept this frame (0 on its first frame).
    float normal_bias = 0.0F;          ///< Meters a lookup moves along the surface's normal.
    float view_bias = 0.0F;            ///< Meters a lookup moves toward the camera.
    float intensity = 1.0F;            ///< Scales the irradiance it gives.
    std::array<float, 3> environment{}; ///< Radiance its rays see leaving the scene without a sky.
    float maximum_distance = 0.0F;     ///< Distances are kept up to this (1.5 × a cell's diagonal).
    std::array<float, 4> rotation{};   ///< This frame's ray rotation (unit quaternion x, y, z, w).
};

/// @brief The shadows' record (RENDERER_SHADOW_WORDS words, after the reflection probes' records), followed by
///        RENDERER_MAXIMUM_CASCADES cascade records: the shadowed directional light and how its shadows are filtered.
struct GpuShadow
{
    std::uint32_t flags = 0;                  ///< GPU_SHADOW_* bits (0: no shadows).
    std::uint32_t light = NO_LIGHT;           ///< The shadowed light's slot.
    std::uint32_t cascades = 0;               ///< Cascades in use.
    std::uint32_t resolution = 0;             ///< Texels across a cascade.
    float depth_bias = 0.0F;                  ///< Receivers moved toward the light by this many texels.
    float normal_bias = 0.0F;                 ///< Receivers moved along their geometric normal by this many texels.
    float filter_radius = 0.0F;               ///< The filter's radius (texels).
    float cascade_blend = 0.0F;               ///< Fraction of a cascade's radius over which it fades into the next one.
    std::array<float, 3> light_direction{};   ///< Unit direction toward the light (opposite its rays).
    float contact_length = 0.0F;              ///< Contact shadows' ray length (meters).
    std::array<std::uint32_t, 4> reserved{};  ///< Unused (0).
};

/// @brief A shadow cascade's record (RENDERER_SHADOW_CASCADE_WORDS words), relative to the frame's origin.
struct GpuShadowCascade
{
    std::array<float, 16> view_projection{};  ///< To the cascade's clip space (orthographic along the light; reversed depth, [0, 1], +Y down).
    std::array<float, 3> center{};            ///< The center of the sphere the cascade covers (a slice of the first view's frustum).
    float radius = 0.0F;                      ///< That sphere's radius.
    float texel_size = 0.0F;                  ///< Meters per texel.
    float depth_scale = 0.0F;                 ///< Clip depth per meter along the light (toward the light: larger depth).
    std::array<std::uint32_t, 10> reserved{}; ///< Unused (0).
};

/// @brief The virtual shadow map's record (RENDERER_VIRTUAL_SHADOW_WORDS words): the light's basis and what this frame changes.
///
/// A point p (relative to the frame's origin) is at (p · right, p · down) on the light's plane and p · toward along the light
/// (GpuShadow::light_direction); each level is a window of RENDERER_VIRTUAL_LEVEL_PAGES² pages around the first view's camera.
struct GpuVirtualShadow
{
    std::array<float, 3> right{};             ///< The light plane's first axis (virtual texel x grows along it).
    std::uint32_t levels = 0;                 ///< Levels in use.
    std::array<float, 3> down{};              ///< The light plane's second axis (virtual texel y grows along it).
    float first_radius = 0.0F;                ///< Half extent of the finest level (meters); level l's is 2^l × it.
    std::uint32_t frame = 0;                  ///< This frame's number (pages remember the last frame a view needed them).
    std::uint32_t invalidations = 0;          ///< Bounding spheres of changed instances this frame (after the level records).
    std::uint32_t flags = 0;                  ///< GPU_VIRTUAL_RESET.
    std::uint32_t retain_frames = 0;          ///< Frames an unneeded page keeps its physical page.
    std::array<std::uint32_t, 4> reserved{};  ///< Unused (0).
};

/// @brief A virtual shadow map level's record (RENDERER_VIRTUAL_LEVEL_WORDS words), relative to the frame's origin.
struct GpuVirtualShadowLevel
{
    std::array<float, 2> origin{};            ///< The window's first corner on the light's plane (right, down; meters from the frame's origin).
    float depth_center = 0.0F;                ///< The depth range's center along the light (meters from the frame's origin).
    float depth_scale = 0.0F;                 ///< Depth per meter toward the light (0.5 at the center: 1 / (2 × the half range)).
    float texel_size = 0.0F;                  ///< Meters per virtual texel.
    float inverse_texel_size = 0.0F;          ///< Virtual texels per meter.
    std::int32_t first_page_x = 0;            ///< The window's first page in the light plane's page grid (x); slots wrap around.
    std::int32_t first_page_y = 0;            ///< The window's first page (y).
    std::uint32_t flags = 0;                  ///< GPU_VIRTUAL_LEVEL_RESET.
    float radius = 0.0F;                      ///< Half extent of the window (meters).
    std::array<std::uint32_t, 6> reserved{};  ///< Unused (0).
};

static_assert(sizeof(GpuVertex) == RENDERER_VERTEX_WORDS * 4);
static_assert(sizeof(GpuAtmosphere) == RENDERER_ATMOSPHERE_WORDS * 4);
static_assert(sizeof(GpuReflectionProbe) == RENDERER_REFLECTION_PROBE_WORDS * 4);
static_assert(sizeof(GpuProbeVolume) == RENDERER_PROBE_VOLUME_WORDS * 4);
static_assert(sizeof(GpuShadow) == RENDERER_SHADOW_WORDS * 4);
static_assert(sizeof(GpuShadowCascade) == RENDERER_SHADOW_CASCADE_WORDS * 4);
static_assert(sizeof(GpuVirtualShadow) == RENDERER_VIRTUAL_SHADOW_WORDS * 4);
static_assert(sizeof(GpuVirtualShadowLevel) == RENDERER_VIRTUAL_LEVEL_WORDS * 4);
static_assert(sizeof(GpuMesh) == RENDERER_MESH_WORDS * 4);
static_assert(sizeof(GpuGeometryCluster) == RENDERER_GEOMETRY_CLUSTER_WORDS * 4);
static_assert(sizeof(GpuTextureSlot) == RENDERER_TEXTURE_SLOT_WORDS * 4);
static_assert(sizeof(GpuMaterial) == RENDERER_MATERIAL_WORDS * 4);
static_assert(sizeof(GpuInstance) == RENDERER_INSTANCE_WORDS * 4);
static_assert(sizeof(GpuView) == RENDERER_VIEW_WORDS * 4);
static_assert(sizeof(GpuLight) == RENDERER_LIGHT_WORDS * 4);
static_assert(offsetof(GpuMaterial, textures) == RENDERER_MATERIAL_TEXTURES_WORD * 4);
static_assert(offsetof(GpuMaterial, extension) == RENDERER_MATERIAL_EXTENSION_WORD * 4);
static_assert(offsetof(GpuMaterialExtension, textures) == RENDERER_MATERIAL_EXTENSION_TEXTURES_WORD * 4);
static_assert(std::is_trivially_copyable_v<GpuInstance> && std::is_trivially_copyable_v<GpuView> && std::is_trivially_copyable_v<GpuMaterial> &&
              std::is_trivially_copyable_v<GpuLight>);

// ===================================================================================================== layouts

/// @brief The renderer's records as shaders read them (gfx_renderer_shader_records writes their GLSL, gfx/renderer/records.glsl).
namespace records
{

inline constexpr std::array VERTEX_FIELDS{
    GpuRecordField{.name = "position", .type = GpuFieldType::FLOAT_3, .offset = 0, .description = "position in the mesh's space"},
    GpuRecordField{.name = "normal", .offset = 12, .description = "octahedral unit normal, two snorm16"},
    GpuRecordField{.name = "tangent", .offset = 16, .description = "octahedral unit tangent, two snorm15, bit 31 the bitangent's sign"},
    GpuRecordField{.name = "uv", .offset = 20, .description = "texture coordinates, two halves"},
};

inline constexpr std::array MESH_FIELDS{
    GpuRecordField{.name = "first_index", .offset = 0, .description = "first index in the index pool"},
    GpuRecordField{.name = "index_count", .offset = 4, .description = "indices (0: not drawn yet)"},
    GpuRecordField{.name = "first_vertex", .offset = 8, .description = "added to every index"},
    GpuRecordField{.name = "vertex_count", .offset = 12, .description = "vertices"},
    GpuRecordField{.name = "center", .type = GpuFieldType::FLOAT_3, .offset = 16, .description = "bounding sphere's center"},
    GpuRecordField{.name = "radius", .type = GpuFieldType::FLOAT, .offset = 28, .description = "bounding sphere's radius"},
    GpuRecordField{.name = "box_minimum", .type = GpuFieldType::FLOAT_3, .offset = 32, .description = "bounding box's smallest corner"},
    GpuRecordField{.name = "flags", .offset = 44, .shift = 0, .bits = 8, .description = "GPU_MESH_* bits"},
    GpuRecordField{.name = "virtualized_mesh", .offset = 44, .shift = 8, .bits = 24, .description = "virtualized geometry: its mesh in the geometry"},
    GpuRecordField{.name = "box_maximum", .type = GpuFieldType::FLOAT_3, .offset = 48, .description = "bounding box's largest corner"},
    GpuRecordField{.name = "virtualized_geometry", .offset = 60, .description = "virtualized geometry: the geometry's index in its source"},
};

inline constexpr std::array GEOMETRY_CLUSTER_FIELDS{
    GpuRecordField{.name = "instance", .offset = 0, .description = "the instance's slot"},
    GpuRecordField{.name = "vertex_buffer", .offset = 4, .description = "bindless storage index of its vertices' and triangles' buffer"},
    GpuRecordField{.name = "vertices_word", .offset = 8, .description = "its first vertex's word"},
    GpuRecordField{.name = "triangles_word", .offset = 12, .description = "its first triangle's word"},
    GpuRecordField{.name = "triangles", .offset = 16, .shift = 0, .bits = 9, .description = "its triangles"},
    GpuRecordField{.name = "vertices", .offset = 16, .shift = 9, .bits = 9, .description = "its vertices"},
    GpuRecordField{.name = "stride", .offset = 16, .shift = 18, .bits = 4, .description = "words of a vertex"},
    GpuRecordField{.name = "has_normal", .offset = 16, .shift = 22, .bits = 1, .description = "a normal word after the position"},
    GpuRecordField{.name = "has_uv", .offset = 16, .shift = 23, .bits = 1, .description = "a texture-coordinates word after it"},
    GpuRecordField{.name = "level", .offset = 16, .shift = 24, .bits = 8, .description = "its level of detail (0: the finest)"},
    GpuRecordField{.name = "cone", .offset = 20, .description = "backface cone: axis snorm8 x, y, z, cutoff snorm8 (0: none)"},
    GpuRecordField{.name = "identity", .offset = 24, .description = "a number naming it"},
    GpuRecordField{.name = "phase", .offset = 28, .description = "the culling phase that drew it (1, 2; 0: not drawn)"},
    GpuRecordField{.name = "center", .type = GpuFieldType::FLOAT_3, .offset = 32, .description = "its culling sphere's center"},
    GpuRecordField{.name = "radius", .type = GpuFieldType::FLOAT, .offset = 44, .description = "its culling sphere's radius"},
};

inline constexpr std::array TEXTURE_SLOT_FIELDS{
    GpuRecordField{.name = "image_index", .offset = 0, .description = "bindless sampled-image index (NO_TEXTURE: empty)"},
    GpuRecordField{.name = "sampler_index", .offset = 4, .description = "bindless sampler index"},
    GpuRecordField{.name = "transform_u", .type = GpuFieldType::FLOAT_3, .offset = 8, .description = "u' = dot(transform_u, (u, v, 1))"},
    GpuRecordField{.name = "transform_v", .type = GpuFieldType::FLOAT_3, .offset = 20, .description = "v' = dot(transform_v, (u, v, 1))"},
};

inline constexpr std::array MATERIAL_FIELDS{
    GpuRecordField{.name = "base_color", .type = GpuFieldType::FLOAT_4, .offset = 0, .description = "linear base color and opacity"},
    GpuRecordField{.name = "emissive", .type = GpuFieldType::FLOAT_3, .offset = 16, .description = "emitted radiance"},
    GpuRecordField{.name = "alpha_cutoff", .type = GpuFieldType::FLOAT, .offset = 28, .description = "MASK's threshold"},
    GpuRecordField{.name = "metallic", .type = GpuFieldType::FLOAT, .offset = 32, .description = "metalness"},
    GpuRecordField{.name = "roughness", .type = GpuFieldType::FLOAT, .offset = 36, .description = "perceptual roughness"},
    GpuRecordField{.name = "normal_scale", .type = GpuFieldType::FLOAT, .offset = 40, .description = "normal map X and Y scale"},
    GpuRecordField{.name = "occlusion_strength", .type = GpuFieldType::FLOAT, .offset = 44, .description = "occlusion map blend"},
    GpuRecordField{.name = "dielectric_f0", .type = GpuFieldType::FLOAT_3, .offset = 48, .description = "non-metallic F0"},
    GpuRecordField{.name = "dielectric_f90", .type = GpuFieldType::FLOAT, .offset = 60, .description = "non-metallic F90"},
    GpuRecordField{.name = "shading_model", .offset = 64, .shift = 0, .bits = 8, .description = "ShadingModel"},
    GpuRecordField{.name = "alpha_mode", .offset = 64, .shift = 8, .bits = 8, .description = "AlphaMode"},
    GpuRecordField{.name = "double_sided", .offset = 64, .shift = 16, .bits = 1, .description = "drawn from both sides"},
    GpuRecordField{.name = "world_mapped", .offset = 64, .shift = 17, .bits = 5, .description = "the slots read at the world's x and z, by TextureSlot"},
    GpuRecordField{.name = "extensions", .offset = 64, .shift = 22, .bits = 8, .description = "MaterialExtension"},
    GpuRecordField{.name = "ior", .type = GpuFieldType::FLOAT, .offset = 68, .description = "index of refraction"},
    GpuRecordField{.name = "specular_factor", .type = GpuFieldType::FLOAT, .offset = 72, .description = "KHR_materials_specular factor"},
};

inline constexpr std::array MATERIAL_EXTENSION_FIELDS{
    GpuRecordField{.name = "specular_color", .type = GpuFieldType::FLOAT_3, .offset = 0, .description = "KHR_materials_specular color"},
    GpuRecordField{.name = "specular_reflectance", .type = GpuFieldType::FLOAT, .offset = 12, .description = "((ior - 1) / (ior + 1))^2"},
    GpuRecordField{.name = "clearcoat", .type = GpuFieldType::FLOAT, .offset = 16, .description = "the coat's factor"},
    GpuRecordField{.name = "clearcoat_roughness", .type = GpuFieldType::FLOAT, .offset = 20, .description = "the coat's roughness"},
    GpuRecordField{.name = "clearcoat_normal_scale", .type = GpuFieldType::FLOAT, .offset = 24, .description = "the coat's normal map scale"},
    GpuRecordField{.name = "sheen_roughness", .type = GpuFieldType::FLOAT, .offset = 28, .description = "the sheen's roughness"},
    GpuRecordField{.name = "sheen_color", .type = GpuFieldType::FLOAT_3, .offset = 32, .description = "the sheen's color"},
    GpuRecordField{.name = "anisotropy", .type = GpuFieldType::FLOAT, .offset = 44, .description = "the anisotropy's strength"},
    GpuRecordField{.name = "anisotropy_cosine", .type = GpuFieldType::FLOAT, .offset = 48, .description = "cosine of its rotation"},
    GpuRecordField{.name = "anisotropy_sine", .type = GpuFieldType::FLOAT, .offset = 52, .description = "sine of its rotation"},
    GpuRecordField{.name = "iridescence", .type = GpuFieldType::FLOAT, .offset = 56, .description = "the film's factor"},
    GpuRecordField{.name = "iridescence_ior", .type = GpuFieldType::FLOAT, .offset = 60, .description = "the film's index of refraction"},
    GpuRecordField{.name = "iridescence_thickness_minimum", .type = GpuFieldType::FLOAT, .offset = 64, .description = "thickness at 0 (nm)"},
    GpuRecordField{.name = "iridescence_thickness_maximum", .type = GpuFieldType::FLOAT, .offset = 68, .description = "thickness at 1 (nm)"},
    GpuRecordField{.name = "transmission", .type = GpuFieldType::FLOAT, .offset = 72, .description = "the transmission's factor"},
    GpuRecordField{.name = "thickness", .type = GpuFieldType::FLOAT, .offset = 76, .description = "the volume's thickness (instance units)"},
    GpuRecordField{.name = "attenuation_distance", .type = GpuFieldType::FLOAT, .offset = 80, .description = "the attenuation's distance (0: none)"},
    GpuRecordField{.name = "attenuation_color", .type = GpuFieldType::FLOAT_3, .offset = 84, .description = "the attenuation's color"},
    GpuRecordField{.name = "dispersion", .type = GpuFieldType::FLOAT, .offset = 96, .description = "the dispersion (20 / Abbe number)"},
};

inline constexpr std::array INSTANCE_FIELDS{
    GpuRecordField{.name = "model_0", .type = GpuFieldType::FLOAT_4, .offset = 0, .description = "model matrix row 0"},
    GpuRecordField{.name = "model_1", .type = GpuFieldType::FLOAT_4, .offset = 16, .description = "model matrix row 1"},
    GpuRecordField{.name = "model_2", .type = GpuFieldType::FLOAT_4, .offset = 32, .description = "model matrix row 2"},
    GpuRecordField{.name = "previous_model_0", .type = GpuFieldType::FLOAT_4, .offset = 48, .description = "last frame's row 0"},
    GpuRecordField{.name = "previous_model_1", .type = GpuFieldType::FLOAT_4, .offset = 64, .description = "last frame's row 1"},
    GpuRecordField{.name = "previous_model_2", .type = GpuFieldType::FLOAT_4, .offset = 80, .description = "last frame's row 2"},
    GpuRecordField{.name = "mesh", .offset = 96, .description = "mesh slot"},
    GpuRecordField{.name = "material", .offset = 100, .description = "material slot"},
    GpuRecordField{.name = "flags", .offset = 104, .description = "GPU_INSTANCE_LIVE, InstanceFlag << GPU_INSTANCE_FLAG_SHIFT"},
    GpuRecordField{.name = "maximum_scale", .type = GpuFieldType::FLOAT, .offset = 108, .description = "largest scale factor"},
};

inline constexpr std::array VIEW_FIELDS{
    GpuRecordField{.name = "view_projection_0", .type = GpuFieldType::FLOAT_4, .offset = 0, .description = "view-projection column 0"},
    GpuRecordField{.name = "view_projection_1", .type = GpuFieldType::FLOAT_4, .offset = 16, .description = "column 1"},
    GpuRecordField{.name = "view_projection_2", .type = GpuFieldType::FLOAT_4, .offset = 32, .description = "column 2"},
    GpuRecordField{.name = "view_projection_3", .type = GpuFieldType::FLOAT_4, .offset = 48, .description = "column 3"},
    GpuRecordField{.name = "previous_view_projection_0", .type = GpuFieldType::FLOAT_4, .offset = 64, .description = "last frame's column 0"},
    GpuRecordField{.name = "previous_view_projection_1", .type = GpuFieldType::FLOAT_4, .offset = 80, .description = "column 1"},
    GpuRecordField{.name = "previous_view_projection_2", .type = GpuFieldType::FLOAT_4, .offset = 96, .description = "column 2"},
    GpuRecordField{.name = "previous_view_projection_3", .type = GpuFieldType::FLOAT_4, .offset = 112, .description = "column 3"},
    GpuRecordField{.name = "inverse_view_projection_0", .type = GpuFieldType::FLOAT_4, .offset = 128, .description = "inverse column 0"},
    GpuRecordField{.name = "inverse_view_projection_1", .type = GpuFieldType::FLOAT_4, .offset = 144, .description = "column 1"},
    GpuRecordField{.name = "inverse_view_projection_2", .type = GpuFieldType::FLOAT_4, .offset = 160, .description = "column 2"},
    GpuRecordField{.name = "inverse_view_projection_3", .type = GpuFieldType::FLOAT_4, .offset = 176, .description = "column 3"},
    GpuRecordField{.name = "plane_0", .type = GpuFieldType::FLOAT_4, .offset = 192, .description = "frustum plane 0 (inward normal, w)"},
    GpuRecordField{.name = "plane_1", .type = GpuFieldType::FLOAT_4, .offset = 208, .description = "frustum plane 1"},
    GpuRecordField{.name = "plane_2", .type = GpuFieldType::FLOAT_4, .offset = 224, .description = "frustum plane 2"},
    GpuRecordField{.name = "plane_3", .type = GpuFieldType::FLOAT_4, .offset = 240, .description = "frustum plane 3"},
    GpuRecordField{.name = "plane_4", .type = GpuFieldType::FLOAT_4, .offset = 256, .description = "frustum plane 4"},
    GpuRecordField{.name = "plane_5", .type = GpuFieldType::FLOAT_4, .offset = 272, .description = "frustum plane 5"},
    GpuRecordField{.name = "camera_position", .type = GpuFieldType::FLOAT_3, .offset = 288, .description = "camera position"},
    GpuRecordField{.name = "near_plane", .type = GpuFieldType::FLOAT, .offset = 300, .description = "near plane distance"},
    GpuRecordField{.name = "camera_forward", .type = GpuFieldType::FLOAT_3, .offset = 304, .description = "unit viewing direction"},
    GpuRecordField{.name = "cluster_scale", .type = GpuFieldType::FLOAT, .offset = 316, .description = "slices per unit of log(depth)"},
    GpuRecordField{.name = "width", .offset = 320, .description = "render extent's width (the images' corner the passes work in)"},
    GpuRecordField{.name = "height", .offset = 324, .description = "render extent's height"},
    GpuRecordField{.name = "hierarchical_depth_levels", .offset = 328, .description = "levels of the hierarchical depth"},
    GpuRecordField{.name = "debug_view", .offset = 332, .description = "DebugView"},
    GpuRecordField{.name = "ambient", .type = GpuFieldType::FLOAT_3, .offset = 336, .description = "uniform ambient radiance"},
    GpuRecordField{.name = "exposure", .type = GpuFieldType::FLOAT, .offset = 348, .description = "exposure"},
    GpuRecordField{.name = "background", .type = GpuFieldType::FLOAT_3, .offset = 352, .description = "background radiance"},
    GpuRecordField{.name = "frame", .offset = 364, .description = "frame, low 32 bits"},
    GpuRecordField{.name = "flags", .offset = 368, .description = "GPU_VIEW_* bits"},
    GpuRecordField{.name = "culling", .offset = 372, .description = "CullingMode"},
    GpuRecordField{.name = "instance_slots", .offset = 376, .description = "instance slots in use"},
    GpuRecordField{.name = "light_slots", .offset = 380, .description = "light slots in use"},
    GpuRecordField{.name = "cluster_near", .type = GpuFieldType::FLOAT, .offset = 384, .description = "first slice's near depth"},
    GpuRecordField{.name = "cluster_far", .type = GpuFieldType::FLOAT, .offset = 388, .description = "last slice's far depth"},
    GpuRecordField{.name = "tile_columns", .offset = 392, .description = "classification tiles across"},
    GpuRecordField{.name = "tile_rows", .offset = 396, .description = "classification tiles down"},
    GpuRecordField{.name = "planet_camera", .type = GpuFieldType::FLOAT_3, .offset = 400, .description = "camera from the planet's center (km)"},
    GpuRecordField{.name = "reflection_probes", .offset = 412, .description = "reflection probe slots in use"},
    GpuRecordField{.name = "virtual_texture_table", .offset = 416, .description = "storage index of the virtual textures' page table (NO_TEXTURE: none)"},
    GpuRecordField{.name = "virtual_texture_sets", .offset = 420, .description = "storage index of the virtual textures' UDIM set table (NO_TEXTURE: none)"},
    GpuRecordField{.name = "runtime_virtual_texture_table", .offset = 424,
                   .description = "storage index of the runtime virtual textures' page table (NO_TEXTURE: none)"},
    GpuRecordField{.name = "camera_right", .type = GpuFieldType::FLOAT_3, .offset = 428, .description = "the camera's right axis (screen +x)"},
    GpuRecordField{.name = "ambient_occlusion_radius", .type = GpuFieldType::FLOAT, .offset = 440, .description = "ambient occlusion's radius (m)"},
    GpuRecordField{.name = "camera_down", .type = GpuFieldType::FLOAT_3, .offset = 444, .description = "the camera's downward axis (screen +y)"},
    GpuRecordField{.name = "jitter_x", .type = GpuFieldType::FLOAT, .offset = 456, .description = "this frame's jitter in render pixels (x)"},
    GpuRecordField{.name = "jitter_y", .type = GpuFieldType::FLOAT, .offset = 460, .description = "this frame's jitter in render pixels (y)"},
};

inline constexpr std::array ATMOSPHERE_FIELDS{
    GpuRecordField{.name = "bottom_radius", .type = GpuFieldType::FLOAT, .offset = 0, .description = "planet radius (km)"},
    GpuRecordField{.name = "top_radius", .type = GpuFieldType::FLOAT, .offset = 4, .description = "atmosphere's top (km)"},
    GpuRecordField{.name = "rayleigh_scale_height", .type = GpuFieldType::FLOAT, .offset = 8, .description = "Rayleigh scale height (km)"},
    GpuRecordField{.name = "mie_scale_height", .type = GpuFieldType::FLOAT, .offset = 12, .description = "Mie scale height (km)"},
    GpuRecordField{.name = "rayleigh_scattering", .type = GpuFieldType::FLOAT_3, .offset = 16, .description = "Rayleigh scattering (/km)"},
    GpuRecordField{.name = "mie_anisotropy", .type = GpuFieldType::FLOAT, .offset = 28, .description = "Mie phase g"},
    GpuRecordField{.name = "mie_scattering", .type = GpuFieldType::FLOAT_3, .offset = 32, .description = "Mie scattering (/km)"},
    GpuRecordField{.name = "ozone_center", .type = GpuFieldType::FLOAT, .offset = 44, .description = "ozone peak altitude (km)"},
    GpuRecordField{.name = "mie_absorption", .type = GpuFieldType::FLOAT_3, .offset = 48, .description = "Mie absorption (/km)"},
    GpuRecordField{.name = "ozone_half_width", .type = GpuFieldType::FLOAT, .offset = 60, .description = "ozone layer half width (km)"},
    GpuRecordField{.name = "ozone_absorption", .type = GpuFieldType::FLOAT_3, .offset = 64, .description = "ozone absorption (/km)"},
    GpuRecordField{.name = "multiple_scattering_factor", .type = GpuFieldType::FLOAT, .offset = 76, .description = "multiple-scattering scale"},
    GpuRecordField{.name = "ground_albedo", .type = GpuFieldType::FLOAT_3, .offset = 80, .description = "ground albedo"},
    GpuRecordField{.name = "sun_light", .offset = 92, .description = "the sun's light slot (NO_LIGHT: none)"},
    GpuRecordField{.name = "sun_direction", .type = GpuFieldType::FLOAT_3, .offset = 96, .description = "toward the sun"},
    GpuRecordField{.name = "sun_angular_radius", .type = GpuFieldType::FLOAT, .offset = 108, .description = "sun disk radius (radians)"},
    GpuRecordField{.name = "sun_illuminance", .type = GpuFieldType::FLOAT_3, .offset = 112, .description = "sun color × lux above the air"},
    GpuRecordField{.name = "flags", .offset = 124, .description = "GPU_SKY_* bits"},
    GpuRecordField{.name = "constant_environment", .type = GpuFieldType::FLOAT_3, .offset = 128, .description = "constant environment radiance"},
    GpuRecordField{.name = "environment_intensity", .type = GpuFieldType::FLOAT, .offset = 140, .description = "environment lighting scale"},
};

inline constexpr std::array REFLECTION_PROBE_FIELDS{
    GpuRecordField{.name = "position", .type = GpuFieldType::FLOAT_3, .offset = 0, .description = "capture point"},
    GpuRecordField{.name = "layer", .offset = 12, .description = "cube in the probes' array"},
    GpuRecordField{.name = "influence_minimum", .type = GpuFieldType::FLOAT_3, .offset = 16, .description = "lit box's smallest corner"},
    GpuRecordField{.name = "blend_distance", .type = GpuFieldType::FLOAT, .offset = 28, .description = "weight's fade distance"},
    GpuRecordField{.name = "influence_maximum", .type = GpuFieldType::FLOAT_3, .offset = 32, .description = "lit box's largest corner"},
    GpuRecordField{.name = "intensity", .type = GpuFieldType::FLOAT, .offset = 44, .description = "radiance scale"},
    GpuRecordField{.name = "parallax_minimum", .type = GpuFieldType::FLOAT_3, .offset = 48, .description = "parallax box's smallest corner"},
    GpuRecordField{.name = "flags", .offset = 60, .description = "GPU_PROBE_* bits"},
    GpuRecordField{.name = "parallax_maximum", .type = GpuFieldType::FLOAT_3, .offset = 64, .description = "parallax box's largest corner"},
};

inline constexpr std::array PROBE_VOLUME_FIELDS{
    GpuRecordField{.name = "origin", .type = GpuFieldType::FLOAT_3, .offset = 0, .description = "first probe"},
    GpuRecordField{.name = "first_probe", .offset = 12, .description = "first probe among every volume's"},
    GpuRecordField{.name = "spacing", .type = GpuFieldType::FLOAT_3, .offset = 16, .description = "meters between probes"},
    GpuRecordField{.name = "rays", .offset = 28, .description = "rays a probe traces"},
    GpuRecordField{.name = "count_x", .offset = 32, .description = "probes along x"},
    GpuRecordField{.name = "count_y", .offset = 36, .description = "probes along y"},
    GpuRecordField{.name = "count_z", .offset = 40, .description = "probes along z"},
    GpuRecordField{.name = "flags", .offset = 44, .description = "GPU_PROBE_VOLUME_* bits"},
    GpuRecordField{.name = "hysteresis", .type = GpuFieldType::FLOAT, .offset = 48, .description = "share of the last value kept"},
    GpuRecordField{.name = "normal_bias", .type = GpuFieldType::FLOAT, .offset = 52, .description = "lookup offset along the normal"},
    GpuRecordField{.name = "view_bias", .type = GpuFieldType::FLOAT, .offset = 56, .description = "lookup offset toward the camera"},
    GpuRecordField{.name = "intensity", .type = GpuFieldType::FLOAT, .offset = 60, .description = "irradiance scale"},
    GpuRecordField{.name = "environment", .type = GpuFieldType::FLOAT_3, .offset = 64, .description = "radiance of rays leaving the scene"},
    GpuRecordField{.name = "maximum_distance", .type = GpuFieldType::FLOAT, .offset = 76, .description = "distances kept up to this"},
    GpuRecordField{.name = "rotation", .type = GpuFieldType::FLOAT_4, .offset = 80, .description = "the frame's ray rotation"},
};

inline constexpr std::array LIGHT_FIELDS{
    GpuRecordField{.name = "position", .type = GpuFieldType::FLOAT_3, .offset = 0, .description = "center"},
    GpuRecordField{.name = "range", .type = GpuFieldType::FLOAT, .offset = 12, .description = "falloff's end"},
    GpuRecordField{.name = "direction", .type = GpuFieldType::FLOAT_3, .offset = 16, .description = "direction its light travels"},
    GpuRecordField{.name = "kind", .offset = 28, .shift = 0, .bits = 8, .description = "LightKind"},
    GpuRecordField{.name = "intensity", .type = GpuFieldType::FLOAT_3, .offset = 32, .description = "color × intensity (lux, candela or nits)"},
    GpuRecordField{.name = "radius", .type = GpuFieldType::FLOAT, .offset = 44, .description = "radius (directional: angular radius)"},
    GpuRecordField{.name = "spot_scale", .type = GpuFieldType::FLOAT, .offset = 48, .description = "spot falloff scale"},
    GpuRecordField{.name = "spot_offset", .type = GpuFieldType::FLOAT, .offset = 52, .description = "spot falloff offset"},
    GpuRecordField{.name = "ies_profile", .offset = 56, .description = "photometric profile slot (NO_IES_PROFILE: none)"},
    GpuRecordField{.name = "axis", .type = GpuFieldType::FLOAT_3, .offset = 64, .description = "tube length, rectangle width, IES 0°"},
    GpuRecordField{.name = "half_length", .type = GpuFieldType::FLOAT, .offset = 76, .description = "tube half length, rectangle half width"},
    GpuRecordField{.name = "half_height", .type = GpuFieldType::FLOAT, .offset = 80, .description = "rectangle half height"},
};

inline constexpr GpuRecordLayout VERTEX{.name = "renderer_vertex", .bytes = sizeof(GpuVertex), .fields = VERTEX_FIELDS, .description = "A vertex of the geometry pool"};
inline constexpr GpuRecordLayout MESH{.name = "renderer_mesh", .bytes = sizeof(GpuMesh), .fields = MESH_FIELDS, .description = "A mesh's record"};
inline constexpr GpuRecordLayout GEOMETRY_CLUSTER{.name = "renderer_geometry_cluster", .bytes = sizeof(GpuGeometryCluster), .fields = GEOMETRY_CLUSTER_FIELDS,
                                                  .description = "A cluster of virtualized geometry a selection chose"};
inline constexpr GpuRecordLayout TEXTURE_SLOT{.name = "renderer_texture_slot", .bytes = sizeof(GpuTextureSlot), .fields = TEXTURE_SLOT_FIELDS,
                                              .description = "A material's texture slot"};
inline constexpr GpuRecordLayout MATERIAL{.name = "renderer_material", .bytes = sizeof(GpuMaterial), .fields = MATERIAL_FIELDS,
                                          .description = "A material's record (texture slots from GFX_RENDERER_MATERIAL_TEXTURES_WORD)"};
inline constexpr GpuRecordLayout MATERIAL_EXTENSION{.name = "renderer_material_extension", .bytes = sizeof(GpuMaterialExtension),
                                                    .fields = MATERIAL_EXTENSION_FIELDS,
                                                    .description = "A material's extension block (texture slots from GFX_RENDERER_MATERIAL_EXTENSION_TEXTURES_WORD)"};
inline constexpr GpuRecordLayout INSTANCE{.name = "renderer_instance", .bytes = sizeof(GpuInstance), .fields = INSTANCE_FIELDS, .description = "An instance's record"};
inline constexpr GpuRecordLayout VIEW{.name = "renderer_view", .bytes = sizeof(GpuView), .fields = VIEW_FIELDS, .description = "A view's constants"};
inline constexpr GpuRecordLayout LIGHT{.name = "renderer_light", .bytes = sizeof(GpuLight), .fields = LIGHT_FIELDS, .description = "A light's record"};
inline constexpr GpuRecordLayout ATMOSPHERE{.name = "renderer_atmosphere", .bytes = sizeof(GpuAtmosphere), .fields = ATMOSPHERE_FIELDS,
                                            .description = "The sky's record (after the views' constants)"};
inline constexpr GpuRecordLayout REFLECTION_PROBE{.name = "renderer_reflection_probe", .bytes = sizeof(GpuReflectionProbe), .fields = REFLECTION_PROBE_FIELDS,
                                                  .description = "A reflection probe's record"};
inline constexpr GpuRecordLayout PROBE_VOLUME{.name = "renderer_probe_volume", .bytes = sizeof(GpuProbeVolume), .fields = PROBE_VOLUME_FIELDS,
                                              .description = "A probe volume's record"};

inline constexpr std::array SHADOW_FIELDS{
    GpuRecordField{.name = "flags", .offset = 0, .description = "GPU_SHADOW_* bits"},
    GpuRecordField{.name = "light", .offset = 4, .description = "the shadowed light's slot"},
    GpuRecordField{.name = "cascades", .offset = 8, .description = "cascades in use"},
    GpuRecordField{.name = "resolution", .offset = 12, .description = "texels across a cascade"},
    GpuRecordField{.name = "depth_bias", .type = GpuFieldType::FLOAT, .offset = 16, .description = "toward the light (texels)"},
    GpuRecordField{.name = "normal_bias", .type = GpuFieldType::FLOAT, .offset = 20, .description = "along the normal (texels)"},
    GpuRecordField{.name = "filter_radius", .type = GpuFieldType::FLOAT, .offset = 24, .description = "filter radius (texels)"},
    GpuRecordField{.name = "cascade_blend", .type = GpuFieldType::FLOAT, .offset = 28, .description = "fade into the next cascade (share of the radius)"},
    GpuRecordField{.name = "light_direction", .type = GpuFieldType::FLOAT_3, .offset = 32, .description = "unit direction toward the light"},
    GpuRecordField{.name = "contact_length", .type = GpuFieldType::FLOAT, .offset = 44, .description = "contact shadows' length (m)"},
};

inline constexpr std::array SHADOW_CASCADE_FIELDS{
    GpuRecordField{.name = "view_projection_0", .type = GpuFieldType::FLOAT_4, .offset = 0, .description = "to clip space, column 0"},
    GpuRecordField{.name = "view_projection_1", .type = GpuFieldType::FLOAT_4, .offset = 16, .description = "column 1"},
    GpuRecordField{.name = "view_projection_2", .type = GpuFieldType::FLOAT_4, .offset = 32, .description = "column 2"},
    GpuRecordField{.name = "view_projection_3", .type = GpuFieldType::FLOAT_4, .offset = 48, .description = "column 3"},
    GpuRecordField{.name = "center", .type = GpuFieldType::FLOAT_3, .offset = 64, .description = "covered sphere's center"},
    GpuRecordField{.name = "radius", .type = GpuFieldType::FLOAT, .offset = 76, .description = "covered sphere's radius"},
    GpuRecordField{.name = "texel_size", .type = GpuFieldType::FLOAT, .offset = 80, .description = "meters per texel"},
    GpuRecordField{.name = "depth_scale", .type = GpuFieldType::FLOAT, .offset = 84, .description = "clip depth per meter toward the light"},
};

inline constexpr std::array VIRTUAL_SHADOW_FIELDS{
    GpuRecordField{.name = "right", .type = GpuFieldType::FLOAT_3, .offset = 0, .description = "the light plane's first axis"},
    GpuRecordField{.name = "levels", .offset = 12, .description = "levels in use"},
    GpuRecordField{.name = "down", .type = GpuFieldType::FLOAT_3, .offset = 16, .description = "the light plane's second axis"},
    GpuRecordField{.name = "first_radius", .type = GpuFieldType::FLOAT, .offset = 28, .description = "half extent of the finest level (m)"},
    GpuRecordField{.name = "frame", .offset = 32, .description = "this frame's number"},
    GpuRecordField{.name = "invalidations", .offset = 36, .description = "changed instances' spheres this frame"},
    GpuRecordField{.name = "flags", .offset = 40, .description = "GPU_VIRTUAL_RESET"},
    GpuRecordField{.name = "retain_frames", .offset = 44, .description = "frames an unneeded page keeps its physical page"},
};

inline constexpr std::array VIRTUAL_SHADOW_LEVEL_FIELDS{
    GpuRecordField{.name = "origin", .type = GpuFieldType::FLOAT_2, .offset = 0, .description = "window's first corner (right, down)"},
    GpuRecordField{.name = "depth_center", .type = GpuFieldType::FLOAT, .offset = 8, .description = "depth range's center along the light"},
    GpuRecordField{.name = "depth_scale", .type = GpuFieldType::FLOAT, .offset = 12, .description = "depth per meter toward the light"},
    GpuRecordField{.name = "texel_size", .type = GpuFieldType::FLOAT, .offset = 16, .description = "meters per virtual texel"},
    GpuRecordField{.name = "inverse_texel_size", .type = GpuFieldType::FLOAT, .offset = 20, .description = "virtual texels per meter"},
    GpuRecordField{.name = "first_page_x", .offset = 24, .description = "window's first page (x, two's complement)"},
    GpuRecordField{.name = "first_page_y", .offset = 28, .description = "window's first page (y, two's complement)"},
    GpuRecordField{.name = "flags", .offset = 32, .description = "GPU_VIRTUAL_LEVEL_RESET"},
    GpuRecordField{.name = "radius", .type = GpuFieldType::FLOAT, .offset = 36, .description = "half extent of the window (m)"},
};

inline constexpr GpuRecordLayout VIRTUAL_SHADOW{.name = "renderer_virtual_shadow", .bytes = sizeof(GpuVirtualShadow), .fields = VIRTUAL_SHADOW_FIELDS,
                                                .description = "The virtual shadow map's record (after the cascades')"};
inline constexpr GpuRecordLayout VIRTUAL_SHADOW_LEVEL{.name = "renderer_virtual_shadow_level", .bytes = sizeof(GpuVirtualShadowLevel),
                                                      .fields = VIRTUAL_SHADOW_LEVEL_FIELDS,
                                                      .description = "A virtual shadow map level's record (after the virtual shadow map's)"};

inline constexpr GpuRecordLayout SHADOW{.name = "renderer_shadow", .bytes = sizeof(GpuShadow), .fields = SHADOW_FIELDS,
                                        .description = "The shadows' record (after the reflection probes')"};
inline constexpr GpuRecordLayout SHADOW_CASCADE{.name = "renderer_shadow_cascade", .bytes = sizeof(GpuShadowCascade), .fields = SHADOW_CASCADE_FIELDS,
                                                .description = "A shadow cascade's record (after the shadows' record)"};

/// @brief Every record, in the order the GLSL declares them.
inline constexpr std::array ALL{VERTEX, MESH, GEOMETRY_CLUSTER, TEXTURE_SLOT, MATERIAL, MATERIAL_EXTENSION, INSTANCE, VIEW, LIGHT, ATMOSPHERE, REFLECTION_PROBE, PROBE_VOLUME, SHADOW, SHADOW_CASCADE,
                                VIRTUAL_SHADOW, VIRTUAL_SHADOW_LEVEL};

/// @brief A field's name and the byte offset of the C++ member it mirrors.
struct MemberOffset
{
    std::string_view name{};
    std::size_t offset = 0;
};

/// @brief Whether @p layout is consistent and each named field sits at its member's offset.
template<std::size_t COUNT>
[[nodiscard]] consteval auto
mirrors(const GpuRecordLayout& layout,
        const std::array<MemberOffset, COUNT>& members) -> bool
{
    if (!layout.valid() || layout.fields.size() != COUNT)
    {
        return false;
    }
    for (const MemberOffset& member : members)
    {
        if (layout.field(member.name).byte_offset() != member.offset)
        {
            return false;
        }
    }
    return true;
}

// Each layout against its C++ structure: a field moved on one side and not the other does not compile.
static_assert(mirrors(VERTEX, std::array{MemberOffset{"position", offsetof(GpuVertex, position)}, MemberOffset{"normal", offsetof(GpuVertex, normal)},
                                         MemberOffset{"tangent", offsetof(GpuVertex, tangent)}, MemberOffset{"uv", offsetof(GpuVertex, uv)}}));
static_assert(mirrors(MESH, std::array{MemberOffset{"first_index", offsetof(GpuMesh, first_index)}, MemberOffset{"index_count", offsetof(GpuMesh, index_count)},
                                       MemberOffset{"first_vertex", offsetof(GpuMesh, first_vertex)}, MemberOffset{"vertex_count", offsetof(GpuMesh, vertex_count)},
                                       MemberOffset{"center", offsetof(GpuMesh, center)}, MemberOffset{"radius", offsetof(GpuMesh, radius)},
                                       MemberOffset{"box_minimum", offsetof(GpuMesh, box_minimum)}, MemberOffset{"box_maximum", offsetof(GpuMesh, box_maximum)},
                                       MemberOffset{"flags", offsetof(GpuMesh, flags)}, MemberOffset{"virtualized_mesh", offsetof(GpuMesh, flags) + 1},
                                       MemberOffset{"virtualized_geometry", offsetof(GpuMesh, virtualized_geometry)}}));
static_assert(mirrors(GEOMETRY_CLUSTER, std::array{MemberOffset{"instance", offsetof(GpuGeometryCluster, instance)},
                                                   MemberOffset{"vertex_buffer", offsetof(GpuGeometryCluster, vertex_buffer)},
                                                   MemberOffset{"vertices_word", offsetof(GpuGeometryCluster, vertices_word)},
                                                   MemberOffset{"triangles_word", offsetof(GpuGeometryCluster, triangles_word)},
                                                   MemberOffset{"triangles", offsetof(GpuGeometryCluster, counts)},
                                                   MemberOffset{"vertices", offsetof(GpuGeometryCluster, counts) + 1},
                                                   MemberOffset{"stride", offsetof(GpuGeometryCluster, counts) + 2},
                                                   MemberOffset{"has_normal", offsetof(GpuGeometryCluster, counts) + 2},
                                                   MemberOffset{"has_uv", offsetof(GpuGeometryCluster, counts) + 2},
                                                   MemberOffset{"level", offsetof(GpuGeometryCluster, counts) + 3},
                                                   MemberOffset{"cone", offsetof(GpuGeometryCluster, cone)},
                                                   MemberOffset{"identity", offsetof(GpuGeometryCluster, identity)},
                                                   MemberOffset{"phase", offsetof(GpuGeometryCluster, phase)},
                                                   MemberOffset{"center", offsetof(GpuGeometryCluster, center)},
                                                   MemberOffset{"radius", offsetof(GpuGeometryCluster, radius)}}));
static_assert(mirrors(TEXTURE_SLOT, std::array{MemberOffset{"image_index", offsetof(GpuTextureSlot, image_index)},
                                               MemberOffset{"sampler_index", offsetof(GpuTextureSlot, sampler_index)},
                                               MemberOffset{"transform_u", offsetof(GpuTextureSlot, transform_u)},
                                               MemberOffset{"transform_v", offsetof(GpuTextureSlot, transform_v)}}));
static_assert(mirrors(MATERIAL, std::array{MemberOffset{"base_color", offsetof(GpuMaterial, base_color)}, MemberOffset{"emissive", offsetof(GpuMaterial, emissive)},
                                           MemberOffset{"alpha_cutoff", offsetof(GpuMaterial, alpha_cutoff)}, MemberOffset{"metallic", offsetof(GpuMaterial, metallic)},
                                           MemberOffset{"roughness", offsetof(GpuMaterial, roughness)}, MemberOffset{"normal_scale", offsetof(GpuMaterial, normal_scale)},
                                           MemberOffset{"occlusion_strength", offsetof(GpuMaterial, occlusion_strength)},
                                           MemberOffset{"dielectric_f0", offsetof(GpuMaterial, dielectric_f0)},
                                           MemberOffset{"dielectric_f90", offsetof(GpuMaterial, dielectric_f90)},
                                           MemberOffset{"shading_model", offsetof(GpuMaterial, flags)}, MemberOffset{"alpha_mode", offsetof(GpuMaterial, flags) + 1},
                                           MemberOffset{"double_sided", offsetof(GpuMaterial, flags) + 2},
                                           MemberOffset{"world_mapped", offsetof(GpuMaterial, flags) + 2},
                                           MemberOffset{"extensions", offsetof(GpuMaterial, flags) + 2}, MemberOffset{"ior", offsetof(GpuMaterial, ior)},
                                           MemberOffset{"specular_factor", offsetof(GpuMaterial, specular_factor)}}));
static_assert(mirrors(MATERIAL_EXTENSION, std::array{MemberOffset{"specular_color", offsetof(GpuMaterialExtension, specular_color)},
                                                     MemberOffset{"specular_reflectance", offsetof(GpuMaterialExtension, specular_reflectance)},
                                                     MemberOffset{"clearcoat", offsetof(GpuMaterialExtension, clearcoat)},
                                                     MemberOffset{"clearcoat_roughness", offsetof(GpuMaterialExtension, clearcoat_roughness)},
                                                     MemberOffset{"clearcoat_normal_scale", offsetof(GpuMaterialExtension, clearcoat_normal_scale)},
                                                     MemberOffset{"sheen_roughness", offsetof(GpuMaterialExtension, sheen_roughness)},
                                                     MemberOffset{"sheen_color", offsetof(GpuMaterialExtension, sheen_color)},
                                                     MemberOffset{"anisotropy", offsetof(GpuMaterialExtension, anisotropy)},
                                                     MemberOffset{"anisotropy_cosine", offsetof(GpuMaterialExtension, anisotropy_cosine)},
                                                     MemberOffset{"anisotropy_sine", offsetof(GpuMaterialExtension, anisotropy_sine)},
                                                     MemberOffset{"iridescence", offsetof(GpuMaterialExtension, iridescence)},
                                                     MemberOffset{"iridescence_ior", offsetof(GpuMaterialExtension, iridescence_ior)},
                                                     MemberOffset{"iridescence_thickness_minimum", offsetof(GpuMaterialExtension, iridescence_thickness_minimum)},
                                                     MemberOffset{"iridescence_thickness_maximum", offsetof(GpuMaterialExtension, iridescence_thickness_maximum)},
                                                     MemberOffset{"transmission", offsetof(GpuMaterialExtension, transmission)},
                                                     MemberOffset{"thickness", offsetof(GpuMaterialExtension, thickness)},
                                                     MemberOffset{"attenuation_distance", offsetof(GpuMaterialExtension, attenuation_distance)},
                                                     MemberOffset{"attenuation_color", offsetof(GpuMaterialExtension, attenuation_color)},
                                                     MemberOffset{"dispersion", offsetof(GpuMaterialExtension, dispersion)}}));
static_assert(mirrors(INSTANCE, std::array{MemberOffset{"model_0", offsetof(GpuInstance, model)}, MemberOffset{"model_1", offsetof(GpuInstance, model) + 16},
                                           MemberOffset{"model_2", offsetof(GpuInstance, model) + 32},
                                           MemberOffset{"previous_model_0", offsetof(GpuInstance, previous_model)},
                                           MemberOffset{"previous_model_1", offsetof(GpuInstance, previous_model) + 16},
                                           MemberOffset{"previous_model_2", offsetof(GpuInstance, previous_model) + 32}, MemberOffset{"mesh", offsetof(GpuInstance, mesh)},
                                           MemberOffset{"material", offsetof(GpuInstance, material)}, MemberOffset{"flags", offsetof(GpuInstance, flags)},
                                           MemberOffset{"maximum_scale", offsetof(GpuInstance, maximum_scale)}}));
static_assert(mirrors(VIEW, std::array{MemberOffset{"view_projection_0", offsetof(GpuView, view_projection)},
                                       MemberOffset{"view_projection_1", offsetof(GpuView, view_projection) + 16},
                                       MemberOffset{"view_projection_2", offsetof(GpuView, view_projection) + 32},
                                       MemberOffset{"view_projection_3", offsetof(GpuView, view_projection) + 48},
                                       MemberOffset{"previous_view_projection_0", offsetof(GpuView, previous_view_projection)},
                                       MemberOffset{"previous_view_projection_1", offsetof(GpuView, previous_view_projection) + 16},
                                       MemberOffset{"previous_view_projection_2", offsetof(GpuView, previous_view_projection) + 32},
                                       MemberOffset{"previous_view_projection_3", offsetof(GpuView, previous_view_projection) + 48},
                                       MemberOffset{"inverse_view_projection_0", offsetof(GpuView, inverse_view_projection)},
                                       MemberOffset{"inverse_view_projection_1", offsetof(GpuView, inverse_view_projection) + 16},
                                       MemberOffset{"inverse_view_projection_2", offsetof(GpuView, inverse_view_projection) + 32},
                                       MemberOffset{"inverse_view_projection_3", offsetof(GpuView, inverse_view_projection) + 48},
                                       MemberOffset{"plane_0", offsetof(GpuView, planes)}, MemberOffset{"plane_1", offsetof(GpuView, planes) + 16},
                                       MemberOffset{"plane_2", offsetof(GpuView, planes) + 32}, MemberOffset{"plane_3", offsetof(GpuView, planes) + 48},
                                       MemberOffset{"plane_4", offsetof(GpuView, planes) + 64}, MemberOffset{"plane_5", offsetof(GpuView, planes) + 80},
                                       MemberOffset{"camera_position", offsetof(GpuView, camera_position)}, MemberOffset{"near_plane", offsetof(GpuView, near_plane)},
                                       MemberOffset{"camera_forward", offsetof(GpuView, camera_forward)}, MemberOffset{"cluster_scale", offsetof(GpuView, cluster_scale)},
                                       MemberOffset{"width", offsetof(GpuView, width)}, MemberOffset{"height", offsetof(GpuView, height)},
                                       MemberOffset{"hierarchical_depth_levels", offsetof(GpuView, hierarchical_depth_levels)},
                                       MemberOffset{"debug_view", offsetof(GpuView, debug_view)}, MemberOffset{"ambient", offsetof(GpuView, ambient)},
                                       MemberOffset{"exposure", offsetof(GpuView, exposure)}, MemberOffset{"background", offsetof(GpuView, background)},
                                       MemberOffset{"frame", offsetof(GpuView, frame)}, MemberOffset{"flags", offsetof(GpuView, flags)},
                                       MemberOffset{"culling", offsetof(GpuView, culling)}, MemberOffset{"instance_slots", offsetof(GpuView, instance_slots)},
                                       MemberOffset{"light_slots", offsetof(GpuView, light_slots)}, MemberOffset{"cluster_near", offsetof(GpuView, cluster_near)},
                                       MemberOffset{"cluster_far", offsetof(GpuView, cluster_far)}, MemberOffset{"tile_columns", offsetof(GpuView, tile_columns)},
                                       MemberOffset{"tile_rows", offsetof(GpuView, tile_rows)}, MemberOffset{"planet_camera", offsetof(GpuView, planet_camera)},
                                       MemberOffset{"reflection_probes", offsetof(GpuView, reflection_probes)},
                                       MemberOffset{"virtual_texture_table", offsetof(GpuView, virtual_texture_table)},
                                       MemberOffset{"virtual_texture_sets", offsetof(GpuView, virtual_texture_sets)},
                                       MemberOffset{"runtime_virtual_texture_table", offsetof(GpuView, runtime_virtual_texture_table)},
                                       MemberOffset{"camera_right", offsetof(GpuView, camera_right)},
                                       MemberOffset{"ambient_occlusion_radius", offsetof(GpuView, ambient_occlusion_radius)},
                                       MemberOffset{"camera_down", offsetof(GpuView, camera_down)},
                                       MemberOffset{"jitter_x", offsetof(GpuView, jitter_x)}, MemberOffset{"jitter_y", offsetof(GpuView, jitter_y)}}));
static_assert(mirrors(ATMOSPHERE, std::array{MemberOffset{"bottom_radius", offsetof(GpuAtmosphere, bottom_radius)},
                                             MemberOffset{"top_radius", offsetof(GpuAtmosphere, top_radius)},
                                             MemberOffset{"rayleigh_scale_height", offsetof(GpuAtmosphere, rayleigh_scale_height)},
                                             MemberOffset{"mie_scale_height", offsetof(GpuAtmosphere, mie_scale_height)},
                                             MemberOffset{"rayleigh_scattering", offsetof(GpuAtmosphere, rayleigh_scattering)},
                                             MemberOffset{"mie_anisotropy", offsetof(GpuAtmosphere, mie_anisotropy)},
                                             MemberOffset{"mie_scattering", offsetof(GpuAtmosphere, mie_scattering)},
                                             MemberOffset{"ozone_center", offsetof(GpuAtmosphere, ozone_center)},
                                             MemberOffset{"mie_absorption", offsetof(GpuAtmosphere, mie_absorption)},
                                             MemberOffset{"ozone_half_width", offsetof(GpuAtmosphere, ozone_half_width)},
                                             MemberOffset{"ozone_absorption", offsetof(GpuAtmosphere, ozone_absorption)},
                                             MemberOffset{"multiple_scattering_factor", offsetof(GpuAtmosphere, multiple_scattering_factor)},
                                             MemberOffset{"ground_albedo", offsetof(GpuAtmosphere, ground_albedo)},
                                             MemberOffset{"sun_light", offsetof(GpuAtmosphere, sun_light)},
                                             MemberOffset{"sun_direction", offsetof(GpuAtmosphere, sun_direction)},
                                             MemberOffset{"sun_angular_radius", offsetof(GpuAtmosphere, sun_angular_radius)},
                                             MemberOffset{"sun_illuminance", offsetof(GpuAtmosphere, sun_illuminance)},
                                             MemberOffset{"flags", offsetof(GpuAtmosphere, flags)},
                                             MemberOffset{"constant_environment", offsetof(GpuAtmosphere, constant_environment)},
                                             MemberOffset{"environment_intensity", offsetof(GpuAtmosphere, environment_intensity)}}));
static_assert(mirrors(PROBE_VOLUME, std::array{MemberOffset{"origin", offsetof(GpuProbeVolume, origin)},
                                               MemberOffset{"first_probe", offsetof(GpuProbeVolume, first_probe)},
                                               MemberOffset{"spacing", offsetof(GpuProbeVolume, spacing)},
                                               MemberOffset{"rays", offsetof(GpuProbeVolume, rays)},
                                               MemberOffset{"count_x", offsetof(GpuProbeVolume, count_x)},
                                               MemberOffset{"count_y", offsetof(GpuProbeVolume, count_y)},
                                               MemberOffset{"count_z", offsetof(GpuProbeVolume, count_z)},
                                               MemberOffset{"flags", offsetof(GpuProbeVolume, flags)},
                                               MemberOffset{"hysteresis", offsetof(GpuProbeVolume, hysteresis)},
                                               MemberOffset{"normal_bias", offsetof(GpuProbeVolume, normal_bias)},
                                               MemberOffset{"view_bias", offsetof(GpuProbeVolume, view_bias)},
                                               MemberOffset{"intensity", offsetof(GpuProbeVolume, intensity)},
                                               MemberOffset{"environment", offsetof(GpuProbeVolume, environment)},
                                               MemberOffset{"maximum_distance", offsetof(GpuProbeVolume, maximum_distance)},
                                               MemberOffset{"rotation", offsetof(GpuProbeVolume, rotation)}}));
static_assert(mirrors(REFLECTION_PROBE, std::array{MemberOffset{"position", offsetof(GpuReflectionProbe, position)},
                                                   MemberOffset{"layer", offsetof(GpuReflectionProbe, layer)},
                                                   MemberOffset{"influence_minimum", offsetof(GpuReflectionProbe, influence_minimum)},
                                                   MemberOffset{"blend_distance", offsetof(GpuReflectionProbe, blend_distance)},
                                                   MemberOffset{"influence_maximum", offsetof(GpuReflectionProbe, influence_maximum)},
                                                   MemberOffset{"intensity", offsetof(GpuReflectionProbe, intensity)},
                                                   MemberOffset{"parallax_minimum", offsetof(GpuReflectionProbe, parallax_minimum)},
                                                   MemberOffset{"flags", offsetof(GpuReflectionProbe, flags)},
                                                   MemberOffset{"parallax_maximum", offsetof(GpuReflectionProbe, parallax_maximum)}}));
static_assert(mirrors(SHADOW, std::array{MemberOffset{"flags", offsetof(GpuShadow, flags)}, MemberOffset{"light", offsetof(GpuShadow, light)},
                                         MemberOffset{"cascades", offsetof(GpuShadow, cascades)}, MemberOffset{"resolution", offsetof(GpuShadow, resolution)},
                                         MemberOffset{"depth_bias", offsetof(GpuShadow, depth_bias)}, MemberOffset{"normal_bias", offsetof(GpuShadow, normal_bias)},
                                         MemberOffset{"filter_radius", offsetof(GpuShadow, filter_radius)},
                                         MemberOffset{"cascade_blend", offsetof(GpuShadow, cascade_blend)},
                                         MemberOffset{"light_direction", offsetof(GpuShadow, light_direction)},
                                         MemberOffset{"contact_length", offsetof(GpuShadow, contact_length)}}));
static_assert(mirrors(SHADOW_CASCADE, std::array{MemberOffset{"view_projection_0", offsetof(GpuShadowCascade, view_projection)},
                                                 MemberOffset{"view_projection_1", offsetof(GpuShadowCascade, view_projection) + 16},
                                                 MemberOffset{"view_projection_2", offsetof(GpuShadowCascade, view_projection) + 32},
                                                 MemberOffset{"view_projection_3", offsetof(GpuShadowCascade, view_projection) + 48},
                                                 MemberOffset{"center", offsetof(GpuShadowCascade, center)},
                                                 MemberOffset{"radius", offsetof(GpuShadowCascade, radius)},
                                                 MemberOffset{"texel_size", offsetof(GpuShadowCascade, texel_size)},
                                                 MemberOffset{"depth_scale", offsetof(GpuShadowCascade, depth_scale)}}));
static_assert(mirrors(VIRTUAL_SHADOW, std::array{MemberOffset{"right", offsetof(GpuVirtualShadow, right)}, MemberOffset{"levels", offsetof(GpuVirtualShadow, levels)},
                                                 MemberOffset{"down", offsetof(GpuVirtualShadow, down)},
                                                 MemberOffset{"first_radius", offsetof(GpuVirtualShadow, first_radius)},
                                                 MemberOffset{"frame", offsetof(GpuVirtualShadow, frame)},
                                                 MemberOffset{"invalidations", offsetof(GpuVirtualShadow, invalidations)},
                                                 MemberOffset{"flags", offsetof(GpuVirtualShadow, flags)},
                                                 MemberOffset{"retain_frames", offsetof(GpuVirtualShadow, retain_frames)}}));
static_assert(mirrors(VIRTUAL_SHADOW_LEVEL, std::array{MemberOffset{"origin", offsetof(GpuVirtualShadowLevel, origin)},
                                                       MemberOffset{"depth_center", offsetof(GpuVirtualShadowLevel, depth_center)},
                                                       MemberOffset{"depth_scale", offsetof(GpuVirtualShadowLevel, depth_scale)},
                                                       MemberOffset{"texel_size", offsetof(GpuVirtualShadowLevel, texel_size)},
                                                       MemberOffset{"inverse_texel_size", offsetof(GpuVirtualShadowLevel, inverse_texel_size)},
                                                       MemberOffset{"first_page_x", offsetof(GpuVirtualShadowLevel, first_page_x)},
                                                       MemberOffset{"first_page_y", offsetof(GpuVirtualShadowLevel, first_page_y)},
                                                       MemberOffset{"flags", offsetof(GpuVirtualShadowLevel, flags)},
                                                       MemberOffset{"radius", offsetof(GpuVirtualShadowLevel, radius)}}));
static_assert(mirrors(LIGHT, std::array{MemberOffset{"position", offsetof(GpuLight, position)}, MemberOffset{"range", offsetof(GpuLight, range)},
                                        MemberOffset{"direction", offsetof(GpuLight, direction)}, MemberOffset{"kind", offsetof(GpuLight, kind)},
                                        MemberOffset{"intensity", offsetof(GpuLight, intensity)}, MemberOffset{"radius", offsetof(GpuLight, radius)},
                                        MemberOffset{"spot_scale", offsetof(GpuLight, spot_scale)}, MemberOffset{"spot_offset", offsetof(GpuLight, spot_offset)},
                                        MemberOffset{"ies_profile", offsetof(GpuLight, ies_profile)}, MemberOffset{"axis", offsetof(GpuLight, axis)},
                                        MemberOffset{"half_length", offsetof(GpuLight, half_length)}, MemberOffset{"half_height", offsetof(GpuLight, half_height)}}));

} // namespace records

// ===================================================================================================== packing

/// @brief @p normal (unit length) as an octahedral pair of snorm16 (x in the low half): what scene.glsl decodes.
[[nodiscard]] constexpr auto
pack_octahedral_normal(Vector3 normal) noexcept -> std::uint32_t
{
    const float sum = (normal.x < 0 ? -normal.x : normal.x) + (normal.y < 0 ? -normal.y : normal.y) + (normal.z < 0 ? -normal.z : normal.z);
    float x = sum > 0 ? normal.x / sum : 0.0F;
    float y = sum > 0 ? normal.y / sum : 0.0F;
    if (normal.z < 0)
    {
        const float folded_x = (1.0F - (y < 0 ? -y : y)) * (x >= 0 ? 1.0F : -1.0F);
        const float folded_y = (1.0F - (x < 0 ? -x : x)) * (y >= 0 ? 1.0F : -1.0F);
        x = folded_x;
        y = folded_y;
    }
    const auto snorm = [](float value) -> std::uint32_t
    {
        const float clamped = value < -1.0F ? -1.0F : value > 1.0F ? 1.0F : value;
        const float scaled = clamped * 32767.0F;
        const auto rounded = static_cast<std::int32_t>(scaled >= 0 ? scaled + 0.5F : scaled - 0.5F);
        return static_cast<std::uint32_t>(static_cast<std::uint16_t>(static_cast<std::int16_t>(rounded)));
    };
    return snorm(x) | (snorm(y) << 16U);
}

/// @brief The unit normal @p packed holds (pack_octahedral_normal's inverse, up to the snorm16 rounding).
[[nodiscard]] constexpr auto
unpack_octahedral_normal(std::uint32_t packed) noexcept -> Vector3
{
    const auto snorm = [](std::uint32_t bits) -> float
    {
        const float value = static_cast<float>(static_cast<std::int16_t>(static_cast<std::uint16_t>(bits))) / 32767.0F;
        return value < -1.0F ? -1.0F : value;
    };
    float x = snorm(packed & 0xFFFFU);
    float y = snorm(packed >> 16U);
    const float z = 1.0F - (x < 0 ? -x : x) - (y < 0 ? -y : y);
    if (z < 0)
    {
        const float unfolded_x = (1.0F - (y < 0 ? -y : y)) * (x >= 0 ? 1.0F : -1.0F);
        const float unfolded_y = (1.0F - (x < 0 ? -x : x)) * (y >= 0 ? 1.0F : -1.0F);
        x = unfolded_x;
        y = unfolded_y;
    }
    return normalized(Vector3{.x = x, .y = y, .z = z});
}

/// @brief The octahedral coordinates of @p direction (unit length), each in [−1, 1]: the lower hemisphere folded over the diagonals.
[[nodiscard]] constexpr auto
octahedral_coordinates(Vector3 direction) noexcept -> Vector2
{
    const float sum = (direction.x < 0 ? -direction.x : direction.x) + (direction.y < 0 ? -direction.y : direction.y) +
                      (direction.z < 0 ? -direction.z : direction.z);
    float x = sum > 0 ? direction.x / sum : 0.0F;
    float y = sum > 0 ? direction.y / sum : 0.0F;
    if (direction.z < 0)
    {
        const float folded_x = (1.0F - (y < 0 ? -y : y)) * (x >= 0 ? 1.0F : -1.0F);
        const float folded_y = (1.0F - (x < 0 ? -x : x)) * (y >= 0 ? 1.0F : -1.0F);
        x = folded_x;
        y = folded_y;
    }
    return {.x = x, .y = y};
}

/// @brief @p tangent (unit length) and the bitangent's sign (+1: bitangent = cross(normal, tangent), −1: its opposite) as
///        GpuVertex::tangent: octahedral, two snorm15 (x in bits 0–14, y in bits 15–29), bit 31 set for −1.
[[nodiscard]] constexpr auto
pack_octahedral_tangent(Vector3 tangent,
                        float sign) noexcept -> std::uint32_t
{
    const Vector2 coordinates = octahedral_coordinates(tangent);
    const auto snorm15 = [](float value) -> std::uint32_t
    {
        const float clamped = value < -1.0F ? -1.0F : value > 1.0F ? 1.0F : value;
        const float scaled = clamped * 16383.0F;
        const auto rounded = static_cast<std::int32_t>(scaled >= 0 ? scaled + 0.5F : scaled - 0.5F);
        return static_cast<std::uint32_t>(rounded) & 0x7FFFU;
    };
    return snorm15(coordinates.x) | (snorm15(coordinates.y) << 15U) | (sign < 0.0F ? 0x80000000U : 0U);
}

/// @brief The unit tangent and the bitangent's sign @p packed holds (pack_octahedral_tangent's inverse, up to the snorm15 rounding).
[[nodiscard]] constexpr auto
unpack_octahedral_tangent(std::uint32_t packed) noexcept -> std::pair<Vector3, float>
{
    const auto snorm15 = [](std::uint32_t bits) -> float
    {
        const std::int32_t value = (bits & 0x4000U) != 0 ? static_cast<std::int32_t>(bits) - 0x8000 : static_cast<std::int32_t>(bits);
        const float scaled = static_cast<float>(value) / 16383.0F;
        return scaled < -1.0F ? -1.0F : scaled;
    };
    float x = snorm15(packed & 0x7FFFU);
    float y = snorm15((packed >> 15U) & 0x7FFFU);
    const float z = 1.0F - (x < 0 ? -x : x) - (y < 0 ? -y : y);
    if (z < 0)
    {
        const float unfolded_x = (1.0F - (y < 0 ? -y : y)) * (x >= 0 ? 1.0F : -1.0F);
        const float unfolded_y = (1.0F - (x < 0 ? -x : x)) * (y >= 0 ? 1.0F : -1.0F);
        x = unfolded_x;
        y = unfolded_y;
    }
    return {normalized(Vector3{.x = x, .y = y, .z = z}), (packed & 0x80000000U) != 0 ? -1.0F : 1.0F};
}

/// @brief @p uv as two halves (u in the low half).
[[nodiscard]] inline auto
pack_half_pair(Vector2 uv) noexcept -> std::uint32_t
{
    const auto half = [](float value) { return static_cast<std::uint32_t>(std::bit_cast<std::uint16_t>(static_cast<std::float16_t>(value))); };
    return half(uv.x) | (half(uv.y) << 16U);
}

/// @brief The model matrix rows (GpuInstance::model) of @p transform relative to @p origin: the rotation and scale in double, then
///        each element rounded once.
[[nodiscard]] constexpr auto
model_rows(const InstanceTransform& transform,
           const WorldPoint& origin) noexcept -> std::array<float, 12>
{
    const double x = transform.rotation.x;
    const double y = transform.rotation.y;
    const double z = transform.rotation.z;
    const double w = transform.rotation.w;
    const std::array<std::array<double, 3>, 3> rotation{{{1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y)},
                                                        {2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x)},
                                                        {2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)}}};
    const std::array<double, 3> scale{transform.scale.x, transform.scale.y, transform.scale.z};
    const std::array<double, 3> offset{transform.translation.x - origin.x, transform.translation.y - origin.y, transform.translation.z - origin.z};
    std::array<float, 12> rows{};
    for (std::size_t row = 0; row < 3; ++row)
    {
        for (std::size_t column = 0; column < 3; ++column)
        {
            rows[row * 4 + column] = static_cast<float>(rotation[row][column] * scale[column]);
        }
        rows[row * 4 + 3] = static_cast<float>(offset[row]);
    }
    return rows;
}

/// @brief @p point (in the mesh's space) transformed by the model rows @p rows: what the shaders compute.
[[nodiscard]] constexpr auto
apply_model_rows(const std::array<float, 12>& rows,
                 Vector3 point) noexcept -> Vector3
{
    return {.x = rows[0] * point.x + rows[1] * point.y + rows[2] * point.z + rows[3],
            .y = rows[4] * point.x + rows[5] * point.y + rows[6] * point.z + rows[7],
            .z = rows[8] * point.x + rows[9] * point.y + rows[10] * point.z + rows[11]};
}

/// @brief The column-major array of @p matrix (GpuView::view_projection).
[[nodiscard]] constexpr auto
matrix_array(const Matrix4& matrix) noexcept -> std::array<float, 16>
{
    std::array<float, 16> values{};
    for (std::size_t column = 0; column < 4; ++column)
    {
        values[column * 4 + 0] = matrix.columns[column].x;
        values[column * 4 + 1] = matrix.columns[column].y;
        values[column * 4 + 2] = matrix.columns[column].z;
        values[column * 4 + 3] = matrix.columns[column].w;
    }
    return values;
}

/// @brief Levels of the hierarchical depth of an image of @p width × @p height: down to one texel (Vulkan's mip sizes, halved and
///        rounded down).
[[nodiscard]] constexpr auto
hierarchical_depth_levels(std::uint32_t width,
                          std::uint32_t height) noexcept -> std::uint32_t
{
    const std::uint32_t largest = width > height ? width : height;
    return largest == 0 ? 1U : static_cast<std::uint32_t>(std::bit_width(largest));
}

} // namespace gfx::renderer
