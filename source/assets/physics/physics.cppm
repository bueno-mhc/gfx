/// @file physics.cppm
/// @brief The bridge between the asset manager and the physics library (target gfx::assets_physics): PhysicsAsset, cooked
///        physics data (gfx.assets.types :physics_data) turned into an immutable, shareable gfx::physics::Shape — primitives,
///        convex hulls (quickhull at load), triangle meshes and compounds (their hierarchies built at load), height fields —
///        or a tetrahedral mesh for gfx::physics::volume_preset(). A decoder that runs on the asset manager's workers.
///
/// @code
/// manager.register_type<gfx::assets::PhysicsAsset>();
/// auto rock = manager.request<gfx::assets::PhysicsAsset>(rock_guid);
/// // ... once READY:
/// world.create_collider({.shape = manager.get(rock).shape, ...});
/// @endcode
export module gfx.assets.physics;

export import gfx.assets;
export import gfx.physics.shapes;
export import gfx.physics.dynamics;

import std;

export namespace gfx::assets
{

/// @brief Cooked physics data loaded (see the file's description): a shape, or a tetrahedral mesh.
struct PhysicsAsset
{
    static constexpr std::string_view ASSET_TYPE_NAME = PHYSICS_ASSET_TYPE_NAME;

    std::shared_ptr<const physics::Shape> shape{};           ///< The collision shape (every kind but TETRAHEDRAL_MESH).
    std::shared_ptr<const physics::TetrahedralMesh> volume{}; ///< The tetrahedral mesh (TETRAHEDRAL_MESH).

    /// @brief Reads cooked physics data and builds it: CORRUPT for damaged bytes, DECODE_FAILED when the physics library refuses
    ///        the geometry (points that make no hull, a flat tetrahedron...).
    static auto decode(const DecodeInput& input) -> std::expected<PhysicsAsset, AssetError>;

    /// @brief Nothing (no shape, no volume).
    static auto placeholder() -> PhysicsAsset
    {
        return PhysicsAsset{};
    }
};

/// @brief The physics library's shape of @p data (not a tetrahedral mesh).
/// @throws physics::PhysicsError when the physics library refuses it, InvalidUsageError for a tetrahedral mesh.
[[nodiscard]] auto make_physics_shape(const PhysicsShapeData& data) -> std::shared_ptr<const physics::Shape>;

/// @brief The physics library's tetrahedral mesh of @p data (a TETRAHEDRAL_MESH).
/// @throws InvalidUsageError for another kind.
[[nodiscard]] auto make_tetrahedral_mesh(const PhysicsShapeData& data) -> physics::TetrahedralMesh;

} // namespace gfx::assets
