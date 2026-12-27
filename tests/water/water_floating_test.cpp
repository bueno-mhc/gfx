// The bodies of a WaterSimulation (docs/water-design.md G1), with no physics library's world: on each GPU with the Vulkan validation
// layers, what the waters do to them against what is known of it (Archimedes' law, a free fall, the mean force of a step), what
// an engine that moves them itself is given, how they sleep and wake, and what is refused.
#include "vulkan_test.hpp"

import gfx.physics.enums;
import gfx.physics.interface;
import gfx.physics.shapes;
import gfx.water;

namespace
{

using namespace gfx::water;
namespace physics = gfx::physics;
using gfx::Matrix3;
using gfx::Quaternion;
using gfx::Transform;
using gfx::Vector3;

constexpr float STEP = 1.0F / 60.0F;
constexpr float GRAVITY = physics::STANDARD_GRAVITY;

auto
box(Vector3 half) -> std::shared_ptr<const physics::Shape>
{
    return physics::make_shape(physics::BoxShape{half});
}

/// A body of one shape of @p density at @p position.
auto
body(const std::shared_ptr<const physics::Shape>& shape,
     float density,
     Vector3 position) -> WaterBodyDescription
{
    return {.parts = {{.shape = shape}}, .mass = shape->mass_properties(density), .state = {.pose = {.position = position}}};
}

class WaterFloatingTest : public gfx::tests::VulkanDeviceTest,
                          public testing::WithParamInterface<std::size_t>
{
protected:
    [[nodiscard]] auto physical_device() -> gfx::PhysicalDevice& override
    {
        return m_instance->physical_device(GetParam());
    }

    /// A lake of 16 m x 16 m around the origin, 2 m deep, whose waves leave over its sides.
    static auto lake(WaterSimulation& simulation) -> std::unique_ptr<Water>
    {
        std::unique_ptr<Water> water =
            simulation.create_water({.domain = {.minimum_x = -8.0F, .minimum_z = -8.0F, .size_x = 16.0F, .size_z = 16.0F}, .coarsest_level = 0, .bed = -2.0F, .debug_name = "lake"});
        const std::array<WaterPoint, 4> corners{{{-8.0F, -8.0F}, {8.0F, -8.0F}, {8.0F, 8.0F}, {-8.0F, 8.0F}}};
        for (std::size_t side = 0; side < corners.size(); ++side)
        {
            (void)water->add_boundary(
                {.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = corners[side], .second = corners[(side + 1) % corners.size()], .level = 0.0F, .sponge_width = 3.0F});
        }
        water->fill({.level = 0.0F});
        return water;
    }

    static void run_steps(WaterSimulation& simulation,
                          std::uint32_t count)
    {
        for (std::uint32_t step = 0; step < count; ++step)
        {
            simulation.step(STEP);
        }
    }
};

TEST_P(WaterFloatingTest, BodiesFloatWithNoEngine)
{
    // Nobody moves them: gravity and the lake do. A crate of 400 kg/m³ put askew rights itself and floats two fifths in; its body's
    // frame is a corner of it.
    WaterSimulation simulation{*m_device};
    const std::unique_ptr<Water> water = lake(simulation);
    const std::shared_ptr<const physics::Shape> crate = box({0.6F, 0.3F, 0.5F});
    WaterBodyDescription described = body(crate, 400.0F, {});
    const Vector3 corner{0.6F, 0.3F, 0.5F};
    described.parts[0].pose.position = corner;
    described.mass.center_of_mass = corner;
    described.state.pose = {.position = {-0.5F, 0.0F, -0.5F}, .orientation = Quaternion::from_axis_angle({0.0F, 0.0F, 1.0F}, 0.3F)};
    const WaterBodyHandle floating = simulation.add_body(described);
    run_steps(simulation, 900);
    const physics::RigidBodyState state = simulation.body_state(floating);
    const Vector3 center = transform_point(state.pose, corner);
    ASSERT_EQ(water->bodies().size(), 1U);
    EXPECT_EQ(water->bodies()[0].floating, floating);
    EXPECT_FALSE(water->bodies()[0].body);
    EXPECT_NEAR(water->bodies()[0].submerged_share, 0.4F, 0.01F);
    EXPECT_NEAR(center.y, 0.3F - 0.4F * 0.6F, 0.01F);
    EXPECT_NEAR(rotate(state.pose.orientation, Vector3{0.0F, 1.0F, 0.0F}).y, 1.0F, 1e-3F);
    EXPECT_LT(length(state.linear_velocity), 0.03F);
    EXPECT_NEAR(simulation.body_load(floating).force.y, described.mass.mass * GRAVITY, 0.02F * described.mass.mass * GRAVITY);
}

TEST_P(WaterFloatingTest, WhatTouchesNoWaterFliesAsItWould)
{
    // Thrown and spinning over the lake: it falls, half as heavily as the rest, along its free axes only; it feels no water; its
    // angular momentum stays. With no water at all, the same.
    for (const bool with_water : {true, false})
    {
        WaterSimulation simulation{*m_device};
        const std::unique_ptr<Water> water = with_water ? lake(simulation) : nullptr;
        WaterBodyDescription described = body(box({0.4F, 0.1F, 0.7F}), 500.0F, {0.0F, 30.0F, 0.0F});
        described.gravity_scale = 0.5F;
        described.locks = physics::MotionLock::LINEAR_Z;
        described.state.linear_velocity = {2.0F, 1.0F, 5.0F};
        described.state.angular_velocity = {0.4F, 3.0F, 0.2F};
        const WaterBodyHandle thrown = simulation.add_body(described);
        const auto momentum = [&](const physics::RigidBodyState& state) {
            const Matrix3 turn = Matrix3::from_rotation(state.pose.orientation);
            return turn * described.mass.inertia * transpose(turn) * state.angular_velocity;
        };
        const Vector3 spun = momentum(described.state);
        run_steps(simulation, 60);
        const physics::RigidBodyState state = simulation.body_state(thrown);
        EXPECT_NEAR(state.linear_velocity.x, 2.0F, 1e-4F);
        EXPECT_NEAR(state.linear_velocity.y, 1.0F - 0.5F * GRAVITY, 1e-3F);
        EXPECT_NEAR(state.pose.position.x, 2.0F, 1e-3F);
        EXPECT_NEAR(state.pose.position.y, 30.0F + 1.0F - 0.25F * GRAVITY, 0.02F);
        EXPECT_NEAR(state.pose.position.z, 0.0F, 1e-6F);
        EXPECT_LT(length(momentum(state) - spun), 0.03F * length(spun));
        EXPECT_EQ(simulation.body_load(thrown).force, Vector3{});
        EXPECT_EQ(simulation.body_load(thrown).torque, Vector3{});
    }
}

TEST_P(WaterFloatingTest, AnEngineGivenTheLoadsMovesThemAsTheWaterDid)
{
    // An engine that holds the force of a step over it and adds the gravity ends the step at the velocities the substeps gave: a ball
    // thrown into the lake, then moved by the engine alone.
    WaterSimulation simulation{*m_device};
    const std::unique_ptr<Water> water = lake(simulation);
    WaterBodyDescription described = body(physics::make_shape(physics::SphereShape{0.4F}), 300.0F, {-1.0F, 0.5F, 0.0F});
    described.state.linear_velocity = {1.5F, -2.0F, 0.0F};
    const WaterBodyHandle ball = simulation.add_body(described);
    physics::RigidBodyState engine = described.state;
    float hardest = 0.0F;
    for (int step = 0; step < 300; ++step)
    {
        simulation.move_body(ball, {.state = engine});
        simulation.step(STEP);
        const WaterBodyLoad load = simulation.body_load(ball);
        engine.linear_velocity += STEP * (load.force / described.mass.mass + Vector3{0.0F, -GRAVITY, 0.0F});
        engine.pose.position += STEP * engine.linear_velocity;
        const physics::RigidBodyState carried = simulation.body_state(ball);
        ASSERT_LT(length(carried.linear_velocity - engine.linear_velocity), 2e-3F) << "step " << step;
        hardest = std::max(hardest, length(load.force) / described.mass.mass);
        ASSERT_LT(engine.pose.position.y, 1.0F) << "it leaps out";
    }
    EXPECT_GT(hardest, 2.0F * GRAVITY);
    EXPECT_NEAR(water->bodies().at(0).submerged_share, 0.3F, 0.03F);
}

TEST_P(WaterFloatingTest, ForcesOfTheEngineCountForTheWaterThatMovesAlong)
{
    // A raft pressed down with its own weight more: held by the engine, told so, it floats twice as deep; without being told it would
    // not know. (Its added mass takes a share of every force.)
    WaterSimulation simulation{*m_device};
    const std::unique_ptr<Water> water = lake(simulation);
    const std::shared_ptr<const physics::Shape> raft = box({1.0F, 0.3F, 1.0F});
    const WaterBodyDescription described = body(raft, 300.0F, {});
    const WaterBodyHandle floating = simulation.add_body(described);
    const Vector3 pressing{0.0F, -described.mass.mass * GRAVITY, 0.0F};
    for (int step = 0; step < 900; ++step)
    {
        simulation.move_body(floating, {.state = simulation.body_state(floating), .force = pressing});
        simulation.step(STEP);
    }
    EXPECT_NEAR(water->bodies().at(0).submerged_share, 0.6F, 0.01F);
    EXPECT_NEAR(simulation.body_load(floating).force.y, 2.0F * described.mass.mass * GRAVITY, 0.02F * described.mass.mass * GRAVITY);
}

TEST_P(WaterFloatingTest, SleepingBodiesStayUntilTheirWaterChanges)
{
    // A raft put as deep as it floats, which its engine lets sleep after a step.
    WaterSimulation simulation{*m_device};
    std::unique_ptr<Water> water = lake(simulation);
    WaterBodyDescription described = body(box({0.5F, 0.25F, 0.5F}), 500.0F, {0.125F, 0.0F, 0.125F});
    const WaterBodyHandle asleep = simulation.add_body(described);
    simulation.step(STEP);
    described.state.awake = false;
    simulation.move_body(asleep, {.state = described.state});
    for (int step = 0; step < 30; ++step)
    {
        simulation.step(STEP);
        ASSERT_FALSE(simulation.body_load(asleep).wake) << "step " << step;
        ASSERT_EQ(simulation.body_load(asleep).force, Vector3{}) << "what sleeps is not pushed";
        ASSERT_EQ(simulation.body_state(asleep), described.state);
    }
    ASSERT_EQ(water->bodies().size(), 1U);
    EXPECT_NEAR(water->bodies()[0].force.y, described.mass.mass * GRAVITY, 0.01F * described.mass.mass * GRAVITY);

    // Water half a meter higher: it wakes, pushed in the same step.
    water->fill({.level = 0.5F});
    int steps = 0;
    while (!simulation.body_load(asleep).wake && steps < 5)
    {
        simulation.move_body(asleep, {.state = described.state});
        simulation.step(STEP);
        ++steps;
    }
    EXPECT_TRUE(simulation.body_load(asleep).wake);
    EXPECT_GT(simulation.body_load(asleep).force.y, described.mass.mass * GRAVITY);
    EXPECT_TRUE(simulation.body_state(asleep).awake);

    // A lake that goes wakes it too.
    simulation.move_body(asleep, {.state = described.state});
    simulation.step(STEP);
    simulation.move_body(asleep, {.state = described.state});
    water.reset();
    EXPECT_EQ(simulation.water_count(), 1U);
    simulation.step(STEP);
    EXPECT_EQ(simulation.water_count(), 0U);
    EXPECT_TRUE(simulation.body_load(asleep).wake);
}

TEST_P(WaterFloatingTest, WatersOverOneAnotherLiftTogether)
{
    // Oil on water, two waters of the same place: a ball in both is lifted by both, each substep anew.
    WaterSimulation simulation{*m_device};
    const auto layer = [&simulation](float density) {
        std::unique_ptr<Water> made = simulation.create_water({.domain = {.minimum_x = -4.0F, .minimum_z = -4.0F, .size_x = 8.0F, .size_z = 8.0F},
                                                               .coarsest_level = 0,
                                                               .coupling = {.density = density, .drag = 0.0F, .added_mass = 0.0F, .damping = 0.0F},
                                                               .bed = -2.0F});
        made->fill({.level = 0.0F});
        return made;
    };
    const std::unique_ptr<Water> light = layer(300.0F);
    const std::unique_ptr<Water> heavy = layer(700.0F);
    const WaterBodyDescription described = body(physics::make_shape(physics::SphereShape{0.4F}), 500.0F, {0.0F, 0.0F, 0.0F});
    const WaterBodyHandle ball = simulation.add_body(described);
    simulation.step(STEP);
    const float lift = 0.5F * described.mass.mass / 500.0F * 1000.0F * GRAVITY;
    EXPECT_NEAR(simulation.body_load(ball).force.y, lift, 0.01F * lift);
    EXPECT_NEAR(simulation.body_state(ball).pose.position.y, 0.0F, 1e-3F);
}

TEST_P(WaterFloatingTest, HandlesNameTheirBodiesAndWhatCannotFloatIsRefused)
{
    WaterSimulation simulation{*m_device};
    const std::unique_ptr<Water> water = lake(simulation);
    const std::shared_ptr<const physics::Shape> shape = box({0.3F, 0.3F, 0.3F});
    const WaterBodyDescription good = body(shape, 500.0F, {});
    const WaterBodyHandle first = simulation.add_body(good);
    const WaterBodyHandle second = simulation.add_body(body(shape, 700.0F, {3.0F, 0.0F, 0.0F}));
    simulation.step(STEP);
    EXPECT_EQ(water->bodies().size(), 2U);
    simulation.remove_body(first);
    const WaterBodyHandle third = simulation.add_body(body(shape, 900.0F, {-3.0F, 0.0F, 0.0F}));
    EXPECT_NE(third, first);
    simulation.step(STEP);
    ASSERT_EQ(water->bodies().size(), 2U);
    EXPECT_TRUE(std::ranges::contains(water->bodies(), second, &WaterBodyState::floating));
    EXPECT_TRUE(std::ranges::contains(water->bodies(), third, &WaterBodyState::floating));
    EXPECT_THROW(simulation.move_body(first, {}), WaterError);
    EXPECT_THROW((void)simulation.body_load(first), WaterError);
    EXPECT_THROW((void)simulation.body_state(first), WaterError);
    EXPECT_THROW(simulation.remove_body(first), WaterError);
    EXPECT_THROW(simulation.remove_body({}), WaterError);

    const float nothing = std::numeric_limits<float>::quiet_NaN();
    const auto refused = [&](const std::function<void(WaterBodyDescription&)>& spoil, std::string_view because) {
        WaterBodyDescription bad = good;
        spoil(bad);
        try
        {
            (void)simulation.add_body(bad);
            ADD_FAILURE() << "accepted: " << because;
        }
        catch (const WaterError& error)
        {
            EXPECT_NE(std::string_view{error.what()}.find(because), std::string_view::npos) << error.what();
        }
    };
    const std::vector<Vector3> corners{{0.0F, 0.0F, 0.0F}, {1.0F, 0.0F, 0.0F}, {0.0F, 0.0F, 1.0F}};
    const std::vector<std::array<std::uint32_t, 3>> triangles{{0, 2, 1}};
    refused([](WaterBodyDescription& bad) { bad.parts.clear(); }, "no part");
    refused([](WaterBodyDescription& bad) { bad.parts[0].shape = nullptr; }, "without a shape");
    refused([&](WaterBodyDescription& bad) { bad.parts[0].shape = physics::make_shape(physics::TriangleMeshShape{{.vertices = corners, .triangles = triangles}}); }, "a triangle mesh");
    refused([](WaterBodyDescription& bad) { bad.mass.mass = 0.0F; }, "a mass of 0 kg");
    refused([](WaterBodyDescription& bad) { bad.mass.inertia = physics::MassProperties{}.inertia; }, "an inertia");
    refused([&](WaterBodyDescription& bad) { bad.state.linear_velocity.x = nothing; }, "not finite");
    EXPECT_THROW(simulation.move_body(second, {.force = {nothing, 0.0F, 0.0F}}), WaterError);
    EXPECT_THROW(simulation.set_gravity(-1.0F), WaterError);
    simulation.set_gravity(1.0F);
    EXPECT_EQ(simulation.description().gravity, 1.0F);
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         WaterFloatingTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& parameter) { return std::format("Device{}", parameter.param); });
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(WaterFloatingTest);

} // namespace
