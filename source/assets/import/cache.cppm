/// @file cache.cppm
/// @brief The derived-data cache: cooked bytes stored by content address so that unchanged inputs are never cooked twice —
///        across builds, machines (a shared directory) and cookers running at once.
///
/// A key (derived_data_key()) is the XXH3-128 of everything a cook depends on before it runs: the source's bytes, the
/// importers that may read it (identifiers, versions, library versions: ImporterRegistry::fingerprint()), the settings
/// (settings_text()) and the variant. What a cook depends on that only the import finds out — included shader files — is
/// stored with the entry (paths and XXH3-128 of their contents) and checked by the cooker before it trusts a hit.
///
/// Entries live at `<directory>/<first two hexadecimal digits>/<32 digits>.gddc`: a header (magic "GDDC", version, counts,
/// the XXH3-128 of the payload), the dependencies, the bytes. They are written to a temporary file and renamed into place,
/// so a reader never sees a partial entry; a damaged entry is a miss (and is removed).
export module gfx.assets.import:cache;

import std;
import gfx.assets;

export namespace gfx::assets
{

/// @brief A file a cooked entry depends on, with the hash its contents had.
struct DerivedDataDependency
{
    std::string path{}; ///< The file (as the cooker's FileSource resolved it).
    Hash128 hash{};     ///< XXH3-128 of its contents.

    [[nodiscard]] auto operator==(const DerivedDataDependency&) const -> bool = default;
};

/// @brief A cached entry: cooked bytes and the files they depend on beyond the key.
struct DerivedData
{
    std::vector<std::byte> bytes{};                      ///< The cooked bytes.
    std::vector<DerivedDataDependency> dependencies{};   ///< The files read besides the source.

    [[nodiscard]] auto operator==(const DerivedData&) const -> bool = default;
};

/// @brief What a cache did.
struct DerivedDataStatistics
{
    std::uint64_t hits = 0;     ///< Entries found.
    std::uint64_t misses = 0;   ///< Keys without an entry (damaged entries included).
    std::uint64_t stores = 0;   ///< Entries written.
    std::uint64_t failures = 0; ///< Entries that could not be written (another writer's rename won, the disk refused).
    std::uint64_t damaged = 0;  ///< Entries found damaged (removed).
};

/// @brief The derived-data cache over a directory (see the file's description). Thread-safe.
class DerivedDataCache
{
public:
    /// @brief The cache in @p directory (made when missing).
    explicit DerivedDataCache(std::string directory);

    DerivedDataCache(const DerivedDataCache&) = delete;
    auto operator=(const DerivedDataCache&) -> DerivedDataCache& = delete;

    /// @brief The entry of @p key, or std::nullopt.
    [[nodiscard]] auto find(const Hash128& key) -> std::optional<DerivedData>;

    /// @brief Stores @p data under @p key (atomically); false when it could not be written.
    auto store(const Hash128& key,
               const DerivedData& data) -> bool;

    /// @brief What it did.
    [[nodiscard]] auto statistics() const noexcept -> DerivedDataStatistics;

    /// @brief Its directory.
    [[nodiscard]] auto directory() const noexcept -> std::string_view
    {
        return m_directory;
    }

    /// @brief The file of @p key's entry.
    [[nodiscard]] auto entry_path(const Hash128& key) const -> std::string;

private:
    std::string m_directory{};
    std::atomic<std::uint64_t> m_hits{0};
    std::atomic<std::uint64_t> m_misses{0};
    std::atomic<std::uint64_t> m_stores{0};
    std::atomic<std::uint64_t> m_failures{0};
    std::atomic<std::uint64_t> m_damaged{0};
    std::atomic<std::uint64_t> m_temporary{0};
};

/// @brief The key of a cook (see the file's description): @p source's bytes, @p importers (the candidates' fingerprint),
///        @p settings and @p variant.
[[nodiscard]] auto derived_data_key(std::span<const std::byte> source,
                                    std::string_view importers,
                                    std::string_view settings,
                                    std::string_view variant) -> Hash128;

/// @brief 32 hexadecimal digits of @p hash (high then low).
[[nodiscard]] auto hash_text(const Hash128& hash) -> std::string;

} // namespace gfx::assets
