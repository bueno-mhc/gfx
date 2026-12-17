// gfx's compiler launcher on Windows (CMAKE_CXX_COMPILER_LAUNCHER, cmake/GfxCompileLauncher.cmake): runs the compile command it
// is given, one compile of a given output at a time, and runs it again when GCC could not replace a compiled module file
// that another process held open (toolchain defect 20: GCC writes a module to "<file>~", deletes "<file>" and renames; while
// any process has the old file open, the delete leaves it pending and the rename fails — "failed to write compiled module:
// File exists" — though nothing is wrong with the code).
//
// Who holds the old file: another build of the same tree compiling or reading the same module (a launch configuration's
// build beside a test run's), a virus scanner or an indexer opening the new file. Two compiles of one output are
// serialized by a named mutex (its name hashes the output's full path); a failed write is retried, a little later each
// time, while the mutex is kept. The compiler's output is passed on once, from the last attempt.
//
// Usage: gfx_compile_launcher <compiler> <arguments...> (the command line after the launcher's own name runs unchanged).
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

#if defined(_WIN32)
#include <windows.h>
#include <shellapi.h>
#else
#include <unistd.h>
#endif

namespace
{

/// How many times a compile runs at most, and the wait before the second attempt (doubled each time, at most two seconds):
/// about a minute in all — a reader compiling against the module (a test of the same tree) may hold it that long.
constexpr int ATTEMPTS = 32;
constexpr unsigned long FIRST_WAIT_MILLISECONDS = 50;
constexpr unsigned long LONGEST_WAIT_MILLISECONDS = 2000;
/// What GCC prints when it cannot write a compiled module (whatever the reason the operating system gives).
constexpr std::string_view WRITE_FAILURE = "failed to write compiled module";

#if defined(_WIN32)

/// The command line after the launcher's own name, as the system gave it (quoting kept).
auto
rest_of_command_line() -> std::wstring
{
    const wchar_t* line = GetCommandLineW();
    if (*line == L'"')
    {
        ++line;
        while (*line != L'\0' && *line != L'"')
        {
            ++line;
        }
        if (*line == L'"')
        {
            ++line;
        }
    }
    else
    {
        while (*line != L'\0' && *line != L' ' && *line != L'\t')
        {
            ++line;
        }
    }
    while (*line == L' ' || *line == L'\t')
    {
        ++line;
    }
    return line;
}

/// The named mutex of the command's output (the argument after "-o"), or none.
auto
output_mutex(const std::wstring& command) -> HANDLE
{
    int count = 0;
    wchar_t** arguments = CommandLineToArgvW(command.c_str(), &count);
    if (arguments == nullptr)
    {
        return nullptr;
    }
    std::wstring output;
    for (int index = 0; index + 1 < count; ++index)
    {
        if (std::wstring_view{arguments[index]} == L"-o")
        {
            output = arguments[index + 1];
        }
    }
    LocalFree(arguments);
    if (output.empty())
    {
        return nullptr;
    }
    // The full path, lower-cased, with backslashes: one name whatever the spelling.
    std::wstring full(32768, L'\0');
    const DWORD length = GetFullPathNameW(output.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
    if (length == 0 || length >= full.size())
    {
        return nullptr;
    }
    full.resize(length);
    std::uint64_t hash = 14695981039346656037ULL;
    for (wchar_t character : full)
    {
        character = character == L'/' ? L'\\' : character;
        if (character >= L'A' && character <= L'Z')
        {
            character = static_cast<wchar_t>(character - L'A' + L'a');
        }
        hash = (hash ^ static_cast<std::uint64_t>(character)) * 1099511628211ULL;
    }
    wchar_t name[64];
    swprintf(name, 64, L"Local\\gfx-compile-%016llx", static_cast<unsigned long long>(hash));
    return CreateMutexW(nullptr, FALSE, name);
}

/// Runs @p command with its standard output and error into @p text; returns its exit code (or ~0 when it could not start).
auto
run(const std::wstring& command,
    std::string& text) -> unsigned long
{
    text.clear();
    SECURITY_ATTRIBUTES security{.nLength = sizeof(SECURITY_ATTRIBUTES), .lpSecurityDescriptor = nullptr, .bInheritHandle = TRUE};
    HANDLE read_end = nullptr;
    HANDLE write_end = nullptr;
    if (!CreatePipe(&read_end, &write_end, &security, 0))
    {
        text = "gfx_compile_launcher: CreatePipe failed\n";
        return ~0UL;
    }
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = write_end;
    startup.hStdError = write_end;
    PROCESS_INFORMATION process{};
    std::wstring mutable_command = command;
    const BOOL started = CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &process);
    CloseHandle(write_end);
    if (!started)
    {
        CloseHandle(read_end);
        text = "gfx_compile_launcher: could not start the compiler (error " + std::to_string(GetLastError()) + ")\n";
        return ~0UL;
    }
    char buffer[65536];
    DWORD read = 0;
    while (ReadFile(read_end, buffer, sizeof(buffer), &read, nullptr) && read > 0)
    {
        text.append(buffer, read);
    }
    CloseHandle(read_end);
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = ~0UL;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return code;
}

#endif

} // namespace

int
main(int argument_count,
     char** arguments)
{
    if (argument_count < 2)
    {
        std::fputs("usage: gfx_compile_launcher <compiler> <arguments...>\n", stderr);
        return 2;
    }
#if defined(_WIN32)
    static_cast<void>(arguments);
    const std::wstring command = rest_of_command_line();
    const HANDLE mutex = output_mutex(command);
    if (mutex != nullptr)
    {
        // WAIT_ABANDONED (a launcher that died holding it) is ownership too.
        WaitForSingleObject(mutex, INFINITE);
    }
    std::string text;
    unsigned long code = 0;
    unsigned long wait = FIRST_WAIT_MILLISECONDS;
    int attempt = 1;
    for (;; ++attempt)
    {
        code = run(command, text);
        if (code == 0 || attempt == ATTEMPTS || text.find(WRITE_FAILURE) == std::string::npos)
        {
            break;
        }
        Sleep(wait);
        wait = wait * 2 < LONGEST_WAIT_MILLISECONDS ? wait * 2 : LONGEST_WAIT_MILLISECONDS;
    }
    if (code != 0 && attempt > 1)
    {
        text += "gfx_compile_launcher: the compile ran " + std::to_string(attempt) + " times; the compiled module file stayed held\n";
    }
    else if (GetEnvironmentVariableW(L"GFX_COMPILE_LAUNCHER_REPORT", nullptr, 0) > 0)
    {
        // For its test: how many times the compile ran.
        text += "gfx_compile_launcher: the compile ran " + std::to_string(attempt) + (attempt == 1 ? " time\n" : " times\n");
    }
    if (mutex != nullptr)
    {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
    }
    DWORD written = 0;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    return static_cast<int>(code);
#else
    execvp(arguments[1], arguments + 1);
    std::perror("gfx_compile_launcher");
    return 127;
#endif
}
