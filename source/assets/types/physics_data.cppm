/// @file physics_data.cppm
/// @brief Physics data as the cooker writes it and gfx::assets_physics reads it (docs/asset-formats.md "Cooked physics data"):
///        the geometry of a collision shape — a primitive, a convex hull's points, a triangle mesh, a height field, a
///        compound of shapes at poses — or a tetrahedral mesh for a soft-body volume. Plain values: no physics library here
///        (the asset runtime and the cooker stay decoupled from it); gfx::assets_physics turns them into gfx::physics shapes.
export module gfx.assets.types:physics_data;

import std;
import gfx.assets.enums;
import gfx.assets.errors;

export namespace gfx::assets
{

struct PhysicsShapeChild;

/// @brief A shape's geometry (see PhysicsShapeKind for what each kind uses).
struct PhysicsShapeData
{
    PhysicsShapeKind kind = PhysicsShapeKind::SPHERE;           ///< What it is.
    std::array<float, 4> parameters{};                          ///< The kind's sizes.
    bool two_sided = false;                                     ///< TRIANGLE_MESH: contacts from behind too.
    std::vector<std::array<float, 3>> points{};                 ///< CONVEX_HULL, TRIANGLE_MESH, TETRAHEDRAL_MESH.
    std::vector<std::array<std::uint32_t, 3>> triangles{};      ///< TRIANGLE_MESH: indices into the points.
    std::vector<std::array<std::uint32_t, 4>> tetrahedra{};     ///< TETRAHEDRAL_MESH: indices into the points.
    std::uint32_t rows = 0;                                     ///< HEIGHT_FIELD: rows (along +Z), at least 2.
    std::uint32_t columns = 0;                                  ///< HEIGHT_FIELD: columns (along +X), at least 2.
    std::vector<float> heights{};                               ///< HEIGHT_FIELD: rows × columns, row after row.
    std::vector<PhysicsShapeChild> children{};                  ///< COMPOUND: its children.

    [[nodiscard]] auto operator==(const PhysicsShapeData&) const -> bool;
};

/// @brief A child of a compound: a shape at a pose in the compound's frame.
struct PhysicsShapeChild
{
    std::array<float, 3> position{};                        ///< Its translation.
    std::array<float, 4> rotation{0.0F, 0.0F, 0.0F, 1.0F};  ///< Its rotation (a unit quaternion x, y, z, w).
    PhysicsShapeData shape{};                               ///< Its geometry (not a tetrahedral mesh).

    [[nodiscard]] auto operator==(const PhysicsShapeChild&) const -> bool = default;
};

/// @brief Why @p shape cannot be cooked or loaded (sizes not finite and positive, too few points, an index out of range, a
///        height field's size, a compound without children or nested deeper than MAXIMUM_PHYSICS_COMPOUND_DEPTH, a rotation
///        that is not a unit quaternion, a tetrahedral mesh below the root), or nothing. Static text.
[[nodiscard]] auto physics_shape_problem(const PhysicsShapeData& shape) noexcept -> std::optional<std::string_view>;

/// @brief The cooked bytes of @p shape: DECODE_FAILED with physics_shape_problem()'s reason.
[[nodiscard]] auto write_physics_shape(const PhysicsShapeData& shape) -> std::expected<std::vector<std::byte>, AssetError>;

/// @brief Reads cooked physics data: CORRUPT for damaged bytes (sizes and counts checked against what remains before
///        anything is allocated, then physics_shape_problem()).
[[nodiscard]] auto read_physics_shape(std::span<const std::byte> bytes) -> std::expected<PhysicsShapeData, AssetError>;

} // namespace gfx::assets
