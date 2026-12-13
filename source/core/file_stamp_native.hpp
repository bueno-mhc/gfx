/// @file file_stamp_native.hpp
/// @brief A std-free interface to the platform's file attributes for gfx.core.file_stamp (file_stamp_native.cpp, a plain
///        translation unit: <windows.h> cannot share a unit with modules).
#pragma once

namespace gfx::file_stamp_native
{

#if defined(_WIN32)
/// The last write time (FILETIME: 100 ns since 1601) and the size of the regular file @p path (NUL-terminated, wide);
/// false when it is not a regular file or cannot be read.
[[nodiscard]] bool read(const wchar_t* path,
                        unsigned long long* time,
                        unsigned long long* size) noexcept;
#else
/// The last write time (nanoseconds since 1970) and the size of the regular file @p path (NUL-terminated); false when it
/// is not a regular file or cannot be read.
[[nodiscard]] bool read(const char* path,
                        unsigned long long* time,
                        unsigned long long* size) noexcept;
#endif

/// The clock now, in the unit of read()'s times (Windows: FILETIME, 100 ns since 1601; elsewhere: nanoseconds since 1970).
[[nodiscard]] unsigned long long now() noexcept;

} // namespace gfx::file_stamp_native
