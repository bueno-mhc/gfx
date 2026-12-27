// WorldWaters (gfx.water.physics, docs/water-design.md G): waters in physics worlds of every backend - Box3D, the reference
// backend, the GPU's own - on each GPU of the machine with the Vulkan validation layers. The same lines for each: balls float as
// deep as Archimedes says, a dense one sinks, a crate goes with a river, what a boat loses comes back as waves that rock another;
// rafts carry their loads and lean toward them, a buoy holds what hangs under it, foam lies on the water; they sleep and wake with it; the world's rocks and gates stand in it; the same
// steps give the same bits.
#include "vulkan_test.hpp"

import gfx.physics;
import gfx.water.physics;
#if GFX_TEST_GPU_XPBD
import gfx.physics.gpu_xpbd;
#endif

namespace
{

using namespace gfx::physics;
using namespace gfx::water;
using gfx::Quaternion;
using gfx::Transform;
using gfx::Vector3;

constexpr float STEP = 1.0F / 60.0F;
constexpr float GRAVITY = 9.81F;
constexpr float PI = std::numbers::pi_v<float>;

/// Worlds of a backend, their waters on a physical device.
struct Setting
{
    PhysicsBackendKind backend = PhysicsBackendKind::REFERENCE;
    std::size_t device = 0;
};

/// The settings of this build and machine; with the GPU's worlds or not.
auto
settings(bool gpu) -> std::vector<Setting>
{
    std::vector<Setting> found;
    for (const std::size_t device : gfx::tests::usable_physical_devices())
    {
        for (const PhysicsBackendKind backend : {PhysicsBackendKind::BOX3D, PhysicsBackendKind::REFERENCE, PhysicsBackendKind::GPU_XPBD})
        {
            if (backend == PhysicsBackendKind::GPU_XPBD ? gpu && GFX_TEST_GPU_XPBD : physics_backend_availability(backend).available)
            {
                found.push_back({.backend = backend, .device = device});
            }
        }
    }
    return found;
}

auto
setting_name(const testing::TestParamInfo<Setting>& info) -> std::string
{
    return std::format("{}_Device{}", info.param.backend, info.param.device);
}

/// A body and its collider.
struct Thing
{
    std::unique_ptr<RigidBody> body{};
    std::unique_ptr<Collider> collider{};

    [[nodiscard]] auto position() const -> Vector3
    {
        return body->state().pose.position;
    }

    [[nodiscard]] auto velocity() const -> Vector3
    {
        return body->state().linear_velocity;
    }
};

auto
put(PhysicsWorld& world,
    std::shared_ptr<const Shape> shape,
    float density,
    const RigidBodyDescription& body = {},
    const CollisionFilter& filter = {}) -> Thing
{
    Thing made{.body = world.create_rigid_body(body)};
    made.collider = made.body->add_collider({.shape = std::move(shape), .density = density, .filter = filter});
    return made;
}

auto
box(float half_x,
    float half_y,
    float half_z) -> std::shared_ptr<const Shape>
{
    return make_shape(BoxShape{.half_extents = {half_x, half_y, half_z}});
}

auto
ball(float radius) -> std::shared_ptr<const Shape>
{
    return make_shape(SphereShape{.radius = radius});
}

/// The state of a body among those in the water.
auto
in_water(const Water& water,
         const Thing& thing) -> std::optional<WaterBodyState>
{
    const std::vector<WaterBodyState> bodies = water.bodies();
    const auto found = std::ranges::find(bodies, thing.body->handle(), &WaterBodyState::body);
    return found != bodies.end() ? std::optional{*found} : std::nullopt;
}

/// How deep the lowest point of a ball of @p radius lies under water it floats in, a @p share of its volume in it: the cap's height
/// (its volume is πh²(3r − h)/3).
auto
draught(float radius,
        float share) -> float
{
    double low = 0.0;
    double high = 2.0 * radius;
    for (int halving = 0; halving < 60; ++halving)
    {
        const double height = 0.5 * (low + high);
        (height * height * (3.0 * radius - height) < 4.0 * share * radius * radius * radius ? low : high) = height;
    }
    return static_cast<float>(low);
}

/// What the water of @p water holds along x, in kg m/s, and between which heights its surface is (what bodies raise included).
struct Motion
{
    double momentum = 0.0;
    float highest = -std::numeric_limits<float>::infinity();
    float lowest = std::numeric_limits<float>::infinity();
};

auto
motion_of(const Water& water) -> Motion
{
    Motion motion;
    for (const WaterTileContents& tile : water.read_tiles())
    {
        for (std::uint32_t cell = 0; cell < tile.depths.size(); ++cell)
        {
            if (cell % WATER_TILE_CELLS < tile.cells_x && cell / WATER_TILE_CELLS < tile.cells_z)
            {
                motion.momentum += static_cast<double>(tile.momenta_x[cell]) * tile.cell_size * tile.cell_size * WATER_DENSITY;
                const float surface = tile.floors[cell] + tile.displacements[cell] + tile.depths[cell];
                motion.highest = std::max(motion.highest, surface);
                motion.lowest = std::min(motion.lowest, surface);
            }
        }
    }
    return motion;
}

class WaterPhysicsTest : public gfx::tests::VulkanDeviceTest,
                         public testing::WithParamInterface<Setting>
{
protected:
    [[nodiscard]] auto physical_device() -> gfx::PhysicalDevice& override
    {
        return m_instance->physical_device(GetParam().device);
    }

    [[nodiscard]] auto on_the_gpu() const -> bool
    {
        return GetParam().backend == PhysicsBackendKind::GPU_XPBD;
    }

    /// @param jacobi A GPU world solves its contacts in one set, instead of color by color.
    [[nodiscard]] auto world(PhysicsWorldDescription description = {},
                             [[maybe_unused]] bool jacobi = false) -> std::unique_ptr<PhysicsWorld>
    {
        description.gravity = {.y = -GRAVITY};
#if GFX_TEST_GPU_XPBD
        if (on_the_gpu())
        {
            return gpu_xpbd::create_physics_world(description, *m_device, {.solver_mode = jacobi ? GpuSolverMode::JACOBI : GpuSolverMode::GRAPH_COLORING});
        }
#endif
        return create_physics_world(description, GetParam().backend);
    }

    static void run(PhysicsWorld& world,
                    std::uint32_t steps)
    {
        for (std::uint32_t step = 0; step < steps; ++step)
        {
            world.step(STEP);
        }
    }

    /// A closed lake around the origin, its bed @p depth meters down, its cells of 0.25 m.
    static auto lake(std::string name,
                     float size,
                     float depth = 2.0F) -> WaterDescription
    {
        return {.domain = {.minimum_x = -0.5F * size, .minimum_z = -0.5F * size, .size_x = size, .size_z = size},
                .coarsest_level = 0,
                .obstacle_layers = ~LayerMask::LAYER_2,
                .bed = -depth,
                .parameters = {.manning_coefficient = 0.0F},
                .debug_name = std::move(name)};
    }

    /// Lets a lake's waves out over its sides: what floats in it is not rocked by those it made long before.
    static void open_sides(Water& water,
                           float size)
    {
        const float half = 0.5F * size;
        const std::array<WaterPoint, 4> corners{{{-half, -half}, {half, -half}, {half, half}, {-half, half}}};
        for (std::size_t side = 0; side < corners.size(); ++side)
        {
            (void)water.add_boundary(
                {.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = corners[side], .second = corners[(side + 1) % corners.size()], .level = 0.0F, .sponge_width = 4.0F});
        }
    }

    /// Solid ground, its top at @p height (not in the water's way: LAYER_2).
    static auto ground(PhysicsWorld& world,
                       float height) -> Thing
    {
        return put(world, box(40.0F, 1.0F, 40.0F), 1000.0F, {.kind = BodyKind::STATIC, .pose = {.position = {0.0F, height - 1.0F, 0.0F}}}, {.category = LayerMask::LAYER_2});
    }
};

TEST_P(WaterPhysicsTest, BallsFloatAsDeepAsArchimedesSaysAndADenseOneSinks)
{
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const Thing bottom = ground(*simulated, -2.0F);
    WorldWaters waters{*simulated, *m_device};
    const std::unique_ptr<Water> water = waters.create_water(lake("balls", 24.0F));
    open_sides(*water, 24.0F);
    water->fill({.level = 0.0F});
    constexpr float RADIUS = 0.5F;
    const std::array densities{100.0F, 500.0F, 900.0F, 2500.0F};
    std::vector<Thing> balls;
    for (std::size_t index = 0; index < densities.size(); ++index)
    {
        balls.push_back(put(*simulated, ball(RADIUS), densities[index], {.pose = {.position = {-7.5F + 5.0F * static_cast<float>(index), 0.75F, 0.0F}}, .allow_sleep = false}));
    }
    run(*simulated, 1200);
    for (std::size_t index = 0; index < 3; ++index)
    {
        const std::optional<WaterBodyState> state = in_water(*water, balls[index]);
        ASSERT_TRUE(state.has_value());
        const float share = densities[index] / WATER_DENSITY;
        const float deep = state->surface - (balls[index].position().y - RADIUS);
        RecordProperty(std::format("draught_{}", densities[index]), std::format("{} m, {} m expected", deep, draught(RADIUS, share)));
        EXPECT_NEAR(deep, draught(RADIUS, share), 0.01F) << densities[index];
        EXPECT_NEAR(state->submerged_share, share, 0.01F) << densities[index];
        EXPECT_NEAR(state->surface, 0.0F, 0.005F) << densities[index];
        EXPECT_LT(length(balls[index].velocity()), 0.03F) << densities[index];
    }
    EXPECT_NEAR(balls[3].position().y, -1.5F, 0.02F) << "not on the ground";
    ASSERT_TRUE(in_water(*water, balls[3]).has_value());
    EXPECT_NEAR(in_water(*water, balls[3])->force.y, 4.0F / 3.0F * PI * RADIUS * RADIUS * RADIUS * WATER_DENSITY * GRAVITY, 60.0F);
}

TEST_P(WaterPhysicsTest, ADenseBallSinksAtItsTerminalSpeed)
{
    // Through 60 m of water: the speed at which the drag of a ball is its weight less that of the water it displaces.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    WorldWaters waters{*simulated, *m_device};
    const std::unique_ptr<Water> water = waters.create_water(lake("deep", 16.0F, 60.0F));
    water->fill({.level = 0.0F});
    const Thing heavy = put(*simulated, ball(0.25F), 2000.0F, {.pose = {.position = {0.0F, -1.0F, 0.0F}}, .linear_damping = 0.0F});
    run(*simulated, 480);
    const double excess = 1000.0 * GRAVITY * 4.0 / 3.0 * std::numbers::pi * 0.015625;
    const double expected = std::sqrt(2.0 * excess / (1000.0 * 0.47 * std::numbers::pi * 0.0625));
    EXPECT_NEAR(-heavy.velocity().y, expected, 0.05 * expected);
}

TEST_P(WaterPhysicsTest, ABallUnderWaterStartsToRiseWithTheWaterAroundIt)
{
    // Half the water a ball displaces moves with it: one of 100 kg/m³ let go under water starts at g (1000 - 100) / (100 + 500), not at
    // the nine times g it would leap at alone.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    WorldWaters waters{*simulated, *m_device};
    const std::unique_ptr<Water> water = waters.create_water(lake("rising ball", 16.0F, 6.0F));
    water->fill({.level = 0.0F});
    const Thing light = put(*simulated, ball(0.5F), 100.0F, {.pose = {.position = {0.0F, -3.0F, 0.0F}}, .linear_damping = 0.0F});
    run(*simulated, 3);
    EXPECT_NEAR(light.velocity().y, 3.0F * STEP * GRAVITY * 900.0F / 600.0F, 0.02F);
}

TEST_P(WaterPhysicsTest, ACrateDriftsWithARiver)
{
    // 1 m of water at 1.5 m/s: a crate let go at rest goes with it.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    WorldWaters waters{*simulated, *m_device};
    const std::unique_ptr<Water> water = waters.create_water({.domain = {.minimum_x = -32.0F, .minimum_z = -4.0F, .size_x = 64.0F, .size_z = 8.0F},
                                                              .coarsest_level = 0,
                                                              .parameters = {.manning_coefficient = 0.0F},
                                                              .debug_name = "river"});
    (void)water->add_boundary({.kind = WaterBoundaryKind::INFLOW_DISCHARGE, .first = {-32.0F, -4.0F}, .second = {-32.0F, 4.0F}, .discharge = 12.0F});
    (void)water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = {32.0F, -4.0F}, .second = {32.0F, 4.0F}, .level = 1.0F, .sponge_width = 6.0F});
    water->fill({.level = 1.0F, .velocity = {.x = 1.5F}});
    const Thing crate = put(*simulated, box(0.3F, 0.3F, 0.3F), 500.0F, {.pose = {.position = {-28.0F, 1.0F, 0.0F}}});
    run(*simulated, 1000);
    ASSERT_LT(crate.position().x, 24.0F) << "already at the outflow";
    RecordProperty("speed", std::to_string(crate.velocity().x));
    EXPECT_NEAR(crate.velocity().x, 1.5F, 0.1F);
    EXPECT_GT(crate.position().x, -10.0F);
    EXPECT_NEAR(crate.position().z, 0.0F, 0.75F);
}

TEST_P(WaterPhysicsTest, WhatABoatGivesTheWaterComesBackAsWaves)
{
    // A boat let go at 3 m/s in a wide lake: in two seconds (no wave is back from the shores) the water's momentum along its way is
    // what it and the water moving with it lost. Its waves then rock a ball that floated at rest 8 m aside.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    WorldWaters waters{*simulated, *m_device};
    const std::unique_ptr<Water> water = waters.create_water(lake("wake", 48.0F, 1.0F));
    water->fill({.level = 0.0F});
    const Thing rocked = put(*simulated, ball(0.4F), 500.0F, {.pose = {.position = {0.0F, 0.0F, 8.0F}}, .allow_sleep = false});
    run(*simulated, 60);
    ASSERT_NEAR(rocked.position().y, 0.0F, 2e-3F);
    ASSERT_LT(length(rocked.velocity()), 2e-3F);

    const Thing boat = put(*simulated, box(1.0F, 0.3F, 0.5F), 500.0F, {.pose = {.position = {-4.0F, 0.0F, 0.0F}}, .linear_velocity = {3.0F, 0.0F, 0.0F}});
    run(*simulated, 120);
    ASSERT_TRUE(in_water(*water, boat).has_value());
    const float mass = 600.0F;
    const float lost = (mass + in_water(*water, boat)->added_mass) * (3.0F - boat.velocity().x);
    const Motion motion = motion_of(*water);
    RecordProperty("lost", std::to_string(lost));
    RecordProperty("gained", std::to_string(motion.momentum));
    RecordProperty("highest", std::to_string(motion.highest));
    EXPECT_GT(lost, 0.3F * mass) << "hardly slowed down";
    EXPECT_NEAR(motion.momentum, lost, 0.15 * lost);
    EXPECT_GT(motion.highest, 0.01F);
    EXPECT_LT(motion.highest, 0.5F);
    EXPECT_LT(motion.lowest, -0.01F);

    float highest = 0.0F;
    float lowest = 0.0F;
    for (int step = 0; step < 240; ++step)
    {
        simulated->step(STEP);
        highest = std::max(highest, rocked.position().y);
        lowest = std::min(lowest, rocked.position().y);
    }
    RecordProperty("rocked", std::format("{} to {}", lowest, highest));
    EXPECT_GT(highest - lowest, 0.01F) << "the waves do not reach the ball";
}

TEST_P(WaterPhysicsTest, RaftsCarryTheirLoadsAsDeepAsArchimedesSays)
{
    // Two rafts of 2 m x 0.5 m x 2 m: one of 600 kg with a block of 400 kg on it, one of foam, 100 kg, with ten times its weight.
    // Each displaces the weight of both. (The water moving with a raft must know its load.)
    // Whichever way a GPU world solves its contacts.
    for (const bool jacobi : on_the_gpu() ? std::vector{false, true} : std::vector{false})
    {
        const std::unique_ptr<PhysicsWorld> simulated = world({}, jacobi);
        WorldWaters waters{*simulated, *m_device};
        const std::unique_ptr<Water> water = waters.create_water(lake("rafts", 24.0F));
        open_sides(*water, 24.0F);
        water->fill({.level = 0.0F});
        struct Loaded
        {
            float x = 0.0F;
            float raft_density = 0.0F;
            float load_density = 0.0F; ///< (Of a block of 0.4 m³.)
            Thing raft{};
            Thing load{};
        };
        std::array<Loaded, 2> rafts{Loaded{.x = -4.0F, .raft_density = 300.0F, .load_density = 1000.0F}, Loaded{.x = 4.0F, .raft_density = 50.0F, .load_density = 2500.0F}};
        for (Loaded& loaded : rafts)
        {
            loaded.raft = put(*simulated, box(1.0F, 0.25F, 1.0F), loaded.raft_density, {.pose = {.position = {loaded.x, 0.1F, 0.0F}}, .allow_sleep = false});
            loaded.load = put(*simulated, box(0.5F, 0.2F, 0.5F), loaded.load_density, {.pose = {.position = {loaded.x, 0.56F, 0.0F}}, .allow_sleep = false});
        }
        run(*simulated, 1200);
        for (const Loaded& loaded : rafts)
        {
            const float displaced = (2.0F * loaded.raft_density + 0.4F * loaded.load_density) / WATER_DENSITY;
            ASSERT_TRUE(in_water(*water, loaded.raft).has_value());
            const WaterBodyState state = *in_water(*water, loaded.raft);
            RecordProperty(std::format("displaced_{}{}", loaded.raft_density, jacobi ? "_jacobi" : ""), std::format("{} m3, {} m3 expected", state.submerged_volume, displaced));
            EXPECT_NEAR(state.submerged_volume, displaced, 0.02F) << loaded.raft_density << (jacobi ? " (Jacobi)" : "");
            EXPECT_NEAR(state.surface - (loaded.raft.position().y - 0.25F), 0.25F * displaced, 0.01F) << loaded.raft_density << (jacobi ? " (Jacobi)" : "");
            EXPECT_NEAR(loaded.load.position().y - loaded.raft.position().y, 0.45F, 0.02F) << "the load is not on its raft";
            EXPECT_LT(length(loaded.raft.velocity()), 0.03F) << loaded.raft_density << (jacobi ? " (Jacobi)" : "");
        }
    }
}

TEST_P(WaterPhysicsTest, ALoadBesideTheMiddleTiltsItsRaft)
{
    // The raft of 600 kg with its 400 kg a quarter of a meter from the middle: it leans until the weight of both is above the middle of the
    // water it displaces. (The water that moves with a raft turns with it, too.)
    for (const bool jacobi : on_the_gpu() ? std::vector{false, true} : std::vector{false})
    {
        const std::unique_ptr<PhysicsWorld> simulated = world({}, jacobi);
        WorldWaters waters{*simulated, *m_device};
        const std::unique_ptr<Water> water = waters.create_water(lake("leaning raft", 16.0F));
        open_sides(*water, 16.0F);
        water->fill({.level = 0.0F});
        const Thing raft = put(*simulated, box(1.0F, 0.25F, 1.0F), 300.0F, {.pose = {.position = {0.0F, 0.1F, 0.0F}}, .allow_sleep = false});
        const Thing load = put(*simulated, box(0.5F, 0.2F, 0.5F), 1000.0F, {.pose = {.position = {0.25F, 0.56F, 0.0F}}, .allow_sleep = false});
        run(*simulated, 1200);

        // In the raft's frame, from the middle of its bottom, with t the slope and d = 0.25 m the draught of a level raft: the water displaced
        // has its middle L² t / (12 d) aside and d / 2 + L² t² / (24 d) up; the weight, 0.4 of the load's place aside and 0.43 m up.
        const Quaternion orientation = raft.body->state().pose.orientation;
        const float aside = rotate(conjugate(orientation), load.position() - raft.position()).x;
        float slope = 0.0F;
        for (int round = 0; round < 30; ++round)
        {
            slope = 0.4F * aside / (4.0F / 3.0F - (0.43F - 0.125F - 2.0F / 3.0F * slope * slope));
        }
        const Vector3 deck = rotate(orientation, Vector3{1.0F, 0.0F, 0.0F});
        RecordProperty(jacobi ? "slope_jacobi" : "slope", std::format("{}, {} expected, the load {} m aside", -deck.y / deck.x, slope, aside));
        EXPECT_NEAR(aside, 0.25F, 0.03F) << (jacobi ? "(Jacobi)" : "");
        EXPECT_NEAR(-deck.y / deck.x, slope, 0.005F) << (jacobi ? "(Jacobi)" : "");
        EXPECT_LT(length(raft.velocity()), 0.03F) << (jacobi ? "(Jacobi)" : "");
    }
}

TEST_P(WaterPhysicsTest, ABuoyHoldsWhatHangsUnderIt)
{
    // A buoy of 50 kg with an iron ball of 261 kg under water on a rod below it: it displaces its own weight and that of the ball less the
    // water the ball displaces. (What pulls on it is a joint: that, too, moves the water that moves with it.)
    for (const bool jacobi : on_the_gpu() ? std::vector{false, true} : std::vector{false})
    {
        const std::unique_ptr<PhysicsWorld> simulated = world({}, jacobi);
        WorldWaters waters{*simulated, *m_device};
        // (Another water of the world, which it is not in, comes first.)
        WaterDescription other = lake("beside the buoy's", 8.0F);
        other.domain.minimum_x = 40.0F;
        const std::unique_ptr<Water> beside = waters.create_water(other);
        const std::unique_ptr<Water> water = waters.create_water(lake("buoy", 16.0F, 4.0F));
        open_sides(*water, 16.0F);
        water->fill({.level = 0.0F});
        const Thing buoy = put(*simulated, box(0.5F, 0.25F, 0.5F), 100.0F, {.pose = {.position = {0.0F, 0.05F, 0.0F}}, .allow_sleep = false});
        const Thing iron = put(*simulated, ball(0.2F), 7800.0F, {.pose = {.position = {0.0F, -1.45F, 0.0F}}, .allow_sleep = false});
        const auto rod = simulated->create_joint(DistanceJointDescription{.first = buoy.body->handle(), .second = iron.body->handle(), .length = 1.5F});
        run(*simulated, 1200);
        const float ball_volume = 4.0F / 3.0F * PI * 0.2F * 0.2F * 0.2F;
        const float displaced = 0.05F + ball_volume * 6.8F;
        ASSERT_TRUE(in_water(*water, buoy).has_value());
        const WaterBodyState state = *in_water(*water, buoy);
        RecordProperty(jacobi ? "buoy_jacobi" : "buoy", std::format("{} m3, {} m3 expected", state.submerged_volume, displaced));
        EXPECT_NEAR(state.submerged_volume, displaced, 0.01F) << (jacobi ? "(Jacobi)" : "");
        EXPECT_NEAR(distance(buoy.position(), iron.position()), 1.5F, 0.01F) << (jacobi ? "(Jacobi)" : "");
        EXPECT_LT(length(buoy.velocity()), 0.05F) << (jacobi ? "(Jacobi)" : "");
    }
}

TEST_P(WaterPhysicsTest, FoamLiesOnTheWater)
{
    // A plate of foam 2 cm thick, thirty times lighter than the water it moves with: put on the water it neither leaps nor
    // shakes. The stiffest a body gets.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    WorldWaters waters{*simulated, *m_device};
    const std::unique_ptr<Water> water = waters.create_water(lake("foam", 16.0F));
    open_sides(*water, 16.0F);
    water->fill({.level = 0.0F});
    const Thing plate = put(*simulated, box(0.5F, 0.01F, 0.5F), 30.0F, {.pose = {.position = {0.1F, 0.02F, 0.05F}}, .allow_sleep = false});
    const Thing small = put(*simulated, ball(0.1F), 30.0F, {.pose = {.position = {3.0F, 0.1F, 0.0F}}, .allow_sleep = false});
    float highest = 0.0F;
    float fastest = 0.0F;
    for (int step = 0; step < 600; ++step)
    {
        simulated->step(STEP);
        highest = std::max({highest, plate.position().y, small.position().y - 0.1F});
        fastest = step >= 300 ? std::max({fastest, length(plate.velocity()), length(small.velocity())}) : fastest;
    }
    RecordProperty("highest", std::to_string(highest));
    RecordProperty("fastest", std::to_string(fastest));
    EXPECT_LT(highest, 0.04F) << "it leaps out of the water";
    EXPECT_LT(fastest, 0.05F) << "it does not come to rest";
    EXPECT_NEAR(plate.position().y, 0.0094F, 0.01F);
    EXPECT_NEAR(rotate(plate.body->state().pose.orientation, Vector3{0.0F, 1.0F, 0.0F}).y, 1.0F, 0.01F);
}

TEST_P(WaterPhysicsTest, BodiesSleepOnALakeAndWakeWithIt)
{
    // A raft already as deep in the lake as it floats sleeps; a lake filled higher wakes it, and it floats there; a lake that goes
    // drops it.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const Thing bottom = ground(*simulated, -2.0F);
    WorldWaters waters{*simulated, *m_device};
    std::unique_ptr<Water> water = waters.create_water(lake("rest", 16.0F));
    water->fill({.level = 0.0F});
    const Thing raft = put(*simulated, box(0.5F, 0.25F, 0.5F), 500.0F, {.pose = {.position = {0.375F, 0.0F, 0.125F}}});
    run(*simulated, 120);
    EXPECT_NEAR(raft.position().y, 0.0F, 2e-3F);
    EXPECT_FALSE(raft.body->state().awake) << "still awake after two seconds at rest";
    run(*simulated, 120);
    EXPECT_FALSE(raft.body->state().awake) << "woken by a lake at rest";

    water->fill({.level = 0.5F});
    run(*simulated, 2);
    EXPECT_TRUE(raft.body->state().awake) << "asleep under a lake half a meter higher";
    float lowest = raft.position().y;
    int steps = 0;
    while (raft.body->state().awake && steps < 3600)
    {
        simulated->step(STEP);
        lowest = std::min(lowest, raft.position().y);
        ++steps;
    }
    RecordProperty("steps", std::to_string(steps));
    EXPECT_FALSE(raft.body->state().awake) << "still awake after a minute";
    EXPECT_GT(lowest, -0.01F) << "it fell before the water lifted it";
    ASSERT_TRUE(in_water(*water, raft).has_value());
    EXPECT_NEAR(raft.position().y, in_water(*water, raft)->surface, 0.03F);
    EXPECT_GT(raft.position().y, 0.4F);

    water.reset();
    run(*simulated, 120);
    EXPECT_NEAR(raft.position().y, -1.75F, 0.02F) << "it hangs where the lake was";
}

TEST_P(WaterPhysicsTest, TheWorldsRocksAndGatesStandInTheWater)
{
    // A basin 32 m long behind a kinematic gate, a static rock beyond it: the water stays behind the gate until the world raises
    // it, then flows around the rock.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    WorldWaters waters{*simulated, *m_device};
    const std::unique_ptr<Water> water = waters.create_water({.domain = {.size_x = 32.0F, .size_z = 8.0F}, .coarsest_level = 0, .still_speed = 0.0F, .debug_name = "gate"});
    const std::vector<WaterPoint> behind{{.x = -1.0F, .z = -1.0F}, {.x = 8.0F, .z = -1.0F}, {.x = 8.0F, .z = 9.0F}, {.x = -1.0F, .z = 9.0F}};
    water->fill({.area = behind, .level = 1.0F});
    const Thing gate = put(*simulated, box(0.15F, 1.5F, 5.0F), 1000.0F, {.kind = BodyKind::KINEMATIC, .pose = {.position = {8.15F, 1.0F, 4.0F}}});
    const Thing rock = put(*simulated, make_shape(CompoundShape{{{.shape = ball(0.6F)}, {.shape = box(0.5F, 0.3F, 0.5F), .pose = {.position = {0.0F, 0.3F, 0.4F}}}}}), 1000.0F,
                           {.kind = BodyKind::STATIC, .pose = {.position = {16.0F, 0.0F, 4.0F}}});
    const auto deepest_beyond = [&water](float x) {
        float deepest = 0.0F;
        for (const WaterTileContents& tile : water->read_tiles())
        {
            for (std::uint32_t cell = 0; cell < tile.depths.size(); ++cell)
            {
                const float center = tile.minimum_x + (static_cast<float>(cell % WATER_TILE_CELLS) + 0.5F) * tile.cell_size;
                deepest = center > x ? std::max(deepest, tile.depths[cell]) : deepest;
            }
        }
        return deepest;
    };
    run(*simulated, 60);
    EXPECT_EQ(water->statistics().obstacles, 1U) << "the gate; there is no water at the rock";
    EXPECT_LT(deepest_beyond(9.0F), 1e-3F) << "through the gate";
    const double volume = water->statistics().volume;
    for (int step = 0; step < 60; ++step)
    {
        gate.body->move_kinematic({.position = {8.15F, 1.0F + 0.05F * static_cast<float>(step + 1), 4.0F}}, STEP);
        simulated->step(STEP);
    }
    run(*simulated, 90);
    EXPECT_GT(deepest_beyond(12.0F), 0.05F) << "the gate is still closed";
    EXPECT_GE(water->statistics().obstacles, 2U) << "the rock's two pieces";
    EXPECT_NEAR(water->statistics().volume, volume, 1e-4 * volume);
}

TEST_P(WaterPhysicsTest, BodiesComeAndGoWhileTheWaterRuns)
{
    // Two waters, one of brine: each floats its own layer's ball; a collider added makes a raft lighter, a body destroyed leaves the
    // water; what is not in any water falls.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const Thing bottom = ground(*simulated, -2.0F);
    WorldWaters waters{*simulated, *m_device};
    WaterDescription first = lake("fresh", 8.0F);
    first.coupling.layers = LayerMask::LAYER_1;
    WaterDescription second = lake("brine", 8.0F);
    second.domain.minimum_x = 4.0F;
    second.coupling = {.density = 2000.0F};
    const std::unique_ptr<Water> fresh = waters.create_water(first);
    const std::unique_ptr<Water> brine = waters.create_water(second);
    fresh->fill({.level = 0.0F});
    brine->fill({.level = 0.0F});
    Thing known = put(*simulated, ball(0.4F), 500.0F, {.pose = {.position = {-2.0F, 0.5F, 0.0F}}}, {.category = LayerMask::LAYER_1});
    const Thing unknown = put(*simulated, ball(0.4F), 500.0F, {.pose = {.position = {0.5F, 0.5F, 0.0F}}}, {.category = LayerMask::LAYER_3});
    const Thing denser = put(*simulated, ball(0.4F), 500.0F, {.pose = {.position = {8.0F, 0.5F, 0.0F}}, .allow_sleep = false}, {.category = LayerMask::LAYER_3});
    run(*simulated, 900);
    ASSERT_TRUE(in_water(*fresh, known).has_value());
    EXPECT_NEAR(in_water(*fresh, known)->submerged_share, 0.5F, 0.05F); // (the waves of small lakes)
    EXPECT_FALSE(in_water(*fresh, unknown).has_value());
    EXPECT_NEAR(unknown.position().y, -1.6F, 0.02F);
    ASSERT_TRUE(in_water(*brine, denser).has_value());
    EXPECT_NEAR(in_water(*brine, denser)->submerged_share, 0.25F, 0.05F);

    // Beside the ball in the brine, another of the same body: as deep with twice the mass and the volume.
    const std::unique_ptr<Collider> twin = denser.body->add_collider({.shape = ball(0.4F), .pose = {.position = {0.0F, 0.0F, 1.0F}}, .density = 500.0F, .filter = {.category = LayerMask::LAYER_3}});
    known = {};
    run(*simulated, 900);
    EXPECT_EQ(fresh->statistics().bodies, 0U);
    ASSERT_TRUE(in_water(*brine, denser).has_value());
    EXPECT_NEAR(in_water(*brine, denser)->submerged_share, 0.25F, 0.05F);
    EXPECT_NEAR(in_water(*brine, denser)->submerged_volume, 0.25F * 2.0F * 4.0F / 3.0F * PI * 0.064F, 0.03F);
}

TEST_P(WaterPhysicsTest, TheSameStepsGiveTheSameBits)
{
    const auto play = [this] {
        const std::unique_ptr<PhysicsWorld> simulated = world();
        const Thing bottom = ground(*simulated, -2.0F);
        WorldWaters waters{*simulated, *m_device};
        const std::unique_ptr<Water> water = waters.create_water(lake("bits", 12.0F));
        water->fill({.level = 0.0F});
        std::vector<Thing> things;
        for (int index = 0; index < 12; ++index)
        {
            const float along = static_cast<float>(index);
            things.push_back(put(*simulated, index % 2 == 0 ? box(0.3F, 0.2F, 0.4F) : ball(0.3F), 200.0F + 150.0F * along,
                                 {.pose = {.position = {-3.0F + 0.6F * along, 0.5F + 0.35F * along, 0.2F * static_cast<float>(index % 3)}}, .angular_velocity = {0.3F * along, 1.0F, 0.0F}}));
        }
        run(*simulated, 240);
        std::vector<std::uint32_t> bits;
        for (const Thing& thing : things)
        {
            const RigidBodyState state = thing.body->state();
            bits.append_range(std::bit_cast<std::array<std::uint32_t, 3>>(state.pose.position));
            bits.append_range(std::bit_cast<std::array<std::uint32_t, 3>>(state.linear_velocity));
        }
        for (const WaterTileContents& tile : water->read_tiles())
        {
            bits.append_range(tile.depths | std::views::transform([](float depth) { return std::bit_cast<std::uint32_t>(depth); }));
        }
        return bits;
    };
    EXPECT_EQ(play(), play());
}

TEST_P(WaterPhysicsTest, AsynchronousWorldsHoldWatersToo)
{
    // The step, and the wait for the GPU in it, on the world's thread: the same bits as on the caller's.
    const auto play = [this](bool asynchronous) {
        const std::unique_ptr<PhysicsWorld> simulated = world({.asynchronous_stepping = asynchronous});
        WorldWaters waters{*simulated, *m_device};
        const std::unique_ptr<Water> water = waters.create_water(lake("asynchronous", 12.0F));
        water->fill({.level = 0.0F});
        const Thing floats = put(*simulated, box(0.3F, 0.2F, 0.4F), 400.0F, {.pose = {.position = {0.0F, 0.6F, 0.0F}}});
        for (int step = 0; step < 120; ++step)
        {
            simulated->begin_step(STEP);
            simulated->wait_step();
        }
        EXPECT_GT(simulated->statistics().phase_seconds[std::to_underlying(StepPhase::WATER)], 0.0);
        EXPECT_GT(waters.gpu_seconds(), 0.0);
        EXPECT_GT(waters.step_signal().value, 0U);
        return std::bit_cast<std::array<std::uint32_t, 3>>(floats.position());
    };
    EXPECT_EQ(play(false), play(true));
}

INSTANTIATE_TEST_SUITE_P(Worlds, WaterPhysicsTest, testing::ValuesIn(settings(true)), setting_name);
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(WaterPhysicsTest);

/// What only a world without waters of its own does.
class WaterFluidTest : public WaterPhysicsTest
{
};

TEST_P(WaterFluidTest, AWorldGoesOnWhenItsWatersCannot)
{
    // A water whose cells are far too small for its speed stops the step it fails in; the world's later steps go on without it.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    auto waters = std::make_unique<WorldWaters>(*simulated, *m_device);
    std::unique_ptr<Water> water = waters->create_water(lake("too fast", 8.0F));
    const Thing falls = put(*simulated, ball(0.4F), 500.0F, {.pose = {.position = {0.0F, 20.0F, 0.0F}}});
    water->fill({.level = 0.0F, .velocity = {.x = 1.0e5F}});
    EXPECT_THROW(simulated->step(STEP), WaterError);
    water.reset();
    EXPECT_NO_THROW(run(*simulated, 30));
    EXPECT_LT(falls.position().y, 19.0F);

    // Waters outlive neither what makes them...
    water = waters->create_water(lake("orphan", 8.0F));
    simulated->step(STEP);
    waters.reset();
    EXPECT_NO_THROW(simulated->step(STEP));
    EXPECT_THROW(water->fill({.level = 0.0F}), WaterError);
}

INSTANTIATE_TEST_SUITE_P(Worlds, WaterFluidTest, testing::ValuesIn(settings(false)), setting_name);
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(WaterFluidTest);

/// A device alone.
class WaterPhysicsDeviceTest : public gfx::tests::VulkanDeviceTest
{
};

TEST_F(WaterPhysicsDeviceTest, AWorldThatTakesNoFluidIsRefused)
{
    const std::unique_ptr<PhysicsWorld> nothing = create_physics_world({}, PhysicsBackendKind::NULL_BACKEND);
    EXPECT_THROW((WorldWaters{*nothing, *m_device}), gfx::BackendCapabilityError);
    const std::unique_ptr<PhysicsWorld> simulated = create_physics_world({}, PhysicsBackendKind::REFERENCE);
    EXPECT_THROW((WorldWaters{*simulated, *m_device, {.substeps = 0}}), WaterError);
}

} // namespace
