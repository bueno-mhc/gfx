/// @file skinning.cppm
/// @brief Skins and skinned meshes. A skin maps its palette (at most MAXIMUM_JOINTS entries) to a skeleton's joints with
///        inverse bind matrices; skinning_matrices() makes a palette (model × inverse bind). A mesh's vertex streams are
///        laid out for upload as they are: positions (3 floats), normals and tangents octahedral (32 bits each; the
///        tangent's handedness in its last bit), joints (8 bits, palette indices) and weights (16 bits, summing to exactly
///        65535) per influence (4 or 8), UVs and indices for drawing, and morph targets compiled to a list of (target,
///        deltas) per vertex. skin_vertices() is the CPU path and the reference of the GPU's: morph deltas added in list
///        order, then linear blend skinning in influence order — positions computed exactly as the GPU shader will.
export module gfx.animation.runtime:skinning;

import std;
import gfx.core.math;
import gfx.core.types;
import gfx.animation.enums;
import :transform;
import :skeleton;

export namespace gfx::animation
{

// ================================================================================================= Octahedral vectors

/// @brief A value of [-1, 1] as a signed 16-bit integer (rounded to nearest).
[[nodiscard]] constexpr auto
to_signed_normalized(float value) noexcept -> std::int16_t
{
    const float scaled = std::clamp(value, -1.0F, 1.0F) * 32767.0F;
    return static_cast<std::int16_t>(scaled >= 0.0F ? scaled + 0.5F : scaled - 0.5F);
}

/// @brief The octahedral projection of the direction @p direction (any length but 0): two components in [-1, 1].
[[nodiscard]] constexpr auto
octahedral(Vector3 direction) noexcept -> std::array<float, 2>
{
    const float sum = std::abs(direction.x) + std::abs(direction.y) + std::abs(direction.z);
    if (sum <= 0.0F)
    {
        return {0.0F, 0.0F};
    }
    float x = direction.x / sum;
    float y = direction.y / sum;
    if (direction.z < 0.0F)
    {
        const float folded_x = (1.0F - std::abs(y)) * (x >= 0.0F ? 1.0F : -1.0F);
        const float folded_y = (1.0F - std::abs(x)) * (y >= 0.0F ? 1.0F : -1.0F);
        x = folded_x;
        y = folded_y;
    }
    return {x, y};
}

/// @brief The direction of an octahedral projection (unit length).
[[nodiscard]] constexpr auto
from_octahedral(float x,
                float y) noexcept -> Vector3
{
    const float z = 1.0F - std::abs(x) - std::abs(y);
    if (z < 0.0F)
    {
        const float unfolded_x = (1.0F - std::abs(y)) * (x >= 0.0F ? 1.0F : -1.0F);
        const float unfolded_y = (1.0F - std::abs(x)) * (y >= 0.0F ? 1.0F : -1.0F);
        x = unfolded_x;
        y = unfolded_y;
    }
    return normalized(Vector3{.x = x, .y = y, .z = z});
}

/// @brief A direction in 32 bits: its octahedral projection as two signed 16-bit components (x low).
[[nodiscard]] constexpr auto
encode_direction(Vector3 direction) noexcept -> std::uint32_t
{
    const std::array<float, 2> projected = octahedral(direction);
    return static_cast<std::uint16_t>(to_signed_normalized(projected[0])) | (std::uint32_t{static_cast<std::uint16_t>(to_signed_normalized(projected[1]))} << 16U);
}

/// @brief The direction encode_direction() stored.
[[nodiscard]] constexpr auto
decode_direction(std::uint32_t bits) noexcept -> Vector3
{
    const auto x = static_cast<std::int16_t>(bits & 0xFFFFU);
    const auto y = static_cast<std::int16_t>(bits >> 16U);
    return from_octahedral(std::max(-1.0F, static_cast<float>(x) / 32767.0F), std::max(-1.0F, static_cast<float>(y) / 32767.0F));
}

/// @brief A tangent and its handedness (the bitangent's sign) in 32 bits: the octahedral x in 16 bits, y in 15, the sign
///        in the top bit (set: negative).
[[nodiscard]] constexpr auto
encode_tangent(Vector3 tangent,
               float handedness) noexcept -> std::uint32_t
{
    const std::array<float, 2> projected = octahedral(tangent);
    const float y = (std::clamp(projected[1], -1.0F, 1.0F) + 1.0F) * 0.5F * 32767.0F + 0.5F;
    return static_cast<std::uint16_t>(to_signed_normalized(projected[0])) | (static_cast<std::uint32_t>(y) << 16U)
           | (handedness < 0.0F ? 0x80000000U : 0U);
}

/// @brief The tangent (x, y, z) and handedness (w, ±1) encode_tangent() stored.
[[nodiscard]] constexpr auto
decode_tangent(std::uint32_t bits) noexcept -> Vector4
{
    const auto x = static_cast<std::int16_t>(bits & 0xFFFFU);
    const float y = static_cast<float>((bits >> 16U) & 0x7FFFU) * (2.0F / 32767.0F) - 1.0F;
    const Vector3 direction = from_octahedral(std::max(-1.0F, static_cast<float>(x) / 32767.0F), y);
    return {.x = direction.x, .y = direction.y, .z = direction.z, .w = (bits & 0x80000000U) != 0 ? -1.0F : 1.0F};
}

// ================================================================================================= Skins

/// @brief A palette entry as a description gives it.
struct SkinJoint
{
    JointIndex joint = 0;      ///< The skeleton's joint.
    AffineMatrix inverse_bind{}; ///< The inverse of the joint's model matrix when the mesh was bound.
};

/// @brief A skin read in place.
class SkinView
{
public:
    /// @brief The parts of a view.
    struct Parts
    {
        std::string_view name{};                     ///< The skin's name.
        std::uint64_t skeleton_hash = 0;             ///< The skeleton it binds to.
        std::span<const JointIndex> joints{};        ///< The palette's joints.
        std::span<const AffineMatrix> inverse_bind{}; ///< One per palette entry.
    };

    /// @brief An empty skin.
    constexpr SkinView() noexcept = default;

    /// @brief A view of @p parts.
    constexpr explicit SkinView(const Parts& parts) noexcept
        : m_parts{parts}
    {
    }

    /// @brief Palette entries.
    [[nodiscard]] constexpr auto size() const noexcept -> std::uint32_t
    {
        return static_cast<std::uint32_t>(m_parts.joints.size());
    }

    /// @brief The parts.
    [[nodiscard]] constexpr auto parts() const noexcept -> const Parts&
    {
        return m_parts;
    }

private:
    Parts m_parts{};
};

/// @brief A skin built in code: owns its palette.
class Skin
{
public:
    /// @brief The skin of @p joints of @p skeleton.
    /// @throws AnimationError listing every problem: no joint or more than MAXIMUM_JOINTS, a joint not of the skeleton, an
    ///         inverse bind matrix not finite or not invertible.
    Skin(const SkeletonView& skeleton,
         std::string_view name,
         std::span<const SkinJoint> joints);

    /// @brief A view of this skin.
    [[nodiscard]] auto view() const noexcept -> SkinView;

    /// @brief The view's conversion.
    [[nodiscard]] operator SkinView() const noexcept; // NOLINT(google-explicit-constructor): a view of itself

private:
    std::vector<char> m_name{};
    std::uint64_t m_skeleton_hash = 0;
    std::vector<JointIndex> m_joints{};
    std::vector<AffineMatrix> m_inverse_bind{};
};

/// @brief The palette of @p skin for the model pose @p model: palette[i] = model[joint i] × inverse bind i (multiply()'s
///        order: the GPU receives these). Preconditions (checked, terminating): sizes.
void skinning_matrices(std::span<const AffineMatrix> model,
                       const SkinView& skin,
                       std::span<AffineMatrix> palette) noexcept;

// ================================================================================================= Meshes

/// @brief A vertex's morph-target delta as meshes store it (40 bytes).
struct MorphDelta
{
    std::uint32_t target = 0; ///< The morph target.
    Vector3 position{};       ///< Added to the position, times the target's weight.
    Vector3 normal{};         ///< Added to the normal.
    Vector3 tangent{};        ///< Added to the tangent's direction.

    /// @brief Equal members.
    [[nodiscard]] constexpr auto operator==(const MorphDelta&) const noexcept -> bool = default;
};

/// @brief A skinned vertex as the skinning paths write it (20 bytes): what draws read.
struct SkinnedVertex
{
    Vector3 position{};       ///< Model space.
    std::uint32_t normal = 0; ///< encode_direction().
    std::uint32_t tangent = 0; ///< encode_tangent().

    /// @brief Equal members.
    [[nodiscard]] constexpr auto operator==(const SkinnedVertex&) const noexcept -> bool = default;
};

static_assert(sizeof(MorphDelta) == 40 && sizeof(SkinnedVertex) == 20, "layouts uploaded and read in place");

/// @brief A mesh read in place.
class SkinnedMeshView
{
public:
    /// @brief The parts of a view.
    struct Parts
    {
        std::string_view name{};                     ///< The mesh's name.
        std::uint32_t vertex_count = 0;              ///< Vertices.
        std::uint32_t influences = 4;                ///< Joints per vertex: 4 or 8 (0: a static mesh).
        std::uint32_t palette_size = 0;              ///< Entries of the skin it was bound with.
        std::uint32_t morph_target_count = 0;        ///< Morph targets.
        std::span<const Vector3> positions{};        ///< One per vertex.
        std::span<const std::uint32_t> normals{};    ///< encode_direction(), one per vertex.
        std::span<const std::uint32_t> tangents{};   ///< encode_tangent(), one per vertex.
        std::span<const Vector2> uvs{};              ///< One per vertex, or none.
        std::span<const std::uint8_t> joints{};      ///< influences per vertex: palette indices.
        std::span<const std::uint16_t> weights{};    ///< influences per vertex, summing to 65535.
        std::span<const std::uint32_t> indices{};    ///< Triangles (three per triangle), or none.
        std::span<const std::uint32_t> morph_offsets{}; ///< vertex_count + 1 entries into morph_deltas, or none.
        std::span<const MorphDelta> morph_deltas{};  ///< Each vertex's deltas, in target order.
    };

    /// @brief An empty mesh.
    constexpr SkinnedMeshView() noexcept = default;

    /// @brief A view of @p parts.
    constexpr explicit SkinnedMeshView(const Parts& parts) noexcept
        : m_parts{parts}
    {
    }

    /// @brief Vertices.
    [[nodiscard]] constexpr auto vertex_count() const noexcept -> std::uint32_t
    {
        return m_parts.vertex_count;
    }

    /// @brief The parts.
    [[nodiscard]] constexpr auto parts() const noexcept -> const Parts&
    {
        return m_parts;
    }

private:
    Parts m_parts{};
};

/// @brief A morph target as a description gives it: dense per-vertex deltas (normals and tangents may be empty).
struct MorphTargetDescription
{
    std::span<const Vector3> positions{}; ///< One per vertex.
    std::span<const Vector3> normals{};   ///< One per vertex, or none.
    std::span<const Vector3> tangents{};  ///< One per vertex, or none.
};

/// @brief A mesh as a description gives it.
struct SkinnedMeshDescription
{
    std::string_view name{};                              ///< Not empty.
    std::uint32_t influences = 4;                         ///< 4 or 8 (0: a static mesh: no joints, no weights).
    std::uint32_t palette_size = 0;                       ///< The skin's entries (joints must be below it).
    std::span<const Vector3> positions{};                 ///< One per vertex.
    std::span<const Vector3> normals{};                   ///< One per vertex (normalized when stored).
    std::span<const Vector4> tangents{};                  ///< One per vertex (w: handedness ±1), or none.
    std::span<const Vector2> uvs{};                       ///< One per vertex, or none.
    std::span<const std::uint8_t> joints{};               ///< influences per vertex.
    std::span<const float> weights{};                     ///< influences per vertex, at least 0, not all 0 (normalized and quantized).
    std::span<const std::uint32_t> indices{};             ///< Triangles, or none.
    std::span<const MorphTargetDescription> morph_targets{}; ///< Dense deltas (zero deltas are dropped when stored).
};

/// @brief A mesh built in code: owns its streams.
class SkinnedMesh
{
public:
    /// @brief The mesh @p description describes.
    /// @throws AnimationError listing every problem: counts that do not match the vertices, a joint not below the
    ///         palette, weights negative, not finite or all 0, an index past the vertices, influences other than 0, 4, 8.
    explicit SkinnedMesh(const SkinnedMeshDescription& description);

    /// @brief A view of this mesh.
    [[nodiscard]] auto view() const noexcept -> SkinnedMeshView;

    /// @brief The view's conversion.
    [[nodiscard]] operator SkinnedMeshView() const noexcept; // NOLINT(google-explicit-constructor): a view of itself

private:
    std::vector<char> m_name{};
    SkinnedMeshView::Parts m_scalars{};
    std::vector<Vector3> m_positions{};
    std::vector<std::uint32_t> m_normals{};
    std::vector<std::uint32_t> m_tangents{};
    std::vector<Vector2> m_uvs{};
    std::vector<std::uint8_t> m_joints{};
    std::vector<std::uint16_t> m_weights{};
    std::vector<std::uint32_t> m_indices{};
    std::vector<std::uint32_t> m_morph_offsets{};
    std::vector<MorphDelta> m_morph_deltas{};
};

/// @brief The weights of @p weights (non-negative, not all 0) as 16-bit words summing to exactly 65535 (the largest
///        absorbs the rounding).
[[nodiscard]] auto quantize_weights(std::span<const float> weights,
                                    std::span<std::uint16_t> words) noexcept -> bool;

/// @brief Skins vertices [@p first, @p first + output.size()) of @p mesh with @p palette and @p morph_weights (one per
///        morph target; empty or all 0: no morphing) into @p output: morph deltas added in list order, then each influence's matrix
///        applied and weighted in influence order (weights = word × (1 / 65535)); normals and tangents normalized and
///        encoded. Allocates nothing; preconditions (checked, terminating): sizes, palette at least the mesh's palette size.
void skin_vertices(const SkinnedMeshView& mesh,
                   std::span<const AffineMatrix> palette,
                   std::span<const float> morph_weights,
                   std::uint32_t first,
                   std::span<SkinnedVertex> output) noexcept;

} // namespace gfx::animation
