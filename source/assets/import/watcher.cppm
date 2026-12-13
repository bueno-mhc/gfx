/// @file watcher.cppm
/// @brief FileWatcher: which files under some directories changed (written, created, renamed, removed), each reported once
///        its changes settled — native notifications where the system has them (ReadDirectoryChangesW on Windows), scans of
///        the files' times and sizes elsewhere, and after notifications were lost. Hot reload watches sources with it.
///        A file whose stamp is racy (written so recently that a later write within the same tick of the file system's
///        clock keeps it: gfx::is_racy()) is compared by the XXH3 of its contents too, until its stamp is old enough.
///
/// @code
/// FileWatcher watcher{{.directories = {"assets"}}};
/// std::vector<std::string> changed;
/// watcher.poll(changed);   // each frame: never blocks
/// @endcode
export module gfx.assets.import:watcher;

import std;

export namespace gfx::assets
{

/// @brief What a FileWatcher watches, and how.
struct FileWatcherDescription
{
    std::vector<std::string> directories{};                ///< Directories watched with everything below them (UTF-8).
    std::chrono::milliseconds settle{100};                 ///< A file is reported once it did not change for this long
                                                           ///< (an editor still writing it).
    std::chrono::milliseconds scan_interval{500};          ///< How often directories without native notifications are scanned.
    bool native = true;                                    ///< Native notifications where available (false: scans only).
};

/// @brief What a FileWatcher did.
struct FileWatcherStatistics
{
    std::uint64_t notifications = 0; ///< Names the native notifications reported.
    std::uint64_t scans = 0;         ///< Scans of a directory tree.
    std::uint64_t lost = 0;          ///< Times native notifications were lost (a scan replaced them).
    std::uint64_t reported = 0;      ///< Changed files reported.
    std::uint64_t hashed = 0;        ///< Files whose contents were hashed: their stamps were racy (gfx::is_racy()).
    std::uint32_t files = 0;         ///< Files known under the directories.
    std::uint32_t native_watches = 0; ///< Directories watched natively.
};

/// @brief The watcher (see the file's description). One thread at a time.
class FileWatcher
{
public:
    /// @brief Starts watching (the files there now are the reference: nothing is reported for them).
    /// @throws InvalidUsageError when a directory does not exist.
    explicit FileWatcher(FileWatcherDescription description);
    ~FileWatcher();

    FileWatcher(const FileWatcher&) = delete;
    auto operator=(const FileWatcher&) -> FileWatcher& = delete;

    /// @brief Appends to @p changed the files that changed since the last call and settled (absolute, normalized, '/'
    ///        separators, UTF-8; sorted; each once): created, written or removed (renamed: both names). Never blocks.
    void poll(std::vector<std::string>& changed);

    /// @brief What it did.
    [[nodiscard]] auto statistics() const noexcept -> FileWatcherStatistics;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

/// @brief @p path absolute, normalized, with '/' separators, in UTF-8: how FileWatcher names files.
[[nodiscard]] auto watched_path(const std::filesystem::path& path) -> std::string;

} // namespace gfx::assets
