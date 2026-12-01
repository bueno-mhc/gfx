# ==============================================================================
# The asset libraries (docs/asset-manager-design.md). AM0 builds the runtime's foundation and core:
#   gfx::assets   enumerations, handles and GUIDs, errors, the foundation (lock-free queues, sharded counters, Task
#                 coroutines) and the core (asset types, sources, GUID redirects, the AssetManager: asset table, entry words,
#                 requests, references, bundles, coroutine loads, the pump) (`import gfx.assets;`), on gfx::core and the
#                 profiler only: no graphics, platform, UI, physics or animation, which the build checks
#                 (gfx_require_decoupled) along with the modules its sources import (tests/assets).
# ==============================================================================
include(GfxDecoupling)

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
            core/core.cppm
            core/types.cppm
            core/source.cppm
            core/manager.cppm
    PRIVATE
        errors.cpp
        foundation/counters.cpp
        core/source.cpp
        core/manager.cpp)

target_compile_features(gfx_assets PUBLIC cxx_std_23)
target_link_libraries(gfx_assets
    PUBLIC gfx::core gfx::profiler
    PRIVATE gfx::project_options)
gfx_require_decoupled(gfx_assets FORBIDDEN ${GFX_ASSETS_FORBIDDEN_DEPENDENCIES})
