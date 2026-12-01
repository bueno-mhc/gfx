/// @file pack.cppm
/// @brief Asset packs (`.gfxpack`, docs/asset-formats.md): the cooked container every asset is read from.
///
/// A pack is a 64-byte header, then each entry's chunks (each entry starting at an aligned offset, in the order the writer
/// was given: streaming order), then the metadata (a section table and its sections: entries sorted by GUID and variant,
/// chunks, paths, a path index). Chunks are compressed independently (zstd, LZ4 or stored), checked by XXH3, so an entry
/// can be read in part and decompressed in parallel. Every offset is 64-bit and little-endian.
///
/// PackView validates a pack's header and metadata once — sizes, offsets, order, references, limits, checksums — so that
/// lookups and chunk ranges after that need no checks (validate once, then trust). A chunk's own bytes are checked when it
/// is read (decode_chunk()). Packs from untrusted sources (mods, downloads) are safe to open: a damaged one is refused with
/// the problem found.
export module gfx.assets.storage:pack;

import std;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.core;
import :codecs;
import :paths;

export namespace gfx::assets
{

/// @brief What a pack's header says.
struct PackHeader
{
    std::uint16_t version_major = 0;     ///< PACK_VERSION_MAJOR for readable packs.
    std::uint16_t version_minor = 0;     ///< Compatible additions.
    std::uint64_t file_size = 0;         ///< Bytes of the whole pack.
    std::uint64_t metadata_offset = 0;   ///< Where the metadata starts.
    std::uint64_t metadata_size = 0;     ///< Bytes of the metadata.
    std::uint32_t section_count = 0;     ///< Sections in the metadata's table.
    std::uint32_t flags = 0;             ///< Reserved (0).
    std::uint64_t metadata_checksum = 0; ///< XXH3 of the metadata.
};

/// @brief Why a pack was refused.
struct PackReadError
{
    PackProblem problem = PackProblem::TRUNCATED; ///< What is wrong.
    std::string_view detail{};                     ///< More (static text).
};

/// @brief An entry of a pack: one cooked asset.
struct PackEntry
{
    AssetGuid guid{};                ///< Its GUID.
    std::uint32_t variant = 0;       ///< Its variant.
    std::uint32_t flags = 0;         ///< Reserved (0).
    AssetTypeId type{};              ///< Its cooked type.
    std::uint16_t version = 0;       ///< Its cooked format version.
    std::uint64_t size = 0;          ///< Its bytes, uncompressed.
    std::uint32_t first_chunk = 0;   ///< Its first chunk.
    std::uint32_t chunk_count = 0;   ///< Its chunks.
    std::string_view path{};         ///< Its normalized source path (may be empty).
    std::uint64_t prefetch_bytes = 0; ///< A hint: bytes worth reading at once at its first request (0: all).
};

/// @brief A chunk of a pack: a piece of an entry, compressed alone.
struct PackChunk
{
    std::uint64_t offset = 0;                       ///< Where its stored bytes are in the pack.
    std::uint32_t stored_bytes = 0;                 ///< Its bytes in the pack.
    std::uint32_t bytes = 0;                        ///< Its bytes once decompressed.
    std::uint64_t checksum = 0;                     ///< XXH3 of its stored bytes.
    CompressionKind compression = CompressionKind::NONE; ///< How it is stored.
};

/// @brief A validated view of a pack's metadata (the memory it was parsed from must outlive it).
class PackView
{
public:
    /// @brief An empty view (no entry).
    PackView() = default;

    /// @brief Reads and checks a pack's header (the first PACK_HEADER_BYTES bytes): where its metadata is.
    [[nodiscard]] static auto read_header(std::span<const std::byte> header) noexcept -> std::expected<PackHeader, PackReadError>;

    /// @brief Validates @p metadata (the bytes at the header's metadata offset) against @p header.
    [[nodiscard]] static auto parse(std::span<const std::byte> header,
                                    std::span<const std::byte> metadata) noexcept -> std::expected<PackView, PackReadError>;

    /// @brief Validates a whole pack held in memory (a mapped file), its size included.
    [[nodiscard]] static auto parse(std::span<const std::byte> pack) noexcept -> std::expected<PackView, PackReadError>;

    /// @brief The header.
    [[nodiscard]] auto header() const noexcept -> const PackHeader&
    {
        return m_header;
    }

    /// @brief Entries.
    [[nodiscard]] auto entry_count() const noexcept -> std::uint32_t
    {
        return m_entry_count;
    }

    /// @brief Entry @p index (< entry_count()), in GUID then variant order.
    [[nodiscard]] auto entry(std::uint32_t index) const noexcept -> PackEntry;

    /// @brief Chunks.
    [[nodiscard]] auto chunk_count() const noexcept -> std::uint32_t
    {
        return m_chunk_count;
    }

    /// @brief Chunk @p index (< chunk_count()).
    [[nodiscard]] auto chunk(std::uint32_t index) const noexcept -> PackChunk;

    /// @brief The entry of @p key (binary search), if any.
    [[nodiscard]] auto find(const AssetKey& key) const noexcept -> std::optional<std::uint32_t>;

    /// @brief The entry whose normalized path is @p normalized (path index, then the path compared), if any.
    [[nodiscard]] auto find_path(std::string_view normalized) const noexcept -> std::optional<std::uint32_t>;

    /// @brief [first byte, end) of entry @p index's stored chunks in the pack (its chunks are contiguous).
    [[nodiscard]] auto data_range(std::uint32_t index) const noexcept -> std::pair<std::uint64_t, std::uint64_t>;

    /// @brief How many dependencies entry @p index declares (0 in a pack without dependency sections).
    [[nodiscard]] auto dependency_count(std::uint32_t index) const noexcept -> std::uint32_t;

    /// @brief Writes entry @p index's dependencies into @p dependencies (as many as fit): how many it declares.
    auto dependencies(std::uint32_t index,
                      std::span<AssetDependency> dependencies) const noexcept -> std::uint32_t;

private:
    PackHeader m_header{};
    std::span<const std::byte> m_entries{};
    std::span<const std::byte> m_chunks{};
    std::span<const std::byte> m_paths{};
    std::span<const std::byte> m_path_index{};
    std::span<const std::byte> m_dependencies{};
    std::span<const std::byte> m_dependency_ranges{};
    std::uint32_t m_entry_count = 0;
    std::uint32_t m_chunk_count = 0;
    std::uint32_t m_path_index_count = 0;
};

/// @brief Checks @p stored (a chunk's bytes as read: its size and XXH3) and decompresses it into @p destination (exactly
///        chunk.bytes): NONE on success, CORRUPT otherwise. Allocates nothing.
[[nodiscard]] auto decode_chunk(const PackChunk& chunk,
                                std::span<const std::byte> stored,
                                std::span<std::byte> destination) noexcept -> AssetErrorCode;

/// @brief An asset to write into a pack.
struct PackEntryDescription
{
    AssetGuid guid{};                                    ///< Its GUID (not nil).
    std::uint32_t variant = 0;                           ///< Its variant.
    AssetTypeId type{};                                  ///< Its cooked type (valid).
    std::uint16_t version = 0;                           ///< Its cooked format version.
    std::string_view path{};                             ///< Its source path (normalized by the writer; may be empty).
    CompressionKind compression = CompressionKind::ZSTD; ///< How its chunks are compressed (a chunk that does not shrink is stored).
    int level = 3;                                       ///< zstd 1–22; LZ4 0 fast or 1–12 high compression.
    std::span<const std::byte> bytes{};                  ///< Its cooked bytes.
    std::uint64_t prefetch_bytes = 0;                    ///< See PackEntry::prefetch_bytes.
    std::span<const AssetDependency> dependencies{};     ///< What it needs (at most MAXIMUM_ASSET_DEPENDENCIES; not itself).
};

/// @brief How a pack is written.
struct PackWriterOptions
{
    std::uint32_t chunk_bytes = DEFAULT_PACK_CHUNK_BYTES;         ///< Uncompressed bytes per chunk (≤ MAXIMUM_PACK_CHUNK_BYTES).
    std::uint32_t entry_alignment = DEFAULT_PACK_ENTRY_ALIGNMENT; ///< Alignment of each entry's first chunk (a power of two).
};

/// @brief What a finished pack holds.
struct PackWriteSummary
{
    std::uint64_t bytes = 0;        ///< Bytes of the pack.
    std::uint32_t entries = 0;      ///< Entries.
    std::uint32_t chunks = 0;       ///< Chunks.
    std::uint64_t input_bytes = 0;  ///< Bytes given.
    std::uint64_t stored_bytes = 0; ///< Bytes of the stored chunks.
};

/// @brief Writes a pack, entry after entry (in the order given: the streaming order), then its metadata at finish().
///        Identical input gives identical bytes.
class PackWriter
{
public:
    /// @brief Writes to the file @p path (created or truncated).
    /// @throws AssetManagerError when the options are invalid or the file cannot be written.
    explicit PackWriter(const std::filesystem::path& path,
                        PackWriterOptions options = {});

    /// @brief Writes into @p memory (replaced).
    explicit PackWriter(std::vector<std::byte>& memory,
                        PackWriterOptions options = {});

    PackWriter(const PackWriter&) = delete;
    auto operator=(const PackWriter&) -> PackWriter& = delete;
    ~PackWriter();

    /// @brief Adds an entry.
    /// @throws AssetManagerError for a nil GUID, an invalid type, a refused path, a chunk that cannot be compressed, an IO
    ///         failure, or a call after finish().
    void add(const PackEntryDescription& entry);

    /// @brief Writes the metadata and the header.
    /// @throws AssetManagerError naming every key added twice, or an IO failure.
    auto finish() -> PackWriteSummary;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace gfx::assets
