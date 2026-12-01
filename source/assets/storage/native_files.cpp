// The operating system's files behind the std-free interface of native_files.hpp: a plain translation unit, since
// <windows.h> cannot share one with modules (CLAUDE.md §6, defect 2). Windows: CreateFileW with FILE_FLAG_OVERLAPPED (and
// FILE_FLAG_NO_BUFFERING when unbuffered), positional reads waited on an event of their own, IO completion ports, file
// mappings; paths converted from UTF-8 and given the "\\?\" prefix (long paths). Elsewhere: open, pread, mmap.
#include "native_files.hpp"

#if defined(_WIN32)
#include <gfx/windows_headers.hpp>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <cstring>
#include <string>

namespace gfx::assets::native_files
{

#if defined(_WIN32)

namespace
{

/// @p path (UTF-8) as an absolute UTF-16 path with the long-path prefix and backslashes; empty when it cannot convert.
auto
wide_path(const char* path,
          unsigned long long length) -> std::wstring
{
    if (length == 0 || length > 32000)
    {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, static_cast<int>(length), nullptr, 0);
    if (needed <= 0)
    {
        return {};
    }
    std::wstring converted(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, static_cast<int>(length), converted.data(), needed);
    for (wchar_t& character : converted)
    {
        if (character == L'/')
        {
            character = L'\\';
        }
    }

    // Absolute, then prefixed: the 260-character limit does not apply to "\\?\" paths.
    const DWORD full_length = GetFullPathNameW(converted.c_str(), 0, nullptr, nullptr);
    if (full_length == 0)
    {
        return {};
    }
    std::wstring full(full_length, L'\0');
    const DWORD written = GetFullPathNameW(converted.c_str(), full_length, full.data(), nullptr);
    full.resize(written);
    if (full.starts_with(L"\\\\?\\"))
    {
        return full;
    }
    if (full.starts_with(L"\\\\"))
    {
        return L"\\\\?\\UNC\\" + full.substr(2);
    }
    return L"\\\\?\\" + full;
}

/// The NATIVE_* value of the calling thread's last error.
auto
last_result() noexcept -> int
{
    switch (GetLastError())
    {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
            return NATIVE_NOT_FOUND;
        case ERROR_INVALID_PARAMETER:
            return NATIVE_INVALID;
        default:
            return NATIVE_IO_ERROR;
    }
}

} // namespace

int
open_file(const char* path,
          unsigned long long length,
          bool unbuffered,
          void** handle,
          FileInformation* information) noexcept
{
    // Shared for reading (several mounts, tools); overlapped so reads at offsets can run on any thread at once.
    try
    {
        const std::wstring wide = wide_path(path, length);
        if (wide.empty())
        {
            return NATIVE_INVALID;
        }
        const DWORD flags = FILE_FLAG_OVERLAPPED | (unbuffered ? FILE_FLAG_NO_BUFFERING : 0U) | FILE_ATTRIBUTE_NORMAL;
        HANDLE file = CreateFileW(wide.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, flags, nullptr);
        if (file == INVALID_HANDLE_VALUE)
        {
            return last_result();
        }
        LARGE_INTEGER size{};
        if (GetFileSizeEx(file, &size) == 0)
        {
            const int result = last_result();
            CloseHandle(file);
            return result;
        }
        FILE_STORAGE_INFO storage{};
        information->size = static_cast<unsigned long long>(size.QuadPart);
        information->sector_bytes = GetFileInformationByHandleEx(file, FileStorageInfo, &storage, sizeof(storage)) != 0
                                        ? static_cast<unsigned int>(storage.PhysicalBytesPerSectorForPerformance)
                                        : 0U;
        *handle = file;
        return NATIVE_SUCCESS;
    }
    catch (...)
    {
        return NATIVE_IO_ERROR;
    }
}

void
close_file(void* handle) noexcept
{
    CloseHandle(static_cast<HANDLE>(handle));
}

int
read_at(void* handle,
        unsigned long long offset,
        void* destination,
        unsigned int size,
        unsigned int* bytes_read) noexcept
{
    // The calling thread's event (made once per thread; the low bit set: the completion is not posted to a port the handle
    // may belong to).
    struct ThreadEvent
    {
        HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ThreadEvent() = default;
        ThreadEvent(const ThreadEvent&) = delete;
        auto operator=(const ThreadEvent&) -> ThreadEvent& = delete;
        ~ThreadEvent()
        {
            if (event != nullptr)
            {
                CloseHandle(event);
            }
        }
    };
    thread_local const ThreadEvent thread_event;
    if (thread_event.event == nullptr)
    {
        return NATIVE_IO_ERROR;
    }
    ResetEvent(thread_event.event);
    OVERLAPPED overlapped{};
    overlapped.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFULL);
    overlapped.OffsetHigh = static_cast<DWORD>(offset >> 32U);
    overlapped.hEvent = reinterpret_cast<HANDLE>(reinterpret_cast<ULONG_PTR>(thread_event.event) | 1U);
    DWORD read = 0;
    int result = NATIVE_SUCCESS;
    if (ReadFile(static_cast<HANDLE>(handle), destination, size, nullptr, &overlapped) == 0 && GetLastError() != ERROR_IO_PENDING)
    {
        result = GetLastError() == ERROR_HANDLE_EOF ? NATIVE_SUCCESS : last_result();
    }
    else if (GetOverlappedResult(static_cast<HANDLE>(handle), &overlapped, &read, TRUE) == 0)
    {
        result = GetLastError() == ERROR_HANDLE_EOF ? NATIVE_SUCCESS : last_result();
    }
    *bytes_read = static_cast<unsigned int>(read);
    return result;
}

unsigned int
overlapped_bytes() noexcept
{
    return static_cast<unsigned int>(sizeof(OVERLAPPED));
}

int
create_completion_port(void** port) noexcept
{
    HANDLE created = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    if (created == nullptr)
    {
        return NATIVE_IO_ERROR;
    }
    *port = created;
    return NATIVE_SUCCESS;
}

void
close_completion_port(void* port) noexcept
{
    CloseHandle(static_cast<HANDLE>(port));
}

int
associate(void* port,
          void* file) noexcept
{
    return CreateIoCompletionPort(static_cast<HANDLE>(file), static_cast<HANDLE>(port), 0, 0) != nullptr ? NATIVE_SUCCESS : last_result();
}

int
start_read(void* file,
           unsigned long long offset,
           void* destination,
           unsigned int size,
           void* overlapped) noexcept
{
    // A completion comes through the port whether the read finishes at once or later.
    auto* record = static_cast<OVERLAPPED*>(overlapped);
    std::memset(record, 0, sizeof(OVERLAPPED));
    record->Offset = static_cast<DWORD>(offset & 0xFFFFFFFFULL);
    record->OffsetHigh = static_cast<DWORD>(offset >> 32U);
    if (ReadFile(static_cast<HANDLE>(file), destination, size, nullptr, record) != 0 || GetLastError() == ERROR_IO_PENDING)
    {
        return NATIVE_PENDING;
    }
    return last_result();
}

int
take_completions(void* port,
                 NativeCompletion* completions,
                 unsigned int capacity,
                 unsigned int timeout_milliseconds,
                 unsigned int* count) noexcept
{
    // Up to 64 at once from the port; each entry's status read from its OVERLAPPED (Internal holds the NTSTATUS).
    OVERLAPPED_ENTRY entries[64];
    ULONG taken = 0;
    *count = 0;
    const ULONG wanted = capacity < 64U ? capacity : 64U;
    if (GetQueuedCompletionStatusEx(static_cast<HANDLE>(port), entries, wanted, &taken, timeout_milliseconds, FALSE) == 0)
    {
        return GetLastError() == WAIT_TIMEOUT ? NATIVE_SUCCESS : NATIVE_IO_ERROR;
    }
    for (ULONG index = 0; index < taken; ++index)
    {
        const OVERLAPPED* record = entries[index].lpOverlapped;
        const auto status = static_cast<unsigned long>(record->Internal);
        completions[index].overlapped = entries[index].lpOverlapped;
        completions[index].bytes = static_cast<unsigned int>(entries[index].dwNumberOfBytesTransferred);
        // 0 = STATUS_SUCCESS, 0xC0000011 = STATUS_END_OF_FILE (a read past the end: fewer bytes, not an error).
        completions[index].result = status == 0 || status == 0xC0000011UL ? NATIVE_SUCCESS : NATIVE_IO_ERROR;
    }
    *count = static_cast<unsigned int>(taken);
    return NATIVE_SUCCESS;
}

void
cancel_reads(void* file) noexcept
{
    CancelIoEx(static_cast<HANDLE>(file), nullptr);
}

int
map_file(const char* path,
         unsigned long long length,
         void** file,
         void** mapping,
         const void** view,
         unsigned long long* size) noexcept
{
    try
    {
        const std::wstring wide = wide_path(path, length);
        if (wide.empty())
        {
            return NATIVE_INVALID;
        }
        HANDLE opened = CreateFileW(wide.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (opened == INVALID_HANDLE_VALUE)
        {
            return last_result();
        }
        LARGE_INTEGER bytes{};
        GetFileSizeEx(opened, &bytes);
        *size = static_cast<unsigned long long>(bytes.QuadPart);
        if (*size == 0)
        {
            *file = opened;
            *mapping = nullptr;
            *view = nullptr;
            return NATIVE_SUCCESS;
        }
        HANDLE created = CreateFileMappingW(opened, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (created == nullptr)
        {
            const int result = last_result();
            CloseHandle(opened);
            return result;
        }
        const void* mapped = MapViewOfFile(created, FILE_MAP_READ, 0, 0, 0);
        if (mapped == nullptr)
        {
            const int result = last_result();
            CloseHandle(created);
            CloseHandle(opened);
            return result;
        }
        *file = opened;
        *mapping = created;
        *view = mapped;
        return NATIVE_SUCCESS;
    }
    catch (...)
    {
        return NATIVE_IO_ERROR;
    }
}

void
unmap_file(void* file,
           void* mapping,
           const void* view,
           [[maybe_unused]] unsigned long long size) noexcept
{
    if (view != nullptr)
    {
        UnmapViewOfFile(view);
    }
    if (mapping != nullptr)
    {
        CloseHandle(static_cast<HANDLE>(mapping));
    }
    if (file != nullptr)
    {
        CloseHandle(static_cast<HANDLE>(file));
    }
}

int
write_file(const char* path,
           unsigned long long length,
           const void* data,
           unsigned long long size,
           bool truncate) noexcept
{
    try
    {
        const std::wstring wide = wide_path(path, length);
        if (wide.empty())
        {
            return NATIVE_INVALID;
        }
        HANDLE file = CreateFileW(wide.c_str(), FILE_APPEND_DATA | GENERIC_WRITE, FILE_SHARE_READ, nullptr, truncate ? CREATE_ALWAYS : OPEN_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
        {
            return last_result();
        }
        LARGE_INTEGER end{};
        SetFilePointerEx(file, LARGE_INTEGER{}, &end, FILE_END);
        const auto* bytes = static_cast<const unsigned char*>(data);
        int result = NATIVE_SUCCESS;
        while (size > 0)
        {
            const DWORD piece = size > (1ULL << 30U) ? (1UL << 30U) : static_cast<DWORD>(size);
            DWORD written = 0;
            if (WriteFile(file, bytes, piece, &written, nullptr) == 0 || written == 0)
            {
                result = last_result();
                break;
            }
            bytes += written;
            size -= written;
        }
        CloseHandle(file);
        return result;
    }
    catch (...)
    {
        return NATIVE_IO_ERROR;
    }
}

#else

namespace
{

auto
narrow_path(const char* path,
            unsigned long long length) -> std::string
{
    return std::string{path, static_cast<std::size_t>(length)};
}

auto
last_result() noexcept -> int
{
    return errno == ENOENT ? NATIVE_NOT_FOUND : (errno == EINVAL ? NATIVE_INVALID : NATIVE_IO_ERROR);
}

} // namespace

int
open_file(const char* path,
          unsigned long long length,
          bool unbuffered,
          void** handle,
          FileInformation* information) noexcept
{
    try
    {
        int flags = O_RDONLY;
#if defined(O_DIRECT)
        if (unbuffered)
        {
            flags |= O_DIRECT;
        }
#else
        static_cast<void>(unbuffered);
#endif
        const int descriptor = ::open(narrow_path(path, length).c_str(), flags);
        if (descriptor < 0)
        {
            return last_result();
        }
        struct stat status{};
        fstat(descriptor, &status);
        information->size = static_cast<unsigned long long>(status.st_size);
        information->sector_bytes = static_cast<unsigned int>(status.st_blksize);
        *handle = reinterpret_cast<void*>(static_cast<long long>(descriptor) + 1);
        return NATIVE_SUCCESS;
    }
    catch (...)
    {
        return NATIVE_IO_ERROR;
    }
}

void
close_file(void* handle) noexcept
{
    ::close(static_cast<int>(reinterpret_cast<long long>(handle) - 1));
}

int
read_at(void* handle,
        unsigned long long offset,
        void* destination,
        unsigned int size,
        unsigned int* bytes_read) noexcept
{
    const ssize_t read = ::pread(static_cast<int>(reinterpret_cast<long long>(handle) - 1), destination, size, static_cast<off_t>(offset));
    if (read < 0)
    {
        *bytes_read = 0;
        return last_result();
    }
    *bytes_read = static_cast<unsigned int>(read);
    return NATIVE_SUCCESS;
}

unsigned int
overlapped_bytes() noexcept
{
    return 8;
}

int
create_completion_port(void**) noexcept
{
    return NATIVE_UNSUPPORTED;
}

void
close_completion_port(void*) noexcept
{
}

int
associate(void*, void*) noexcept
{
    return NATIVE_UNSUPPORTED;
}

int
start_read(void*, unsigned long long, void*, unsigned int, void*) noexcept
{
    return NATIVE_UNSUPPORTED;
}

int
take_completions(void*, NativeCompletion*, unsigned int, unsigned int, unsigned int* count) noexcept
{
    *count = 0;
    return NATIVE_UNSUPPORTED;
}

void
cancel_reads(void*) noexcept
{
}

int
map_file(const char* path,
         unsigned long long length,
         void** file,
         void** mapping,
         const void** view,
         unsigned long long* size) noexcept
{
    try
    {
        const int descriptor = ::open(narrow_path(path, length).c_str(), O_RDONLY);
        if (descriptor < 0)
        {
            return last_result();
        }
        struct stat status{};
        fstat(descriptor, &status);
        *size = static_cast<unsigned long long>(status.st_size);
        void* mapped = *size > 0 ? mmap(nullptr, *size, PROT_READ, MAP_PRIVATE, descriptor, 0) : nullptr;
        ::close(descriptor);
        if (mapped == MAP_FAILED)
        {
            return NATIVE_IO_ERROR;
        }
        *file = nullptr;
        *mapping = nullptr;
        *view = mapped;
        return NATIVE_SUCCESS;
    }
    catch (...)
    {
        return NATIVE_IO_ERROR;
    }
}

void
unmap_file(void*, void*, const void* view, unsigned long long size) noexcept
{
    if (view != nullptr)
    {
        munmap(const_cast<void*>(view), size);
    }
}

int
write_file(const char* path,
           unsigned long long length,
           const void* data,
           unsigned long long size,
           bool truncate) noexcept
{
    try
    {
        const int descriptor = ::open(narrow_path(path, length).c_str(), O_WRONLY | O_CREAT | O_APPEND | (truncate ? O_TRUNC : 0), 0644);
        if (descriptor < 0)
        {
            return last_result();
        }
        const auto* bytes = static_cast<const unsigned char*>(data);
        while (size > 0)
        {
            const ssize_t written = ::write(descriptor, bytes, size);
            if (written <= 0)
            {
                ::close(descriptor);
                return NATIVE_IO_ERROR;
            }
            bytes += written;
            size -= static_cast<unsigned long long>(written);
        }
        ::close(descriptor);
        return NATIVE_SUCCESS;
    }
    catch (...)
    {
        return NATIVE_IO_ERROR;
    }
}

#endif

} // namespace gfx::assets::native_files
