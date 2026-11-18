// The CLIPS, SKINS and MESHES sections of `.gfxanim` assets: a clip of every interpolation and encoding with events, a
// curve and root motion, a skin, a skinned and morphed mesh and a static one written and read back in place equal to the
// originals (sampling and skinning give the same bits); damage to each section found and named.
#include <gtest/gtest.h>

import std;
import gfx.core.binary;
import gfx.core.math;
import gfx.core.types;
import gfx.animation;
import gfx.tests.animation_support;

namespace
{

using namespace gfx;
using namespace gfx::animation;
using namespace gfx::animation::literals;

/// What one asset holds, built in code.
struct Contents
{
    Skeleton skeleton = gfx::tests::humanoid();
    std::optional<AnimationClip> clip{};
    std::optional<Skin> skin{};
    std::optional<SkinnedMesh> mesh{};
    std::optional<SkinnedMesh> statue{};
};

auto
make_contents() -> std::unique_ptr<Contents>
{
    auto contents = std::make_unique<Contents>();
    const SkeletonView skeleton = contents->skeleton.view();

    // A clip: quantized and exact LINEAR joints, a STEP rotation, a cubic translation, morph weights, a curve, two
    // events, root motion.
    const std::array times{0.0F, 0.5F, 1.0F, 2.0F};
    const std::array translations{0.0F, 1.0F, 0.0F, 0.1F, 1.0F, 0.5F, 0.0F, 1.0F, 1.0F, 0.2F, 1.0F, 2.0F};
    const std::array rotations{0.0F, 0.0F, 0.0F, 1.0F, 0.0F, 0.38268343F, 0.0F, 0.92387953F, 0.0F, 0.70710678F, 0.0F, 0.70710678F, 0.0F, 1.0F, 0.0F, 0.0F};
    std::vector<float> cubic(times.size() * 9, 0.0F);
    for (std::size_t key = 0; key < times.size(); ++key)
    {
        cubic[key * 9 + 3] = static_cast<float>(key);
        cubic[key * 9 + 7] = 0.5F;
    }
    const std::array weights{0.0F, 0.25F, 1.0F, 0.0F};
    const std::array curve{1.0F, 0.0F, 1.0F, 0.0F};
    const std::array tracks{
        ClipTrackDescription{.target = TrackTarget::TRANSLATION, .target_index = 0, .times = times, .values = translations},
        ClipTrackDescription{.target = TrackTarget::ROTATION, .target_index = 0, .times = times, .values = rotations},
        ClipTrackDescription{.target = TrackTarget::ROTATION, .target_index = 5, .interpolation = Interpolation::STEP, .times = times, .values = rotations},
        ClipTrackDescription{.target = TrackTarget::TRANSLATION, .target_index = 9, .interpolation = Interpolation::CUBIC_SPLINE, .times = times,
                             .values = cubic},
        ClipTrackDescription{.target = TrackTarget::MORPH_WEIGHT, .target_index = 0, .times = times, .values = weights},
        ClipTrackDescription{.target = TrackTarget::CURVE, .target_index = 0, .interpolation = Interpolation::STEP, .times = times, .values = curve}};
    const std::array<std::string_view, 1> curve_names{"contact"};
    const std::array events{ClipEventDescription{.time = 1.25F, .name = "right", .payload = 7}, ClipEventDescription{.time = 0.25F, .name = "left"}};
    contents->clip.emplace(skeleton, ClipDescription{.name = "walk",
                                                     .duration = 2.0F,
                                                     .tracks = tracks,
                                                     .curve_names = curve_names,
                                                     .events = events,
                                                     .morph_target_count = 1,
                                                     .root_motion = RootMotionMode::TRANSLATION_AND_YAW});

    // A skin of every joint (inverse binds of the rest pose), a skinned mesh with a morph target, a static mesh.
    std::vector<AffineMatrix> model(skeleton.joint_count());
    local_to_model(skeleton, skeleton.rest_pose(), model);
    std::vector<SkinJoint> joints;
    for (std::uint32_t joint = 0; joint < skeleton.joint_count(); ++joint)
    {
        joints.push_back({.joint = static_cast<JointIndex>(joint), .inverse_bind = inverse(model[joint])});
    }
    contents->skin.emplace(skeleton, "body", joints);
    std::mt19937 generator{7};
    std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
    constexpr std::size_t VERTICES = 37;
    std::vector<Vector3> positions;
    std::vector<Vector3> normals;
    std::vector<Vector2> uvs;
    std::vector<std::uint8_t> vertex_joints;
    std::vector<float> vertex_weights;
    std::vector<Vector3> deltas;
    for (std::size_t vertex = 0; vertex < VERTICES; ++vertex)
    {
        positions.push_back({.x = unit(generator), .y = unit(generator) + 1.0F, .z = unit(generator)});
        normals.push_back(normalized(Vector3{.x = unit(generator), .y = unit(generator), .z = 1.5F}));
        uvs.push_back({.x = unit(generator), .y = unit(generator)});
        for (std::size_t slot = 0; slot < 4; ++slot)
        {
            vertex_joints.push_back(static_cast<std::uint8_t>((vertex * 3 + slot * 5) % skeleton.joint_count()));
            vertex_weights.push_back(0.1F + std::abs(unit(generator)));
        }
        deltas.push_back(vertex % 3 == 0 ? Vector3{} : Vector3{.x = 0.01F * static_cast<float>(vertex)});
    }
    std::vector<std::uint32_t> indices;
    for (std::uint32_t triangle = 0; triangle + 2 < VERTICES; ++triangle)
    {
        indices.insert(indices.end(), {triangle, triangle + 1, triangle + 2});
    }
    const std::array morphs{MorphTargetDescription{.positions = deltas}};
    contents->mesh.emplace(SkinnedMeshDescription{.name = "body_mesh",
                                                  .palette_size = contents->skin->view().size(),
                                                  .positions = positions,
                                                  .normals = normals,
                                                  .uvs = uvs,
                                                  .joints = vertex_joints,
                                                  .weights = vertex_weights,
                                                  .indices = indices,
                                                  .morph_targets = morphs});
    contents->statue.emplace(SkinnedMeshDescription{.name = "statue", .influences = 0, .positions = positions, .normals = normals, .indices = indices});
    return contents;
}

/// The asset holding @p contents.
auto
written(const Contents& contents) -> std::vector<std::byte>
{
    AnimationAssetWriter writer;
    const std::uint32_t skeleton = writer.add_skeleton(contents.skeleton.view());
    writer.add_clip(skeleton, contents.clip->view());
    const std::uint32_t skin = writer.add_skin(skeleton, contents.skin->view());
    writer.add_mesh(skin, contents.mesh->view());
    writer.add_mesh(NO_SKIN, contents.statue->view());
    return writer.write();
}

/// Whether the bytes of @p first and @p second are equal.
template<class Value>
auto
same_bytes(std::span<const Value> first,
           std::span<const Value> second) -> bool
{
    return first.size() == second.size() && std::ranges::equal(std::as_bytes(first), std::as_bytes(second));
}

TEST(AnimationAssetSectionsTest, ClipsSkinsAndMeshesReadBackInPlaceEqualToTheOriginals)
{
    const std::unique_ptr<Contents> contents = make_contents();
    const std::vector<std::byte> blob = written(*contents);
    gfx::tests::PlacedBlob placed{blob};
    const std::expected<AnimationAssetView, AssetReadError> view = AnimationAssetView::parse(placed.bytes());
    ASSERT_TRUE(view.has_value()) << describe_asset_error(view.error());
    ASSERT_EQ(view->clip_count(), 1U);
    ASSERT_EQ(view->skin_count(), 1U);
    ASSERT_EQ(view->mesh_count(), 2U);
    EXPECT_EQ(view->clip_skeleton(0), 0U);
    EXPECT_EQ(view->skin_skeleton(0), 0U);
    EXPECT_EQ(view->mesh_skin(0), 0U);
    EXPECT_EQ(view->mesh_skin(1), NO_SKIN);
    EXPECT_EQ(view->find_clip("walk"), 0U);
    EXPECT_EQ(view->find_mesh("statue"), 1U);
    EXPECT_FALSE(view->find_clip("run").has_value());

    // The clip: every scalar and array, names through the asset's NAMES.
    const ClipView::Parts original = contents->clip->view().parts();
    const ClipView::Parts read = view->clip(0).parts();
    EXPECT_EQ(read.name, "walk");
    EXPECT_EQ(read.duration, original.duration);
    EXPECT_EQ(read.loop, original.loop);
    EXPECT_EQ(read.root_motion, original.root_motion);
    EXPECT_EQ(read.flags, original.flags);
    EXPECT_EQ(read.skeleton_hash, original.skeleton_hash);
    EXPECT_EQ(read.joint_count, original.joint_count);
    EXPECT_EQ(read.morph_target_count, original.morph_target_count);
    EXPECT_EQ(read.root_translation_track, original.root_translation_track);
    EXPECT_EQ(read.root_rotation_track, original.root_rotation_track);
    EXPECT_TRUE(std::ranges::equal(read.tracks, original.tracks));
    EXPECT_TRUE(same_bytes(read.times, original.times));
    EXPECT_TRUE(same_bytes(read.values, original.values));
    EXPECT_TRUE(std::ranges::equal(read.words, original.words));
    EXPECT_TRUE(std::ranges::equal(read.ranges, original.ranges));
    ASSERT_EQ(read.events.size(), 2U);
    EXPECT_EQ(view->clip(0).event_name(0), "left");
    EXPECT_EQ(view->clip(0).event_name(1), "right");
    EXPECT_EQ(read.events[1].payload, 7U);
    EXPECT_EQ(read.events[1].hash, original.events[1].hash);
    EXPECT_EQ(view->clip(0).find_curve("contact"_curve), 0U);
    EXPECT_FALSE(read.words.empty()) << "a quantized track was written";

    // Sampled from the asset and from the clip: the same bits at any time.
    const SkeletonView skeleton = view->skeleton(0);
    for (const float time : {0.0F, 0.3F, 0.5F, 0.99F, 1.7F, 2.0F})
    {
        std::vector<std::uint32_t> first_cursor(original.tracks.size());
        std::vector<std::uint32_t> second_cursor(original.tracks.size());
        std::vector<SoaJointTransform> first(soa_group_count(skeleton.joint_count()));
        std::vector<SoaJointTransform> second(first.size());
        sample_clip(contents->clip->view(), contents->skeleton.view(), time, first_cursor, first);
        sample_clip(view->clip(0), skeleton, time, second_cursor, second);
        EXPECT_TRUE(same_bytes(std::span<const SoaJointTransform>{first}, std::span<const SoaJointTransform>{second})) << time;
        EXPECT_EQ(sample_curve(contents->clip->view(), 0, time), sample_curve(view->clip(0), 0, time)) << time;
    }

    // The skin and the meshes, skinned and morphed alike.
    EXPECT_EQ(view->skin(0).parts().name, "body");
    EXPECT_TRUE(std::ranges::equal(view->skin(0).parts().joints, contents->skin->view().parts().joints));
    EXPECT_TRUE(same_bytes(view->skin(0).parts().inverse_bind, contents->skin->view().parts().inverse_bind));
    for (const auto& [index, mesh] : {std::pair{0U, &*contents->mesh}, std::pair{1U, &*contents->statue}})
    {
        const SkinnedMeshView::Parts expected = mesh->view().parts();
        const SkinnedMeshView::Parts actual = view->mesh(index).parts();
        EXPECT_EQ(actual.name, expected.name);
        EXPECT_EQ(actual.vertex_count, expected.vertex_count);
        EXPECT_EQ(actual.influences, expected.influences);
        EXPECT_EQ(actual.palette_size, expected.palette_size);
        EXPECT_EQ(actual.morph_target_count, expected.morph_target_count);
        EXPECT_TRUE(same_bytes(actual.positions, expected.positions)) << index;
        EXPECT_TRUE(std::ranges::equal(actual.normals, expected.normals)) << index;
        EXPECT_TRUE(std::ranges::equal(actual.tangents, expected.tangents)) << index;
        EXPECT_TRUE(same_bytes(actual.uvs, expected.uvs)) << index;
        EXPECT_TRUE(std::ranges::equal(actual.joints, expected.joints)) << index;
        EXPECT_TRUE(std::ranges::equal(actual.weights, expected.weights)) << index;
        EXPECT_TRUE(std::ranges::equal(actual.indices, expected.indices)) << index;
        EXPECT_TRUE(std::ranges::equal(actual.morph_offsets, expected.morph_offsets)) << index;
        EXPECT_TRUE(same_bytes(actual.morph_deltas, expected.morph_deltas)) << index;
    }
    std::vector<AffineMatrix> model(skeleton.joint_count());
    local_to_model(skeleton, skeleton.rest_pose(), model);
    std::vector<AffineMatrix> palette(view->skin(0).size());
    skinning_matrices(model, view->skin(0), palette);
    const std::array morph_weights{0.75F};
    std::vector<SkinnedVertex> first(contents->mesh->view().vertex_count());
    std::vector<SkinnedVertex> second(first.size());
    skin_vertices(contents->mesh->view(), palette, morph_weights, 0, first);
    skin_vertices(view->mesh(0), palette, morph_weights, 0, second);
    EXPECT_TRUE(same_bytes(std::span<const SkinnedVertex>{first}, std::span<const SkinnedVertex>{second}));
}

TEST(AnimationAssetSectionsTest, DamageToClipsSkinsAndMeshesIsFoundAndNamed)
{
    // Each damage written into a copy whose checksums are then recomputed: the content checks find it.
    const std::unique_ptr<Contents> contents = make_contents();
    const std::vector<std::byte> original = written(*contents);
    gfx::tests::PlacedBlob reference{original};
    const AnimationAssetView view = *AnimationAssetView::parse(reference.bytes());
    using namespace asset_layout;
    const std::size_t clips = static_cast<std::size_t>(view.find_section(AnimationAssetSection::CLIPS)->offset);
    const std::size_t skins = static_cast<std::size_t>(view.find_section(AnimationAssetSection::SKINS)->offset);
    const std::size_t meshes = static_cast<std::size_t>(view.find_section(AnimationAssetSection::MESHES)->offset);
    const std::size_t clip = clips + Records::RECORDS;
    const std::size_t skin = skins + Records::RECORDS;
    const std::size_t mesh = meshes + Records::RECORDS;
    const auto word = [&](std::size_t offset) { return load_little_endian<std::uint32_t>(std::span<const std::byte>{original}, offset); };
    const std::size_t tracks = clips + word(clip + ClipRecord::TRACKS);
    const std::size_t times = clips + word(clip + ClipRecord::TIMES);
    const std::size_t events = clips + word(clip + ClipRecord::EVENTS);
    const std::size_t palette = skins + word(skin + SkinRecord::JOINTS);
    const std::size_t weights = meshes + word(mesh + MeshRecord::WEIGHTS);
    const std::size_t indices = meshes + word(mesh + MeshRecord::INDICES);
    const std::size_t morph_offsets = meshes + word(mesh + MeshRecord::MORPH_OFFSETS);
    const std::size_t statue = mesh + MeshRecord::SIZE;

    struct Damage
    {
        std::string_view name{};
        AnimationAssetSection section{};
        std::string_view detail{};
        std::function<void(std::span<std::byte>)> apply{};
    };
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const std::vector<Damage> damages{
        {"clip duration", AnimationAssetSection::CLIPS, "duration, loop mode", [&](auto bytes) { store_little_endian(bytes, clip + ClipRecord::DURATION, nan); }},
        {"clip skeleton hash", AnimationAssetSection::CLIPS, "skeleton hash or joint count",
         [&](auto bytes) { store_little_endian(bytes, clip + ClipRecord::SKELETON_HASH, std::uint64_t{1}); }},
        {"track target", AnimationAssetSection::CLIPS, "is unknown",
         [&](auto bytes) { store_little_endian(bytes, tracks + TrackEntry::TARGET, std::uint8_t{99}); }},
        {"track joint", AnimationAssetSection::CLIPS, "target index is out of range",
         [&](auto bytes) { store_little_endian(bytes, tracks + TrackEntry::TARGET_INDEX, std::uint32_t{200}); }},
        {"track order", AnimationAssetSection::CLIPS, "not ordered",
         [&](auto bytes) { store_little_endian(bytes, tracks + TrackEntry::TARGET_INDEX, std::uint32_t{20}); }},
        {"key time", AnimationAssetSection::CLIPS, "key's time", [&](auto bytes) { store_little_endian(bytes, times + 4, nan); }},
        {"key count", AnimationAssetSection::CLIPS, "outside the clip's",
         [&](auto bytes) { store_little_endian(bytes, tracks + TrackEntry::KEY_COUNT, std::uint32_t{4000}); }},
        {"event hash", AnimationAssetSection::CLIPS, "an event is out of order",
         [&](auto bytes) { store_little_endian(bytes, events + EventEntry::HASH, std::uint32_t{12345}); }},
        {"root track", AnimationAssetSection::CLIPS, "root-motion tracks",
         [&](auto bytes) { store_little_endian(bytes, clip + ClipRecord::ROOT_TRANSLATION_TRACK, NO_TRACK); }},
        {"palette joint", AnimationAssetSection::SKINS, "palette entry is not a joint", [&](auto bytes) { store_little_endian(bytes, palette, std::uint16_t{999}); }},
        {"skin skeleton hash", AnimationAssetSection::SKINS, "skeleton hash",
         [&](auto bytes) { store_little_endian(bytes, skin + SkinRecord::SKELETON_HASH, std::uint64_t{1}); }},
        {"vertex weight", AnimationAssetSection::MESHES, "do not sum to 65535", [&](auto bytes) { store_little_endian(bytes, weights, std::uint16_t{1}); }},
        {"triangle index", AnimationAssetSection::MESHES, "names no vertex", [&](auto bytes) { store_little_endian(bytes, indices + 8, std::uint32_t{37}); }},
        {"morph offsets", AnimationAssetSection::MESHES, "morph offsets", [&](auto bytes) { store_little_endian(bytes, morph_offsets, std::uint32_t{1}); }},
        {"static mesh skin", AnimationAssetSection::MESHES, "a static mesh has a skin",
         [&](auto bytes) { store_little_endian(bytes, statue + MeshRecord::SKIN, std::uint32_t{0}); }},
        {"mesh flags", AnimationAssetSection::MESHES, "flags", [&](auto bytes) { store_little_endian(bytes, mesh + MeshRecord::FLAGS, std::uint32_t{6}); }},
    };
    for (const Damage& damage : damages)
    {
        gfx::tests::PlacedBlob blob{original};
        damage.apply(blob.bytes());
        gfx::tests::refresh_checksums(blob.bytes());
        const std::expected<AnimationAssetView, AssetReadError> parsed = AnimationAssetView::parse(blob.bytes());
        ASSERT_FALSE(parsed.has_value()) << damage.name;
        EXPECT_EQ(parsed.error().problem, AssetProblem::MALFORMED_SECTION) << damage.name << ": " << describe_asset_error(parsed.error());
        EXPECT_EQ(parsed.error().section, damage.section) << damage.name;
        EXPECT_NE(describe_asset_error(parsed.error()).find(damage.detail), std::string::npos) << damage.name << ": " << describe_asset_error(parsed.error());
    }

    // The writer refuses what the asset could not hold.
    AnimationAssetWriter writer;
    EXPECT_THROW(writer.add_clip(0, contents->clip->view()), AnimationError) << "no skeleton yet";
    writer.add_skeleton(contents->skeleton.view());
    EXPECT_THROW(writer.add_mesh(0, contents->mesh->view()), AnimationError) << "no skin yet";
    EXPECT_THROW(writer.add_mesh(0, contents->statue->view()), AnimationError) << "a static mesh with a skin";
}

TEST(AnimationAssetSectionsTest, RandomDamageIsRefusedOrLeavesAssetsThatPlaySafely)
{
    // A thousand random damages (one to four bytes, checksums recomputed): parse() refuses each, or what it accepts samples,
    // collects events and skins within its arrays (every value finite) — the reader's checks are what run-time code trusts.
    const std::unique_ptr<Contents> contents = make_contents();
    const std::vector<std::byte> original = written(*contents);
    std::mt19937 generator{2026};
    std::uniform_int_distribution<std::size_t> position{asset_layout::Header::SIZE, original.size() - 1};
    std::uniform_int_distribution<int> byte{0, 255};
    std::uniform_int_distribution<int> count{1, 4};
    std::size_t refused = 0;
    std::size_t accepted = 0;
    for (int trial = 0; trial < 1000; ++trial)
    {
        gfx::tests::PlacedBlob blob{original};
        for (int change = count(generator); change > 0; --change)
        {
            blob.bytes()[position(generator)] = static_cast<std::byte>(byte(generator));
        }
        gfx::tests::refresh_checksums(blob.bytes());
        const std::expected<AnimationAssetView, AssetReadError> view = AnimationAssetView::parse(blob.bytes());
        if (!view)
        {
            ++refused;
            continue;
        }
        ++accepted;
        const SkeletonView skeleton = view->skeleton(0);
        std::vector<SoaJointTransform> pose(soa_group_count(skeleton.joint_count()));
        for (std::uint32_t index = 0; index < view->clip_count(); ++index)
        {
            const ClipView clip = view->clip(index);
            std::vector<std::uint32_t> cursor(clip.track_count());
            for (const float time : {0.0F, 0.7F, clip.duration()})
            {
                sample_clip(clip, view->skeleton(view->clip_skeleton(index)), time, cursor, pose);
            }
            AnimationEventQueue queue{8};
            collect_events(clip, 0.0F, clip.duration(), 0, 1.0F, 0, queue);
        }
        std::vector<AffineMatrix> model(skeleton.joint_count());
        local_to_model(skeleton, skeleton.rest_pose(), model);
        for (std::uint32_t index = 0; index < view->mesh_count(); ++index)
        {
            const SkinnedMeshView mesh = view->mesh(index);
            std::vector<AffineMatrix> palette(mesh.parts().palette_size);
            if (view->mesh_skin(index) != NO_SKIN)
            {
                const SkinView skin = view->skin(view->mesh_skin(index));
                palette.resize(skin.size());
                skinning_matrices(model, skin, palette);
            }
            std::vector<float> weights(mesh.parts().morph_target_count, 0.5F);
            std::vector<SkinnedVertex> vertices(mesh.vertex_count());
            skin_vertices(mesh, palette, weights, 0, vertices);
        }
    }
    EXPECT_GT(refused, 100U);
    EXPECT_GT(accepted, 100U) << "damage to values the format allows (positions, weights within range) is accepted";
}

} // namespace
