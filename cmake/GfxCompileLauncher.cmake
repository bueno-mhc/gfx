# gfx's compiler launcher, on Windows with GCC (toolchain defect 20 in .claude/CLAUDE.md §6): GCC replaces a compiled module
# file by writing "<file>~", deleting "<file>" and renaming; when another process holds the old file open (a second build of
# the same tree, a test compiling against its modules, a virus scanner), the deletion waits for it, the rename fails and the
# build stops — "failed to write compiled module: File exists" — though nothing is wrong with the code. The launcher
# (cmake/tools/compile_launcher.cpp, built once per build tree when it is configured) runs each compile of one output at a
# time and runs a compile again, a little later each time, while that message comes back.
include_guard(GLOBAL)

option(GFX_COMPILE_LAUNCHER "Windows with GCC: compile through gfx's launcher, which retries the compiled-module writes a held file refuses" ON)

# Builds the launcher and makes it the global RULE_LAUNCH_COMPILE: every compile of the build runs through it, the module
# files CMake compiles for its synthesized targets (`<target>@synth_N`: a target's modules for importers with other flags,
# the `std` module) included — those targets do not get CMAKE_CXX_COMPILER_LAUNCHER (another launcher set there, such as
# ccache, runs as the launcher's compiler). GFX_COMPILE_LAUNCHER_PROGRAM names it (its tests).
function(gfx_prepare_compile_launcher)
    if(NOT (WIN32 AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND GFX_COMPILE_LAUNCHER))
        set(GFX_COMPILE_LAUNCHER_PROGRAM "" CACHE INTERNAL "gfx's compile launcher")
        return()
    endif()
    set(_tool "${CMAKE_BINARY_DIR}/cmake_tools/gfx_compile_launcher${CMAKE_EXECUTABLE_SUFFIX}")
    set(_tool_source "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tools/compile_launcher.cpp")
    if(NOT EXISTS "${_tool}" OR "${_tool_source}" IS_NEWER_THAN "${_tool}")
        # Statically: it runs before anything is deployed.
        try_compile(_built
            SOURCES "${_tool_source}"
            CXX_STANDARD 17
            LINK_OPTIONS -static
            COPY_FILE "${_tool}"
            OUTPUT_VARIABLE _output)
        if(NOT _built)
            message(WARNING "gfx: the compile launcher did not build; compiles run without it:\n${_output}")
            set(GFX_COMPILE_LAUNCHER_PROGRAM "" CACHE INTERNAL "gfx's compile launcher")
            return()
        endif()
    endif()
    set(GFX_COMPILE_LAUNCHER_PROGRAM "${_tool}" CACHE INTERNAL "gfx's compile launcher")
    # A command prefix: the path quoted (CreateProcess reads the command line), ahead of a launcher set before (CTest's).
    file(TO_NATIVE_PATH "${_tool}" _native)
    get_property(_rule GLOBAL PROPERTY RULE_LAUNCH_COMPILE)
    if(NOT _rule MATCHES "gfx_compile_launcher")
        set_property(GLOBAL PROPERTY RULE_LAUNCH_COMPILE "\"${_native}\" ${_rule}")
    endif()
endfunction()
