// Ragdolls on the CPU physics backends: built at the animated pose (the pose read back equals it), kinematic bodies following
// the animation or placed at a pose at once and at rest, activation keeping the animation's velocities, a fall coming to rest
// on the floor with its joints holding,
// the side it lies on, hits, parts kept apart unless asked, the profile's problems named, refusals substituted.
#include <gtest/gtest.h>

import std;
import gfx.core.math;
import gfx.animation;
import gfx.animation.physics;
import gfx.physics;
import gfx.tests.animation_support;

namespace
{

using namespace gfx;
using namespace gfx::animation;

/// The test humanoid's twelve parts.
auto
humanoid_parts() -> std::vector<RagdollPartDescription>
{
    return humanoid_ragdoll_parts(0, 1, 3, 5, {7, 8, 9}, {11, 12, 13}, {14, 15, 16}, {18, 19, 20});
}

/// Joint @p joint of @p local in world space for a character at @p world.
auto
joint_world(const SkeletonView& skeleton,
            std::span<const SoaJointTransform> local,
            JointIndex joint,
            const Transform& world) -> Transform
{
    const JointTransform model = model_transform(skeleton, local, joint);
    return {.position = world.position + rotate(world.orientation, model.translation), .orientation = normalized(world.orientation * model.rotation)};
}

class RagdollTest : public testing::TestWithParam<physics::PhysicsBackendKind>
{
protected:
    void SetUp() override
    {
        m_world = physics::create_physics_world({.debug_name = "ragdoll test"}, GetParam());
        m_floor = m_world->create_rigid_body({.kind = physics::BodyKind::STATIC, .pose = {.position = {.y = -0.5F}}});
        m_floor_collider = m_floor->add_collider({.shape = physics::make_shape(physics::BoxShape{.half_extents = {.x = 20.0F, .y = 0.5F, .z = 20.0F}})});
        m_pose.assign(m_skeleton.view().rest_pose().begin(), m_skeleton.view().rest_pose().end());
    }

    void TearDown() override
    {
        m_ragdoll.reset();
        m_floor_collider.reset();
        m_floor.reset();
        m_world.reset();
    }

    void build(const Transform& world,
               bool simulated = false,
               bool self_collision = false)
    {
        m_profile = {.parts = m_parts, .self_collision = self_collision};
        m_ragdoll.emplace(RagdollBuilder::build(*m_world, m_skeleton.view(), m_profile, m_pose, world, simulated));
    }

    Skeleton m_skeleton = gfx::tests::humanoid();
    std::vector<SoaJointTransform> m_pose{};
    std::vector<RagdollPartDescription> m_parts = humanoid_parts();
    RagdollProfile m_profile{};
    std::unique_ptr<physics::PhysicsWorld> m_world{};
    std::unique_ptr<physics::RigidBody> m_floor{};
    std::unique_ptr<physics::Collider> m_floor_collider{};
    std::optional<RagdollInstance> m_ragdoll{};
};

TEST_P(RagdollTest, ARagdollIsBuiltAtThePoseItIsGiven)
{
    // A bent pose: the pose read back from the bodies is the pose given, the masses sum to the total.
    std::mt19937 generator{3};
    std::uniform_real_distribution<float> angle{-0.4F, 0.4F};
    for (const JointIndex joint : {JointIndex{1}, JointIndex{7}, JointIndex{8}, JointIndex{14}, JointIndex{15}})
    {
        JointTransform transform = pose_joint(m_pose, joint);
        transform.rotation = normalized(Quaternion::from_axis_angle(normalized(Vector3{.x = 1.0F, .y = 0.3F, .z = 0.2F}), angle(generator)) * transform.rotation);
        set_pose_joint(m_pose, joint, transform);
    }
    const Transform world{.position = {.x = 2.0F, .y = 0.05F}, .orientation = Quaternion::from_axis_angle({.y = 1.0F}, 0.7F)};
    build(world);
    ASSERT_EQ(m_ragdoll->part_count(), 12U);
    EXPECT_TRUE(m_ragdoll->notes().empty()) << m_ragdoll->notes().front().refused;
    float mass = 0.0F;
    for (std::uint32_t part = 0; part < m_ragdoll->part_count(); ++part)
    {
        mass += m_ragdoll->part_mass(part);
        EXPECT_EQ(m_ragdoll->part_of(m_ragdoll->skeleton_joint(part)), part);
        EXPECT_EQ(m_ragdoll->joint(part) == nullptr, part == 0);
    }
    EXPECT_NEAR(mass, 70.0F, 1.0e-3F);
    m_world->step(1.0F / 60.0F);
    std::vector<SoaJointTransform> read = m_pose;
    m_ragdoll->read_pose(m_skeleton.view(), read, world);
    for (std::uint32_t joint = 0; joint < m_skeleton.view().joint_count(); ++joint)
    {
        const Transform expected = joint_world(m_skeleton.view(), m_pose, static_cast<JointIndex>(joint), world);
        const Transform found = joint_world(m_skeleton.view(), read, static_cast<JointIndex>(joint), world);
        EXPECT_NEAR(length(found.position - expected.position), 0.0F, 1.0e-4F) << joint;
        EXPECT_NEAR(std::abs(dot(found.orientation, expected.orientation)), 1.0F, 1.0e-5F) << joint;
    }
}

TEST_P(RagdollTest, KinematicPartsFollowTheAnimationAndActivationKeepsItsVelocity)
{
    // The character walks at 1.5 m/s along x: kinematic parts follow; activated, they keep moving at 1.5 m/s.
    Transform world{.position = {.y = 0.02F}};
    build(world);
    constexpr float STEP = 1.0F / 60.0F;
    for (int frame = 0; frame < 10; ++frame)
    {
        world.position.x += 1.5F * STEP;
        m_ragdoll->follow(m_skeleton.view(), m_pose, world, STEP);
        m_world->step(STEP);
    }
    EXPECT_FALSE(m_ragdoll->simulated());
    const Vector3 pelvis = m_ragdoll->body(0).state().pose.position;
    EXPECT_NEAR(pelvis.x, world.position.x, 1.0e-4F);
    const Transform previous{.position = {.x = world.position.x - 1.5F * STEP, .y = world.position.y}};
    m_ragdoll->activate(m_skeleton.view(), m_pose, previous, m_pose, world, STEP);
    EXPECT_TRUE(m_ragdoll->simulated());
    m_world->step(STEP);
    for (std::uint32_t part = 0; part < m_ragdoll->part_count(); ++part)
    {
        EXPECT_NEAR(m_ragdoll->body(part).state().linear_velocity.x, 1.5F, 0.2F) << "part " << part;
    }
}

TEST_P(RagdollTest, PlacedPartsArriveAtOnceAndAtRest)
{
    // A character walking at 1.5 m/s, then turned half round and moved 3 m at once: placed, every part is at the animated
    // pose of the new transform after the next step, at rest (followed, the parts would sweep there at 180 m/s and keep the
    // walk's speed). A simulated ragdoll is not placed.
    Transform world{.position = {.y = 0.02F}};
    build(world);
    constexpr float STEP = 1.0F / 60.0F;
    for (int frame = 0; frame < 5; ++frame)
    {
        world.position.x += 1.5F * STEP;
        m_ragdoll->follow(m_skeleton.view(), m_pose, world, STEP);
        m_world->step(STEP);
    }
    const Transform moved{.position = {.x = world.position.x + 3.0F, .y = 0.02F, .z = 1.0F}, .orientation = Quaternion::from_axis_angle({.y = 1.0F}, 3.1415927F)};
    m_ragdoll->place(m_skeleton.view(), m_pose, moved);
    m_world->step(STEP);
    for (std::uint32_t part = 0; part < m_ragdoll->part_count(); ++part)
    {
        const physics::RigidBodyState state = m_ragdoll->body(part).state();
        const Transform expected = joint_world(m_skeleton.view(), m_pose, m_ragdoll->skeleton_joint(part), moved);
        EXPECT_LT(length(state.pose.position - expected.position), 1.0e-4F) << "part " << part;
        EXPECT_LT(length(state.linear_velocity), 1.0e-4F) << "part " << part;
        EXPECT_LT(length(state.angular_velocity), 1.0e-4F) << "part " << part;
    }
    m_ragdoll->activate_in_place();
    m_world->step(STEP);
    const Vector3 simulated = m_ragdoll->body(0).state().pose.position;
    m_ragdoll->place(m_skeleton.view(), m_pose, world);
    m_world->step(STEP);
    EXPECT_LT(length(m_ragdoll->body(0).state().pose.position - simulated), 0.05F) << "a simulated ragdoll was placed";
}

TEST_P(RagdollTest, AFallComesToRestOnTheFloorWithItsJointsHolding)
{
    // Simulated from a standing pose pushed backward: it falls, rests on its back, stays above the floor, its joints together.
    const Transform world{.position = {.y = 0.02F}};
    build(world, true);
    m_ragdoll->apply_hit(2, m_ragdoll->body(2).state().pose.position, {.z = -40.0F});
    bool rested = false;
    for (int step = 0; step < 600 && !rested; ++step)
    {
        m_world->step(1.0F / 60.0F);
        rested = step > 60 && m_ragdoll->at_rest(0.05F, 0.1F);
    }
    EXPECT_TRUE(rested) << "within 10 s";
    std::vector<SoaJointTransform> read = m_pose;
    m_ragdoll->read_pose(m_skeleton.view(), read, world);
    for (std::uint32_t part = 0; part < m_ragdoll->part_count(); ++part)
    {
        const physics::RigidBodyState state = m_ragdoll->body(part).state();
        EXPECT_TRUE(std::isfinite(state.pose.position.x) && std::isfinite(state.pose.position.y)) << part;
        EXPECT_GT(state.pose.position.y, -0.02F) << "part " << part << " above the floor";
        if (part > 0)
        {
            // The part's joint where its parent part's frame says it is (the joints hold within 2 cm).
            const JointIndex joint = m_ragdoll->skeleton_joint(part);
            const JointIndex parent = m_skeleton.view().parents()[joint];
            const JointTransform parent_model = model_transform(m_skeleton.view(), read, parent);
            const Vector3 expected = parent_model.translation + rotate(parent_model.rotation, pose_joint(m_pose, joint).translation);
            EXPECT_LT(length(model_transform(m_skeleton.view(), read, joint).translation - expected), 0.02F) << "part " << part;
        }
    }
    EXPECT_EQ(m_ragdoll->get_up_side(), GetUpSide::FACE_UP) << "pushed backward: on its back";
    const Transform stand = m_ragdoll->get_up_transform(0.0F);
    EXPECT_NEAR(stand.position.y, 0.0F, 1.0e-6F);
    EXPECT_LT(stand.position.z, 0.0F) << "it fell backward";
}

TEST_P(RagdollTest, HitsPushPartsAndPartsCollideOnlyWhenAsked)
{
    build({.position = {.y = 2.0F}}, true);
    physics::RigidBody& head = m_ragdoll->body(3);
    const Vector3 before = head.state().linear_velocity;
    m_ragdoll->apply_hit(3, head.state().pose.position, {.x = 5.0F});
    m_world->step(1.0F / 240.0F);
    EXPECT_GT(head.state().linear_velocity.x - before.x, 0.3F) << "5 N·s on a few kilograms";

    // Without self-collision a ragdoll's colliders share a negative group of their own (they never collide with one another);
    // with it the group is 0 and only joined parts skip each other.
    const std::int32_t group = m_ragdoll->collider(0).description().filter.group;
    EXPECT_LT(group, 0);
    for (std::uint32_t part = 0; part < m_ragdoll->part_count(); ++part)
    {
        EXPECT_EQ(m_ragdoll->collider(part).description().filter.group, group) << part;
    }
    RagdollInstance first = std::move(*m_ragdoll);
    m_ragdoll.reset();
    build({.position = {.x = 3.0F, .y = 2.0F}});
    EXPECT_LT(m_ragdoll->collider(0).description().filter.group, 0);
    EXPECT_NE(m_ragdoll->collider(0).description().filter.group, group) << "each ragdoll its own group";
    m_ragdoll.reset();
    build({.position = {.x = 6.0F, .y = 2.0F}}, false, true);
    EXPECT_EQ(m_ragdoll->collider(0).description().filter.group, 0);
}

TEST_P(RagdollTest, ProfilesNameEveryProblem)
{
    std::vector<RagdollPartDescription> parts = humanoid_parts();
    parts[1].parent = 5;                 // after itself
    parts[2].joint = 99;                 // not a joint
    parts[3].radius = -1.0F;             // negative
    parts[4].joint = parts[0].joint;     // carried twice
    const RagdollProfile profile{.parts = parts};
    try
    {
        static_cast<void>(RagdollBuilder::build(*m_world, m_skeleton.view(), profile, m_pose, {}));
        FAIL() << "accepted";
    }
    catch (const AnimationError& error)
    {
        const std::string message = error.what();
        EXPECT_NE(message.find("part 1"), std::string::npos) << message;
        EXPECT_NE(message.find("part 2"), std::string::npos) << message;
        EXPECT_NE(message.find("part 3"), std::string::npos) << message;
        EXPECT_NE(message.find("part 4"), std::string::npos) << message;
    }
}

/// Box3D, the reference backend and, where a GPU runs it, the GPU backend (each world on a device of its own).
auto
tested_backends() -> std::vector<physics::PhysicsBackendKind>
{
    std::vector<physics::PhysicsBackendKind> backends{physics::PhysicsBackendKind::BOX3D, physics::PhysicsBackendKind::REFERENCE};
    if (physics::physics_backend_availability(physics::PhysicsBackendKind::GPU_XPBD).available)
    {
        backends.push_back(physics::PhysicsBackendKind::GPU_XPBD);
    }
    return backends;
}

INSTANTIATE_TEST_SUITE_P(Backends, RagdollTest, testing::ValuesIn(tested_backends()),
                         [](const testing::TestParamInfo<physics::PhysicsBackendKind>& information) { return std::string{to_string(information.param)}; });

} // namespace
