# ==============================================================================
# gfx_add_assets(): cooks sources (images, shaders, JSON and binary blobs, each with its `.meta` sidecar) into an asset pack
# (.gfxpack) at build time with gfx_asset_cooker, through a derived-data cache (docs/asset-manager-design.md §5.4).
# ==============================================================================
include_guard(GLOBAL)

# gfx_add_assets(<target>
#     NAME <identifier>                pack <identifier>.gfxpack
#     SOURCES <file or directory>...   files (each with a sidecar <file>.meta) or directories walked for files with one
#     [ROOT <directory>]               paths stored in the pack are relative to it; references must stay under it
#                                      (default: the current source directory)
#     [SEARCH_DIRECTORIES <directory>...]  searched for references (shader includes)
#     [CACHE <directory>]              the derived-data cache (default: <build>/gfx_derived_data; OFF: none)
#     [THREADS <count>]                threads encoding textures (default 4; the pack is the same whatever the count)
#     [OUTPUT_VARIABLE <variable>])    receives the path of the pack
#
# The pack is cooked again when a source, a sidecar, a file a source read (an include) or the cooker changes (depfile);
# unchanged sources come from the cache. Sidecars are never written by the build: a source without one fails it (run
# `gfx_asset_cooker --create-meta --output <scratch> <source>` once and commit the sidecar).
function(gfx_add_assets target)
    cmake_parse_arguments(PARSE_ARGV 1 argument "" "NAME;ROOT;CACHE;THREADS;OUTPUT_VARIABLE" "SOURCES;SEARCH_DIRECTORIES")
    set(context "gfx_add_assets(${target})")
    if(argument_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "${context}: unknown arguments ${argument_UNPARSED_ARGUMENTS}.")
    endif()
    if(NOT TARGET ${target})
        message(FATAL_ERROR "${context}: ${target} is not a target.")
    endif()
    if(NOT TARGET gfx_asset_cooker)
        message(FATAL_ERROR "${context}: the cooker is not built.\n"
                            "  Suggestion: configure with GFX_BUILD_ASSETS=ON and GFX_BUILD_ASSET_IMPORT=ON.")
    endif()
    if(NOT argument_NAME MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
        message(FATAL_ERROR "${context}: NAME '${argument_NAME}' must be an identifier (letters, digits, underscores).")
    endif()
    if(NOT argument_SOURCES)
        message(FATAL_ERROR "${context}: no SOURCES were given.")
    endif()
    if(NOT DEFINED argument_THREADS)
        set(argument_THREADS 4)
    endif()
    if(NOT argument_THREADS MATCHES "^[1-9][0-9]*$")
        message(FATAL_ERROR "${context}: THREADS '${argument_THREADS}' is not a positive count.")
    endif()

    # Sources checked now (files need their sidecar), rather than when the build runs the cooker.
    set(root "${CMAKE_CURRENT_SOURCE_DIR}")
    if(argument_ROOT)
        cmake_path(ABSOLUTE_PATH argument_ROOT BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE OUTPUT_VARIABLE root)
    endif()
    set(sources "")
    set(depends "")
    foreach(item IN LISTS argument_SOURCES)
        cmake_path(ABSOLUTE_PATH item BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE OUTPUT_VARIABLE source)
        if(IS_DIRECTORY "${source}")
            file(GLOB_RECURSE found CONFIGURE_DEPENDS "${source}/*.meta")
            foreach(meta IN LISTS found)
                string(REGEX REPLACE "\\.meta$" "" file "${meta}")
                list(APPEND depends "${file}" "${meta}")
            endforeach()
        elseif(NOT EXISTS "${source}")
            message(FATAL_ERROR "${context}: the source '${source}' does not exist.")
        elseif(NOT EXISTS "${source}.meta")
            message(FATAL_ERROR "${context}: '${source}' has no sidecar '${source}.meta'.\n"
                                "  Suggestion: run gfx_asset_cooker --create-meta --output <scratch.gfxpack> \"${source}\" once and commit the sidecar.")
        else()
            list(APPEND depends "${source}" "${source}.meta")
        endif()
        list(APPEND sources "${source}")
    endforeach()
    set(arguments --root "${root}" --threads "${argument_THREADS}")
    foreach(directory IN LISTS argument_SEARCH_DIRECTORIES)
        cmake_path(ABSOLUTE_PATH directory BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE OUTPUT_VARIABLE searched)
        list(APPEND arguments --search "${searched}")
    endforeach()
    if(NOT DEFINED argument_CACHE)
        set(argument_CACHE "${CMAKE_BINARY_DIR}/gfx_derived_data")
    endif()
    if(NOT argument_CACHE STREQUAL "OFF")
        cmake_path(ABSOLUTE_PATH argument_CACHE BASE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" NORMALIZE OUTPUT_VARIABLE cache)
        list(APPEND arguments --cache "${cache}")
    endif()

    set(output_directory "${CMAKE_CURRENT_BINARY_DIR}/gfx_assets/${target}")
    file(MAKE_DIRECTORY "${output_directory}")
    set(pack "${output_directory}/${argument_NAME}.gfxpack")
    set(depfile "${output_directory}/${argument_NAME}.gfxpack.d")
    add_custom_command(
        OUTPUT "${pack}"
        COMMAND gfx_asset_cooker ${arguments} --output "${pack}" --depfile "${depfile}" --quiet ${sources}
        DEPENDS gfx_asset_cooker ${depends}
        DEPFILE "${depfile}"
        COMMENT "Cooking asset pack ${argument_NAME}"
        COMMAND_EXPAND_LISTS
        VERBATIM)
    target_sources(${target} PRIVATE "${pack}")
    if(argument_OUTPUT_VARIABLE)
        set(${argument_OUTPUT_VARIABLE} "${pack}" PARENT_SCOPE)
    endif()
endfunction()
