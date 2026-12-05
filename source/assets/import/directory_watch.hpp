// Native directory change notifications for FileWatcher (ReadDirectoryChangesW on Windows), behind a header free of the
// standard library so that module units can include it next to `import std`. Elsewhere open() returns nullptr and the
// watcher scans instead.
#pragma once

namespace gfx::assets::directory_watch
{

/// A watched directory tree.
struct Watch;

/// What poll() found.
enum class PollResult : int
{
    REPORTED = 0,      ///< Every change since the last poll was reported.
    CHANGES_LOST = 1,  ///< Changes were lost (the buffer overflowed, a name too long): scan the tree.
    WATCH_BROKEN = 2,  ///< The watch stopped working (the directory removed): close it and scan instead.
};

/// Starts watching the directory @p path (UTF-8, @p length bytes) and every directory below it; nullptr when native
/// notifications are not available here or the directory cannot be opened.
[[nodiscard]] auto open(const char* path,
                        unsigned long length) noexcept -> Watch*;

/// Takes the notifications that arrived, without waiting: @p report(context, path, length) for each changed name (relative
/// to the watched directory, UTF-8, '\\' separators on Windows; files and directories, created, written, renamed or removed).
[[nodiscard]] auto poll(Watch* watch,
                        void (*report)(void* context, const char* path, unsigned long length),
                        void* context) noexcept -> PollResult;

/// Stops watching (nullptr: nothing).
void close(Watch* watch) noexcept;

} // namespace gfx::assets::directory_watch
