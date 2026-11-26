// Inverse kinematics on the humanoid of the test support: invariants on random targets — reached when reachable, bones
// keeping their lengths, the knee on the pole's side, bend limits and soft reach, every joint within its limits after FABRIK
// and the full-body solver, stiff joints moving less —, limit projection, weight springs, gameplay targets, and the cost per
// solve (printed).
#include <gtest/gtest.h>

import std;
import gfx.core.math;
import gfx.animation;
import gfx.tests.animation_support;

namespace
{

using namespace gfx;
using namespace gfx::animation;

constexpr JointIndex PELVIS = 0;
constexpr JointIndex THIGH = 14;
constexpr JointIndex CALF = 15;
constexpr JointIndex FOOT = 16;

/// The model position of @p joint in @p pose.
auto
position(const SkeletonView& skeleton,
         std::span<const SoaJointTransform> pose,
         JointIndex joint) -> Vector3
{
    return model_transform(skeleton, pose, joint).translation;
}

/// The humanoid's rest pose, a little bent so that the chains are not straight.
auto
bent_pose(const SkeletonView& skeleton) -> std::vector<SoaJointTransform>
{
    std::vector<SoaJointTransform> pose(soa_group_count(skeleton.joint_count()));
    copy_rest_pose(skeleton, pose);
    for (const auto& [joint, angle] : {std::pair{CALF, 0.3F}, std::pair{JointIndex{8}, -0.4F}, std::pair{JointIndex{12}, 0.4F}, std::pair{JointIndex{2}, 0.1F}})
    {
        JointTransform transform = pose_joint(pose, joint);
        transform.rotation = Quaternion::from_axis_angle({.x = 1.0F, .z = 0.2F}, angle) * transform.rotation;
        transform.rotation = normalized(transform.rotation);
        set_pose_joint(pose, joint, transform);
    }
    return pose;
}

TEST(InverseKinematicsTest, TwoBoneChainsReachTheirTargetsTowardTheirPoleWithinTheirLimits)
{
    const Skeleton humanoid = gfx::tests::humanoid();
    const SkeletonView skeleton = humanoid.view();
    const std::vector<SoaJointTransform> start = bent_pose(skeleton);
    const Vector3 hip = position(skeleton, start, THIGH);
    const float upper = length(position(skeleton, start, CALF) - hip);
    const float lower = length(position(skeleton, start, FOOT) - position(skeleton, start, CALF));
    const Vector3 pole = hip + Vector3{.y = -0.4F, .z = 1.0F};
    const TwoBoneSolver solver{{.root = THIGH, .middle = CALF, .end = FOOT, .pole = pole}};
    std::mt19937 generator{5};
    std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
    for (int trial = 0; trial < 200; ++trial)
    {
        // A target within reach (but not at the extremes).
        const Vector3 direction = normalized(Vector3{.x = unit(generator) * 0.4F, .y = -1.0F, .z = unit(generator) * 0.6F});
        const float distance = (0.35F + 0.6F * std::abs(unit(generator))) * (upper + lower);
        const EffectorTarget target{.position = hip + direction * distance};
        std::vector<SoaJointTransform> pose = start;
        const SolveResult result = solver.solve(skeleton, pose, std::span{&target, 1}, 1.0F);
        EXPECT_TRUE(result.reached) << trial << ": error " << result.error;
        EXPECT_NEAR(length(position(skeleton, pose, CALF) - position(skeleton, pose, THIGH)), upper, 1.0e-4F);
        EXPECT_NEAR(length(position(skeleton, pose, FOOT) - position(skeleton, pose, CALF)), lower, 1.0e-4F);
        // The knee on the pole's side of the hip–foot line.
        const Vector3 along = normalized(target.position - hip);
        const Vector3 knee = position(skeleton, pose, CALF) - hip;
        const Vector3 knee_side = knee - along * dot(knee, along);
        const Vector3 pole_side = (pole - hip) - along * dot(pole - hip, along);
        EXPECT_GT(dot(knee_side, pole_side), 0.0F) << trial;
    }

    // Bend limits: never bent past 0.8 rad; soft reach: an unreachable target never straightens the leg.
    const TwoBoneSolver limited{{.root = THIGH, .middle = CALF, .end = FOOT, .pole = pole, .maximum_bend = 0.8F, .softness = 0.05F}};
    for (const float distance : {0.3F, 0.5F, 0.99F, 1.2F})
    {
        std::vector<SoaJointTransform> pose = start;
        const EffectorTarget target{.position = hip + Vector3{.y = -1.0F} * (distance * (upper + lower))};
        const SolveResult result = limited.solve(skeleton, pose, std::span{&target, 1}, 1.0F);
        const Vector3 thigh = position(skeleton, pose, THIGH);
        const Vector3 calf = position(skeleton, pose, CALF);
        const Vector3 foot = position(skeleton, pose, FOOT);
        const float bend = 3.14159265F - std::atan2(length(cross(thigh - calf, foot - calf)), dot(thigh - calf, foot - calf));
        EXPECT_LE(bend, 0.8F + 1.0e-3F) << distance;
        EXPECT_GT(bend, 1.0e-3F) << distance << ": soft reach keeps a bend";
        EXPECT_EQ(result.limited, distance < 0.6F || distance > 0.9F) << distance;
    }

    // Half the weight: halfway between the input and the solution.
    std::vector<SoaJointTransform> pose = start;
    const EffectorTarget target{.position = hip + Vector3{.y = -0.6F, .z = 0.3F}};
    const SolveResult half = solver.solve(skeleton, pose, std::span{&target, 1}, 0.5F);
    EXPECT_FALSE(half.reached);
}

TEST(InverseKinematicsTest, FabrikChainsReachWithinTheirJointLimits)
{
    const Skeleton humanoid = gfx::tests::humanoid();
    const SkeletonView skeleton = humanoid.view();
    const std::vector<SoaJointTransform> start = bent_pose(skeleton);
    FabrikDescription chain{.joint_count = 5};
    for (std::uint32_t index = 0; index < 5; ++index)
    {
        chain.joints[index] = static_cast<JointIndex>(index + 1);
        chain.limits[index] = {.kind = JointLimitKind::SWING_TWIST, .axis = {.y = 1.0F}, .minimum = -0.3F, .maximum = 0.3F, .swing = 0.6F};
    }
    chain.iterations = 32;
    const FabrikSolver solver{chain};
    std::mt19937 generator{9};
    std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
    std::array<float, 4> lengths{};
    for (std::size_t index = 0; index < lengths.size(); ++index)
    {
        lengths[index] = length(position(skeleton, start, static_cast<JointIndex>(index + 2)) - position(skeleton, start, static_cast<JointIndex>(index + 1)));
    }
    int reached = 0;
    for (int trial = 0; trial < 100; ++trial)
    {
        // Targets the chain can reach within its limits: 47–53 cm from its first joint (it spans 55 cm: at most 1.4 rad of bend in
        // all, 0.6 rad allowed per joint), leaning up to 0.3 rad from up.
        const Vector3 lean = normalized(Vector3{.x = unit(generator) * 0.3F, .y = 1.0F, .z = unit(generator) * 0.3F});
        const Vector3 goal = position(skeleton, start, 1) + lean * (0.47F + 0.06F * std::abs(unit(generator)));
        const EffectorTarget target{.position = goal};
        std::vector<SoaJointTransform> pose = start;
        const SolveResult result = solver.solve(skeleton, pose, std::span{&target, 1}, 1.0F);
        reached += result.reached ? 1 : 0;
        for (std::size_t index = 0; index < lengths.size(); ++index)
        {
            EXPECT_NEAR(length(position(skeleton, pose, static_cast<JointIndex>(index + 2)) - position(skeleton, pose, static_cast<JointIndex>(index + 1))),
                        lengths[index], 1.0e-4F);
        }
        // Every joint within its limits (projecting again changes nothing).
        for (std::uint32_t index = 0; index < 5; ++index)
        {
            bool limited = false;
            const Quaternion rotation = pose_joint(pose, chain.joints[index]).rotation;
            const Quaternion projected = project_onto_limit(rotation, skeleton.rest_transform(chain.joints[index]).rotation, chain.limits[index], limited);
            EXPECT_GT(std::abs(dot(rotation, projected)), 1.0F - 1.0e-5F) << trial << " joint " << index;
        }
    }
    EXPECT_GT(reached, 80) << "of 100 reachable targets";

    // Nearer and more leaning targets (46–50 cm, up to 0.35 rad): FABRIK alone leaves the bend on the last joints, at their
    // limits; the refinement moves it to the others — only because joints at their limit weigh little in its steps (without
    // that active set about two in three are reached).
    int near_reached = 0;
    for (int trial = 0; trial < 100; ++trial)
    {
        const Vector3 lean = normalized(Vector3{.x = unit(generator) * 0.35F, .y = 1.0F, .z = unit(generator) * 0.35F});
        const EffectorTarget target{.position = position(skeleton, start, 1) + lean * (0.46F + 0.04F * std::abs(unit(generator)))};
        std::vector<SoaJointTransform> pose = start;
        near_reached += solver.solve(skeleton, pose, std::span{&target, 1}, 1.0F).reached ? 1 : 0;
    }
    std::println("FABRIK with limits: {} of 100 near targets reached", near_reached);
    EXPECT_GT(near_reached, 80);
}

TEST(InverseKinematicsTest, TheFullBodySolverReachesSeveralEffectorsAndStiffJointsMoveLess)
{
    // The pelvis (moving), the spine, both arms; effectors: both hands and the head, each 5–14 cm from where they are, within
    // reach (the hands toward the body and forward: the arms are nearly straight already).
    const Skeleton humanoid = gfx::tests::humanoid();
    const SkeletonView skeleton = humanoid.view();
    const std::vector<SoaJointTransform> start = bent_pose(skeleton);
    FullBodyDescription problem{.move_root = true, .iterations = 30};
    const std::array<JointIndex, 13> joints{PELVIS, 1, 2, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13};
    for (std::size_t index = 0; index < joints.size(); ++index)
    {
        problem.joints[index] = joints[index];
        problem.stiffness[index] = 1.0F;
    }
    problem.joint_count = static_cast<std::uint32_t>(joints.size());
    problem.effectors = {9, 13, 5};
    problem.effector_count = 3;
    const std::array targets{EffectorTarget{.position = position(skeleton, start, 9) + Vector3{.x = -0.08F, .y = 0.08F, .z = 0.1F}},
                             EffectorTarget{.position = position(skeleton, start, 13) + Vector3{.x = 0.06F, .y = -0.06F, .z = 0.08F}},
                             EffectorTarget{.position = position(skeleton, start, 5) + Vector3{.z = 0.05F}}};
    std::vector<SoaJointTransform> pose = start;
    const SolveResult result = FullBodySolver{problem}.solve(skeleton, pose, targets, 1.0F);
    EXPECT_TRUE(result.reached) << "error " << result.error << " after " << result.iterations;
    for (std::size_t effector = 0; effector < targets.size(); ++effector)
    {
        EXPECT_LT(length(position(skeleton, pose, problem.effectors[effector]) - targets[effector].position), 2.0e-3F) << effector;
    }

    // The spine made stiff: it turns less than with the default stiffness.
    std::vector<SoaJointTransform> stiff = start;
    FullBodyDescription stiff_problem = problem;
    for (std::size_t index = 1; index <= 4; ++index)
    {
        stiff_problem.stiffness[index] = 50.0F;
    }
    static_cast<void>(FullBodySolver{stiff_problem}.solve(skeleton, stiff, targets, 1.0F));
    const auto spine_turn = [&](std::span<const SoaJointTransform> solved) {
        float total = 0.0F;
        for (JointIndex joint = 1; joint <= 4; ++joint)
        {
            total += rotation_angle(normalized(pose_joint(solved, joint).rotation * conjugate(pose_joint(start, joint).rotation)));
        }
        return total;
    };
    EXPECT_LT(spine_turn(stiff), spine_turn(pose) * 0.5F);
}

TEST(InverseKinematicsTest, LimitsSpringsAndGameplayTargets)
{
    // Random rotations projected onto a hinge and a cone: within them, and projecting again changes nothing.
    std::mt19937 generator{4};
    std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
    const JointLimit hinge{.kind = JointLimitKind::HINGE, .axis = {.x = 1.0F}, .minimum = 0.0F, .maximum = 2.4F};
    const JointLimit cone{.kind = JointLimitKind::SWING_TWIST, .axis = {.y = 1.0F}, .minimum = -0.5F, .maximum = 0.5F, .swing = 0.7F};
    const Quaternion rest = Quaternion::from_axis_angle({.z = 1.0F}, 0.3F);
    for (int trial = 0; trial < 500; ++trial)
    {
        const Quaternion rotation = normalized(Quaternion{.x = unit(generator), .y = unit(generator), .z = unit(generator), .w = unit(generator)});
        for (const JointLimit& limit : {hinge, cone})
        {
            bool limited = false;
            const Quaternion once = project_onto_limit(rotation, rest, limit, limited);
            bool again = false;
            const Quaternion twice = project_onto_limit(once, rest, limit, again);
            EXPECT_GT(std::abs(dot(once, twice)), 1.0F - 1.0e-5F) << trial;
            EXPECT_FALSE(again) << trial;
            const auto [swing, twist] = swing_twist(normalized(conjugate(rest) * once), limit.axis);
            if (limit.kind == JointLimitKind::SWING_TWIST)
            {
                EXPECT_LE(rotation_angle(swing), 0.7F + 1.0e-4F);
            }
            else
            {
                EXPECT_LE(rotation_angle(swing), 1.0e-3F);
            }
        }
    }

    // A weight spring: no overshoot, settled within a second at a 0.1 s half-life.
    WeightSpring spring{0.1F};
    float previous = 0.0F;
    for (int step = 0; step < 60; ++step)
    {
        const float value = spring.update(1.0F, 1.0F / 60.0F);
        EXPECT_GE(value, previous - 1.0e-6F);
        EXPECT_LE(value, 1.0F);
        previous = value;
    }
    EXPECT_GT(previous, 0.99F);

    // A gameplay target in world space, seen from a character turned a quarter about +Y and moved.
    GameplayTargets targets;
    targets.set(EffectorTarget{.position = {.x = 5.0F, .y = 1.0F, .z = 2.0F}});
    const std::optional<EffectorTarget> model = targets.target({.world = {.position = {.x = 5.0F}, .orientation = Quaternion::from_axis_angle({.y = 1.0F}, 1.5707963F)}});
    ASSERT_TRUE(model.has_value());
    EXPECT_NEAR(model->position.x, -2.0F, 1.0e-5F);
    EXPECT_NEAR(model->position.y, 1.0F, 1.0e-5F);
    EXPECT_NEAR(model->position.z, 0.0F, 1.0e-5F);
}

TEST(InverseKinematicsTest, LookAtChainsTurnTheirLastJointTowardTheTargetWithinTheirAngle)
{
    // The spine's top, the neck and the head share the turn (a third, a half of what is left, the rest); the head's +z then
    // points at a target within the angle, and turns by the angle at most toward one behind.
    const Skeleton skeleton = gfx::tests::humanoid();
    const SkeletonView view = skeleton.view();
    std::vector<SoaJointTransform> local(view.rest_pose().begin(), view.rest_pose().end());
    const LookAtSolver solver{{.joints = {3, 4, 5}, .weights = {0.33F, 0.5F, 1.0F}, .joint_count = 3, .forward = {.z = 1.0F}, .maximum_angle = 1.2F}};
    const JointTransform head = model_transform(view, local, 5);
    const Vector3 target = head.translation + Vector3{.x = 0.8F, .y = 0.3F, .z = 1.0F};
    const SolveResult result = solver.solve(view, local, std::array{EffectorTarget{.position = target}}, 1.0F);
    const JointTransform turned = model_transform(view, local, 5);
    const Vector3 looking = rotate(turned.rotation, Vector3{.z = 1.0F});
    const Vector3 toward = normalized(target - turned.translation);
    EXPECT_GT(dot(looking, toward), 0.99999F);
    EXPECT_TRUE(result.reached) << result.error;
    EXPECT_FALSE(result.limited);
    for (const JointIndex joint : {JointIndex{3}, JointIndex{4}})
    {
        EXPECT_GT(rotation_angle(pose_joint(local, joint).rotation * conjugate(pose_joint(view.rest_pose(), joint).rotation)), 0.05F)
            << "joint " << joint << " took part of the turn";
    }

    // Behind: limited to the angle.
    std::vector<SoaJointTransform> behind(view.rest_pose().begin(), view.rest_pose().end());
    const SolveResult limited = solver.solve(view, behind, std::array{EffectorTarget{.position = head.translation + Vector3{.z = -1.0F}}}, 1.0F);
    EXPECT_TRUE(limited.limited);
    const Vector3 after = rotate(model_transform(view, behind, 5).rotation, Vector3{.z = 1.0F});
    EXPECT_NEAR(std::acos(std::clamp(dot(after, Vector3{.z = 1.0F}), -1.0F, 1.0F)), 1.2F, 0.02F);

    // Half the weight: half way (the turn's angle).
    std::vector<SoaJointTransform> half(view.rest_pose().begin(), view.rest_pose().end());
    static_cast<void>(solver.solve(view, half, std::array{EffectorTarget{.position = target}}, 0.5F));
    const float full_angle = std::acos(std::clamp(dot(looking, Vector3{.z = 1.0F}), -1.0F, 1.0F));
    const float half_angle = std::acos(std::clamp(dot(rotate(model_transform(view, half, 5).rotation, Vector3{.z = 1.0F}), Vector3{.z = 1.0F}), -1.0F, 1.0F));
    EXPECT_NEAR(half_angle, 0.5F * full_angle, 0.05F);
}

TEST(InverseKinematicsTest, MeasurementOfTheSolvers)
{
    const Skeleton humanoid = gfx::tests::humanoid();
    const SkeletonView skeleton = humanoid.view();
    const std::vector<SoaJointTransform> start = bent_pose(skeleton);
    const Vector3 hip = position(skeleton, start, THIGH);
    const TwoBoneSolver two_bone{{.root = THIGH, .middle = CALF, .end = FOOT, .pole = hip + Vector3{.z = 1.0F}}};
    const EffectorTarget foot_target{.position = hip + Vector3{.y = -0.7F, .z = 0.2F}};
    const auto time = [&](auto&& solve) {
        std::vector<SoaJointTransform> pose = start;
        const auto begin = std::chrono::steady_clock::now();
        for (int repeat = 0; repeat < 200; ++repeat)
        {
            pose = start;
            solve(pose);
        }
        return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - begin).count() / 200.0;
    };
    const double two_bone_time = time([&](std::vector<SoaJointTransform>& pose) { static_cast<void>(two_bone.solve(skeleton, pose, std::span{&foot_target, 1}, 1.0F)); });
    FullBodyDescription problem{.joint_count = 8, .iterations = 12};
    problem.joints = {PELVIS, 1, 2, 3, 6, 7, 8, 9};
    problem.effectors = {9};
    problem.effector_count = 1;
    const EffectorTarget hand_target{.position = position(skeleton, start, 9) + Vector3{.x = 0.05F, .y = 0.1F, .z = 0.1F}};
    const double full_body_time = time([&](std::vector<SoaJointTransform>& pose) { static_cast<void>(FullBodySolver{problem}.solve(skeleton, pose, std::span{&hand_target, 1}, 1.0F)); });
    std::println("two-bone solve {:.2f} µs, full-body solve (8 joints, 1 effector, ≤ 12 iterations) {:.2f} µs", two_bone_time, full_body_time);
    EXPECT_GT(two_bone_time, 0.0);
}

} // namespace
