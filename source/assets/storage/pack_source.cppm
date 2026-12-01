/// @file pack_source.cppm
/// @brief PackAssetSource: the asset manager's source over a virtual filesystem — locate() is a lock-free lookup of the
///        winning mount (its entry number deduplicates requests), dependencies() reads the pack's dependency ranges.
///
/// **Asynchronous** (the default): the manager's IO stage submits fetches in batches; each batch's entries are located,
/// sorted by pack and offset and merged into reads (plan_reads(): neighbors within the gap, reads up to the size limit) into
/// pooled aligned staging buffers, submitted to the filesystem's IO backend (unbuffered for unbuffered packs); a read's
/// completion completes every fetch it covers. A decoding worker then expand()s its fetch: entries stored uncompressed are
/// checked and handed over in place (no copy), the others checked and decompressed into memory of the worker's own (grown to
/// the largest entry it expanded, then reused). Mapped packs are not read: their fetches complete at once. Staging buffers
/// (powers of two from 64 KiB) are kept for reuse: after a warm-up nothing is allocated.
///
/// **Synchronous** (PackAssetSourceDescription::asynchronous false): read() stages the entry's stored chunks with one
/// positional read and decompresses them on the reading thread.
///
/// The IO backend's queue belongs to one driver: one asynchronous PackAssetSource per backend (per filesystem).
export module gfx.assets.storage:pack_source;

import std;
import gfx.assets.enums;
import gfx.assets.errors;
import gfx.assets.core;
import :io;
import :filesystem;

export namespace gfx::assets
{

/// @brief How a PackAssetSource reads.
struct PackAssetSourceDescription
{
    bool asynchronous = true;                                   ///< Fetches through the manager's IO stage (else read()).
    std::uint32_t fetch_capacity = 256;                         ///< Fetches at once (submitted, not yet released).
    std::uint64_t merge_gap = DEFAULT_READ_COALESCING_GAP;      ///< Largest gap between two entries read together.
    std::uint64_t maximum_merged_read = DEFAULT_MAXIMUM_MERGED_READ; ///< Largest read made by merging entries.
};

/// @brief What a PackAssetSource did.
struct PackAssetSourceStatistics
{
    std::uint64_t entries = 0;          ///< Entries delivered (read() or expand()).
    std::uint64_t bytes = 0;            ///< Their bytes, uncompressed.
    std::uint64_t reads = 0;            ///< Reads submitted (asynchronous: after merging).
    std::uint64_t bytes_read = 0;       ///< Bytes those reads asked for (alignment and gaps included).
    std::uint64_t merged_entries = 0;   ///< Entries read by a read covering another entry too.
    std::uint64_t in_place = 0;         ///< Entries handed over in their staging buffer (stored uncompressed).
    std::uint64_t failures = 0;         ///< Fetches that completed with an error.
    std::uint32_t staging_buffers = 0;  ///< Staging buffers allocated (kept for reuse).
    std::uint64_t staging_bytes = 0;    ///< Their bytes.
};

/// @brief An AssetSource over a VirtualFilesystem.
class PackAssetSource final : public AssetSource
{
public:
    /// @param filesystem Where assets are found (outlives the source).
    explicit PackAssetSource(VirtualFilesystem& filesystem,
                             PackAssetSourceDescription description = {});
    ~PackAssetSource() override;

    PackAssetSource(const PackAssetSource&) = delete;
    auto operator=(const PackAssetSource&) -> PackAssetSource& = delete;

    [[nodiscard]] auto locate(const AssetKey& key) const noexcept -> std::expected<SourceLocation, AssetError> override;

    [[nodiscard]] auto read(const AssetKey& key,
                            const SourceLocation& location) noexcept -> std::expected<std::span<const std::byte>, AssetError> override;

    auto dependencies(const AssetKey& key,
                      const SourceLocation& location,
                      std::span<AssetDependency> dependencies) const noexcept -> std::uint32_t override;

    [[nodiscard]] auto fetches_asynchronously() const noexcept -> bool override;

    [[nodiscard]] auto submit_fetches(std::span<FetchRequest> requests) noexcept -> std::size_t override;

    [[nodiscard]] auto wait_fetches(std::span<FetchCompletion> completions,
                                    std::chrono::microseconds timeout) noexcept -> std::size_t override;

    [[nodiscard]] auto expand(const FetchRequest& request) noexcept -> std::expected<std::span<const std::byte>, AssetError> override;

    void release_fetch(const FetchRequest& request) noexcept override;

    [[nodiscard]] auto fetches_in_flight() const noexcept -> std::uint32_t override;

    /// @brief Entries delivered so far.
    [[nodiscard]] auto reads() const noexcept -> std::uint64_t;

    /// @brief Bytes delivered so far (uncompressed).
    [[nodiscard]] auto bytes_read() const noexcept -> std::uint64_t;

    /// @brief What it did.
    [[nodiscard]] auto statistics() const noexcept -> PackAssetSourceStatistics;

private:
    struct State;

private:
    VirtualFilesystem* m_filesystem = nullptr;
    std::uint64_t m_identity = 0;
    std::unique_ptr<State> m_state;
};

} // namespace gfx::assets
