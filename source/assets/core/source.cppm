/// @file source.cppm
/// @brief Where cooked bytes come from (AssetSource), and GUID redirects.
///
/// The manager asks its source to *locate* an asset when it is requested (on the requesting thread: cheap, a lookup in the
/// source's table of contents, without locks for packs) and to *read* it (on a worker: the bytes, valid until release()).
/// A source numbers its assets (SourceLocation::entry: dense, stable while the manager lives, one per GUID and variant):
/// the manager deduplicates requests by entry, keeping one slot word per entry.
///
/// **Asynchronous fetching** (optional: fetches_asynchronously()): the manager's IO stage — one thread — submits fetches
/// in batches (submit_fetches(): the source sorts and merges them into reads) and collects their completions
/// (wait_fetches()); a decoding worker then gets the bytes (expand(): checked, decompressed) and gives them back
/// (release_fetch()). Sources without it are read by the decoding workers themselves (read()).
///
/// **Dependencies**: what an asset needs (dependencies(): a material's textures and shader, hard; finer levels of
/// detail, soft), declared by the cooked data; the manager requests them when it starts loading the asset.
///
/// MemoryAssetSource holds assets in memory (injectable failures and latency, synchronous or asynchronous; tests and
/// tools); the storage layer's PackAssetSource reads packs through a virtual filesystem.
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

/// @brief Something an asset needs: another asset, awaited (HARD) or not.
struct AssetDependency
{
    AssetGuid guid{};                                      ///< The asset needed.
    std::uint32_t variant = 0;                             ///< Its variant.
    AssetDependencyFlag flags = AssetDependencyFlag::HARD; ///< HARD: the asset is READY only once this one is.

    [[nodiscard]] constexpr auto operator==(const AssetDependency&) const noexcept -> bool = default;
};

/// @brief A fetch the manager asks of an asynchronous source.
struct FetchRequest
{
    AssetKey key{};            ///< The asset.
    SourceLocation location{}; ///< Where locate() found it.
    std::uint64_t tag = 0;     ///< The manager's, given back with the completion.
    std::uint64_t token = 0;   ///< The source's (written by submit_fetches() for accepted fetches; expand() and
                               ///< release_fetch() receive the request back with it).
};

/// @brief A finished fetch.
struct FetchCompletion
{
    std::uint64_t tag = 0; ///< The request's tag.
    AssetError error{};    ///< NONE, or why it failed (no expand() then, no release_fetch()).
};

/// @brief Gives the manager cooked bytes (see the file's description). locate(), read() and dependencies() may be called
///        from several threads at once.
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

    /// @brief Writes what @p key needs into @p dependencies (as many as fit; MAXIMUM_ASSET_DEPENDENCIES always do): how many
    ///        it declares. By default none.
    virtual auto dependencies(const AssetKey& key,
                              const SourceLocation& location,
                              std::span<AssetDependency> dependencies) const noexcept -> std::uint32_t;

    /// @brief Whether the manager fetches through submit_fetches() and wait_fetches() (one thread drives them) rather than
    ///        read() on decoding workers. By default false.
    [[nodiscard]] virtual auto fetches_asynchronously() const noexcept -> bool;

    /// @brief Starts fetches, sorted and merged as the source sees fit, writing each accepted request's token: how many of
    ///        @p requests were accepted (a prefix; the rest are submitted again later). The driving thread.
    [[nodiscard]] virtual auto submit_fetches(std::span<FetchRequest> requests) noexcept -> std::size_t;

    /// @brief Waits up to @p timeout (0: does not wait) for fetches to complete and takes at most completions.size(): how
    ///        many were written. The driving thread.
    [[nodiscard]] virtual auto wait_fetches(std::span<FetchCompletion> completions,
                                            std::chrono::microseconds timeout) noexcept -> std::size_t;

    /// @brief The bytes of a fetch that completed without error (checked, decompressed), valid until release_fetch(). Any
    ///        thread (a decoding worker), once per fetch.
    [[nodiscard]] virtual auto expand(const FetchRequest& request) noexcept -> std::expected<std::span<const std::byte>, AssetError>;

    /// @brief The manager is done with a fetch that completed without error (after expand(), whatever it returned). Any
    ///        thread.
    virtual void release_fetch(const FetchRequest& request) noexcept;

    /// @brief Fetches submitted whose completion was not taken yet.
    [[nodiscard]] virtual auto fetches_in_flight() const noexcept -> std::uint32_t;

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

    /// @brief Adds (or replaces) @p key: @p bytes copied, cooked type @p type, format @p version, what it needs. A key keeps
    ///        its entry number when replaced or removed and added again.
    void add(const AssetKey& key,
             AssetTypeId type,
             std::span<const std::byte> bytes,
             std::uint16_t version = 0,
             std::span<const AssetDependency> dependencies = {});

    /// @brief Adds (or replaces) @p key as an asset of type @p Type.
    template<AssetType Type>
    void add(const AssetKey& key,
             std::span<const std::byte> bytes,
             std::uint16_t version = 0,
             std::span<const AssetDependency> dependencies = {})
    {
        add(key, asset_type_id<Type>(), bytes, version, dependencies);
    }

    /// @brief Serves fetches asynchronously (@p asynchronous true), each completing @p latency after its submission, at
    ///        most @p capacity in flight; or through read() (false, the default). Before the manager is made.
    void set_asynchronous(bool asynchronous,
                          std::chrono::microseconds latency = std::chrono::microseconds{0},
                          std::uint32_t capacity = 256);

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

    auto dependencies(const AssetKey& key,
                      const SourceLocation& location,
                      std::span<AssetDependency> dependencies) const noexcept -> std::uint32_t override;

    [[nodiscard]] auto fetches_asynchronously() const noexcept -> bool override;

    [[nodiscard]] auto submit_fetches(std::span<FetchRequest> requests) noexcept -> std::size_t override;

    [[nodiscard]] auto wait_fetches(std::span<FetchCompletion> completions,
                                    std::chrono::microseconds timeout) noexcept -> std::size_t override;

    [[nodiscard]] auto expand(const FetchRequest& request) noexcept -> std::expected<std::span<const std::byte>, AssetError> override;

    [[nodiscard]] auto fetches_in_flight() const noexcept -> std::uint32_t override;

private:
    struct Entry
    {
        SourceLocation location{};
        std::vector<std::byte> bytes{};
        std::vector<AssetDependency> dependencies{};
        std::atomic<std::uint32_t> failures{0};
        AssetErrorCode failure_code = AssetErrorCode::READ_FAILED;
    };

    /// A fetch in flight (asynchronous mode).
    struct Fetch
    {
        std::uint64_t tag = 0;
        std::chrono::steady_clock::time_point due{};
    };

    /// The bytes of @p key, or the injected failure it consumes.
    [[nodiscard]] auto take(const AssetKey& key) noexcept -> std::expected<std::span<const std::byte>, AssetError>;

private:
    mutable SharedMutex m_mutex{};
    std::map<AssetKey, std::unique_ptr<Entry>> m_entries{};
    std::map<AssetKey, std::uint32_t> m_numbers{};
    std::atomic<std::int64_t> m_delay_microseconds{0};
    mutable std::atomic<std::uint64_t> m_reads{0};
    bool m_asynchronous = false;
    std::chrono::microseconds m_latency{0};
    std::uint32_t m_capacity = 0;
    std::vector<Fetch> m_fetches{};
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
