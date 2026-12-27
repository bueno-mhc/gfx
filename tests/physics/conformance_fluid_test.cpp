// The conformance suite, fluids (PhysicsWorld::add_fluid()): on every backend, what a fluid does to the bodies is applied inside
// the steps, so whatever simulates them, they float. The fluids here are written on the CPU: a force and a torque with known
// outcomes, a pool that lifts balls by Archimedes' law, a mass that moves with a body; and what a world tells them (its bodies, their
// impulses and forces, what their contacts did, its colliders), who sleeps and who wakes, what a fluid that fails does.
#include "conformance_test.hpp"

namespace gfx::tests::conformance
{
namespace
{

using FluidConformanceTest = ConformanceTest;

/// A fluid that does what a function says.
class Doing final : public Fluid
{
public:
    explicit Doing(std::function<void(const FluidStep&, std::vector<FluidLoad>&)> what)
        : m_what{std::move(what)}
    {
    }

    void act(const FluidStep& step,
             std::vector<FluidLoad>& loads) override
    {
        m_what(step, loads);
    }

private:
    std::function<void(const FluidStep&, std::vector<FluidLoad>&)> m_what;
};

/// The body of @p step that @p handle names.
[[nodiscard]] auto
body_of(const FluidStep& step,
        RigidBodyHandle handle) -> const FluidBody&
{
    const auto found = std::ranges::find(step.bodies, handle, &FluidBody::body);
    if (found == step.bodies.end())
    {
        throw std::runtime_error{"the fluid does not see the body"};
    }
    return *found;
}

TEST_P(FluidConformanceTest, WhatAFluidDoesActsInsideTheSteps)
{
    // A force equal to a body's weight, held up for a second: it stays; another beside it falls. A torque about y turns it as its
    // inertia says. Two fluids add up.
    const std::unique_ptr<PhysicsWorld> made = world();
    const Body held = make_body(*made, {.pose = {.position = {.y = 10}}, .angular_damping = 0.0F}, {.shape = sphere(0.5F)});
    const Body free = make_body(*made, {.pose = {.position = {.x = 5, .y = 10}}, .angular_damping = 0.0F}, {.shape = sphere(0.5F)});
    int calls = 0;
    const auto half = std::make_shared<Doing>([&](const FluidStep& step, std::vector<FluidLoad>& loads) {
        EXPECT_FLOAT_EQ(step.seconds, STEP);
        const FluidBody& body = body_of(step, held.body->handle());
        loads.push_back({.body = body.body, .force = -0.5F * body.mass.mass * step.gravity, .torque = {.y = 0.5F * body.mass.inertia.columns[1].y}});
        ++calls;
    });
    made->add_fluid(half);
    made->add_fluid(half);
    advance(*made, 60);
    EXPECT_EQ(calls, 120);
    EXPECT_NEAR(held.body->state().pose.position.y, 10.0F, 1e-3F);
    EXPECT_NEAR(held.body->state().angular_velocity.y, 1.0F, 5e-3F);
    EXPECT_LT(free.body->state().pose.position.y, 6.0F);
    EXPECT_EQ(made->statistics().edits, 0U) << "what a fluid does is no edit of the application's";
}

TEST_P(FluidConformanceTest, BallsFloatInAPoolWhateverSimulatesThem)
{
    // A pool whose surface is y = 0 lifts each ball by the weight of the water it displaces, and slows it: a light one, one half as
    // heavy as water and a heavy one float where Archimedes says; one that is denser goes down to the floor.
    const std::unique_ptr<PhysicsWorld> made = world();
    const Body floor = make_body(*made, {.kind = BodyKind::STATIC}, {.shape = box({.x = 20, .y = 0.5F, .z = 20}), .pose = {.position = {.y = -3.5F}}});
    constexpr float RADIUS = 0.5F;
    const std::array densities{200.0F, 500.0F, 800.0F, 3000.0F};
    std::vector<Body> balls;
    for (std::size_t index = 0; index < densities.size(); ++index)
    {
        balls.push_back(make_body(*made, {.pose = {.position = {.x = 3.0F * static_cast<float>(index), .y = 0.5F}}, .allow_sleep = false},
                                  {.shape = sphere(RADIUS), .density = densities[index]}));
    }
    const auto displaced = [](float height) {
        const float deep = std::clamp(RADIUS - height, 0.0F, 2.0F * RADIUS);
        return PI * deep * deep * (3.0F * RADIUS - deep) / 3.0F;
    };
    const auto pool = std::make_shared<Doing>([&](const FluidStep& step, std::vector<FluidLoad>& loads) {
        for (const FluidBody& body : step.bodies)
        {
            if (body.kind == BodyKind::DYNAMIC)
            {
                const float volume = displaced(body.state.pose.position.y);
                loads.push_back({.body = body.body, .force = -1000.0F * volume * step.gravity - 1500.0F * volume * body.state.linear_velocity});
            }
        }
    });
    made->add_fluid(pool);
    advance(*made, 900);
    for (std::size_t index = 0; index < 3; ++index)
    {
        const RigidBodyState state = balls[index].body->state();
        EXPECT_NEAR(displaced(state.pose.position.y), densities[index] / 1000.0F * 4.0F / 3.0F * PI * RADIUS * RADIUS * RADIUS, 0.005F) << densities[index];
        EXPECT_LT(length(state.linear_velocity), 0.01F) << densities[index];
    }
    EXPECT_NEAR(balls[3].body->state().pose.position.y, -2.5F, 0.02F);
}

TEST_P(FluidConformanceTest, AFluidSeesTheStepItActsIn)
{
    // Bodies of every kind and their colliders; the impulses and forces recorded for the step; a layout that is another when a body
    // or a collider changes, the same while they only move.
    const std::unique_ptr<PhysicsWorld> made = world();
    const Body floor = make_floor(*made);
    const Body moving = make_body(*made, {.pose = {.position = {.x = 4, .y = 30}}, .gravity_scale = 0.5F, .locks = MotionLock::ANGULAR_X},
                                  {.shape = box({.x = 0.5F, .y = 0.25F, .z = 0.5F}), .pose = {.position = {.y = 1.0F}}, .filter = {.category = LayerMask::LAYER_3}});
    const Body carried = make_body(*made, {.kind = BodyKind::KINEMATIC, .pose = {.position = {.x = -4, .y = 5}}}, {.shape = sphere(0.5F)});
    std::vector<std::uint64_t> layouts;
    FluidBody seen{};
    std::vector<FluidCollider> colliders;
    const auto watching = std::make_shared<Doing>([&](const FluidStep& step, std::vector<FluidLoad>&) {
        layouts.push_back(step.layout);
        seen = body_of(step, moving.body->handle());
        colliders.assign(step.colliders.begin(), step.colliders.end());
        EXPECT_EQ(body_of(step, floor.body->handle()).kind, BodyKind::STATIC);
        EXPECT_EQ(body_of(step, carried.body->handle()).kind, BodyKind::KINEMATIC);
        EXPECT_EQ(step.gravity.y, -STANDARD_GRAVITY);
    });
    made->add_fluid(watching);
    made->step(STEP);
    ASSERT_EQ(colliders.size(), 3U);
    EXPECT_EQ(seen.gravity_scale, 0.5F);
    EXPECT_EQ(seen.locks, MotionLock::ANGULAR_X);
    EXPECT_NEAR(seen.mass.mass, 500.0F, 0.1F);
    EXPECT_NEAR(seen.mass.center_of_mass.y, 1.0F, 1e-4F);
    const auto of_moving = std::ranges::find(colliders, moving.collider->handle(), &FluidCollider::collider);
    ASSERT_NE(of_moving, colliders.end());
    EXPECT_EQ(of_moving->body, moving.body->handle());
    EXPECT_EQ(of_moving->layers, LayerMask::LAYER_3);
    EXPECT_EQ(of_moving->pose.position.y, 1.0F);
    EXPECT_EQ(of_moving->shape->kind(), ShapeKind::BOX);

    // An impulse is in the velocities it finds; a force aside of the center is a force and a torque.
    const Vector3 before = moving.body->state().linear_velocity;
    moving.body->apply_linear_impulse({.x = 1000.0F});
    moving.body->apply_force_at({.z = 100.0F}, transform_point(moving.body->state().pose, {.x = 0.5F, .y = 1.0F}));
    moving.body->apply_torque({.x = 7.0F});
    made->step(STEP);
    EXPECT_NEAR(seen.state.linear_velocity.x, before.x + 2.0F, 1e-3F);
    EXPECT_NEAR(seen.state.linear_velocity.y, before.y, 1e-3F);
    EXPECT_NEAR(seen.force.z, 100.0F, 1e-2F);
    EXPECT_NEAR(seen.torque.x, 7.0F, 1e-2F);
    EXPECT_NEAR(seen.torque.y, -50.0F, 0.1F);

    carried.body->move_kinematic({.position = {.x = -4, .y = 5.1F}}, STEP);
    made->step(STEP);
    ASSERT_EQ(layouts.size(), 3U);
    EXPECT_EQ(layouts[1], layouts[0]) << "bodies that move are the same bodies";
    EXPECT_EQ(layouts[2], layouts[0]);
    const std::unique_ptr<Collider> added = moving.body->add_collider({.shape = sphere(0.2F)});
    made->step(STEP);
    EXPECT_NE(layouts[3], layouts[2]);
    EXPECT_EQ(colliders.size(), 4U);
    moving.body->set_kind(BodyKind::STATIC);
    made->step(STEP);
    EXPECT_NE(layouts[4], layouts[3]);
    EXPECT_EQ(seen.kind, BodyKind::STATIC);
}

TEST_P(FluidConformanceTest, WhatContactsDoIsToldTwoStepsLater)
{
    // A box at rest on the floor, which a fluid pushes up with a quarter of its weight: from the third step on the fluid is told
    // that the floor bears the other three quarters; not what an impact did in one step.
    const std::unique_ptr<PhysicsWorld> made = world();
    const Body floor = make_floor(*made);
    const Body resting = make_body(*made, {.pose = {.position = {.y = 0.5F}}, .allow_sleep = false}, {.shape = box({.x = 0.5F, .y = 0.5F, .z = 0.5F})});
    const Body falling = make_body(*made, {.pose = {.position = {.x = 5, .y = 3.0F}}, .allow_sleep = false}, {.shape = sphere(0.5F), .material = {.friction = {}, .restitution = 1.0F}});
    std::vector<Vector3> told;
    float struck = 0.0F;
    const auto lifting = std::make_shared<Doing>([&](const FluidStep& step, std::vector<FluidLoad>& loads) {
        const FluidBody& body = body_of(step, resting.body->handle());
        told.push_back(body.force);
        loads.push_back({.body = body.body, .force = -0.25F * body.mass.mass * step.gravity});
        const FluidBody& ball = body_of(step, falling.body->handle());
        struck = std::max(struck, length(ball.force) / ball.mass.mass);
        loads.push_back({.body = ball.body, .force = {.x = 1e-3F}});
    });
    made->add_fluid(lifting);
    advance(*made, 90);
    const float weight = 1000.0F * STANDARD_GRAVITY;
    EXPECT_EQ(told[0], Vector3{});
    EXPECT_EQ(told[1], Vector3{}) << "one step is not enough to tell a contact that lasts from an impact";
    EXPECT_NEAR(told.back().y, 0.75F * weight, 0.03F * weight);
    EXPECT_NEAR(told.back().x, 0.0F, 0.01F * weight);
    EXPECT_NEAR(resting.body->state().pose.position.y, 0.5F, 0.01F);
    EXPECT_LT(struck, 5.0F * STANDARD_GRAVITY) << "an impact pushes in the step after it";
}

TEST_P(FluidConformanceTest, WhatMovesWithABodyMakesItHeavierForAllButTheGravity)
{
    // Three times its mass moves with a ball: it falls at a quarter of the gravity, an impulse and a torque move it a quarter as much;
    // the application finds its own mass, and once the fluid is gone it falls like any other.
    const std::unique_ptr<PhysicsWorld> made = world();
    const RigidBodyDescription still{.pose = {.position = {.y = 100}}, .linear_damping = 0.0F, .angular_damping = 0.0F};
    const Body slowed = make_body(*made, still, {.shape = sphere(0.5F)});
    made->step(STEP); // (its mass properties are known after a step)
    const float start = slowed.body->state().linear_velocity.y;
    const float mass = slowed.body->mass_properties().mass;
    const float inertia = slowed.body->mass_properties().inertia.columns[1].y;
    float seen = 0.0F;
    auto fluid = std::make_shared<Doing>([&](const FluidStep& step, std::vector<FluidLoad>& loads) {
        const FluidBody& body = body_of(step, slowed.body->handle());
        EXPECT_EQ(body.mass.mass, mass);
        seen = body.state.linear_velocity.x;
        loads.push_back({.body = body.body, .torque = {.y = inertia}, .added_mass = 2.0F * mass});
        loads.push_back({.body = body.body, .added_mass = mass});
    });
    made->add_fluid(fluid);
    advance(*made, 30);
    EXPECT_NEAR(slowed.body->state().linear_velocity.y, start - 0.25F * STANDARD_GRAVITY * 0.5F, 2e-3F);
    EXPECT_NEAR(slowed.body->state().angular_velocity.y, 0.25F * 0.5F, 1e-3F);
    EXPECT_EQ(slowed.body->mass_properties().mass, mass);
    slowed.body->apply_linear_impulse({.x = 8.0F * mass});
    made->step(STEP);
    EXPECT_NEAR(slowed.body->state().linear_velocity.x, 2.0F, 1e-3F);
    EXPECT_NEAR(seen, 2.0F, 1e-3F);
    fluid.reset();
    const float before = slowed.body->state().linear_velocity.y;
    advance(*made, 30);
    EXPECT_NEAR(slowed.body->state().linear_velocity.y, before - STANDARD_GRAVITY * 0.5F, 5e-3F);
    slowed.body->apply_linear_impulse({.x = 2.0F * mass});
    made->step(STEP);
    EXPECT_NEAR(slowed.body->state().linear_velocity.x, 4.0F, 5e-3F) << "still heavier";
    EXPECT_NEAR(slowed.body->mass_properties().mass, mass, 1e-3F * mass);
}

TEST_P(FluidConformanceTest, ALightRaftCarriesTenTimesItsWeight)
{
    // A raft of foam, 100 kg, with a block of 1 000 kg on it, in a pool that moves with half of what the raft displaces: the raft
    // comes to rest where it displaces the weight of both, and stays there.
    const std::unique_ptr<PhysicsWorld> made = world();
    const MotionLock upright = MotionLock::ANGULAR_X | MotionLock::ANGULAR_Y | MotionLock::ANGULAR_Z;
    const Body raft = make_body(*made, {.pose = {.position = {.y = 0.1F}}, .locks = upright, .allow_sleep = false}, {.shape = box({.x = 1.0F, .y = 0.25F, .z = 1.0F}), .density = 50.0F});
    const Body load = make_body(*made, {.pose = {.position = {.y = 0.555F}}, .locks = upright, .allow_sleep = false}, {.shape = box({.x = 0.5F, .y = 0.2F, .z = 0.5F}), .density = 2500.0F});
    float volume = 0.0F;
    const auto pool = std::make_shared<Doing>([&](const FluidStep& step, std::vector<FluidLoad>& loads) {
        const FluidBody& body = body_of(step, raft.body->handle());
        volume = 4.0F * std::clamp(0.25F - body.state.pose.position.y, 0.0F, 0.5F);
        loads.push_back({.body = body.body, .force = -1000.0F * volume * step.gravity - 800.0F * body.state.linear_velocity, .added_mass = 500.0F * volume});
    });
    made->add_fluid(pool);
    advance(*made, 1200);
    EXPECT_NEAR(volume, 1.1F, 0.02F);
    EXPECT_LT(length(raft.body->state().linear_velocity), 0.02F);
    EXPECT_NEAR(load.body->state().pose.position.y - raft.body->state().pose.position.y, 0.45F, 0.02F) << "the load is not on its raft";
}

TEST_P(FluidConformanceTest, SleepingBodiesWakeWhenAFluidSaysSoOrGoes)
{
    // A box asleep on the floor: a fluid's push alone leaves it asleep; one that wakes it moves it; one let go wakes it.
    const std::unique_ptr<PhysicsWorld> made = world();
    const Body floor = make_floor(*made);
    const Body sleeper = make_body(*made, {.pose = {.position = {.y = 0.5F}}}, {.shape = box({.x = 0.5F, .y = 0.5F, .z = 0.5F})});
    FluidLoad load{.body = sleeper.body->handle()};
    auto fluid = std::make_shared<Doing>([&](const FluidStep&, std::vector<FluidLoad>& loads) { loads.push_back(load); });
    made->add_fluid(fluid);
    const auto until_asleep = [&] {
        for (int step = 0; step < 300 && sleeper.body->state().awake; ++step)
        {
            made->step(STEP);
        }
        return !sleeper.body->state().awake;
    };
    ASSERT_TRUE(until_asleep());
    load.force = {.y = 100.0F};
    advance(*made, 30);
    EXPECT_FALSE(sleeper.body->state().awake) << "a push without a wake woke it";

    load = {.body = sleeper.body->handle(), .force = {.y = 2000.0F * STANDARD_GRAVITY}, .wake = true};
    made->step(STEP);
    EXPECT_TRUE(sleeper.body->state().awake);
    advance(*made, 10);
    EXPECT_GT(sleeper.body->state().linear_velocity.y, 1.0F) << "its first force is lost";
    load = {.body = sleeper.body->handle()};
    ASSERT_TRUE(until_asleep());

    fluid.reset();
    made->step(STEP);
    EXPECT_TRUE(sleeper.body->state().awake) << "asleep though its fluid went";
    ASSERT_TRUE(until_asleep());
    advance(*made, 5);
    EXPECT_FALSE(sleeper.body->state().awake);
}

TEST_P(FluidConformanceTest, AFluidThatFailsStopsItsStepAlone)
{
    // What it throws, the step throws; what the application recorded for the step is not lost; the next steps go on.
    const std::unique_ptr<PhysicsWorld> made = world();
    const Body ball = make_body(*made, {.pose = {.position = {.y = 50}}}, {.shape = sphere(0.5F)});
    bool fails = true;
    float gives = 0.0F;
    const auto fluid = std::make_shared<Doing>([&](const FluidStep&, std::vector<FluidLoad>& loads) {
        if (fails)
        {
            throw std::runtime_error{"no water"};
        }
        loads.push_back({.body = ball.body->handle(), .force = {.x = gives}});
    });
    made->add_fluid(fluid);
    EXPECT_THROW(made->step(STEP), std::runtime_error);
    fails = false;
    made->step(STEP);
    EXPECT_NEAR(ball.body->state().linear_velocity.y, -STANDARD_GRAVITY * STEP, 1e-3F) << "the body made for the step that failed";
    gives = std::numeric_limits<float>::quiet_NaN();
    EXPECT_THROW(made->step(STEP), PhysicsError);
    gives = 0.0F;
    advance(*made, 2);
    EXPECT_TRUE(std::isfinite(ball.body->state().linear_velocity.x));
    EXPECT_THROW(made->add_fluid(nullptr), PhysicsError);
}

INSTANTIATE_TEST_SUITE_P(Backends, FluidConformanceTest, testing::ValuesIn(conformance_backends()), conformance_test_name);

} // namespace
} // namespace gfx::tests::conformance
