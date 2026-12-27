# ==============================================================================
# The water library (docs/water-design.md): rivers and lakes as shallow water, simulated by compute passes on any device of the
# graphics library.
#   gfx::water   waters, what steps them on their own (WaterSimulation), and what lets others step them (WaterSolver: the GPU
#                physics backend's worlds) (`import gfx.water;`). It takes the physics library's shapes and layers, and no
#                physics backend: the build checks what it links (gfx_require_decoupled) and what its sources import (tests/water).
#   gfx::water_physics    waters in a physics world of any backend, its bodies floating in them (`import gfx.water.physics;`)
#   gfx::water_renderer   drawing them: the surface as it is, or finely around a player (`import gfx.water.renderer;`)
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
            simulation/floating.cppm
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
        simulation/simulation.cpp
        simulation/floating.cpp)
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
        shaders/water_carry.comp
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

# ------------------------------------------------------------------------------ in physics worlds
# Waters in a physics world of any backend (`import gfx.water.physics;`): on the simulation, which never depends on it, and on the world
# framework; no backend.
add_library(gfx_water_physics)
add_library(gfx::water_physics ALIAS gfx_water_physics)
target_sources(gfx_water_physics
    PUBLIC
        FILE_SET public_modules TYPE CXX_MODULES
        BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        FILES
            physics/water_physics.cppm
    PRIVATE
        physics/water_physics.cpp)
target_compile_features(gfx_water_physics PUBLIC cxx_std_23)
target_link_libraries(gfx_water_physics
    PUBLIC gfx::water gfx::physics_components
    PRIVATE gfx::project_options)
gfx_require_decoupled(gfx_water_physics FORBIDDEN gfx_physics gfx_physics_gpu_xpbd gfx_platform gfx_platform_graphics gfx_ui
    gfx_ui_platform gfx_ui_atlas_tools gfx_camera gfx_water_renderer)

# ------------------------------------------------------------------------------ drawing
# What a water shows, drawn with the graphics library (`import gfx.water.renderer;`): on the simulation, which never depends on it.
add_library(gfx_water_renderer)
add_library(gfx::water_renderer ALIAS gfx_water_renderer)
target_sources(gfx_water_renderer
    PUBLIC
        FILE_SET public_modules TYPE CXX_MODULES
        BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        FILES
            renderer/renderer.cppm
            renderer/surface_renderer.cppm
            renderer/near_water.cppm
    PRIVATE
        renderer/surface_renderer.cpp
        renderer/near_water.cpp)
target_compile_features(gfx_water_renderer PUBLIC cxx_std_23)
target_link_libraries(gfx_water_renderer
    PUBLIC gfx::water
    PRIVATE gfx::project_options)
gfx_add_shaders(gfx_water_renderer
    MODULE gfx.water.renderer.shaders
    NAMESPACE gfx::water::drawing_shaders
    SHADERS
        renderer/shaders/near_base.frag
        renderer/shaders/near_base.vert
        renderer/shaders/near_caustics.frag
        renderer/shaders/near_caustics.vert
        renderer/shaders/near_extend.comp
        renderer/shaders/near_far.frag
        renderer/shaders/near_far.vert
        renderer/shaders/near_mesh_far.frag
        renderer/shaders/near_mesh_window.frag
        renderer/shaders/near_patch.frag
        renderer/shaders/near_patch.tesc
        renderer/shaders/near_patch.tese
        renderer/shaders/near_patch.vert
        renderer/shaders/near_ripple_sources.comp
        renderer/shaders/near_ripples.comp
        renderer/shaders/near_sky.frag
        renderer/shaders/near_sky.vert
        renderer/shaders/near_spray.frag
        renderer/shaders/near_spray.vert
        renderer/shaders/near_surface.comp
        renderer/shaders/near_waves.comp
        renderer/shaders/water_curtain.frag
        renderer/shaders/water_curtain.vert
        renderer/shaders/water_line.frag
        renderer/shaders/water_line.vert
        renderer/shaders/water_surface.frag
        renderer/shaders/water_surface.vert
    INCLUDE_DIRECTORIES renderer/shaders ${GFX_WATER_SHADER_INCLUDE_DIRECTORY})
gfx_require_decoupled(gfx_water_renderer FORBIDDEN gfx_physics gfx_physics_gpu_xpbd gfx_platform gfx_platform_graphics gfx_ui
    gfx_ui_platform gfx_ui_atlas_tools gfx_camera)
