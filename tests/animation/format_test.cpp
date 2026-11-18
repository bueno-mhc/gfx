// The `.gfxanim` format: a blob written by hand from the layout (in a constant expression) parses at compile time and is
// byte for byte what AnimationAssetWriter writes; written skeletons read back in place equal to the originals and work in
// local_to_model(); every kind of damage is found and named (each content check reached with fresh checksums).
#include <gtest/gtest.h>

import std;
import gfx.core.binary;
import gfx.animation;
import gfx.tests.animation_support;

namespace
{

using namespace gfx;
using namespace gfx::animation;
using namespace gfx::animation::literals;
namespace layout = gfx::animation::asset_layout;

// ================================================================================================= A blob written by hand

/// Size of the hand-written blob: header 64, section table 64, NAMES 43 (padded to 48), SKELETONS 256.
constexpr std::size_t TINY_SIZE = 432;

/// A skeleton "tiny" of two joints, "root" and "tip" one meter above it, written from the layout of
/// docs/animation-format.md (names in the order the writer adds them: the skeleton's, then its joints').
constexpr auto
make_tiny() -> std::array<std::byte, TINY_SIZE>
{
    std::array<std::byte, TINY_SIZE> blob{};
    const std::span<std::byte> bytes{blob};
    const auto put_text = [&](std::size_t offset, std::string_view text) {
        for (std::size_t index = 0; index < text.size(); ++index)
        {
            bytes[offset + index] = static_cast<std::byte>(text[index]);
        }
    };
    constexpr std::size_t NAMES = 128;
    constexpr std::size_t SKELETONS = 176;

    // NAMES: three names, 11 characters.
    store_little_endian(bytes, NAMES + layout::Names::COUNT, std::uint32_t{3});
    store_little_endian(bytes, NAMES + layout::Names::CHARACTER_BYTES, std::uint32_t{11});
    const std::array<std::pair<std::uint32_t, std::uint32_t>, 3> entries{{{0, 4}, {4, 4}, {8, 3}}};
    for (std::size_t index = 0; index < entries.size(); ++index)
    {
        store_little_endian(bytes, NAMES + layout::Names::ENTRIES + index * 8, entries[index].first);
        store_little_endian(bytes, NAMES + layout::Names::ENTRIES + index * 8 + 4, entries[index].second);
    }
    put_text(NAMES + layout::Names::ENTRIES + 24, "tinyroottip");

    // SKELETONS: one record; parents at 64, joint names at 80, the rest pose (one group) at 96.
    store_little_endian(bytes, SKELETONS + layout::Skeletons::COUNT, std::uint32_t{1});
    constexpr std::size_t RECORD = SKELETONS + layout::Skeletons::RECORDS;
    store_little_endian(bytes, RECORD + layout::SkeletonRecord::JOINT_COUNT, std::uint32_t{2});
    store_little_endian(bytes, RECORD + layout::SkeletonRecord::NAME, std::uint32_t{0});
    store_little_endian(bytes, RECORD + layout::SkeletonRecord::PARENTS, std::uint32_t{64});
    store_little_endian(bytes, RECORD + layout::SkeletonRecord::JOINT_NAMES, std::uint32_t{80});
    store_little_endian(bytes, RECORD + layout::SkeletonRecord::REST_POSE, std::uint32_t{96});
    store_little_endian(bytes, SKELETONS + 64, NO_PARENT_JOINT);
    store_little_endian(bytes, SKELETONS + 66, std::uint16_t{0});
    const std::array<JointNameRecord, 2> joint_names{JointNameRecord{.hash = ("root"_joint).value(), .name = 1},
                                                     JointNameRecord{.hash = ("tip"_joint).value(), .name = 2}};
    for (std::size_t joint = 0; joint < joint_names.size(); ++joint)
    {
        store_little_endian(bytes, SKELETONS + 80 + joint * 8, joint_names[joint].hash);
        store_little_endian(bytes, SKELETONS + 84 + joint * 8, joint_names[joint].name);
    }
    const std::array<JointIndex, 2> parents{NO_PARENT_JOINT, 0};
    store_little_endian(bytes, RECORD + layout::SkeletonRecord::HASH, skeleton_hash(parents, joint_names));
    SoaJointTransform group{};
    group.translation_y[1] = 1.0F;
    const std::array lanes{group.translation_x, group.translation_y, group.translation_z, group.rotation_x, group.rotation_y,
                           group.rotation_z, group.rotation_w, group.scale_x, group.scale_y, group.scale_z};
    for (std::size_t lane = 0; lane < lanes.size(); ++lane)
    {
        for (std::size_t joint = 0; joint < SOA_JOINTS; ++joint)
        {
            store_little_endian(bytes, SKELETONS + 96 + (lane * SOA_JOINTS + joint) * 4, lanes[lane][joint]);
        }
    }

    // The section table and the header, checksums last.
    const std::array<std::array<std::uint64_t, 3>, 2> sections{{{0, NAMES, 43}, {1, SKELETONS, 256}}};
    for (std::size_t index = 0; index < sections.size(); ++index)
    {
        const std::size_t entry = layout::Header::SIZE + index * layout::SectionEntry::SIZE;
        store_little_endian(bytes, entry + layout::SectionEntry::KIND, static_cast<std::uint32_t>(sections[index][0]));
        store_little_endian(bytes, entry + layout::SectionEntry::OFFSET, sections[index][1]);
        store_little_endian(bytes, entry + layout::SectionEntry::BYTES, sections[index][2]);
        store_little_endian(bytes, entry + layout::SectionEntry::CHECKSUM,
                            xxhash64(bytes.subspan(static_cast<std::size_t>(sections[index][1]), static_cast<std::size_t>(sections[index][2]))));
    }
    put_text(0, "GFXANIMA");
    store_little_endian(bytes, layout::Header::VERSION_MAJOR, ANIMATION_ASSET_VERSION_MAJOR);
    store_little_endian(bytes, layout::Header::VERSION_MINOR, ANIMATION_ASSET_VERSION_MINOR);
    store_little_endian(bytes, layout::Header::ENDIANNESS, ANIMATION_ASSET_ENDIANNESS_TAG);
    store_little_endian(bytes, layout::Header::SECTION_COUNT, std::uint32_t{2});
    store_little_endian(bytes, layout::Header::TOTAL_SIZE, std::uint64_t{TINY_SIZE});
    store_little_endian(bytes, layout::Header::SECTION_TABLE_OFFSET, std::uint32_t{64});
    store_little_endian(bytes, layout::Header::CHECKSUM, xxhash64(bytes.subspan(layout::Header::SIZE)));
    return blob;
}

alignas(ANIMATION_ASSET_ALIGNMENT) constexpr std::array<std::byte, TINY_SIZE> TINY = make_tiny();

/// The hand-written blob with one byte changed, then (with @p refresh) its checksums recomputed.
constexpr auto
damaged_tiny(std::size_t offset,
             std::byte value) -> std::array<std::byte, TINY_SIZE>
{
    std::array<std::byte, TINY_SIZE> blob = make_tiny();
    blob[offset] = value;
    return blob;
}

// Parsed by the compiler, checksums included; a damage found by the structure checks alone.
static_assert(AnimationAssetView::parse(TINY).has_value());
static_assert(AnimationAssetView::parse(TINY)->skeleton_count() == 1);
static_assert(AnimationAssetView::parse(TINY)->skeleton_joint_count(0) == 2);
static_assert(AnimationAssetView::parse(TINY)->name_count() == 3);
static_assert(AnimationAssetView::parse(damaged_tiny(176 + 66, std::byte{1}), AssetVerification::STRUCTURE).error().problem
              == AssetProblem::MALFORMED_SECTION, "tip as its own parent");
static_assert(AnimationAssetView::parse(damaged_tiny(0, std::byte{'X'})).error().problem == AssetProblem::BAD_MAGIC);
static_assert(AnimationAssetView::parse(damaged_tiny(300, std::byte{0xFF})).error().problem == AssetProblem::CHECKSUM_MISMATCH);

// ================================================================================================= Tests

/// The writer's blob for @p skeletons.
auto
written(std::initializer_list<SkeletonView> skeletons) -> std::vector<std::byte>
{
    AnimationAssetWriter writer;
    for (const SkeletonView& skeleton : skeletons)
    {
        writer.add_skeleton(skeleton);
    }
    return writer.write();
}

TEST(AnimationFormatTest, TheWriterWritesTheLayoutTheFormatDocumentDescribes)
{
    const std::array joints{JointDescription{.name = "root"}, JointDescription{.name = "tip", .parent = 0, .rest = {.translation = {.y = 1.0F}}}};
    const Skeleton tiny{"tiny", joints};
    const std::vector<std::byte> blob = written({tiny});
    ASSERT_EQ(blob.size(), TINY.size());
    for (std::size_t index = 0; index < blob.size(); ++index)
    {
        ASSERT_EQ(blob[index], TINY[index]) << "byte " << index;
    }
}

TEST(AnimationFormatTest, WrittenSkeletonsReadBackInPlaceEqualToTheOriginals)
{
    // Two skeletons sharing joint names; read in place, then posed.
    const Skeleton humanoid = gfx::tests::humanoid();
    const std::vector<JointDescription> all = gfx::tests::humanoid_joints();
    std::vector<JointDescription> arm_joints(all.begin() + 6, all.begin() + 10);
    arm_joints[0].parent = NO_PARENT_JOINT;
    for (std::size_t joint = 1; joint < arm_joints.size(); ++joint)
    {
        arm_joints[joint].parent = static_cast<JointIndex>(joint - 1);
    }
    const Skeleton arm{"arm", arm_joints};
    AnimationAssetWriter writer;
    writer.set_source_hash(0x1234);
    writer.set_importer_version(7);
    EXPECT_EQ(writer.add_skeleton(humanoid), 0U);
    EXPECT_EQ(writer.add_skeleton(arm), 1U);
    const std::vector<std::byte> blob = writer.write();

    const std::expected<AnimationAssetView, AssetReadError> view = AnimationAssetView::parse(blob);
    ASSERT_TRUE(view.has_value()) << describe_asset_error(view.error());
    EXPECT_EQ(view->header().source_hash, 0x1234U);
    EXPECT_EQ(view->header().importer_version, 7U);
    EXPECT_EQ(view->skeleton_count(), 2U);
    EXPECT_EQ(view->name_count(), 25U) << "23 joint names, the arm's shared, and two skeleton names";
    EXPECT_EQ(view->find_skeleton("arm"), 1U);
    EXPECT_EQ(view->find_skeleton("tail"), std::nullopt);
    for (const auto& [index, original] : std::array{std::pair{0U, humanoid.view()}, std::pair{1U, arm.view()}})
    {
        const SkeletonView read = view->skeleton(index);
        EXPECT_EQ(read.name(), original.name());
        EXPECT_EQ(read.hash(), original.hash());
        EXPECT_EQ(view->skeleton_hash_of(index), original.hash());
        ASSERT_EQ(read.joint_count(), original.joint_count());
        EXPECT_TRUE(std::ranges::equal(read.parents(), original.parents()));
        EXPECT_TRUE(std::ranges::equal(read.rest_pose(), original.rest_pose()));
        for (std::uint32_t joint = 0; joint < read.joint_count(); ++joint)
        {
            EXPECT_EQ(read.joint_name(static_cast<JointIndex>(joint)), original.joint_name(static_cast<JointIndex>(joint)));
        }
        EXPECT_GE(reinterpret_cast<const std::byte*>(read.parents().data()), blob.data()) << "read in place";
        EXPECT_LT(reinterpret_cast<const std::byte*>(read.parents().data()), blob.data() + blob.size());
    }

    // The asset's skeleton poses like the original, and a copy outlives the blob.
    const SkeletonView read = view->skeleton(0);
    std::vector<AffineMatrix> from_asset(read.joint_count());
    std::vector<AffineMatrix> from_original(read.joint_count());
    local_to_model(read, read.rest_pose(), from_asset);
    local_to_model(humanoid, humanoid.view().rest_pose(), from_original);
    EXPECT_EQ(from_asset, from_original);
    const Skeleton kept{read};
    EXPECT_EQ(kept.view().hash(), humanoid.view().hash());
    EXPECT_EQ(kept.view().find_joint("ball_r"_joint), JointIndex{21});
}

TEST(AnimationFormatTest, AnEmptyWriterWritesAValidAssetWithoutSections)
{
    const std::vector<std::byte> blob = AnimationAssetWriter{}.write();
    const auto view = AnimationAssetView::parse(blob);
    ASSERT_TRUE(view.has_value());
    EXPECT_EQ(view->header().section_count, 0U);
    EXPECT_EQ(view->skeleton_count(), 0U);
    EXPECT_EQ(view->find_section(AnimationAssetSection::NAMES), std::nullopt);
}

/// A damage, where, and what the reader should say.
struct Damage
{
    std::string_view name;
    std::function<void(std::span<std::byte>)> apply;
    AssetProblem problem;
    bool refresh = true; ///< Recompute the checksums after the damage (content checks), or leave them stale.
    std::string_view detail{};
};

TEST(AnimationFormatTest, EveryKindOfDamageIsFoundAndNamed)
{
    const std::vector<std::byte> original = written({gfx::tests::humanoid()});
    const std::size_t names = 128;
    const auto section_of = [&](std::size_t index) {
        return static_cast<std::size_t>(load_little_endian<std::uint64_t>(original, layout::Header::SIZE + index * layout::SectionEntry::SIZE + layout::SectionEntry::OFFSET));
    };
    const std::size_t skeletons = section_of(1);
    const std::size_t record = skeletons + layout::Skeletons::RECORDS;
    const auto field = [&](std::size_t offset) { return skeletons + load_little_endian<std::uint32_t>(original, record + offset); };
    const auto u32 = [](std::size_t offset, std::uint32_t value) { return [=](std::span<std::byte> blob) { store_little_endian(blob, offset, value); }; };
    const auto u16 = [](std::size_t offset, std::uint16_t value) { return [=](std::span<std::byte> blob) { store_little_endian(blob, offset, value); }; };
    const auto f32 = [](std::size_t offset, float value) { return [=](std::span<std::byte> blob) { store_little_endian(blob, offset, value); }; };
    const auto u64 = [](std::size_t offset, std::uint64_t value) { return [=](std::span<std::byte> blob) { store_little_endian(blob, offset, value); }; };
    const std::size_t table = layout::Header::SIZE;
    const std::size_t rest = field(layout::SkeletonRecord::REST_POSE);

    const std::vector<Damage> damages{
        {"magic", u32(0, 0), AssetProblem::BAD_MAGIC},
        {"endianness", u32(layout::Header::ENDIANNESS, 0x04030201), AssetProblem::WRONG_ENDIANNESS},
        {"version", u16(layout::Header::VERSION_MAJOR, 2), AssetProblem::UNSUPPORTED_VERSION},
        {"total size", u64(layout::Header::TOTAL_SIZE, original.size() - 16), AssetProblem::SIZE_MISMATCH},
        {"header checksum", u32(names + 40, 0x41414141), AssetProblem::CHECKSUM_MISMATCH, false},
        {"section checksum", [&](std::span<std::byte> blob) {
             store_little_endian(blob, names + 40, std::uint32_t{0x41414141});
             store_little_endian(blob, layout::Header::CHECKSUM, xxhash64(blob.subspan(layout::Header::SIZE)));
         }, AssetProblem::SECTION_CHECKSUM_MISMATCH, false},
        {"section table offset", u32(layout::Header::SECTION_TABLE_OFFSET, 8), AssetProblem::SECTION_OUT_OF_BOUNDS},
        {"section beyond the blob", u64(table + layout::SectionEntry::BYTES, original.size()), AssetProblem::SECTION_OUT_OF_BOUNDS},
        {"misaligned section", u64(table + layout::SectionEntry::OFFSET, names + 4), AssetProblem::MISALIGNED_SECTION},
        {"section flags", u32(table + layout::SectionEntry::FLAGS, 1), AssetProblem::MALFORMED_SECTION, true, "section flags"},
        {"duplicate section", u32(table + layout::SectionEntry::SIZE + layout::SectionEntry::KIND, 0), AssetProblem::DUPLICATE_SECTION},
        {"names lost", u32(table + layout::SectionEntry::KIND, 99), AssetProblem::MISSING_SECTION},
        {"name past the characters", u32(names + layout::Names::ENTRIES + 4, 5000), AssetProblem::MALFORMED_SECTION, true, "a name extends"},
        {"no joint", u32(record + layout::SkeletonRecord::JOINT_COUNT, 0), AssetProblem::MALFORMED_SECTION, true, "1 to MAXIMUM_JOINTS"},
        {"skeleton name", u32(record + layout::SkeletonRecord::NAME, 999), AssetProblem::MALFORMED_SECTION, true, "skeleton's name"},
        {"skeleton flags", u32(record + layout::SkeletonRecord::FLAGS, 2), AssetProblem::MALFORMED_SECTION, true, "skeleton flags"},
        {"misaligned rest pose", u32(record + layout::SkeletonRecord::REST_POSE, static_cast<std::uint32_t>(rest - skeletons + 4)),
         AssetProblem::MALFORMED_SECTION, true, "misaligned or outside"},
        {"parent after its child", u16(field(layout::SkeletonRecord::PARENTS) + 2 * 5, 9), AssetProblem::MALFORMED_SECTION, true, "parent does not come"},
        {"name hash", u32(field(layout::SkeletonRecord::JOINT_NAMES) + 8 * 3, 12345), AssetProblem::MALFORMED_SECTION, true, "hash is not its name's"},
        {"another joint's name", u32(field(layout::SkeletonRecord::JOINT_NAMES) + 8 * 3 + 4, 3), AssetProblem::MALFORMED_SECTION, true,
         "hash is not its name's"},
        {"two joints, one name", [&](std::span<std::byte> blob) {
             // Joint 3 takes joint 2's name (index 3: the skeleton's own name comes first) and its hash.
             store_little_endian(blob, field(layout::SkeletonRecord::JOINT_NAMES) + 8 * 3, ("spine_02"_joint).value());
             store_little_endian(blob, field(layout::SkeletonRecord::JOINT_NAMES) + 8 * 3 + 4, std::uint32_t{3});
         }, AssetProblem::MALFORMED_SECTION, true, "same name hash"},
        {"hierarchy hash", u64(record + layout::SkeletonRecord::HASH, 1), AssetProblem::MALFORMED_SECTION, true, "skeleton_hash"},
        {"rotation not of unit length", f32(rest + (6 * SOA_JOINTS + 2) * 4, 2.0F), AssetProblem::MALFORMED_SECTION, true, "unit length"},
        {"translation not finite", f32(rest + 1 * 4, std::numeric_limits<float>::quiet_NaN()), AssetProblem::MALFORMED_SECTION, true, "not finite"},
        {"padding lane", f32(rest + 5 * layout::SOA_GROUP_SIZE + (0 * SOA_JOINTS + 3) * 4, 1.0F), AssetProblem::MALFORMED_SECTION, true,
         "padding lane"},
    };
    for (const Damage& damage : damages)
    {
        gfx::tests::PlacedBlob blob{original};
        damage.apply(blob.bytes());
        if (damage.refresh)
        {
            gfx::tests::refresh_checksums(blob.bytes());
        }
        const auto view = AnimationAssetView::parse(blob.bytes());
        ASSERT_FALSE(view.has_value()) << damage.name;
        EXPECT_EQ(view.error().problem, damage.problem) << damage.name << ": " << describe_asset_error(view.error());
        EXPECT_NE(describe_asset_error(view.error()).find(damage.detail), std::string::npos) << damage.name << ": " << describe_asset_error(view.error());
    }

    // Truncated, and misaligned in memory.
    const auto truncated = AnimationAssetView::parse(std::span{original}.first(40));
    EXPECT_EQ(truncated.error().problem, AssetProblem::TRUNCATED);
    gfx::tests::PlacedBlob misaligned{original, 4};
    EXPECT_EQ(AnimationAssetView::parse(misaligned.bytes()).error().problem, AssetProblem::MISALIGNED_BLOB);
    gfx::tests::PlacedBlob aligned{original};
    EXPECT_TRUE(AnimationAssetView::parse(aligned.bytes()).has_value());
}

TEST(AnimationFormatTest, ErrorsDescribeWhereAndWhat)
{
    const AssetReadError error{.problem = AssetProblem::MALFORMED_SECTION,
                               .section = AnimationAssetSection::SKELETONS,
                               .item = 1,
                               .joint = 5,
                               .offset = 400,
                               .expected = 5,
                               .actual = 9,
                               .detail = "a joint's parent does not come before it"};
    EXPECT_EQ(describe_asset_error(error),
              "MALFORMED_SECTION in section SKELETONS, record 1, joint 5 at byte 400: a joint's parent does not come before it (expected 5, found 9)");
    const AssetReadError version{.problem = AssetProblem::UNSUPPORTED_VERSION, .offset = 8, .expected = 1, .actual = 2};
    EXPECT_NE(describe_asset_error(version).find("import the sources again"), std::string::npos);
}

} // namespace
