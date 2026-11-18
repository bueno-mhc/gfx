// Skeletons: descriptions checked with every problem listed at once, lookups by identifier and by text, ancestry, the
// hierarchy hash (equal for equal hierarchies, different when a parent or a name changes), views that survive a move,
// copies from views.
#include <gtest/gtest.h>

import std;
import gfx.animation;
import gfx.tests.animation_support;

namespace
{

using namespace gfx::animation;
using namespace gfx::animation::literals;

TEST(SkeletonTest, ADescriptionGivesJointsInOrderWithNamesAndRestPose)
{
    const Skeleton skeleton = gfx::tests::humanoid();
    const SkeletonView view = skeleton.view();
    EXPECT_EQ(view.name(), "humanoid");
    EXPECT_EQ(view.joint_count(), 23U);
    EXPECT_EQ(view.rest_pose().size(), 6U);
    EXPECT_EQ(view.joint_name(16), "foot_l");
    EXPECT_EQ(view.joint_name_hash(16), ("foot_l"_joint).value());
    EXPECT_EQ(view.find_joint("foot_l"_joint), JointIndex{16});
    EXPECT_EQ(view.find_joint(std::string_view{"hand_r"}), JointIndex{13});
    EXPECT_EQ(view.find_joint("tail"_joint), std::nullopt);
    EXPECT_EQ(view.parents()[0], NO_PARENT_JOINT);
    EXPECT_EQ(view.rest_transform(15).translation.y, -0.45F);
    EXPECT_TRUE(view.is_ancestor(0, 21));
    EXPECT_TRUE(view.is_ancestor(16, 16));
    EXPECT_FALSE(view.is_ancestor(14, 21)) << "the left thigh is not above the right ball";

    // The padding lanes of the last group hold the identity.
    for (std::uint32_t lane = 3; lane < SOA_JOINTS; ++lane)
    {
        EXPECT_EQ(soa_joint(view.rest_pose().back(), lane), JointTransform{});
    }
}

TEST(SkeletonTest, EveryProblemOfADescriptionIsReportedAtOnce)
{
    const std::array joints{
        JointDescription{.name = "root"},
        JointDescription{.name = "child", .parent = 2},                                     // its parent comes after it
        JointDescription{.name = "child", .parent = 0},                                     // a name used twice
        JointDescription{.name = "", .parent = 0},                                          // no name
        JointDescription{.name = "bent", .parent = 0, .rest = {.rotation = {.x = 1.0F, .w = 1.0F}}}, // not a unit rotation
    };
    try
    {
        const Skeleton skeleton{"broken", joints};
        FAIL() << "a broken description was accepted";
    }
    catch (const AnimationError& error)
    {
        ASSERT_EQ(error.problems().size(), 4U) << error.what();
        EXPECT_NE(error.problems()[0].find("joint 1 ('child'): its parent 2 does not come before it"), std::string::npos) << error.what();
        EXPECT_NE(error.problems()[1].find("joint 2 ('child'): the name is used by joint 1 too"), std::string::npos) << error.what();
        EXPECT_NE(error.problems()[2].find("joint 3: it has no name"), std::string::npos) << error.what();
        EXPECT_NE(error.problems()[3].find("joint 4 ('bent'): the rest transform"), std::string::npos) << error.what();
        EXPECT_EQ(error.subsystem(), AnimationSubsystem::SAMPLING);
    }
    EXPECT_THROW((Skeleton{"empty", std::span<const JointDescription>{}}), AnimationError);
    const std::vector<std::string> names = [] {
        std::vector<std::string> result;
        for (std::uint32_t joint = 0; joint <= MAXIMUM_JOINTS; ++joint)
        {
            result.push_back(std::format("j{}", joint));
        }
        return result;
    }();
    std::vector<JointDescription> too_many;
    for (const std::string& name : names)
    {
        too_many.push_back({.name = name});
    }
    EXPECT_THROW((Skeleton{"large", too_many}), AnimationError);
    too_many.pop_back();
    EXPECT_EQ((Skeleton{"largest", too_many}).joint_count(), MAXIMUM_JOINTS);
}

TEST(SkeletonTest, TheHashFollowsTheHierarchyAndTheNames)
{
    const Skeleton first = gfx::tests::humanoid();
    const Skeleton second = gfx::tests::humanoid();
    EXPECT_EQ(first.view().hash(), second.view().hash());

    // Another parent, another name, or one joint fewer: another hash. The rest pose does not count.
    std::vector<JointDescription> joints = gfx::tests::humanoid_joints();
    joints[22].parent = 9;
    EXPECT_NE((Skeleton{"humanoid", joints}).view().hash(), first.view().hash());
    joints = gfx::tests::humanoid_joints();
    joints[22].name = "sword";
    EXPECT_NE((Skeleton{"humanoid", joints}).view().hash(), first.view().hash());
    joints = gfx::tests::humanoid_joints();
    joints.pop_back();
    EXPECT_NE((Skeleton{"humanoid", joints}).view().hash(), first.view().hash());
    joints = gfx::tests::humanoid_joints();
    joints[3].rest.translation.y = 9.0F;
    EXPECT_EQ((Skeleton{"humanoid", joints}).view().hash(), first.view().hash());
}

TEST(SkeletonTest, ViewsSurviveAMoveAndCopiesOwnTheirData)
{
    Skeleton original = gfx::tests::humanoid();
    const SkeletonView before = original.view();
    const Skeleton moved = std::move(original);
    EXPECT_EQ(before.joint_name(9), "hand_l") << "the view still reads the moved skeleton's data";
    EXPECT_EQ(before.name(), "humanoid");
    EXPECT_EQ(before.parents().data(), moved.view().parents().data());

    const Skeleton copy{moved.view()};
    EXPECT_NE(copy.view().parents().data(), moved.view().parents().data());
    EXPECT_EQ(copy.view().hash(), moved.view().hash());
    EXPECT_EQ(copy.view().joint_name(22), "weapon");
    EXPECT_EQ(copy.view().name(), "humanoid");
    for (std::uint32_t joint = 0; joint < copy.joint_count(); ++joint)
    {
        EXPECT_EQ(copy.view().rest_transform(static_cast<JointIndex>(joint)), moved.view().rest_transform(static_cast<JointIndex>(joint)));
    }
}

} // namespace
