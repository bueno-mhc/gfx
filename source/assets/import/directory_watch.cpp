// Native directory change notifications (plain translation unit: <windows.h> cannot share a unit with modules).
// Windows: ReadDirectoryChangesW on a directory opened for overlapped IO, polled with GetOverlappedResult; one request in
// flight per watch, issued again after each completion. Elsewhere: no native watch (FileWatcher scans).
#include "directory_watch.hpp"

#if defined(_WIN32)
#include <gfx/windows_headers.hpp>
#include <windows.h>

#include <new>

namespace gfx::assets::directory_watch
{

namespace
{

constexpr DWORD NOTIFY_FILTER = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE
                                | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_CREATION;

/// Rounds of completed requests one poll() takes at most (a poll stays short while files keep changing).
constexpr int POLL_ROUNDS = 64;

} // namespace

struct Watch
{
    HANDLE directory = INVALID_HANDLE_VALUE;
    HANDLE event = nullptr;
    OVERLAPPED overlapped{};
    bool pending = false;
    alignas(8) unsigned char buffer[64 * 1024]{};
};

namespace
{

/// Asks for the next notifications; whether the request is in flight.
auto
issue(Watch& watch) noexcept -> bool
{
    ResetEvent(watch.event);
    watch.overlapped = OVERLAPPED{};
    watch.overlapped.hEvent = watch.event;
    watch.pending = ReadDirectoryChangesW(watch.directory, watch.buffer, sizeof(watch.buffer), TRUE, NOTIFY_FILTER, nullptr, &watch.overlapped, nullptr) != 0;
    return watch.pending;
}

void
release(Watch* watch) noexcept
{
    if (watch->pending)
    {
        CancelIoEx(watch->directory, &watch->overlapped);
        DWORD bytes = 0;
        GetOverlappedResult(watch->directory, &watch->overlapped, &bytes, TRUE);
        watch->pending = false;
    }
    if (watch->event != nullptr)
    {
        CloseHandle(watch->event);
    }
    if (watch->directory != INVALID_HANDLE_VALUE)
    {
        CloseHandle(watch->directory);
    }
    delete watch;
}

} // namespace

auto
open(const char* path,
     unsigned long length) noexcept -> Watch*
{
    // The path in UTF-16 with backslashes.
    const int wide_length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, static_cast<int>(length), nullptr, 0);
    if (wide_length <= 0)
    {
        return nullptr;
    }
    wchar_t* wide = new (std::nothrow) wchar_t[static_cast<unsigned long>(wide_length) + 1];
    if (wide == nullptr)
    {
        return nullptr;
    }
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, static_cast<int>(length), wide, wide_length);
    wide[wide_length] = L'\0';
    for (int index = 0; index < wide_length; ++index)
    {
        if (wide[index] == L'/')
        {
            wide[index] = L'\\';
        }
    }
    const HANDLE directory = CreateFileW(wide, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                         FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
    delete[] wide;
    if (directory == INVALID_HANDLE_VALUE)
    {
        return nullptr;
    }

    // The watch, its event and its first request.
    Watch* watch = new (std::nothrow) Watch{};
    if (watch == nullptr)
    {
        CloseHandle(directory);
        return nullptr;
    }
    watch->directory = directory;
    watch->event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (watch->event == nullptr || !issue(*watch))
    {
        release(watch);
        return nullptr;
    }
    return watch;
}

auto
poll(Watch* watch,
     void (*report)(void* context, const char* path, unsigned long length),
     void* context) noexcept -> PollResult
{
    if (watch == nullptr || !watch->pending)
    {
        return PollResult::WATCH_BROKEN;
    }
    PollResult result = PollResult::REPORTED;
    for (int round = 0; round < POLL_ROUNDS; ++round)
    {
        // A completed request (none yet: done), its names reported, the next one issued.
        DWORD bytes = 0;
        if (GetOverlappedResult(watch->directory, &watch->overlapped, &bytes, FALSE) == 0)
        {
            const DWORD error = GetLastError();
            if (error == ERROR_IO_INCOMPLETE)
            {
                return result;
            }
            watch->pending = false;
            if (error != ERROR_NOTIFY_ENUM_DIR)
            {
                return PollResult::WATCH_BROKEN;
            }
            result = PollResult::CHANGES_LOST;
        }
        else if (bytes == 0)
        {
            // More changes than the buffer holds: they are lost.
            result = PollResult::CHANGES_LOST;
        }
        else
        {
            DWORD offset = 0;
            while (offset + sizeof(FILE_NOTIFY_INFORMATION) <= bytes)
            {
                const auto* information = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(watch->buffer + offset);
                char name[4 * MAX_PATH];
                const int name_length = WideCharToMultiByte(CP_UTF8, 0, information->FileName, static_cast<int>(information->FileNameLength / sizeof(WCHAR)), name,
                                                            static_cast<int>(sizeof(name)), nullptr, nullptr);
                if (name_length > 0)
                {
                    report(context, name, static_cast<unsigned long>(name_length));
                }
                else
                {
                    result = PollResult::CHANGES_LOST;
                }
                if (information->NextEntryOffset == 0)
                {
                    break;
                }
                offset += information->NextEntryOffset;
            }
        }
        watch->pending = false;
        if (!issue(*watch))
        {
            return PollResult::WATCH_BROKEN;
        }
    }
    return result;
}

void
close(Watch* watch) noexcept
{
    if (watch != nullptr)
    {
        release(watch);
    }
}

} // namespace gfx::assets::directory_watch

#else

namespace gfx::assets::directory_watch
{

struct Watch
{
};

auto
open(const char* /*path*/,
     unsigned long /*length*/) noexcept -> Watch*
{
    return nullptr;
}

auto
poll(Watch* /*watch*/,
     void (* /*report*/)(void* context, const char* path, unsigned long length),
     void* /*context*/) noexcept -> PollResult
{
    return PollResult::WATCH_BROKEN;
}

void
close(Watch* /*watch*/) noexcept
{
}

} // namespace gfx::assets::directory_watch

#endif
