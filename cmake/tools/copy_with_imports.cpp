// Copies a DLL, renaming the DLLs it imports (cmake/GfxValidationLayer.cmake builds it with try_compile and runs it at
// configure time):
//
//   gfx_copy_with_imports <source> <target> [<old>=<new> ...]
//
// Every NUL-terminated occurrence of <old> (an imported DLL's name in the import directory) becomes <new>, which must have
// the same length, so that nothing else in the file moves. <target> is written only when its contents would change (a
// running program may hold it). Exit codes: 0 done, 1 an error (printed).
//
// Plain C++17 without modules: try_compile builds it before the project's own targets exist.

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace
{

/// The whole file at @p path; false when it cannot be read.
bool
read_file(const char* path,
          std::vector<char>& bytes)
{
    std::ifstream file{path, std::ios::binary};
    if (!file)
    {
        return false;
    }
    bytes.assign(std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{});
    return !file.bad();
}

} // namespace

int
main(int argument_count,
     char** arguments)
{
    if (argument_count < 3)
    {
        std::fprintf(stderr, "usage: gfx_copy_with_imports <source> <target> [<old>=<new> ...]\n");
        return 1;
    }
    std::vector<char> bytes;
    if (!read_file(arguments[1], bytes))
    {
        std::fprintf(stderr, "gfx_copy_with_imports: cannot read %s\n", arguments[1]);
        return 1;
    }

    // Each rename, NUL included (a name is matched whole, never as the start of a longer one).
    for (int index = 3; index < argument_count; ++index)
    {
        const std::string rename = arguments[index];
        const std::size_t equals = rename.find('=');
        if (equals == std::string::npos || equals == 0 || rename.size() - equals - 1 != equals)
        {
            std::fprintf(stderr, "gfx_copy_with_imports: '%s' is not <old>=<new> of equal lengths\n", rename.c_str());
            return 1;
        }
        std::string old_name = rename.substr(0, equals);
        std::string new_name = rename.substr(equals + 1);
        old_name.push_back('\0');
        new_name.push_back('\0');
        std::size_t replaced = 0;
        for (auto at = std::search(bytes.begin(), bytes.end(), old_name.begin(), old_name.end()); at != bytes.end();
             at = std::search(at + static_cast<std::ptrdiff_t>(old_name.size()), bytes.end(), old_name.begin(), old_name.end()))
        {
            std::copy(new_name.begin(), new_name.end(), at);
            ++replaced;
        }
        std::printf("%s: %zu import(s) of %s renamed\n", arguments[2], replaced, old_name.c_str());
    }

    // Written only when it changes.
    std::vector<char> existing;
    if (read_file(arguments[2], existing) && existing == bytes)
    {
        return 0;
    }
    std::ofstream target{arguments[2], std::ios::binary | std::ios::trunc};
    target.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!target)
    {
        std::fprintf(stderr, "gfx_copy_with_imports: cannot write %s (in use?)\n", arguments[2]);
        return 1;
    }
    return 0;
}
