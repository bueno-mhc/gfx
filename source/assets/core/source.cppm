/// @file source.cppm
/// @brief Where cooked bytes come from (AssetSource), and GUID redirects.
///
/// The manager asks its source to *locate* an asset when it is requested (on the requesting thread: cheap, a lookup in the
/// source's table of contents, without locks for packs) and to *read* it (on a worker: the bytes, valid until release()).
/// A source numbers its assets (SourceLocation::entry: dense, stable while the manager lives, one per GUID and variant):
/// the manager deduplicates requests by entry, keeping one slot word per entry.
/// AM0 provides MemoryAssetSource (assets held in memory, with injectable failures and latency for tests); AM1's storage
/// (virtual filesystem, packs, IO backends) implements the same interface.
export module gfx.assets.core:source;

import std;
import gfx.core.shared_mutex;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import :types;

export namespace gfx::assets
{

/// @brief Names a cooked asset: its GUID and the variant (platform, quality tier, language) wanted.
struct AssetKey
{
    AssetGuid guid{};          ///< The asset.
    std::uint32_t variant = 0; ///< The variant.

    [[nodiscard]] constexpr auto operator<=>(const AssetKey&) const noexcept = default;
};

/// @brief What a source knows of an asset before reading it.
struct SourceLocation
{
    AssetTypeId type{};         ///< Its cooked type id.
    std::uint16_t version = 0;  ///< Its cooked format version.
    std::uint64_t size = 0;     ///< Bytes read() will give.
    std::uint64_t position = 0; ///< Where it is in the source (a pack offset; the source's own meaning).
    std::uint32_t entry = NO_ASSET_INDEX; ///< Its number in the source (< MAXIMUM_ASSET_SOURCE_ENTRIES; NO_ASSET_INDEX: none,
                                          ///< requests of it are then not deduplicated).
};

/// @brief Gives the manager cooked bytes. locate() and read() may be called from several threads at once.
class AssetSource
{
public:
    virtual ~AssetSource() = default;

    /// @brief Where @p key is, or why it cannot be served (NOT_FOUND, ...). Cheap: a lookup, no IO.
    [[nodiscard]] virtual auto locate(const AssetKey& key) const noexcept -> std::expected<SourceLocation, AssetError> = 0;

    /// @brief The bytes of @p key at @p location (from locate()), valid until release(); or why they cannot be read.
    [[nodiscard]] virtual auto read(const AssetKey& key,
                                    const SourceLocation& location) noexcept -> std::expected<std::span<const std::byte>, AssetError> = 0;

    /// @brief The manager is done with the bytes read() gave for @p key (called once per successful read).
    virtual void release(const AssetKey& key,
                         const SourceLocation& location) noexcept;

protected:
    AssetSource() = default;
    AssetSource(const AssetSource&) = default;
    AssetSource(AssetSource&&) = default;
    auto operator=(const AssetSource&) -> AssetSource& = default;
    auto operator=(AssetSource&&) -> AssetSource& = default;
};

/// @brief A source holding assets in memory (tests, tools, assets made at run time), with failures and latency that tests
///        inject. Thread-safe: reads share a lock, changes take it alone.
class MemoryAssetSource final : public AssetSource
{
public:
    MemoryAssetSource();
    ~MemoryAssetSource() override;

    MemoryAssetSource(const MemoryAssetSource&) = delete;
    auto operator=(const MemoryAssetSource&) -> MemoryAssetSource& = delete;

    /// @brief Adds (or replaces) @p key: @p bytes copied, cooked type @p type, format @p version. A key keeps its entry
    ///        number when replaced or removed and added again.
    void add(const AssetKey& key,
             AssetTypeId type,
             std::span<const std::byte> bytes,
             std::uint16_t version = 0);

    /// @brief Adds (or replaces) @p key as an asset of type @p Type.
    template<AssetType Type>
    void add(const AssetKey& key,
             std::span<const std::byte> bytes,
             std::uint16_t version = 0)
    {
        add(key, asset_type_id<Type>(), bytes, version);
    }

    /// @brief Removes @p key; false when it was absent.
    auto remove(const AssetKey& key) -> bool;

    /// @brief The next @p count reads of @p key fail with @p code.
    void fail_reads(const AssetKey& key,
                    std::uint32_t count,
                    AssetErrorCode code = AssetErrorCode::READ_FAILED);

    /// @brief Every read waits @p delay first (injected latency).
    void set_read_delay(std::chrono::microseconds delay) noexcept;

    /// @brief Reads served so far (failed ones included).
    [[nodiscard]] auto reads() const noexcept -> std::uint64_t;

    /// @brief Assets held.
    [[nodiscard]] auto size() const -> std::size_t;

    [[nodiscard]] auto locate(const AssetKey& key) const noexcept -> std::expected<SourceLocation, AssetError> override;

    [[nodiscard]] auto read(const AssetKey& key,
                            const SourceLocation& location) noexcept -> std::expected<std::span<const std::byte>, AssetError> override;

private:
    struct Entry
    {
        SourceLocation location{};
        std::vector<std::byte> bytes{};
        std::atomic<std::uint32_t> failures{0};
        AssetErrorCode failure_code = AssetErrorCode::READ_FAILED;
    };

private:
    mutable SharedMutex m_mutex{};
    std::map<AssetKey, std::unique_ptr<Entry>> m_entries{};
    std::map<AssetKey, std::uint32_t> m_numbers{};
    std::atomic<std::int64_t> m_delay_microseconds{0};
    mutable std::atomic<std::uint64_t> m_reads{0};
};

/// @brief One GUID redirected to another (an asset renamed into another, or deleted and replaced).
struct AssetRedirect
{
    AssetGuid from{}; ///< The old GUID.
    AssetGuid to{};   ///< The GUID that replaces it.
};

/// @brief A table of GUID redirects: chains are followed at construction, so resolving is one binary search.
class AssetRedirects
{
public:
    /// @brief No redirect.
    AssetRedirects() = default;

    /// @brief Redirects @p redirects (each `from` once).
    /// @throws AssetManagerError naming every GUID redirected twice, every nil GUID and every cycle.
    explicit AssetRedirects(std::span<const AssetRedirect> redirects);

    /// @brief Where @p guid leads (itself when not redirected).
    [[nodiscard]] auto resolve(AssetGuid guid) const noexcept -> AssetGuid;

    /// @brief Redirects held.
    [[nodiscard]] auto size() const noexcept -> std::size_t;

    /// @brief Every redirect, sorted by `from`, each leading to its final GUID.
    [[nodiscard]] auto entries() const noexcept -> std::span<const AssetRedirect>;

private:
    std::vector<AssetRedirect> m_redirects{};
};

} // namespace gfx::assets
