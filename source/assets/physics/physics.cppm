/// @file physics.cppm
/// @brief The bridge between the asset manager and the physics library (target gfx::assets_physics): PhysicsAsset, cooked
///        physics data (gfx.assets.types :physics_data) turned into an immutable, shareable gfx::physics::Shape — primitives,
///        convex hulls (quickhull at load), triangle meshes and compounds (their hierarchies built at load), height fields —
///        or a tetrahedral mesh for gfx::physics::volume_preset(). A decoder that runs on the asset manager's workers. And
///        PhysicsCellActivator (AM8.3): a WorldStreamer's activator putting streamed cells' collision shapes into a physics world.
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
export import gfx.physics.interface;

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

/// @brief A collider's user data as PhysicsCellActivator sets it: the world's cell index (high 32 bits) and the instance's index
///        in the cell's manifest (low 32 bits).
[[nodiscard]] constexpr auto
world_instance_user_data(std::uint32_t cell,
                         std::uint32_t instance) noexcept -> std::uint64_t
{
    return (std::uint64_t{cell} << 32U) | instance;
}

/// @brief How a PhysicsCellActivator works.
struct PhysicsCellActivatorDescription
{
    const AssetManager* manager = nullptr;   ///< Resolves the cells' collision assets (PhysicsAsset registered with it).
    physics::PhysicsWorld* world = nullptr;  ///< Where the cells' bodies and colliders go (outlives the activator's bodies).
    float cell_size = WORLD_CELL_SIZE;       ///< The streamed world's cell size (WorldView::cell_size()).
    WorldPosition origin{};                  ///< The world position of the physics world's origin (rebase() moves it).
    physics::SurfaceMaterial material{};     ///< The colliders' material.
    physics::CollisionFilter filter{};       ///< The colliders' filter.
    bool contact_events = false;             ///< Whether the colliders' contacts make events.
};

/// @brief The world instance a PhysicsCellActivator's collider stands for.
struct CellInstance
{
    std::uint32_t cell = 0;     ///< The world's cell index.
    std::uint32_t instance = 0; ///< The instance's index in the cell's manifest.

    [[nodiscard]] auto operator==(const CellInstance&) const -> bool = default;
};

/// @brief What a PhysicsCellActivator did and holds.
struct PhysicsCellActivatorStatistics
{
    std::uint32_t cells = 0;          ///< Cells with a body now.
    std::uint32_t colliders = 0;      ///< Colliders now.
    std::uint64_t created = 0;        ///< Colliders created.
    std::uint64_t destroyed = 0;      ///< Colliders destroyed.
    std::uint64_t missing_shapes = 0; ///< Instances skipped: their collision asset is not a PhysicsAsset with a shape (not READY,
                                      ///< failed, a tetrahedral mesh, or PhysicsAsset not registered).
    std::uint64_t scaled = 0;         ///< Instances skipped: a scale other than 1 (physics shapes are not scaled).
};

/// @brief The physics activator of world streaming (docs/asset-manager-design.md §9): a WorldStreamer's CellActivator giving
///        each activated cell a static body at its corner and a collider per instance that has a collision shape, a few at a
///        time within the activation budget, and destroying them when the cell is deactivated.
///
/// Positions are relative to the physics world's origin, a WorldPosition (physics worlds have no origin shift): a cell's body
/// sits at relative_position(cell corner, origin), its colliders at the instances' translations and rotations from that corner —
/// exact wherever the world is, precise near the origin. rebase() moves the origin (every cell's body moves with it). Each
/// collider's user data is world_instance_user_data(cell, instance). Instances whose collision asset is not a PhysicsAsset with a
/// shape, or whose scale is not 1, are skipped and counted. On the streamer's thread (the AssetManager's owning thread).
///
/// @code
/// gfx::assets::PhysicsCellActivator physics_activator{{.manager = &manager, .world = world.get(), .cell_size = 128.0F}};
/// gfx::assets::WorldStreamer streamer{{.manager = &manager, .world = world_asset, .activators = {&physics_activator}}};
/// @endcode
class PhysicsCellActivator final : public CellActivator
{
public:
    /// @throws AssetManagerError naming every problem: no manager, no physics world, a cell size that is not positive and finite.
    explicit PhysicsCellActivator(PhysicsCellActivatorDescription description);

    /// @brief Destroys every collider and body it made.
    ~PhysicsCellActivator() override;

    PhysicsCellActivator(const PhysicsCellActivator&) = delete;
    auto operator=(const PhysicsCellActivator&) -> PhysicsCellActivator& = delete;

    /// @brief The cell's body first, then its instances' colliders until the budget is spent (at least one instance a call).
    auto activate(const StreamedCell& cell,
                  const ActivationBudget& budget) -> bool override;

    /// @brief The cell's colliders destroyed until the budget is spent (at least one a call), then its body.
    auto deactivate(const StreamedCell& cell,
                    const ActivationBudget& budget) -> bool override;

    /// @brief Moves the physics world's origin to @p origin: every cell's body is moved to its corner relative to it.
    void rebase(const WorldPosition& origin);

    /// @brief The world position of the physics world's origin.
    [[nodiscard]] auto origin() const noexcept -> const WorldPosition&;

    /// @brief The body of the world's cell @p index (null while the activator has none for it).
    [[nodiscard]] auto cell_body(std::uint32_t index) const noexcept -> physics::RigidBodyHandle;

    /// @brief The world instance @p collider on @p body stands for (a query's or a contact's hit), nullopt when the activator did
    ///        not make it. Constant time to the cell, then linear in its colliders.
    [[nodiscard]] auto instance_of(physics::RigidBodyHandle body,
                                   physics::ColliderHandle collider) const -> std::optional<CellInstance>;

    /// @brief What it did and holds.
    [[nodiscard]] auto statistics() const noexcept -> PhysicsCellActivatorStatistics;

    /// @brief Calls @p visitor with each cell's index, body and colliders it holds now (a debug view drawing them), cell after
    ///        cell in no particular order. On the streamer's thread.
    void visit_colliders(const std::function<void(std::uint32_t cell, const physics::RigidBody& body, const physics::Collider& collider)>& visitor) const;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace gfx::assets
