// A water stepped on its own (water::WaterSimulation) and one in a GPU world with nothing else that moves: the same bits, tile by
// tile, step by step - two ways to step one solver.
#include "water_test.hpp"

import gfx.water;

namespace
{

using namespace gfx::physics;
using namespace gfx::water;
using namespace gfx::tests::water;
namespace gpu = gfx::physics::gpu_xpbd;
using gfx::Transform;
using gfx::Vector3;

using GpuXpbdWaterSimulationTest = WaterTest;

TEST_P(GpuXpbdWaterSimulationTest, AWaterOnItsOwnHasTheBitsOfOneInAWorld)
{
    // A lake above a stream in a wide valley, a gate that rises between them, a turned rock below it: levels and their seams, regions,
    // boundaries, obstacles that stand and move, and water that appears too fast for its updates (the step is run again).
    const WaterDescription described{.domain = {.minimum_x = -64.0F, .minimum_z = -32.0F, .size_x = 128.0F, .size_z = 64.0F}, .coarsest_level = 3, .debug_name = "valley"};
    Bathymetry valley{.minimum_x = -64.0F, .minimum_z = -32.0F, .spacing = 2.0F, .count_x = 65, .count_z = 33};
    for (std::uint32_t z = 0; z < valley.count_z; ++z)
    {
        for (std::uint32_t x = 0; x < valley.count_x; ++x)
        {
            const float across = 2.0F * static_cast<float>(z) - 32.0F;
            valley.heights.push_back(-0.02F * static_cast<float>(x) + 0.004F * across * across);
        }
    }
    const auto furnish = [&](Water& water) {
        water.set_bathymetry(valley);
        water.fill({.area = rectangle(-65.0F, -33.0F, -6.0F, 33.0F), .level = 2.0F});
        water.fill({.area = rectangle(-6.0F, -33.0F, 65.0F, 33.0F), .level = -0.5F});
        (void)water.add_region({.mode = WaterRegionMode::RIVER, .area = rectangle(6.0F, -33.0F, 65.0F, 33.0F)});
        (void)water.add_boundary({.kind = WaterBoundaryKind::INFLOW_DISCHARGE, .first = {.x = -64.0F, .z = -2.0F}, .second = {.x = -64.0F, .z = 2.0F}, .discharge = 3.0F});
        (void)water.add_boundary({.kind = WaterBoundaryKind::OUTFLOW_FREE, .first = {.x = 64.0F, .z = -8.0F}, .second = {.x = 64.0F, .z = 8.0F}});
        water.set_rendering(true);
    };
    const std::shared_ptr<const Shape> rock = make_shape(BoxShape{{1.5F, 2.0F, 1.0F}});
    const std::shared_ptr<const Shape> leaf = make_shape(BoxShape{{0.5F, 3.0F, 32.0F}});
    const Transform rock_pose{.position = {4.0F, 0.0F, 1.0F}, .orientation = gfx::Quaternion::from_axis_angle({.y = 1.0F}, 0.5F)};

    const std::unique_ptr<PhysicsWorld> simulated = world(1);
    const std::unique_ptr<RigidBody> rock_body = simulated->create_rigid_body({.kind = BodyKind::STATIC, .pose = rock_pose});
    const std::unique_ptr<Collider> rock_collider = rock_body->add_collider({.shape = rock});
    const std::unique_ptr<RigidBody> gate = simulated->create_rigid_body({.kind = BodyKind::KINEMATIC, .pose = {.position = {-6.0F, 1.0F, 0.0F}}});
    const std::unique_ptr<Collider> gate_collider = gate->add_collider({.shape = leaf});
    const std::unique_ptr<Water> held = gpu::create_water(*simulated, described);
    furnish(*held);

    WaterSimulation simulation{*m_device, {.gravity = GRAVITY, .substeps = 1}};
    (void)simulation.add_obstacle({.shape = rock, .pose = rock_pose});
    const WaterObstacleHandle free_gate = simulation.add_obstacle({.shape = leaf, .pose = {.position = {-6.0F, 1.0F, 0.0F}}, .kinematic = true});
    const std::unique_ptr<Water> alone = simulation.create_water(described);
    furnish(*alone);

    std::uint32_t replays = 0;
    std::uint32_t levels = 0;
    for (std::uint32_t step = 0; step < 45; ++step)
    {
        if (step == 30)
        {
            for (Water* water : {held.get(), alone.get()})
            {
                water->fill({.area = rectangle(-40.0F, -6.0F, -30.0F, 6.0F), .level = 60.0F});
            }
        }
        // (The world's gate is where its last step brought it, and goes where it is told in this one.)
        const Transform pose = gate->state().pose;
        Vector3 velocity{};
        if (step >= 5 && step < 20)
        {
            const Vector3 target{-6.0F, 1.0F + 0.3F * static_cast<float>(step - 4), 0.0F};
            gate->move_kinematic({.position = target}, STEP);
            velocity = (target - pose.position) / STEP;
        }
        simulation.move_obstacle(free_gate, pose, velocity);
        simulated->step(STEP);
        simulation.step(STEP);
        const WaterStatistics in_world = held->statistics();
        const WaterStatistics on_its_own = alone->statistics();
        ASSERT_EQ(on_its_own.volume, in_world.volume) << "step " << step;
        ASSERT_EQ(on_its_own.boundary_volume, in_world.boundary_volume) << "step " << step;
        ASSERT_EQ(on_its_own.level_tiles, in_world.level_tiles) << "step " << step;
        ASSERT_EQ(on_its_own.updates_per_substep, in_world.updates_per_substep) << "step " << step;
        ASSERT_EQ(on_its_own.replays, in_world.replays) << "step " << step;
        replays += in_world.replays;
        levels = std::max(levels, static_cast<std::uint32_t>(std::ranges::count_if(in_world.level_tiles, [](std::uint32_t tiles) { return tiles > 0; })));
        if (step % 15 == 14)
        {
            ASSERT_EQ(alone->read_tiles(), held->read_tiles()) << "step " << step;
        }
    }
    EXPECT_GT(levels, 1U);
    EXPECT_GT(held->statistics().obstacles, 0U);
    EXPECT_GT(held->statistics().maximum_speed, 0.5F);
    EXPECT_GT(replays, 0U);
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         GpuXpbdWaterSimulationTest,
                         testing::ValuesIn(physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& parameter) { return "Device" + std::to_string(parameter.param); });
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(GpuXpbdWaterSimulationTest);

} // namespace
