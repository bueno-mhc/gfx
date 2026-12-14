# Checks that the C++ sources under a directory open no files themselves outside an allow-list: run-time content goes through
# the asset manager (gfx::assets' VirtualFilesystem and its sources), so a library that reads a file on its own is a loader
# the asset manager does not see (no packs, no budgets, no hot reload, no deduplication). Asset manager AM9.7.
#   cmake -DDIRECTORY=<path> "-DALLOWED=<relative path or directory/>;..." -P GfxCheckFileReads.cmake
# An ALLOWED entry ending in "/" allows every file under that directory; any other entry names one file. Both are relative to
# DIRECTORY, and each must exist (an entry left behind by a move or a removal fails the check too).
# Calls looked for: std::ifstream, std::ofstream, std::fstream, fopen, _wfopen, freopen, fread, _wopen, CreateFile(A/W),
# ReadFile (Win32's, and assimp's Importer::ReadFile), stbi_load (the file-name loaders). Comment lines are skipped.
# The script fails with the list of the offending lines.
if(NOT DIRECTORY)
    message(FATAL_ERROR "GfxCheckFileReads: give -DDIRECTORY=<path> and -DALLOWED=<paths>.")
endif()

# Every allow-list entry names something that exists.
set(problems "")
foreach(entry IN LISTS ALLOWED)
    if(NOT EXISTS "${DIRECTORY}/${entry}")
        list(APPEND problems "  the allowed path '${entry}' does not exist (moved or removed: update the list)")
    endif()
endforeach()

set(pattern "(std::(i|o)?fstream|[^A-Za-z0-9_]fopen[ \t]*\\(|_wfopen|[^A-Za-z0-9_]freopen[ \t]*\\(|[^A-Za-z0-9_]fread[ \t]*\\(|_wopen[ \t]*\\(|CreateFile[AW]?[ \t]*\\(|ReadFile[ \t]*\\(|stbi_load[ \t]*\\()")
file(GLOB_RECURSE sources LIST_DIRECTORIES false "${DIRECTORY}/*.cppm" "${DIRECTORY}/*.cpp" "${DIRECTORY}/*.hpp" "${DIRECTORY}/*.c" "${DIRECTORY}/*.h")
set(checked 0)
set(allowed_files 0)
foreach(source IN LISTS sources)
    file(RELATIVE_PATH relative "${DIRECTORY}" "${source}")
    math(EXPR checked "${checked} + 1")

    # Allowed by name or by directory.
    set(allowed FALSE)
    foreach(entry IN LISTS ALLOWED)
        if(entry MATCHES "/$")
            string(LENGTH "${entry}" entry_length)
            string(LENGTH "${relative}" relative_length)
            if(relative_length GREATER entry_length)
                string(SUBSTRING "${relative}" 0 ${entry_length} head)
                if(head STREQUAL entry)
                    set(allowed TRUE)
                endif()
            endif()
        elseif(relative STREQUAL entry)
            set(allowed TRUE)
        endif()
    endforeach()
    if(allowed)
        math(EXPR allowed_files "${allowed_files} + 1")
        continue()
    endif()

    # Every line opening a file, comments aside.
    file(STRINGS "${source}" lines REGEX "${pattern}")
    foreach(line IN LISTS lines)
        # file(STRINGS) splits lines at semicolons: keep the pieces that open a file, comments aside.
        if(NOT line MATCHES "${pattern}" OR line MATCHES "^[ \t]*//")
            continue()
        endif()
        string(STRIP "${line}" stripped)
        list(APPEND problems "  ${relative}: ${stripped}")
    endforeach()
endforeach()

if(problems)
    list(JOIN problems "\n" listed)
    message(FATAL_ERROR "gfx: sources under ${DIRECTORY} open files themselves (load run-time content through the asset manager, "
                        "or add a build-time tool, a cache or a diagnostic file to the allow-list in tests/assets/CMakeLists.txt):\n${listed}")
endif()
message(STATUS "gfx: ${checked} sources under ${DIRECTORY} checked: none opens files outside the ${allowed_files} allowed")
