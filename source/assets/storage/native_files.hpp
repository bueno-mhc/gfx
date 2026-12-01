/// @file native_files.hpp
/// @brief A std-free interface to the operating system's files for the asset storage layer (native_files.cpp, a plain
///        translation unit: <windows.h> cannot share a unit with modules — CLAUDE.md §6, defect 2). Windows: CreateFileW
///        (UTF-8 paths converted, long paths prefixed), positional reads on overlapped handles, IO completion ports, file
///        mappings. Elsewhere: open/pread/mmap (no completion port: those functions report UNSUPPORTED).
///
/// Results: 0 success, else one of the NATIVE_* values below (plain integers: this header names no enumeration).
#pragma once

namespace gfx::assets::native_files
{

/// Result values.
inline constexpr int NATIVE_SUCCESS = 0;      ///< Done.
inline constexpr int NATIVE_NOT_FOUND = 1;    ///< No such file or directory.
inline constexpr int NATIVE_IO_ERROR = 2;     ///< The operating system refused or failed (access, device).
inline constexpr int NATIVE_INVALID = 3;      ///< An argument the operating system refused (alignment of an unbuffered read).
inline constexpr int NATIVE_UNSUPPORTED = 4;  ///< Not available on this platform.
inline constexpr int NATIVE_PENDING = 5;      ///< An overlapped read started; its completion comes through the port.

/// What open_file() learns.
struct FileInformation
{
    unsigned long long size = 0;     ///< Bytes.
    unsigned int sector_bytes = 0;   ///< The device's sector size for unbuffered reads (0: unknown).
};

/// A completion taken from a completion port.
struct NativeCompletion
{
    void* overlapped = nullptr; ///< The OVERLAPPED the read was started with.
    unsigned int bytes = 0;     ///< Bytes read.
    int result = 0;             ///< NATIVE_SUCCESS or NATIVE_IO_ERROR.
};

/// Opens @p path (UTF-8, @p length bytes) for reading: overlapped (positional reads from any thread, completion ports)
/// and unbuffered when asked.
int open_file(const char* path, unsigned long long length, bool unbuffered, void** handle, FileInformation* information) noexcept;

/// Closes a handle open_file() returned.
void close_file(void* handle) noexcept;

/// Reads @p size bytes at @p offset into @p destination and waits for them (any thread, concurrently on one handle).
int read_at(void* handle, unsigned long long offset, void* destination, unsigned int size, unsigned int* bytes_read) noexcept;

/// Bytes of the OVERLAPPED record start_read() needs per read in flight.
unsigned int overlapped_bytes() noexcept;

/// Makes a completion port.
int create_completion_port(void** port) noexcept;

/// Closes a completion port.
void close_completion_port(void* port) noexcept;

/// Associates @p file with @p port (its reads complete there).
int associate(void* port, void* file) noexcept;

/// Starts an overlapped read through @p overlapped (overlapped_bytes() bytes, zeroed here; alive until its completion):
/// NATIVE_PENDING when started (its completion comes through the port, also when it finished at once), else an error and
/// no completion.
int start_read(void* file, unsigned long long offset, void* destination, unsigned int size, void* overlapped) noexcept;

/// Takes up to @p capacity completions, waiting up to @p timeout_milliseconds for the first (0: none); @p count receives
/// how many.
int take_completions(void* port, NativeCompletion* completions, unsigned int capacity, unsigned int timeout_milliseconds,
                     unsigned int* count) noexcept;

/// Cancels every read in flight on @p file (their completions still come, with NATIVE_IO_ERROR).
void cancel_reads(void* file) noexcept;

/// Maps @p path (UTF-8, @p length bytes) read-only: @p view its first byte, @p size its bytes; @p mapping and @p file to
/// pass to unmap_file().
int map_file(const char* path, unsigned long long length, void** file, void** mapping, const void** view,
             unsigned long long* size) noexcept;

/// Unmaps what map_file() mapped.
void unmap_file(void* file, void* mapping, const void* view, unsigned long long size) noexcept;

/// Writes @p size bytes at the end of the file at @p path, creating or truncating it first when @p truncate (tests and
/// benchmarks make files with it; packs are written by PackWriter through the standard library).
int write_file(const char* path, unsigned long long length, const void* data, unsigned long long size, bool truncate) noexcept;

} // namespace gfx::assets::native_files
