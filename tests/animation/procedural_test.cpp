// Adaptive movement on analytic ground (a probe answering from heights the test chooses): feet placed on uneven ground with
// the pelvis lowered, feet and spine turned on slopes, planted feet locked until the animation moves them away, stairs found
// ahead, the pelvis shifted toward the support when the capture point leaves it, probes reused while they stay put.
#include <gtest/gtest.h>

import std;
import gfx.core.math;
import gfx.animation;
import gfx.tests.animation_support;

namespace
{

using namespace gfx;
using namespace gfx::animation;

/// Ground of heights given per point: rays straight down hit it; other rays and spheres march along their direction.
class AnalyticGround final : public GroundProbe
{
public:
    explicit AnalyticGround(std::function<float(float, float)> height,
                            std::function<Vector3(float, float)> normal = {})
        : m_height{std::move(height)}
        , m_normal{std::move(normal)}
    {
    }

    void cast(std::span<const ProbeRequest> requests,
              std::span<ProbeResult> results) const noexcept override
    {
        ++m_casts;
        for (std::size_t index = 0; index < requests.size(); ++index)
        {
            const ProbeRequest& request = requests[index];
            results[index] = {};
            // March in millimetres until the probe (its bottom for a sphere) is under the ground.
            for (float travelled = 0.0F; travelled <= request.length; travelled += 0.001F)
            {
                const Vector3 point = request.origin + request.direction * travelled;
                const float bottom = point.y - request.radius;
                const float ground = m_height(point.x, point.z);
                if (bottom <= ground)
                {
                    const bool downward = request.direction.y < -0.99F;
                    results[index] = {.hit = true,
                                      .point = downward ? Vector3{.x = point.x, .y = ground, .z = point.z} : point,
                                      .normal = m_normal ? m_normal(point.x, point.z) : Vector3{.y = 1.0F},
                                      .distance = travelled};
                    break;
                }
            }
        }
    }

    [[nodiscard]] auto casts() const noexcept -> std::uint32_t
    {
        return m_casts;
    }

private:
    std::function<float(float, float)> m_height;
    std::function<Vector3(float, float)> m_normal;
    mutable std::uint32_t m_casts = 0;
};

/// The humanoid's legs: thigh 14/18, calf 15/19, foot 16/20 (ankles 8 cm above the soles); the pelvis 0, the lean joint spine 2.
auto
humanoid_rig() -> ProceduralRig
{
    ProceduralRig rig{.pelvis = 0, .foot_count = 2, .lean = 2};
    rig.feet[0] = {.thigh = 14, .calf = 15, .foot = 16, .ankle_height = 0.08F};
    rig.feet[1] = {.thigh = 18, .calf = 19, .foot = 20, .ankle_height = 0.08F};
    return rig;
}

/// A standing character's frames: the rest pose adapted @p frames times at 60 Hz at @p world moving as @p motion.
struct Standing
{
    Skeleton skeleton = gfx::tests::humanoid();
    std::vector<SoaJointTransform> pose{};
    ProceduralState state{};
    ProceduralOutput output{};

    auto run(const ProceduralPosePipeline& pipeline,
             const GroundProbe& ground,
             const Transform& world,
             const CharacterMotion& motion,
             int frames) -> Standing&
    {
        const SkeletonView view = skeleton.view();
        for (int frame = 0; frame < frames; ++frame)
        {
            pose.assign(view.rest_pose().begin(), view.rest_pose().end());
            pipeline.gather_probes(state, view, pose, world, motion, 1.0F / 60.0F);
            ProceduralPosePipeline::cast_probes(state, &ground);
            output = pipeline.apply(state, view, pose, world, motion, 1.0F / 60.0F);
        }
        return *this;
    }

    /// Joint @p joint in world space at @p world.
    [[nodiscard]] auto world_point(JointIndex joint,
                                   const Transform& world) const -> Vector3
    {
        return world.position + rotate(world.orientation, model_transform(skeleton.view(), pose, joint).translation);
    }
};

TEST(AdaptiveMovementTest, FeetLandOnUnevenGroundAndThePelvisDropsForTheLowerOne)
{
    // The left foot over a hollow 15 cm deep, the right on the ground the character stands on.
    const AnalyticGround ground{[](float x, float) { return x > 0.0F ? -0.15F : 0.0F; }};
    const ProceduralPosePipeline pipeline{humanoid_rig(), {.keep_balance = false}};
    Standing standing;
    const Transform world{};
    standing.run(pipeline, ground, world, {}, 120);
    EXPECT_EQ(standing.output.feet_on_ground, 2U);
    // The pelvis comes down by the drop and the leg's soft margin (2 cm: a leg never reaches at full stretch), both feet then on
    // their ground within 2 mm.
    EXPECT_NEAR(standing.output.pelvis_offset, -0.17F, 0.005F);
    EXPECT_NEAR(standing.world_point(16, world).y, -0.15F + 0.08F, 0.002F) << "left ankle on the hollow's floor";
    EXPECT_NEAR(standing.world_point(20, world).y, 0.08F, 0.002F) << "right ankle where it was";
    EXPECT_NEAR(standing.world_point(0, world).y, 1.0F - 0.17F, 0.005F) << "pelvis lowered";

    // A drop larger than the pelvis may go is limited (a pit deeper than the probes look, 50 cm below the foot, is no ground).
    const AnalyticGround pit{[](float x, float) { return x > 0.0F ? -0.45F : 0.0F; }};
    Standing deep;
    deep.run(pipeline, pit, world, {}, 120);
    EXPECT_NEAR(deep.output.pelvis_offset, -0.4F, 0.005F) << "maximum_pelvis_drop";
}

TEST(AdaptiveMovementTest, SlopesTurnTheFeetAndLeanTheSpine)
{
    // A slope rising 15° toward +z.
    const float angle = 15.0F * 3.1415927F / 180.0F;
    const Vector3 normal{.y = std::cos(angle), .z = -std::sin(angle)};
    const AnalyticGround ground{[angle](float, float z) { return std::tan(angle) * z; }, [normal](float, float) { return normal; }};
    const ProceduralPosePipeline pipeline{humanoid_rig()};
    Standing standing;
    const Transform world{};
    standing.run(pipeline, ground, world, {}, 60);
    for (const JointIndex foot : {JointIndex{16}, JointIndex{20}})
    {
        const JointTransform model = model_transform(standing.skeleton.view(), standing.pose, foot);
        const Vector3 up = rotate(model.rotation, Vector3{.y = 1.0F});
        EXPECT_NEAR(dot(up, normal), 1.0F, 1.0e-3F) << "foot " << foot << " turned to the slope";
    }
    const JointTransform spine = model_transform(standing.skeleton.view(), standing.pose, 2);
    const float lean = std::acos(std::clamp(dot(rotate(spine.rotation, Vector3{.y = 1.0F}), Vector3{.y = 1.0F}), -1.0F, 1.0F));
    EXPECT_NEAR(lean, angle * 0.3F, 2.0e-3F) << "slope_lean of the slope";
}

TEST(AdaptiveMovementTest, PlantedFeetStayUntilTheAnimationTakesThemAway)
{
    const AnalyticGround ground{[](float, float) { return 0.0F; }};
    const ProceduralPosePipeline pipeline{humanoid_rig(), {.keep_balance = false}};
    Standing standing;
    Transform world{};
    standing.run(pipeline, ground, world, {}, 60); // settled: the pelvis down by the legs' soft margin
    ASSERT_EQ(standing.output.feet_planted, 2U);
    const Vector3 planted = standing.world_point(16, world);

    // The character drifts 2 mm a frame (0.12 m/s, under the planted speed): the feet stay where they were planted.
    for (int frame = 0; frame < 20; ++frame)
    {
        world.position.x += 0.002F;
        standing.run(pipeline, ground, world, {.velocity = {.x = 0.12F}}, 1);
        EXPECT_NEAR(length(standing.world_point(16, world) - planted), 0.0F, 2.0e-3F) << "frame " << frame;
    }
    // Past the release distance the foot is planted again where the animation puts it.
    for (int frame = 0; frame < 30; ++frame)
    {
        world.position.x += 0.002F;
        standing.run(pipeline, ground, world, {.velocity = {.x = 0.12F}}, 1);
    }
    EXPECT_GT(length(standing.world_point(16, world) - planted), 0.05F);
    EXPECT_EQ(standing.output.feet_planted, 2U);

    // A foot moving faster than the planted speed is not locked.
    world.position.x += 0.05F;
    standing.run(pipeline, ground, world, {.velocity = {.x = 3.0F}}, 1);
    EXPECT_EQ(standing.output.feet_planted, 0U);
}

TEST(AdaptiveMovementTest, StairsAheadAreFoundGoingUpAndDown)
{
    // Steps of 17 cm every 30 cm from z = 0.4 upward; the character walks toward +z at 1 m/s.
    const AnalyticGround up{[](float, float z) { return z < 0.4F ? 0.0F : 0.17F * (1.0F + std::floor((z - 0.4F) / 0.3F)); }};
    const ProceduralPosePipeline pipeline{humanoid_rig()};
    Standing climbing;
    climbing.run(pipeline, up, {}, {.velocity = {.z = 1.0F}}, 1);
    EXPECT_EQ(climbing.output.stair, StairState::UP);
    EXPECT_NEAR(climbing.output.step_height, 0.17F, 0.003F);

    const AnalyticGround down{[](float, float z) { return z < 0.4F ? 0.0F : -0.17F * (1.0F + std::floor((z - 0.4F) / 0.3F)); }};
    Standing descending;
    descending.run(pipeline, down, {}, {.velocity = {.z = 1.0F}}, 1);
    EXPECT_EQ(descending.output.stair, StairState::DOWN);
    EXPECT_NEAR(descending.output.step_height, -0.17F, 0.003F);

    // Standing still, or on flat ground, nothing is found.
    Standing still;
    still.run(pipeline, up, {}, {}, 1);
    EXPECT_EQ(still.output.stair, StairState::NONE);
    const AnalyticGround flat{[](float, float) { return 0.0F; }};
    Standing walking;
    walking.run(pipeline, flat, {}, {.velocity = {.z = 1.0F}}, 1);
    EXPECT_EQ(walking.output.stair, StairState::NONE);
}

TEST(AdaptiveMovementTest, ThePelvisShiftsTowardTheSupportWhenTheCapturePointLeavesIt)
{
    const AnalyticGround ground{[](float, float) { return 0.0F; }};
    const ProceduralPosePipeline pipeline{humanoid_rig()};
    // Planted, then pushed sideways at 0.6 m/s: the capture point (ω₀ = √(g / 1 m)) lies 19 cm out, past the soles.
    Standing standing;
    standing.run(pipeline, ground, {}, {}, 2);
    standing.run(pipeline, ground, {}, {.velocity = {.x = 0.6F}}, 60);
    EXPECT_LT(standing.output.balance_shift.x, -0.05F) << "toward the support, against the push";
    EXPECT_LE(length(standing.output.balance_shift), 0.15F + 1.0e-4F) << "maximum_balance_shift";
    // At rest over its feet, no shift.
    Standing resting;
    resting.run(pipeline, ground, {}, {}, 60);
    EXPECT_NEAR(length(resting.output.balance_shift), 0.0F, 1.0e-4F);
}

TEST(AdaptiveMovementTest, ProbesAreReusedWhileTheyStayPut)
{
    const AnalyticGround ground{[](float, float) { return 0.0F; }};
    const ProceduralPosePipeline pipeline{humanoid_rig()};
    Standing standing;
    standing.run(pipeline, ground, {}, {}, 1);
    EXPECT_EQ(standing.state.probes_cast, 2U) << "one per foot";
    standing.run(pipeline, ground, {}, {}, 1);
    EXPECT_EQ(standing.state.probes_cast, 0U) << "the same requests: the last results kept";
    standing.run(pipeline, ground, {.position = {.x = 0.05F}}, {}, 1);
    EXPECT_EQ(standing.state.probes_cast, 2U) << "moved past the reuse distance";
    standing.run(pipeline, ground, {.position = {.x = 0.05F}}, {.velocity = {.z = 1.0F}}, 1);
    EXPECT_EQ(standing.state.probes.count, 4U) << "two more looking for stairs while moving";
    // Without a probe nothing is found and the pose is the animation's.
    Standing blind;
    const ProceduralPosePipeline placing{humanoid_rig()};
    const SkeletonView view = blind.skeleton.view();
    blind.pose.assign(view.rest_pose().begin(), view.rest_pose().end());
    placing.gather_probes(blind.state, view, blind.pose, {}, {}, 1.0F / 60.0F);
    ProceduralPosePipeline::cast_probes(blind.state, nullptr);
    const ProceduralOutput output = placing.apply(blind.state, view, blind.pose, {}, {}, 1.0F / 60.0F);
    EXPECT_EQ(output.feet_on_ground, 0U);
    EXPECT_NEAR(model_transform(view, blind.pose, 16).translation.y, 0.08F, 1.0e-5F);
}

TEST(AdaptiveMovementTest, MeasurementOfAHundredCharacters)
{
    // 100 characters on a slope with steps, walking: probes gathered, cast (the analytic ground: not timed), adapted.
    const AnalyticGround ground{[](float x, float z) { return 0.1F * x + (z > 0.6F ? 0.17F : 0.0F); }};
    const ProceduralPosePipeline pipeline{humanoid_rig()};
    std::vector<Standing> crowd(100);
    const SkeletonView view = crowd[0].skeleton.view();
    std::vector<double> times;
    for (int frame = 0; frame < 30; ++frame)
    {
        double elapsed = 0.0;
        for (std::size_t index = 0; index < crowd.size(); ++index)
        {
            Standing& character = crowd[index];
            const Transform world{.position = {.x = static_cast<float>(index % 10) * 0.7F, .z = static_cast<float>(frame) * 0.02F}};
            const CharacterMotion motion{.velocity = {.z = 1.2F}};
            character.pose.assign(view.rest_pose().begin(), view.rest_pose().end());
            const auto start = std::chrono::steady_clock::now();
            pipeline.gather_probes(character.state, view, character.pose, world, motion, 1.0F / 60.0F);
            const auto gathered = std::chrono::steady_clock::now();
            ProceduralPosePipeline::cast_probes(character.state, &ground);
            const auto cast = std::chrono::steady_clock::now();
            character.output = pipeline.apply(character.state, view, character.pose, world, motion, 1.0F / 60.0F);
            const auto applied = std::chrono::steady_clock::now();
            elapsed += std::chrono::duration<double, std::milli>((gathered - start) + (applied - cast)).count();
        }
        if (frame >= 5)
        {
            times.push_back(elapsed);
        }
    }
    std::ranges::sort(times);
    std::println("100 characters: probes gathered and the adaptive layers with two-bone legs {:.3f} ms on 1 thread (median, probes' casts excluded)",
                 times[times.size() / 2]);
}

TEST(RagdollBlendTest, TheBlendMovesBetweenAnimationAndRagdollWithoutJumps)
{
    // ANIMATION → BLENDING_TO_RAGDOLL → RAGDOLL → BLENDING_TO_ANIMATION, hit again halfway back, then ANIMATION; the weight
    // eased and continuous; a partial ragdoll (the left arm) and the pose blend joint by joint.
    RagdollBlendController blend{0.2F, 0.5F};
    EXPECT_EQ(blend.state(), RagdollState::ANIMATION);
    EXPECT_EQ(blend.weight(), 0.0F);
    blend.activate();
    float previous = blend.weight();
    float largest_change = 0.0F;
    for (int frame = 0; frame < 12; ++frame)
    {
        blend.update(1.0F / 60.0F);
        largest_change = std::max(largest_change, blend.weight() - previous);
        EXPECT_GE(blend.weight(), previous);
        previous = blend.weight();
    }
    EXPECT_EQ(blend.state(), RagdollState::RAGDOLL);
    EXPECT_EQ(blend.weight(), 1.0F);
    EXPECT_LT(largest_change, 0.15F) << "eased over 0.2 s";
    blend.deactivate();
    for (int frame = 0; frame < 15; ++frame)
    {
        blend.update(1.0F / 60.0F);
    }
    EXPECT_EQ(blend.state(), RagdollState::BLENDING_TO_ANIMATION);
    const float halfway = blend.weight();
    EXPECT_GT(halfway, 0.1F);
    EXPECT_LT(halfway, 0.9F);
    blend.activate();
    EXPECT_EQ(blend.state(), RagdollState::BLENDING_TO_RAGDOLL);
    EXPECT_NEAR(blend.weight(), halfway, 1.0e-6F) << "a hit while blending back starts from where it is";
    for (int frame = 0; frame < 30; ++frame)
    {
        blend.update(1.0F / 60.0F);
    }
    EXPECT_EQ(blend.state(), RagdollState::RAGDOLL);
    blend.deactivate(0.0F);
    EXPECT_EQ(blend.state(), RagdollState::ANIMATION);

    // A partial ragdoll: only the left arm follows the bodies.
    const Skeleton skeleton = gfx::tests::humanoid();
    const SkeletonView view = skeleton.view();
    std::mt19937 generator{9};
    const std::vector<SoaJointTransform> animated(view.rest_pose().begin(), view.rest_pose().end());
    const std::vector<SoaJointTransform> ragdoll = gfx::tests::random_pose(view, generator);
    std::vector<SoaJointTransform> output(animated.size());
    RagdollBlendController arm{0.0F, 0.0F};
    arm.set_joint_weights(0.0F);
    for (const JointIndex joint : {JointIndex{7}, JointIndex{8}, JointIndex{9}})
    {
        arm.set_joint_weight(joint, 1.0F);
    }
    arm.activate();
    arm.blend(view, animated, ragdoll, output);
    for (std::uint32_t joint = 0; joint < view.joint_count(); ++joint)
    {
        const bool follows = joint >= 7 && joint <= 9;
        const JointTransform expected = pose_joint(follows ? ragdoll : animated, static_cast<JointIndex>(joint));
        const JointTransform found = pose_joint(output, static_cast<JointIndex>(joint));
        EXPECT_NEAR(length(found.translation - expected.translation), 0.0F, 1.0e-5F) << joint;
        EXPECT_NEAR(std::abs(dot(found.rotation, expected.rotation)), 1.0F, 1.0e-5F) << joint;
    }
}

} // namespace
