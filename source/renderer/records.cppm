/// @file records.cppm
/// @brief The renderer's GPU records, as the shaders read them (shaders/include/gfx/renderer/scene.glsl declares the same
///        words), the vertex packing, and positions in double precision for large worlds.
///
/// Every record is a whole number of 32-bit words, static_asserted against the word counts of gfx.renderer.enums, which a test
/// compares with the #defines of the GLSL include.
export module gfx.renderer:records;

import std;
import gfx.core.math;
import gfx.core.types;
import gfx.renderer.enums;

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
    std::uint32_t normal = 0;        ///< Unit normal, octahedral, two snorm16 (x low).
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
    std::uint32_t reserved0 = 0;             ///< Unused (0).
    std::array<float, 3> box_maximum{};      ///< Largest corner of the bounding box.
    std::uint32_t reserved1 = 0;             ///< Unused (0).
};

/// @brief A material's record (RENDERER_MATERIAL_WORDS words).
struct GpuMaterial
{
    std::array<float, 4> base_color{1.0F, 1.0F, 1.0F, 1.0F}; ///< Linear base color and opacity.
    std::array<float, 3> emissive{};                          ///< Emitted radiance (linear).
    float metallic = 0.0F;                                    ///< Metalness in [0, 1].
    float roughness = 0.5F;                                   ///< Perceptual roughness in [0, 1].
    std::uint32_t flags = 0;                                  ///< Unused (0); R5's material flags.
    std::array<std::uint32_t, 6> reserved{};                  ///< Unused (0).
};

/// @brief An instance's record (RENDERER_INSTANCE_WORDS words). The model matrices are relative to the frame's origin, three
///        rows of four (rotation × scale, then the translation in the last column).
struct GpuInstance
{
    std::array<float, 12> model{};          ///< This frame's model matrix (rows 0, 1, 2).
    std::array<float, 12> previous_model{}; ///< Last frame's model matrix, relative to this frame's origin.
    std::uint32_t mesh = 0;                 ///< The mesh's slot.
    std::uint32_t material = 0;             ///< The material's slot.
    std::uint32_t flags = 0;                ///< GPU_INSTANCE_LIVE, InstanceFlag bits shifted by 8.
    float maximum_scale = 1.0F;             ///< The largest scale factor (bounding sphere radius × it).
    std::array<std::uint32_t, 4> reserved{};///< Unused (0).
};

/// @brief A view's constants (RENDERER_VIEW_WORDS words), relative to the frame's origin.
struct GpuView
{
    std::array<float, 16> view_projection{};          ///< Column-major view-projection (reversed depth, [0, 1], +Y down).
    std::array<float, 16> previous_view_projection{}; ///< Last frame's, relative to this frame's origin.
    std::array<float, 24> planes{};                   ///< The six frustum planes (inward normal xyz, w): inside when dot(n, p) + w ≥ 0.
    std::array<float, 3> camera_position{};           ///< The camera's position.
    float near_plane = 0.0F;                          ///< Distance of the near plane.
    std::uint32_t width = 0;                          ///< Width of the view's images.
    std::uint32_t height = 0;                         ///< Height of the view's images.
    std::uint32_t hierarchical_depth_levels = 0;      ///< Levels of the hierarchical depth.
    std::uint32_t debug_view = 0;                     ///< DebugView.
    std::array<float, 3> light_direction{};           ///< Unit direction toward the preview light.
    float light_intensity = 0.0F;                     ///< Its intensity.
    std::array<float, 3> light_color{};               ///< Its color (linear).
    float ambient = 0.0F;                             ///< Uniform ambient light.
    std::array<float, 3> background{};                ///< Color where nothing is drawn (linear).
    float exposure = 1.0F;                            ///< Exposure applied before tonemapping.
    std::uint32_t frame = 0;                          ///< The frame (low 32 bits).
    std::uint32_t flags = 0;                          ///< GPU_VIEW_* bits.
    std::uint32_t culling = 0;                        ///< CullingMode.
    std::uint32_t instance_slots = 0;                 ///< Instance slots in use (the culling's invocations).
    std::array<std::uint32_t, 16> reserved{};         ///< Unused (0).
};

/// @brief GpuInstance::flags: the slot holds a live, drawable instance.
inline constexpr std::uint32_t GPU_INSTANCE_LIVE = 1U;

/// @brief GpuInstance::flags: where InstanceFlag bits start.
inline constexpr std::uint32_t GPU_INSTANCE_FLAG_SHIFT = 8U;

/// @brief GpuView::flags: last frame's visibility bits are valid (the first phase draws them).
inline constexpr std::uint32_t GPU_VIEW_HISTORY_VALID = 1U;

static_assert(sizeof(GpuVertex) == RENDERER_VERTEX_WORDS * 4);
static_assert(sizeof(GpuMesh) == RENDERER_MESH_WORDS * 4);
static_assert(sizeof(GpuMaterial) == RENDERER_MATERIAL_WORDS * 4);
static_assert(sizeof(GpuInstance) == RENDERER_INSTANCE_WORDS * 4);
static_assert(sizeof(GpuView) == RENDERER_VIEW_WORDS * 4);
static_assert(std::is_trivially_copyable_v<GpuInstance> && std::is_trivially_copyable_v<GpuView>);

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
