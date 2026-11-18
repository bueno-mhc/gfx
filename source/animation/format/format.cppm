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

private:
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

// =================================================================================================
// Writer
// =================================================================================================

/// @brief Builds a `.gfxanim` blob: names (deduplicated) and skeletons, then write(). Allocates (not for frames).
class AnimationAssetWriter
{
public:
    /// @brief Adds @p text to NAMES unless it is there already; returns its index.
    auto add_name(std::string_view text) -> std::uint32_t;

    /// @brief Adds a copy of @p skeleton (and its names); returns its index in SKELETONS.
    auto add_skeleton(const SkeletonView& skeleton) -> std::uint32_t;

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

private:
    std::vector<std::string> m_names{};
    std::vector<StoredSkeleton> m_skeletons{};
    std::uint64_t m_source_hash = 0;
    std::uint32_t m_importer_version = 0;
};

} // namespace gfx::animation
