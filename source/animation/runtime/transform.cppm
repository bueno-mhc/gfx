/// @file transform.cppm
/// @brief Joint transforms: a joint's local transform as translation, rotation and non-uniform scale (glTF's TRS),
///        model-space transforms as 3×4 affine matrices (rows of the 4×4 matrix without its constant last row: 48 bytes,
///        the GPU palette layout), and local poses in SoA groups of SOA_JOINTS joints (each component of four joints in
///        one 128-bit register) for SIMD sampling and blending.
///
/// Conventions (core math's): right-handed, column vectors, Hamilton quaternions stored x, y, z, w. A local transform maps
/// a point p of the joint's space to its parent's: R (S p) + T. Model space = parent's model matrix × local matrix, which
/// keeps glTF's semantics under non-uniform scale (the product may shear).
///
/// The constexpr functions here compute in exactly the order of the SIMD kernels (pose_kernels.cpp) and of the GPU shaders
/// later, so that every path gives the same bits (the build disables floating-point contraction).
export module gfx.animation.runtime:transform;

import std;
import gfx.core.math;
import gfx.animation.enums;

export namespace gfx::animation
{

/// @brief A joint's index in its skeleton (parents precede children; NO_PARENT_JOINT for roots).
using JointIndex = std::uint16_t;

/// @brief A joint's local transform: translation, rotation (unit quaternion) and non-uniform scale.
struct JointTransform
{
    Vector3 translation{};                         ///< Where the joint's origin is in its parent's space.
    Quaternion rotation{};                         ///< Its orientation in its parent's space (unit length).
    Vector3 scale{.x = 1.0F, .y = 1.0F, .z = 1.0F}; ///< Along its own axes, before the rotation.

    /// @brief Equal components (exactly).
    [[nodiscard]] constexpr auto operator==(const JointTransform&) const noexcept -> bool = default;
};

/// @brief An affine transform as the three rows of its 4×4 matrix (the fourth is 0 0 0 1): row r holds the r-th
///        components of the three axes then of the translation. 48 bytes, the layout palettes are uploaded in.
struct alignas(16) AffineMatrix
{
    std::array<Vector4, 3> rows{Vector4{.x = 1.0F}, Vector4{.y = 1.0F}, Vector4{.z = 1.0F}}; ///< The identity by default.

    /// @brief Equal elements (exactly).
    [[nodiscard]] constexpr auto operator==(const AffineMatrix&) const noexcept -> bool = default;
};

/// @brief SOA_JOINTS joints' local transforms, each component in its own array of four (lane i = the group's joint i).
///        Lanes past a skeleton's last joint hold the identity.
struct alignas(16) SoaJointTransform
{
    std::array<float, SOA_JOINTS> translation_x{}; ///< Translations' x.
    std::array<float, SOA_JOINTS> translation_y{}; ///< Translations' y.
    std::array<float, SOA_JOINTS> translation_z{}; ///< Translations' z.
    std::array<float, SOA_JOINTS> rotation_x{};    ///< Rotations' i components.
    std::array<float, SOA_JOINTS> rotation_y{};    ///< Rotations' j components.
    std::array<float, SOA_JOINTS> rotation_z{};    ///< Rotations' k components.
    std::array<float, SOA_JOINTS> rotation_w{1.0F, 1.0F, 1.0F, 1.0F}; ///< Rotations' real components.
    std::array<float, SOA_JOINTS> scale_x{1.0F, 1.0F, 1.0F, 1.0F};    ///< Scales' x.
    std::array<float, SOA_JOINTS> scale_y{1.0F, 1.0F, 1.0F, 1.0F};    ///< Scales' y.
    std::array<float, SOA_JOINTS> scale_z{1.0F, 1.0F, 1.0F, 1.0F};    ///< Scales' z.

    /// @brief Equal components (exactly).
    [[nodiscard]] constexpr auto operator==(const SoaJointTransform&) const noexcept -> bool = default;
};

static_assert(sizeof(JointTransform) == 48, "JointTransform: translation (12 bytes, padded to the quaternion's 16), rotation, scale");
static_assert(sizeof(AffineMatrix) == 48 && alignof(AffineMatrix) == 16, "AffineMatrix is the 48-byte palette entry");
static_assert(sizeof(SoaJointTransform) == 10 * SOA_JOINTS * sizeof(float) && alignof(SoaJointTransform) == 16,
              "SoaJointTransform is ten lanes of four floats, as stored in .gfxanim files");

/// @brief SoA groups holding @p joint_count joints.
[[nodiscard]] constexpr auto
soa_group_count(std::uint32_t joint_count) noexcept -> std::uint32_t
{
    return (joint_count + SOA_JOINTS - 1) / SOA_JOINTS;
}

/// @brief Lane @p lane of @p group as a JointTransform.
[[nodiscard]] constexpr auto
soa_joint(const SoaJointTransform& group,
          std::uint32_t lane) noexcept -> JointTransform
{
    return {.translation = {.x = group.translation_x[lane], .y = group.translation_y[lane], .z = group.translation_z[lane]},
            .rotation = {.x = group.rotation_x[lane], .y = group.rotation_y[lane], .z = group.rotation_z[lane], .w = group.rotation_w[lane]},
            .scale = {.x = group.scale_x[lane], .y = group.scale_y[lane], .z = group.scale_z[lane]}};
}

/// @brief Writes @p transform into lane @p lane of @p group.
constexpr void
set_soa_joint(SoaJointTransform& group,
              std::uint32_t lane,
              const JointTransform& transform) noexcept
{
    group.translation_x[lane] = transform.translation.x;
    group.translation_y[lane] = transform.translation.y;
    group.translation_z[lane] = transform.translation.z;
    group.rotation_x[lane] = transform.rotation.x;
    group.rotation_y[lane] = transform.rotation.y;
    group.rotation_z[lane] = transform.rotation.z;
    group.rotation_w[lane] = transform.rotation.w;
    group.scale_x[lane] = transform.scale.x;
    group.scale_y[lane] = transform.scale.y;
    group.scale_z[lane] = transform.scale.z;
}

/// @brief The matrix of @p transform: rotation matrix of the quaternion, its columns scaled, the translation last.
///        Computed in the order of the SIMD kernel and of the shaders (same bits).
[[nodiscard]] constexpr auto
to_affine(const JointTransform& transform) noexcept -> AffineMatrix
{
    const Quaternion& rotation = transform.rotation;
    const float xx = rotation.x * rotation.x;
    const float yy = rotation.y * rotation.y;
    const float zz = rotation.z * rotation.z;
    const float xy = rotation.x * rotation.y;
    const float xz = rotation.x * rotation.z;
    const float yz = rotation.y * rotation.z;
    const float wx = rotation.w * rotation.x;
    const float wy = rotation.w * rotation.y;
    const float wz = rotation.w * rotation.z;
    const Vector3& scale = transform.scale;
    const Vector3& translation = transform.translation;
    return {.rows = {Vector4{.x = (1.0F - 2.0F * (yy + zz)) * scale.x, .y = 2.0F * (xy - wz) * scale.y, .z = 2.0F * (xz + wy) * scale.z,
                             .w = translation.x},
                     Vector4{.x = 2.0F * (xy + wz) * scale.x, .y = (1.0F - 2.0F * (xx + zz)) * scale.y, .z = 2.0F * (yz - wx) * scale.z,
                             .w = translation.y},
                     Vector4{.x = 2.0F * (xz - wy) * scale.x, .y = 2.0F * (yz + wx) * scale.y, .z = (1.0F - 2.0F * (xx + yy)) * scale.z,
                             .w = translation.z}}};
}

/// @brief @p first ∘ @p second: the transform applying @p second, then @p first (model = parent's model × local).
///        Computed in the order of the SIMD kernel (same bits): each row is Σ first[r][k] · second's row k, then the
///        translation added to the fourth element (and 0 to the others, as the kernel adds a vector).
[[nodiscard]] constexpr auto
multiply(const AffineMatrix& first,
         const AffineMatrix& second) noexcept -> AffineMatrix
{
    AffineMatrix result{};
    for (std::size_t row = 0; row < 3; ++row)
    {
        const Vector4& factors = first.rows[row];
        const auto element = [&](float second_0, float second_1, float second_2, float added) constexpr
        {
            float value = factors.x * second_0;
            value = value + factors.y * second_1;
            value = value + factors.z * second_2;
            return value + added;
        };
        result.rows[row] = {.x = element(second.rows[0].x, second.rows[1].x, second.rows[2].x, 0.0F),
                            .y = element(second.rows[0].y, second.rows[1].y, second.rows[2].y, 0.0F),
                            .z = element(second.rows[0].z, second.rows[1].z, second.rows[2].z, 0.0F),
                            .w = element(second.rows[0].w, second.rows[1].w, second.rows[2].w, factors.w)};
    }
    return result;
}

/// @brief @p point transformed by @p matrix (translated).
[[nodiscard]] constexpr auto
transform_point(const AffineMatrix& matrix,
                Vector3 point) noexcept -> Vector3
{
    const auto row = [&](const Vector4& values) constexpr { return values.x * point.x + values.y * point.y + values.z * point.z + values.w; };
    return {.x = row(matrix.rows[0]), .y = row(matrix.rows[1]), .z = row(matrix.rows[2])};
}

/// @brief @p vector transformed by @p matrix (not translated).
[[nodiscard]] constexpr auto
transform_vector(const AffineMatrix& matrix,
                 Vector3 vector) noexcept -> Vector3
{
    const auto row = [&](const Vector4& values) constexpr { return values.x * vector.x + values.y * vector.y + values.z * vector.z; };
    return {.x = row(matrix.rows[0]), .y = row(matrix.rows[1]), .z = row(matrix.rows[2])};
}

/// @brief Where @p matrix puts the origin.
[[nodiscard]] constexpr auto
translation_of(const AffineMatrix& matrix) noexcept -> Vector3
{
    return {.x = matrix.rows[0].w, .y = matrix.rows[1].w, .z = matrix.rows[2].w};
}

/// @brief The determinant of @p matrix's 3×3 part.
[[nodiscard]] constexpr auto
determinant(const AffineMatrix& matrix) noexcept -> float
{
    const Vector4& a = matrix.rows[0];
    const Vector4& b = matrix.rows[1];
    const Vector4& c = matrix.rows[2];
    return a.x * (b.y * c.z - b.z * c.y) - a.y * (b.x * c.z - b.z * c.x) + a.z * (b.x * c.y - b.y * c.x);
}

/// @brief The inverse of @p matrix (its 3×3 part must be invertible: a zero scale is not).
[[nodiscard]] constexpr auto
inverse(const AffineMatrix& matrix) noexcept -> AffineMatrix
{
    // The 3×3 part by cofactors, then the translation brought back through it.
    const Vector4& a = matrix.rows[0];
    const Vector4& b = matrix.rows[1];
    const Vector4& c = matrix.rows[2];
    const float factor = 1.0F / determinant(matrix);
    AffineMatrix result{};
    result.rows[0] = {.x = (b.y * c.z - b.z * c.y) * factor, .y = (a.z * c.y - a.y * c.z) * factor, .z = (a.y * b.z - a.z * b.y) * factor};
    result.rows[1] = {.x = (b.z * c.x - b.x * c.z) * factor, .y = (a.x * c.z - a.z * c.x) * factor, .z = (a.z * b.x - a.x * b.z) * factor};
    result.rows[2] = {.x = (b.x * c.y - b.y * c.x) * factor, .y = (a.y * c.x - a.x * c.y) * factor, .z = (a.x * b.y - a.y * b.x) * factor};
    const Vector3 moved = transform_vector(result, translation_of(matrix));
    result.rows[0].w = -moved.x;
    result.rows[1].w = -moved.y;
    result.rows[2].w = -moved.z;
    return result;
}

/// @brief @p matrix as core math's column-major 4×4 matrix.
[[nodiscard]] constexpr auto
to_matrix4(const AffineMatrix& matrix) noexcept -> Matrix4
{
    const std::array<Vector4, 3>& rows = matrix.rows;
    return {.columns = {Vector4{.x = rows[0].x, .y = rows[1].x, .z = rows[2].x}, Vector4{.x = rows[0].y, .y = rows[1].y, .z = rows[2].y},
                        Vector4{.x = rows[0].z, .y = rows[1].z, .z = rows[2].z},
                        Vector4{.x = rows[0].w, .y = rows[1].w, .z = rows[2].w, .w = 1.0F}}};
}

/// @brief Whether @p value is a finite float (comparisons only: usable in constant expressions).
[[nodiscard]] constexpr auto
is_finite(float value) noexcept -> bool
{
    return value == value && value <= std::numeric_limits<float>::max() && value >= -std::numeric_limits<float>::max();
}

/// @brief Whether every component of @p transform is finite and its rotation's squared length is within
///        ROTATION_LENGTH_TOLERANCE of 1.
[[nodiscard]] constexpr auto
is_valid_joint_transform(const JointTransform& transform) noexcept -> bool
{
    const std::array values{transform.translation.x, transform.translation.y, transform.translation.z, transform.rotation.x, transform.rotation.y,
                            transform.rotation.z, transform.rotation.w, transform.scale.x, transform.scale.y, transform.scale.z};
    if (!std::ranges::all_of(values, [](float value) { return is_finite(value); }))
    {
        return false;
    }
    const Quaternion& rotation = transform.rotation;
    const float length = rotation.x * rotation.x + rotation.y * rotation.y + rotation.z * rotation.z + rotation.w * rotation.w;
    return length >= 1.0F - ROTATION_LENGTH_TOLERANCE && length <= 1.0F + ROTATION_LENGTH_TOLERANCE;
}

} // namespace gfx::animation
