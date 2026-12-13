/// @file file_stamp.cppm
/// @brief Module gfx.core.file_stamp: FileStamp, what tells a file that changed from one that did not — its last write time
///        in the platform's finest unit and its size. The watchers of hot reload (assets, animation, shaders) compare them.
///        Not part of the gfx.core umbrella: import it where it is used.
module;

#include "file_stamp_native.hpp" // std-free: the platform's file attributes (file_stamp_native.cpp)

export module gfx.core.file_stamp;

import std;
import gfx.core.enums;

export namespace gfx
{

/// @brief A file's last write time and size. Times compare only with times of the same platform: 100 ns since 1601 on
///        Windows, nanoseconds since 1970 elsewhere.
///
/// Not std::filesystem::last_write_time(): MinGW's libstdc++ reads it through _wstat64, whole seconds, so a file written
/// twice within a second with the same size looked unchanged (the second edit of a hot-reloaded file was missed).
struct FileStamp
{
    std::uint64_t time = 0; ///< The last write time (the platform's unit, see the struct).
    std::uint64_t size = 0; ///< Bytes.

    [[nodiscard]] auto operator==(const FileStamp&) const -> bool = default;
};

/// @brief The stamp of the regular file @p path; std::nullopt when it is not one (missing, a directory) or cannot be read.
[[nodiscard]] inline auto
file_stamp(const std::filesystem::path& path) noexcept -> std::optional<FileStamp>
{
    unsigned long long time = 0;
    unsigned long long size = 0;
    if (!file_stamp_native::read(path.c_str(), &time, &size))
    {
        return std::nullopt;
    }
    return FileStamp{.time = time, .size = size};
}

/// @brief The platform's clock now, in FileStamp::time's unit (to compare with file stamps: is_racy()).
[[nodiscard]] inline auto
file_stamp_now() noexcept -> std::uint64_t
{
    return file_stamp_native::now();
}

/// @brief Whether @p stamp is too recent to trust: its file was written within FILE_STAMP_RACY_WINDOW of @p now
///        (file_stamp_now()), or its time is in the future.
///
/// File systems take write times from a coarse clock (a tick of 15.6 ms on Windows unless a process raised the timer's
/// resolution, a jiffy on Linux, 2 s on FAT): a second write within the tick of the first keeps its time, and when it keeps
/// the size too the stamps are equal although the contents are not (Git's "racily clean" files). A watcher that saw a racy
/// stamp compares its file's contents the next time it looks (FileWatcher hashes them) — until the stamp is no longer racy,
/// after which a write always moves it.
[[nodiscard]] inline auto
is_racy(const FileStamp& stamp,
        std::uint64_t now) noexcept -> bool
{
#if defined(_WIN32)
    constexpr std::uint64_t UNITS_PER_SECOND = 10'000'000; // FILETIME: 100 ns
#else
    constexpr std::uint64_t UNITS_PER_SECOND = 1'000'000'000;
#endif
    constexpr std::uint64_t WINDOW = static_cast<std::uint64_t>(FILE_STAMP_RACY_WINDOW.count()) * UNITS_PER_SECOND;
    return stamp.time >= now || now - stamp.time <= WINDOW;
}

} // namespace gfx
