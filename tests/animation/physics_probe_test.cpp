// The adaptive layers on real physics worlds (every simulating backend the factory offers, the CPU ones): PhysicsGroundProbe
// answers rays and spheres from the world's queries, characters placed on a box floor, a step and a slope through the
// AnimationSystem (run_probes() between steps, then update()), the same results as the analytic ground where they meet.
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
using namespace gfx::animation::literals;

constexpr AnimationGraphDefinition STANDING = make_animation_graph([](GraphBuilder& graph) { return graph.clip("idle"); });

/// The humanoid's legs (as in the adaptive layers' tests).
auto
humanoid_rig() -> ProceduralRig
{
    ProceduralRig rig{.pelvis = 0, .foot_count = 2, .lean = 2};
    rig.feet[0] = {.thigh = 14, .calf = 15, .foot = 16, .ankle_height = 0.08F};
    rig.feet[1] = {.thigh = 18, .calf = 19, .foot = 20, .ankle_height = 0.08F};
    return rig;
}

class PhysicsProbeTest : public testing::TestWithParam<physics::PhysicsBackendKind>
{
protected:
    void SetUp() override
    {
        m_world = physics::create_physics_world({.debug_name = "probe test"}, GetParam());
    }

    /// A static box of @p half_extents at @p pose.
    void add_box(Vector3 half_extents,
                 const Transform& pose)
    {
        m_bodies.push_back(m_world->create_rigid_body({.kind = physics::BodyKind::STATIC, .pose = pose}));
        m_colliders.push_back(m_bodies.back()->add_collider({.shape = physics::make_shape(physics::BoxShape{.half_extents = half_extents})}));
    }

    std::unique_ptr<physics::PhysicsWorld> m_world{};
    std::vector<std::unique_ptr<physics::RigidBody>> m_bodies{};
    std::vector<std::unique_ptr<physics::Collider>> m_colliders{};
};

TEST_P(PhysicsProbeTest, RaysAndSpheresFindTheWorldsSurfaces)
{
    // A floor whose top is y = 0, a 17 cm step from z = 0.4.
    add_box({.x = 5.0F, .y = 0.5F, .z = 5.0F}, {.position = {.y = -0.5F}});
    add_box({.x = 5.0F, .y = 0.085F, .z = 1.0F}, {.position = {.y = 0.085F, .z = 1.4F}});
    m_world->step(1.0F / 60.0F);
    const PhysicsGroundProbe probe{*m_world};
    const std::array requests{ProbeRequest{.origin = {.y = 1.0F}, .direction = {.y = -1.0F}, .length = 3.0F},
                              ProbeRequest{.origin = {.y = 1.0F, .z = 0.6F}, .direction = {.y = -1.0F}, .length = 3.0F},
                              ProbeRequest{.kind = ProbeKind::SPHERE, .origin = {.y = 0.12F}, .direction = {.z = 1.0F}, .length = 1.0F, .radius = 0.05F},
                              ProbeRequest{.origin = {.y = 1.0F}, .direction = {.y = 1.0F}, .length = 3.0F}};
    std::array<ProbeResult, 4> results{};
    probe.cast(requests, results);
    ASSERT_TRUE(results[0].hit);
    EXPECT_NEAR(results[0].point.y, 0.0F, 1.0e-3F);
    EXPECT_NEAR(results[0].normal.y, 1.0F, 1.0e-3F);
    ASSERT_TRUE(results[1].hit);
    EXPECT_NEAR(results[1].point.y, 0.17F, 1.0e-3F);
    ASSERT_TRUE(results[2].hit) << "the sphere meets the step's riser";
    EXPECT_NEAR(results[2].distance, 0.4F - 0.05F, 6.0e-3F) << "Box3D's casts stop at its 5 mm contact margin";
    EXPECT_NEAR(results[2].normal.z, -1.0F, 1.0e-2F) << "facing back toward the probe";
    EXPECT_FALSE(results[3].hit) << "nothing above";
    EXPECT_EQ(probe.refused(), 0U);
}

TEST_P(PhysicsProbeTest, CharactersStandOnTheWorldThroughTheSystem)
{
    // A floor with a 12 cm step under the left foot (x > 0.05) and the rest at 0; the character's feet placed, its pelvis kept
    // (the right foot is the lower one), the step found ahead while walking toward a riser.
    add_box({.x = 5.0F, .y = 0.5F, .z = 5.0F}, {.position = {.y = -0.5F}});
    add_box({.x = 0.5F, .y = 0.06F, .z = 0.5F}, {.position = {.x = 0.55F, .y = 0.06F}});
    m_world->step(1.0F / 60.0F);
    AnimationLibrary library;
    Skeleton humanoid = gfx::tests::humanoid();
    const SkeletonView view = humanoid.view();
    const ClipHandle idle = library.add_clip(AnimationClip{view, {.name = "idle", .duration = 1.0F}});
    const SkeletonHandle skeleton = library.add_skeleton(std::move(humanoid));
    const AnimationGraphHandle graph = library.add_graph(AnimationGraph{STANDING});
    const ProceduralPosePipeline pipeline{humanoid_rig()};
    AnimationSystem system{library};
    const std::array clips{ClipSlotBinding{.slot = "idle"_clip_slot, .clip = idle}};
    Character character = system.create_character({.graph = graph, .skeleton = skeleton, .clips = clips, .procedural = &pipeline});
    const PhysicsGroundProbe probe{*m_world};
    for (std::uint64_t frame = 0; frame < 90; ++frame)
    {
        system.run_probes(&probe);
        const AnimationFrameReport& report = system.update({.time = static_cast<double>(frame) / 60.0, .delta_seconds = 1.0F / 60.0F, .frame = frame});
        EXPECT_EQ(report.adapted, 1U);
    }
    const auto ankle = [&](JointIndex joint) { return model_transform(view, character.local_pose(), joint).translation; };
    EXPECT_NEAR(ankle(16).y, 0.12F + 0.08F, 0.01F) << "the left ankle on the step";
    EXPECT_NEAR(ankle(20).y, 0.08F, 0.003F) << "the right ankle on the floor";
    EXPECT_EQ(character.procedural_output().feet_on_ground, 2U);
    EXPECT_EQ(probe.refused(), 0U);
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

INSTANTIATE_TEST_SUITE_P(Backends, PhysicsProbeTest, testing::ValuesIn(tested_backends()),
                         [](const testing::TestParamInfo<physics::PhysicsBackendKind>& information) { return std::string{to_string(information.param)}; });

} // namespace
