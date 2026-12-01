# ==============================================================================
# The asset libraries (docs/asset-manager-design.md). AM0 builds the runtime's foundation and core:
#   gfx::assets   enumerations, handles and GUIDs, errors, the foundation (lock-free queues, sharded counters, Task
#                 coroutines) and the core (asset types, sources, GUID redirects, the AssetManager: asset table, entry words,
#                 requests, references, bundles, coroutine loads, the pump) (`import gfx.assets;`), on gfx::core and the
#                 profiler only: no graphics, platform, UI, physics or animation, which the build checks
#                 (gfx_require_decoupled) along with the modules its sources import (tests/assets).
#                 AM1 adds the storage layer (`gfx.assets.storage`): XXH3 checksums, zstd and LZ4 chunks, normalized paths,
#                 the `.gfxpack` format (docs/asset-formats.md), IO backends (completion port, thread pool, fault
#                 injection), mapped files, the read planner, the virtual filesystem and PackAssetSource; the operating
#                 system's files and the codecs in plain translation units behind std-free headers (native_files, codecs).
# ==============================================================================
include(GfxDecoupling)
include(GfxDependencies)
gfx_require_zstd()
gfx_require_lz4()
gfx_require_xxhash()

set(GFX_ASSETS_FORBIDDEN_DEPENDENCIES gfx gfx_platform gfx_platform_graphics gfx_ui gfx_ui_platform gfx_ui_atlas_tools
    gfx_physics_common gfx_physics_components gfx_physics gfx_camera
    gfx_animation gfx_animation_import gfx_animation_gpu gfx_animation_physics
    CACHE INTERNAL "Targets the asset runtime must not depend on")

add_library(gfx_assets)
add_library(gfx::assets ALIAS gfx_assets)
target_sources(gfx_assets
    PUBLIC
        FILE_SET public_modules TYPE CXX_MODULES
        BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        FILES
            assets.cppm
            enums.cppm
            handles.cppm
            errors.cppm
            foundation/foundation.cppm
            foundation/queues.cppm
            foundation/counters.cppm
            foundation/task.cppm
            foundation/histogram.cppm
            core/core.cppm
            core/gpu.cppm
            core/types.cppm
            core/source.cppm
            core/residency.cppm
            core/manager.cppm
            storage/storage.cppm
            storage/codecs.cppm
            storage/paths.cppm
            storage/pack.cppm
            storage/io.cppm
            storage/filesystem.cppm
            storage/pack_source.cppm
    PRIVATE
        errors.cpp
        foundation/counters.cpp
        core/gpu.cpp
        core/source.cpp
        core/residency.cpp
        core/manager.cpp
        storage/codecs_module.cpp
        storage/paths.cpp
        storage/pack.cpp
        storage/io.cpp
        storage/filesystem.cpp
        storage/pack_source.cpp
        storage/codecs.cpp         # plain translation unit: xxHash, zstd and LZ4 headers
        storage/native_files.cpp)  # plain translation unit: <windows.h> (or POSIX) files, completion ports, mappings

target_compile_features(gfx_assets PUBLIC cxx_std_23)
target_link_libraries(gfx_assets
    PUBLIC gfx::core gfx::profiler
    # xxHash before LZ4: LZ4's lib/ holds an older xxhash.h of its own, and include directories follow this order.
    PRIVATE gfx::project_options gfx::xxhash gfx::zstd gfx::lz4)
gfx_require_decoupled(gfx_assets FORBIDDEN ${GFX_ASSETS_FORBIDDEN_DEPENDENCIES})

# ------------------------------------------------------------------------------
# gfx::assets_graphics (AM3): the bridge to the graphics library — GraphicsGpuSink, the GpuSink of gfx::assets over a
# gfx Device (`import gfx.assets.graphics;`). The runtime above stays free of graphics.
# ------------------------------------------------------------------------------
if(GFX_BUILD_ASSETS_GRAPHICS)
    add_library(gfx_assets_graphics)
    add_library(gfx::assets_graphics ALIAS gfx_assets_graphics)
    target_sources(gfx_assets_graphics
        PUBLIC
            FILE_SET public_modules TYPE CXX_MODULES
            BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
            FILES graphics/graphics.cppm
        PRIVATE graphics/graphics_gpu_sink.cpp)
    target_compile_features(gfx_assets_graphics PUBLIC cxx_std_23)
    target_link_libraries(gfx_assets_graphics
        PUBLIC gfx::assets gfx::graphics
        PRIVATE gfx::project_options)
    gfx_require_decoupled(gfx_assets_graphics FORBIDDEN gfx_platform gfx_platform_graphics gfx_ui gfx_ui_platform gfx_ui_atlas_tools
                          gfx_physics_common gfx_physics_components gfx_physics gfx_camera
                          gfx_animation gfx_animation_import gfx_animation_gpu gfx_animation_physics)
endif()
