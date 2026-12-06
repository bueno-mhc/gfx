# ==============================================================================
# Third-party dependencies.
# Policy: use the package installed on the system when CMake can find it and it is
# usable, otherwise download and build it with FetchContent.
# ==============================================================================
include_guard(GLOBAL)
include(FetchContent)

# Windows application-control policies (Smart App Control is enforced on the development
# machine) refuse to load unsigned third-party DLLs without reputation, such as MSYS2's
# libgtest.dll. Building GoogleTest from source and linking it statically avoids loading them.
if(WIN32)
    set(_gfx_googletest_from_source_default ON)
else()
    set(_gfx_googletest_from_source_default OFF)
endif()
option(GFX_BUILD_GOOGLETEST_FROM_SOURCE
    "Build GoogleTest with FetchContent and link it statically instead of using the system package"
    ${_gfx_googletest_from_source_default})

# gfx_require_googletest()
#   Provides GTest::gtest and GTest::gtest_main.
function(gfx_require_googletest)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
    set(_gfx_find_arguments "")
    if(NOT GFX_BUILD_GOOGLETEST_FROM_SOURCE)
        set(_gfx_find_arguments FIND_PACKAGE_ARGS NAMES GTest CONFIG)
    endif()

    set(BUILD_SHARED_LIBS OFF)
    FetchContent_Declare(googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG        v1.17.0
        GIT_SHALLOW    TRUE
        ${_gfx_find_arguments})
    FetchContent_MakeAvailable(googletest)

    # FetchContent runs find_package(googletest NAMES GTest ...), so results use the "googletest" prefix.
    if(googletest_FOUND)
        message(STATUS "gfx: GoogleTest ${googletest_VERSION} found on the system (${googletest_DIR})")
    else()
        message(STATUS "gfx: GoogleTest v1.17.0 built from source and linked statically")
        # GoogleTest is plain C++17 code: keep it out of module scanning and the std module build.
        set_target_properties(gtest gtest_main PROPERTIES CXX_SCAN_FOR_MODULES OFF CXX_MODULE_STD OFF)
    endif()
    foreach(_gfx_target IN ITEMS GTest::gtest GTest::gtest_main)
        if(NOT TARGET ${_gfx_target})
            message(FATAL_ERROR "gfx: GoogleTest did not provide the target ${_gfx_target}.")
        endif()
    endforeach()
endfunction()

# ------------------------------------------------------------------------------
# Vulkan and SPIR-V dependencies.
# Each one is looked for with find_package (CONFIG) first and fetched otherwise; configure with
# -DFETCHCONTENT_TRY_FIND_PACKAGE_MODE=NEVER to build every one of them from source.
# ------------------------------------------------------------------------------

# Release of the Vulkan SDK the fetched Khronos repositories (and volk) are taken from (a cache variable:
# the include guard is global, so directories including this file later do not run this line).
set(GFX_VULKAN_SDK_TAG "vulkan-sdk-1.4.350.0" CACHE INTERNAL "Vulkan SDK release of the fetched Khronos repositories")

# _gfx_report_dependency(<package> <description>)
#   Tells whether FetchContent_MakeAvailable(<package>) found <package> on the system or built it.
function(_gfx_report_dependency package description)
    if(${package}_FOUND)
        message(STATUS "gfx: ${description} found on the system (${${package}_DIR})")
    else()
        message(STATUS "gfx: ${description} built from source (${GFX_VULKAN_SDK_TAG})")
    endif()
endfunction()

# _gfx_require_targets(<description> <target>...)
#   Stops configuration with a descriptive error when a dependency did not provide a target.
function(_gfx_require_targets description)
    foreach(_gfx_target IN LISTS ARGN)
        if(NOT TARGET ${_gfx_target})
            message(FATAL_ERROR "gfx: ${description} did not provide the target ${_gfx_target}.")
        endif()
    endforeach()
endfunction()

# _gfx_exclude_from_modules(<target>...)
#   Third-party C++ code built here: keep it out of module scanning and of the std module build.
function(_gfx_exclude_from_modules)
    foreach(_gfx_target IN LISTS ARGN)
        if(TARGET ${_gfx_target})
            get_target_property(_gfx_type ${_gfx_target} TYPE)
            get_target_property(_gfx_imported ${_gfx_target} IMPORTED)
            if(NOT _gfx_imported AND NOT _gfx_type STREQUAL "INTERFACE_LIBRARY")
                set_target_properties(${_gfx_target} PROPERTIES CXX_SCAN_FOR_MODULES OFF CXX_MODULE_STD OFF)
            endif()
        endif()
    endforeach()
endfunction()

# gfx_require_vulkan_headers()
#   Provides Vulkan::Headers. Nothing links the Vulkan loader: volk loads it at run time.
function(gfx_require_vulkan_headers)
    if(TARGET Vulkan::Headers)
        return()
    endif()
    # gfx links its dependencies privately; consumers resolve their names from other directories.
    set(CMAKE_FIND_PACKAGE_TARGETS_GLOBAL ON)
    set(VULKAN_HEADERS_ENABLE_MODULE OFF)
    set(VULKAN_HEADERS_ENABLE_TESTS OFF)
    set(VULKAN_HEADERS_ENABLE_INSTALL OFF)
    FetchContent_Declare(VulkanHeaders
        GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
        GIT_TAG        ${GFX_VULKAN_SDK_TAG}
        GIT_SHALLOW    TRUE
        FIND_PACKAGE_ARGS CONFIG)
    FetchContent_MakeAvailable(VulkanHeaders)
    _gfx_report_dependency(VulkanHeaders "Vulkan headers")
    _gfx_require_targets("Vulkan-Headers" Vulkan::Headers)
endfunction()

# gfx_require_volk()
#   Provides gfx::volk: the Vulkan meta-loader. It loads the Vulkan loader (vulkan-1.dll,
#   libvulkan.so.1) at run time, so applications start on machines without Vulkan and the factory
#   reports the backend as unavailable instead.
function(gfx_require_volk)
    if(TARGET gfx::volk)
        return()
    endif()
    gfx_require_vulkan_headers()
    set(CMAKE_FIND_PACKAGE_TARGETS_GLOBAL ON)
    set(VOLK_PULL_IN_VULKAN OFF)
    set(VOLK_INSTALL OFF)
    FetchContent_Declare(volk
        GIT_REPOSITORY https://github.com/zeux/volk.git
        GIT_TAG        ${GFX_VULKAN_SDK_TAG}
        GIT_SHALLOW    TRUE
        FIND_PACKAGE_ARGS CONFIG)
    FetchContent_MakeAvailable(volk)
    _gfx_report_dependency(volk "volk")
    _gfx_require_targets("volk" volk::volk)
    if(NOT volk_FOUND)
        # Built here without VOLK_PULL_IN_VULKAN: give it the headers found above.
        target_link_libraries(volk PUBLIC Vulkan::Headers)
        set_target_properties(volk PROPERTIES POSITION_INDEPENDENT_CODE ON)
    endif()
    add_library(gfx_volk INTERFACE)
    add_library(gfx::volk ALIAS gfx_volk)
    target_link_libraries(gfx_volk INTERFACE volk::volk Vulkan::Headers)
endfunction()

# gfx_require_vulkan_memory_allocator()
#   Provides gfx::vulkan_memory_allocator (header only: one gfx translation unit compiles its
#   implementation). MSYS2 and some distributions install the header without a CMake package.
function(gfx_require_vulkan_memory_allocator)
    if(TARGET gfx::vulkan_memory_allocator)
        return()
    endif()
    gfx_require_vulkan_headers()
    add_library(gfx_vulkan_memory_allocator INTERFACE)
    add_library(gfx::vulkan_memory_allocator ALIAS gfx_vulkan_memory_allocator)
    target_link_libraries(gfx_vulkan_memory_allocator INTERFACE Vulkan::Headers)

    # The header alone, as MSYS2 installs it (include/vma/vk_mem_alloc.h), usually beside the
    # Vulkan headers.
    if(NOT FETCHCONTENT_TRY_FIND_PACKAGE_MODE STREQUAL "NEVER")
        get_target_property(_gfx_vulkan_include_directories Vulkan::Headers INTERFACE_INCLUDE_DIRECTORIES)
        find_path(GFX_VULKAN_MEMORY_ALLOCATOR_INCLUDE_DIRECTORY vk_mem_alloc.h
            HINTS ${_gfx_vulkan_include_directories}
            PATH_SUFFIXES vma)
        if(GFX_VULKAN_MEMORY_ALLOCATOR_INCLUDE_DIRECTORY)
            message(STATUS "gfx: Vulkan Memory Allocator found on the system (${GFX_VULKAN_MEMORY_ALLOCATOR_INCLUDE_DIRECTORY})")
            target_include_directories(gfx_vulkan_memory_allocator SYSTEM INTERFACE
                ${GFX_VULKAN_MEMORY_ALLOCATOR_INCLUDE_DIRECTORY})
            return()
        endif()
    endif()

    # Otherwise its package, or its sources.
    set(CMAKE_FIND_PACKAGE_TARGETS_GLOBAL ON)
    set(VMA_ENABLE_INSTALL OFF)
    FetchContent_Declare(VulkanMemoryAllocator
        GIT_REPOSITORY https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator.git
        GIT_TAG        v3.4.0
        GIT_SHALLOW    TRUE
        FIND_PACKAGE_ARGS CONFIG)
    FetchContent_MakeAvailable(VulkanMemoryAllocator)
    if(VulkanMemoryAllocator_FOUND)
        message(STATUS "gfx: Vulkan Memory Allocator found on the system (${VulkanMemoryAllocator_DIR})")
    else()
        message(STATUS "gfx: Vulkan Memory Allocator v3.4.0 built from source")
    endif()
    _gfx_require_targets("Vulkan Memory Allocator" GPUOpen::VulkanMemoryAllocator)
    target_link_libraries(gfx_vulkan_memory_allocator INTERFACE GPUOpen::VulkanMemoryAllocator)
endfunction()

# gfx_require_renderdoc_api()
#   Provides gfx::renderdoc_api: RenderDoc's in-application API header (renderdoc_app.h, MIT license),
#   with which the Vulkan backend starts and ends captures when RenderDoc is injected into the process.
function(gfx_require_renderdoc_api)
    if(TARGET gfx::renderdoc_api)
        return()
    endif()
    FetchContent_Declare(renderdoc_api
        URL https://raw.githubusercontent.com/baldurk/renderdoc/v1.45/renderdoc/api/app/renderdoc_app.h
        URL_HASH SHA256=b7005e7dc34c3635046868bbd76d81b9b055aede0f56daa0bd39fedee0639ffb
        DOWNLOAD_NO_EXTRACT TRUE)
    FetchContent_MakeAvailable(renderdoc_api)
    message(STATUS "gfx: RenderDoc in-application API v1.45 fetched")
    add_library(gfx_renderdoc_api INTERFACE)
    add_library(gfx::renderdoc_api ALIAS gfx_renderdoc_api)
    target_include_directories(gfx_renderdoc_api SYSTEM INTERFACE ${renderdoc_api_SOURCE_DIR})
endfunction()

# gfx_require_stb_image()
#   Provides gfx::stb_image: stb_image.h (public domain / MIT), with which the platform library decodes
#   PNG window icons and cursors. The system header (MSYS2: mingw-w64-ucrt-x86_64-stb) is used when
#   present; otherwise version 2.30 is downloaded from a pinned commit and checked against its hash.
function(gfx_require_stb_image)
    if(TARGET gfx::stb_image)
        return()
    endif()
    add_library(gfx_stb_image INTERFACE)
    add_library(gfx::stb_image ALIAS gfx_stb_image)
    find_path(GFX_STB_IMAGE_INCLUDE_DIRECTORY stb_image.h PATH_SUFFIXES stb)
    if(GFX_STB_IMAGE_INCLUDE_DIRECTORY AND NOT FETCHCONTENT_TRY_FIND_PACKAGE_MODE STREQUAL "NEVER")
        message(STATUS "gfx: stb_image found in ${GFX_STB_IMAGE_INCLUDE_DIRECTORY}")
        target_include_directories(gfx_stb_image SYSTEM INTERFACE ${GFX_STB_IMAGE_INCLUDE_DIRECTORY})
        return()
    endif()
    FetchContent_Declare(stb_image
        URL https://raw.githubusercontent.com/nothings/stb/f1c79c02822848a9bed4315b12c8c8f3761e1296/stb_image.h
        URL_HASH SHA256=594c2fe35d49488b4382dbfaec8f98366defca819d916ac95becf3e75f4200b3
        DOWNLOAD_NO_EXTRACT TRUE)
    FetchContent_MakeAvailable(stb_image)
    message(STATUS "gfx: stb_image 2.30 fetched")
    target_include_directories(gfx_stb_image SYSTEM INTERFACE ${stb_image_SOURCE_DIR})
endfunction()

# gfx_require_sdl3()
#   Provides gfx::sdl3: SDL 3 (zlib license), the SDL3 platform backend's windowing and input library,
#   linked statically. An installed SDL3 3.4 or newer is used when present (its static library when
#   available); otherwise release 3.4.10 is downloaded, checked against its hash and built with only the
#   subsystems the backend uses (video, events, joysticks and gamepads, HIDAPI, haptics, sensors): no
#   audio, renderer, GPU API, camera, dialog or tray.
function(gfx_require_sdl3)
    if(TARGET gfx::sdl3)
        return()
    endif()
    add_library(gfx_sdl3 INTERFACE)
    add_library(gfx::sdl3 ALIAS gfx_sdl3)
    if(NOT FETCHCONTENT_TRY_FIND_PACKAGE_MODE STREQUAL "NEVER")
        find_package(SDL3 3.4 CONFIG QUIET)
    endif()
    if(TARGET SDL3::SDL3-static)
        message(STATUS "gfx: SDL3 ${SDL3_VERSION} found (static library)")
        target_link_libraries(gfx_sdl3 INTERFACE SDL3::SDL3-static)
        return()
    elseif(TARGET SDL3::SDL3)
        message(STATUS "gfx: SDL3 ${SDL3_VERSION} found (shared library)")
        target_link_libraries(gfx_sdl3 INTERFACE SDL3::SDL3)
        return()
    endif()

    # Built from source: a static library with the subsystems the backend uses.
    foreach(_gfx_option IN ITEMS SDL_SHARED SDL_TEST_LIBRARY SDL_TESTS SDL_EXAMPLES SDL_INSTALL
                                 SDL_AUDIO SDL_GPU SDL_RENDER SDL_CAMERA SDL_DIALOG SDL_TRAY SDL_POWER
                                 SDL_OPENGL SDL_OPENGLES)
        set(${_gfx_option} OFF CACHE BOOL "Set by gfx_require_sdl3()" FORCE)
    endforeach()
    foreach(_gfx_option IN ITEMS SDL_STATIC SDL_VIDEO SDL_JOYSTICK SDL_HAPTIC SDL_HIDAPI SDL_SENSOR SDL_VULKAN
                                 SDL_VIRTUAL_JOYSTICK)
        set(${_gfx_option} ON CACHE BOOL "Set by gfx_require_sdl3()" FORCE)
    endforeach()
    FetchContent_Declare(SDL3
        URL https://github.com/libsdl-org/SDL/releases/download/release-3.4.10/SDL3-3.4.10.tar.gz
        URL_HASH SHA256=12b34280415ec8418c864408b93d008a20a6530687ee613d60bfbd20411f2785
        SYSTEM)
    FetchContent_MakeAvailable(SDL3)
    _gfx_exclude_from_modules(SDL3-static SDL_uclibc)
    message(STATUS "gfx: SDL3 3.4.10 fetched and built as a static library")
    target_link_libraries(gfx_sdl3 INTERFACE SDL3::SDL3-static)
endfunction()

# gfx_require_glfw()
#   Provides gfx::glfw: GLFW 3.4 (zlib license), the GLFW platform backend's windowing and input
#   library, linked statically. An installed GLFW 3.4 is used when present; otherwise release 3.4 is
#   downloaded, checked against its hash and built static (no examples, tests, documentation or
#   installation).
function(gfx_require_glfw)
    if(TARGET gfx::glfw)
        return()
    endif()
    add_library(gfx_glfw INTERFACE)
    add_library(gfx::glfw ALIAS gfx_glfw)
    if(NOT FETCHCONTENT_TRY_FIND_PACKAGE_MODE STREQUAL "NEVER")
        find_package(glfw3 3.4 CONFIG QUIET)
    endif()
    if(TARGET glfw)
        get_target_property(_gfx_imported glfw IMPORTED)
        if(_gfx_imported)
            message(STATUS "gfx: GLFW ${glfw3_VERSION} found")
            target_link_libraries(gfx_glfw INTERFACE glfw)
            return()
        endif()
    endif()

    # Built from source: a static library without the extras.
    foreach(_gfx_option IN ITEMS GLFW_BUILD_EXAMPLES GLFW_BUILD_TESTS GLFW_BUILD_DOCS GLFW_INSTALL)
        set(${_gfx_option} OFF CACHE BOOL "Set by gfx_require_glfw()" FORCE)
    endforeach()
    FetchContent_Declare(glfw3
        URL https://github.com/glfw/glfw/releases/download/3.4/glfw-3.4.zip
        URL_HASH SHA256=b5ec004b2712fd08e8861dc271428f048775200a2df719ccf575143ba749a3e9
        SYSTEM)
    FetchContent_MakeAvailable(glfw3)
    message(STATUS "gfx: GLFW 3.4 fetched and built as a static library")
    target_link_libraries(gfx_glfw INTERFACE glfw)
endfunction()

# gfx_require_nlohmann_json()
#   Provides gfx::nlohmann_json: nlohmann/json (MIT), whose SAX parser reads saved input bindings. The
#   installed package (MSYS2: mingw-w64-ucrt-x86_64-nlohmann-json) is used when present; otherwise the
#   single header of release 3.12.0 is downloaded and checked against its hash.
function(gfx_require_nlohmann_json)
    if(TARGET gfx::nlohmann_json)
        return()
    endif()
    add_library(gfx_nlohmann_json INTERFACE)
    add_library(gfx::nlohmann_json ALIAS gfx_nlohmann_json)
    if(NOT FETCHCONTENT_TRY_FIND_PACKAGE_MODE STREQUAL "NEVER")
        find_package(nlohmann_json 3.11 CONFIG QUIET)
    endif()
    if(TARGET nlohmann_json::nlohmann_json)
        message(STATUS "gfx: nlohmann_json ${nlohmann_json_VERSION} found")
        target_link_libraries(gfx_nlohmann_json INTERFACE nlohmann_json::nlohmann_json)
        return()
    endif()
    FetchContent_Declare(nlohmann_json_header
        URL https://raw.githubusercontent.com/nlohmann/json/v3.12.0/single_include/nlohmann/json.hpp
        URL_HASH SHA256=aaf127c04cb31c406e5b04a63f1ae89369fccde6d8fa7cdda1ed4f32dfc5de63
        DOWNLOAD_NO_EXTRACT TRUE
        SOURCE_DIR ${CMAKE_BINARY_DIR}/_deps/nlohmann_json_header/nlohmann)
    FetchContent_MakeAvailable(nlohmann_json_header)
    message(STATUS "gfx: nlohmann_json 3.12.0 fetched")
    target_include_directories(gfx_nlohmann_json SYSTEM INTERFACE ${CMAKE_BINARY_DIR}/_deps/nlohmann_json_header)
endfunction()

# gfx_require_accesskit()
#   Provides gfx::accesskit: AccessKit's C bindings 0.23.1 (static libraries built by the AccessKit project for each
#   platform, in one archive of 67 MB fetched by URL and SHA-256; no package manager has them), which the UI's
#   UiAccessibilityAdapter gives accessibility trees to. Their header is reached by accesskit_bridge.cpp only.
function(gfx_require_accesskit)
    if(TARGET gfx::accesskit)
        return()
    endif()
    include(FetchContent)
    FetchContent_Declare(gfx_accesskit_c
        URL https://github.com/AccessKit/accesskit-c/releases/download/0.23.1/accesskit-c-0.23.1.zip
        URL_HASH SHA256=35b7ca8a6f1e038b5da35e1e9e5a0adaed9bfcf21e1496d29598fbbadcc7043f
        SOURCE_SUBDIR no-cmake-project)
    FetchContent_MakeAvailable(gfx_accesskit_c)
    find_package(accesskit CONFIG REQUIRED PATHS "${gfx_accesskit_c_SOURCE_DIR}" NO_DEFAULT_PATH)
    add_library(gfx_accesskit INTERFACE)
    add_library(gfx::accesskit ALIAS gfx_accesskit)
    target_link_libraries(gfx_accesskit INTERFACE accesskit-static)
    message(STATUS "gfx: AccessKit C bindings 0.23.1 fetched")
endfunction()

# gfx_require_spirv_cross()
#   Provides gfx::spirv_cross: the SPIRV-Cross C API, which reflects shader layouts from SPIR-V.
function(gfx_require_spirv_cross)
    if(TARGET gfx::spirv_cross)
        return()
    endif()
    set(CMAKE_FIND_PACKAGE_TARGETS_GLOBAL ON)

    # The C API's package names the libraries of its back ends without finding their packages.
    if(NOT FETCHCONTENT_TRY_FIND_PACKAGE_MODE STREQUAL "NEVER")
        foreach(_gfx_component IN ITEMS core glsl hlsl msl cpp reflect)
            find_package(spirv_cross_${_gfx_component} CONFIG QUIET)
        endforeach()
    endif()

    # Built from source: the C API with the GLSL back end only (reflection needs nothing more).
    set(SPIRV_CROSS_CLI OFF)
    set(SPIRV_CROSS_ENABLE_TESTS OFF)
    set(SPIRV_CROSS_SKIP_INSTALL ON)
    set(SPIRV_CROSS_SHARED OFF)
    set(SPIRV_CROSS_STATIC ON)
    set(SPIRV_CROSS_ENABLE_C_API ON)
    set(SPIRV_CROSS_ENABLE_GLSL ON)
    set(SPIRV_CROSS_ENABLE_HLSL OFF)
    set(SPIRV_CROSS_ENABLE_MSL OFF)
    set(SPIRV_CROSS_ENABLE_CPP OFF)
    set(SPIRV_CROSS_ENABLE_REFLECT OFF)
    set(SPIRV_CROSS_ENABLE_UTIL OFF)
    FetchContent_Declare(spirv_cross_c
        GIT_REPOSITORY https://github.com/KhronosGroup/SPIRV-Cross.git
        GIT_TAG        ${GFX_VULKAN_SDK_TAG}
        GIT_SHALLOW    TRUE
        FIND_PACKAGE_ARGS CONFIG)
    FetchContent_MakeAvailable(spirv_cross_c)
    _gfx_report_dependency(spirv_cross_c "SPIRV-Cross")
    _gfx_require_targets("SPIRV-Cross" spirv-cross-c)
    _gfx_exclude_from_modules(spirv-cross-c spirv-cross-core spirv-cross-glsl)

    add_library(gfx_spirv_cross INTERFACE)
    add_library(gfx::spirv_cross ALIAS gfx_spirv_cross)
    target_link_libraries(gfx_spirv_cross INTERFACE spirv-cross-c)
endfunction()

# gfx_require_glslang()
#   Provides gfx::glslang: glslang's C API, which compiles GLSL and HLSL to SPIR-V at run time
#   (Debug builds only: Release builds load SPIR-V compiled at build time).
function(gfx_require_glslang)
    if(TARGET gfx::glslang)
        return()
    endif()
    set(CMAKE_FIND_PACKAGE_TARGETS_GLOBAL ON)
    set(BUILD_SHARED_LIBS OFF)
    set(ENABLE_OPT OFF)
    set(ENABLE_HLSL ON)
    set(ENABLE_GLSLANG_BINARIES ON)
    set(ENABLE_SPVREMAPPER OFF)
    set(GLSLANG_TESTS OFF)
    set(GLSLANG_ENABLE_INSTALL OFF)
    FetchContent_Declare(glslang
        GIT_REPOSITORY https://github.com/KhronosGroup/glslang.git
        GIT_TAG        ${GFX_VULKAN_SDK_TAG}
        GIT_SHALLOW    TRUE
        FIND_PACKAGE_ARGS CONFIG)
    FetchContent_MakeAvailable(glslang)
    _gfx_report_dependency(glslang "glslang")
    _gfx_require_targets("glslang" glslang::glslang glslang::glslang-default-resource-limits)
    if(NOT glslang_FOUND)
        _gfx_exclude_from_modules(glslang glslang-default-resource-limits OSDependent GenericCodeGen
                                  MachineIndependent SPIRV glslang-standalone)
    endif()

    add_library(gfx_glslang INTERFACE)
    add_library(gfx::glslang ALIAS gfx_glslang)
    target_link_libraries(gfx_glslang INTERFACE glslang::glslang glslang::glslang-default-resource-limits)
endfunction()

# ==============================================================================
# The UI library's font pipeline (docs/ui-design.md A5). What the atlas tool uses to produce atlas
# bytes - FreeType, msdfgen, msdf-atlas-gen, HarfBuzz (subsetting) and zstd - is always fetched at a
# pinned version, so that the same font and descriptor give the same .uiatlas on every machine. What
# only the run time uses - SheenBidi, libunibreak - comes from the system when installed.
# ==============================================================================

# gfx_require_brotli_decoder()
#   Provides gfx::brotli_decoder: the decoder of Brotli 1.2.0 (MIT), which FreeType needs to read WOFF2
#   fonts, built as a static library from its C sources (Brotli's own CMake project would switch
#   BUILD_SHARED_LIBS on for the whole build).
function(gfx_require_brotli_decoder)
    if(TARGET gfx::brotli_decoder)
        return()
    endif()
    FetchContent_Declare(gfx_brotli
        URL https://github.com/google/brotli/archive/refs/tags/v1.2.0.tar.gz
        URL_HASH SHA256=816c96e8e8f193b40151dad7e8ff37b1221d019dbcb9c35cd3fadbfe6477dfec
        SOURCE_SUBDIR gfx-sources-only)
    FetchContent_MakeAvailable(gfx_brotli)
    file(GLOB _gfx_brotli_sources ${gfx_brotli_SOURCE_DIR}/c/common/*.c ${gfx_brotli_SOURCE_DIR}/c/dec/*.c)
    add_library(gfx_brotli_decoder STATIC ${_gfx_brotli_sources})
    add_library(gfx::brotli_decoder ALIAS gfx_brotli_decoder)
    target_include_directories(gfx_brotli_decoder SYSTEM PUBLIC ${gfx_brotli_SOURCE_DIR}/c/include)
    message(STATUS "gfx: Brotli 1.2.0 decoder fetched (for WOFF2 fonts)")
endfunction()

# gfx_require_freetype()
#   Provides gfx::freetype (and Freetype::Freetype, which msdfgen expects): FreeType 2.14.3 (FreeType
#   License), the font decoder of the atlas tool: TrueType, OpenType CFF/CFF2, collections, WOFF (with
#   FreeType's own zlib copy), WOFF2 (Brotli) and variable fonts. Always fetched and pinned (reproducible
#   atlases), built static without PNG, BZip2 or HarfBuzz. HarfBuzz is configured first (see
#   gfx_require_harfbuzz()).
function(gfx_require_freetype)
    if(TARGET gfx::freetype)
        return()
    endif()
    gfx_require_harfbuzz()
    gfx_require_brotli_decoder()
    foreach(_gfx_option IN ITEMS FT_DISABLE_HARFBUZZ FT_DISABLE_BZIP2 FT_DISABLE_PNG FT_REQUIRE_BROTLI
                                 FT_ENABLE_ERROR_STRINGS SKIP_INSTALL_ALL)
        set(${_gfx_option} ON CACHE BOOL "Set by gfx_require_freetype()" FORCE)
    endforeach()
    set(FT_DISABLE_BROTLI OFF CACHE BOOL "Set by gfx_require_freetype()" FORCE)
    # FreeType finds Brotli with find_path and find_library: these answers point it at the decoder built here.
    FetchContent_GetProperties(gfx_brotli SOURCE_DIR _gfx_brotli_directory)
    set(BROTLIDEC_INCLUDE_DIRS ${_gfx_brotli_directory}/c/include CACHE PATH "Set by gfx_require_freetype()" FORCE)
    set(BROTLIDEC_LIBRARIES gfx_brotli_decoder CACHE STRING "Set by gfx_require_freetype()" FORCE)
    # The zlib copy inside FreeType rather than the system one: the same code everywhere, no DLL to deploy.
    set(CMAKE_DISABLE_FIND_PACKAGE_ZLIB TRUE)
    FetchContent_Declare(freetype
        URL https://download.savannah.gnu.org/releases/freetype/freetype-2.14.3.tar.xz
        URL_HASH SHA256=36bc4f1cc413335368ee656c42afca65c5a3987e8768cc28cf11ba775e785a5f
        SYSTEM)
    FetchContent_MakeAvailable(freetype)
    _gfx_require_targets("FreeType" freetype)
    add_library(Freetype::Freetype ALIAS freetype)
    add_library(gfx::freetype ALIAS freetype)
    message(STATUS "gfx: FreeType 2.14.3 fetched and built as a static library (WOFF, WOFF2, variable fonts)")
endfunction()

# gfx_require_msdfgen()
#   Provides gfx::msdfgen (msdfgen 1.13, MIT: distance fields of glyph outlines, loaded through FreeType)
#   and gfx::msdf_atlas_gen (msdf-atlas-gen 1.4, MIT: atlas packing and generation). Always fetched and
#   pinned, built static without vcpkg, Skia, SVG, PNG or the Artery Font format.
function(gfx_require_msdfgen)
    if(TARGET gfx::msdfgen)
        return()
    endif()
    gfx_require_freetype()
    foreach(_gfx_option IN ITEMS MSDFGEN_CORE_ONLY MSDFGEN_BUILD_STANDALONE MSDFGEN_USE_VCPKG MSDFGEN_USE_SKIA
                                 MSDFGEN_USE_OPENMP MSDFGEN_INSTALL MSDF_ATLAS_BUILD_STANDALONE MSDF_ATLAS_USE_VCPKG
                                 MSDF_ATLAS_USE_SKIA MSDF_ATLAS_INSTALL BUILD_SHARED_LIBS)
        set(${_gfx_option} OFF CACHE BOOL "Set by gfx_require_msdfgen()" FORCE)
    endforeach()
    foreach(_gfx_option IN ITEMS MSDFGEN_DISABLE_SVG MSDFGEN_DISABLE_PNG MSDF_ATLAS_NO_ARTERY_FONT MSDF_ATLAS_MSDFGEN_EXTERNAL)
        set(${_gfx_option} ON CACHE BOOL "Set by gfx_require_msdfgen()" FORCE)
    endforeach()
    FetchContent_Declare(msdfgen
        URL https://github.com/Chlumsky/msdfgen/archive/refs/tags/v1.13.tar.gz
        URL_HASH SHA256=93cd1ad8918c1a78c5c96e82d4f4c77f0eb86c2e7e8579a0967e54196c4b7167
        SYSTEM)
    FetchContent_Declare(msdf_atlas_gen
        URL https://github.com/Chlumsky/msdf-atlas-gen/archive/refs/tags/v1.4.tar.gz
        URL_HASH SHA256=57db9548b30905b18640ceab5011144e9d362f33a53748bef6be53dd743c9992
        SYSTEM)
    FetchContent_MakeAvailable(msdfgen msdf_atlas_gen)
    _gfx_require_targets("msdfgen" msdfgen::msdfgen-core msdfgen::msdfgen-ext msdf-atlas-gen::msdf-atlas-gen)
    _gfx_exclude_from_modules(msdfgen-core msdfgen-ext msdf-atlas-gen)
    add_library(gfx_msdfgen INTERFACE)
    add_library(gfx::msdfgen ALIAS gfx_msdfgen)
    target_link_libraries(gfx_msdfgen INTERFACE msdfgen::msdfgen-core msdfgen::msdfgen-ext)
    add_library(gfx_msdf_atlas_gen INTERFACE)
    add_library(gfx::msdf_atlas_gen ALIAS gfx_msdf_atlas_gen)
    target_link_libraries(gfx_msdf_atlas_gen INTERFACE msdf-atlas-gen::msdf-atlas-gen)
    message(STATUS "gfx: msdfgen 1.13 and msdf-atlas-gen 1.4 fetched and built as static libraries")
endfunction()

# gfx_require_harfbuzz()
#   Provides gfx::harfbuzz (text shaping) and gfx::harfbuzz_subset (font subsetting, used by the atlas
#   tool): HarfBuzz 14.2.1 (MIT), always fetched and pinned, built static without GLib, ICU, the
#   rasterizer, the vector and GPU libraries or the utilities. HarfBuzz builds its FreeType helpers (hb-ft)
#   whenever a `freetype` target exists, whatever HB_HAVE_FREETYPE says, and the UI library links HarfBuzz
#   into applications: gfx_require_freetype() configures HarfBuzz before FreeType, so HarfBuzz never links
#   FreeType, whichever function a project calls first (gfx shapes with HarfBuzz's own font functions).
function(gfx_require_harfbuzz)
    if(TARGET gfx::harfbuzz)
        return()
    endif()
    set(HB_HAVE_FREETYPE OFF CACHE BOOL "Set by gfx_require_harfbuzz()" FORCE)
    foreach(_gfx_option IN ITEMS HB_HAVE_GLIB HB_HAVE_ICU HB_HAVE_GRAPHITE2 HB_HAVE_CAIRO HB_BUILD_UTILS
                                 HB_BUILD_RASTER HB_BUILD_VECTOR HB_BUILD_GPU HB_HAVE_GOBJECT HB_HAVE_INTROSPECTION
                                 BUILD_SHARED_LIBS)
        set(${_gfx_option} OFF CACHE BOOL "Set by gfx_require_harfbuzz()" FORCE)
    endforeach()
    set(HB_BUILD_SUBSET ON CACHE BOOL "Set by gfx_require_harfbuzz()" FORCE)
    FetchContent_Declare(harfbuzz
        URL https://github.com/harfbuzz/harfbuzz/releases/download/14.2.1/harfbuzz-14.2.1.tar.xz
        URL_HASH SHA256=a54a5d8e9380a41fbb762ce367bcbf7704792dfca0d93f1bbca86c5a57902e0e
        SYSTEM)
    FetchContent_MakeAvailable(harfbuzz)
    _gfx_require_targets("HarfBuzz" harfbuzz harfbuzz-subset)
    _gfx_exclude_from_modules(harfbuzz harfbuzz-subset)
    # Optimized GCC builds report the memcmp() of HarfBuzz's hb_memcmp() wrapper with a length range GCC's
    # value-range analysis cannot exclude (-Wstringop-overread); the warning is about HarfBuzz's code only.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(harfbuzz PRIVATE -Wno-stringop-overread)
        target_compile_options(harfbuzz-subset PRIVATE -Wno-stringop-overread)
    endif()
    add_library(gfx_harfbuzz INTERFACE)
    add_library(gfx::harfbuzz ALIAS gfx_harfbuzz)
    target_link_libraries(gfx_harfbuzz INTERFACE harfbuzz)
    add_library(gfx_harfbuzz_subset INTERFACE)
    add_library(gfx::harfbuzz_subset ALIAS gfx_harfbuzz_subset)
    target_link_libraries(gfx_harfbuzz_subset INTERFACE harfbuzz-subset)
    message(STATUS "gfx: HarfBuzz 14.2.1 fetched and built as static libraries (shaping, subsetting)")
endfunction()

# gfx_require_zstd()
#   Provides gfx::zstd: zstd 1.5.7 (BSD), which compresses atlas pixels at build time and decompresses
#   them when an atlas is loaded. Always fetched and pinned (compressed bytes may differ between versions),
#   built static without programs, tests, legacy formats, dictionary builder or threads.
function(gfx_require_zstd)
    if(TARGET gfx::zstd)
        return()
    endif()
    foreach(_gfx_option IN ITEMS ZSTD_BUILD_PROGRAMS ZSTD_BUILD_TESTS ZSTD_BUILD_SHARED ZSTD_BUILD_CONTRIB ZSTD_LEGACY_SUPPORT
                                 ZSTD_MULTITHREAD_SUPPORT ZSTD_BUILD_DICTBUILDER)
        set(${_gfx_option} OFF CACHE BOOL "Set by gfx_require_zstd()" FORCE)
    endforeach()
    set(ZSTD_BUILD_STATIC ON CACHE BOOL "Set by gfx_require_zstd()" FORCE)
    FetchContent_Declare(zstd
        URL https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz
        URL_HASH SHA256=eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3
        SOURCE_SUBDIR build/cmake
        SYSTEM)
    FetchContent_MakeAvailable(zstd)
    _gfx_require_targets("zstd" libzstd_static)
    add_library(gfx_zstd INTERFACE)
    add_library(gfx::zstd ALIAS gfx_zstd)
    target_link_libraries(gfx_zstd INTERFACE libzstd_static)
    target_include_directories(gfx_zstd SYSTEM INTERFACE ${zstd_SOURCE_DIR}/lib)
    message(STATUS "gfx: zstd 1.5.7 fetched and built as a static library")
endfunction()

# gfx_require_lz4()
#   Provides gfx::lz4: the LZ4 library 1.10.0 (lib/: BSD-2-Clause; the command-line program, GPL-2.0, is not built), fast
#   and high-compression (HC) block compression, for latency-critical chunks of asset packs. Fetched and pinned; its two
#   sources compiled here as a static library.
function(gfx_require_lz4)
    if(TARGET gfx::lz4)
        return()
    endif()
    FetchContent_Declare(gfx_lz4
        URL https://github.com/lz4/lz4/releases/download/v1.10.0/lz4-1.10.0.tar.gz
        URL_HASH SHA256=537512904744b35e232912055ccf8ec66d768639ff3abe5788d90d792ec5f48b
        SOURCE_SUBDIR gfx_no_cmake_project)
    FetchContent_MakeAvailable(gfx_lz4)
    add_library(gfx_lz4 STATIC ${gfx_lz4_SOURCE_DIR}/lib/lz4.c ${gfx_lz4_SOURCE_DIR}/lib/lz4hc.c)
    add_library(gfx::lz4 ALIAS gfx_lz4)
    target_include_directories(gfx_lz4 SYSTEM PUBLIC ${gfx_lz4_SOURCE_DIR}/lib)
    set_target_properties(gfx_lz4 PROPERTIES C_STANDARD 11 POSITION_INDEPENDENT_CODE ON)
    message(STATUS "gfx: LZ4 1.10.0 fetched and built as a static library")
endfunction()

# gfx_require_ktx()
#   Provides gfx::ktx: libktx of KTX-Software 4.4.0 (Apache-2.0) reduced to KTX2 reading and writing — textures cooked by the
#   asset cooker and read by gfx::assets' TextureAsset —, with zstd supercompression through the project's zstd (KTX-Software
#   bundles its own amalgamated copy, which would clash) and zlib through its miniz wrapper; KTX1 files are recognized and refused. Not built:
#   Basis Universal (encoder and transcoder), astcenc, ETC unpacking, OpenGL and Vulkan uploads, the tools (their CMake
#   project needs Bash and git to make version.h: written here). Fetched and pinned; the archive is large (212 MB: tests).
function(gfx_require_ktx)
    if(TARGET gfx::ktx)
        return()
    endif()
    gfx_require_zstd()
    FetchContent_Declare(gfx_ktx
        URL https://github.com/KhronosGroup/KTX-Software/archive/refs/tags/v4.4.0.tar.gz
        URL_HASH SHA256=3585d76edcdcbe3a671479686f8c81c1c10339f419e4b02a9a6f19cc6e4e0612
        SOURCE_SUBDIR gfx_no_cmake_project)
    FetchContent_MakeAvailable(gfx_ktx)
    set(_gfx_ktx ${gfx_ktx_SOURCE_DIR})
    set(_gfx_ktx_generated ${CMAKE_BINARY_DIR}/gfx_ktx_generated)
    file(WRITE ${_gfx_ktx_generated}/version.h.in
         "#define LIBKTX_VERSION v4.4.0\n#define LIBKTX_DEFAULT_VERSION v4.4.0.__default__\n")
    configure_file(${_gfx_ktx_generated}/version.h.in ${_gfx_ktx_generated}/version.h COPYONLY)
    add_library(gfx_ktx STATIC
        ${_gfx_ktx}/lib/checkheader.c
        ${_gfx_ktx}/lib/filestream.c
        ${_gfx_ktx}/lib/hashlist.c
        ${_gfx_ktx}/lib/info.c
        ${_gfx_ktx}/lib/memstream.c
        ${_gfx_ktx}/lib/strings.c
        ${_gfx_ktx}/lib/swap.c
        ${_gfx_ktx}/lib/texture.c
        ${_gfx_ktx}/lib/texture1.c
        ${_gfx_ktx}/lib/texture2.c
        ${_gfx_ktx}/lib/vkformat_check.c
        ${_gfx_ktx}/lib/vkformat_check_variant.c
        ${_gfx_ktx}/lib/vkformat_str.c
        ${_gfx_ktx}/lib/vkformat_typesize.c
        ${_gfx_ktx}/lib/writer2.c
        ${_gfx_ktx}/lib/miniz_wrapper.cpp
        ${_gfx_ktx}/external/dfdutils/createdfd.c
        ${_gfx_ktx}/external/dfdutils/colourspaces.c
        ${_gfx_ktx}/external/dfdutils/interpretdfd.c
        ${_gfx_ktx}/external/dfdutils/printdfd.c
        ${_gfx_ktx}/external/dfdutils/queries.c
        ${_gfx_ktx}/external/dfdutils/vk2dfd.c)
    add_library(gfx::ktx ALIAS gfx_ktx)
    target_include_directories(gfx_ktx SYSTEM PUBLIC ${_gfx_ktx}/include)
    target_include_directories(gfx_ktx PRIVATE ${_gfx_ktx_generated} ${_gfx_ktx}/lib ${_gfx_ktx}/utils ${_gfx_ktx}/external
                                               ${_gfx_ktx}/external/basisu/transcoder ${_gfx_ktx}/external/basisu
                                               ${_gfx_ktx}/external/dfdutils)
    target_compile_definitions(gfx_ktx PUBLIC KHRONOS_STATIC
                                       PRIVATE LIBKTX KTX_FEATURE_KTX1 KTX_FEATURE_KTX2 KTX_OMIT_VULKAN=1 SUPPORT_SOFTWARE_ETC_UNPACK=0)
    # The writer for KTX2 only: KTX1's writer functions keep texture1.c's stubs, and miniz_wrapper.cpp compiles miniz itself
    # (with the writer feature it expects Basis Universal's encoder to provide it).
    set_source_files_properties(${_gfx_ktx}/lib/texture2.c ${_gfx_ktx}/lib/writer2.c ${_gfx_ktx}/lib/texture.c
                                PROPERTIES COMPILE_DEFINITIONS KTX_FEATURE_WRITE)
    target_link_libraries(gfx_ktx PRIVATE gfx::zstd)
    set_target_properties(gfx_ktx PROPERTIES C_STANDARD 11 CXX_STANDARD 17 CXX_SCAN_FOR_MODULES OFF POSITION_INDEPENDENT_CODE ON)
    message(STATUS "gfx: libktx 4.4.0 (KTX2 reading and writing, zstd and zlib supercompression) fetched and built as a static library")
endfunction()

# gfx_require_directxtex()
#   Provides gfx::directxtex: DirectXTex (may2026; MIT) and the DirectXMath headers it needs (jun2026; MIT) — DDS, TGA and
#   Radiance HDR reading, format conversion, mip generation and the BC1–BC7 encoders of the asset cooker. Built here from
#   its sources (its CMake project wants the DirectX-Headers package on MinGW; MinGW's own DXGI headers serve): no OpenMP,
#   no Direct3D 11/12 or GPU compression, no OpenEXR/libjpeg/libpng. Its header includes <windows.h>: plain translation
#   units only (CLAUDE.md §6, defect 2). Fetched and pinned.
function(gfx_require_directxtex)
    if(TARGET gfx::directxtex)
        return()
    endif()
    FetchContent_Declare(gfx_directxmath
        URL https://github.com/microsoft/DirectXMath/archive/refs/tags/jun2026.tar.gz
        URL_HASH SHA256=cb46002679b16a25fd11d0a2a13f6a7c7bf9c51bf04258fb5485e5b839da8474
        SOURCE_SUBDIR gfx_no_cmake_project)
    FetchContent_Declare(gfx_directxtex
        URL https://github.com/microsoft/DirectXTex/archive/refs/tags/may2026.tar.gz
        URL_HASH SHA256=204ae68a66fb15d87867d836efbac9ae5aa799ca2a1867024d96a8168fa3651f
        SOURCE_SUBDIR gfx_no_cmake_project)
    FetchContent_MakeAvailable(gfx_directxmath gfx_directxtex)
    set(_gfx_directxtex ${gfx_directxtex_SOURCE_DIR}/DirectXTex)
    set(_gfx_directxtex_sources)
    foreach(_gfx_name IN ITEMS BC BC4BC5 BC6HBC7 DirectXTexCompress DirectXTexConvert DirectXTexDDS DirectXTexHDR DirectXTexImage
                               DirectXTexMipmaps DirectXTexMisc DirectXTexNormalMaps DirectXTexPMAlpha DirectXTexResize DirectXTexTGA
                               DirectXTexUtil DirectXTexFlipRotate DirectXTexWIC)
        list(APPEND _gfx_directxtex_sources ${_gfx_directxtex}/${_gfx_name}.cpp)
    endforeach()
    add_library(gfx_directxtex STATIC ${_gfx_directxtex_sources})
    add_library(gfx::directxtex ALIAS gfx_directxtex)
    target_include_directories(gfx_directxtex SYSTEM PUBLIC ${_gfx_directxtex} ${gfx_directxmath_SOURCE_DIR}/Inc)
    target_link_libraries(gfx_directxtex PUBLIC ole32 windowscodecs uuid)
    target_compile_options(gfx_directxtex PRIVATE -w)
    set_target_properties(gfx_directxtex PROPERTIES CXX_STANDARD 17 CXX_SCAN_FOR_MODULES OFF POSITION_INDEPENDENT_CODE ON)
    message(STATUS "gfx: DirectXTex may2026 (+ DirectXMath jun2026) fetched and built as a static library")
endfunction()

# gfx_require_openexr()
#   Provides gfx::openexr: OpenEXR 3.4.19 (BSD-3-Clause; its vendored libdeflate: MIT, OpenJPH: BSD-2-Clause) and Imath
#   3.2.2 (BSD-3-Clause), the asset cooker's EXR reader (texture.openexr). Fetched and pinned — Imath declared here first, so
#   OpenEXR's own unpinned git fetch of it is not used —, built static without tools, examples, tests, Python or installation.
function(gfx_require_openexr)
    if(TARGET gfx::openexr)
        return()
    endif()
    set(BUILD_SHARED_LIBS OFF)
    foreach(_gfx_option IN ITEMS OPENEXR_BUILD_TOOLS OPENEXR_INSTALL_TOOLS OPENEXR_BUILD_EXAMPLES OPENEXR_INSTALL OPENEXR_INSTALL_PKG_CONFIG
                                 OPENEXR_BUILD_PYTHON OPENEXR_TEST_LIBRARIES OPENEXR_TEST_TOOLS OPENEXR_TEST_PYTHON OPENEXR_BUILD_OSS_FUZZ
                                 IMATH_INSTALL IMATH_INSTALL_PKG_CONFIG IMATH_INSTALL_TOOLS PYTHON BUILD_WEBSITE OPENEXR_INSTALL_DOCS)
        set(${_gfx_option} OFF CACHE BOOL "Set by gfx_require_openexr()" FORCE)
    endforeach()
    foreach(_gfx_option IN ITEMS OPENEXR_FORCE_INTERNAL_DEFLATE OPENEXR_FORCE_INTERNAL_OPENJPH OPENEXR_FORCE_INTERNAL_IMATH)
        set(${_gfx_option} ON CACHE BOOL "Set by gfx_require_openexr()" FORCE)
    endforeach()
    FetchContent_Declare(Imath
        URL https://github.com/AcademySoftwareFoundation/Imath/archive/refs/tags/v3.2.2.tar.gz
        URL_HASH SHA256=b4275d83fb95521510e389b8d13af10298ed5bed1c8e13efd961d91b1105e462
        SYSTEM)
    FetchContent_Declare(gfx_openexr
        URL https://github.com/AcademySoftwareFoundation/openexr/archive/refs/tags/v3.4.19.tar.gz
        URL_HASH SHA256=edcab6ca8ccdf69ee8d3efe93f7e31744716c03102aa7497a000a1f22a250754
        SYSTEM)
    FetchContent_MakeAvailable(gfx_openexr)
    _gfx_require_targets("OpenEXR" OpenEXR::OpenEXR)
    _gfx_exclude_from_modules(OpenEXR OpenEXRCore OpenEXRUtil Iex IlmThread Imath openjph)
    add_library(gfx_openexr INTERFACE)
    add_library(gfx::openexr ALIAS gfx_openexr)
    target_link_libraries(gfx_openexr INTERFACE OpenEXR::OpenEXR)
    message(STATUS "gfx: OpenEXR 3.4.19 (+ Imath 3.2.2) fetched and built as static libraries")
endfunction()

# gfx_require_meshoptimizer()
#   Provides gfx::meshoptimizer: meshoptimizer 1.1.1 (MIT) — the cooker's vertex cache, overdraw and fetch optimization and
#   vertex/index stream encoding, the runtime's decoders (MeshAsset), glTF's meshopt compression. Fetched and pinned; its
#   sources compiled here as a static library.
function(gfx_require_meshoptimizer)
    if(TARGET gfx::meshoptimizer)
        return()
    endif()
    FetchContent_Declare(gfx_meshoptimizer
        URL https://github.com/zeux/meshoptimizer/archive/refs/tags/v1.1.1.tar.gz
        URL_HASH SHA256=30cd4d28fe71bf58c614c23c87fed385bac223acbb2dfaf343d20ffc3584a083
        SOURCE_SUBDIR gfx_no_cmake_project)
    FetchContent_MakeAvailable(gfx_meshoptimizer)
    file(GLOB _gfx_meshoptimizer_sources ${gfx_meshoptimizer_SOURCE_DIR}/src/*.cpp)
    add_library(gfx_meshoptimizer STATIC ${_gfx_meshoptimizer_sources})
    add_library(gfx::meshoptimizer ALIAS gfx_meshoptimizer)
    # demo/clusterlod.h (same author, release and MIT license): the virtualized-geometry cooker's cluster level-of-detail builder.
    target_include_directories(gfx_meshoptimizer SYSTEM PUBLIC ${gfx_meshoptimizer_SOURCE_DIR}/src ${gfx_meshoptimizer_SOURCE_DIR}/demo)
    set_target_properties(gfx_meshoptimizer PROPERTIES CXX_STANDARD 17 CXX_SCAN_FOR_MODULES OFF POSITION_INDEPENDENT_CODE ON)
    message(STATUS "gfx: meshoptimizer 1.1.1 fetched and built as a static library")
endfunction()

# gfx_require_dgf()
#   Provides gfx::dgf and gfx::dgf_baker: AMD's DGF SDK 1.2.0 (MIT) — DGFLib (the Dense Geometry Format's 128-byte block
#   encoder and decoder: virtualized geometry pages cooked with GeometryCodec::DGF are decoded by gfx::assets) and DGFBaker
#   (packs a cluster's triangles into blocks: the asset cooker). Fetched and pinned; their sources compiled here without the
#   SDK's samples, tester and bundled third-party code. MinGW's <signal.h> has no SIGTRAP (DGF_ASSERT raises it): defined as
#   5 for both, and gfx installs an assertion delegate that never raises. The baker's own test unit is left out.
function(gfx_require_dgf)
    if(TARGET gfx::dgf)
        return()
    endif()
    FetchContent_Declare(gfx_dgf
        URL https://github.com/GPUOpen-LibrariesAndSDKs/DGF-SDK/archive/refs/tags/v1.2.0.tar.gz
        URL_HASH SHA256=d7a1edd8896c002c44f73f3774a3869a06c32a2a2a0bb664cce7418b50dbe1a5
        SOURCE_SUBDIR gfx_no_cmake_project)
    FetchContent_MakeAvailable(gfx_dgf)
    add_library(gfx_dgf STATIC ${gfx_dgf_SOURCE_DIR}/DGFLib/DGF.cpp)
    add_library(gfx::dgf ALIAS gfx_dgf)
    target_include_directories(gfx_dgf SYSTEM PUBLIC ${gfx_dgf_SOURCE_DIR}/DGFLib)
    target_compile_definitions(gfx_dgf PUBLIC $<$<PLATFORM_ID:Windows>:SIGTRAP=5>)
    target_compile_options(gfx_dgf PRIVATE -w)
    set_target_properties(gfx_dgf PROPERTIES CXX_STANDARD 17 CXX_SCAN_FOR_MODULES OFF POSITION_INDEPENDENT_CODE ON)
    set(_gfx_dgf_baker_sources ClusterBuilder.cpp DGFBaker.cpp DGFS.cpp DebugOutput.cpp HPG24BlockPacker.cpp Quantization.cpp
                               SAHBlockPacker.cpp StripGeneration.cpp)
    list(TRANSFORM _gfx_dgf_baker_sources PREPEND ${gfx_dgf_SOURCE_DIR}/DGFBaker/source/)
    add_library(gfx_dgf_baker STATIC ${_gfx_dgf_baker_sources})
    add_library(gfx::dgf_baker ALIAS gfx_dgf_baker)
    target_include_directories(gfx_dgf_baker SYSTEM PUBLIC ${gfx_dgf_SOURCE_DIR}/DGFBaker/include)
    target_link_libraries(gfx_dgf_baker PUBLIC gfx_dgf)
    target_compile_options(gfx_dgf_baker PRIVATE -w)
    set_target_properties(gfx_dgf_baker PROPERTIES CXX_STANDARD 20 CXX_SCAN_FOR_MODULES OFF POSITION_INDEPENDENT_CODE ON)
    message(STATUS "gfx: AMD DGF SDK 1.2.0 (DGFLib, DGFBaker) fetched and built as static libraries")
endfunction()

# gfx_require_draco()
#   Provides gfx::draco: Draco 1.5.9 (Apache-2.0) — glTF's KHR_draco_mesh_compression decoded by the scene importer (its
#   encoder is used by the tests to make compressed inputs). Fetched and pinned, built static with its own CMake project
#   without executables, tests, installation, JavaScript, Maya, Unity or transcoder support.
function(gfx_require_draco)
    if(TARGET gfx::draco)
        return()
    endif()
    set(BUILD_SHARED_LIBS OFF)
    foreach(_gfx_option IN ITEMS DRACO_TESTS DRACO_INSTALL DRACO_BUILD_EXECUTABLES DRACO_JS_GLUE DRACO_WASM DRACO_UNITY_PLUGIN DRACO_MAYA_PLUGIN
                                 DRACO_TRANSCODER_SUPPORTED DRACO_DEBUG_COMPILER_WARNINGS)
        set(${_gfx_option} OFF CACHE BOOL "Set by gfx_require_draco()" FORCE)
    endforeach()
    FetchContent_Declare(gfx_draco
        URL https://github.com/google/draco/archive/refs/tags/1.5.9.tar.gz
        URL_HASH SHA256=5b84e0e212ccc7b03ace681760a65a66fe2481a5f54df65154cfc8f0cbb87148
        SYSTEM)
    FetchContent_MakeAvailable(gfx_draco)
    _gfx_require_targets("Draco" draco::draco)
    _gfx_exclude_from_modules(draco draco_static)
    add_library(gfx_draco INTERFACE)
    add_library(gfx::draco ALIAS gfx_draco)
    target_link_libraries(gfx_draco INTERFACE draco::draco)
    target_include_directories(gfx_draco SYSTEM INTERFACE ${gfx_draco_SOURCE_DIR}/src ${gfx_draco_BINARY_DIR})
    message(STATUS "gfx: Draco 1.5.9 fetched and built as a static library")
endfunction()

# gfx_require_ogg()
#   Provides gfx::ogg: libogg 1.3.6 (BSD-3-Clause), the Ogg container — cooked Opus and Vorbis audio, read by gfx::assets
#   (through opusfile and the stream reader) and written by the asset cooker. Fetched and pinned; its two sources compiled
#   here, its config_types.h written for <stdint.h>.
function(gfx_require_ogg)
    if(TARGET gfx::ogg)
        return()
    endif()
    FetchContent_Declare(gfx_ogg
        URL https://downloads.xiph.org/releases/ogg/libogg-1.3.6.tar.gz
        URL_HASH SHA256=83e6704730683d004d20e21b8f7f55dcb3383cdf84c0daedf30bde175f774638
        SOURCE_SUBDIR gfx_no_cmake_project)
    FetchContent_MakeAvailable(gfx_ogg)
    set(_gfx_ogg_generated ${CMAKE_BINARY_DIR}/gfx_generated/ogg)
    string(CONCAT _gfx_ogg_config_types
        "#ifndef __CONFIG_TYPES_H__\n#define __CONFIG_TYPES_H__\n/* Written by gfx_require_ogg(). */\n#include <stdint.h>\n"
        "typedef int16_t ogg_int16_t;\ntypedef uint16_t ogg_uint16_t;\ntypedef int32_t ogg_int32_t;\ntypedef uint32_t ogg_uint32_t;\n"
        "typedef int64_t ogg_int64_t;\ntypedef uint64_t ogg_uint64_t;\n#endif\n")
    file(CONFIGURE OUTPUT ${_gfx_ogg_generated}/ogg/config_types.h CONTENT "${_gfx_ogg_config_types}")
    add_library(gfx_ogg STATIC ${gfx_ogg_SOURCE_DIR}/src/bitwise.c ${gfx_ogg_SOURCE_DIR}/src/framing.c)
    add_library(gfx::ogg ALIAS gfx_ogg)
    target_include_directories(gfx_ogg SYSTEM PUBLIC ${gfx_ogg_SOURCE_DIR}/include ${_gfx_ogg_generated})
    set_target_properties(gfx_ogg PROPERTIES C_STANDARD 11 POSITION_INDEPENDENT_CODE ON)
    message(STATUS "gfx: libogg 1.3.6 fetched and built as a static library")
endfunction()

# gfx_require_opus()
#   Provides gfx::opus: libopus 1.6.1 (BSD-3-Clause), the Opus codec — decoded by gfx::assets (through opusfile), encoded by
#   the asset cooker. Fetched and pinned, built static with its own CMake project without programs, tests, installation, DRED or
#   OSCE (the deep-learning features), and with SSE/SSE2 assumed and no run-time CPU dispatch (no SSE4.1/AVX2 paths): the
#   encoder then gives the same bytes on every x86-64 machine, which the derived-data cache relies on. Stack protection and
#   _FORTIFY_SOURCE off (MinGW would need libssp).
function(gfx_require_opus)
    if(TARGET gfx::opus)
        return()
    endif()
    set(BUILD_SHARED_LIBS OFF)
    set(BUILD_TESTING OFF)
    foreach(_gfx_option IN ITEMS OPUS_BUILD_SHARED_LIBRARY OPUS_BUILD_TESTING OPUS_BUILD_PROGRAMS OPUS_CUSTOM_MODES OPUS_FIXED_POINT
                                 OPUS_FLOAT_APPROX OPUS_ASSERTIONS OPUS_FUZZING OPUS_CHECK_ASM OPUS_INSTALL_PKG_CONFIG_MODULE
                                 OPUS_INSTALL_CMAKE_CONFIG_MODULE OPUS_DRED OPUS_OSCE OPUS_FAST_MATH OPUS_STACK_PROTECTOR
                                 OPUS_FORTIFY_SOURCE OPUS_X86_MAY_HAVE_SSE4_1 OPUS_X86_MAY_HAVE_AVX2)
        set(${_gfx_option} OFF CACHE BOOL "Set by gfx_require_opus()" FORCE)
    endforeach()
    foreach(_gfx_option IN ITEMS OPUS_ENABLE_FLOAT_API OPUS_HARDENING OPUS_X86_PRESUME_SSE OPUS_X86_PRESUME_SSE2)
        set(${_gfx_option} ON CACHE BOOL "Set by gfx_require_opus()" FORCE)
    endforeach()
    FetchContent_Declare(gfx_opus
        URL https://downloads.xiph.org/releases/opus/opus-1.6.1.tar.gz
        URL_HASH SHA256=6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1
        SYSTEM)
    FetchContent_MakeAvailable(gfx_opus)
    _gfx_require_targets("Opus" opus)
    # Opus adds C warning flags to its directory: no std module may be synthesized with them.
    _gfx_exclude_from_modules(opus)
    add_library(gfx_opus INTERFACE)
    add_library(gfx::opus ALIAS gfx_opus)
    target_link_libraries(gfx_opus INTERFACE opus)
    target_include_directories(gfx_opus SYSTEM INTERFACE ${gfx_opus_SOURCE_DIR}/include)
    message(STATUS "gfx: Opus 1.6.1 fetched and built as a static library")
endfunction()

# gfx_require_opusfile()
#   Provides gfx::opusfile: opusfile 0.12 (BSD-3-Clause), Ogg Opus decoding from memory with seeking, used by gfx::assets'
#   audio streams. Fetched and pinned; its sources compiled here without the HTTP stream (no OpenSSL).
function(gfx_require_opusfile)
    if(TARGET gfx::opusfile)
        return()
    endif()
    gfx_require_ogg()
    gfx_require_opus()
    FetchContent_Declare(gfx_opusfile
        URL https://downloads.xiph.org/releases/opus/opusfile-0.12.tar.gz
        URL_HASH SHA256=118d8601c12dd6a44f52423e68ca9083cc9f2bfe72da7a8c1acb22a80ae3550b
        SOURCE_SUBDIR gfx_no_cmake_project)
    FetchContent_MakeAvailable(gfx_opusfile)
    set(_gfx_opusfile_generated ${CMAKE_BINARY_DIR}/gfx_generated/opusfile)
    file(CONFIGURE OUTPUT ${_gfx_opusfile_generated}/config.h CONTENT
 "/* Written by gfx_require_opusfile(): nothing to configure. */\n")
    add_library(gfx_opusfile STATIC
        ${gfx_opusfile_SOURCE_DIR}/src/info.c
        ${gfx_opusfile_SOURCE_DIR}/src/internal.c
        ${gfx_opusfile_SOURCE_DIR}/src/opusfile.c
        ${gfx_opusfile_SOURCE_DIR}/src/stream.c)
    add_library(gfx::opusfile ALIAS gfx_opusfile)
    target_include_directories(gfx_opusfile SYSTEM PUBLIC ${gfx_opusfile_SOURCE_DIR}/include)
    target_include_directories(gfx_opusfile PRIVATE ${_gfx_opusfile_generated})
    target_compile_definitions(gfx_opusfile PRIVATE HAVE_CONFIG_H OP_DISABLE_HTTP)
    target_link_libraries(gfx_opusfile PUBLIC gfx::ogg gfx::opus)
    set_target_properties(gfx_opusfile PROPERTIES C_STANDARD 11 POSITION_INDEPENDENT_CODE ON)
    message(STATUS "gfx: opusfile 0.12 fetched and built as a static library")
endfunction()

# gfx_require_stb_vorbis()
#   Provides gfx::stb_vorbis: stb_vorbis 1.22 (MIT or public domain; the stb commit stb_image uses), Ogg Vorbis decoding from
#   memory with seeking, compiled once here (STB_VORBIS_NO_STDIO); other translation units include stb_vorbis.c with
#   STB_VORBIS_HEADER_ONLY defined.
function(gfx_require_stb_vorbis)
    if(TARGET gfx::stb_vorbis)
        return()
    endif()
    FetchContent_Declare(gfx_stb_vorbis
        URL https://raw.githubusercontent.com/nothings/stb/f1c79c02822848a9bed4315b12c8c8f3761e1296/stb_vorbis.c
        URL_HASH SHA256=4c7cb2ff1f7011e9d67950446b7eb9ca044f2e464d76bfbb0b84dd2e23e65636
        DOWNLOAD_NO_EXTRACT TRUE
        SOURCE_SUBDIR gfx_no_cmake_project)
    FetchContent_MakeAvailable(gfx_stb_vorbis)
    set(_gfx_stb_vorbis_generated ${CMAKE_BINARY_DIR}/gfx_generated/stb_vorbis)
    file(CONFIGURE OUTPUT ${_gfx_stb_vorbis_generated}/gfx_stb_vorbis.c CONTENT
        "/* Written by gfx_require_stb_vorbis(): stb_vorbis' implementation, compiled once. */\n#include \"stb_vorbis.c\"\n")
    add_library(gfx_stb_vorbis STATIC ${_gfx_stb_vorbis_generated}/gfx_stb_vorbis.c)
    add_library(gfx::stb_vorbis ALIAS gfx_stb_vorbis)
    target_include_directories(gfx_stb_vorbis SYSTEM PUBLIC ${gfx_stb_vorbis_SOURCE_DIR})
    target_compile_definitions(gfx_stb_vorbis PUBLIC STB_VORBIS_NO_STDIO)
    set_target_properties(gfx_stb_vorbis PROPERTIES C_STANDARD 11 POSITION_INDEPENDENT_CODE ON)
    message(STATUS "gfx: stb_vorbis 1.22 fetched and built as a static library")
endfunction()

# gfx_require_dr_libs()
#   Provides gfx::dr_libs: dr_wav 0.14.6, dr_flac 0.13.4 and dr_mp3 0.7.4 (public domain or MIT-0; each header from the commit
#   of its release tag), WAV, FLAC and MP3 decoding for the asset cooker's audio importer. Header only: one translation unit
#   defines the implementations.
function(gfx_require_dr_libs)
    if(TARGET gfx::dr_libs)
        return()
    endif()
    FetchContent_Declare(gfx_dr_wav
        URL https://raw.githubusercontent.com/mackron/dr_libs/35b5c392cc15456736c440a68dbe073178bbffe0/dr_wav.h
        URL_HASH SHA256=fad60f1e360d6de726efc1b9a7985610c89c551719e3f110e8b992f0e1f308cd
        DOWNLOAD_NO_EXTRACT TRUE
        SOURCE_SUBDIR gfx_no_cmake_project)
    FetchContent_Declare(gfx_dr_flac
        URL https://raw.githubusercontent.com/mackron/dr_libs/806ee9ada8ca9827b22f76827f739c290f37ba48/dr_flac.h
        URL_HASH SHA256=b8078eeb5d523502eb7964508cd7ec8450bc79d383bec90aa17fd9e2fefd9c24
        DOWNLOAD_NO_EXTRACT TRUE
        SOURCE_SUBDIR gfx_no_cmake_project)
    FetchContent_Declare(gfx_dr_mp3
        URL https://raw.githubusercontent.com/mackron/dr_libs/aec2dd20667f54acfdb66031217df6d240f56c52/dr_mp3.h
        URL_HASH SHA256=f5c8020eeebb79877184432efdd2651f24869f5bb8f379d45450fd0aed1ee915
        DOWNLOAD_NO_EXTRACT TRUE
        SOURCE_SUBDIR gfx_no_cmake_project)
    FetchContent_MakeAvailable(gfx_dr_wav gfx_dr_flac gfx_dr_mp3)
    add_library(gfx_dr_libs INTERFACE)
    add_library(gfx::dr_libs ALIAS gfx_dr_libs)
    target_include_directories(gfx_dr_libs SYSTEM INTERFACE ${gfx_dr_wav_SOURCE_DIR} ${gfx_dr_flac_SOURCE_DIR} ${gfx_dr_mp3_SOURCE_DIR})
    message(STATUS "gfx: dr_wav 0.14.6, dr_flac 0.13.4 and dr_mp3 0.7.4 fetched (header only)")
endfunction()

# gfx_require_vorbis()
#   Provides gfx::vorbis: libvorbis 1.3.7 (BSD-3-Clause) with its encoder, used only by the tests to make Ogg Vorbis inputs
#   (the runtime and the cooker decode Vorbis with stb_vorbis). Fetched and pinned; the library's sources compiled here.
function(gfx_require_vorbis)
    if(TARGET gfx::vorbis)
        return()
    endif()
    gfx_require_ogg()
    FetchContent_Declare(gfx_vorbis
        URL https://downloads.xiph.org/releases/vorbis/libvorbis-1.3.7.tar.gz
        URL_HASH SHA256=0e982409a9c3fc82ee06e08205b1355e5c6aa4c36bca58146ef399621b0ce5ab
        SOURCE_SUBDIR gfx_no_cmake_project)
    FetchContent_MakeAvailable(gfx_vorbis)
    set(_gfx_vorbis_sources)
    foreach(_gfx_source IN ITEMS mdct smallft block envelope window lsp lpc analysis synthesis psy info floor1 floor0 res0 mapping0
                                 registry codebook sharedbook lookup bitrate vorbisenc)
        list(APPEND _gfx_vorbis_sources ${gfx_vorbis_SOURCE_DIR}/lib/${_gfx_source}.c)
    endforeach()
    add_library(gfx_vorbis STATIC ${_gfx_vorbis_sources})
    add_library(gfx::vorbis ALIAS gfx_vorbis)
    target_include_directories(gfx_vorbis SYSTEM PUBLIC ${gfx_vorbis_SOURCE_DIR}/include)
    target_include_directories(gfx_vorbis PRIVATE ${gfx_vorbis_SOURCE_DIR}/lib)
    target_link_libraries(gfx_vorbis PUBLIC gfx::ogg)
    set_target_properties(gfx_vorbis PROPERTIES C_STANDARD 99 POSITION_INDEPENDENT_CODE ON)
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU" OR CMAKE_C_COMPILER_ID MATCHES "Clang")
        target_compile_options(gfx_vorbis PRIVATE -w)
    endif()
    message(STATUS "gfx: libvorbis 1.3.7 fetched and built as a static library (tests only)")
endfunction()

# gfx_require_xxhash()
#   Provides gfx::xxhash: xxHash 0.8.3 (the library: BSD-2-Clause; the command-line program, GPL-2.0, is not built), XXH3
#   checksums and hashes of asset packs at run time (core's constexpr xxhash64 stays for compile-time checks). Fetched and
#   pinned; xxhash.c compiled here as a static library.
function(gfx_require_xxhash)
    if(TARGET gfx::xxhash)
        return()
    endif()
    FetchContent_Declare(gfx_xxhash
        URL https://github.com/Cyan4973/xxHash/archive/refs/tags/v0.8.3.tar.gz
        URL_HASH SHA256=aae608dfe8213dfd05d909a57718ef82f30722c392344583d3f39050c7f29a80
        SOURCE_SUBDIR gfx_no_cmake_project)
    FetchContent_MakeAvailable(gfx_xxhash)
    add_library(gfx_xxhash STATIC ${gfx_xxhash_SOURCE_DIR}/xxhash.c)
    add_library(gfx::xxhash ALIAS gfx_xxhash)
    target_include_directories(gfx_xxhash SYSTEM PUBLIC ${gfx_xxhash_SOURCE_DIR})
    set_target_properties(gfx_xxhash PROPERTIES C_STANDARD 11 POSITION_INDEPENDENT_CODE ON)
    message(STATUS "gfx: xxHash 0.8.3 fetched and built as a static library")
endfunction()

# gfx_require_google_benchmark()
#   Provides gfx::google_benchmark: Google Benchmark 1.9.5 (Apache-2.0), the micro benchmarks' harness (asset manager,
#   docs/asset-manager-design.md §12). Fetched and pinned, built static without its own tests, installation or -Werror.
function(gfx_require_google_benchmark)
    if(TARGET gfx::google_benchmark)
        return()
    endif()
    foreach(_gfx_option IN ITEMS BENCHMARK_ENABLE_TESTING BENCHMARK_ENABLE_INSTALL BENCHMARK_ENABLE_WERROR BENCHMARK_ENABLE_GTEST_TESTS
                                 BENCHMARK_INSTALL_DOCS BENCHMARK_INSTALL_TOOLS BENCHMARK_ENABLE_DOXYGEN)
        set(${_gfx_option} OFF CACHE BOOL "Set by gfx_require_google_benchmark()" FORCE)
    endforeach()
    set(BUILD_SHARED_LIBS OFF)
    FetchContent_Declare(gfx_google_benchmark
        URL https://github.com/google/benchmark/archive/refs/tags/v1.9.5.tar.gz
        URL_HASH SHA256=9631341c82bac4a288bef951f8b26b41f69021794184ece969f8473977eaa340
        SYSTEM)
    FetchContent_MakeAvailable(gfx_google_benchmark)
    _gfx_require_targets("Google Benchmark" benchmark::benchmark)
    _gfx_exclude_from_modules(benchmark benchmark_main)
    add_library(gfx_google_benchmark INTERFACE)
    add_library(gfx::google_benchmark ALIAS gfx_google_benchmark)
    target_link_libraries(gfx_google_benchmark INTERFACE benchmark::benchmark)
    message(STATUS "gfx: Google Benchmark 1.9.5 fetched and built as a static library")
endfunction()

# gfx_require_sheenbidi()
#   Provides gfx::sheenbidi: SheenBidi (Apache-2.0), the Unicode bidirectional algorithm (UAX #9) and
#   script runs (UAX #24). An installed SheenBidi is used when present; otherwise release 3.0.0 is
#   downloaded, checked against its hash and built static (one unity source file).
function(gfx_require_sheenbidi)
    if(TARGET gfx::sheenbidi)
        return()
    endif()
    add_library(gfx_sheenbidi INTERFACE)
    add_library(gfx::sheenbidi ALIAS gfx_sheenbidi)
    if(NOT FETCHCONTENT_TRY_FIND_PACKAGE_MODE STREQUAL "NEVER")
        find_package(SheenBidi CONFIG QUIET)
    endif()
    if(TARGET SheenBidi::SheenBidi)
        message(STATUS "gfx: SheenBidi ${SheenBidi_VERSION} found")
        target_link_libraries(gfx_sheenbidi INTERFACE SheenBidi::SheenBidi)
        return()
    endif()
    set(SB_CONFIG_UNITY ON CACHE BOOL "Set by gfx_require_sheenbidi()" FORCE)
    foreach(_gfx_option IN ITEMS SB_CONFIG_EXPERIMENTAL_TEXT_API BUILD_GENERATOR BUILD_SHARED_LIBS)
        set(${_gfx_option} OFF CACHE BOOL "Set by gfx_require_sheenbidi()" FORCE)
    endforeach()
    FetchContent_Declare(sheenbidi
        URL https://github.com/Tehreer/SheenBidi/archive/refs/tags/v3.0.0.tar.gz
        URL_HASH SHA256=86c56014034739ba39a24c23eb00323b0bf6f737354f665786015fca842af786
        SYSTEM)
    FetchContent_MakeAvailable(sheenbidi)
    _gfx_require_targets("SheenBidi" SheenBidi::SheenBidi)
    _gfx_exclude_from_modules(SheenBidi)
    target_link_libraries(gfx_sheenbidi INTERFACE SheenBidi::SheenBidi)
    message(STATUS "gfx: SheenBidi 3.0.0 fetched and built as a static library")
endfunction()

# gfx_require_libunibreak()
#   Provides gfx::libunibreak: libunibreak (zlib license), line breaking (UAX #14) and grapheme and word
#   boundaries (UAX #29). An installed libunibreak (MSYS2: mingw-w64-ucrt-x86_64-libunibreak) is used when
#   present; otherwise release 7.0 is downloaded, checked against its hash and the sources of its library
#   are built static (it has no CMake project).
function(gfx_require_libunibreak)
    if(TARGET gfx::libunibreak)
        return()
    endif()
    add_library(gfx_libunibreak INTERFACE)
    add_library(gfx::libunibreak ALIAS gfx_libunibreak)
    if(NOT FETCHCONTENT_TRY_FIND_PACKAGE_MODE STREQUAL "NEVER")
        find_path(GFX_LIBUNIBREAK_INCLUDE_DIRECTORY NAMES linebreak.h graphemebreak.h)
        find_library(GFX_LIBUNIBREAK_LIBRARY NAMES libunibreak.a unibreak)
    endif()
    if(GFX_LIBUNIBREAK_INCLUDE_DIRECTORY AND GFX_LIBUNIBREAK_LIBRARY)
        message(STATUS "gfx: libunibreak found (${GFX_LIBUNIBREAK_LIBRARY})")
        target_include_directories(gfx_libunibreak SYSTEM INTERFACE ${GFX_LIBUNIBREAK_INCLUDE_DIRECTORY})
        target_link_libraries(gfx_libunibreak INTERFACE ${GFX_LIBUNIBREAK_LIBRARY})
        return()
    endif()
    FetchContent_Declare(libunibreak
        URL https://github.com/adah1972/libunibreak/releases/download/libunibreak_7_0/libunibreak-7.0.tar.gz
        URL_HASH SHA256=8c9a6e121736cd0d5c890ae3ae96f3f4010a19aa040f1dbded833a62a87717d3)
    FetchContent_MakeAvailable(libunibreak)
    # The library sources of its makefiles (the *data.c tables are included by them).
    set(_gfx_libunibreak_sources linebreak.c linebreakdata.c linebreakdef.c wordbreak.c graphemebreak.c
                                 eastasianwidthdef.c emojidef.c unibreakbase.c unibreakdef.c)
    list(TRANSFORM _gfx_libunibreak_sources PREPEND ${libunibreak_SOURCE_DIR}/src/)
    add_library(gfx_libunibreak_static STATIC ${_gfx_libunibreak_sources})
    target_include_directories(gfx_libunibreak_static SYSTEM PUBLIC ${libunibreak_SOURCE_DIR}/src)
    target_link_libraries(gfx_libunibreak INTERFACE gfx_libunibreak_static)
    message(STATUS "gfx: libunibreak 7.0 fetched and built as a static library")
endfunction()

# gfx_require_stb_truetype()
#   Provides gfx::stb_truetype: stb_truetype.h (public domain / MIT), the second font decoder (TrueType,
#   OpenType CFF, collections) and the outline source of the fallback SDF kernel. Same pinned stb commit
#   as stb_image.
function(gfx_require_stb_truetype)
    if(TARGET gfx::stb_truetype)
        return()
    endif()
    add_library(gfx_stb_truetype INTERFACE)
    add_library(gfx::stb_truetype ALIAS gfx_stb_truetype)
    FetchContent_Declare(stb_truetype
        URL https://raw.githubusercontent.com/nothings/stb/f1c79c02822848a9bed4315b12c8c8f3761e1296/stb_truetype.h
        URL_HASH SHA256=ecd30b05e0dd4fea3a13c26810dd9e1992dc379049482c393d5a19e6b5090aab
        DOWNLOAD_NO_EXTRACT TRUE)
    FetchContent_MakeAvailable(stb_truetype)
    message(STATUS "gfx: stb_truetype 1.26 fetched")
    target_include_directories(gfx_stb_truetype SYSTEM INTERFACE ${stb_truetype_SOURCE_DIR})
endfunction()

# gfx_require_ui_test_fonts()
#   Downloads the fonts the UI tests use (SIL Open Font License 1.1; never committed), checked against
#   their hashes, into <build>/ui-test-fonts, and sets GFX_UI_TEST_FONT_DIRECTORY in the caller's scope:
#   from a pinned commit of github.com/google/fonts, Noto Sans (Latin, Greek, Cyrillic), Noto Sans Arabic
#   and Noto Sans Hebrew (variable TrueType, axes wdth and wght); from a pinned commit of the release
#   branch of github.com/adobe-fonts/source-sans, Source Sans 3 as OpenType CFF, variable OpenType CFF2
#   (axis wght), WOFF and WOFF2 (of its TrueType build); with their licenses.
function(gfx_require_ui_test_fonts)
    set(_gfx_directory ${CMAKE_BINARY_DIR}/ui-test-fonts)
    set(_gfx_noto https://raw.githubusercontent.com/google/fonts/47d54ca1ebb14fd864695f1d39dc734f39017c33/ofl)
    set(_gfx_source_sans https://raw.githubusercontent.com/adobe-fonts/source-sans/87b37a2daaed80fcb8e8ccb0085c4d72ddade12e)
    set(_gfx_fonts
        "NotoSans.ttf|${_gfx_noto}/notosans/NotoSans%5Bwdth%2Cwght%5D.ttf|bfb7bb691513f12e734dc346c03a03f784912432d7e3fa8e56efcf906fe86b3d"
        "NotoSans-OFL.txt|${_gfx_noto}/notosans/OFL.txt|cee9892f9f0cc8fe882c9e9537ee6a89621d86ee7ceaf70b02e2b2b1c25c061a"
        "NotoSansArabic.ttf|${_gfx_noto}/notosansarabic/NotoSansArabic%5Bwdth%2Cwght%5D.ttf|63111b5b2e074dd48cc67692e0a2726d86ee94c1c37fe8598257b7b4e87e869e"
        "NotoSansArabic-OFL.txt|${_gfx_noto}/notosansarabic/OFL.txt|07fc70bfeb985cc1a87a8587d0a0c80bab11c86c9dc3fd95b6f0cb332f983e96"
        "NotoSansHebrew.ttf|${_gfx_noto}/notosanshebrew/NotoSansHebrew%5Bwdth%2Cwght%5D.ttf|7ef36a2c3593758cdb622e1bdef4f84523e92fbc3ccc667438dd80ff54c2de88"
        "NotoSansHebrew-OFL.txt|${_gfx_noto}/notosanshebrew/OFL.txt|9b9fe028b5ba74d231659a1bbaf0ed09b11e759d1ca6a070999e16d151616b47"
        "SourceSans3-Regular.otf|${_gfx_source_sans}/OTF/SourceSans3-Regular.otf|08df266400933d3178d081a45f94a08814c3e55b4b7dd2e0ff69cb1329f13ab6"
        "SourceSans3VF-Upright.otf|${_gfx_source_sans}/VF/SourceSans3VF-Upright.otf|3d0dfd6a3a644ab3d462a737923ffac41fb0ae007ce9ba83c24e6bfa76aa56c7"
        "SourceSans3-Regular.ttf.woff|${_gfx_source_sans}/WOFF/TTF/SourceSans3-Regular.ttf.woff|56413337e96f5764882f3e18eaa654eec27515ec7c3de3520eec9e36b25371b9"
        "SourceSans3-Regular.ttf.woff2|${_gfx_source_sans}/WOFF2/TTF/SourceSans3-Regular.ttf.woff2|53492fb3a0def77354f166a55d09b63a10855e91c206c7620a81cf56e97f8ec3"
        "SourceSans3-LICENSE.md|${_gfx_source_sans}/LICENSE.md|56af9b9c6715597e458284a474dc118a50a4150e9d547c70f7b4a33c3e6a9328")
    foreach(_gfx_font IN LISTS _gfx_fonts)
        string(REPLACE "|" ";" _gfx_parts "${_gfx_font}")
        list(GET _gfx_parts 0 _gfx_name)
        list(GET _gfx_parts 1 _gfx_url)
        list(GET _gfx_parts 2 _gfx_hash)
        set(_gfx_file ${_gfx_directory}/${_gfx_name})
        if(EXISTS ${_gfx_file})
            file(SHA256 ${_gfx_file} _gfx_actual)
            if(_gfx_actual STREQUAL _gfx_hash)
                continue()
            endif()
        endif()
        file(DOWNLOAD ${_gfx_url} ${_gfx_file} EXPECTED_HASH SHA256=${_gfx_hash} TLS_VERIFY ON STATUS _gfx_status)
        list(GET _gfx_status 0 _gfx_code)
        if(NOT _gfx_code EQUAL 0)
            list(GET _gfx_status 1 _gfx_message)
            message(FATAL_ERROR "gfx: the UI test font ${_gfx_name} could not be downloaded from ${_gfx_url}: "
                                "${_gfx_message}. Turn GFX_BUILD_TESTS off, or retry with network access.")
        endif()
    endforeach()
    message(STATUS "gfx: UI test fonts (OFL) in ${_gfx_directory}")
    set(GFX_UI_TEST_FONT_DIRECTORY ${_gfx_directory} PARENT_SCOPE)
endfunction()

# ==============================================================================
# The math library's run-time SIMD paths (docs/physics-design.md, "Math and SIMD"). gfx.core.math
# computes in constant expressions when it can, and through these libraries at run time. Both are
# header-only C, always fetched and pinned: the same version on every machine gives the same results
# (deterministic simulations). Their headers stay in the math module's global module fragment.
# ==============================================================================

# gfx_require_cglm()
#   Provides gfx::cglm: cglm 0.9.6 (MIT), SIMD vectors, matrices and quaternions (SSE/SSE2/AVX/NEON/WASM,
#   scalar elsewhere). Its static inline functions are used, not its compiled library. CGLM_ALL_UNALIGNED:
#   gfx.core.math's types are aligned, but no cglm load relies on it.
function(gfx_require_cglm)
    if(TARGET gfx::cglm)
        return()
    endif()
    FetchContent_Declare(gfx_cglm
        URL https://github.com/recp/cglm/archive/refs/tags/v0.9.6.tar.gz
        URL_HASH SHA256=be5e7d384561eb0fca59724a92b7fb44bf03e588a7eae5123a7d796002928184
        SOURCE_SUBDIR gfx-headers-only)
    FetchContent_MakeAvailable(gfx_cglm)
    add_library(gfx_cglm INTERFACE)
    add_library(gfx::cglm ALIAS gfx_cglm)
    target_include_directories(gfx_cglm SYSTEM INTERFACE ${gfx_cglm_SOURCE_DIR}/include)
    target_compile_definitions(gfx_cglm INTERFACE CGLM_ALL_UNALIGNED)
    message(STATUS "gfx: cglm 0.9.6 fetched (headers)")
endfunction()

# gfx_require_simde()
#   Provides gfx::simde: SIMD Everywhere 0.8.2 (MIT; a few test headers CC0-1.0), portable SIMD
#   intrinsics for the wide kernels over arrays (native SSE/AVX on x86, NEON on ARM, WASM SIMD, scalar
#   elsewhere), from its amalgamated release (one header per instruction set).
function(gfx_require_simde)
    if(TARGET gfx::simde)
        return()
    endif()
    FetchContent_Declare(gfx_simde
        URL https://github.com/simd-everywhere/simde/releases/download/v0.8.2/simde-amalgamated-0.8.2.tar.xz
        URL_HASH SHA256=59068edc3420e75c5ff85ecfd80a77196fb3a151227a666cc20abb313a5360bf
        SOURCE_SUBDIR gfx-headers-only)
    FetchContent_MakeAvailable(gfx_simde)
    add_library(gfx_simde INTERFACE)
    add_library(gfx::simde ALIAS gfx_simde)
    target_include_directories(gfx_simde SYSTEM INTERFACE ${gfx_simde_SOURCE_DIR})
    message(STATUS "gfx: SIMDe 0.8.2 fetched (amalgamated headers)")
endfunction()

# gfx_require_box3d()
#   Provides gfx::box3d: Box3D (Erin Catto, MIT; alpha: "the API will change"), the 3D physics engine of the physics
#   library's BOX3D backend, at main f36d061b (2026-10-20, 41 commits after the v0.1.0 release: fixes to sensors, joint
#   limits and continuous collision), from GitHub's source archive pinned by SHA-256. Built static as a subproject (its
#   samples, tests and benchmarks are top-level only), in single precision with its default SIMD (SSE2 on x86-64).
function(gfx_require_box3d)
    if(TARGET gfx::box3d)
        return()
    endif()
    set(BUILD_SHARED_LIBS OFF)
    set(BOX3D_DOUBLE_PRECISION OFF CACHE BOOL "Box3D large worlds (the gfx backend is single precision)" FORCE)
    FetchContent_Declare(gfx_box3d
        URL https://github.com/erincatto/box3d/archive/f36d061ba26998c87cb7dc593a4065aaa03fb7eb.tar.gz
        URL_HASH SHA256=b035dce6997edccc89e17b74ffc18cadc0c2318ecdacfcf5fa5173b824df17ed
        SYSTEM
        EXCLUDE_FROM_ALL)
    FetchContent_MakeAvailable(gfx_box3d)
    _gfx_exclude_from_modules(box3d)
    add_library(gfx::box3d ALIAS box3d)
    message(STATUS "gfx: Box3D f36d061b fetched (static)")
endfunction()

# gfx_require_cgltf()
#   Provides gfx::cgltf: cgltf 1.15 (Johannes Kuhlmann, MIT), the glTF 2.0 reader of the animation importer: its single
#   header pinned by commit (360db1a9) and SHA-256, compiled once into a static C library.
function(gfx_require_cgltf)
    if(TARGET gfx::cgltf)
        return()
    endif()
    FetchContent_Declare(gfx_cgltf
        URL https://raw.githubusercontent.com/jkuhlmann/cgltf/360db1a95480fe102ae9c69b27c5d101167ff5ba/cgltf.h
        URL_HASH SHA256=e378a21c084bf1f288bb799de827bb26906efb024255f1ecf1705ea13f11c6ec
        DOWNLOAD_NO_EXTRACT TRUE
        SOURCE_DIR ${CMAKE_BINARY_DIR}/_deps/cgltf/include)
    FetchContent_MakeAvailable(gfx_cgltf)
    file(CONFIGURE OUTPUT ${CMAKE_BINARY_DIR}/_deps/cgltf/cgltf_implementation.c
         CONTENT "// cgltf's implementation, compiled once (generated by gfx_require_cgltf()).\n#define CGLTF_IMPLEMENTATION\n#include <cgltf.h>\n")
    add_library(gfx_cgltf STATIC ${CMAKE_BINARY_DIR}/_deps/cgltf/cgltf_implementation.c)
    add_library(gfx::cgltf ALIAS gfx_cgltf)
    target_include_directories(gfx_cgltf SYSTEM PUBLIC ${CMAKE_BINARY_DIR}/_deps/cgltf/include)
    set_target_properties(gfx_cgltf PROPERTIES FOLDER "Dependencies")
    message(STATUS "gfx: cgltf 1.15 fetched (static)")
endfunction()

# gfx_require_ufbx()
#   Provides gfx::ufbx: ufbx 0.23.1 (Samuli Raivio, MIT or public domain), the FBX and OBJ reader of the animation importer:
#   ufbx.h and ufbx.c pinned by commit (26a482ae) and SHA-256, compiled into a static C library.
function(gfx_require_ufbx)
    if(TARGET gfx::ufbx)
        return()
    endif()
    FetchContent_Declare(gfx_ufbx_header
        URL https://raw.githubusercontent.com/ufbx/ufbx/26a482ae66871d7de36eb722aa060bce95bce274/ufbx.h
        URL_HASH SHA256=f787be529af577efc04f3e3e735844a08556718dbb613d1211c2b313d72895dc
        DOWNLOAD_NO_EXTRACT TRUE
        SOURCE_DIR ${CMAKE_BINARY_DIR}/_deps/ufbx/include)
    FetchContent_Declare(gfx_ufbx_source
        URL https://raw.githubusercontent.com/ufbx/ufbx/26a482ae66871d7de36eb722aa060bce95bce274/ufbx.c
        URL_HASH SHA256=4a956c26a708e40d82ecb0aeaee54da709d5ba7c144c9642174970059bda7e1d
        DOWNLOAD_NO_EXTRACT TRUE
        SOURCE_DIR ${CMAKE_BINARY_DIR}/_deps/ufbx/source)
    FetchContent_MakeAvailable(gfx_ufbx_header gfx_ufbx_source)
    add_library(gfx_ufbx STATIC ${CMAKE_BINARY_DIR}/_deps/ufbx/source/ufbx.c)
    add_library(gfx::ufbx ALIAS gfx_ufbx)
    target_include_directories(gfx_ufbx SYSTEM PUBLIC ${CMAKE_BINARY_DIR}/_deps/ufbx/include)
    set_target_properties(gfx_ufbx PROPERTIES FOLDER "Dependencies")
    message(STATUS "gfx: ufbx 0.23.1 fetched (static)")
endfunction()

# gfx_require_assimp()
#   Provides gfx::assimp: the Open Asset Import Library 6.0.6 (BSD-3-Clause; its bundled zlib, pugixml, rapidjson and
#   minizip are zlib/MIT licensed), the animation importer's reader of BVH, Collada and the other formats below, from
#   GitHub's source archive of the v6.0.6 tag pinned by SHA-256. Built static as a subproject in single precision with the
#   importers listed here only (no exporter, no tool, no test) and its own zlib, without warnings as errors.
function(gfx_require_assimp)
    if(TARGET gfx::assimp)
        return()
    endif()
    set(BUILD_SHARED_LIBS OFF)
    foreach(_gfx_option IN ITEMS ASSIMP_BUILD_ALL_IMPORTERS_BY_DEFAULT ASSIMP_BUILD_ALL_EXPORTERS_BY_DEFAULT ASSIMP_BUILD_TESTS
                                 ASSIMP_INSTALL_TESTS ASSIMP_BUILD_ASSIMP_TOOLS ASSIMP_BUILD_SAMPLES ASSIMP_INSTALL
                                 ASSIMP_WARNINGS_AS_ERRORS ASSIMP_BUILD_DOCS ASSIMP_INJECT_DEBUG_POSTFIX ASSIMP_BUILD_USE_CCACHE
                                 ASSIMP_BUILD_DRACO ASSIMP_DOUBLE_PRECISION ASSIMP_OPT_BUILD_PACKAGES ASSIMP_COVERALLS ASSIMP_ASAN
                                 ASSIMP_UBSAN ASSIMP_INSTALL_PDB ASSIMP_BUILD_FRAMEWORK)
        set(${_gfx_option} OFF CACHE BOOL "Set by gfx_require_assimp()" FORCE)
    endforeach()
    foreach(_gfx_option IN ITEMS ASSIMP_NO_EXPORT ASSIMP_BUILD_ZLIB ASSIMP_IGNORE_GIT_HASH)
        set(${_gfx_option} ON CACHE BOOL "Set by gfx_require_assimp()" FORCE)
    endforeach()
    foreach(_gfx_format IN ITEMS BVH COLLADA X MD5 SMD IQM 3DS PLY STL GLTF FBX OBJ)
        set(ASSIMP_BUILD_${_gfx_format}_IMPORTER ON CACHE BOOL "Set by gfx_require_assimp()" FORCE)
    endforeach()
    FetchContent_Declare(gfx_assimp
        URL https://github.com/assimp/assimp/archive/refs/tags/v6.0.6.tar.gz
        URL_HASH SHA256=5f7ed412b76575621df0525a762b31da5874afff352b3a890c6308db4ac7204c
        SYSTEM
        EXCLUDE_FROM_ALL)
    FetchContent_MakeAvailable(gfx_assimp)
    _gfx_exclude_from_modules(assimp zlibstatic)
    add_library(gfx::assimp ALIAS assimp)
    message(STATUS "gfx: assimp 6.0.6 fetched (static: BVH, Collada, X, MD5, SMD, IQM, 3DS, PLY, STL, glTF, FBX, OBJ)")
endfunction()
