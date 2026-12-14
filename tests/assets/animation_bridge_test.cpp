// `.gfxanim` files through the asset manager (AM5.3): precooked.gfx stores them as they are, gfx::assets_animation's
// AnimationAsset validates them with every checksum when they load and adds them to an AnimationLibrary; damaged files fail
// to load, truncated ones are refused by the cooker. AnimationLibraryAssets (AM9.7) hands the manager's reloads to the
// library: the clips replaced behind their handles.
#include <gtest/gtest.h>

import std;
import gfx.assets.animation;
import gfx.assets.import;
import gfx.tests.assets_support;

#include "bridge_test_support.hpp"

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::ScratchDirectory;
using gfx::tests::text_bytes;

auto
test_name() -> std::string
{
    const testing::TestInfo* information = testing::UnitTest::GetInstance()->current_test_info();
    return std::format("{}_{}", information->test_suite_name(), information->name());
}

/// A `.gfxanim` holding one skeleton: "arm", a shoulder and an elbow.
auto
arm_asset() -> std::vector<std::byte>
{
    const std::array joints{
        animation::JointDescription{.name = "shoulder", .parent = animation::NO_PARENT_JOINT},
        animation::JointDescription{.name = "elbow", .parent = 0, .rest = {.translation = {.x = 0.3F}}},
    };
    const animation::Skeleton skeleton{"arm", joints};
    animation::AnimationAssetWriter writer;
    writer.add_skeleton(skeleton);
    return writer.write();
}

TEST(AnimationBridgeTest, GfxanimFilesLoadThroughTheManagerIntoALibrary)
{
    const ScratchDirectory directory{test_name()};
    const std::vector<std::byte> arm = arm_asset();
    gfx::tests::write_file(directory.file("arm.gfxanim"), arm);
    const AssetMeta meta{.guid = generate_asset_guid()};
    gfx::tests::write_sidecar(directory, "arm.gfxanim", meta);

    // The registry sees a precooked file; the cooker stores it as it is, under AnimationAsset.
    const ImporterRegistry registry = ImporterRegistry::with_builtins();
    EXPECT_EQ(registry.kind_of({.bytes = arm, .path = "x.bin"}), ImportKind::PRECOOKED);
    const std::vector<CookedAsset> cooked = gfx::tests::cook_into_pack(directory, {"arm.gfxanim"}, "animations.gfxpack");
    ASSERT_EQ(cooked.size(), 1U);
    EXPECT_EQ(cooked[0].type, asset_type_id<AnimationAsset>());
    EXPECT_EQ(cooked[0].bytes, arm);

    gfx::tests::PackManager packs{directory.file("animations.gfxpack")};
    AssetManager& manager = packs.manager();
    manager.register_type<AnimationAsset>();
    AssetReference<AnimationAsset> asset = manager.request<AnimationAsset>(meta.guid);
    ASSERT_EQ(packs.settle(asset), AssetState::READY) << manager.error(asset).message;
    EXPECT_EQ(manager.get(asset).view().skeleton_count(), 1U);
    animation::AnimationLibrary library;
    const animation::AssetContents contents = manager.get(asset).add_to(library);
    ASSERT_EQ(contents.skeletons.size(), 1U);
    const std::optional<animation::SkeletonHandle> found = library.find_skeleton("arm");
    ASSERT_TRUE(found);
    EXPECT_EQ(library.skeleton(*found).joint_count(), 2U);
}

/// A `.gfxanim` with the arm and a clip "wave" bending the elbow by @p angle (radians) at every key.
auto
waving_arm_asset(float angle) -> std::vector<std::byte>
{
    const std::array joints{
        animation::JointDescription{.name = "shoulder", .parent = animation::NO_PARENT_JOINT},
        animation::JointDescription{.name = "elbow", .parent = 0, .rest = {.translation = {.x = 0.3F}}},
    };
    const animation::Skeleton skeleton{"arm", joints};
    const Quaternion bend = Quaternion::from_axis_angle({.z = 1.0F}, angle);
    const std::array times{0.0F, 1.0F};
    const std::array rotations{bend.x, bend.y, bend.z, bend.w, bend.x, bend.y, bend.z, bend.w};
    const std::array tracks{animation::ClipTrackDescription{.target = animation::TrackTarget::ROTATION, .target_index = 1, .times = times, .values = rotations}};
    const animation::AnimationClip clip{skeleton.view(), {.name = "wave", .duration = 1.0F, .tracks = tracks}};
    animation::AnimationAssetWriter writer;
    writer.add_clip(writer.add_skeleton(skeleton), clip.view());
    return writer.write();
}

/// The elbow's rotation angle in @p clip at half a second.
auto
elbow_angle(const animation::AnimationLibrary& library,
            animation::ClipHandle clip,
            animation::SkeletonHandle skeleton) -> float
{
    const animation::SkeletonView arm = library.skeleton(skeleton);
    const animation::ClipView view = library.clip(clip);
    animation::LocalPoseBuffer pose{arm};
    std::vector<std::uint32_t> cursor(view.track_count());
    animation::sample_clip(view, arm, 0.5F, cursor, pose.groups());
    const Quaternion rotation = animation::pose_joint(pose.groups(), 1).rotation;
    return 2.0F * std::atan2(length(Vector3{.x = rotation.x, .y = rotation.y, .z = rotation.z}), std::abs(rotation.w));
}

TEST(AnimationBridgeTest, ReloadsReachTheLibraryBehindTheSameHandles)
{
    // Version 1 cooked into a pack, loaded, added to a library.
    const ScratchDirectory directory{test_name()};
    gfx::tests::write_file(directory.file("arm.gfxanim"), waving_arm_asset(0.4F));
    const AssetMeta meta{.guid = generate_asset_guid()};
    gfx::tests::write_sidecar(directory, "arm.gfxanim", meta);
    gfx::tests::cook_into_pack(directory, {"arm.gfxanim"}, "animations.gfxpack");
    gfx::tests::PackManager packs{directory.file("animations.gfxpack")};
    AssetManager& manager = packs.manager();
    manager.register_type<AnimationAsset>();
    AssetReference<AnimationAsset> asset = manager.request<AnimationAsset>(meta.guid);
    ASSERT_EQ(packs.settle(asset), AssetState::READY) << manager.error(asset).message;
    animation::AnimationLibrary library;
    AnimationLibraryAssets animations{manager, library};
    const animation::AssetContents& contents = animations.add(asset);
    ASSERT_EQ(contents.clips.size(), 1U);
    EXPECT_EQ(&animations.add(asset), &contents) << "an asset is added once";
    EXPECT_EQ(animations.contents(asset.handle()), &contents);
    const animation::ClipHandle wave = contents.clips[0];
    EXPECT_NEAR(elbow_angle(library, wave, contents.skeletons[0]), 0.4F, 1.0e-3F);
    EXPECT_TRUE(animations.update().empty()) << "nothing reloaded yet";

    // Version 2 in a patch pack above the first, the asset reloaded by the manager: the library gets it at the update after
    // the pump that published it, the clip replaced behind its handle.
    const ScratchDirectory patch_directory{test_name() + "_patch"};
    gfx::tests::write_file(patch_directory.file("arm.gfxanim"), waving_arm_asset(1.1F));
    gfx::tests::write_sidecar(patch_directory, "arm.gfxanim", meta);
    gfx::tests::cook_into_pack(patch_directory, {"arm.gfxanim"}, "patch.gfxpack");
    packs.mount(patch_directory.file("patch.gfxpack"), 1000);
    const std::uint64_t generation = library.generation();
    ASSERT_TRUE(manager.reload(asset));
    std::vector<animation::AssetReload> seen;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{60};
    while (seen.empty() && std::chrono::steady_clock::now() < deadline)
    {
        packs.pump();
        std::ranges::copy(animations.update(), std::back_inserter(seen));
    }
    ASSERT_EQ(seen.size(), 1U);
    EXPECT_EQ(seen[0].result, animation::AssetReloadResult::RELOADED) << seen[0].message;
    EXPECT_EQ(seen[0].clips, 1U);
    EXPECT_NE(library.generation(), generation);
    EXPECT_EQ(contents.clips[0], wave);
    EXPECT_NEAR(elbow_angle(library, wave, contents.skeletons[0]), 1.1F, 1.0e-3F) << "the new keys behind the same handle";

    // An asset never added: refused.
    AssetReference<AnimationAsset> missing{};
    EXPECT_THROW(static_cast<void>(animations.add(missing)), AssetManagerError);
}

TEST(AnimationBridgeTest, DamagedFilesFailToLoadAndTruncatedOnesAreRefused)
{
    // A byte changed after the header: the cooker stores it (it checks the magic and size only), the manager's decode refuses it.
    const std::vector<std::byte> arm = arm_asset();
    std::vector<std::byte> damaged = arm;
    damaged[damaged.size() - 9] ^= std::byte{0x40};
    const std::expected<AnimationAsset, AssetError> refused = AnimationAsset::decode({.bytes = damaged});
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, AssetErrorCode::CORRUPT);
    EXPECT_TRUE(AnimationAsset::decode({.bytes = arm}));

    const ScratchDirectory directory{test_name()};
    gfx::tests::write_file(directory.file("damaged.gfxanim"), damaged);
    const AssetMeta meta{.guid = generate_asset_guid()};
    gfx::tests::write_sidecar(directory, "damaged.gfxanim", meta);
    gfx::tests::cook_into_pack(directory, {"damaged.gfxanim"}, "damaged.gfxpack");
    gfx::tests::PackManager packs{directory.file("damaged.gfxpack")};
    packs.manager().register_type<AnimationAsset>();
    AssetReference<AnimationAsset> asset = packs.manager().request<AnimationAsset>(meta.guid);
    EXPECT_EQ(packs.settle(asset), AssetState::LOAD_FAILED);
    EXPECT_EQ(packs.manager().error(asset).code, AssetErrorCode::CORRUPT);

    // Shorter than its header says: the importer refuses it.
    const std::unique_ptr<PrecookedImporter> importer = make_precooked_importer();
    const std::vector<std::byte> truncated{arm.begin(), arm.end() - 16};
    const std::expected<ImportedPrecooked, ImportError> short_file = importer->import({.bytes = truncated, .path = "arm.gfxanim"}, {}, {});
    ASSERT_FALSE(short_file);
    EXPECT_EQ(short_file.error().code, ImportErrorCode::TRUNCATED);
    EXPECT_EQ(importer->probe(text_bytes("not an animation"), "x.gfxanim"), ProbeResult::NOT_THIS_FORMAT);
}

} // namespace
