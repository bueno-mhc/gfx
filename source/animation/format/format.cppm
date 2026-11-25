/// @file format.cppm
/// @brief The `.gfxanim` runtime format (docs/animation-format.md): a 64-byte header, a table of sections, and sections
///        aligned to ANIMATION_ASSET_ALIGNMENT whose arrays are laid out as the runtime uses them, so a loaded asset is
///        read in place. AnimationAssetView::parse() checks everything (bounds, alignment, references, values, checksums)
///        and is usable in constant expressions: an asset embedded in a program is verified by a static_assert. The
///        accessors that hand out typed spans (skeleton()) work at run time. AnimationAssetWriter writes the format (the
///        importers' compiler and the tests use it).
export module gfx.animation.format;

import std;
import gfx.core.binary;
import gfx.core.enums;
import gfx.core.math;
import gfx.core.types;
import gfx.animation.enums;
import gfx.animation.handles;
import gfx.animation.runtime;

export namespace gfx::animation
{

// =================================================================================================
// Byte layout of the format
// =================================================================================================

/// @brief Offsets and sizes of every record of the `.gfxanim` format: the writer and AnimationAssetView share them, so the
///        format is defined once.
namespace asset_layout
{

/// @brief The header: the first ANIMATION_ASSET_HEADER_SIZE bytes of a blob.
struct Header
{
    static constexpr std::size_t MAGIC = 0;                 ///< ANIMATION_ASSET_MAGIC (8 bytes).
    static constexpr std::size_t VERSION_MAJOR = 8;         ///< uint16.
    static constexpr std::size_t VERSION_MINOR = 10;        ///< uint16.
    static constexpr std::size_t ENDIANNESS = 12;           ///< uint32 ANIMATION_ASSET_ENDIANNESS_TAG.
    static constexpr std::size_t FLAGS = 16;                ///< uint32, none defined (0).
    static constexpr std::size_t SECTION_COUNT = 20;        ///< uint32.
    static constexpr std::size_t TOTAL_SIZE = 24;           ///< uint64: size of the blob (a multiple of the alignment).
    static constexpr std::size_t CHECKSUM = 32;             ///< uint64: xxHash64 of the bytes after the header.
    static constexpr std::size_t SOURCE_HASH = 40;          ///< uint64: the importer's hash of the sources and settings.
    static constexpr std::size_t IMPORTER_VERSION = 48;     ///< uint32: the importer's version (0: written by code).
    static constexpr std::size_t SECTION_TABLE_OFFSET = 52; ///< uint32: where the section table starts (aligned).
    static constexpr std::size_t SIZE = ANIMATION_ASSET_HEADER_SIZE; ///< 56 to 63 are reserved (0).
};

/// @brief An entry of the section table.
struct SectionEntry
{
    static constexpr std::size_t KIND = 0;     ///< uint32 AnimationAssetSection (unknown kinds are skipped).
    static constexpr std::size_t FLAGS = 4;    ///< uint32, none defined (0).
    static constexpr std::size_t OFFSET = 8;   ///< uint64: from the start of the blob, aligned.
    static constexpr std::size_t BYTES = 16;   ///< uint64: the section's size.
    static constexpr std::size_t CHECKSUM = 24; ///< uint64: xxHash64 of the section's bytes.
    static constexpr std::size_t SIZE = 32;
};

/// @brief The NAMES section: a count, the size of the characters, (offset, size) per name, then the UTF-8 characters.
struct Names
{
    static constexpr std::size_t COUNT = 0;           ///< uint32: names.
    static constexpr std::size_t CHARACTER_BYTES = 4; ///< uint32: bytes of the characters.
    static constexpr std::size_t ENTRIES = 8;         ///< COUNT entries of two uint32: offset and size in the characters.
    static constexpr std::size_t ENTRY_SIZE = 8;
};

/// @brief The SKELETONS section: a count, then a record per skeleton, then the records' arrays (each aligned).
struct Skeletons
{
    static constexpr std::size_t COUNT = 0;    ///< uint32: skeletons.
    static constexpr std::size_t RESERVED = 4; ///< uint32 (0).
    static constexpr std::size_t RECORDS = 8;  ///< COUNT SkeletonRecords.
};

/// @brief A skeleton's record; its offsets are from the start of the section.
struct SkeletonRecord
{
    static constexpr std::size_t JOINT_COUNT = 0; ///< uint32, 1 to MAXIMUM_JOINTS.
    static constexpr std::size_t NAME = 4;        ///< uint32: the skeleton's name (index in NAMES).
    static constexpr std::size_t PARENTS = 8;     ///< uint32: JOINT_COUNT uint16 (2-aligned).
    static constexpr std::size_t JOINT_NAMES = 12; ///< uint32: JOINT_COUNT JointNameEntries (4-aligned).
    static constexpr std::size_t REST_POSE = 16;  ///< uint32: soa_group_count(JOINT_COUNT) SoA groups (16-aligned).
    static constexpr std::size_t FLAGS = 20;      ///< uint32, none defined (0).
    static constexpr std::size_t HASH = 24;       ///< uint64: skeleton_hash() of the parents and joint names.
    static constexpr std::size_t SIZE = 48;       ///< 32 to 47 are reserved (0).
};

/// @brief A joint's name in a skeleton: the hash JointName uses, the name's index in NAMES.
struct JointNameEntry
{
    static constexpr std::size_t HASH = 0; ///< uint32.
    static constexpr std::size_t NAME = 4; ///< uint32.
    static constexpr std::size_t SIZE = 8;
};

/// @brief Bytes of a SoA group of the rest pose: ten lanes of SOA_JOINTS floats (SoaJointTransform's layout).
inline constexpr std::size_t SOA_GROUP_SIZE = 10 * SOA_JOINTS * sizeof(float);

/// @brief The CLIPS, SKINS and MESHES sections: a count, then a record per item, then the records' arrays (each aligned to
///        ANIMATION_ASSET_ALIGNMENT); the records' offsets are from the start of the section.
struct Records
{
    static constexpr std::size_t COUNT = 0;    ///< uint32: records.
    static constexpr std::size_t RESERVED = 4; ///< uint32 (0).
    static constexpr std::size_t RECORDS = 8;  ///< COUNT records.
};

/// @brief A clip's record (ClipView::Parts as stored).
struct ClipRecord
{
    static constexpr std::size_t NAME = 0;                    ///< uint32: the clip's name (index in NAMES).
    static constexpr std::size_t SKELETON = 4;                ///< uint32: the skeleton it animates (index in SKELETONS).
    static constexpr std::size_t DURATION = 8;                ///< float: seconds, positive.
    static constexpr std::size_t LOOP = 12;                   ///< uint8 LoopMode.
    static constexpr std::size_t ROOT_MOTION = 13;            ///< uint8 RootMotionMode.
    static constexpr std::size_t RESERVED_BYTES = 14;         ///< uint16 (0).
    static constexpr std::size_t FLAGS = 16;                  ///< uint32 ClipFlag.
    static constexpr std::size_t JOINT_COUNT = 20;            ///< uint32: the skeleton's joints.
    static constexpr std::size_t SKELETON_HASH = 24;          ///< uint64: the skeleton's skeleton_hash().
    static constexpr std::size_t MORPH_TARGET_COUNT = 32;     ///< uint32: weights its MORPH_WEIGHT tracks animate.
    static constexpr std::size_t ROOT_TRANSLATION_TRACK = 36; ///< uint32: its ROOT_TRANSLATION track, or NO_TRACK.
    static constexpr std::size_t ROOT_ROTATION_TRACK = 40;    ///< uint32: its ROOT_ROTATION track, or NO_TRACK.
    static constexpr std::size_t RESERVED = 44;               ///< uint32 (0).
    static constexpr std::size_t TRACKS = 48;                 ///< uint32 offset: TRACK_COUNT TrackEntries (4-aligned).
    static constexpr std::size_t TRACK_COUNT = 52;            ///< uint32.
    static constexpr std::size_t TIMES = 56;                  ///< uint32 offset: TIME_COUNT floats.
    static constexpr std::size_t TIME_COUNT = 60;             ///< uint32.
    static constexpr std::size_t VALUES = 64;                 ///< uint32 offset: VALUE_COUNT floats (EXACT keys).
    static constexpr std::size_t VALUE_COUNT = 68;            ///< uint32.
    static constexpr std::size_t WORDS = 72;                  ///< uint32 offset: WORD_COUNT uint16 (QUANTIZED keys).
    static constexpr std::size_t WORD_COUNT = 76;             ///< uint32.
    static constexpr std::size_t RANGES = 80;                 ///< uint32 offset: RANGE_COUNT ranges (six floats).
    static constexpr std::size_t RANGE_COUNT = 84;            ///< uint32.
    static constexpr std::size_t EVENTS = 88;                 ///< uint32 offset: EVENT_COUNT EventEntries.
    static constexpr std::size_t EVENT_COUNT = 92;            ///< uint32.
    static constexpr std::size_t CURVES = 96;                 ///< uint32 offset: CURVE_COUNT CurveEntries.
    static constexpr std::size_t CURVE_COUNT = 100;           ///< uint32.
    static constexpr std::size_t SIZE = 112;                  ///< 104 to 111 are reserved (0).
};

/// @brief A track (ClipTrack's layout).
struct TrackEntry
{
    static constexpr std::size_t TARGET_INDEX = 0;  ///< uint32: joint, morph target or curve (0 for root motion).
    static constexpr std::size_t TARGET = 4;        ///< uint8 TrackTarget.
    static constexpr std::size_t INTERPOLATION = 5; ///< uint8 Interpolation.
    static constexpr std::size_t ENCODING = 6;      ///< uint8 KeyEncoding.
    static constexpr std::size_t RESERVED = 7;      ///< uint8 (0).
    static constexpr std::size_t KEY_COUNT = 8;     ///< uint32, at least 1.
    static constexpr std::size_t FIRST_TIME = 12;   ///< uint32: index of its first time.
    static constexpr std::size_t FIRST_VALUE = 16;  ///< uint32: index of its first float or word.
    static constexpr std::size_t RANGE = 20;        ///< uint32: its range (QUANTIZED translations and scales).
    static constexpr std::size_t SIZE = 24;
};

/// @brief A quantized track's range (TrackRange's layout): minimum x, y, z, then extent x, y, z.
inline constexpr std::size_t TRACK_RANGE_SIZE = 24;

/// @brief An event (ClipEventRecord's layout).
struct EventEntry
{
    static constexpr std::size_t TIME = 0;    ///< float: seconds within the clip.
    static constexpr std::size_t HASH = 4;    ///< uint32: EventName's value of its name.
    static constexpr std::size_t NAME = 8;    ///< uint32: its name (index in NAMES).
    static constexpr std::size_t PAYLOAD = 12; ///< uint32: the application's value.
    static constexpr std::size_t SIZE = 16;
};

/// @brief A curve's name (CurveRecord's layout).
struct CurveEntry
{
    static constexpr std::size_t HASH = 0; ///< uint32: CurveName's value of its name.
    static constexpr std::size_t NAME = 4; ///< uint32: its name (index in NAMES).
    static constexpr std::size_t SIZE = 8;
};

/// @brief A skin's record (SkinView::Parts as stored).
struct SkinRecord
{
    static constexpr std::size_t NAME = 0;          ///< uint32: the skin's name (index in NAMES).
    static constexpr std::size_t SKELETON = 4;      ///< uint32: the skeleton it binds to (index in SKELETONS).
    static constexpr std::size_t SKELETON_HASH = 8; ///< uint64: that skeleton's skeleton_hash().
    static constexpr std::size_t JOINT_COUNT = 16;  ///< uint32: palette entries, 1 to MAXIMUM_JOINTS.
    static constexpr std::size_t JOINTS = 20;       ///< uint32 offset: JOINT_COUNT uint16 joints.
    static constexpr std::size_t INVERSE_BIND = 24; ///< uint32 offset: JOINT_COUNT matrices of twelve floats (rows).
    static constexpr std::size_t SIZE = 32;         ///< 28 to 31 are reserved (0).
};

/// @brief Bytes of an affine matrix: three rows of four floats (AffineMatrix's layout).
inline constexpr std::size_t AFFINE_MATRIX_SIZE = 48;

/// @brief A mesh's record (SkinnedMeshView::Parts as stored).
struct MeshRecord
{
    static constexpr std::size_t NAME = 0;                ///< uint32: the mesh's name (index in NAMES).
    static constexpr std::size_t SKIN = 4;                ///< uint32: its skin (index in SKINS), or NO_SKIN (static).
    static constexpr std::size_t VERTEX_COUNT = 8;        ///< uint32.
    static constexpr std::size_t INFLUENCES = 12;         ///< uint32: 0 (static), 4 or 8.
    static constexpr std::size_t PALETTE_SIZE = 16;       ///< uint32: entries of its skin it uses.
    static constexpr std::size_t MORPH_TARGET_COUNT = 20; ///< uint32.
    static constexpr std::size_t INDEX_COUNT = 24;        ///< uint32: three per triangle.
    static constexpr std::size_t MORPH_DELTA_COUNT = 28;  ///< uint32.
    static constexpr std::size_t FLAGS = 32;              ///< uint32: bit 0, the mesh has UVs.
    static constexpr std::size_t POSITIONS = 36;          ///< uint32 offset: VERTEX_COUNT × three floats.
    static constexpr std::size_t NORMALS = 40;            ///< uint32 offset: VERTEX_COUNT encode_direction() words.
    static constexpr std::size_t TANGENTS = 44;           ///< uint32 offset: VERTEX_COUNT encode_tangent() words.
    static constexpr std::size_t UVS = 48;                ///< uint32 offset: VERTEX_COUNT × two floats (with the flag).
    static constexpr std::size_t JOINTS = 52;             ///< uint32 offset: VERTEX_COUNT × INFLUENCES bytes.
    static constexpr std::size_t WEIGHTS = 56;            ///< uint32 offset: VERTEX_COUNT × INFLUENCES uint16 (sum 65535).
    static constexpr std::size_t INDICES = 60;            ///< uint32 offset: INDEX_COUNT uint32.
    static constexpr std::size_t MORPH_OFFSETS = 64;      ///< uint32 offset: VERTEX_COUNT + 1 uint32 (with morph targets).
    static constexpr std::size_t MORPH_DELTAS = 68;       ///< uint32 offset: MORPH_DELTA_COUNT MorphDeltas.
    static constexpr std::size_t SIZE = 80;               ///< 72 to 79 are reserved (0).
};

/// @brief The mesh flag "has UVs".
inline constexpr std::uint32_t MESH_HAS_UVS = 1U;

/// @brief Bytes of a morph delta (MorphDelta's layout): target, position, normal, tangent.
inline constexpr std::size_t MORPH_DELTA_SIZE = 40;

} // namespace asset_layout

// =================================================================================================
// Values read
// =================================================================================================

/// @brief The decoded header of a blob.
struct AssetHeader
{
    std::uint16_t version_major = 0;    ///< ANIMATION_ASSET_VERSION_MAJOR.
    std::uint16_t version_minor = 0;    ///< The writer's minor version.
    std::uint32_t flags = 0;            ///< None defined.
    std::uint32_t section_count = 0;    ///< Entries of the section table.
    std::uint64_t total_size = 0;       ///< Bytes of the blob.
    std::uint64_t checksum = 0;         ///< xxHash64 of the bytes after the header.
    std::uint64_t source_hash = 0;      ///< The importer's hash of the sources and settings.
    std::uint32_t importer_version = 0; ///< The importer's version (0: written by code).
};

/// @brief An entry of the section table.
struct AssetSection
{
    std::uint32_t kind_value = 0; ///< The stored kind (possibly one this reader does not know).
    std::uint32_t flags = 0;      ///< None defined.
    std::uint64_t offset = 0;     ///< From the start of the blob.
    std::uint64_t size = 0;       ///< Bytes.
    std::uint64_t checksum = 0;   ///< xxHash64 of its bytes.

    /// @brief The kind, or nullopt for a kind this reader does not know.
    [[nodiscard]] constexpr auto kind() const noexcept -> std::optional<AnimationAssetSection>
    {
        return kind_value < ENUMERATOR_COUNT<AnimationAssetSection> ? std::optional{static_cast<AnimationAssetSection>(kind_value)} : std::nullopt;
    }
};

/// @brief Why a blob is not a valid asset: the problem, where, and the values that disagree.
struct AssetReadError
{
    AssetProblem problem = AssetProblem::TRUNCATED;   ///< What is wrong.
    std::optional<AnimationAssetSection> section{};   ///< The section concerned, when one is.
    std::optional<std::uint32_t> item{};              ///< The record concerned (a skeleton's index), when one is.
    std::optional<std::uint32_t> joint{};             ///< The joint concerned, when one is.
    std::uint64_t offset = 0;                         ///< Byte of the blob concerned.
    std::uint64_t expected = 0;                       ///< What a valid blob has there.
    std::uint64_t actual = 0;                         ///< What this blob has.
    std::string_view detail{};                        ///< What the check was (static text).
};

/// @brief An explanation of @p error, for an exception message or a log record.
[[nodiscard]] auto describe_asset_error(const AssetReadError& error) -> std::string;

// =================================================================================================
// AnimationAssetView
// =================================================================================================

/// @brief A validated `.gfxanim` blob, read in place. The blob must outlive the view.
class AnimationAssetView
{
public:
    /// @brief An empty view (no blob).
    constexpr AnimationAssetView() noexcept = default;

    /// @brief Validates @p blob: header (magic, version, endianness, size, checksum, alignment in memory at run time),
    ///        section table (bounds, alignment, flags, checksums, duplicates), and every known section's content: names
    ///        in bounds; skeletons of 1 to MAXIMUM_JOINTS joints, parents before children, names present, hashed as
    ///        JointName hashes them and unique, rest transforms finite with unit rotations, padding lanes the identity,
    ///        the stored hash equal to skeleton_hash(). Sections of unknown kinds are skipped. Allocates nothing.
    [[nodiscard]] static constexpr auto parse(std::span<const std::byte> blob,
                                              AssetVerification verification = AssetVerification::CHECKSUMS) noexcept
        -> std::expected<AnimationAssetView, AssetReadError>;

    /// @brief Refused: the view would outlive the temporary vector it reads (keep the blob in a variable).
    static auto parse(std::vector<std::byte>&& blob,
                      AssetVerification verification = AssetVerification::CHECKSUMS) -> std::expected<AnimationAssetView, AssetReadError> = delete;

    /// @brief The whole blob.
    [[nodiscard]] constexpr auto blob() const noexcept -> std::span<const std::byte>
    {
        return m_blob;
    }

    /// @brief The decoded header.
    [[nodiscard]] constexpr auto header() const noexcept -> const AssetHeader&
    {
        return m_header;
    }

    /// @brief Entry @p index of the section table (below header().section_count).
    [[nodiscard]] constexpr auto section(std::size_t index) const noexcept -> AssetSection
    {
        return read_section(m_blob, index);
    }

    /// @brief The section of @p kind, or nullopt.
    [[nodiscard]] constexpr auto find_section(AnimationAssetSection kind) const noexcept -> std::optional<AssetSection>
    {
        for (std::size_t index = 0; index < m_header.section_count; ++index)
        {
            const AssetSection entry = section(index);
            if (entry.kind() == kind)
            {
                return entry;
            }
        }
        return std::nullopt;
    }

    /// @brief Names of the NAMES section.
    [[nodiscard]] constexpr auto name_count() const noexcept -> std::uint32_t
    {
        return m_name_count;
    }

    /// @brief Name @p index (below name_count()); run time only.
    [[nodiscard]] auto name(std::uint32_t index) const noexcept -> std::string_view;

    /// @brief Skeletons of the SKELETONS section.
    [[nodiscard]] constexpr auto skeleton_count() const noexcept -> std::uint32_t
    {
        return m_skeleton_count;
    }

    /// @brief Joints of skeleton @p index (below skeleton_count()).
    [[nodiscard]] constexpr auto skeleton_joint_count(std::uint32_t index) const noexcept -> std::uint32_t
    {
        return load_little_endian<std::uint32_t>(m_blob, skeleton_record(index) + asset_layout::SkeletonRecord::JOINT_COUNT);
    }

    /// @brief The stored skeleton_hash() of skeleton @p index (below skeleton_count()).
    [[nodiscard]] constexpr auto skeleton_hash_of(std::uint32_t index) const noexcept -> std::uint64_t
    {
        return load_little_endian<std::uint64_t>(m_blob, skeleton_record(index) + asset_layout::SkeletonRecord::HASH);
    }

    /// @brief Skeleton @p index (below skeleton_count()), read in place; run time only.
    [[nodiscard]] auto skeleton(std::uint32_t index) const noexcept -> SkeletonView;

    /// @brief The index of the skeleton named @p name, or nullopt; run time only.
    [[nodiscard]] auto find_skeleton(std::string_view name) const noexcept -> std::optional<std::uint32_t>;

    /// @brief Clips of the CLIPS section.
    [[nodiscard]] constexpr auto clip_count() const noexcept -> std::uint32_t
    {
        return m_clip_count;
    }

    /// @brief The skeleton clip @p index (below clip_count()) animates (index in SKELETONS).
    [[nodiscard]] constexpr auto clip_skeleton(std::uint32_t index) const noexcept -> std::uint32_t
    {
        return load_little_endian<std::uint32_t>(m_blob, record_at(m_clips, index, asset_layout::ClipRecord::SIZE) + asset_layout::ClipRecord::SKELETON);
    }

    /// @brief Clip @p index (below clip_count()), read in place; run time only.
    [[nodiscard]] auto clip(std::uint32_t index) const noexcept -> ClipView;

    /// @brief The index of the clip named @p name, or nullopt; run time only.
    [[nodiscard]] auto find_clip(std::string_view name) const noexcept -> std::optional<std::uint32_t>;

    /// @brief Skins of the SKINS section.
    [[nodiscard]] constexpr auto skin_count() const noexcept -> std::uint32_t
    {
        return m_skin_count;
    }

    /// @brief The skeleton skin @p index (below skin_count()) binds to (index in SKELETONS).
    [[nodiscard]] constexpr auto skin_skeleton(std::uint32_t index) const noexcept -> std::uint32_t
    {
        return load_little_endian<std::uint32_t>(m_blob, record_at(m_skins, index, asset_layout::SkinRecord::SIZE) + asset_layout::SkinRecord::SKELETON);
    }

    /// @brief Skin @p index (below skin_count()), read in place; run time only.
    [[nodiscard]] auto skin(std::uint32_t index) const noexcept -> SkinView;

    /// @brief Meshes of the MESHES section.
    [[nodiscard]] constexpr auto mesh_count() const noexcept -> std::uint32_t
    {
        return m_mesh_count;
    }

    /// @brief The skin mesh @p index (below mesh_count()) is bound with (index in SKINS), or NO_SKIN for a static mesh.
    [[nodiscard]] constexpr auto mesh_skin(std::uint32_t index) const noexcept -> std::uint32_t
    {
        return load_little_endian<std::uint32_t>(m_blob, record_at(m_meshes, index, asset_layout::MeshRecord::SIZE) + asset_layout::MeshRecord::SKIN);
    }

    /// @brief Mesh @p index (below mesh_count()), read in place; run time only.
    [[nodiscard]] auto mesh(std::uint32_t index) const noexcept -> SkinnedMeshView;

    /// @brief The index of the mesh named @p name, or nullopt; run time only.
    [[nodiscard]] auto find_mesh(std::string_view name) const noexcept -> std::optional<std::uint32_t>;

private:
    /// Where record @p index of the section at @p section is in the blob (records of @p size bytes).
    [[nodiscard]] static constexpr auto record_at(std::uint64_t section,
                                                  std::uint32_t index,
                                                  std::size_t size) noexcept -> std::size_t
    {
        return static_cast<std::size_t>(section + asset_layout::Records::RECORDS + std::uint64_t{index} * size);
    }

    /// The text of name @p index (below m_name_count) as offset and size in the blob.
    [[nodiscard]] constexpr auto name_bytes(std::uint32_t index) const noexcept -> std::pair<std::uint64_t, std::uint64_t>
    {
        const std::uint64_t entry = m_names + asset_layout::Names::ENTRIES + std::uint64_t{index} * asset_layout::Names::ENTRY_SIZE;
        return {m_name_characters + load_little_endian<std::uint32_t>(m_blob, static_cast<std::size_t>(entry)),
                load_little_endian<std::uint32_t>(m_blob, static_cast<std::size_t>(entry + 4))};
    }

    /// The names as a NameTable (run time).
    [[nodiscard]] auto name_table() const noexcept -> NameTable;

    /// Validates the CLIPS section at @p section of @p size bytes (NAMES and SKELETONS already validated).
    [[nodiscard]] constexpr auto check_clips(std::uint64_t section,
                                             std::uint64_t size) const noexcept -> std::expected<void, AssetReadError>;

    /// Validates the SKINS section (NAMES and SKELETONS already validated).
    [[nodiscard]] constexpr auto check_skins(std::uint64_t section,
                                             std::uint64_t size) const noexcept -> std::expected<void, AssetReadError>;

    /// Validates the MESHES section (NAMES and SKINS already validated).
    [[nodiscard]] constexpr auto check_meshes(std::uint64_t section,
                                              std::uint64_t size) const noexcept -> std::expected<void, AssetReadError>;

    /// Entry @p index of the section table of @p blob (in bounds).
    [[nodiscard]] static constexpr auto read_section(std::span<const std::byte> blob,
                                                     std::size_t index) noexcept -> AssetSection
    {
        using asset_layout::SectionEntry;
        const std::size_t entry = load_little_endian<std::uint32_t>(blob, asset_layout::Header::SECTION_TABLE_OFFSET) + index * SectionEntry::SIZE;
        return {.kind_value = load_little_endian<std::uint32_t>(blob, entry + SectionEntry::KIND),
                .flags = load_little_endian<std::uint32_t>(blob, entry + SectionEntry::FLAGS),
                .offset = load_little_endian<std::uint64_t>(blob, entry + SectionEntry::OFFSET),
                .size = load_little_endian<std::uint64_t>(blob, entry + SectionEntry::BYTES),
                .checksum = load_little_endian<std::uint64_t>(blob, entry + SectionEntry::CHECKSUM)};
    }

    /// Where skeleton @p index's record is in the blob.
    [[nodiscard]] constexpr auto skeleton_record(std::uint32_t index) const noexcept -> std::size_t
    {
        return static_cast<std::size_t>(m_skeletons + asset_layout::Skeletons::RECORDS + std::uint64_t{index} * asset_layout::SkeletonRecord::SIZE);
    }

    /// The FNV-1a hash core's identifiers give the @p size bytes at @p offset (name_hash() over a byte span).
    [[nodiscard]] static constexpr auto hash_name(std::span<const std::byte> blob,
                                                  std::size_t offset,
                                                  std::size_t size) noexcept -> std::uint32_t
    {
        std::uint32_t hash = NAME_HASH_OFFSET_BASIS;
        for (std::size_t index = 0; index < size; ++index)
        {
            hash ^= std::to_integer<std::uint8_t>(blob[offset + index]);
            hash *= NAME_HASH_PRIME;
        }
        return size == 0 ? 0U : hash == 0U ? 1U : hash;
    }

    /// Validates the SKELETONS section at @p section of @p size bytes (NAMES already validated).
    [[nodiscard]] constexpr auto check_skeletons(std::uint64_t section,
                                                 std::uint64_t size) const noexcept -> std::expected<void, AssetReadError>;

    std::span<const std::byte> m_blob{};
    AssetHeader m_header{};
    std::uint64_t m_names = 0;              ///< The NAMES section's offset (0: none).
    std::uint32_t m_name_count = 0;
    std::uint64_t m_name_characters = 0;    ///< Where the names' characters start in the blob.
    std::uint64_t m_skeletons = 0;          ///< The SKELETONS section's offset (0: none).
    std::uint32_t m_skeleton_count = 0;
    std::uint64_t m_clips = 0;              ///< The CLIPS section's offset (0: none).
    std::uint32_t m_clip_count = 0;
    std::uint64_t m_skins = 0;              ///< The SKINS section's offset (0: none).
    std::uint32_t m_skin_count = 0;
    std::uint64_t m_meshes = 0;             ///< The MESHES section's offset (0: none).
    std::uint32_t m_mesh_count = 0;
};

// =================================================================================================
// AnimationAssetView: definitions
// =================================================================================================

constexpr auto
AnimationAssetView::parse(std::span<const std::byte> blob,
                          AssetVerification verification) noexcept -> std::expected<AnimationAssetView, AssetReadError>
{
    using asset_layout::Header;
    using Error = std::unexpected<AssetReadError>;
    AnimationAssetView view;
    view.m_blob = blob;

    // Header: magic, endianness, version, size, alignment, checksum.
    if (blob.size() < Header::SIZE)
    {
        return Error{{.problem = AssetProblem::TRUNCATED, .expected = Header::SIZE, .actual = blob.size()}};
    }
    for (std::size_t index = 0; index < ANIMATION_ASSET_MAGIC.size(); ++index)
    {
        if (std::to_integer<std::uint8_t>(blob[index]) != static_cast<std::uint8_t>(ANIMATION_ASSET_MAGIC[index]))
        {
            return Error{{.problem = AssetProblem::BAD_MAGIC, .offset = index}};
        }
    }
    const auto endianness = load_little_endian<std::uint32_t>(blob, Header::ENDIANNESS);
    if (endianness != ANIMATION_ASSET_ENDIANNESS_TAG)
    {
        return Error{{.problem = AssetProblem::WRONG_ENDIANNESS, .offset = Header::ENDIANNESS, .expected = ANIMATION_ASSET_ENDIANNESS_TAG,
                      .actual = endianness}};
    }
    AssetHeader& header = view.m_header;
    header = {.version_major = load_little_endian<std::uint16_t>(blob, Header::VERSION_MAJOR),
              .version_minor = load_little_endian<std::uint16_t>(blob, Header::VERSION_MINOR),
              .flags = load_little_endian<std::uint32_t>(blob, Header::FLAGS),
              .section_count = load_little_endian<std::uint32_t>(blob, Header::SECTION_COUNT),
              .total_size = load_little_endian<std::uint64_t>(blob, Header::TOTAL_SIZE),
              .checksum = load_little_endian<std::uint64_t>(blob, Header::CHECKSUM),
              .source_hash = load_little_endian<std::uint64_t>(blob, Header::SOURCE_HASH),
              .importer_version = load_little_endian<std::uint32_t>(blob, Header::IMPORTER_VERSION)};
    if (header.version_major != ANIMATION_ASSET_VERSION_MAJOR)
    {
        return Error{{.problem = AssetProblem::UNSUPPORTED_VERSION, .offset = Header::VERSION_MAJOR, .expected = ANIMATION_ASSET_VERSION_MAJOR,
                      .actual = header.version_major}};
    }
    if (header.total_size > blob.size())
    {
        return Error{{.problem = AssetProblem::TRUNCATED, .offset = Header::TOTAL_SIZE, .expected = header.total_size, .actual = blob.size()}};
    }
    if (header.total_size != blob.size() || header.total_size % ANIMATION_ASSET_ALIGNMENT != 0)
    {
        return Error{{.problem = AssetProblem::SIZE_MISMATCH, .offset = Header::TOTAL_SIZE, .expected = blob.size(), .actual = header.total_size}};
    }
    if !consteval
    {
        // Arrays are read in place: the blob itself must be aligned in memory.
        const auto address = reinterpret_cast<std::uintptr_t>(blob.data());
        if (address % ANIMATION_ASSET_ALIGNMENT != 0)
        {
            return Error{{.problem = AssetProblem::MISALIGNED_BLOB, .expected = ANIMATION_ASSET_ALIGNMENT, .actual = address % ANIMATION_ASSET_ALIGNMENT}};
        }
    }
    if (verification == AssetVerification::CHECKSUMS)
    {
        const std::uint64_t checksum = xxhash64(blob.subspan(Header::SIZE));
        if (checksum != header.checksum)
        {
            return Error{{.problem = AssetProblem::CHECKSUM_MISMATCH, .offset = Header::CHECKSUM, .expected = checksum, .actual = header.checksum}};
        }
    }

    // Section table: bounds of the table and of every section, alignment, flags, checksums, duplicates.
    const std::uint64_t table = load_little_endian<std::uint32_t>(blob, Header::SECTION_TABLE_OFFSET);
    const std::uint64_t table_end = table + std::uint64_t{header.section_count} * asset_layout::SectionEntry::SIZE;
    if (table < Header::SIZE || table % ANIMATION_ASSET_ALIGNMENT != 0 || table_end > blob.size())
    {
        return Error{{.problem = AssetProblem::SECTION_OUT_OF_BOUNDS, .offset = Header::SECTION_TABLE_OFFSET, .expected = blob.size(), .actual = table_end}};
    }
    std::array<std::optional<AssetSection>, ENUMERATOR_COUNT<AnimationAssetSection>> known{};
    for (std::size_t index = 0; index < header.section_count; ++index)
    {
        const AssetSection entry = read_section(blob, index);
        const std::uint64_t at = table + index * asset_layout::SectionEntry::SIZE;
        const std::optional<AnimationAssetSection> kind = entry.kind();
        if (entry.offset % ANIMATION_ASSET_ALIGNMENT != 0)
        {
            return Error{{.problem = AssetProblem::MISALIGNED_SECTION, .section = kind, .offset = at, .actual = entry.offset}};
        }
        if (entry.offset < table_end || entry.size > blob.size() || entry.offset > blob.size() - entry.size)
        {
            return Error{{.problem = AssetProblem::SECTION_OUT_OF_BOUNDS, .section = kind, .offset = at, .expected = blob.size(),
                          .actual = entry.offset + entry.size}};
        }
        if (entry.flags != 0)
        {
            return Error{{.problem = AssetProblem::MALFORMED_SECTION, .section = kind, .offset = at + asset_layout::SectionEntry::FLAGS,
                          .actual = entry.flags, .detail = "section flags (none are defined)"}};
        }
        if (verification == AssetVerification::CHECKSUMS)
        {
            const std::uint64_t checksum = xxhash64(blob.subspan(static_cast<std::size_t>(entry.offset), static_cast<std::size_t>(entry.size)));
            if (checksum != entry.checksum)
            {
                return Error{{.problem = AssetProblem::SECTION_CHECKSUM_MISMATCH, .section = kind, .offset = at, .expected = checksum,
                              .actual = entry.checksum}};
            }
        }
        if (!kind.has_value())
        {
            continue;
        }
        std::optional<AssetSection>& slot = known[std::to_underlying(*kind)];
        if (slot.has_value())
        {
            return Error{{.problem = AssetProblem::DUPLICATE_SECTION, .section = kind, .offset = at}};
        }
        slot = entry;
    }

    // NAMES: a count, the characters' size, entries within the characters.
    if (const std::optional<AssetSection>& names = known[std::to_underlying(AnimationAssetSection::NAMES)])
    {
        using asset_layout::Names;
        const auto malformed = [&](std::uint64_t offset, std::uint64_t expected, std::uint64_t actual, std::string_view detail) constexpr
        {
            return Error{{.problem = AssetProblem::MALFORMED_SECTION, .section = AnimationAssetSection::NAMES, .offset = offset, .expected = expected,
                          .actual = actual, .detail = detail}};
        };
        if (names->size < Names::ENTRIES)
        {
            return malformed(names->offset, Names::ENTRIES, names->size, "the section is shorter than its count and size");
        }
        const std::uint32_t count = load_little_endian<std::uint32_t>(blob, static_cast<std::size_t>(names->offset + Names::COUNT));
        const std::uint32_t characters = load_little_endian<std::uint32_t>(blob, static_cast<std::size_t>(names->offset + Names::CHARACTER_BYTES));
        const std::uint64_t needed = Names::ENTRIES + std::uint64_t{count} * Names::ENTRY_SIZE + characters;
        if (needed > names->size)
        {
            return malformed(names->offset, needed, names->size, "the entries and characters do not fit the section");
        }
        view.m_names = names->offset;
        view.m_name_count = count;
        view.m_name_characters = names->offset + Names::ENTRIES + std::uint64_t{count} * Names::ENTRY_SIZE;
        for (std::uint32_t index = 0; index < count; ++index)
        {
            const std::uint64_t entry = names->offset + Names::ENTRIES + std::uint64_t{index} * Names::ENTRY_SIZE;
            const std::uint64_t offset = load_little_endian<std::uint32_t>(blob, static_cast<std::size_t>(entry));
            const std::uint64_t size = load_little_endian<std::uint32_t>(blob, static_cast<std::size_t>(entry + 4));
            if (offset + size > characters)
            {
                return malformed(entry, characters, offset + size, "a name extends past the characters");
            }
        }
    }

    // SKELETONS: their records and arrays.
    if (const std::optional<AssetSection>& skeletons = known[std::to_underlying(AnimationAssetSection::SKELETONS)])
    {
        if (view.m_names == 0)
        {
            return Error{{.problem = AssetProblem::MISSING_SECTION, .section = AnimationAssetSection::NAMES, .offset = skeletons->offset,
                          .detail = "skeletons name their joints in the NAMES section"}};
        }
        const std::expected<void, AssetReadError> checked = view.check_skeletons(skeletons->offset, skeletons->size);
        if (!checked)
        {
            return Error{checked.error()};
        }
        view.m_skeletons = skeletons->offset;
        view.m_skeleton_count = load_little_endian<std::uint32_t>(blob, static_cast<std::size_t>(skeletons->offset + asset_layout::Skeletons::COUNT));
    }

    // CLIPS, SKINS, MESHES: each needs the sections it refers to, then its records and arrays.
    const auto needs = [&](AnimationAssetSection kind, std::uint64_t offset, std::string_view detail) constexpr -> std::optional<AssetReadError>
    {
        const bool present = kind == AnimationAssetSection::NAMES ? view.m_names != 0 : kind == AnimationAssetSection::SKELETONS ? view.m_skeletons != 0
                                                                                                                                    : view.m_skins != 0;
        if (present)
        {
            return std::nullopt;
        }
        return AssetReadError{.problem = AssetProblem::MISSING_SECTION, .section = kind, .offset = offset, .detail = detail};
    };
    if (const std::optional<AssetSection>& clips = known[std::to_underlying(AnimationAssetSection::CLIPS)])
    {
        for (const std::optional<AssetReadError>& missing : {needs(AnimationAssetSection::NAMES, clips->offset, "clips name themselves in NAMES"),
                                                            needs(AnimationAssetSection::SKELETONS, clips->offset, "clips animate skeletons of SKELETONS")})
        {
            if (missing)
            {
                return Error{*missing};
            }
        }
        if (const std::expected<void, AssetReadError> checked = view.check_clips(clips->offset, clips->size); !checked)
        {
            return Error{checked.error()};
        }
        view.m_clips = clips->offset;
        view.m_clip_count = load_little_endian<std::uint32_t>(blob, static_cast<std::size_t>(clips->offset + asset_layout::Records::COUNT));
    }
    if (const std::optional<AssetSection>& skins = known[std::to_underlying(AnimationAssetSection::SKINS)])
    {
        for (const std::optional<AssetReadError>& missing : {needs(AnimationAssetSection::NAMES, skins->offset, "skins name themselves in NAMES"),
                                                            needs(AnimationAssetSection::SKELETONS, skins->offset, "skins bind to skeletons of SKELETONS")})
        {
            if (missing)
            {
                return Error{*missing};
            }
        }
        if (const std::expected<void, AssetReadError> checked = view.check_skins(skins->offset, skins->size); !checked)
        {
            return Error{checked.error()};
        }
        view.m_skins = skins->offset;
        view.m_skin_count = load_little_endian<std::uint32_t>(blob, static_cast<std::size_t>(skins->offset + asset_layout::Records::COUNT));
    }
    if (const std::optional<AssetSection>& meshes = known[std::to_underlying(AnimationAssetSection::MESHES)])
    {
        if (const std::optional<AssetReadError> missing = needs(AnimationAssetSection::NAMES, meshes->offset, "meshes name themselves in NAMES"))
        {
            return Error{*missing};
        }
        if (const std::expected<void, AssetReadError> checked = view.check_meshes(meshes->offset, meshes->size); !checked)
        {
            return Error{checked.error()};
        }
        view.m_meshes = meshes->offset;
        view.m_mesh_count = load_little_endian<std::uint32_t>(blob, static_cast<std::size_t>(meshes->offset + asset_layout::Records::COUNT));
    }
    return view;
}

constexpr auto
AnimationAssetView::check_skeletons(std::uint64_t section,
                                    std::uint64_t size) const noexcept -> std::expected<void, AssetReadError>
{
    using asset_layout::SkeletonRecord;
    using asset_layout::Skeletons;
    using Error = std::unexpected<AssetReadError>;
    const std::span<const std::byte> blob = m_blob;
    const auto at = [&](std::uint64_t offset) constexpr { return static_cast<std::size_t>(offset); };
    const auto malformed = [](std::uint64_t offset, std::optional<std::uint32_t> item, std::optional<std::uint32_t> joint, std::uint64_t expected,
                              std::uint64_t actual, std::string_view detail) constexpr
    {
        return Error{{.problem = AssetProblem::MALFORMED_SECTION, .section = AnimationAssetSection::SKELETONS, .item = item, .joint = joint,
                      .offset = offset, .expected = expected, .actual = actual, .detail = detail}};
    };

    // The count and the records fit; the reserved word is 0.
    if (size < Skeletons::RECORDS)
    {
        return malformed(section, std::nullopt, std::nullopt, Skeletons::RECORDS, size, "the section is shorter than its count");
    }
    const std::uint32_t count = load_little_endian<std::uint32_t>(blob, at(section + Skeletons::COUNT));
    const std::uint64_t records_end = Skeletons::RECORDS + std::uint64_t{count} * SkeletonRecord::SIZE;
    if (records_end > size)
    {
        return malformed(section, std::nullopt, std::nullopt, records_end, size, "the skeleton records do not fit the section");
    }
    if (load_little_endian<std::uint32_t>(blob, at(section + Skeletons::RESERVED)) != 0)
    {
        return malformed(section + Skeletons::RESERVED, std::nullopt, std::nullopt, 0, load_little_endian<std::uint32_t>(blob, at(section + Skeletons::RESERVED)),
                         "the reserved word is not 0");
    }

    // An array of @p bytes at @p offset (from the section) with @p alignment, after the records, within the section.
    const auto array_fits = [&](std::uint64_t offset, std::uint64_t bytes, std::uint64_t alignment) constexpr
    {
        return offset % alignment == 0 && offset >= records_end && bytes <= size && offset <= size - bytes;
    };
    for (std::uint32_t item = 0; item < count; ++item)
    {
        const std::uint64_t record = section + Skeletons::RECORDS + std::uint64_t{item} * SkeletonRecord::SIZE;
        const std::uint32_t joints = load_little_endian<std::uint32_t>(blob, at(record + SkeletonRecord::JOINT_COUNT));
        const std::uint32_t name = load_little_endian<std::uint32_t>(blob, at(record + SkeletonRecord::NAME));
        const std::uint64_t parents = load_little_endian<std::uint32_t>(blob, at(record + SkeletonRecord::PARENTS));
        const std::uint64_t joint_names = load_little_endian<std::uint32_t>(blob, at(record + SkeletonRecord::JOINT_NAMES));
        const std::uint64_t rest_pose = load_little_endian<std::uint32_t>(blob, at(record + SkeletonRecord::REST_POSE));
        const std::uint32_t flags = load_little_endian<std::uint32_t>(blob, at(record + SkeletonRecord::FLAGS));
        const std::uint32_t groups = soa_group_count(joints);

        // The record's fields.
        if (joints == 0 || joints > MAXIMUM_JOINTS)
        {
            return malformed(record + SkeletonRecord::JOINT_COUNT, item, std::nullopt, MAXIMUM_JOINTS, joints, "a skeleton has 1 to MAXIMUM_JOINTS joints");
        }
        if (name >= m_name_count)
        {
            return malformed(record + SkeletonRecord::NAME, item, std::nullopt, m_name_count, name, "the skeleton's name is not in NAMES");
        }
        if (flags != 0)
        {
            return malformed(record + SkeletonRecord::FLAGS, item, std::nullopt, 0, flags, "skeleton flags (none are defined)");
        }
        if (!array_fits(parents, std::uint64_t{joints} * 2, 2) || !array_fits(joint_names, std::uint64_t{joints} * asset_layout::JointNameEntry::SIZE, 4)
            || !array_fits(rest_pose, std::uint64_t{groups} * asset_layout::SOA_GROUP_SIZE, ANIMATION_ASSET_ALIGNMENT))
        {
            return malformed(record, item, std::nullopt, size, 0, "an array of the skeleton is misaligned or outside the section");
        }

        // Parents before children; names present, hashed as JointName hashes them, unique; the hierarchy's hash.
        std::array<JointIndex, MAXIMUM_JOINTS> parent_values{};
        std::array<JointNameRecord, MAXIMUM_JOINTS> name_values{};
        for (std::uint32_t joint = 0; joint < joints; ++joint)
        {
            const std::uint64_t parent_at = section + parents + std::uint64_t{joint} * 2;
            const JointIndex parent = load_little_endian<std::uint16_t>(blob, at(parent_at));
            if (parent != NO_PARENT_JOINT && parent >= joint)
            {
                return malformed(parent_at, item, joint, joint, parent, "a joint's parent does not come before it");
            }
            const std::uint64_t entry = section + joint_names + std::uint64_t{joint} * asset_layout::JointNameEntry::SIZE;
            const std::uint32_t hash = load_little_endian<std::uint32_t>(blob, at(entry + asset_layout::JointNameEntry::HASH));
            const std::uint32_t text = load_little_endian<std::uint32_t>(blob, at(entry + asset_layout::JointNameEntry::NAME));
            if (text >= m_name_count)
            {
                return malformed(entry, item, joint, m_name_count, text, "a joint's name is not in NAMES");
            }
            const std::uint64_t name_entry = m_names + asset_layout::Names::ENTRIES + std::uint64_t{text} * asset_layout::Names::ENTRY_SIZE;
            const std::uint64_t text_offset = load_little_endian<std::uint32_t>(blob, at(name_entry));
            const std::uint64_t text_size = load_little_endian<std::uint32_t>(blob, at(name_entry + 4));
            const std::uint32_t computed = hash_name(blob, at(m_name_characters + text_offset), at(text_size));
            if (text_size == 0 || computed != hash)
            {
                return malformed(entry, item, joint, computed, hash, "a joint's name is empty or its hash is not its name's");
            }
            for (std::uint32_t other = 0; other < joint; ++other)
            {
                if (name_values[other].hash == hash)
                {
                    return malformed(entry, item, joint, other, hash, "two joints have the same name hash");
                }
            }
            parent_values[joint] = parent;
            name_values[joint] = {.hash = hash, .name = text};
        }
        const std::uint64_t computed_hash = skeleton_hash(std::span{parent_values}.first(joints), std::span{name_values}.first(joints));
        const std::uint64_t stored_hash = load_little_endian<std::uint64_t>(blob, at(record + SkeletonRecord::HASH));
        if (computed_hash != stored_hash)
        {
            return malformed(record + SkeletonRecord::HASH, item, std::nullopt, computed_hash, stored_hash, "the skeleton's hash is not skeleton_hash()");
        }

        // Rest transforms finite with unit rotations; the padding lanes of the last group the identity.
        for (std::uint32_t lane = 0; lane < groups * SOA_JOINTS; ++lane)
        {
            const std::uint64_t group = section + rest_pose + std::uint64_t{lane / SOA_JOINTS} * asset_layout::SOA_GROUP_SIZE;
            const auto component = [&](std::uint32_t row) constexpr
            {
                return load_little_endian<float>(blob, at(group + (std::uint64_t{row} * SOA_JOINTS + lane % SOA_JOINTS) * sizeof(float)));
            };
            const JointTransform transform{.translation = {.x = component(0), .y = component(1), .z = component(2)},
                                           .rotation = {.x = component(3), .y = component(4), .z = component(5), .w = component(6)},
                                           .scale = {.x = component(7), .y = component(8), .z = component(9)}};
            if (lane < joints ? !is_valid_joint_transform(transform) : transform != JointTransform{})
            {
                return malformed(group, item, lane, 0, 0,
                                 lane < joints ? "a rest transform is not finite or its rotation is not of unit length"
                                               : "a padding lane of the rest pose is not the identity");
            }
        }
    }
    return {};
}

constexpr auto
AnimationAssetView::check_clips(std::uint64_t section,
                                std::uint64_t size) const noexcept -> std::expected<void, AssetReadError>
{
    using asset_layout::ClipRecord;
    using asset_layout::Records;
    using asset_layout::TrackEntry;
    using Error = std::unexpected<AssetReadError>;
    const std::span<const std::byte> blob = m_blob;
    const auto at = [](std::uint64_t offset) constexpr { return static_cast<std::size_t>(offset); };
    const auto malformed = [](std::uint64_t offset, std::optional<std::uint32_t> item, std::uint64_t expected, std::uint64_t actual,
                              std::string_view detail) constexpr
    {
        return Error{{.problem = AssetProblem::MALFORMED_SECTION, .section = AnimationAssetSection::CLIPS, .item = item, .offset = offset,
                      .expected = expected, .actual = actual, .detail = detail}};
    };

    // The count and the records fit; the reserved word is 0.
    if (size < Records::RECORDS)
    {
        return malformed(section, std::nullopt, Records::RECORDS, size, "the section is shorter than its count");
    }
    const std::uint32_t count = load_little_endian<std::uint32_t>(blob, at(section + Records::COUNT));
    const std::uint64_t records_end = Records::RECORDS + std::uint64_t{count} * ClipRecord::SIZE;
    if (records_end > size || load_little_endian<std::uint32_t>(blob, at(section + Records::RESERVED)) != 0)
    {
        return malformed(section, std::nullopt, records_end, size, "the clip records do not fit the section or the reserved word is not 0");
    }
    const auto array_fits = [&](std::uint64_t offset, std::uint64_t bytes, std::uint64_t alignment) constexpr
    {
        return offset % alignment == 0 && offset >= records_end && bytes <= size && offset <= size - bytes;
    };
    const auto name_hash_of = [&](std::uint32_t name) constexpr
    {
        const auto [offset, bytes] = name_bytes(name);
        return hash_name(blob, at(offset), at(bytes));
    };

    for (std::uint32_t item = 0; item < count; ++item)
    {
        const std::uint64_t record = section + Records::RECORDS + std::uint64_t{item} * ClipRecord::SIZE;
        const auto word = [&](std::size_t field) constexpr { return load_little_endian<std::uint32_t>(blob, at(record + field)); };
        const std::uint32_t name = word(ClipRecord::NAME);
        const std::uint32_t skeleton = word(ClipRecord::SKELETON);
        const float duration = load_little_endian<float>(blob, at(record + ClipRecord::DURATION));
        const std::uint8_t loop = load_little_endian<std::uint8_t>(blob, at(record + ClipRecord::LOOP));
        const std::uint8_t root_motion = load_little_endian<std::uint8_t>(blob, at(record + ClipRecord::ROOT_MOTION));
        const std::uint32_t joint_count = word(ClipRecord::JOINT_COUNT);
        const std::uint32_t morph_targets = word(ClipRecord::MORPH_TARGET_COUNT);
        const std::uint32_t track_count = word(ClipRecord::TRACK_COUNT);
        const std::uint32_t time_count = word(ClipRecord::TIME_COUNT);
        const std::uint32_t value_count = word(ClipRecord::VALUE_COUNT);
        const std::uint32_t word_count = word(ClipRecord::WORD_COUNT);
        const std::uint32_t range_count = word(ClipRecord::RANGE_COUNT);
        const std::uint32_t event_count = word(ClipRecord::EVENT_COUNT);
        const std::uint32_t curve_count = word(ClipRecord::CURVE_COUNT);
        const std::uint64_t tracks = section + word(ClipRecord::TRACKS);
        const std::uint64_t times = section + word(ClipRecord::TIMES);
        const std::uint64_t values = section + word(ClipRecord::VALUES);
        const std::uint64_t words = section + word(ClipRecord::WORDS);
        const std::uint64_t ranges = section + word(ClipRecord::RANGES);
        const std::uint64_t events = section + word(ClipRecord::EVENTS);
        const std::uint64_t curves = section + word(ClipRecord::CURVES);

        // The record's scalars and the skeleton it animates.
        if (name >= m_name_count || skeleton >= m_skeleton_count)
        {
            return malformed(record, item, m_name_count, name, "the clip's name or skeleton is not in the asset");
        }
        const std::size_t skeleton_record = record_at(m_skeletons, skeleton, asset_layout::SkeletonRecord::SIZE);
        if (load_little_endian<std::uint64_t>(blob, at(record + ClipRecord::SKELETON_HASH))
                != load_little_endian<std::uint64_t>(blob, skeleton_record + asset_layout::SkeletonRecord::HASH)
            || joint_count != load_little_endian<std::uint32_t>(blob, skeleton_record + asset_layout::SkeletonRecord::JOINT_COUNT))
        {
            return malformed(record + ClipRecord::SKELETON_HASH, item, 0, 0, "the clip's skeleton hash or joint count is not its skeleton's");
        }
        if (!is_finite(duration) || duration <= 0.0F || loop >= ENUMERATOR_COUNT<LoopMode> || root_motion >= ENUMERATOR_COUNT<RootMotionMode>
            || (word(ClipRecord::FLAGS) & ~std::to_underlying(ClipFlag::ADDITIVE)) != 0 || word(ClipRecord::RESERVED) != 0
            || load_little_endian<std::uint16_t>(blob, at(record + ClipRecord::RESERVED_BYTES)) != 0)
        {
            return malformed(record, item, 0, 0, "the clip's duration, loop mode, root motion, flags or reserved fields are invalid");
        }
        for (std::size_t reserved = 104; reserved < ClipRecord::SIZE; reserved += 4)
        {
            if (word(reserved) != 0)
            {
                return malformed(record + reserved, item, 0, word(reserved), "a reserved word of the clip is not 0");
            }
        }
        if (!array_fits(word(ClipRecord::TRACKS), std::uint64_t{track_count} * TrackEntry::SIZE, 4) || !array_fits(word(ClipRecord::TIMES), std::uint64_t{time_count} * 4, 4)
            || !array_fits(word(ClipRecord::VALUES), std::uint64_t{value_count} * 4, 4) || !array_fits(word(ClipRecord::WORDS), std::uint64_t{word_count} * 2, 2)
            || !array_fits(word(ClipRecord::RANGES), std::uint64_t{range_count} * asset_layout::TRACK_RANGE_SIZE, 4)
            || !array_fits(word(ClipRecord::EVENTS), std::uint64_t{event_count} * asset_layout::EventEntry::SIZE, 4)
            || !array_fits(word(ClipRecord::CURVES), std::uint64_t{curve_count} * asset_layout::CurveEntry::SIZE, 4) || track_count == 0)
        {
            return malformed(record, item, size, 0, "an array of the clip is misaligned, outside the section, or it has no track");
        }

        // Floats finite: values and ranges (extents not negative).
        for (std::uint32_t index = 0; index < value_count; ++index)
        {
            if (!is_finite(load_little_endian<float>(blob, at(values + std::uint64_t{index} * 4))))
            {
                return malformed(values + std::uint64_t{index} * 4, item, 0, 0, "a key value is not finite");
            }
        }
        for (std::uint32_t index = 0; index < range_count * 6; ++index)
        {
            const float value = load_little_endian<float>(blob, at(ranges + std::uint64_t{index} * 4));
            if (!is_finite(value) || (index % 6 >= 3 && value < 0.0F))
            {
                return malformed(ranges + std::uint64_t{index} * 4, item, 0, 0, "a range is not finite or its extent is negative");
            }
        }

        // Tracks: kinds, targets, ordering, keys within the arrays, times increasing within the duration.
        std::tuple<int, std::uint32_t, int> previous{-1, 0, 0};
        std::uint32_t root_tracks[2] = {NO_TRACK, NO_TRACK};
        for (std::uint32_t index = 0; index < track_count; ++index)
        {
            const std::uint64_t entry = tracks + std::uint64_t{index} * TrackEntry::SIZE;
            const auto field = [&](std::size_t offset) constexpr { return load_little_endian<std::uint32_t>(blob, at(entry + offset)); };
            const auto byte = [&](std::size_t offset) constexpr { return load_little_endian<std::uint8_t>(blob, at(entry + offset)); };
            const std::uint32_t target_index = field(TrackEntry::TARGET_INDEX);
            const std::uint8_t target_value = byte(TrackEntry::TARGET);
            const std::uint8_t interpolation_value = byte(TrackEntry::INTERPOLATION);
            const std::uint8_t encoding_value = byte(TrackEntry::ENCODING);
            const std::uint32_t keys = field(TrackEntry::KEY_COUNT);
            const std::uint32_t first_time = field(TrackEntry::FIRST_TIME);
            const std::uint32_t first_value = field(TrackEntry::FIRST_VALUE);
            if (target_value >= ENUMERATOR_COUNT<TrackTarget> || interpolation_value >= ENUMERATOR_COUNT<Interpolation>
                || encoding_value >= ENUMERATOR_COUNT<KeyEncoding> || byte(TrackEntry::RESERVED) != 0 || keys == 0)
            {
                return malformed(entry, item, 0, 0, "a track's target, interpolation or encoding is unknown, or it has no key");
            }
            const auto target = static_cast<TrackTarget>(target_value);
            const auto interpolation = static_cast<Interpolation>(interpolation_value);
            const bool quantized = static_cast<KeyEncoding>(encoding_value) == KeyEncoding::QUANTIZED;
            const bool joint = target == TrackTarget::TRANSLATION || target == TrackTarget::ROTATION || target == TrackTarget::SCALE;
            const bool root = target == TrackTarget::ROOT_TRANSLATION || target == TrackTarget::ROOT_ROTATION;
            const std::uint32_t limit = joint ? joint_count : target == TrackTarget::MORPH_WEIGHT ? morph_targets : target == TrackTarget::CURVE ? curve_count : 1;
            if (target_index >= limit)
            {
                return malformed(entry, item, limit, target_index, "a track's target index is out of range");
            }
            const int group = joint ? 0 : target == TrackTarget::MORPH_WEIGHT ? 1 : target == TrackTarget::CURVE ? 2 : 3;
            const std::tuple<int, std::uint32_t, int> order{group, target_index, static_cast<int>(target_value)};
            if (!(previous < order))
            {
                return malformed(entry, item, 0, index, "tracks are not ordered (joints by joint, then morph weights, curves, root motion) or repeat a target");
            }
            previous = order;
            if (root)
            {
                root_tracks[target == TrackTarget::ROOT_TRANSLATION ? 0 : 1] = index;
            }

            // Values: EXACT floats (three per key for cubic splines), or QUANTIZED words of joint tracks without tangents.
            const std::uint32_t components = (target == TrackTarget::ROTATION || target == TrackTarget::ROOT_ROTATION) ? 4
                                             : (target == TrackTarget::MORPH_WEIGHT || target == TrackTarget::CURVE) ? 1 : 3;
            if (quantized)
            {
                if (!joint || interpolation == Interpolation::CUBIC_SPLINE || std::uint64_t{first_value} + std::uint64_t{keys} * components > word_count
                    || (target != TrackTarget::ROTATION && field(TrackEntry::RANGE) >= range_count))
                {
                    return malformed(entry, item, word_count, first_value, "a quantized track is not a joint's, has tangents, or its words or range are outside the clip's");
                }
                for (std::uint32_t key = 0; key < keys && target == TrackTarget::ROTATION; ++key)
                {
                    if (load_little_endian<std::uint16_t>(blob, at(words + (std::uint64_t{first_value} + key * 4 + 3) * 2)) > 3)
                    {
                        return malformed(entry, item, 3, key, "a quantized rotation names a largest component beyond w");
                    }
                }
            }
            else if (std::uint64_t{first_value} + std::uint64_t{keys} * components * (interpolation == Interpolation::CUBIC_SPLINE ? 3 : 1) > value_count)
            {
                return malformed(entry, item, value_count, first_value, "a track's values are outside the clip's");
            }
            if (std::uint64_t{first_time} + keys > time_count)
            {
                return malformed(entry, item, time_count, first_time, "a track's times are outside the clip's");
            }
            for (std::uint32_t key = 0; key < keys; ++key)
            {
                const float time = load_little_endian<float>(blob, at(times + (std::uint64_t{first_time} + key) * 4));
                const float before = key > 0 ? load_little_endian<float>(blob, at(times + (std::uint64_t{first_time} + key - 1) * 4)) : -1.0F;
                if (!is_finite(time) || time < 0.0F || time > duration || time <= before)
                {
                    return malformed(entry, item, 0, key, "a key's time is not after the previous one within the clip's duration");
                }
            }
        }
        if (root_tracks[0] != word(ClipRecord::ROOT_TRANSLATION_TRACK) || root_tracks[1] != word(ClipRecord::ROOT_ROTATION_TRACK)
            || ((root_tracks[0] != NO_TRACK || root_tracks[1] != NO_TRACK) != (root_motion != std::to_underlying(RootMotionMode::NONE))))
        {
            return malformed(record + ClipRecord::ROOT_TRANSLATION_TRACK, item, 0, 0, "the root-motion tracks are not the clip's ROOT tracks or disagree with its mode");
        }

        // Events by time, named; curves named.
        float previous_time = 0.0F;
        for (std::uint32_t index = 0; index < event_count; ++index)
        {
            const std::uint64_t entry = events + std::uint64_t{index} * asset_layout::EventEntry::SIZE;
            const float time = load_little_endian<float>(blob, at(entry + asset_layout::EventEntry::TIME));
            const std::uint32_t text = load_little_endian<std::uint32_t>(blob, at(entry + asset_layout::EventEntry::NAME));
            if (!is_finite(time) || time < previous_time || time > duration || text >= m_name_count
                || name_hash_of(text) != load_little_endian<std::uint32_t>(blob, at(entry + asset_layout::EventEntry::HASH)) || name_bytes(text).second == 0)
            {
                return malformed(entry, item, 0, index, "an event is out of order, outside the clip, or its name or hash is wrong");
            }
            previous_time = time;
        }
        for (std::uint32_t index = 0; index < curve_count; ++index)
        {
            const std::uint64_t entry = curves + std::uint64_t{index} * asset_layout::CurveEntry::SIZE;
            const std::uint32_t text = load_little_endian<std::uint32_t>(blob, at(entry + asset_layout::CurveEntry::NAME));
            if (text >= m_name_count || name_bytes(text).second == 0
                || name_hash_of(text) != load_little_endian<std::uint32_t>(blob, at(entry + asset_layout::CurveEntry::HASH)))
            {
                return malformed(entry, item, 0, index, "a curve's name or hash is wrong");
            }
        }
    }
    return {};
}

constexpr auto
AnimationAssetView::check_skins(std::uint64_t section,
                                std::uint64_t size) const noexcept -> std::expected<void, AssetReadError>
{
    using asset_layout::Records;
    using asset_layout::SkinRecord;
    using Error = std::unexpected<AssetReadError>;
    const std::span<const std::byte> blob = m_blob;
    const auto at = [](std::uint64_t offset) constexpr { return static_cast<std::size_t>(offset); };
    const auto malformed = [](std::uint64_t offset, std::optional<std::uint32_t> item, std::optional<std::uint32_t> joint, std::uint64_t expected,
                              std::uint64_t actual, std::string_view detail) constexpr
    {
        return Error{{.problem = AssetProblem::MALFORMED_SECTION, .section = AnimationAssetSection::SKINS, .item = item, .joint = joint, .offset = offset,
                      .expected = expected, .actual = actual, .detail = detail}};
    };
    if (size < Records::RECORDS)
    {
        return malformed(section, std::nullopt, std::nullopt, Records::RECORDS, size, "the section is shorter than its count");
    }
    const std::uint32_t count = load_little_endian<std::uint32_t>(blob, at(section + Records::COUNT));
    const std::uint64_t records_end = Records::RECORDS + std::uint64_t{count} * SkinRecord::SIZE;
    if (records_end > size || load_little_endian<std::uint32_t>(blob, at(section + Records::RESERVED)) != 0)
    {
        return malformed(section, std::nullopt, std::nullopt, records_end, size, "the skin records do not fit the section or the reserved word is not 0");
    }
    const auto array_fits = [&](std::uint64_t offset, std::uint64_t bytes, std::uint64_t alignment) constexpr
    {
        return offset % alignment == 0 && offset >= records_end && bytes <= size && offset <= size - bytes;
    };
    for (std::uint32_t item = 0; item < count; ++item)
    {
        const std::uint64_t record = section + Records::RECORDS + std::uint64_t{item} * SkinRecord::SIZE;
        const auto word = [&](std::size_t field) constexpr { return load_little_endian<std::uint32_t>(blob, at(record + field)); };
        const std::uint32_t skeleton = word(SkinRecord::SKELETON);
        const std::uint32_t joints = word(SkinRecord::JOINT_COUNT);
        if (word(SkinRecord::NAME) >= m_name_count || skeleton >= m_skeleton_count || joints == 0 || joints > MAXIMUM_JOINTS || word(28) != 0)
        {
            return malformed(record, item, std::nullopt, MAXIMUM_JOINTS, joints, "the skin's name, skeleton, palette size or reserved word is invalid");
        }
        const std::size_t skeleton_record = record_at(m_skeletons, skeleton, asset_layout::SkeletonRecord::SIZE);
        if (load_little_endian<std::uint64_t>(blob, at(record + SkinRecord::SKELETON_HASH))
            != load_little_endian<std::uint64_t>(blob, skeleton_record + asset_layout::SkeletonRecord::HASH))
        {
            return malformed(record + SkinRecord::SKELETON_HASH, item, std::nullopt, 0, 0, "the skin's skeleton hash is not its skeleton's");
        }
        const std::uint32_t skeleton_joints = load_little_endian<std::uint32_t>(blob, skeleton_record + asset_layout::SkeletonRecord::JOINT_COUNT);
        if (!array_fits(word(SkinRecord::JOINTS), std::uint64_t{joints} * 2, 2)
            || !array_fits(word(SkinRecord::INVERSE_BIND), std::uint64_t{joints} * asset_layout::AFFINE_MATRIX_SIZE, ANIMATION_ASSET_ALIGNMENT))
        {
            return malformed(record, item, std::nullopt, size, 0, "an array of the skin is misaligned or outside the section");
        }
        for (std::uint32_t entry = 0; entry < joints; ++entry)
        {
            const std::uint64_t joint_at = section + word(SkinRecord::JOINTS) + std::uint64_t{entry} * 2;
            if (load_little_endian<std::uint16_t>(blob, at(joint_at)) >= skeleton_joints)
            {
                return malformed(joint_at, item, entry, skeleton_joints, load_little_endian<std::uint16_t>(blob, at(joint_at)), "a palette entry is not a joint of the skeleton");
            }
            for (std::uint32_t component = 0; component < 12; ++component)
            {
                const std::uint64_t value_at = section + word(SkinRecord::INVERSE_BIND) + std::uint64_t{entry} * asset_layout::AFFINE_MATRIX_SIZE + component * 4;
                if (!is_finite(load_little_endian<float>(blob, at(value_at))))
                {
                    return malformed(value_at, item, entry, 0, 0, "an inverse bind matrix is not finite");
                }
            }
        }
    }
    return {};
}

constexpr auto
AnimationAssetView::check_meshes(std::uint64_t section,
                                 std::uint64_t size) const noexcept -> std::expected<void, AssetReadError>
{
    using asset_layout::MeshRecord;
    using asset_layout::Records;
    using Error = std::unexpected<AssetReadError>;
    const std::span<const std::byte> blob = m_blob;
    const auto at = [](std::uint64_t offset) constexpr { return static_cast<std::size_t>(offset); };
    const auto malformed = [](std::uint64_t offset, std::optional<std::uint32_t> item, std::uint64_t expected, std::uint64_t actual,
                              std::string_view detail) constexpr
    {
        return Error{{.problem = AssetProblem::MALFORMED_SECTION, .section = AnimationAssetSection::MESHES, .item = item, .offset = offset,
                      .expected = expected, .actual = actual, .detail = detail}};
    };
    if (size < Records::RECORDS)
    {
        return malformed(section, std::nullopt, Records::RECORDS, size, "the section is shorter than its count");
    }
    const std::uint32_t count = load_little_endian<std::uint32_t>(blob, at(section + Records::COUNT));
    const std::uint64_t records_end = Records::RECORDS + std::uint64_t{count} * MeshRecord::SIZE;
    if (records_end > size || load_little_endian<std::uint32_t>(blob, at(section + Records::RESERVED)) != 0)
    {
        return malformed(section, std::nullopt, records_end, size, "the mesh records do not fit the section or the reserved word is not 0");
    }
    const auto array_fits = [&](std::uint64_t offset, std::uint64_t bytes, std::uint64_t alignment) constexpr
    {
        return offset % alignment == 0 && offset >= records_end && bytes <= size && offset <= size - bytes;
    };
    for (std::uint32_t item = 0; item < count; ++item)
    {
        const std::uint64_t record = section + Records::RECORDS + std::uint64_t{item} * MeshRecord::SIZE;
        const auto word = [&](std::size_t field) constexpr { return load_little_endian<std::uint32_t>(blob, at(record + field)); };
        const std::uint32_t skin = word(MeshRecord::SKIN);
        const std::uint32_t vertices = word(MeshRecord::VERTEX_COUNT);
        const std::uint32_t influences = word(MeshRecord::INFLUENCES);
        const std::uint32_t palette = word(MeshRecord::PALETTE_SIZE);
        const std::uint32_t targets = word(MeshRecord::MORPH_TARGET_COUNT);
        const std::uint32_t index_count = word(MeshRecord::INDEX_COUNT);
        const std::uint32_t deltas = word(MeshRecord::MORPH_DELTA_COUNT);
        const std::uint32_t flags = word(MeshRecord::FLAGS);
        const bool uvs = (flags & asset_layout::MESH_HAS_UVS) != 0;

        // The record: name, skin (a skinned mesh's palette within its skin's), counts, flags.
        if (word(MeshRecord::NAME) >= m_name_count || (flags & ~asset_layout::MESH_HAS_UVS) != 0 || word(72) != 0 || word(76) != 0)
        {
            return malformed(record, item, 0, flags, "the mesh's name, flags or reserved words are invalid");
        }
        if (influences == 0 ? skin != NO_SKIN || palette != 0
                            : (influences != 4 && influences != 8) || skin >= m_skin_count || palette == 0 || palette > 256
                                  || palette > load_little_endian<std::uint32_t>(blob, record_at(m_skins, skin, asset_layout::SkinRecord::SIZE) + asset_layout::SkinRecord::JOINT_COUNT))
        {
            return malformed(record + MeshRecord::SKIN, item, m_skin_count, skin, "a static mesh has a skin, or a skinned mesh's skin, influences or palette size is invalid");
        }
        // Morph targets may have no delta (every one zero: the runtime keeps none), deltas need targets.
        if (index_count % 3 != 0 || (targets == 0 && deltas != 0))
        {
            return malformed(record + MeshRecord::INDEX_COUNT, item, 0, index_count, "the indices are not whole triangles, or morph deltas have no target");
        }
        const std::uint64_t skinned = std::uint64_t{vertices} * influences;
        if (!array_fits(word(MeshRecord::POSITIONS), std::uint64_t{vertices} * 12, 4) || !array_fits(word(MeshRecord::NORMALS), std::uint64_t{vertices} * 4, 4)
            || !array_fits(word(MeshRecord::TANGENTS), std::uint64_t{vertices} * 4, 4) || !array_fits(word(MeshRecord::UVS), uvs ? std::uint64_t{vertices} * 8 : 0, 4)
            || !array_fits(word(MeshRecord::JOINTS), skinned, 1) || !array_fits(word(MeshRecord::WEIGHTS), skinned * 2, 2)
            || !array_fits(word(MeshRecord::INDICES), std::uint64_t{index_count} * 4, 4)
            || !array_fits(word(MeshRecord::MORPH_OFFSETS), targets != 0 ? (std::uint64_t{vertices} + 1) * 4 : 0, 4)
            || !array_fits(word(MeshRecord::MORPH_DELTAS), std::uint64_t{deltas} * asset_layout::MORPH_DELTA_SIZE, 4))
        {
            return malformed(record, item, size, 0, "an array of the mesh is misaligned or outside the section");
        }

        // Positions and UVs finite; skin streams: joints within the palette, weights summing to 65535; indices in range.
        const auto finite_floats = [&](std::uint64_t offset, std::uint64_t floats) constexpr
        {
            for (std::uint64_t index = 0; index < floats; ++index)
            {
                if (!is_finite(load_little_endian<float>(blob, at(section + offset + index * 4))))
                {
                    return false;
                }
            }
            return true;
        };
        if (!finite_floats(word(MeshRecord::POSITIONS), std::uint64_t{vertices} * 3) || !finite_floats(word(MeshRecord::UVS), uvs ? std::uint64_t{vertices} * 2 : 0))
        {
            return malformed(record + MeshRecord::POSITIONS, item, 0, 0, "a position or UV is not finite");
        }
        for (std::uint32_t vertex = 0; vertex < vertices && influences != 0; ++vertex)
        {
            std::uint32_t sum = 0;
            for (std::uint32_t slot = 0; slot < influences; ++slot)
            {
                const std::uint64_t index = std::uint64_t{vertex} * influences + slot;
                if (load_little_endian<std::uint8_t>(blob, at(section + word(MeshRecord::JOINTS) + index)) >= palette)
                {
                    return malformed(section + word(MeshRecord::JOINTS) + index, item, palette, vertex, "a vertex's joint is not in its palette");
                }
                sum += load_little_endian<std::uint16_t>(blob, at(section + word(MeshRecord::WEIGHTS) + index * 2));
            }
            if (sum != 65535)
            {
                return malformed(section + word(MeshRecord::WEIGHTS) + std::uint64_t{vertex} * influences * 2, item, 65535, sum, "a vertex's weights do not sum to 65535");
            }
        }
        for (std::uint32_t index = 0; index < index_count; ++index)
        {
            if (load_little_endian<std::uint32_t>(blob, at(section + word(MeshRecord::INDICES) + std::uint64_t{index} * 4)) >= vertices)
            {
                return malformed(section + word(MeshRecord::INDICES) + std::uint64_t{index} * 4, item, vertices, index, "an index names no vertex");
            }
        }

        // Morph lists: offsets from 0 to the delta count, never decreasing; each vertex's targets increasing; deltas finite.
        if (targets != 0)
        {
            const std::uint64_t offsets = section + word(MeshRecord::MORPH_OFFSETS);
            const std::uint64_t list = section + word(MeshRecord::MORPH_DELTAS);
            std::uint32_t previous_offset = 0;
            for (std::uint32_t vertex = 0; vertex <= vertices; ++vertex)
            {
                const std::uint32_t offset = load_little_endian<std::uint32_t>(blob, at(offsets + std::uint64_t{vertex} * 4));
                if ((vertex == 0 && offset != 0) || offset < previous_offset || offset > deltas || (vertex == vertices && offset != deltas))
                {
                    return malformed(offsets + std::uint64_t{vertex} * 4, item, deltas, offset, "the morph offsets do not run from 0 to the delta count");
                }
                for (std::uint32_t delta = previous_offset; vertex > 0 && delta < offset; ++delta)
                {
                    const std::uint64_t entry = list + std::uint64_t{delta} * asset_layout::MORPH_DELTA_SIZE;
                    const std::uint32_t target = load_little_endian<std::uint32_t>(blob, at(entry));
                    const bool ordered = delta == previous_offset || load_little_endian<std::uint32_t>(blob, at(entry - asset_layout::MORPH_DELTA_SIZE)) < target;
                    if (target >= targets || !ordered || !finite_floats(entry + 4 - section, 9))
                    {
                        return malformed(entry, item, targets, target, "a morph delta's target is out of order or range, or a delta is not finite");
                    }
                }
                previous_offset = offset;
            }
        }
    }
    return {};
}

// =================================================================================================
// Writer
// =================================================================================================

/// @brief Builds a `.gfxanim` blob: names (deduplicated), skeletons, clips, skins and meshes, then write(). Allocates (not
///        for frames).
class AnimationAssetWriter
{
public:
    /// @brief Adds @p text to NAMES unless it is there already; returns its index.
    auto add_name(std::string_view text) -> std::uint32_t;

    /// @brief Adds a copy of @p skeleton (and its names); returns its index in SKELETONS.
    auto add_skeleton(const SkeletonView& skeleton) -> std::uint32_t;

    /// @brief Adds a copy of @p clip (and its names), animating skeleton @p skeleton of this asset (whose hash and joint
    ///        count it must have: InvalidUsageError otherwise); returns its index in CLIPS.
    auto add_clip(std::uint32_t skeleton,
                  const ClipView& clip) -> std::uint32_t;

    /// @brief Adds a copy of @p skin (and its name), binding to skeleton @p skeleton of this asset (whose hash it must have);
    ///        returns its index in SKINS.
    auto add_skin(std::uint32_t skeleton,
                  const SkinView& skin) -> std::uint32_t;

    /// @brief Adds a copy of @p mesh (and its name), bound with skin @p skin of this asset (NO_SKIN for a static mesh);
    ///        returns its index in MESHES.
    auto add_mesh(std::uint32_t skin,
                  const SkinnedMeshView& mesh) -> std::uint32_t;

    /// @brief The importer's hash of the sources and settings, stored in the header.
    void set_source_hash(std::uint64_t hash) noexcept;

    /// @brief The importer's version, stored in the header (0: written by code).
    void set_importer_version(std::uint32_t version) noexcept;

    /// @brief The blob: header, section table, then the sections (only those with content), every checksum filled.
    [[nodiscard]] auto write() const -> std::vector<std::byte>;

private:
    /// A skeleton as it will be written.
    struct StoredSkeleton
    {
        std::uint32_t name = 0;
        std::vector<JointIndex> parents{};
        std::vector<JointNameRecord> joint_names{};
        std::vector<SoaJointTransform> rest_pose{};
        std::uint64_t hash = 0;
    };

    /// A clip as it will be written (names re-indexed into this asset's).
    struct StoredClip
    {
        std::uint32_t name = 0;
        std::uint32_t skeleton = 0;
        ClipView::Parts scalars{};
        std::vector<ClipTrack> tracks{};
        std::vector<float> times{};
        std::vector<float> values{};
        std::vector<std::uint16_t> words{};
        std::vector<TrackRange> ranges{};
        std::vector<ClipEventRecord> events{};
        std::vector<CurveRecord> curves{};
    };

    /// A skin as it will be written.
    struct StoredSkin
    {
        std::uint32_t name = 0;
        std::uint32_t skeleton = 0;
        std::uint64_t skeleton_hash = 0;
        std::vector<JointIndex> joints{};
        std::vector<AffineMatrix> inverse_bind{};
    };

    /// A mesh as it will be written.
    struct StoredMesh
    {
        std::uint32_t name = 0;
        std::uint32_t skin = NO_SKIN;
        SkinnedMeshView::Parts scalars{};
        std::vector<Vector3> positions{};
        std::vector<std::uint32_t> normals{};
        std::vector<std::uint32_t> tangents{};
        std::vector<Vector2> uvs{};
        std::vector<std::uint8_t> joints{};
        std::vector<std::uint16_t> weights{};
        std::vector<std::uint32_t> indices{};
        std::vector<std::uint32_t> morph_offsets{};
        std::vector<MorphDelta> morph_deltas{};
    };

private:
    std::vector<std::string> m_names{};
    std::vector<StoredSkeleton> m_skeletons{};
    std::vector<StoredClip> m_clips{};
    std::vector<StoredSkin> m_skins{};
    std::vector<StoredMesh> m_meshes{};
    std::uint64_t m_source_hash = 0;
    std::uint32_t m_importer_version = 0;
};

} // namespace gfx::animation
