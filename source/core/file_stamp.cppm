/// @file file_stamp.cppm
/// @brief Module gfx.core.file_stamp: FileStamp, what tells a file that changed from one that did not — its last write time
///        in the platform's finest unit and its size. The watchers of hot reload (assets, animation, shaders) compare them.
///        Not part of the gfx.core umbrella: import it where it is used.
module;

#include "file_stamp_native.hpp" // std-free: the platform's file attributes (file_stamp_native.cpp)

export module gfx.core.file_stamp;

import std;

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

} // namespace gfx
