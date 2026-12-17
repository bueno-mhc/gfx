// Toolchain defect detector (tests/toolchain/defects/CMakeLists.txt) and its workaround's test: GCC writes a compiled module
// to "<file>~", deletes "<file>" and renames; on Windows, while another process holds the old file open without sharing its
// deletion (another compiler reading it: a second build of the same tree), the delete fails, the rename finds the file there
// and the compile fails — "failed to write compiled module: File exists" (seen in build/release while a launch
// configuration built beside a test run). The program compiles a module, opens its compiled file as a reader does, and:
//   --defect:   compiles it again directly; exits 0 while that fails with the message (the defect), 1 once it succeeds.
//   --launcher: compiles it again through gfx_compile_launcher and closes the file 0.6 s later; exits 0 when the launcher's
//               compile succeeded after running more than once (it waited the file out), 1 otherwise.
// Usage: gfx_toolchain_defect_module_write <--defect|--launcher> <compiler> <launcher> <work directory>
// Workaround: gfx_compile_launcher (cmake/tools/compile_launcher.cpp, cmake/GfxCompileLauncher.cmake).
#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace
{

/// Runs @p command in @p directory; its output into @p text; @p release closed @p delay milliseconds after the start (if
/// given). Returns the exit code.
auto
run(std::wstring command,
    const std::filesystem::path& directory,
    std::string& text,
    HANDLE release = nullptr,
    DWORD delay = 0) -> DWORD
{
    text.clear();
    SECURITY_ATTRIBUTES security{.nLength = sizeof(SECURITY_ATTRIBUTES), .lpSecurityDescriptor = nullptr, .bInheritHandle = TRUE};
    HANDLE read_end = nullptr;
    HANDLE write_end = nullptr;
    if (!CreatePipe(&read_end, &write_end, &security, 0))
    {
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
    const BOOL started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr, directory.wstring().c_str(), &startup, &process);
    CloseHandle(write_end);
    if (!started)
    {
        CloseHandle(read_end);
        text = "could not start: error " + std::to_string(GetLastError());
        return ~0UL;
    }
    if (release != nullptr)
    {
        Sleep(delay);
        CloseHandle(release);
    }
    char buffer[4096];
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

auto
quoted(const std::filesystem::path& path) -> std::wstring
{
    return L"\"" + path.wstring() + L"\"";
}

} // namespace

int
main(int argument_count,
     char** arguments)
{
    if (argument_count != 5)
    {
        std::fputs("usage: gfx_toolchain_defect_module_write <--defect|--launcher> <compiler> <launcher> <work directory>\n", stderr);
        return 2;
    }
    const std::string mode = arguments[1];
    const std::filesystem::path compiler = arguments[2];
    const std::filesystem::path launcher = arguments[3];
    const std::filesystem::path directory = std::filesystem::path{arguments[4]} / (mode == "--defect" ? "defect" : "launcher");
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    std::filesystem::create_directories(directory);
    {
        std::ofstream source{directory / "held.cppm", std::ios::binary};
        source << "export module gfx_held_probe;\nexport int held_probe() { return 1; }\n";
    }
    const std::wstring compile = quoted(compiler) + L" -std=c++23 -fmodules-ts -fmodule-only -c held.cppm";
    std::string text;
    if (run(compile, directory, text) != 0)
    {
        std::printf("the first compile failed:\n%s\n", text.c_str());
        return 1;
    }
    const std::filesystem::path compiled = directory / "gcm.cache" / "gfx_held_probe.gcm";
    // Held as a reader holds it (msvcrt's open(): reading and writing shared, deletion not).
    const HANDLE held = CreateFileW(compiled.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (held == INVALID_HANDLE_VALUE)
    {
        std::printf("could not open %ls (error %lu)\n", compiled.wstring().c_str(), GetLastError());
        return 1;
    }
    if (mode == "--defect")
    {
        const DWORD code = run(compile, directory, text);
        CloseHandle(held);
        const bool defect = code != 0 && text.find("failed to write compiled module") != std::string::npos;
        std::printf("%s\n%s", defect ? "the compile failed while the module file was held (the defect)" : "the compile did not fail as the defect does", text.c_str());
        return defect ? 0 : 1;
    }
    SetEnvironmentVariableW(L"GFX_COMPILE_LAUNCHER_REPORT", L"1");
    const DWORD code = run(quoted(launcher) + L" " + compile, directory, text, held, 600);
    const bool retried = text.find("the compile ran 1 time") == std::string::npos && text.find("the compile ran") != std::string::npos;
    std::printf("launcher exit %lu\n%s", code, text.c_str());
    return code == 0 && retried ? 0 : 1;
}
