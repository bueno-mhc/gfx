// Importers and the asset compiler on sources the tests write (gfx.tests.animation_import_support): what each format's
// importer reads; what the compiler makes of it (skeleton, skins, meshes skinned back onto their bind pose, clips sampled
// where the source says what they hold); assimp against cgltf and ufbx on the same sources; keyframe reduction; settings
// read and refused with their paths; the registry; damaged sources refused by every importer; a compiled asset read back
// in place.
#include <gtest/gtest.h>

import std;
import gfx.animation;
import gfx.animation.import;
import gfx.tests.animation_import_support;

namespace
{

using namespace gfx;
using namespace gfx::animation;
using namespace gfx::animation::literals;

/// The scene of @p text read as @p name.
auto
imported(std::string_view text,
         std::string_view name) -> ImportedScene
{
    const std::vector<std::byte> bytes = tests::as_bytes(text);
    std::expected<ImportedScene, ImportError> scene = import_scene(ImporterRegistry::with_builtins(), {.path = std::string{name}, .bytes = bytes});
    if (!scene)
    {
        throw std::runtime_error{describe_import_error(scene.error())};
    }
    return std::move(*scene);
}

/// The scene of @p text read as @p name by assimp alone.
auto
imported_by_assimp(std::string_view text,
                   std::string_view name) -> ImportedScene
{
    ImporterRegistry registry;
    registry.register_plugin(make_assimp_importer());
    const std::vector<std::byte> bytes = tests::as_bytes(text);
    std::expected<ImportedScene, ImportError> scene = import_scene(registry, {.path = std::string{name}, .bytes = bytes});
    if (!scene)
    {
        throw std::runtime_error{describe_import_error(scene.error())};
    }
    return std::move(*scene);
}

/// A compiled asset and its view.
struct Compiled
{
    std::vector<std::byte> blob{};
    AnimationAssetView view{};
    CompileReport report{};
};

auto
compiled(std::span<const ImportedScene> scenes,
         const AssetSettings& settings = {}) -> Compiled
{
    AnimationAssetWriter writer;
    const std::expected<CompileReport, ImportError> report = compile_asset(scenes, settings, writer, 42);
    if (!report)
    {
        throw std::runtime_error{describe_import_error(report.error())};
    }
    Compiled result{.blob = writer.write(), .report = *report};
    const std::expected<AnimationAssetView, AssetReadError> view = AnimationAssetView::parse(result.blob);
    if (!view)
    {
        throw std::runtime_error{describe_asset_error(view.error())};
    }
    result.view = *view;
    return result;
}

/// The pose of @p clip of @p skeleton at @p time.
auto
pose_at(const ClipView& clip,
        const SkeletonView& skeleton,
        float time) -> std::vector<SoaJointTransform>
{
    std::vector<std::uint32_t> cursor(clip.track_count());
    std::vector<SoaJointTransform> pose(soa_group_count(skeleton.joint_count()));
    sample_clip(clip, skeleton, time, cursor, pose);
    return pose;
}

/// The angle of @p rotation about @p axis (unit), radians.
auto
angle_about(const Quaternion& rotation,
            Vector3 axis) -> float
{
    return 2.0F * std::atan2(dot(Vector3{.x = rotation.x, .y = rotation.y, .z = rotation.z}, axis), rotation.w);
}

TEST(ImportTest, GltfNodesSkinsMeshesMorphTargetsAndAnimationsAreRead)
{
    const ImportedScene scene = imported(tests::test_gltf(), "test.gltf");
    EXPECT_EQ(scene.format, "glTF");
    ASSERT_EQ(scene.nodes.size(), 5U);
    EXPECT_EQ(scene.nodes[2].name, "knee");
    EXPECT_EQ(scene.nodes[2].parent, 1U);
    EXPECT_EQ(scene.nodes[0].local.scale.y, 2.0F);
    ASSERT_EQ(scene.skins.size(), 1U);
    EXPECT_EQ(scene.skins[0].joints, (std::vector<std::uint32_t>{1, 2, 3}));
    EXPECT_EQ(scene.skins[0].inverse_bind[2].rows[1].w, -2.0F);
    ASSERT_EQ(scene.meshes.size(), 1U);
    const ImportedPrimitive& primitive = scene.meshes[0].primitives.at(0);
    EXPECT_EQ(primitive.positions.size(), 4U);
    EXPECT_EQ(primitive.influences, 4U);
    EXPECT_EQ(primitive.indices.size(), 6U);
    ASSERT_EQ(primitive.morph_targets.size(), 1U);
    EXPECT_EQ(primitive.morph_targets[0].name, "bulge");
    ASSERT_EQ(scene.clips.size(), 1U);
    ASSERT_EQ(scene.clips[0].channels.size(), 4U);
    EXPECT_EQ(scene.clips[0].channels[1].interpolation, Interpolation::STEP);
    EXPECT_EQ(scene.clips[0].channels[2].interpolation, Interpolation::CUBIC_SPLINE);
    EXPECT_EQ(scene.clips[0].channels[3].target, TrackTarget::MORPH_WEIGHT);
    EXPECT_EQ(scene.clips[0].channels[3].components, 1U);
    EXPECT_FLOAT_EQ(scene.clips[0].duration, 1.0F);
}

TEST(ImportTest, ACompiledGltfSkinsItsMeshOntoItsBindPoseAndPlaysItsClip)
{
    const std::array scenes{imported(tests::test_gltf(), "test.gltf")};
    const Compiled asset = compiled(scenes, {.tolerance = 0.0F});
    EXPECT_EQ(asset.report.joints, 4U);
    EXPECT_EQ(asset.report.skins, 1U);
    EXPECT_EQ(asset.report.meshes, 1U);
    EXPECT_EQ(asset.report.clips, 1U);
    EXPECT_EQ(asset.view.header().source_hash, 42U);
    EXPECT_EQ(asset.view.header().importer_version, ANIMATION_IMPORTER_VERSION);

    // The skeleton: rig, hip, knee, foot (parents first), the rig's scale kept.
    const SkeletonView skeleton = asset.view.skeleton(0);
    ASSERT_EQ(skeleton.joint_count(), 4U);
    EXPECT_EQ(skeleton.joint_name(0), "rig");
    EXPECT_EQ(skeleton.joint_name(3), "foot");
    EXPECT_EQ(skeleton.rest_transform(0).scale.x, 2.0F);

    // At rest the palette is the identity: the mesh skins onto its own vertices.
    ASSERT_EQ(asset.view.skin_count(), 1U);
    ASSERT_EQ(asset.view.mesh_count(), 1U);
    const SkinView skin = asset.view.skin(0);
    const SkinnedMeshView mesh = asset.view.mesh(0);
    EXPECT_EQ(asset.view.mesh_skin(0), 0U);
    std::vector<AffineMatrix> model(skeleton.joint_count());
    local_to_model(skeleton, skeleton.rest_pose(), model);
    std::vector<AffineMatrix> palette(skin.size());
    skinning_matrices(model, skin, palette);
    std::vector<SkinnedVertex> vertices(mesh.vertex_count());
    skin_vertices(mesh, palette, {}, 0, vertices);
    const std::array expected{Vector3{.x = -0.5F}, Vector3{.x = 0.5F}, Vector3{.x = 0.5F, .y = 1.5F}, Vector3{.x = -0.5F, .y = 1.5F}};
    for (std::size_t vertex = 0; vertex < expected.size(); ++vertex)
    {
        EXPECT_LT(length(vertices[vertex].position - expected[vertex]), 1.0e-5F) << vertex;
    }
    EXPECT_EQ(mesh.parts().morph_target_count, 1U);

    // The clip: the knee halfway through its quarter turn, the hip stepping, the foot's spline, the morph weight.
    ASSERT_EQ(asset.view.clip_count(), 1U);
    const ClipView clip = asset.view.clip(0);
    EXPECT_EQ(clip.name(), "step");
    EXPECT_EQ(asset.view.find_clip("step"), 0U);
    const std::vector<SoaJointTransform> pose = pose_at(clip, skeleton, 0.25F);
    EXPECT_NEAR(angle_about(pose_joint(pose, 2).rotation, {.x = 1.0F}), std::numbers::pi_v<float> / 8.0F, 1.0e-4F);
    EXPECT_EQ(pose_joint(pose, 1).translation.y, 0.0F) << "STEP: the first key until the second";
    const std::vector<SoaJointTransform> middle = pose_at(clip, skeleton, 0.5F);
    EXPECT_NEAR(pose_joint(middle, 1).translation.y, 0.1F, 1.0e-4F);
    EXPECT_NEAR(pose_joint(middle, 3).scale.y, 1.5F, 1.0e-6F);
    std::vector<std::uint32_t> cursor(clip.track_count());
    std::array<float, 1> weights{};
    sample_morph_weights(clip, 0.75F, cursor, weights);
    EXPECT_NEAR(weights[0], 0.75F, 1.0e-6F);
}

TEST(ImportTest, BvhJointsChannelsAndUnitsAreRead)
{
    const std::array scenes{imported(tests::test_bvh(), "capture.bvh")};
    EXPECT_EQ(scenes[0].format, "BVH");
    ASSERT_EQ(scenes[0].nodes.size(), 2U) << "the end site is left out";
    const Compiled asset = compiled(scenes, {.scale = 0.01F, .tolerance = 0.0F});
    const SkeletonView skeleton = asset.view.skeleton(0);
    EXPECT_EQ(skeleton.name(), "capture");
    EXPECT_NEAR(skeleton.rest_transform(0).translation.y, 1.0F, 1.0e-6F) << "100 cm";
    const ClipView clip = asset.view.clip(0);
    EXPECT_EQ(clip.name(), "capture");
    EXPECT_NEAR(clip.duration(), 0.0666666F, 1.0e-5F);
    const std::vector<SoaJointTransform> pose = pose_at(clip, skeleton, clip.duration());
    const JointTransform hips = pose_joint(pose, 0);
    const JointTransform spine = pose_joint(pose, 1);
    EXPECT_NEAR(hips.translation.y, 1.1F, 1.0e-5F);
    EXPECT_NEAR(angle_about(hips.rotation, {.y = 1.0F}), std::numbers::pi_v<float> / 2.0F, 1.0e-4F);
    EXPECT_NEAR(angle_about(spine.rotation, {.x = 1.0F}), std::numbers::pi_v<float> / 6.0F, 1.0e-4F);
    EXPECT_NEAR(spine.translation.y, 0.2F, 1.0e-6F);
}

TEST(ImportTest, ObjMeshesAreStatic)
{
    const std::array scenes{imported(tests::test_obj(), "quad.obj")};
    EXPECT_EQ(scenes[0].format, "OBJ");
    const Compiled asset = compiled(scenes);
    ASSERT_EQ(asset.view.mesh_count(), 1U);
    const SkinnedMeshView mesh = asset.view.mesh(0);
    EXPECT_EQ(mesh.parts().influences, 0U);
    EXPECT_EQ(asset.view.mesh_skin(0), NO_SKIN);
    EXPECT_EQ(mesh.parts().indices.size(), 6U);
    for (const Vector3& position : mesh.parts().positions)
    {
        EXPECT_NEAR(position.y, 1.0F, 1.0e-6F);
    }
}

TEST(ImportTest, FbxSkeletonsSkinsAndBakedAnimationsAreRead)
{
    const std::array scenes{imported(tests::test_fbx(), "rig.fbx")};
    EXPECT_EQ(scenes[0].format, "FBX");
    ASSERT_EQ(scenes[0].skins.size(), 1U);
    const Compiled asset = compiled(scenes, {.tolerance = 0.0F});
    const SkeletonView skeleton = asset.view.skeleton(0);
    const std::optional<JointIndex> tip = skeleton.find_joint("tip"_joint);
    ASSERT_TRUE(tip.has_value());
    EXPECT_NEAR(skeleton.rest_transform(*tip).translation.y, 1.0F, 1.0e-5F);

    // Skinned back onto its bind pose at rest; the bend a quarter turn about +Z after one second.
    const SkinView skin = asset.view.skin(0);
    const SkinnedMeshView mesh = asset.view.mesh(0);
    std::vector<AffineMatrix> model(skeleton.joint_count());
    local_to_model(skeleton, skeleton.rest_pose(), model);
    std::vector<AffineMatrix> palette(skin.size());
    skinning_matrices(model, skin, palette);
    std::vector<SkinnedVertex> vertices(mesh.vertex_count());
    skin_vertices(mesh, palette, {}, 0, vertices);
    float highest = -1.0F;
    for (const SkinnedVertex& vertex : vertices)
    {
        highest = std::max(highest, vertex.position.y);
    }
    EXPECT_NEAR(highest, 1.0F, 1.0e-5F);
    const std::optional<std::uint32_t> bend = asset.view.find_clip("bend");
    ASSERT_TRUE(bend.has_value());
    const ClipView clip = asset.view.clip(*bend);
    EXPECT_NEAR(clip.duration(), 1.0F, 1.0e-3F);
    const std::vector<SoaJointTransform> pose = pose_at(clip, skeleton, clip.duration());
    EXPECT_NEAR(angle_about(pose_joint(pose, *tip).rotation, {.z = 1.0F}), std::numbers::pi_v<float> / 2.0F, 2.0e-3F);
}

TEST(ImportTest, KeysAreReducedWithinTheToleranceAndRotationKeysInserted)
{
    // A BVH of 61 frames: the hips moving at a constant speed (two keys suffice) and turning 180° about +Y.
    std::string text = "HIERARCHY\nROOT Hips\n{\n\tOFFSET 0 0 0\n\tCHANNELS 6 Xposition Yposition Zposition Zrotation Xrotation Yrotation\n}\n"
                       "MOTION\nFrames: 61\nFrame Time: 0.0333333\n";
    for (int frame = 0; frame <= 60; ++frame)
    {
        text += std::format("{} 0 0 0 0 {}\n", frame, frame * 3);
    }
    const std::array scenes{imported(text, "line.bvh")};
    const Compiled reduced = compiled(scenes, {.encoding = KeyEncoding::EXACT, .tolerance = 1.0e-4F});
    const Compiled kept = compiled(scenes, {.encoding = KeyEncoding::EXACT, .tolerance = 0.0F});
    EXPECT_GT(reduced.report.keys_before, 100U);
    EXPECT_LT(reduced.report.keys_after, 30U);
    EXPECT_EQ(kept.report.keys_after, kept.report.keys_before);

    // Both play the same motion within the tolerance (rotations judged at a meter).
    const SkeletonView skeleton = reduced.view.skeleton(0);
    for (const float time : {0.0F, 0.5F, 1.25F, 2.0F})
    {
        const JointTransform a = pose_joint(pose_at(reduced.view.clip(0), skeleton, time), 0);
        const JointTransform b = pose_joint(pose_at(kept.view.clip(0), skeleton, time), 0);
        EXPECT_NEAR(a.translation.x, b.translation.x, 2.0e-4F);
        EXPECT_LT(2.0F * std::acos(std::min(1.0F, std::abs(dot(a.rotation, b.rotation)))), 5.0e-3F) << time;
    }
}

TEST(ImportTest, SettingsRenameClipsAndAddEventsCurvesAndRootMotion)
{
    const std::string json = R"({"tolerance": 0, "encoding": "EXACT", "clips": {"step": {"name": "stride", "loop": "ONCE",
        "root_motion": "TRANSLATION", "root_joint": "hip",
        "events": [{"time": 0.5, "name": "footstep", "payload": 3}],
        "curves": [{"name": "contact", "interpolation": "STEP", "keys": [[0, 1], [0.5, 0]]}]}}})";
    const std::expected<AssetSettings, ImportError> settings = read_asset_settings(json);
    ASSERT_TRUE(settings.has_value()) << describe_import_error(settings.error());
    EXPECT_EQ(settings->encoding, KeyEncoding::EXACT);
    const std::array scenes{imported(tests::test_gltf(), "test.gltf")};
    const Compiled asset = compiled(scenes, *settings);
    const ClipView clip = asset.view.clip(0);
    EXPECT_EQ(clip.name(), "stride");
    EXPECT_EQ(clip.loop_mode(), LoopMode::ONCE);
    EXPECT_EQ(clip.root_motion(), RootMotionMode::TRANSLATION);
    ASSERT_EQ(clip.events().size(), 1U);
    EXPECT_EQ(clip.event_name(0), "footstep");
    EXPECT_EQ(clip.events()[0].payload, 3U);
    EXPECT_EQ(clip.find_curve("contact"_curve), 0U);
    EXPECT_EQ(sample_curve(clip, 0, 0.25F), 1.0F);
    EXPECT_EQ(sample_curve(clip, 0, 0.75F), 0.0F);
}

TEST(ImportTest, SettingsProblemsAreListedWithTheirPaths)
{
    const std::expected<AssetSettings, ImportError> wrong = read_asset_settings(
        R"({"scale": "big", "colour": 1, "maximum_influences": 6, "clips": {"walk": {"loop": "FOREVER", "events": [{"time": 1}]}}})", "hero.json");
    ASSERT_FALSE(wrong.has_value());
    const std::string text = describe_import_error(wrong.error());
    EXPECT_NE(text.find("hero.json"), std::string::npos) << text;
    EXPECT_NE(text.find("scale: a number is expected"), std::string::npos) << text;
    EXPECT_NE(text.find("colour: unknown setting"), std::string::npos) << text;
    EXPECT_NE(text.find("maximum_influences: 4 or 8 is expected"), std::string::npos) << text;
    EXPECT_NE(text.find("clips.walk.loop: 'FOREVER' is not one of ONCE, LOOP"), std::string::npos) << text;
    EXPECT_NE(text.find("every event needs a name"), std::string::npos) << text;
    EXPECT_FALSE(read_asset_settings("{ not json").has_value());
    EXPECT_TRUE(read_asset_settings("{}").has_value());
}

TEST(ImportTest, TheRegistryChoosesByContentThenExtensionAndReportsFailures)
{
    const ImporterRegistry registry = ImporterRegistry::with_builtins();
    EXPECT_EQ(registry.plugins().size(), 3U);
    const std::vector<std::byte> bvh = tests::as_bytes(tests::test_bvh());
    EXPECT_EQ(registry.find("anything.txt", bvh)->name(), "assimp") << "the content decides";
    EXPECT_EQ(registry.find("mesh.OBJ", {})->name(), "FBX") << "the extension, any case";
    EXPECT_EQ(registry.find("scene.DAE", {})->name(), "assimp");
    EXPECT_EQ(registry.find("rig.glb", {})->name(), "glTF") << "cgltf before assimp";
    EXPECT_EQ(registry.find("notes.txt", {}), nullptr);
    EXPECT_EQ(registry.find_named("assimp"), registry.find("scene.dae", {}));
    const std::expected<ImportedScene, ImportError> by_content = import_scene(registry, {.path = "anything.txt", .bytes = bvh});
    ASSERT_TRUE(by_content.has_value()) << describe_import_error(by_content.error());
    EXPECT_EQ(by_content->format, "BVH");
    const std::vector<std::byte> broken = tests::as_bytes("{\"asset\": {\"version\": \"2.0\"}, \"nodes\": [{\"children\": [7]}]}");
    const std::expected<ImportedScene, ImportError> gltf = import_scene(registry, {.path = "broken.gltf", .bytes = broken});
    ASSERT_FALSE(gltf.has_value());
    EXPECT_EQ(gltf.error().source, "broken.gltf");
    const std::vector<std::byte> bad_bvh = tests::as_bytes("HIERARCHY\nROOT Hips\n{\n\tOFFSET 0 0\n}\n");
    const std::expected<ImportedScene, ImportError> capture = import_scene(registry, {.path = "bad.bvh", .bytes = bad_bvh});
    ASSERT_FALSE(capture.has_value());
    EXPECT_EQ(capture.error().source, "bad.bvh");
    EXPECT_TRUE(capture.error().problem.starts_with("assimp: ")) << capture.error().problem;
    const std::vector<std::byte> unknown = tests::as_bytes("hello");
    const std::expected<ImportedScene, ImportError> nothing = import_scene(registry, {.path = "nothing.xyz", .bytes = unknown});
    ASSERT_FALSE(nothing.has_value());
    EXPECT_EQ(nothing.error().problem, "no importer reads this file");
}

TEST(ImportTest, ClipsOfOtherSourcesAreMappedToTheSkeletonByName)
{
    // The glTF gives the skeleton; a BVH whose joints are named like it gives a clip for them.
    const std::string bvh = "HIERARCHY\nROOT hip\n{\n\tOFFSET 0 0 0\n\tCHANNELS 3 Zrotation Xrotation Yrotation\n\tJOINT knee\n\t{\n\t\tOFFSET 0 1 0\n"
                            "\t\tCHANNELS 3 Zrotation Xrotation Yrotation\n\t}\n}\nMOTION\nFrames: 2\nFrame Time: 1\n0 0 0 0 0 0\n0 0 0 0 90 0\n";
    const std::array scenes{imported(tests::test_gltf(), "test.gltf"), imported(bvh, "kick.bvh")};
    const Compiled asset = compiled(scenes, {.tolerance = 0.0F});
    EXPECT_EQ(asset.report.clips, 2U);
    const std::optional<std::uint32_t> kick = asset.view.find_clip("kick");
    ASSERT_TRUE(kick.has_value());
    const SkeletonView skeleton = asset.view.skeleton(0);
    const std::vector<SoaJointTransform> pose = pose_at(asset.view.clip(*kick), skeleton, 1.0F);
    EXPECT_NEAR(angle_about(pose_joint(pose, 2).rotation, {.x = 1.0F}), std::numbers::pi_v<float> / 2.0F, 1.0e-4F) << "the knee by name";
}

/// The model-space translation of joint @p name of @p skeleton in @p pose.
auto
model_translation(const SkeletonView& skeleton,
                  std::span<const SoaJointTransform> pose,
                  std::string_view name) -> Vector3
{
    std::vector<AffineMatrix> model(skeleton.joint_count());
    local_to_model(skeleton, pose, model);
    const std::optional<JointIndex> joint = skeleton.find_joint(name);
    if (!joint)
    {
        throw std::runtime_error{std::format("no joint '{}'", name)};
    }
    const AffineMatrix& matrix = model[*joint];
    return {.x = matrix.rows[0].w, .y = matrix.rows[1].w, .z = matrix.rows[2].w};
}

/// The skinned positions of mesh 0 of @p asset at rest, sorted (readers may order vertices differently).
auto
rest_positions(const Compiled& asset) -> std::vector<std::array<float, 3>>
{
    const SkeletonView skeleton = asset.view.skeleton(0);
    const SkinView skin = asset.view.skin(asset.view.mesh_skin(0));
    const SkinnedMeshView mesh = asset.view.mesh(0);
    std::vector<AffineMatrix> model(skeleton.joint_count());
    local_to_model(skeleton, skeleton.rest_pose(), model);
    std::vector<AffineMatrix> palette(skin.size());
    skinning_matrices(model, skin, palette);
    std::vector<SkinnedVertex> vertices(mesh.vertex_count());
    skin_vertices(mesh, palette, {}, 0, vertices);
    std::vector<std::array<float, 3>> positions;
    for (const SkinnedVertex& vertex : vertices)
    {
        positions.push_back({vertex.position.x, vertex.position.y, vertex.position.z});
    }
    std::ranges::sort(positions);
    return positions;
}

TEST(ImportTest, AssimpReadsTheGltfAsCgltfDoes)
{
    // One document through both readers: the joints at the same places at rest and at every key, the same skinned quad,
    // the same morph weights (assimp's tree has a root node of its own above "rig": joints are compared in model space).
    const std::array by_cgltf{imported(tests::test_gltf(), "test.gltf")};
    const std::array by_assimp{imported_by_assimp(tests::test_gltf(), "test.gltf")};
    EXPECT_EQ(by_assimp[0].format, "glTF");
    const Compiled first = compiled(by_cgltf, {.tolerance = 0.0F});
    const Compiled second = compiled(by_assimp, {.tolerance = 0.0F});
    const SkeletonView first_skeleton = first.view.skeleton(0);
    const SkeletonView second_skeleton = second.view.skeleton(0);
    ASSERT_EQ(second.view.mesh_count(), 1U);
    const std::vector<std::array<float, 3>> first_positions = rest_positions(first);
    const std::vector<std::array<float, 3>> second_positions = rest_positions(second);
    ASSERT_EQ(first_positions.size(), second_positions.size());
    for (std::size_t vertex = 0; vertex < first_positions.size(); ++vertex)
    {
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            EXPECT_NEAR(first_positions[vertex][axis], second_positions[vertex][axis], 1.0e-5F) << vertex;
        }
    }
    const std::optional<std::uint32_t> first_step = first.view.find_clip("step");
    const std::optional<std::uint32_t> second_step = second.view.find_clip("step");
    ASSERT_TRUE(first_step.has_value() && second_step.has_value());
    for (const float time : {0.0F, 0.5F, 1.0F})
    {
        const std::vector<SoaJointTransform> first_pose = pose_at(first.view.clip(*first_step), first_skeleton, time);
        const std::vector<SoaJointTransform> second_pose = pose_at(second.view.clip(*second_step), second_skeleton, time);
        for (const std::string_view joint : {"hip", "knee", "foot"})
        {
            const Vector3 a = model_translation(first_skeleton, first_pose, joint);
            const Vector3 b = model_translation(second_skeleton, second_pose, joint);
            EXPECT_NEAR(a.x, b.x, 1.0e-5F) << joint << " at " << time;
            EXPECT_NEAR(a.y, b.y, 1.0e-5F) << joint << " at " << time;
            EXPECT_NEAR(a.z, b.z, 1.0e-5F) << joint << " at " << time;
        }
        std::array<float, 1> first_weights{};
        std::array<float, 1> second_weights{};
        std::vector<std::uint32_t> first_cursor(first.view.clip(*first_step).track_count());
        std::vector<std::uint32_t> second_cursor(second.view.clip(*second_step).track_count());
        sample_morph_weights(first.view.clip(*first_step), time, first_cursor, first_weights);
        sample_morph_weights(second.view.clip(*second_step), time, second_cursor, second_weights);
        EXPECT_NEAR(first_weights[0], second_weights[0], 1.0e-6F) << time;
    }
}

TEST(ImportTest, AssimpReadsTheFbxAsUfbxDoes)
{
    // The ASCII FBX through assimp: "tip" a meter above "root", the quad skinned back onto its bind pose, and "bend" a quarter
    // turn about +Z after its second, as ufbx reads them (FbxSkeletonsSkinsAndBakedAnimationsAreRead).
    const std::array scenes{imported_by_assimp(tests::test_fbx(), "rig.fbx")};
    EXPECT_EQ(scenes[0].format, "FBX");
    const Compiled asset = compiled(scenes, {.tolerance = 0.0F});
    const SkeletonView skeleton = asset.view.skeleton(0);
    EXPECT_NEAR(model_translation(skeleton, skeleton.rest_pose(), "tip").y - model_translation(skeleton, skeleton.rest_pose(), "root").y, 1.0F, 1.0e-5F);
    float highest = -1.0F;
    for (const std::array<float, 3>& position : rest_positions(asset))
    {
        highest = std::max(highest, position[1]);
    }
    EXPECT_NEAR(highest, 1.0F, 1.0e-5F);
    ASSERT_GE(asset.view.clip_count(), 1U);
    std::optional<std::uint32_t> bend;
    for (std::uint32_t clip = 0; clip < asset.view.clip_count(); ++clip)
    {
        if (asset.view.clip(clip).name().contains("bend"))
        {
            bend = clip;
        }
    }
    ASSERT_TRUE(bend.has_value());
    const ClipView clip = asset.view.clip(*bend);
    EXPECT_NEAR(clip.duration(), 1.0F, 1.0e-3F);
    const std::vector<SoaJointTransform> pose = pose_at(clip, skeleton, clip.duration());
    EXPECT_NEAR(angle_about(pose_joint(pose, *skeleton.find_joint("tip")).rotation, {.z = 1.0F}), std::numbers::pi_v<float> / 2.0F, 2.0e-3F);
}

TEST(ImportTest, ColladaJointsAndMatrixAnimationsAreRead)
{
    // Collada through assimp (the registry's choice for .dae): matrices decomposed, the animation's keys halfway at 0.5 s.
    const std::array scenes{imported(tests::test_collada(), "bend.dae")};
    EXPECT_EQ(scenes[0].format, "Collada");
    const Compiled asset = compiled(scenes, {.tolerance = 0.0F});
    const SkeletonView skeleton = asset.view.skeleton(0);
    const std::optional<JointIndex> tip = skeleton.find_joint("tip");
    ASSERT_TRUE(tip.has_value());
    EXPECT_NEAR(skeleton.rest_transform(*tip).translation.y, 1.0F, 1.0e-6F);
    ASSERT_GE(asset.view.clip_count(), 1U);
    const ClipView clip = asset.view.clip(0);
    EXPECT_NEAR(clip.duration(), 1.0F, 1.0e-5F);
    EXPECT_NEAR(angle_about(pose_joint(pose_at(clip, skeleton, 1.0F), *tip).rotation, {.z = 1.0F}), std::numbers::pi_v<float> / 2.0F, 1.0e-4F);
    EXPECT_NEAR(angle_about(pose_joint(pose_at(clip, skeleton, 0.5F), *tip).rotation, {.z = 1.0F}), std::numbers::pi_v<float> / 4.0F, 1.0e-3F);
    EXPECT_NEAR(pose_joint(pose_at(clip, skeleton, 0.5F), *tip).translation.y, 1.0F, 1.0e-5F);
}

TEST(ImportTest, DamagedSourcesAreRefusedByEveryImporterWithoutCrashing)
{
    // Every test source cut short at several lengths and with bytes overwritten in its middle, given to every importer:
    // each answers with a scene or an ImportError, never an exception or a crash; nothing at all is an error.
    const std::array<std::pair<std::string, std::string_view>, 5> sources{{{tests::test_gltf(), "a.gltf"},
                                                                           {tests::test_fbx(), "a.fbx"},
                                                                           {tests::test_bvh(), "a.bvh"},
                                                                           {tests::test_obj(), "a.obj"},
                                                                           {tests::test_collada(), "a.dae"}}};
    const std::array<std::unique_ptr<ImporterPlugin>, 3> plugins{make_gltf_importer(), make_fbx_importer(), make_assimp_importer()};
    std::size_t refusals = 0;
    for (const auto& [text, name] : sources)
    {
        const std::vector<std::byte> whole = tests::as_bytes(text);
        std::vector<std::vector<std::byte>> damaged;
        for (const std::size_t length : {std::size_t{0}, std::size_t{1}, std::size_t{7}, whole.size() / 3, whole.size() / 2, whole.size() - 5})
        {
            damaged.emplace_back(whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(length));
        }
        std::vector<std::byte> overwritten = whole;
        for (std::size_t index = overwritten.size() / 2; index < std::min(overwritten.size(), overwritten.size() / 2 + 64); ++index)
        {
            overwritten[index] = static_cast<std::byte>(0xA5U ^ index);
        }
        damaged.push_back(std::move(overwritten));
        for (const std::unique_ptr<ImporterPlugin>& plugin : plugins)
        {
            for (const std::vector<std::byte>& bytes : damaged)
            {
                std::optional<std::expected<ImportedScene, ImportError>> result;
                EXPECT_NO_THROW(result.emplace(plugin->import({.path = std::string{name}, .bytes = bytes}))) << plugin->name() << " " << name << " " << bytes.size();
                if (result && !result->has_value())
                {
                    ++refusals;
                    EXPECT_FALSE(result->error().problem.empty());
                }
                if (bytes.empty())
                {
                    EXPECT_TRUE(result && !result->has_value()) << plugin->name() << " read an empty " << name;
                }
            }
        }
    }
    EXPECT_GT(refusals, 50U);
}

} // namespace
