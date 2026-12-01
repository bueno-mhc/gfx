/// @file pack_source.cppm
/// @brief PackAssetSource: the asset manager's source over a virtual filesystem — locate() is a lock-free lookup of the
///        winning mount (its entry number deduplicates requests), read() stages the entry's stored chunks, checks and
///        decompresses them into memory of the reading thread's own (grown to the largest entry it read, then reused:
///        nothing allocated per read). AM2's pipeline moves the reads to the IO stage; here a decoding worker reads.
export module gfx.assets.storage:pack_source;

import std;
import gfx.assets.enums;
import gfx.assets.errors;
import gfx.assets.core;
import :filesystem;

export namespace gfx::assets
{

/// @brief An AssetSource over a VirtualFilesystem.
class PackAssetSource final : public AssetSource
{
public:
    /// @param filesystem Where assets are found (outlives the source).
    explicit PackAssetSource(VirtualFilesystem& filesystem);
    ~PackAssetSource() override;

    PackAssetSource(const PackAssetSource&) = delete;
    auto operator=(const PackAssetSource&) -> PackAssetSource& = delete;

    [[nodiscard]] auto locate(const AssetKey& key) const noexcept -> std::expected<SourceLocation, AssetError> override;

    [[nodiscard]] auto read(const AssetKey& key,
                            const SourceLocation& location) noexcept -> std::expected<std::span<const std::byte>, AssetError> override;

    /// @brief Entries read so far.
    [[nodiscard]] auto reads() const noexcept -> std::uint64_t;

    /// @brief Bytes delivered so far (uncompressed).
    [[nodiscard]] auto bytes_read() const noexcept -> std::uint64_t;

private:
    VirtualFilesystem* m_filesystem = nullptr;
    std::uint64_t m_identity = 0;
    std::atomic<std::uint64_t> m_reads{0};
    std::atomic<std::uint64_t> m_bytes{0};
};

} // namespace gfx::assets
