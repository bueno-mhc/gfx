// An asset imported at build time and embedded in the program (gfx_add_animation_assets() in this directory's
// CMakeLists.txt: assets/capture.bvh through assimp with assets/capture.json's settings): checked in constant expressions
// by a static_assert, then read in place at run time with the settings' effects.
#include <gtest/gtest.h>

import std;
import gfx.core.math;
import gfx.animation;
import gfx.tests.capture_asset;

namespace
{

using namespace gfx;
using namespace gfx::animation;

// The whole asset verified by the compiler, checksums included.
static_assert(AnimationAssetView::parse(gfx::tests::capture).has_value());
static_assert(AnimationAssetView::parse(gfx::tests::capture)->skeleton_count() == 1);
static_assert(AnimationAssetView::parse(gfx::tests::capture)->skeleton_joint_count(0) == 5);
static_assert(AnimationAssetView::parse(gfx::tests::capture)->clip_count() == 1);
static_assert(AnimationAssetView::parse(gfx::tests::capture)->clip_skeleton(0) == 0);
static_assert(AnimationAssetView::parse(gfx::tests::capture)->header().importer_version != 0);

TEST(AnimationEmbedTest, TheEmbeddedCaptureCarriesItsSettings)
{
    const std::expected<AnimationAssetView, AssetReadError> view = AnimationAssetView::parse(gfx::tests::capture);
    ASSERT_TRUE(view.has_value()) << describe_asset_error(view.error());

    // The skeleton: BVH joints in centimeters scaled to meters, end sites left out.
    const SkeletonView skeleton = view->skeleton(0);
    EXPECT_EQ(skeleton.name(), "capture");
    const std::optional<JointIndex> head = skeleton.find_joint("Head");
    const std::optional<JointIndex> knee = skeleton.find_joint("LeftLeg");
    ASSERT_TRUE(head.has_value() && knee.has_value());
    EXPECT_NEAR(skeleton.rest_transform(*head).translation.y, 0.40F, 1.0e-6F);
    EXPECT_NEAR(skeleton.rest_transform(*knee).translation.y, -0.42F, 1.0e-6F);

    // The clip renamed, its event and root motion as the settings say; the hips in place, the motion in the root track.
    const std::optional<std::uint32_t> stride = view->find_clip("stride");
    ASSERT_TRUE(stride.has_value());
    const ClipView clip = view->clip(*stride);
    EXPECT_NEAR(clip.duration(), 10.0F * 0.0333333F, 1.0e-5F);
    EXPECT_EQ(clip.root_motion(), RootMotionMode::TRANSLATION);
    ASSERT_EQ(clip.events().size(), 1U);
    EXPECT_EQ(clip.event_name(0), "footstep");
    EXPECT_EQ(clip.events()[0].payload, 1U);
    const Transform travelled = sample_root_motion(clip, clip.duration());
    EXPECT_NEAR(travelled.position.z, 0.40F, 1.0e-3F) << "4 cm a frame for 10 frames";
    EXPECT_NEAR(travelled.position.y, 0.0F, 1.0e-6F) << "TRANSLATION keeps the height in the hips";
    std::vector<std::uint32_t> cursor(clip.track_count());
    std::vector<SoaJointTransform> pose(soa_group_count(skeleton.joint_count()));
    sample_clip(clip, skeleton, clip.duration(), cursor, pose);
    const JointTransform hips = pose_joint(pose, 0);
    EXPECT_NEAR(hips.translation.z, 0.0F, 1.0e-3F);
    EXPECT_NEAR(hips.translation.y, 0.90F, 2.0e-3F);
}

} // namespace
