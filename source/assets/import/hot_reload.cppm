/// @file hot_reload.cppm
/// @brief AssetHotReloader: development hot reload. It watches the sources (FileWatcher), recooks those a changed file
///        concerns (the source, its sidecar, a file its import read — a shader include, a glTF's buffers and images) with
///        an AssetCooker on a thread of its own, writes the assets whose cooked bytes changed into a patch pack, mounts it in
///        the VirtualFilesystem above the shipped packs and asks the AssetManager to reload them: each new version replaces
///        the old one behind the same handle once it is READY (AssetManager::reload()). A source that fails to cook leaves
///        its assets as they were. A new source's assets are found by requests made from then on; a reference whose request
///        failed before the source existed is reloaded by the application (AssetManager::reload(handle)).
///
/// The patch pack holds every asset patched so far (one mount replaces the previous one); patch packs are written to
/// HotReloadDescription::patch_directory, and those of earlier runs removed at construction. Applications link
/// gfx::asset_import for this in development builds only.
///
/// @code
/// AssetHotReloader reloader{{.cooker = {.root = "assets", .cache = &cache}, .filesystem = &filesystem, .manager = &manager,
///                            .sources = {"assets"}, .patch_directory = "build/hot_reload"}};
/// // each frame, on the manager's owning thread:
/// const HotReloadReport report = reloader.poll();
/// manager.pump(frame);   // reloads finish in later pumps (manager.reloads())
/// @endcode
export module gfx.assets.import:hot_reload;

import std;
import gfx.assets;
import :context;
import :cooker;
import :watcher;

export namespace gfx::assets
{

/// @brief What a hot reloader watches and where it puts what it cooks.
struct HotReloadDescription
{
    CookerDescription cooker{};              ///< How sources cook (as gfx_asset_cooker would: root, cache, search directories).
    VirtualFilesystem* filesystem = nullptr; ///< Where patch packs are mounted (the one the manager's PackAssetSource reads).
    AssetManager* manager = nullptr;         ///< Reloads what changed (nullptr: the caller does, from the reports).
    std::vector<std::string> sources{};      ///< Source files, or directories walked for files with a sidecar (new ones found
                                             ///< as they appear).
    std::vector<std::string> watched{};      ///< More directories watched (the sources' and the search directories always are).
    std::string patch_directory{};           ///< Where patch packs are written (made when missing; required).
    std::int32_t patch_priority = 1'000'000; ///< Their mount priority (above the shipped packs).
    bool background = true;                  ///< Cook on a thread of its own (false: in the constructor and in poll()).
    FileWatcherDescription watcher{};        ///< How files are watched (its directories are added to).
};

/// @brief A source that did not cook.
struct HotReloadFailure
{
    std::string source{}; ///< The source (or the patch pack, when it could not be written or mounted).
    ImportError error{};  ///< Why.
};

/// @brief What one poll() saw end.
struct HotReloadReport
{
    std::vector<AssetKey> changed{};           ///< Assets whose cooked bytes changed: served by the patch pack now.
    std::vector<AssetKey> added{};             ///< Assets that did not exist (a new source, a scene's new part).
    std::vector<HotReloadFailure> failures{};  ///< Sources that did not cook (their assets stay as they were).
    std::uint32_t reloads = 0;                 ///< Reloads the manager started for them.
    std::uint32_t sources_cooked = 0;          ///< Sources cooked.

    /// @brief Whether nothing ended.
    [[nodiscard]] auto empty() const noexcept -> bool
    {
        return changed.empty() && added.empty() && failures.empty() && sources_cooked == 0;
    }
};

/// @brief What a hot reloader did.
struct HotReloadStatistics
{
    std::uint64_t files_changed = 0;   ///< Changed files the watcher reported.
    std::uint64_t sources_cooked = 0;  ///< Sources cooked after a change (the first cook of every source excepted).
    std::uint64_t failures = 0;        ///< Sources that did not cook.
    std::uint64_t assets_changed = 0;  ///< Assets whose cooked bytes changed.
    std::uint64_t assets_added = 0;    ///< Assets that appeared.
    std::uint64_t patches = 0;         ///< Patch packs mounted.
    std::uint64_t reloads = 0;         ///< Reloads started in the manager.
    std::uint32_t sources = 0;         ///< Sources known.
};

/// @brief The hot reloader (see the file's description). poll() and the destructor on one thread (the manager's owning
///        thread when it reloads).
class AssetHotReloader
{
public:
    /// @brief Starts watching and cooks every source once (the reference later cooks are compared with), through the
    ///        derived-data cache: in the background, or here.
    /// @throws InvalidUsageError without a filesystem or patch directory, or for a source or directory that does not exist.
    explicit AssetHotReloader(HotReloadDescription description);

    /// @brief Stops watching; a cook in progress finishes first.
    ~AssetHotReloader();

    AssetHotReloader(const AssetHotReloader&) = delete;
    auto operator=(const AssetHotReloader&) -> AssetHotReloader& = delete;

    /// @brief Takes what changed, hands the sources it concerns to the cooker, and when a cook ended: mounts its patch pack
    ///        and starts the reloads. Never waits for a cook in the background.
    [[nodiscard]] auto poll() -> HotReloadReport;

    /// @brief Whether the cooker works (or sources wait for it).
    [[nodiscard]] auto busy() const noexcept -> bool;

    /// @brief Whether the first cook of every source ended (changes before that are cooked after it).
    [[nodiscard]] auto ready() const noexcept -> bool;

    /// @brief What it did.
    [[nodiscard]] auto statistics() const noexcept -> HotReloadStatistics;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace gfx::assets
