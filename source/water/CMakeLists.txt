# ==============================================================================
# The water library (docs/water-design.md): rivers and lakes as shallow water, simulated by compute passes on any device of the
# graphics library.
#   gfx::water   waters, what steps them on their own (WaterSimulation), and what lets others step them (WaterSolver: the GPU
#                physics backend's worlds) (`import gfx.water;`). It takes the physics library's shapes and layers, and no
#                physics backend: the build checks what it links (gfx_require_decoupled) and what its sources import (tests/water).
# Shaders that read what a water shows include gfx/water/water.glsl: they add GFX_WATER_SHADER_INCLUDE_DIRECTORY to their
# gfx_add_shaders() include directories.
# ==============================================================================
include(GfxDecoupling)
include(GfxShaders)

add_library(gfx_water)
add_library(gfx::water ALIAS gfx_water)
target_sources(gfx_water
    PUBLIC
        FILE_SET public_modules TYPE CXX_MODULES
        BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        FILES
            water.cppm
            enums.cppm
            handles.cppm
            errors.cppm
            interface/water_object.cppm
            solver/solver.cppm
            simulation/simulation.cppm
    PRIVATE
        FILE_SET internal_modules TYPE CXX_MODULES
        BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        FILES
            solver/shared.cppm
            solver/quadtree.cppm
            solver/views.cppm
    PRIVATE
        errors.cpp
        bathymetry.cpp
        solver/solver.cpp
        solver/pieces.cpp
        solver/quadtree.cpp
        solver/views.cpp
        solver/debug_lines.cpp
        simulation/simulation.cpp)
target_compile_features(gfx_water PUBLIC cxx_std_23)
target_link_libraries(gfx_water
    PUBLIC gfx::physics_components gfx::physics_gpu_common gfx::graphics gfx::profiler_graphics
    PRIVATE gfx::project_options)
gfx_add_shaders(gfx_water
    MODULE gfx.water.shaders
    NAMESPACE gfx::water::shaders
    SHADERS
        shaders/water_tiles.comp
        shaders/water_marks.comp
        shaders/water_obstacles.comp
        shaders/water_couple.comp
        shaders/water_body_cells.comp
        shaders/water_bodies.comp
        shaders/water_pressure.comp
        shaders/water_ghosts.comp
        shaders/water_seams.comp
        shaders/water_update.comp
        shaders/water_summaries.comp
        shaders/water_render.comp
        shaders/water_debug.comp
        shaders/water_query.comp
    INCLUDE_DIRECTORIES shaders ${GFX_PHYSICS_GPU_COMMON_SHADER_DIRECTORY})
set(GFX_WATER_SHADER_INCLUDE_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/shaders/include
    CACHE INTERNAL "Include directory of the water library's GLSL header")
gfx_require_decoupled(gfx_water FORBIDDEN gfx_physics gfx_physics_gpu_xpbd gfx_platform gfx_platform_graphics gfx_ui gfx_ui_platform
    gfx_ui_atlas_tools gfx_camera)
