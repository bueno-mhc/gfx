// Blending: weighted averages of override layers (rotations on the shorter way whatever their signs), masks, the rest pose
// where nothing covers a joint, additive layers scaled by their weight, an output that is one of the layers.
#include <gtest/gtest.h>

import std;
import gfx.animation;
import gfx.tests.animation_support;

namespace
{

using namespace gfx;
using namespace gfx::animation;
using namespace gfx::animation::literals;

/// A pose of the humanoid with every joint at @p transform.
auto
uniform_pose(const SkeletonView& skeleton,
             const JointTransform& transform) -> std::vector<SoaJointTransform>
{
    std::vector<SoaJointTransform> pose(soa_group_count(skeleton.joint_count()));
    for (std::uint32_t joint = 0; joint < skeleton.joint_count(); ++joint)
    {
        set_pose_joint(pose, static_cast<JointIndex>(joint), transform);
    }
    return pose;
}

TEST(BlendTest, OverrideLayersAverageByWeightAlongTheShorterWay)
{
    const Skeleton skeleton = tests::humanoid();
    const Quaternion turned = Quaternion::from_axis_angle({.y = 1.0F}, 1.0F);
    const auto first = uniform_pose(skeleton, {.translation = {.x = 1.0F}, .scale = {.x = 1.0F, .y = 1.0F, .z = 1.0F}});
    auto second = uniform_pose(skeleton, {.translation = {.x = 5.0F}, .rotation = turned, .scale = {.x = 3.0F, .y = 3.0F, .z = 3.0F}});
    std::vector<SoaJointTransform> output(first.size());
    const std::array layers{BlendLayer{.pose = first, .weight = 0.25F}, BlendLayer{.pose = second, .weight = 0.75F}};
    blend_poses(skeleton, layers, output);
    const JointTransform blended = pose_joint(output, 7);
    EXPECT_FLOAT_EQ(blended.translation.x, 4.0F);
    EXPECT_FLOAT_EQ(blended.scale.y, 2.5F);
    const Quaternion expected = normalized(Quaternion{.y = 0.75F * turned.y, .w = 0.25F + 0.75F * turned.w});
    EXPECT_TRUE(same_rotation(blended.rotation, expected, 1.0e-6F));

    // The second layer's rotations negated: the same rotations, the same blend.
    for (SoaJointTransform& group : second)
    {
        for (std::uint32_t lane = 0; lane < SOA_JOINTS; ++lane)
        {
            group.rotation_y[lane] = -group.rotation_y[lane];
            group.rotation_w[lane] = -group.rotation_w[lane];
        }
    }
    std::vector<SoaJointTransform> flipped(first.size());
    blend_poses(skeleton, layers, flipped);
    EXPECT_TRUE(same_rotation(pose_joint(flipped, 7).rotation, expected, 1.0e-6F));
}

TEST(BlendTest, MasksLimitALayerAndUncoveredJointsKeepTheRestPose)
{
    const Skeleton skeleton = tests::humanoid();
    const SkeletonView view = skeleton;
    const auto base = uniform_pose(view, {.translation = {.x = 1.0F}});
    const auto legs = uniform_pose(view, {.translation = {.x = 9.0F}});
    const JointMask leg_mask = JointMask::from_joints(view, std::array{"thigh_l"_joint, "thigh_r"_joint});
    const JointMask upper_mask = JointMask::from_joints(view, std::array{"spine_01"_joint});
    std::vector<SoaJointTransform> output(base.size());

    // Legs only from the second layer; the upper body from the first; the pelvis from neither: its rest pose.
    const std::array layers{BlendLayer{.pose = base, .weight = 1.0F, .mask = &upper_mask}, BlendLayer{.pose = legs, .weight = 1.0F, .mask = &leg_mask}};
    blend_poses(view, layers, output);
    EXPECT_EQ(pose_joint(output, *view.find_joint("calf_l"_joint)).translation.x, 9.0F);
    EXPECT_EQ(pose_joint(output, *view.find_joint("head"_joint)).translation.x, 1.0F);
    EXPECT_EQ(pose_joint(output, 0), view.rest_transform(0));
    EXPECT_EQ(soa_joint(output.back(), 3), JointTransform{}) << "padding lanes hold the identity";
}

TEST(BlendTest, AdditiveLayersApplyTheirDeltasScaledByTheirWeight)
{
    std::mt19937 generator{21};
    const Skeleton skeleton = tests::humanoid();
    const std::vector<SoaJointTransform> reference = tests::random_pose(skeleton, generator);
    const std::vector<SoaJointTransform> target = tests::random_pose(skeleton, generator);
    std::vector<SoaJointTransform> delta(reference.size());
    for (std::uint32_t joint = 0; joint < skeleton.joint_count(); ++joint)
    {
        const auto index = static_cast<JointIndex>(joint);
        set_pose_joint(delta, index, additive_delta(pose_joint(target, index), pose_joint(reference, index)));
    }

    // Weight 1 on the reference gives the target; weight 0.5 half the rotation's angle.
    std::vector<SoaJointTransform> output(reference.size());
    blend_poses(skeleton, std::array{BlendLayer{.pose = reference}, BlendLayer{.pose = delta, .mode = LayerBlendMode::ADDITIVE}}, output);
    for (std::uint32_t joint = 0; joint < skeleton.joint_count(); ++joint)
    {
        const auto index = static_cast<JointIndex>(joint);
        const JointTransform rebuilt = pose_joint(output, index);
        const JointTransform expected = pose_joint(target, index);
        EXPECT_NEAR(rebuilt.translation.y, expected.translation.y, 1.0e-5F);
        EXPECT_NEAR(rebuilt.scale.x, expected.scale.x, 1.0e-5F);
        EXPECT_TRUE(same_rotation(rebuilt.rotation, expected.rotation, 1.0e-5F)) << joint;
    }
    const Quaternion quarter = Quaternion::from_axis_angle({.x = 1.0F}, 1.0F);
    const JointTransform halfway = apply_additive(JointTransform{}, {.rotation = quarter}, 0.5F);
    EXPECT_NEAR(2.0F * std::acos(halfway.rotation.w), 0.5F, 0.02F) << "normalized linear interpolation: close to half the angle";
}

TEST(BlendTest, TheOutputMayBeOneOfTheLayers)
{
    std::mt19937 generator{22};
    const Skeleton skeleton = tests::humanoid();
    std::vector<SoaJointTransform> first = tests::random_pose(skeleton, generator);
    const std::vector<SoaJointTransform> second = tests::random_pose(skeleton, generator);
    std::vector<SoaJointTransform> separate(first.size());
    blend_poses(skeleton, std::array{BlendLayer{.pose = first, .weight = 0.4F}, BlendLayer{.pose = second, .weight = 0.6F}}, separate);
    blend_poses(skeleton, std::array{BlendLayer{.pose = first, .weight = 0.4F}, BlendLayer{.pose = second, .weight = 0.6F}}, first);
    EXPECT_EQ(std::memcmp(first.data(), separate.data(), first.size() * sizeof(SoaJointTransform)), 0);
}

} // namespace
