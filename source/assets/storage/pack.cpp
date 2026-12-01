// Asset packs: the header and record layouts (byte offsets below, docs/asset-formats.md), PackView's validation and
// lookups, chunk decoding, PackWriter.
module gfx.assets.storage;

import std;
import gfx.core.binary;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.core;

namespace gfx::assets
{

namespace
{

// ================================================================================================= Layout

// Header (PACK_HEADER_BYTES): magic[8], version major u16 (8), minor u16 (10), endianness tag u32 (12), file size u64 (16),
// metadata offset u64 (24), metadata size u64 (32), section count u32 (40), flags u32 (44), metadata checksum u64 (48),
// header checksum u64 (56) = XXH3 of bytes [0, 56).
constexpr std::size_t HEADER_VERSION_MAJOR = 8;
constexpr std::size_t HEADER_VERSION_MINOR = 10;
constexpr std::size_t HEADER_ENDIANNESS = 12;
constexpr std::size_t HEADER_FILE_SIZE = 16;
constexpr std::size_t HEADER_METADATA_OFFSET = 24;
constexpr std::size_t HEADER_METADATA_SIZE = 32;
constexpr std::size_t HEADER_SECTION_COUNT = 40;
constexpr std::size_t HEADER_FLAGS = 44;
constexpr std::size_t HEADER_METADATA_CHECKSUM = 48;
constexpr std::size_t HEADER_CHECKSUM = 56;

// Section record (PACK_SECTION_RECORD_BYTES), at the start of the metadata: kind u32 (0), flags u32 (4), offset u64 from
// the metadata's start (8), size u64 (16), count of records u64 (24).
constexpr std::size_t SECTION_KIND = 0;
constexpr std::size_t SECTION_FLAGS = 4;
constexpr std::size_t SECTION_OFFSET = 8;
constexpr std::size_t SECTION_SIZE = 16;
constexpr std::size_t SECTION_COUNT = 24;

// Entry record (PACK_ENTRY_RECORD_BYTES): GUID high u64 (0), low u64 (8), variant u32 (16), flags u32 (20), type u64 (24),
// version u16 (32), reserved u16 (34), first chunk u32 (36), chunk count u32 (40), path offset in PATHS u32 (44, NO_PACK_PATH
// for none), size u64 (48), prefetch bytes u64 (56).
constexpr std::size_t ENTRY_GUID_HIGH = 0;
constexpr std::size_t ENTRY_GUID_LOW = 8;
constexpr std::size_t ENTRY_VARIANT = 16;
constexpr std::size_t ENTRY_FLAGS = 20;
constexpr std::size_t ENTRY_TYPE = 24;
constexpr std::size_t ENTRY_VERSION = 32;
constexpr std::size_t ENTRY_FIRST_CHUNK = 36;
constexpr std::size_t ENTRY_CHUNK_COUNT = 40;
constexpr std::size_t ENTRY_PATH = 44;
constexpr std::size_t ENTRY_SIZE = 48;
constexpr std::size_t ENTRY_PREFETCH = 56;

// Chunk record (PACK_CHUNK_RECORD_BYTES): offset in the pack u64 (0), stored bytes u32 (8), bytes u32 (12), checksum u64
// (16), compression u8 (24), reserved (25–31).
constexpr std::size_t CHUNK_OFFSET = 0;
constexpr std::size_t CHUNK_STORED = 8;
constexpr std::size_t CHUNK_BYTES = 12;
constexpr std::size_t CHUNK_CHECKSUM = 16;
constexpr std::size_t CHUNK_COMPRESSION = 24;

// Path-index record (PACK_PATH_INDEX_RECORD_BYTES): path hash u64 (0), entry u32 (8), reserved u32 (12).
constexpr std::size_t PATH_HASH = 0;
constexpr std::size_t PATH_ENTRY = 8;

// Dependency record (PACK_DEPENDENCY_RECORD_BYTES): GUID high u64 (0), low u64 (8), variant u32 (16), flags u32 (20),
// reserved u64 (24). Dependency-range record (PACK_DEPENDENCY_RANGE_RECORD_BYTES), one per entry in the entries' order:
// first dependency u32 (0), count u32 (4) — compressed sparse rows: each range starts where the previous one ends.
constexpr std::size_t DEPENDENCY_GUID_HIGH = 0;
constexpr std::size_t DEPENDENCY_GUID_LOW = 8;
constexpr std::size_t DEPENDENCY_VARIANT = 16;
constexpr std::size_t DEPENDENCY_FLAGS = 20;
constexpr std::size_t RANGE_FIRST = 0;
constexpr std::size_t RANGE_COUNT = 4;

/// Sections this reader knows (PackSection's values).
constexpr std::size_t KNOWN_SECTIONS = 6;

template<class Value>
[[nodiscard]] auto
load(std::span<const std::byte> bytes,
     std::size_t offset) noexcept -> Value
{
    return load_little_endian<Value>(bytes, offset);
}

template<class Value>
void
store(std::span<std::byte> bytes,
      std::size_t offset,
      Value value) noexcept
{
    store_little_endian<Value>(bytes, offset, value);
}

auto
refuse(PackProblem problem,
       std::string_view detail) -> std::unexpected<PackReadError>
{
    return std::unexpected(PackReadError{.problem = problem, .detail = detail});
}

constexpr auto
known_compression(std::uint8_t value) noexcept -> bool
{
    return value <= std::to_underlying(CompressionKind::LZ4);
}

/// The (GUID, variant) of entry record @p record, for ordering.
auto
entry_key(std::span<const std::byte> record) noexcept -> std::tuple<std::uint64_t, std::uint64_t, std::uint32_t>
{
    return {load<std::uint64_t>(record, ENTRY_GUID_HIGH), load<std::uint64_t>(record, ENTRY_GUID_LOW), load<std::uint32_t>(record, ENTRY_VARIANT)};
}

} // namespace

// ================================================================================================= PackView

auto
PackView::read_header(std::span<const std::byte> header) noexcept -> std::expected<PackHeader, PackReadError>
{
    // Magic, version, endianness, checksum, then the metadata's place.
    if (header.size() < PACK_HEADER_BYTES)
    {
        return refuse(PackProblem::TRUNCATED, "shorter than a pack header");
    }
    for (std::size_t index = 0; index < PACK_MAGIC.size(); ++index)
    {
        if (std::to_integer<char>(header[index]) != PACK_MAGIC[index])
        {
            return refuse(PackProblem::BAD_MAGIC, "not an asset pack");
        }
    }
    if (load<std::uint32_t>(header, HEADER_ENDIANNESS) != PACK_ENDIANNESS_TAG)
    {
        return refuse(PackProblem::WRONG_ENDIANNESS, "written in another byte order");
    }
    PackHeader read{
        .version_major = load<std::uint16_t>(header, HEADER_VERSION_MAJOR),
        .version_minor = load<std::uint16_t>(header, HEADER_VERSION_MINOR),
        .file_size = load<std::uint64_t>(header, HEADER_FILE_SIZE),
        .metadata_offset = load<std::uint64_t>(header, HEADER_METADATA_OFFSET),
        .metadata_size = load<std::uint64_t>(header, HEADER_METADATA_SIZE),
        .section_count = load<std::uint32_t>(header, HEADER_SECTION_COUNT),
        .flags = load<std::uint32_t>(header, HEADER_FLAGS),
        .metadata_checksum = load<std::uint64_t>(header, HEADER_METADATA_CHECKSUM),
    };
    if (read.version_major != PACK_VERSION_MAJOR)
    {
        return refuse(PackProblem::UNSUPPORTED_VERSION, "another major version of the pack format: cook it again");
    }
    if (xxh3_64(header.first(HEADER_CHECKSUM)) != load<std::uint64_t>(header, HEADER_CHECKSUM))
    {
        return refuse(PackProblem::HEADER_CHECKSUM_MISMATCH, "the header is damaged");
    }
    if (read.metadata_offset < PACK_HEADER_BYTES || read.metadata_offset > read.file_size || read.metadata_size > read.file_size - read.metadata_offset
        || read.metadata_size < std::uint64_t{read.section_count} * PACK_SECTION_RECORD_BYTES)
    {
        return refuse(PackProblem::SECTION_OUT_OF_BOUNDS, "the metadata lies outside the pack");
    }
    return read;
}

auto
PackView::parse(std::span<const std::byte> pack) noexcept -> std::expected<PackView, PackReadError>
{
    const std::expected<PackHeader, PackReadError> header = read_header(pack);
    if (!header)
    {
        return std::unexpected(header.error());
    }
    if (header->file_size != pack.size())
    {
        return refuse(PackProblem::TRUNCATED, "the pack is not as long as its header says");
    }
    return parse(pack.first(PACK_HEADER_BYTES), pack.subspan(static_cast<std::size_t>(header->metadata_offset), static_cast<std::size_t>(header->metadata_size)));
}

auto
PackView::parse(std::span<const std::byte> header_bytes,
                std::span<const std::byte> metadata) noexcept -> std::expected<PackView, PackReadError>
{
    // The header, then the metadata's checksum and section table.
    const std::expected<PackHeader, PackReadError> header = read_header(header_bytes);
    if (!header)
    {
        return std::unexpected(header.error());
    }
    if (metadata.size() != header->metadata_size)
    {
        return refuse(PackProblem::TRUNCATED, "the metadata is not as long as the header says");
    }
    if (xxh3_64(metadata) != header->metadata_checksum)
    {
        return refuse(PackProblem::METADATA_CHECKSUM_MISMATCH, "the metadata is damaged");
    }
    PackView view;
    view.m_header = *header;
    std::array<bool, KNOWN_SECTIONS> seen{};
    std::uint64_t path_index_count = 0;
    std::uint64_t dependency_count = 0;
    std::uint64_t range_count = 0;
    std::uint64_t entry_count = 0;
    std::uint64_t chunk_count = 0;
    for (std::uint32_t section = 0; section < header->section_count; ++section)
    {
        const std::span<const std::byte> record = metadata.subspan(std::size_t{section} * PACK_SECTION_RECORD_BYTES, PACK_SECTION_RECORD_BYTES);
        const std::uint32_t kind = load<std::uint32_t>(record, SECTION_KIND);
        const auto flags = static_cast<PackSectionFlag>(load<std::uint32_t>(record, SECTION_FLAGS));
        const std::uint64_t offset = load<std::uint64_t>(record, SECTION_OFFSET);
        const std::uint64_t size = load<std::uint64_t>(record, SECTION_SIZE);
        const std::uint64_t count = load<std::uint64_t>(record, SECTION_COUNT);
        if (offset > metadata.size() || size > metadata.size() - offset)
        {
            return refuse(PackProblem::SECTION_OUT_OF_BOUNDS, "a section lies outside the metadata");
        }
        if (kind >= seen.size())
        {
            if (has_any(flags, PackSectionFlag::REQUIRED))
            {
                return refuse(PackProblem::UNKNOWN_REQUIRED_SECTION, "a required section this reader does not know: update the reader");
            }
            continue;
        }
        if (seen[kind])
        {
            return refuse(PackProblem::DUPLICATE_SECTION, "a section appears twice");
        }
        seen[kind] = true;
        const std::span<const std::byte> bytes = metadata.subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(size));
        switch (static_cast<PackSection>(kind))
        {
            case PackSection::ENTRIES:
                if (count > std::numeric_limits<std::uint32_t>::max() || size != count * PACK_ENTRY_RECORD_BYTES)
                {
                    return refuse(PackProblem::MALFORMED_SECTION, "the entries' size does not match their count");
                }
                view.m_entries = bytes;
                entry_count = count;
                break;
            case PackSection::CHUNKS:
                if (count > std::numeric_limits<std::uint32_t>::max() || size != count * PACK_CHUNK_RECORD_BYTES)
                {
                    return refuse(PackProblem::MALFORMED_SECTION, "the chunks' size does not match their count");
                }
                view.m_chunks = bytes;
                chunk_count = count;
                break;
            case PackSection::PATHS:
                view.m_paths = bytes;
                break;
            case PackSection::PATH_INDEX:
                if (size != count * PACK_PATH_INDEX_RECORD_BYTES)
                {
                    return refuse(PackProblem::MALFORMED_SECTION, "the path index's size does not match its count");
                }
                view.m_path_index = bytes;
                path_index_count = count;
                break;
            case PackSection::DEPENDENCIES:
                if (size != count * PACK_DEPENDENCY_RECORD_BYTES)
                {
                    return refuse(PackProblem::MALFORMED_SECTION, "the dependencies' size does not match their count");
                }
                view.m_dependencies = bytes;
                dependency_count = count;
                break;
            case PackSection::DEPENDENCY_RANGES:
                if (size != count * PACK_DEPENDENCY_RANGE_RECORD_BYTES)
                {
                    return refuse(PackProblem::MALFORMED_SECTION, "the dependency ranges' size does not match their count");
                }
                view.m_dependency_ranges = bytes;
                range_count = count;
                break;
        }
    }
    if (!seen[std::to_underlying(PackSection::ENTRIES)] || !seen[std::to_underlying(PackSection::CHUNKS)])
    {
        return refuse(PackProblem::MISSING_SECTION, "a pack needs its entries and chunks");
    }
    view.m_entry_count = static_cast<std::uint32_t>(entry_count);
    view.m_chunk_count = static_cast<std::uint32_t>(chunk_count);
    view.m_path_index_count = static_cast<std::uint32_t>(path_index_count);

    // Chunks: sizes within limits, a known compression, stored bytes inside the data region.
    for (std::uint32_t index = 0; index < view.m_chunk_count; ++index)
    {
        const std::span<const std::byte> record = view.m_chunks.subspan(std::size_t{index} * PACK_CHUNK_RECORD_BYTES, PACK_CHUNK_RECORD_BYTES);
        const std::uint64_t offset = load<std::uint64_t>(record, CHUNK_OFFSET);
        const std::uint32_t stored = load<std::uint32_t>(record, CHUNK_STORED);
        const std::uint32_t bytes = load<std::uint32_t>(record, CHUNK_BYTES);
        const auto compression = std::to_integer<std::uint8_t>(record[CHUNK_COMPRESSION]);
        if (!known_compression(compression) || bytes > MAXIMUM_PACK_CHUNK_BYTES || stored > MAXIMUM_PACK_CHUNK_BYTES + 65536U
            || (compression == 0 && stored != bytes) || std::uint64_t{bytes} > std::uint64_t{stored} * MAXIMUM_DECOMPRESSION_RATIO + 64U)
        {
            return refuse(PackProblem::MALFORMED_SECTION, "a chunk's sizes or compression are out of bounds");
        }
        if (offset < PACK_HEADER_BYTES || offset > header->metadata_offset || stored > header->metadata_offset - offset)
        {
            return refuse(PackProblem::MALFORMED_SECTION, "a chunk lies outside the pack's data");
        }
    }

    // Entries: sorted, valid GUIDs and types, chunk ranges inside the chunks and summing to their sizes, contiguous
    // stored bytes, paths inside the paths.
    for (std::uint32_t index = 0; index < view.m_entry_count; ++index)
    {
        const std::span<const std::byte> record = view.m_entries.subspan(std::size_t{index} * PACK_ENTRY_RECORD_BYTES, PACK_ENTRY_RECORD_BYTES);
        if (index > 0 && !(entry_key(view.m_entries.subspan(std::size_t{index - 1} * PACK_ENTRY_RECORD_BYTES, PACK_ENTRY_RECORD_BYTES)) < entry_key(record)))
        {
            return refuse(PackProblem::MALFORMED_SECTION, "the entries are not sorted by GUID and variant (or one appears twice)");
        }
        const std::uint32_t first = load<std::uint32_t>(record, ENTRY_FIRST_CHUNK);
        const std::uint32_t count = load<std::uint32_t>(record, ENTRY_CHUNK_COUNT);
        if ((load<std::uint64_t>(record, ENTRY_GUID_HIGH) | load<std::uint64_t>(record, ENTRY_GUID_LOW)) == 0 || load<std::uint64_t>(record, ENTRY_TYPE) == 0)
        {
            return refuse(PackProblem::MALFORMED_SECTION, "an entry has a nil GUID or no type");
        }
        if (first > view.m_chunk_count || count > view.m_chunk_count - first)
        {
            return refuse(PackProblem::MALFORMED_SECTION, "an entry's chunks lie outside the chunk table");
        }
        std::uint64_t total = 0;
        for (std::uint32_t chunk = first; chunk < first + count; ++chunk)
        {
            const PackChunk piece = view.chunk(chunk);
            total += piece.bytes;
            if (chunk > first)
            {
                const PackChunk before = view.chunk(chunk - 1);
                if (before.offset + before.stored_bytes != piece.offset)
                {
                    return refuse(PackProblem::MALFORMED_SECTION, "an entry's chunks are not contiguous");
                }
            }
        }
        if (total != load<std::uint64_t>(record, ENTRY_SIZE))
        {
            return refuse(PackProblem::MALFORMED_SECTION, "an entry's size is not the sum of its chunks");
        }
        const std::uint32_t path = load<std::uint32_t>(record, ENTRY_PATH);
        if (path != NO_PACK_PATH)
        {
            if (std::uint64_t{path} + 2 > view.m_paths.size())
            {
                return refuse(PackProblem::MALFORMED_SECTION, "an entry's path lies outside the paths");
            }
            const std::uint16_t length = load<std::uint16_t>(view.m_paths, path);
            if (length == 0 || length > MAXIMUM_ASSET_PATH_BYTES || std::uint64_t{path} + 2 + length > view.m_paths.size())
            {
                return refuse(PackProblem::MALFORMED_SECTION, "an entry's path is empty, too long or outside the paths");
            }
        }
    }

    // Dependencies: both sections or neither; one range per entry, each starting where the previous ended, within
    // MAXIMUM_ASSET_DEPENDENCIES, together covering every record; records with a GUID, known flags, never the entry itself.
    if (seen[std::to_underlying(PackSection::DEPENDENCIES)] != seen[std::to_underlying(PackSection::DEPENDENCY_RANGES)])
    {
        return refuse(PackProblem::MISSING_SECTION, "dependencies need both their records and their ranges");
    }
    if (seen[std::to_underlying(PackSection::DEPENDENCY_RANGES)])
    {
        if (range_count != entry_count)
        {
            return refuse(PackProblem::MALFORMED_SECTION, "the dependency ranges are not one per entry");
        }
        std::uint64_t next = 0;
        for (std::uint32_t index = 0; index < view.m_entry_count; ++index)
        {
            const std::span<const std::byte> range = view.m_dependency_ranges.subspan(std::size_t{index} * PACK_DEPENDENCY_RANGE_RECORD_BYTES,
                                                                                      PACK_DEPENDENCY_RANGE_RECORD_BYTES);
            const std::uint32_t first = load<std::uint32_t>(range, RANGE_FIRST);
            const std::uint32_t count = load<std::uint32_t>(range, RANGE_COUNT);
            if (first != next || count > MAXIMUM_ASSET_DEPENDENCIES || std::uint64_t{first} + count > dependency_count)
            {
                return refuse(PackProblem::MALFORMED_SECTION, "the dependency ranges are not consecutive, too long or outside the records");
            }
            const std::span<const std::byte> owner = view.m_entries.subspan(std::size_t{index} * PACK_ENTRY_RECORD_BYTES, PACK_ENTRY_RECORD_BYTES);
            for (std::uint32_t dependency = first; dependency < first + count; ++dependency)
            {
                const std::span<const std::byte> record = view.m_dependencies.subspan(std::size_t{dependency} * PACK_DEPENDENCY_RECORD_BYTES,
                                                                                      PACK_DEPENDENCY_RECORD_BYTES);
                const std::uint64_t high = load<std::uint64_t>(record, DEPENDENCY_GUID_HIGH);
                const std::uint64_t low = load<std::uint64_t>(record, DEPENDENCY_GUID_LOW);
                const std::uint32_t flags = load<std::uint32_t>(record, DEPENDENCY_FLAGS);
                if ((high | low) == 0 || (flags & ~std::to_underlying(AssetDependencyFlag::HARD)) != 0)
                {
                    return refuse(PackProblem::MALFORMED_SECTION, "a dependency has a nil GUID or unknown flags");
                }
                if (std::tuple{high, low, load<std::uint32_t>(record, DEPENDENCY_VARIANT)} == entry_key(owner))
                {
                    return refuse(PackProblem::MALFORMED_SECTION, "an entry depends on itself");
                }
            }
            next = std::uint64_t{first} + count;
        }
        if (next != dependency_count)
        {
            return refuse(PackProblem::MALFORMED_SECTION, "dependency records no entry names");
        }
    }

    // Path index: sorted by hash, entries in range, each hash the hash of its entry's path (so a lookup by path finds
    // exactly what the index promises).
    for (std::uint32_t index = 0; index < view.m_path_index_count; ++index)
    {
        const std::size_t at = std::size_t{index} * PACK_PATH_INDEX_RECORD_BYTES;
        const std::uint32_t entry = load<std::uint32_t>(view.m_path_index, at + PATH_ENTRY);
        const std::uint64_t hash = load<std::uint64_t>(view.m_path_index, at + PATH_HASH);
        if (entry >= view.m_entry_count || (index > 0 && load<std::uint64_t>(view.m_path_index, at - PACK_PATH_INDEX_RECORD_BYTES + PATH_HASH) > hash))
        {
            return refuse(PackProblem::MALFORMED_SECTION, "the path index is not sorted or names an entry that does not exist");
        }
        const std::string_view path = view.entry(entry).path;
        if (path.empty() || path_hash(path) != hash)
        {
            return refuse(PackProblem::MALFORMED_SECTION, "the path index does not match its entry's path");
        }
    }
    return view;
}

auto
PackView::entry(std::uint32_t index) const noexcept -> PackEntry
{
    const std::span<const std::byte> record = m_entries.subspan(std::size_t{index} * PACK_ENTRY_RECORD_BYTES, PACK_ENTRY_RECORD_BYTES);
    const std::uint32_t path = load<std::uint32_t>(record, ENTRY_PATH);
    std::string_view path_text{};
    if (path != NO_PACK_PATH)
    {
        const std::uint16_t length = load<std::uint16_t>(m_paths, path);
        path_text = std::string_view{reinterpret_cast<const char*>(m_paths.data() + path + 2), length};
    }
    return PackEntry{
        .guid = AssetGuid{load<std::uint64_t>(record, ENTRY_GUID_HIGH), load<std::uint64_t>(record, ENTRY_GUID_LOW)},
        .variant = load<std::uint32_t>(record, ENTRY_VARIANT),
        .flags = load<std::uint32_t>(record, ENTRY_FLAGS),
        .type = AssetTypeId{load<std::uint64_t>(record, ENTRY_TYPE)},
        .version = load<std::uint16_t>(record, ENTRY_VERSION),
        .size = load<std::uint64_t>(record, ENTRY_SIZE),
        .first_chunk = load<std::uint32_t>(record, ENTRY_FIRST_CHUNK),
        .chunk_count = load<std::uint32_t>(record, ENTRY_CHUNK_COUNT),
        .path = path_text,
        .prefetch_bytes = load<std::uint64_t>(record, ENTRY_PREFETCH),
    };
}

auto
PackView::chunk(std::uint32_t index) const noexcept -> PackChunk
{
    const std::span<const std::byte> record = m_chunks.subspan(std::size_t{index} * PACK_CHUNK_RECORD_BYTES, PACK_CHUNK_RECORD_BYTES);
    return PackChunk{
        .offset = load<std::uint64_t>(record, CHUNK_OFFSET),
        .stored_bytes = load<std::uint32_t>(record, CHUNK_STORED),
        .bytes = load<std::uint32_t>(record, CHUNK_BYTES),
        .checksum = load<std::uint64_t>(record, CHUNK_CHECKSUM),
        .compression = static_cast<CompressionKind>(std::to_integer<std::uint8_t>(record[CHUNK_COMPRESSION])),
    };
}

auto
PackView::find(const AssetKey& key) const noexcept -> std::optional<std::uint32_t>
{
    // Binary search over the sorted entry records.
    const std::tuple<std::uint64_t, std::uint64_t, std::uint32_t> wanted{key.guid.high(), key.guid.low(), key.variant};
    std::uint32_t low = 0;
    std::uint32_t high = m_entry_count;
    while (low < high)
    {
        const std::uint32_t middle = low + (high - low) / 2;
        if (entry_key(m_entries.subspan(std::size_t{middle} * PACK_ENTRY_RECORD_BYTES, PACK_ENTRY_RECORD_BYTES)) < wanted)
        {
            low = middle + 1;
        }
        else
        {
            high = middle;
        }
    }
    if (low < m_entry_count && entry_key(m_entries.subspan(std::size_t{low} * PACK_ENTRY_RECORD_BYTES, PACK_ENTRY_RECORD_BYTES)) == wanted)
    {
        return low;
    }
    return std::nullopt;
}

auto
PackView::find_path(std::string_view normalized) const noexcept -> std::optional<std::uint32_t>
{
    // The first record of the hash, then every record of it compared by path.
    const std::uint64_t hash = path_hash(normalized);
    std::uint32_t low = 0;
    std::uint32_t high = m_path_index_count;
    while (low < high)
    {
        const std::uint32_t middle = low + (high - low) / 2;
        if (load<std::uint64_t>(m_path_index, std::size_t{middle} * PACK_PATH_INDEX_RECORD_BYTES + PATH_HASH) < hash)
        {
            low = middle + 1;
        }
        else
        {
            high = middle;
        }
    }
    for (; low < m_path_index_count && load<std::uint64_t>(m_path_index, std::size_t{low} * PACK_PATH_INDEX_RECORD_BYTES + PATH_HASH) == hash; ++low)
    {
        const std::uint32_t index = load<std::uint32_t>(m_path_index, std::size_t{low} * PACK_PATH_INDEX_RECORD_BYTES + PATH_ENTRY);
        if (entry(index).path == normalized)
        {
            return index;
        }
    }
    return std::nullopt;
}

auto
PackView::data_range(std::uint32_t index) const noexcept -> std::pair<std::uint64_t, std::uint64_t>
{
    const PackEntry described = entry(index);
    if (described.chunk_count == 0)
    {
        return {0, 0};
    }
    const PackChunk first = chunk(described.first_chunk);
    const PackChunk last = chunk(described.first_chunk + described.chunk_count - 1);
    return {first.offset, last.offset + last.stored_bytes};
}

auto
PackView::dependency_count(std::uint32_t index) const noexcept -> std::uint32_t
{
    if (m_dependency_ranges.empty())
    {
        return 0;
    }
    return load<std::uint32_t>(m_dependency_ranges, std::size_t{index} * PACK_DEPENDENCY_RANGE_RECORD_BYTES + RANGE_COUNT);
}

auto
PackView::dependencies(std::uint32_t index,
                       std::span<AssetDependency> dependencies) const noexcept -> std::uint32_t
{
    if (m_dependency_ranges.empty())
    {
        return 0;
    }
    const std::size_t at = std::size_t{index} * PACK_DEPENDENCY_RANGE_RECORD_BYTES;
    const std::uint32_t first = load<std::uint32_t>(m_dependency_ranges, at + RANGE_FIRST);
    const std::uint32_t count = load<std::uint32_t>(m_dependency_ranges, at + RANGE_COUNT);
    for (std::uint32_t dependency = 0; dependency < std::min<std::size_t>(count, dependencies.size()); ++dependency)
    {
        const std::span<const std::byte> record = m_dependencies.subspan(std::size_t{first + dependency} * PACK_DEPENDENCY_RECORD_BYTES, PACK_DEPENDENCY_RECORD_BYTES);
        dependencies[dependency] = AssetDependency{
            .guid = AssetGuid{load<std::uint64_t>(record, DEPENDENCY_GUID_HIGH), load<std::uint64_t>(record, DEPENDENCY_GUID_LOW)},
            .variant = load<std::uint32_t>(record, DEPENDENCY_VARIANT),
            .flags = static_cast<AssetDependencyFlag>(load<std::uint32_t>(record, DEPENDENCY_FLAGS)),
        };
    }
    return count;
}

auto
decode_chunk(const PackChunk& chunk,
             std::span<const std::byte> stored,
             std::span<std::byte> destination) noexcept -> AssetErrorCode
{
    if (stored.size() != chunk.stored_bytes || destination.size() != chunk.bytes || xxh3_64(stored) != chunk.checksum)
    {
        return AssetErrorCode::CORRUPT;
    }
    return decompress(chunk.compression, stored, destination) ? AssetErrorCode::NONE : AssetErrorCode::CORRUPT;
}

// ================================================================================================= PackWriter

struct PackWriter::State
{
    PackWriterOptions options{};
    std::ofstream file{};
    std::vector<std::byte>* memory = nullptr;
    std::uint64_t position = 0;
    bool finished = false;

    struct Entry
    {
        AssetGuid guid{};
        std::uint32_t variant = 0;
        AssetTypeId type{};
        std::uint16_t version = 0;
        std::uint32_t first_chunk = 0;
        std::uint32_t chunk_count = 0;
        std::uint32_t path = NO_PACK_PATH;
        std::uint64_t path_hash = 0;
        std::uint64_t size = 0;
        std::uint64_t prefetch_bytes = 0;
        std::vector<AssetDependency> dependencies{};
    };
    std::vector<Entry> entries{};
    std::vector<PackChunk> chunks{};
    std::vector<std::byte> paths{};
    std::vector<std::byte> scratch{};
    std::uint64_t input_bytes = 0;
    std::uint64_t stored_bytes = 0;

    /// Writes @p bytes at the current position.
    void write(std::span<const std::byte> bytes)
    {
        if (memory != nullptr)
        {
            memory->insert(memory->end(), bytes.begin(), bytes.end());
        }
        else
        {
            file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            if (!file)
            {
                fail("the pack file could not be written");
            }
        }
        position += bytes.size();
    }

    /// Zero bytes up to a multiple of @p alignment.
    void pad(std::uint64_t alignment)
    {
        static constexpr std::array<std::byte, 4096> ZEROS{};
        std::uint64_t padding = (alignment - position % alignment) % alignment;
        while (padding > 0)
        {
            const std::uint64_t piece = std::min<std::uint64_t>(padding, ZEROS.size());
            write(std::span{ZEROS}.first(static_cast<std::size_t>(piece)));
            padding -= piece;
        }
    }

    [[noreturn]] static void fail(std::string problem)
    {
        throw AssetManagerError({.subsystem = AssetSubsystem::STORAGE,
                                 .operation = "PackWriter",
                                 .problems = {std::move(problem)},
                                 .suggestion = "check the output path, the entries and the options"});
    }

    void check_options() const
    {
        if (options.chunk_bytes == 0 || options.chunk_bytes > MAXIMUM_PACK_CHUNK_BYTES || options.entry_alignment == 0
            || !std::has_single_bit(options.entry_alignment))
        {
            fail(std::format("chunk_bytes {} must be in [1, {}] and entry_alignment {} a power of two", options.chunk_bytes, MAXIMUM_PACK_CHUNK_BYTES,
                             options.entry_alignment));
        }
    }
};

PackWriter::PackWriter(const std::filesystem::path& path,
                       PackWriterOptions options)
    : m_state{std::make_unique<State>()}
{
    m_state->options = options;
    m_state->check_options();
    m_state->file.open(path, std::ios::binary | std::ios::trunc);
    if (!m_state->file)
    {
        State::fail(std::format("the pack file '{}' could not be created", path.string()));
    }
    static constexpr std::array<std::byte, PACK_HEADER_BYTES> HEADER_SPACE{};
    m_state->write(HEADER_SPACE);
}

PackWriter::PackWriter(std::vector<std::byte>& memory,
                       PackWriterOptions options)
    : m_state{std::make_unique<State>()}
{
    m_state->options = options;
    m_state->check_options();
    memory.clear();
    m_state->memory = &memory;
    static constexpr std::array<std::byte, PACK_HEADER_BYTES> HEADER_SPACE{};
    m_state->write(HEADER_SPACE);
}

PackWriter::~PackWriter() = default;

void
PackWriter::add(const PackEntryDescription& entry)
{
    // The description checked, its path normalized and stored.
    State& state = *m_state;
    if (state.finished)
    {
        State::fail("add() after finish()");
    }
    if (!entry.guid || !entry.type.is_valid() || std::to_underlying(entry.compression) > std::to_underlying(CompressionKind::LZ4))
    {
        State::fail(std::format("entry {} has a nil GUID, no type or an unknown compression", entry.guid));
    }
    if (entry.dependencies.size() > MAXIMUM_ASSET_DEPENDENCIES)
    {
        State::fail(std::format("entry {} declares {} dependencies (at most {})", entry.guid, entry.dependencies.size(), MAXIMUM_ASSET_DEPENDENCIES));
    }
    for (const AssetDependency& dependency : entry.dependencies)
    {
        if (!dependency.guid || (std::to_underlying(dependency.flags) & ~std::to_underlying(AssetDependencyFlag::HARD)) != 0
            || (dependency.guid == entry.guid && dependency.variant == entry.variant))
        {
            State::fail(std::format("entry {} has a dependency with a nil GUID, unknown flags, or on itself", entry.guid));
        }
    }
    State::Entry record{.guid = entry.guid, .variant = entry.variant, .type = entry.type, .version = entry.version, .size = entry.bytes.size(),
                        .prefetch_bytes = entry.prefetch_bytes, .dependencies = {entry.dependencies.begin(), entry.dependencies.end()}};
    if (!entry.path.empty())
    {
        const std::expected<std::string, PathProblem> normalized = normalize_path(entry.path);
        if (!normalized)
        {
            State::fail(std::format("entry {}: the path '{}' is refused ({})", entry.guid, entry.path, to_string(normalized.error())));
        }
        record.path = static_cast<std::uint32_t>(state.paths.size());
        record.path_hash = path_hash(*normalized);
        const auto length = static_cast<std::uint16_t>(normalized->size());
        state.paths.push_back(static_cast<std::byte>(length & 0xFFU));
        state.paths.push_back(static_cast<std::byte>(length >> 8U));
        const auto characters = std::as_bytes(std::span{normalized->data(), normalized->size()});
        state.paths.insert(state.paths.end(), characters.begin(), characters.end());
    }

    // Its chunks, each compressed alone (stored when it does not shrink), from an aligned start.
    state.pad(state.options.entry_alignment);
    record.first_chunk = static_cast<std::uint32_t>(state.chunks.size());
    for (std::size_t first = 0; first < entry.bytes.size(); first += state.options.chunk_bytes)
    {
        const std::span<const std::byte> piece = entry.bytes.subspan(first, std::min<std::size_t>(state.options.chunk_bytes, entry.bytes.size() - first));
        std::span<const std::byte> stored = piece;
        CompressionKind compression = CompressionKind::NONE;
        if (entry.compression != CompressionKind::NONE)
        {
            state.scratch.resize(compress_bound(entry.compression, piece.size()));
            const std::size_t written = compress(entry.compression, entry.level, piece, state.scratch);
            if (written == 0)
            {
                State::fail(std::format("entry {}: a chunk could not be compressed with {}", entry.guid, to_string(entry.compression)));
            }
            if (written < piece.size())
            {
                stored = std::span<const std::byte>{state.scratch}.first(written);
                compression = entry.compression;
            }
        }
        state.chunks.push_back(PackChunk{.offset = state.position,
                                         .stored_bytes = static_cast<std::uint32_t>(stored.size()),
                                         .bytes = static_cast<std::uint32_t>(piece.size()),
                                         .checksum = xxh3_64(stored),
                                         .compression = compression});
        state.write(stored);
        state.stored_bytes += stored.size();
    }
    record.chunk_count = static_cast<std::uint32_t>(state.chunks.size()) - record.first_chunk;
    state.input_bytes += entry.bytes.size();
    state.entries.push_back(record);
}

auto
PackWriter::finish() -> PackWriteSummary
{
    State& state = *m_state;
    if (state.finished)
    {
        State::fail("finish() called twice");
    }
    state.finished = true;

    // Entries sorted by key; a key given twice refused.
    std::vector<State::Entry> entries = state.entries;
    std::ranges::sort(entries, [](const State::Entry& left, const State::Entry& right)
                      { return std::tuple{left.guid, left.variant} < std::tuple{right.guid, right.variant}; });
    std::vector<std::string> duplicates;
    for (std::size_t index = 1; index < entries.size(); ++index)
    {
        if (entries[index].guid == entries[index - 1].guid && entries[index].variant == entries[index - 1].variant)
        {
            duplicates.push_back(std::format("{} (variant {}) is added twice", entries[index].guid, entries[index].variant));
        }
    }
    if (!duplicates.empty())
    {
        throw AssetManagerError({.subsystem = AssetSubsystem::STORAGE,
                                 .operation = "PackWriter::finish",
                                 .problems = std::move(duplicates),
                                 .suggestion = "add each GUID and variant once"});
    }

    // The sections, each 64-aligned after the section table: entries, chunks, paths, path index, then — when an entry
    // declares any — dependencies and their ranges (a pack without them keeps its four sections).
    std::vector<std::pair<std::uint64_t, std::uint32_t>> index;
    for (std::uint32_t entry = 0; entry < entries.size(); ++entry)
    {
        if (entries[entry].path != NO_PACK_PATH)
        {
            index.emplace_back(entries[entry].path_hash, entry);
        }
    }
    std::ranges::sort(index);
    std::uint64_t dependency_total = 0;
    for (const State::Entry& entry : entries)
    {
        dependency_total += entry.dependencies.size();
    }
    const std::uint32_t SECTIONS = dependency_total > 0 ? 6 : 4;
    const auto align = [](std::uint64_t value) { return (value + PACK_METADATA_ALIGNMENT - 1) / PACK_METADATA_ALIGNMENT * PACK_METADATA_ALIGNMENT; };
    const std::uint64_t entries_offset = align(std::uint64_t{SECTIONS} * PACK_SECTION_RECORD_BYTES);
    const std::uint64_t entries_size = entries.size() * std::uint64_t{PACK_ENTRY_RECORD_BYTES};
    const std::uint64_t chunks_offset = align(entries_offset + entries_size);
    const std::uint64_t chunks_size = state.chunks.size() * std::uint64_t{PACK_CHUNK_RECORD_BYTES};
    const std::uint64_t paths_offset = align(chunks_offset + chunks_size);
    const std::uint64_t paths_size = state.paths.size();
    const std::uint64_t index_offset = align(paths_offset + paths_size);
    const std::uint64_t index_size = index.size() * std::uint64_t{PACK_PATH_INDEX_RECORD_BYTES};
    const std::uint64_t dependencies_offset = align(index_offset + index_size);
    const std::uint64_t dependencies_size = dependency_total * PACK_DEPENDENCY_RECORD_BYTES;
    const std::uint64_t ranges_offset = align(dependencies_offset + dependencies_size);
    const std::uint64_t ranges_size = dependency_total > 0 ? entries.size() * std::uint64_t{PACK_DEPENDENCY_RANGE_RECORD_BYTES} : 0;
    std::vector<std::byte> metadata(static_cast<std::size_t>(dependency_total > 0 ? ranges_offset + ranges_size : index_offset + index_size));
    const std::array<std::tuple<PackSection, std::uint64_t, std::uint64_t, std::uint64_t>, 6> sections{
        std::tuple{PackSection::ENTRIES, entries_offset, entries_size, std::uint64_t{entries.size()}},
        std::tuple{PackSection::CHUNKS, chunks_offset, chunks_size, std::uint64_t{state.chunks.size()}},
        std::tuple{PackSection::PATHS, paths_offset, paths_size, std::uint64_t{0}},
        std::tuple{PackSection::PATH_INDEX, index_offset, index_size, std::uint64_t{index.size()}},
        std::tuple{PackSection::DEPENDENCIES, dependencies_offset, dependencies_size, dependency_total},
        std::tuple{PackSection::DEPENDENCY_RANGES, ranges_offset, ranges_size, std::uint64_t{dependency_total > 0 ? entries.size() : 0}},
    };
    for (std::size_t section = 0; section < SECTIONS; ++section)
    {
        const auto [kind, offset, size, count] = sections[section];
        const std::span<std::byte> record = std::span{metadata}.subspan(section * PACK_SECTION_RECORD_BYTES, PACK_SECTION_RECORD_BYTES);
        store<std::uint32_t>(record, SECTION_KIND, std::to_underlying(kind));
        // Paths, the path index and dependencies are optional for readers (older readers load the pack without them).
        store<std::uint32_t>(record, SECTION_FLAGS,
                             std::to_underlying(kind == PackSection::ENTRIES || kind == PackSection::CHUNKS ? PackSectionFlag::REQUIRED : PackSectionFlag::NONE));
        store<std::uint64_t>(record, SECTION_OFFSET, offset);
        store<std::uint64_t>(record, SECTION_SIZE, size);
        store<std::uint64_t>(record, SECTION_COUNT, count);
    }
    for (std::size_t entry = 0; entry < entries.size(); ++entry)
    {
        const State::Entry& written = entries[entry];
        const std::span<std::byte> record = std::span{metadata}.subspan(static_cast<std::size_t>(entries_offset) + entry * PACK_ENTRY_RECORD_BYTES, PACK_ENTRY_RECORD_BYTES);
        store<std::uint64_t>(record, ENTRY_GUID_HIGH, written.guid.high());
        store<std::uint64_t>(record, ENTRY_GUID_LOW, written.guid.low());
        store<std::uint32_t>(record, ENTRY_VARIANT, written.variant);
        store<std::uint32_t>(record, ENTRY_FLAGS, 0);
        store<std::uint64_t>(record, ENTRY_TYPE, written.type.value());
        store<std::uint16_t>(record, ENTRY_VERSION, written.version);
        store<std::uint32_t>(record, ENTRY_FIRST_CHUNK, written.first_chunk);
        store<std::uint32_t>(record, ENTRY_CHUNK_COUNT, written.chunk_count);
        store<std::uint32_t>(record, ENTRY_PATH, written.path);
        store<std::uint64_t>(record, ENTRY_SIZE, written.size);
        store<std::uint64_t>(record, ENTRY_PREFETCH, written.prefetch_bytes);
    }
    for (std::size_t chunk = 0; chunk < state.chunks.size(); ++chunk)
    {
        const PackChunk& written = state.chunks[chunk];
        const std::span<std::byte> record = std::span{metadata}.subspan(static_cast<std::size_t>(chunks_offset) + chunk * PACK_CHUNK_RECORD_BYTES, PACK_CHUNK_RECORD_BYTES);
        store<std::uint64_t>(record, CHUNK_OFFSET, written.offset);
        store<std::uint32_t>(record, CHUNK_STORED, written.stored_bytes);
        store<std::uint32_t>(record, CHUNK_BYTES, written.bytes);
        store<std::uint64_t>(record, CHUNK_CHECKSUM, written.checksum);
        record[CHUNK_COMPRESSION] = static_cast<std::byte>(std::to_underlying(written.compression));
    }
    std::ranges::copy(state.paths, metadata.begin() + static_cast<std::ptrdiff_t>(paths_offset));
    for (std::size_t record = 0; record < index.size(); ++record)
    {
        const std::span<std::byte> bytes = std::span{metadata}.subspan(static_cast<std::size_t>(index_offset) + record * PACK_PATH_INDEX_RECORD_BYTES, PACK_PATH_INDEX_RECORD_BYTES);
        store<std::uint64_t>(bytes, PATH_HASH, index[record].first);
        store<std::uint32_t>(bytes, PATH_ENTRY, index[record].second);
    }
    std::uint32_t next_dependency = 0;
    for (std::size_t entry = 0; entry < entries.size() && dependency_total > 0; ++entry)
    {
        const std::span<std::byte> range = std::span{metadata}.subspan(static_cast<std::size_t>(ranges_offset) + entry * PACK_DEPENDENCY_RANGE_RECORD_BYTES,
                                                                       PACK_DEPENDENCY_RANGE_RECORD_BYTES);
        store<std::uint32_t>(range, RANGE_FIRST, next_dependency);
        store<std::uint32_t>(range, RANGE_COUNT, static_cast<std::uint32_t>(entries[entry].dependencies.size()));
        for (const AssetDependency& dependency : entries[entry].dependencies)
        {
            const std::span<std::byte> record = std::span{metadata}.subspan(static_cast<std::size_t>(dependencies_offset) + std::size_t{next_dependency} * PACK_DEPENDENCY_RECORD_BYTES,
                                                                            PACK_DEPENDENCY_RECORD_BYTES);
            store<std::uint64_t>(record, DEPENDENCY_GUID_HIGH, dependency.guid.high());
            store<std::uint64_t>(record, DEPENDENCY_GUID_LOW, dependency.guid.low());
            store<std::uint32_t>(record, DEPENDENCY_VARIANT, dependency.variant);
            store<std::uint32_t>(record, DEPENDENCY_FLAGS, std::to_underlying(dependency.flags));
            ++next_dependency;
        }
    }

    // Metadata after the data, 64-aligned; then the header, whose checksum covers it.
    state.pad(PACK_METADATA_ALIGNMENT);
    const std::uint64_t metadata_offset = state.position;
    state.write(metadata);
    std::array<std::byte, PACK_HEADER_BYTES> header{};
    for (std::size_t index_byte = 0; index_byte < PACK_MAGIC.size(); ++index_byte)
    {
        header[index_byte] = static_cast<std::byte>(PACK_MAGIC[index_byte]);
    }
    store<std::uint16_t>(header, HEADER_VERSION_MAJOR, PACK_VERSION_MAJOR);
    store<std::uint16_t>(header, HEADER_VERSION_MINOR, PACK_VERSION_MINOR);
    store<std::uint32_t>(header, HEADER_ENDIANNESS, PACK_ENDIANNESS_TAG);
    store<std::uint64_t>(header, HEADER_FILE_SIZE, state.position);
    store<std::uint64_t>(header, HEADER_METADATA_OFFSET, metadata_offset);
    store<std::uint64_t>(header, HEADER_METADATA_SIZE, metadata.size());
    store<std::uint32_t>(header, HEADER_SECTION_COUNT, SECTIONS);
    store<std::uint32_t>(header, HEADER_FLAGS, 0);
    store<std::uint64_t>(header, HEADER_METADATA_CHECKSUM, xxh3_64(metadata));
    store<std::uint64_t>(header, HEADER_CHECKSUM, xxh3_64(std::span{header}.first(HEADER_CHECKSUM)));
    if (state.memory != nullptr)
    {
        std::ranges::copy(header, state.memory->begin());
    }
    else
    {
        state.file.seekp(0);
        state.file.write(reinterpret_cast<const char*>(header.data()), header.size());
        state.file.close();
        if (!state.file)
        {
            State::fail("the pack's header could not be written");
        }
    }
    return PackWriteSummary{.bytes = state.position,
                            .entries = static_cast<std::uint32_t>(entries.size()),
                            .chunks = static_cast<std::uint32_t>(state.chunks.size()),
                            .input_bytes = state.input_bytes,
                            .stored_bytes = state.stored_bytes};
}

} // namespace gfx::assets
