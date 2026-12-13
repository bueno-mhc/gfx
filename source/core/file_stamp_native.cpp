// The platform's file attributes for gfx.core.file_stamp (plain translation unit: <windows.h> cannot share a unit with
// modules). Windows: GetFileAttributesExW (FILETIME, 100 ns). Elsewhere: stat's nanosecond modification time.
#include "file_stamp_native.hpp"

#if defined(_WIN32)
#include <gfx/windows_headers.hpp>
#include <windows.h>

namespace gfx::file_stamp_native
{

bool
read(const wchar_t* path,
     unsigned long long* time,
     unsigned long long* size) noexcept
{
    // The attributes of the file itself (not of a directory entry, which NTFS updates lazily).
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (GetFileAttributesExW(path, GetFileExInfoStandard, &data) == 0 || (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
    {
        return false;
    }
    *time = (static_cast<unsigned long long>(data.ftLastWriteTime.dwHighDateTime) << 32U) | data.ftLastWriteTime.dwLowDateTime;
    *size = (static_cast<unsigned long long>(data.nFileSizeHigh) << 32U) | data.nFileSizeLow;
    return true;
}

unsigned long long
now() noexcept
{
    FILETIME time{};
    GetSystemTimePreciseAsFileTime(&time);
    return (static_cast<unsigned long long>(time.dwHighDateTime) << 32U) | time.dwLowDateTime;
}

} // namespace gfx::file_stamp_native

#else
#include <sys/stat.h>
#include <time.h>

namespace gfx::file_stamp_native
{

bool
read(const char* path,
     unsigned long long* time,
     unsigned long long* size) noexcept
{
    struct stat status{};
    if (stat(path, &status) != 0 || !S_ISREG(status.st_mode))
    {
        return false;
    }
#if defined(__APPLE__)
    const struct timespec& written = status.st_mtimespec;
#else
    const struct timespec& written = status.st_mtim;
#endif
    *time = static_cast<unsigned long long>(written.tv_sec) * 1000000000ULL + static_cast<unsigned long long>(written.tv_nsec);
    *size = static_cast<unsigned long long>(status.st_size);
    return true;
}

unsigned long long
now() noexcept
{
    struct timespec time{};
    clock_gettime(CLOCK_REALTIME, &time);
    return static_cast<unsigned long long>(time.tv_sec) * 1000000000ULL + static_cast<unsigned long long>(time.tv_nsec);
}

} // namespace gfx::file_stamp_native

#endif
