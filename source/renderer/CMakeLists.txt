# ==============================================================================
# The renderer (docs/render-design.md, `import gfx.renderer;`): a GPU-driven renderer on the render graph. It depends on the
# graphics library, the render graph and the camera library only (gfx_require_decoupled below; the import scan in
# tests/renderer); assets, physics, animation, water and the UI reach it through bridges.
# ==============================================================================
include(GfxDecoupling)

add_library(gfx_renderer)
add_library(gfx::renderer ALIAS gfx_renderer)
target_sources(gfx_renderer
    PUBLIC
        FILE_SET public_modules TYPE CXX_MODULES
        BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        FILES
            enums.cppm
            handles.cppm
            errors.cppm
            records.cppm
            culling.cppm
            scene.cppm
            views.cppm
            renderer.cppm
    PRIVATE
        scene.cpp
        views.cpp)

target_compile_features(gfx_renderer PUBLIC cxx_std_23)
target_link_libraries(gfx_renderer
    PUBLIC gfx::render_graph gfx::camera
    PRIVATE gfx::project_options)

# The shaders, embedded as SPIR-V (module gfx.renderer.shaders); their include is the GPU scene's layout, which applications'
# shaders may include too: GFX_RENDERER_SHADER_INCLUDE_DIRECTORY.
set(GFX_RENDERER_SHADER_INCLUDE_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/shaders/include
    CACHE INTERNAL "Include directory of the renderer's GLSL (gfx/renderer/scene.glsl)")
gfx_add_shaders(gfx_renderer
    MODULE gfx.renderer.shaders
    NAMESPACE gfx::renderer::shaders
    INCLUDE_DIRECTORIES shaders/include
    SHADERS
        shaders/renderer_scatter.comp
        shaders/renderer_prepare.comp
        shaders/renderer_cull.comp
        shaders/renderer_depth_pyramid.comp
        shaders/renderer_visibility.vert
        shaders/renderer_visibility.frag
        shaders/renderer_resolve.comp
        shaders/renderer_output.comp)

set(GFX_RENDERER_FORBIDDEN_DEPENDENCIES
    gfx_profiler gfx_profiler_graphics gfx_platform gfx_platform_graphics gfx_ui gfx_ui_platform gfx_ui_atlas_tools
    gfx_physics_components gfx_physics gfx_physics_gpu_xpbd
    gfx_animation gfx_animation_import gfx_animation_gpu gfx_animation_physics gfx_animation_gpu_physics
    gfx_assets gfx_asset_import gfx_assets_graphics gfx_assets_physics gfx_assets_animation gfx_assets_ui
    CACHE INTERNAL "Targets the renderer must not depend on")
gfx_require_decoupled(gfx_renderer FORBIDDEN ${GFX_RENDERER_FORBIDDEN_DEPENDENCIES})
