// World streaming's physics activator (AM8.3): PhysicsCellActivator giving streamed cells static bodies and colliders in a
// reference physics world — placed relative to the physics world's origin (near it and a million cells away, the same floats),
// skipping instances without a usable shape or with a scale, moved by rebase(), sliced by the activation budget, and removed
// with their cells.
#include <gtest/gtest.h>

import std;
import gfx.assets.physics;
import gfx.physics;
import gfx.tests.assets_support;

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::guid;

constexpr float CELL_SIZE = 16.0F;
constexpr std::uint32_t SIDE = 6;
constexpr std::uint64_t WORLD_SERIES = 700;
constexpr std::uint64_t MANIFEST_SERIES = 701;
constexpr std::uint64_t SHAPE_SERIES = 702;
constexpr std::uint32_t INSTANCES = 5;

/// A world of SIDE x SIDE cells from @p first: each cell lists a box, a sphere and a GUID nobody has, and holds five instances —
/// a box (collision), a sphere (collision), a box drawn only, a box scaled by 2 (collision: skipped), and one whose collision
/// shape is the missing GUID (skipped).
auto
add_physics_world(MemoryAssetSource& source,
                  WorldCellCoordinates first) -> AssetGuid
{
    const std::expected<std::vector<std::byte>, AssetError> box = write_physics_shape(PhysicsShapeData{.kind = PhysicsShapeKind::BOX, .parameters = {0.5F, 0.5F, 0.5F, 0.0F}});
    const std::expected<std::vector<std::byte>, AssetError> sphere = write_physics_shape(PhysicsShapeData{.kind = PhysicsShapeKind::SPHERE, .parameters = {0.5F}});
    EXPECT_TRUE(box && sphere);
    source.add<PhysicsAsset>({.guid = guid(0, SHAPE_SERIES)}, *box, PHYSICS_FORMAT_VERSION);
    source.add<PhysicsAsset>({.guid = guid(1, SHAPE_SERIES)}, *sphere, PHYSICS_FORMAT_VERSION);
    WorldDescription world{.cell_size = CELL_SIZE, .layers = {"ground"}};
    const WorldBounds bounds{.minimum = {0.0F, 0.0F, 0.0F}, .maximum = {CELL_SIZE, 2.0F, CELL_SIZE}};
    for (std::uint32_t z = 0; z < SIDE; ++z)
    {
        for (std::uint32_t x = 0; x < SIDE; ++x)
        {
            const std::uint64_t index = (std::uint64_t{z} * SIDE) + x;
            const WorldCellCoordinates coordinates{.x = first.x + std::int64_t{x}, .z = first.z + std::int64_t{z}};
            const WorldCellDescription cell{
                .coordinates = coordinates,
                .cell_size = CELL_SIZE,
                .bounds = bounds,
                .assets = {{.guid = guid(0, SHAPE_SERIES), .flags = WorldCellAssetFlag::SHARED},
                           {.guid = guid(1, SHAPE_SERIES), .flags = WorldCellAssetFlag::SHARED},
                           {.guid = guid(99, SHAPE_SERIES), .flags = WorldCellAssetFlag::SHARED}},
                .instances = {{.asset = 0, .collision = 0, .translation = {8.0F, 0.5F, 8.0F}, .rotation = {0.0F, 0.38268343F, 0.0F, 0.92387953F}},
                              {.asset = 1, .collision = 1, .translation = {4.0F, 0.5F, 12.0F}},
                              {.asset = 0, .translation = {12.0F, 0.5F, 4.0F}},
                              {.asset = 0, .collision = 0, .translation = {12.0F, 0.5F, 12.0F}, .scale = {2.0F, 2.0F, 2.0F}},
                              {.asset = 0, .collision = 2, .translation = {4.0F, 0.5F, 4.0F}}}};
            const std::expected<std::vector<std::byte>, AssetError> bytes = write_world_cell(cell);
            EXPECT_TRUE(bytes);
            source.add<WorldCellAsset>({.guid = guid(index, MANIFEST_SERIES)}, *bytes);
            world.cells.push_back(WorldCell{.coordinates = coordinates, .manifest = guid(index, MANIFEST_SERIES), .bounds = bounds, .assets = 3, .instances = INSTANCES});
        }
    }
    const std::expected<std::vector<std::byte>, AssetError> bytes = write_world(world);
    EXPECT_TRUE(bytes);
    source.add<WorldAsset>({.guid = guid(0, WORLD_SERIES)}, *bytes);
    return guid(0, WORLD_SERIES);
}

/// Pumps and updates until no cell is REQUESTED, LOADING, LOADED or DEACTIVATING.
auto
settle(AssetManager& manager,
       WorldStreamer& streamer,
       std::uint64_t& frame) -> bool
{
    for (std::uint32_t update = 0; update < 5000; ++update)
    {
        manager.pump(++frame);
        streamer.update(frame);
        const WorldStreamerStatistics statistics = streamer.statistics();
        if (statistics.cells[std::to_underlying(WorldCellState::REQUESTED)] + statistics.cells[std::to_underlying(WorldCellState::LOADING)]
                + statistics.cells[std::to_underlying(WorldCellState::LOADED)] + statistics.cells[std::to_underlying(WorldCellState::DEACTIVATING)]
            == 0)
        {
            return true;
        }
    }
    return false;
}

/// What a ray straight down at (@p x, @p z) meters of the physics world hits (nullopt: nothing).
auto
hit_below(const physics::PhysicsWorld& world,
          float x,
          float z) -> std::optional<physics::RayHit>
{
    const physics::QueryResult<physics::RayHit> hit =
        world.ray_cast(physics::Ray{.origin = Vector3{.x = x, .y = 10.0F, .z = z}, .direction = Vector3{.y = -1.0F}}, 20.0F);
    return hit ? std::optional{*hit} : std::nullopt;
}

/// A streamed world over a reference physics world.
struct Rig
{
    explicit Rig(WorldCellCoordinates first,
                 std::chrono::nanoseconds budget = WORLD_ACTIVATION_BUDGET)
        : world_guid{add_physics_world(source, first)}
        , origin{world_position(first, {0.0F, 0.0F, 0.0F}, CELL_SIZE)}
    {
        manager = std::make_unique<AssetManager>(AssetManagerDescription{.source = &source});
        manager->register_type<WorldAsset>();
        manager->register_type<WorldCellAsset>();
        manager->register_type<PhysicsAsset>();
        world = manager->request<WorldAsset>(world_guid);
        gfx::tests::pump_until(*manager, frame, [&] { return manager->state(world) == AssetState::READY; }, 100);
        physics_world = physics::create_physics_world({}, physics::PhysicsBackendKind::REFERENCE);
        activator = std::make_unique<PhysicsCellActivator>(
            PhysicsCellActivatorDescription{.manager = manager.get(), .world = physics_world.get(), .cell_size = CELL_SIZE, .origin = origin});
        streamer = std::make_unique<WorldStreamer>(WorldStreamerDescription{.manager = manager.get(),
                                                                            .world = world,
                                                                            .activators = {activator.get()},
                                                                            .load_radius = 20.0F,
                                                                            .unload_radius = 30.0F,
                                                                            .activation_budget = budget});
        source_handle = streamer->add_source({.position = translated_position(origin, {48.0, 1.7, 48.0}, CELL_SIZE)});
    }

    ~Rig()
    {
        streamer->deactivate_all();
        streamer.reset();
        activator.reset();
    }

    Rig(const Rig&) = delete;
    auto operator=(const Rig&) -> Rig& = delete;

    MemoryAssetSource source{};
    AssetGuid world_guid{};
    WorldPosition origin{};
    std::uint64_t frame = 0;
    std::unique_ptr<AssetManager> manager{};
    AssetReference<WorldAsset> world{};
    std::unique_ptr<physics::PhysicsWorld> physics_world{};
    std::unique_ptr<PhysicsCellActivator> activator{};
    std::unique_ptr<WorldStreamer> streamer{};
    StreamingSourceHandle source_handle{};
};

/// The active cells' indices.
auto
active(const WorldStreamer& streamer) -> std::vector<std::uint32_t>
{
    std::vector<std::uint32_t> cells;
    for (std::uint32_t index = 0; index < streamer.world().cell_count(); ++index)
    {
        if (streamer.cell_state(index) == WorldCellState::ACTIVE)
        {
            cells.push_back(index);
        }
    }
    return cells;
}

TEST(PhysicsCellActivatorTest, CellsGetCollidersAtTheirInstancesRelativeToTheOrigin)
{
    // The same world near the origin and a million cells away, its first cell's corner the physics world's origin: the same
    // cells, the same colliders, the same hit points to the bit.
    std::vector<std::vector<std::array<float, 3>>> points;
    for (const std::int64_t offset : {std::int64_t{0}, std::int64_t{1'000'000}})
    {
        Rig rig{{.x = offset, .z = -offset}};
        ASSERT_TRUE(settle(*rig.manager, *rig.streamer, rig.frame));
        rig.physics_world->step(1.0F / 60.0F);

        // 12 cells within 20 m of (48, 48) (16 m cells, the four corners 22.6 m away): two colliders each; the scaled box and the
        // missing shape skipped.
        const std::vector<std::uint32_t> cells = active(*rig.streamer);
        ASSERT_EQ(cells.size(), 12U);
        const PhysicsCellActivatorStatistics statistics = rig.activator->statistics();
        EXPECT_EQ(statistics.cells, 12U);
        EXPECT_EQ(statistics.colliders, 24U);
        EXPECT_EQ(statistics.created, 24U);
        EXPECT_EQ(statistics.scaled, 12U);
        EXPECT_EQ(statistics.missing_shapes, 12U);
        // visit_colliders(): every collider held, once, with its cell's body (the open world's debug view draws them).
        std::vector<physics::ColliderHandle> visited;
        rig.activator->visit_colliders([&](std::uint32_t cell, const physics::RigidBody& body, const physics::Collider& collider) {
            EXPECT_EQ(body.handle(), rig.activator->cell_body(cell));
            EXPECT_EQ(rig.activator->instance_of(body.handle(), collider.handle()).value_or(CellInstance{.cell = std::numeric_limits<std::uint32_t>::max()}).cell, cell);
            visited.push_back(collider.handle());
        });
        EXPECT_EQ(visited.size(), 24U);
        std::ranges::sort(visited);
        EXPECT_EQ(std::ranges::adjacent_find(visited), visited.end()) << "a collider visited twice";
        std::vector<std::array<float, 3>> found;
        for (const std::uint32_t cell : cells)
        {
            const WorldCell record = rig.streamer->world().cell(cell);
            const float left = static_cast<float>(record.coordinates.x - offset) * CELL_SIZE;
            const float front = static_cast<float>(record.coordinates.z + offset) * CELL_SIZE;
            const physics::RigidBodyHandle body = rig.activator->cell_body(cell);
            ASSERT_TRUE(body);
            // The box (turned 45° about Y: its corner reaches 0.707 m from its center) and the sphere, tops at 1 m.
            for (const auto& [x, z, instance] : {std::tuple{8.0F, 8.0F, 0U}, std::tuple{8.6F, 8.0F, 0U}, std::tuple{4.0F, 12.0F, 1U}})
            {
                const std::optional<physics::RayHit> hit = hit_below(*rig.physics_world, left + x, front + z);
                ASSERT_TRUE(hit) << cell << " at " << x << ", " << z;
                EXPECT_EQ(hit->body, body);
                EXPECT_EQ(rig.activator->instance_of(hit->body, hit->collider), (CellInstance{.cell = cell, .instance = instance}));
                found.push_back({hit->point.x - left, hit->point.y, hit->point.z - front});
            }
            EXPECT_NEAR(found[found.size() - 3][1], 1.0F, 1.0e-4F);
            EXPECT_NEAR(found.back()[1], 1.0F, 1.0e-4F);
            // Drawn only, scaled, missing shape: nothing.
            EXPECT_FALSE(hit_below(*rig.physics_world, left + 12.0F, front + 4.0F));
            EXPECT_FALSE(hit_below(*rig.physics_world, left + 12.0F, front + 12.0F));
            EXPECT_FALSE(hit_below(*rig.physics_world, left + 4.0F, front + 4.0F));
        }
        EXPECT_FALSE(rig.activator->cell_body(0)) << "a corner cell 45 m away";
        EXPECT_FALSE(rig.activator->instance_of(rig.activator->cell_body(cells.front()), physics::ColliderHandle{}));
        points.push_back(std::move(found));

        // The source leaves: every collider and body goes.
        rig.streamer->update_source(rig.source_handle, {.position = translated_position(rig.origin, {-500.0, 0.0, -500.0}, CELL_SIZE)});
        ASSERT_TRUE(settle(*rig.manager, *rig.streamer, rig.frame));
        rig.physics_world->step(1.0F / 60.0F);
        const PhysicsCellActivatorStatistics gone = rig.activator->statistics();
        EXPECT_EQ(gone.cells, 0U);
        EXPECT_EQ(gone.colliders, 0U);
        EXPECT_EQ(gone.destroyed, gone.created);
        std::uint32_t left_over = 0;
        rig.activator->visit_colliders([&](std::uint32_t, const physics::RigidBody&, const physics::Collider&) { ++left_over; });
        EXPECT_EQ(left_over, 0U);
        EXPECT_FALSE(hit_below(*rig.physics_world, 32.0F + 8.0F, 32.0F + 8.0F));
        EXPECT_FALSE(rig.activator->cell_body(cells.front()));
    }
    EXPECT_EQ(points[0], points[1]);
}

TEST(PhysicsCellActivatorTest, RebasingMovesEveryCellsBody)
{
    Rig rig{{.x = 0, .z = 0}};
    ASSERT_TRUE(settle(*rig.manager, *rig.streamer, rig.frame));
    rig.physics_world->step(1.0F / 60.0F);
    ASSERT_TRUE(hit_below(*rig.physics_world, 32.0F + 8.0F, 32.0F + 8.0F)) << "cell (2, 2)'s box";

    // The origin two cells along X: the box is 32 m nearer the physics world's origin.
    rig.activator->rebase(translated_position(rig.origin, {32.0, 0.0, 0.0}, CELL_SIZE));
    EXPECT_EQ(rig.activator->origin().cell[0], 2);
    rig.physics_world->step(1.0F / 60.0F);
    const std::optional<physics::RayHit> moved = hit_below(*rig.physics_world, 8.0F, 32.0F + 8.0F);
    ASSERT_TRUE(moved);
    EXPECT_EQ(moved->body, rig.activator->cell_body((2 * SIDE) + 2));
    const std::optional<physics::RayHit> replaced = hit_below(*rig.physics_world, 32.0F + 8.0F, 32.0F + 8.0F);
    ASSERT_TRUE(replaced);
    EXPECT_EQ(replaced->body, rig.activator->cell_body((2 * SIDE) + 4)) << "cell (4, 2)'s box, moved where cell (2, 2)'s was";
}

TEST(PhysicsCellActivatorTest, CollidersAreMadeAndDestroyedOneUnitAnUpdateUnderAnExhaustedBudget)
{
    // A budget of 1 ns: one instance an update while activating (five a cell), one collider an update while deactivating.
    Rig rig{{.x = 0, .z = 0}, std::chrono::nanoseconds{1}};
    std::uint64_t created = 0;
    std::uint32_t updates = 0;
    while (active(*rig.streamer).size() < 12 && updates < 1000)
    {
        rig.manager->pump(++rig.frame);
        rig.streamer->update(rig.frame);
        const std::uint64_t now = rig.activator->statistics().created;
        EXPECT_LE(now - created, 1U) << "update " << updates;
        created = now;
        ++updates;
    }
    EXPECT_EQ(active(*rig.streamer).size(), 12U);
    EXPECT_GE(updates, 12U * INSTANCES);
    rig.streamer->update_source(rig.source_handle, {.position = translated_position(rig.origin, {-500.0, 0.0, -500.0}, CELL_SIZE)});
    std::uint64_t destroyed = 0;
    for (updates = 0; rig.activator->statistics().cells > 0 && updates < 1000; ++updates)
    {
        rig.manager->pump(++rig.frame);
        rig.streamer->update(rig.frame);
        const std::uint64_t now = rig.activator->statistics().destroyed;
        EXPECT_LE(now - destroyed, 1U) << "update " << updates;
        destroyed = now;
    }
    EXPECT_EQ(rig.activator->statistics().destroyed, 24U);
    EXPECT_EQ(rig.activator->statistics().cells, 0U);
}

TEST(PhysicsCellActivatorTest, DescriptionsWithoutAManagerOrAWorldAreRefused)
{
    try
    {
        PhysicsCellActivator activator{{.cell_size = -1.0F}};
        FAIL() << "accepted";
    }
    catch (const AssetManagerError& error)
    {
        EXPECT_EQ(error.subsystem(), AssetSubsystem::PHYSICS);
        EXPECT_EQ(error.problems().size(), 3U);
    }
}

} // namespace
