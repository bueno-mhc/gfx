# ==============================================================================
# The renderer (docs/render-design.md, `import gfx.renderer;`): a GPU-driven renderer on the render graph. It depends on the
# graphics library, the render graph and the camera library only (gfx_require_decoupled below; the import scan in
# tests/renderer); assets, physics, animation, water and the UI reach it through bridges.
# ==============================================================================
include(GfxDecoupling)

# The renderer's enumerations and GPU records: a library of their own, so the build-time tool writing the records' GLSL
# (gfx_renderer_shader_records) does not depend on the renderer whose shaders include it.
add_library(gfx_renderer_records)
add_library(gfx::renderer_records ALIAS gfx_renderer_records)
target_sources(gfx_renderer_records
    PUBLIC
        FILE_SET public_modules TYPE CXX_MODULES
        BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        FILES
            enums.cppm
            records.cppm)
target_compile_features(gfx_renderer_records PUBLIC cxx_std_23)
target_link_libraries(gfx_renderer_records
    PUBLIC gfx::gfx
    PRIVATE gfx::project_options)

# The GLSL of the records and of the constants the shaders use (gfx/renderer/records.glsl), written at build time from their C++
# descriptions and rewritten only when its text changes.
set(_gfx_renderer_generated_shaders ${CMAKE_CURRENT_BINARY_DIR}/shaders/include)
add_executable(gfx_renderer_shader_records tools/shader_records.cpp)
target_link_libraries(gfx_renderer_shader_records PRIVATE gfx::renderer_records gfx::project_options)
include(GfxRuntimeDeployment)
gfx_deploy_runtime_dependencies(gfx_renderer_shader_records)
add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/shader_records.stamp
    BYPRODUCTS ${_gfx_renderer_generated_shaders}/gfx/renderer/records.glsl
    COMMAND gfx_renderer_shader_records ${_gfx_renderer_generated_shaders}
    COMMAND ${CMAKE_COMMAND} -E touch ${CMAKE_CURRENT_BINARY_DIR}/shader_records.stamp
    DEPENDS gfx_renderer_shader_records
    COMMENT "Writing the GLSL of the renderer's GPU records"
    VERBATIM)
add_custom_target(gfx_renderer_shader_records_glsl ALL DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/shader_records.stamp)
set(GFX_RENDERER_RECORDS_GLSL ${_gfx_renderer_generated_shaders}/gfx/renderer/records.glsl
    CACHE INTERNAL "The generated GLSL of the renderer's records (gfx/renderer/records.glsl)")

add_library(gfx_renderer)
add_library(gfx::renderer ALIAS gfx_renderer)
target_sources(gfx_renderer
    PUBLIC
        FILE_SET public_modules TYPE CXX_MODULES
        BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        FILES
            handles.cppm
            errors.cppm
            culling.cppm
            ies.cppm
            shading.cppm
            atmosphere.cppm
            environment.cppm
            shadowing.cppm
            runtime_textures.cppm
            screen_space.cppm
            post.cppm
            tracing.cppm
            probes.cppm
            scene.cppm
            views.cppm
            renderer.cppm
    PRIVATE
        atmosphere.cpp
        environment.cpp
        ies.cpp
        scene.cpp
        shadowing.cpp
        runtime_textures.cpp
        screen_space.cpp
        post.cpp
        tracing.cpp
        probes.cpp
        views.cpp)

target_compile_features(gfx_renderer PUBLIC cxx_std_23)
target_link_libraries(gfx_renderer
    PUBLIC gfx::renderer_records gfx::render_graph gfx::camera
    PRIVATE gfx::project_options)

# The shaders, embedded as SPIR-V (module gfx.renderer.shaders); their includes are the GPU scene's layout, which applications'
# shaders may include too: GFX_RENDERER_SHADER_INCLUDE_DIRECTORIES (the written one and the generated one) and
# GFX_RENDERER_SHADER_DEPENDENCIES (gfx_add_shaders' DEPENDS).
set(GFX_RENDERER_SHADER_INCLUDE_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/shaders/include
    CACHE INTERNAL "Include directory of the renderer's GLSL (gfx/renderer/scene.glsl)")
set(GFX_RENDERER_SHADER_INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/shaders/include ${_gfx_renderer_generated_shaders}
    CACHE INTERNAL "Include directories of the renderer's GLSL, the generated records included")
set(GFX_RENDERER_SHADER_DEPENDENCIES gfx_renderer_shader_records_glsl ${GFX_RENDERER_RECORDS_GLSL}
    CACHE INTERNAL "What shaders including the renderer's GLSL depend on (the generated records)")
gfx_add_shaders(gfx_renderer
    MODULE gfx.renderer.shaders
    NAMESPACE gfx::renderer::shaders
    INCLUDE_DIRECTORIES ${GFX_RENDERER_SHADER_INCLUDE_DIRECTORIES}
    DEPENDS ${GFX_RENDERER_SHADER_DEPENDENCIES}
    SHADERS
        shaders/renderer_scatter.comp
        shaders/renderer_prepare.comp
        shaders/renderer_cull.comp
        shaders/renderer_depth_pyramid.comp
        shaders/renderer_transmission_levels.comp
        shaders/renderer_visibility.vert
        shaders/renderer_visibility.frag
        shaders/renderer_visibility_masked.frag
        shaders/renderer_geometry.vert
        shaders/renderer_geometry_cull.comp
        shaders/renderer_shadow_masked.frag
        shaders/renderer_virtual_mark.comp
        shaders/renderer_virtual_pages.comp
        shaders/renderer_virtual_cull.comp
        shaders/renderer_virtual_shadow.vert
        shaders/renderer_virtual_geometry.vert
        shaders/renderer_virtual_geometry_cull.comp
        shaders/renderer_geometry.mesh
        shaders/renderer_geometry_raster.comp
        shaders/renderer_geometry_raster_wide.comp
        shaders/renderer_geometry_merge.vert
        shaders/renderer_geometry_merge.frag
        shaders/renderer_virtual_clear.vert
        shaders/renderer_lights.comp
        shaders/renderer_dfg.comp
        shaders/renderer_resolve.comp
        shaders/renderer_shade.comp
        shaders/renderer_shade_extended.comp
        shaders/renderer_output.comp
        shaders/renderer_temporal.comp
        shaders/renderer_exposure.comp
        shaders/renderer_bloom.comp
        shaders/renderer_depth_of_field.comp
        shaders/renderer_motion_blur.comp
        shaders/renderer_transparency.comp
        shaders/renderer_transparency_peel.frag
        shaders/renderer_atmosphere.comp
        shaders/renderer_environment.comp
        shaders/renderer_irradiance.comp
        shaders/renderer_ambient_occlusion.comp
        shaders/renderer_reflections.comp
        shaders/renderer_traced.comp
        shaders/renderer_traced_rays.comp
        shaders/renderer_probes.comp
        shaders/renderer_probes_rays.comp
        shaders/renderer_path.comp
        shaders/renderer_path_rays.comp)

set(GFX_RENDERER_FORBIDDEN_DEPENDENCIES
    gfx_profiler gfx_profiler_graphics gfx_platform gfx_platform_graphics gfx_ui gfx_ui_platform gfx_ui_atlas_tools
    gfx_physics_components gfx_physics gfx_physics_gpu_xpbd
    gfx_animation gfx_animation_import gfx_animation_gpu gfx_animation_physics gfx_animation_gpu_physics
    gfx_assets gfx_asset_import gfx_assets_graphics gfx_assets_physics gfx_assets_animation gfx_assets_ui
    CACHE INTERNAL "Targets the renderer must not depend on")
gfx_require_decoupled(gfx_renderer FORBIDDEN ${GFX_RENDERER_FORBIDDEN_DEPENDENCIES})
gfx_require_decoupled(gfx_renderer_records FORBIDDEN ${GFX_RENDERER_FORBIDDEN_DEPENDENCIES} gfx_render_graph gfx_camera)

# Bridges (render-design.md §1), each built when the library it bridges to is.
if(TARGET gfx_assets_graphics)
    option(GFX_BUILD_RENDERER_ASSETS "Build gfx::renderer_assets, the renderer's bridge to the asset manager (virtualized geometry)" ON)
    if(GFX_BUILD_RENDERER_ASSETS)
        add_subdirectory(assets)
    endif()
endif()
