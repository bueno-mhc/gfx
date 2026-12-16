// Active ragdolls on the CPU physics backends: muscles hold the animated pose (a standing ragdoll held up by its root assist
// keeps its parts within a few degrees), a hit weakens and staggers it and it recovers, random hits never break it (states
// finite, joints together, resets reported), a ragdoll placed in another pose before its first step keeps its joints
// together, the same hit topples it with little balance left, a fall is detected and the
// controller goes limp, the system's torques are the same
// on 1 and 8 threads, and the cost of 50 controllers (printed).
#include <gtest/gtest.h>

import std;
import gfx.core.math;
import gfx.core.jobs;
import gfx.animation;
import gfx.animation.physics;
import gfx.physics;
import gfx.tests.animation_support;

namespace
{

using namespace gfx;
using namespace gfx::animation;

auto
humanoid_parts() -> std::vector<RagdollPartDescription>
{
    return humanoid_ragdoll_parts(0, 1, 3, 5, {7, 8, 9}, {11, 12, 13}, {14, 15, 16}, {18, 19, 20});
}

class ActiveRagdollTest : public testing::TestWithParam<physics::PhysicsBackendKind>
{
protected:
    void SetUp() override
    {
        m_world = physics::create_physics_world({.debug_name = "active ragdoll test"}, GetParam());
        m_floor = m_world->create_rigid_body({.kind = physics::BodyKind::STATIC, .pose = {.position = {.y = -0.5F}}});
        m_floor_collider = m_floor->add_collider({.shape = physics::make_shape(physics::BoxShape{.half_extents = {.x = 30.0F, .y = 0.5F, .z = 30.0F}})});
        m_pose.assign(m_skeleton.view().rest_pose().begin(), m_skeleton.view().rest_pose().end());
    }

    void TearDown() override
    {
        m_controllers.clear();
        m_ragdolls.clear();
        m_floor_collider.reset();
        m_floor.reset();
        m_world.reset();
    }

    /// A simulated ragdoll standing at @p world, with a controller.
    auto add(const Transform& world,
             const ActiveRagdollDescription& description) -> ActiveRagdollController&
    {
        m_ragdolls.push_back(std::make_unique<RagdollInstance>(
            RagdollBuilder::build(*m_world, m_skeleton.view(), {.parts = m_parts}, m_pose, world, true)));
        m_controllers.push_back(std::make_unique<ActiveRagdollController>(*m_ragdolls.back(), m_skeleton.view(), description));
        return *m_controllers.back();
    }

    /// One step of every controller toward the rest pose.
    void step(std::span<RagdollEntry> entries,
              RagdollSystem& system)
    {
        system.before_step(entries, STEP);
        m_world->step(STEP);
    }

    static constexpr float STEP = 1.0F / 60.0F;
    Skeleton m_skeleton = gfx::tests::humanoid();
    std::vector<SoaJointTransform> m_pose{};
    std::vector<RagdollPartDescription> m_parts = humanoid_parts();
    std::unique_ptr<physics::PhysicsWorld> m_world{};
    std::unique_ptr<physics::RigidBody> m_floor{};
    std::unique_ptr<physics::Collider> m_floor_collider{};
    std::vector<std::unique_ptr<RagdollInstance>> m_ragdolls{};
    std::vector<std::unique_ptr<ActiveRagdollController>> m_controllers{};
};

/// The standing assist: the root held where the animation puts it.
constexpr ActiveRagdollDescription STANDING{.root_assist_force = 4000.0F, .root_assist_torque = 1500.0F};

TEST_P(ActiveRagdollTest, MusclesHoldThePoseAHitStaggersAndTheRagdollRecovers)
{
    const Transform world{.position = {.y = 0.02F}};
    ActiveRagdollController& controller = add(world, STANDING);
    RagdollSystem system;
    std::array entries{RagdollEntry{.controller = &controller, .previous_local = m_pose, .local = m_pose, .world = world}};
    for (int frame = 0; frame < 120; ++frame)
    {
        step(entries, system);
    }
    const float settled = controller.report().largest_error;
    EXPECT_LT(settled, 0.12F) << "standing: every part within 7° of the pose";
    EXPECT_FALSE(controller.report().fallen);

    // The chest hit sideways: weakened, staggered, then back.
    const RagdollHit hit = controller.hit(2, controller.ragdoll().body(2).state().pose.position, {.x = 60.0F});
    EXPECT_EQ(hit.part, 2U);
    EXPECT_NEAR(controller.strength(2), 0.2F, 1.0e-6F);
    EXPECT_GT(controller.strength(1), controller.strength(2)) << "the neighbour less";
    float largest = 0.0F;
    for (int frame = 0; frame < 30; ++frame)
    {
        step(entries, system);
        largest = std::max(largest, controller.report().largest_error);
    }
    EXPECT_GT(largest, settled * 1.5F) << "staggered";
    for (int frame = 0; frame < 150; ++frame)
    {
        step(entries, system);
    }
    EXPECT_NEAR(controller.strength(2), 1.0F, 1.0e-6F) << "recovered within the recovery time";
    EXPECT_LT(controller.report().largest_error, 0.15F) << "back to the pose";
    EXPECT_FALSE(controller.report().fallen);
}

TEST_P(ActiveRagdollTest, RandomHitsNeverBreakARagdoll)
{
    const Transform world{.position = {.y = 0.02F}};
    ActiveRagdollController& controller = add(world, STANDING);
    RagdollSystem system;
    std::array entries{RagdollEntry{.controller = &controller, .previous_local = m_pose, .local = m_pose, .world = world}};
    std::mt19937 generator{17};
    std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
    std::uniform_int_distribution<std::uint32_t> part{0, 11};
    for (int frame = 0; frame < 600; ++frame)
    {
        if (frame % 20 == 0)
        {
            const std::uint32_t hit = part(generator);
            controller.hit(hit, controller.ragdoll().body(hit).state().pose.position, Vector3{.x = unit(generator), .y = unit(generator), .z = unit(generator)} * 150.0F);
        }
        step(entries, system);
        for (std::uint32_t index = 0; index < controller.ragdoll().part_count(); ++index)
        {
            const physics::RigidBodyState state = controller.ragdoll().body(index).state();
            ASSERT_TRUE(std::isfinite(state.pose.position.x) && std::isfinite(state.linear_velocity.y)) << "frame " << frame << " part " << index;
            if (frame % 20 != 0)
            {
                // The step a hit lands in moves as the impulse makes it; the guard slows parts from the next one.
                ASSERT_LT(length(state.angular_velocity), 41.0F * 3.0F) << "frame " << frame << " part " << index;
            }
        }
    }
}

TEST_P(ActiveRagdollTest, ARagdollPlacedBeforeItsFirstStepKeepsItsJointsTogether)
{
    // Built in the T-pose (kinematic), placed with its arms down and activated before its first step — as a character's
    // ragdoll made at load is put at its animated pose —, then pushed three times: every joint stays together (within 6 cm:
    // Box3D's joints give a little under the falls) and the controller never resets it. Joints made from the poses at the
    // step's end pivoted where the T-pose had them: the elbows came apart 30 cm on every backend and the guard reset the
    // ragdoll to its animated pose again and again.
    const Transform world{.position = {.y = 0.02F}};
    m_ragdolls.push_back(std::make_unique<RagdollInstance>(RagdollBuilder::build(*m_world, m_skeleton.view(), {.parts = m_parts}, m_pose, world)));
    RagdollInstance& ragdoll = *m_ragdolls.back();
    for (const auto& [joint, angle] : {std::pair{7U, -1.3F}, std::pair{11U, 1.3F}})
    {
        JointTransform transform = soa_joint(m_pose[joint / 4], joint % 4);
        transform.rotation = Quaternion::from_axis_angle({.z = 1.0F}, angle);
        set_soa_joint(m_pose[joint / 4], joint % 4, transform);
    }
    ragdoll.place(m_skeleton.view(), m_pose, world);
    ragdoll.activate(m_skeleton.view(), m_pose, world, m_pose, world, STEP);
    m_controllers.push_back(std::make_unique<ActiveRagdollController>(ragdoll, m_skeleton.view(), STANDING));
    ActiveRagdollController& controller = *m_controllers.back();

    // Each child's joint in its parent's frame after the first step, at the placed pose (the bodies' origins are their joints).
    RagdollSystem system;
    std::array entries{RagdollEntry{.controller = &controller, .previous_local = m_pose, .local = m_pose, .world = world}};
    step(entries, system);
    std::vector<Vector3> anchors(ragdoll.part_count());
    for (std::uint32_t part = 1; part < ragdoll.part_count(); ++part)
    {
        const physics::RigidBodyState parent = ragdoll.body(m_parts[part].parent).state();
        anchors[part] = rotate(conjugate(parent.pose.orientation), ragdoll.body(part).state().pose.position - parent.pose.position);
    }
    float largest_gap = 0.0F;
    std::uint32_t resets = 0;
    for (int frame = 0; frame < 600; ++frame)
    {
        if (frame == 120 || frame == 300 || frame == 450)
        {
            controller.set_balance(frame == 120 ? 0.4F : 0.16F);
            for (std::uint32_t part = 0; part < ragdoll.part_count(); ++part)
            {
                ragdoll.body(part).apply_linear_impulse(Vector3{.x = 3.0F} * ragdoll.part_mass(part));
            }
        }
        step(entries, system);
        resets += controller.report().reset ? 1U : 0U;
        for (std::uint32_t part = 1; part < ragdoll.part_count(); ++part)
        {
            const physics::RigidBodyState parent = ragdoll.body(m_parts[part].parent).state();
            const physics::RigidBodyState child = ragdoll.body(part).state();
            largest_gap = std::max(largest_gap, length(parent.pose.position + rotate(parent.pose.orientation, anchors[part]) - child.pose.position));
        }
    }
    EXPECT_LT(largest_gap, 0.06F) << "every joint together";
    EXPECT_EQ(resets, 0U) << "never reset to the animated pose";
}

TEST_P(ActiveRagdollTest, AHitRagdollWithLittleBalanceLeftFalls)
{
    // The hit a standing ragdoll shrugs off with its whole balance (above) topples it with a tenth of it: the assist no longer
    // carries its weight, it is found fallen and goes limp.
    const Transform world{.position = {.y = 0.02F}};
    ActiveRagdollController& controller = add(world, STANDING);
    RagdollSystem system;
    std::array entries{RagdollEntry{.controller = &controller, .previous_local = m_pose, .local = m_pose, .world = world}};
    for (int frame = 0; frame < 120; ++frame)
    {
        step(entries, system);
    }
    ASSERT_FALSE(controller.report().fallen);
    EXPECT_EQ(controller.balance(), 1.0F);
    controller.set_balance(0.1F);
    EXPECT_NEAR(controller.balance(), 0.1F, 1.0e-6F);
    controller.hit(2, controller.ragdoll().body(2).state().pose.position, {.x = 60.0F});
    bool fallen = false;
    for (int frame = 0; frame < 300 && !fallen; ++frame)
    {
        step(entries, system);
        fallen = controller.report().fallen;
    }
    EXPECT_TRUE(fallen) << "a tenth of the balance does not carry the body";
    EXPECT_EQ(controller.mode(), RagdollMode::PASSIVE);
    controller.recover();
    EXPECT_NEAR(controller.balance(), 0.1F, 1.0e-6F) << "recover() keeps the balance the game set";

    // Clamped to [0, 1]; NaN counts as none.
    controller.set_balance(3.0F);
    EXPECT_EQ(controller.balance(), 1.0F);
    controller.set_balance(-1.0F);
    EXPECT_EQ(controller.balance(), 0.0F);
    controller.set_balance(std::numeric_limits<float>::quiet_NaN());
    EXPECT_EQ(controller.balance(), 0.0F);
}

TEST_P(ActiveRagdollTest, AFallIsDetectedAndTheRagdollGoesLimp)
{
    // Without the root assist the muscles alone cannot balance: it falls, is found fallen, goes limp; recover() brings the
    // muscles back.
    const Transform world{.position = {.y = 0.02F}};
    ActiveRagdollController& controller = add(world, {});
    RagdollSystem system;
    std::array entries{RagdollEntry{.controller = &controller, .previous_local = m_pose, .local = m_pose, .world = world}};
    controller.hit(2, controller.ragdoll().body(2).state().pose.position, {.z = 80.0F});
    bool fallen = false;
    for (int frame = 0; frame < 300 && !fallen; ++frame)
    {
        step(entries, system);
        fallen = controller.report().fallen;
    }
    EXPECT_TRUE(fallen);
    EXPECT_EQ(controller.mode(), RagdollMode::PASSIVE);
    controller.recover();
    EXPECT_EQ(controller.mode(), RagdollMode::ACTIVE);
    EXPECT_NEAR(controller.strength(0), 1.0F, 1.0e-6F);
}

TEST_P(ActiveRagdollTest, TheSystemsTorquesAreTheSameOnAnyNumberOfThreads)
{
    // Eight ragdolls side by side, hit alike, stepped on 1 then 8 threads in two worlds: the same poses, bit for bit.
    const auto run = [&](JobScheduler* scheduler) {
        TearDown();
        SetUp();
        std::vector<RagdollEntry> entries;
        for (int index = 0; index < 8; ++index)
        {
            const Transform world{.position = {.x = static_cast<float>(index) * 2.0F, .y = 0.02F}};
            ActiveRagdollController& controller = add(world, STANDING);
            entries.push_back({.controller = &controller, .previous_local = m_pose, .local = m_pose, .world = world, .update_interval = index % 3 == 0 ? 2U : 1U});
        }
        RagdollSystem system{scheduler};
        std::vector<Vector3> positions;
        for (int frame = 0; frame < 90; ++frame)
        {
            if (frame == 30)
            {
                for (auto& controller : m_controllers)
                {
                    controller->hit(3, controller->ragdoll().body(3).state().pose.position, {.x = 30.0F});
                }
            }
            step(entries, system);
        }
        for (auto& ragdoll : m_ragdolls)
        {
            for (std::uint32_t part = 0; part < ragdoll->part_count(); ++part)
            {
                positions.push_back(ragdoll->body(part).state().pose.position);
            }
        }
        return positions;
    };
    InlineJobScheduler inline_scheduler;
    ThreadJobScheduler threads{8};
    const std::vector<Vector3> one = run(&inline_scheduler);
    const std::vector<Vector3> eight = run(&threads);
    ASSERT_EQ(one.size(), eight.size());
    for (std::size_t index = 0; index < one.size(); ++index)
    {
        using Bits = std::array<std::uint32_t, 3>;
        ASSERT_EQ(std::bit_cast<Bits>(one[index]), std::bit_cast<Bits>(eight[index])) << index;
    }
}

TEST_P(ActiveRagdollTest, MeasurementOfFiftyActiveRagdolls)
{
    // 50 standing ragdolls of 12 parts: before_step() on one thread (the physics step excluded).
    std::vector<RagdollEntry> entries;
    for (int index = 0; index < 50; ++index)
    {
        const Transform world{.position = {.x = static_cast<float>(index % 10) * 2.0F, .y = 0.02F, .z = static_cast<float>(index / 10) * 2.0F}};
        ActiveRagdollController& controller = add(world, STANDING);
        entries.push_back({.controller = &controller, .previous_local = m_pose, .local = m_pose, .world = world});
    }
    RagdollSystem system;
    std::vector<double> times;
    for (int frame = 0; frame < 60; ++frame)
    {
        const auto start = std::chrono::steady_clock::now();
        system.before_step(entries, STEP);
        times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        m_world->step(STEP);
    }
    std::ranges::sort(times);
    std::println("{}: 50 active ragdolls × 12 parts: before_step {:.3f} ms on 1 thread (median)", to_string(GetParam()), times[times.size() / 2]);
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

INSTANTIATE_TEST_SUITE_P(Backends, ActiveRagdollTest, testing::ValuesIn(tested_backends()),
                         [](const testing::TestParamInfo<physics::PhysicsBackendKind>& information) { return std::string{to_string(information.param)}; });

} // namespace
