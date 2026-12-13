// FileWatcher: native notifications (directory_watch, a plain translation unit) or scans of the files' times and sizes,
// each change reported once it settled.
module;

#include "directory_watch.hpp"

module gfx.assets.import;

import std;
import gfx.core.file_stamp;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

using Clock = std::chrono::steady_clock;

/// What a scan or a notification knows of a file: its write time (the platform's finest unit) and size (gfx::FileStamp;
/// std::filesystem::last_write_time has whole seconds on MinGW, and a file written twice in a second looked unchanged) and,
/// while that stamp is racy (written too recently: a later write within the same tick of the file system's clock keeps it),
/// the XXH3 of its contents.
struct Known
{
    FileStamp stamp{};
    std::optional<std::uint64_t> content{};
};

/// Whether a file seen as @p before and now as @p after changed: its stamp moved, or both were hashed and differ.
[[nodiscard]] auto
changed(const Known& before,
        const Known& after) noexcept -> bool
{
    return before.stamp != after.stamp || (before.content && after.content && *before.content != *after.content);
}

[[nodiscard]] auto
utf8(const std::filesystem::path& path) -> std::string
{
    const std::u8string text = path.generic_u8string();
    return std::string{text.begin(), text.end()};
}

[[nodiscard]] auto
path_of(std::string_view text) -> std::filesystem::path
{
    return std::filesystem::path{std::u8string{text.begin(), text.end()}};
}

} // namespace

auto
watched_path(const std::filesystem::path& path) -> std::string
{
    std::error_code error;
    std::filesystem::path absolute = std::filesystem::absolute(path, error);
    if (error)
    {
        absolute = path;
    }
    std::string text = utf8(absolute.lexically_normal());
    while (text.size() > 1 && text.ends_with('/') && !text.ends_with(":/"))
    {
        text.pop_back();
    }
    return text;
}

struct FileWatcher::State
{
    struct Root
    {
        std::string path{};
        std::string prefix{};
        directory_watch::Watch* watch = nullptr;
        bool rescan = false;
        Clock::time_point scanned{};
    };

    FileWatcherDescription description{};
    std::vector<Root> roots{};
    std::unordered_map<std::string, Known> known{};
    std::map<std::string, Clock::time_point> unsettled{};
    std::vector<std::string> names{};
    std::vector<std::byte> contents{}; ///< A racy file's bytes, read to hash them (storage kept).
    FileWatcherStatistics statistics{};

    State() = default;
    State(const State&) = delete;
    auto operator=(const State&) -> State& = delete;

    ~State()
    {
        for (Root& root : roots)
        {
            directory_watch::close(root.watch);
        }
    }

    /// What is known of @p file now, its stamp read as @p stamp, seen as @p before (nullptr: not known): the stamp, and its
    /// contents' hash when the stamp is racy or was racy when last seen (a write after that look may have kept the stamp: the
    /// hashes tell). A hash is kept only while the stamp is racy.
    [[nodiscard]] auto observe(const std::filesystem::path& file,
                               FileStamp stamp,
                               const Known* before,
                               std::uint64_t file_now) -> std::pair<Known, bool>
    {
        Known seen{.stamp = stamp};
        const bool racy = is_racy(stamp, file_now);
        if (racy || (before != nullptr && before->content))
        {
            ++statistics.hashed;
            std::ifstream input{file, std::ios::binary};
            contents.resize(static_cast<std::size_t>(stamp.size));
            if (input && input.read(reinterpret_cast<char*>(contents.data()), static_cast<std::streamsize>(contents.size())))
            {
                seen.content = xxh3_64(contents);
            }
            else
            {
                // Unreadable now (being written, or gone): unlike any hash, so compared with one it counts as a change.
                seen.content = ~(before != nullptr && before->content ? *before->content : 0U);
            }
        }
        return {seen, racy};
    }

    /// Files below @p root now, compared with what was known (changes marked unsettled when @p report).
    void scan(Root& root,
              Clock::time_point now,
              bool report)
    {
        ++statistics.scans;
        const std::uint64_t file_now = file_stamp_now();
        std::unordered_map<std::string, Known> fresh;
        std::error_code error;
        std::filesystem::recursive_directory_iterator entry{path_of(root.path), std::filesystem::directory_options::skip_permission_denied, error};
        for (; !error && entry != std::filesystem::recursive_directory_iterator{}; entry.increment(error))
        {
            std::error_code file_error;
            if (!entry->is_regular_file(file_error))
            {
                continue;
            }
            if (const std::optional<FileStamp> stamp = file_stamp(entry->path()))
            {
                std::string path = watched_path(entry->path());
                const auto found = known.find(path);
                auto [seen, racy] = observe(entry->path(), *stamp, found != known.end() ? &found->second : nullptr, file_now);
                if (report && (found == known.end() || changed(found->second, seen)))
                {
                    unsettled[path] = now;
                }
                if (!racy)
                {
                    seen.content.reset();
                }
                fresh.emplace(std::move(path), seen);
            }
        }
        for (auto found = known.begin(); found != known.end();)
        {
            if (found->first.starts_with(root.prefix) && !fresh.contains(found->first))
            {
                if (report)
                {
                    unsettled[found->first] = now;
                }
                found = known.erase(found);
                continue;
            }
            ++found;
        }
        for (auto& [path, file] : fresh)
        {
            known[path] = file;
        }
        root.scanned = now;
    }

    /// A name a native notification reported below @p root.
    void notified(Root& root,
                  std::string_view name,
                  Clock::time_point now)
    {
        ++statistics.notifications;
        std::string path = root.prefix;
        for (const char character : name)
        {
            path.push_back(character == '\\' ? '/' : character);
        }
        path = watched_path(path_of(path));
        std::error_code error;
        const std::filesystem::path file = path_of(path);
        const std::filesystem::file_status status = std::filesystem::status(file, error);
        if (std::filesystem::is_directory(status))
        {
            // A directory made, renamed or removed: its files are found by a scan.
            root.rescan = true;
            return;
        }
        if (std::filesystem::is_regular_file(status))
        {
            const auto found = known.find(path);
            auto [seen, racy] = observe(file, file_stamp(file).value_or(FileStamp{}), found != known.end() ? &found->second : nullptr, file_stamp_now());
            const bool seen_before = found != known.end() && !changed(found->second, seen) && !unsettled.contains(path);
            if (!racy)
            {
                seen.content.reset();
            }
            known[path] = seen;
            if (seen_before)
            {
                return; // a notification for a change already seen
            }
            unsettled[path] = now;
            return;
        }

        // Gone: a file removed or renamed away (reported), or a directory holding known files (a scan finds them).
        if (known.erase(path) > 0)
        {
            unsettled[path] = now;
            return;
        }
        const std::string below = path + '/';
        if (std::ranges::any_of(known, [&](const auto& entry) { return entry.first.starts_with(below); }))
        {
            root.rescan = true;
        }
    }
};

FileWatcher::FileWatcher(FileWatcherDescription description)
    : m_state{std::make_unique<State>()}
{
    State& state = *m_state;
    state.description = std::move(description);
    std::vector<std::string> problems;
    for (const std::string& directory : state.description.directories)
    {
        std::error_code error;
        if (!std::filesystem::is_directory(path_of(directory), error))
        {
            problems.push_back(std::format("'{}' is not a directory", directory));
        }
    }
    if (!problems.empty())
    {
        std::string listed;
        for (const std::string& problem : problems)
        {
            listed += listed.empty() ? problem : "; " + problem;
        }
        throw InvalidUsageError({.backend = BackendIdentity{AssetSubsystem::IMPORT},
                                 .operation = "FileWatcher::FileWatcher",
                                 .problem = listed,
                                 .suggestion = "watch directories that exist"});
    }

    // Each root watched first (changes during the scan are not missed), then scanned: what is there now is the reference.
    const Clock::time_point now = Clock::now();
    for (const std::string& directory : state.description.directories)
    {
        State::Root root{.path = watched_path(path_of(directory))};
        root.prefix = root.path.ends_with('/') ? root.path : root.path + '/';
        if (state.description.native)
        {
            root.watch = directory_watch::open(root.path.data(), static_cast<unsigned long>(root.path.size()));
            state.statistics.native_watches += root.watch != nullptr ? 1U : 0U;
        }
        state.roots.push_back(std::move(root));
    }
    for (State::Root& root : state.roots)
    {
        state.scan(root, now, false);
    }
    state.statistics.files = static_cast<std::uint32_t>(state.known.size());
}

FileWatcher::~FileWatcher() = default;

void
FileWatcher::poll(std::vector<std::string>& changed)
{
    State& state = *m_state;
    const Clock::time_point now = Clock::now();
    for (State::Root& root : state.roots)
    {
        // Native notifications; lost ones (or a broken watch) make a scan.
        if (root.watch != nullptr)
        {
            state.names.clear();
            const directory_watch::PollResult result = directory_watch::poll(
                root.watch,
                [](void* context, const char* path, unsigned long length)
                {
                    try
                    {
                        static_cast<std::vector<std::string>*>(context)->emplace_back(path, length);
                    }
                    catch (...)
                    {
                    }
                },
                &state.names);
            for (const std::string& name : state.names)
            {
                state.notified(root, name, now);
            }
            if (result == directory_watch::PollResult::CHANGES_LOST)
            {
                ++state.statistics.lost;
                root.rescan = true;
            }
            else if (result == directory_watch::PollResult::WATCH_BROKEN)
            {
                ++state.statistics.lost;
                directory_watch::close(root.watch);
                root.watch = nullptr;
                --state.statistics.native_watches;
                root.rescan = true;
            }
        }
        if (root.rescan || (root.watch == nullptr && now - root.scanned >= state.description.scan_interval))
        {
            root.rescan = false;
            state.scan(root, now, true);
        }
    }

    // What settled, in path order.
    for (auto entry = state.unsettled.begin(); entry != state.unsettled.end();)
    {
        if (now - entry->second >= state.description.settle)
        {
            changed.push_back(entry->first);
            ++state.statistics.reported;
            entry = state.unsettled.erase(entry);
            continue;
        }
        ++entry;
    }
    state.statistics.files = static_cast<std::uint32_t>(state.known.size());
}

auto
FileWatcher::statistics() const noexcept -> FileWatcherStatistics
{
    return m_state->statistics;
}

} // namespace gfx::assets
