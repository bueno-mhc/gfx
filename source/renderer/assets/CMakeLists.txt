# ==============================================================================
# gfx::renderer_assets (render-design.md R8, then R13): the renderer's bridge to the asset manager (`import gfx.renderer.assets;`).
# R8 builds its virtualized-geometry part: GeometryPageSource, the renderer's VirtualGeometrySource over a GeometryPageProvider's
# streamed pages (the hierarchy traversed on the GPU, the pages the views want fed back to the provider). Neither the renderer nor
# the asset manager depends on the other; this bridge depends on both.
# ==============================================================================
add_library(gfx_renderer_assets)
add_library(gfx::renderer_assets ALIAS gfx_renderer_assets)
target_sources(gfx_renderer_assets
    PUBLIC
        FILE_SET public_modules TYPE CXX_MODULES
        BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        FILES renderer_assets.cppm
    PRIVATE geometry_page_source.cpp streaming_feedback.cpp texture_page_source.cpp)
target_compile_features(gfx_renderer_assets PUBLIC cxx_std_23)
target_link_libraries(gfx_renderer_assets
    PUBLIC gfx::renderer gfx::assets_graphics
    PRIVATE gfx::project_options)

# The traversal reads the asset manager's GLSL (the geometry's records and page table) and writes the renderer's (its records).
gfx_add_shaders(gfx_renderer_assets
    MODULE gfx.renderer.assets.shaders
    NAMESPACE gfx::renderer_assets::shaders
    INCLUDE_DIRECTORIES ${GFX_ASSETS_SHADER_INCLUDE_DIRECTORIES} ${GFX_RENDERER_SHADER_INCLUDE_DIRECTORIES}
    DEPENDS ${GFX_ASSETS_SHADER_DEPENDENCIES} ${GFX_RENDERER_SHADER_DEPENDENCIES}
    SHADERS shaders/geometry_selection.comp)

gfx_require_decoupled(gfx_renderer_assets FORBIDDEN gfx_platform gfx_platform_graphics gfx_ui gfx_ui_platform gfx_ui_atlas_tools
                      gfx_physics_components gfx_physics gfx_physics_gpu_xpbd
                      gfx_animation gfx_animation_import gfx_animation_gpu gfx_animation_physics gfx_animation_gpu_physics)
