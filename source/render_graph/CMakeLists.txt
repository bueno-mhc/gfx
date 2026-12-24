# ==============================================================================
# The render graph (docs/render-design.md, `import gfx.render_graph;`): passes and the resources they access, declared
# each frame, compiled (validation, culling, ordering, queues, barriers, lifetimes, aliasing) and executed. It depends on
# the core and graphics libraries only (checked by gfx_require_decoupled and the import scan in tests/render_graph).
# ==============================================================================
include(GfxDecoupling)

add_library(gfx_render_graph)
add_library(gfx::render_graph ALIAS gfx_render_graph)
target_sources(gfx_render_graph
    PUBLIC
        FILE_SET public_modules TYPE CXX_MODULES
        BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        FILES
            enums.cppm
            handles.cppm
            errors.cppm
            descriptions.cppm
            plan.cppm
            graph.cppm
            render_graph.cppm
    PRIVATE
        FILE_SET private_modules TYPE CXX_MODULES
        BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        FILES
            state.cppm
    PRIVATE
        errors.cpp
        graph.cpp
        compiler.cpp
        execution.cpp
        dump.cpp)

target_compile_features(gfx_render_graph PUBLIC cxx_std_23)
target_link_libraries(gfx_render_graph
    PUBLIC gfx::graphics
    PRIVATE gfx::project_options)

set(GFX_RENDER_GRAPH_FORBIDDEN_DEPENDENCIES
    gfx_profiler gfx_profiler_graphics gfx_platform gfx_platform_graphics gfx_ui gfx_ui_platform gfx_ui_atlas_tools
    gfx_physics_common gfx_physics_components gfx_physics gfx_physics_gpu_xpbd gfx_camera
    gfx_animation gfx_animation_import gfx_animation_gpu gfx_animation_physics gfx_animation_gpu_physics
    gfx_assets gfx_asset_import gfx_assets_graphics gfx_assets_physics gfx_assets_animation gfx_assets_ui
    CACHE INTERNAL "Targets the render graph must not depend on")
gfx_require_decoupled(gfx_render_graph FORBIDDEN ${GFX_RENDER_GRAPH_FORBIDDEN_DEPENDENCIES})
