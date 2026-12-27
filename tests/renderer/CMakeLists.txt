# The renderer's tests. On the CPU: the scene, the records' packing, the culling's reference, the GLSL include's constants, the
# shading's reference (BRDF integrals, the DFG table, the white furnace), photometric profiles, materials and lights, the sky's
# references (sun, atmosphere, cube maps, prefilter, irradiance) and its scene API, the cascaded shadows' geometry and settings.
gfx_add_test(gfx_renderer_tests
    SOURCES scene_test.cpp culling_test.cpp shading_test.cpp sky_test.cpp shadow_test.cpp tracing_test.cpp probe_test.cpp post_test.cpp
    MODULES ${PROJECT_SOURCE_DIR}/tests/graphics/interface/fake_backend.cppm
    MODULE_BASE_DIRECTORY ${PROJECT_SOURCE_DIR}/tests
    LIBRARIES gfx::renderer gfx::gfx)
# The GLSL written at build time from the records' descriptions (the include test reads it).
target_compile_definitions(gfx_renderer_tests PRIVATE GFX_RENDERER_RECORDS_GLSL="${GFX_RENDERER_RECORDS_GLSL}")
add_dependencies(gfx_renderer_tests gfx_renderer_shader_records_glsl)

# The renderer's sources import only the core, the graphics interface, the render graph and the camera.
add_test(NAME RendererDecoupling.SourcesImportOnlyCoreGraphicsRenderGraphAndCamera
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${PROJECT_SOURCE_DIR}/source/renderer
                 "-DALLOWED=gfx.core;gfx.enums;gfx.errors;gfx.handles;gfx.interface;gfx.render_graph;gfx.camera;gfx.renderer"
                 -DEXCLUDE=assets
                 -P ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxCheckModuleImports.cmake)

# On every GPU of the machine with the validation layers and synchronization validation: culling, the visibility buffer and the
# debug views against the CPU and reference pictures (tests/renderer/references, compared as the render graph examples' pictures).
# A second executable counts every allocation of steady frames (it replaces the global operator new).
if(GFX_BACKEND_VULKAN AND TARGET gfx_platform)
    foreach(_gfx_renderer_test IN ITEMS gpu allocation)
        set(_gfx_target gfx_renderer_${_gfx_renderer_test}_tests)
        if(_gfx_renderer_test STREQUAL "gpu")
            gfx_add_test(${_gfx_target}
                SOURCES gpu_test.cpp lighting_gpu_test.cpp sky_gpu_test.cpp shadow_gpu_test.cpp runtime_texture_gpu_test.cpp screen_space_gpu_test.cpp
                        tracing_gpu_test.cpp traced_gpu_test.cpp probe_gpu_test.cpp temporal_gpu_test.cpp post_gpu_test.cpp blur_gpu_test.cpp
                        transparency_gpu_test.cpp
                        ${PROJECT_SOURCE_DIR}/examples/render_graph/common/image.cpp
                MODULE_BASE_DIRECTORY ${PROJECT_SOURCE_DIR}/examples/render_graph/common
                MODULES ${PROJECT_SOURCE_DIR}/examples/render_graph/common/image.cppm
                LIBRARIES gfx::renderer gfx::gfx gfx::platform
                GPU_TESTS ^Gpu/)
            target_compile_definitions(${_gfx_target} PRIVATE GFX_RENDERER_TEST_REFERENCES="${CMAKE_CURRENT_SOURCE_DIR}/references")
        else()
            gfx_add_test(${_gfx_target}
                SOURCES allocation_test.cpp
                LIBRARIES gfx::renderer gfx::gfx
                GPU_TESTS ^Gpu/)
        endif()
        target_compile_definitions(${_gfx_target} PRIVATE GFX_TEST_VULKAN_LAYER_DIRECTORY="${GFX_VULKAN_VALIDATION_LAYER_DIRECTORY}")
        target_include_directories(${_gfx_target} PRIVATE ${PROJECT_SOURCE_DIR}/tests/graphics/vulkan)
        # The runtime virtual texture tests' tile producer (runtime_test_support.hpp) and the tracer tests' probe, a module with the
        # software tracer and one with ray queries (tracing_gpu_test.cpp).
        gfx_add_shaders(${_gfx_target}
            MODULE gfx.tests.renderer_shaders
            NAMESPACE gfx::tests::renderer_shaders
            INCLUDE_DIRECTORIES ${GFX_RENDERER_SHADER_INCLUDE_DIRECTORIES}
            DEPENDS ${GFX_RENDERER_SHADER_DEPENDENCIES}
            SHADERS shaders/runtime_tiles.comp shaders/trace_probe_software.comp shaders/trace_probe_hardware.comp)
    endforeach()

    # Virtualized geometry (render-design.md R8): toruses cooked by gfx::asset_import, streamed by a GeometryPageProvider and drawn
    # through gfx::renderer_assets's GeometryPageSource, on every GPU with synchronization validation.
    if(TARGET gfx_renderer_assets AND TARGET gfx_asset_import)
        gfx_add_test(gfx_renderer_geometry_gpu_tests
            SOURCES geometry_gpu_test.cpp ${PROJECT_SOURCE_DIR}/examples/render_graph/common/image.cpp
            MODULE_BASE_DIRECTORY ${PROJECT_SOURCE_DIR}
            MODULES ${PROJECT_SOURCE_DIR}/examples/render_graph/common/image.cppm ${PROJECT_SOURCE_DIR}/tests/assets/assets_test_support.cppm
            LIBRARIES gfx::renderer_assets gfx::asset_import gfx::gfx gfx::platform
            GPU_TESTS ^Gpu/)
        target_compile_definitions(gfx_renderer_geometry_gpu_tests PRIVATE
            GFX_RENDERER_TEST_REFERENCES="${CMAKE_CURRENT_SOURCE_DIR}/references"
            GFX_TEST_VULKAN_LAYER_DIRECTORY="${GFX_VULKAN_VALIDATION_LAYER_DIRECTORY}")
        target_include_directories(gfx_renderer_geometry_gpu_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/graphics/vulkan)

        # Virtual textures in materials (render-design.md R9): noise textures streamed by a VirtualTextureProvider and sampled by the
        # resolve through gfx::renderer_assets's TexturePageSource, against the CPU's filtering of their levels; one feedback buffer
        # for textures and geometry.
        gfx_add_test(gfx_renderer_texture_gpu_tests
            SOURCES texture_gpu_test.cpp
            MODULE_BASE_DIRECTORY ${PROJECT_SOURCE_DIR}
            MODULES ${PROJECT_SOURCE_DIR}/tests/assets/assets_test_support.cppm
            LIBRARIES gfx::renderer_assets gfx::asset_import gfx::gfx gfx::platform
            GPU_TESTS ^Gpu/)
        target_compile_definitions(gfx_renderer_texture_gpu_tests PRIVATE
            GFX_TEST_VULKAN_LAYER_DIRECTORY="${GFX_VULKAN_VALIDATION_LAYER_DIRECTORY}")
        target_include_directories(gfx_renderer_texture_gpu_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/graphics/vulkan)

        # Steady frames streaming and drawing virtualized geometry allocate nothing (replaces the global operator new).
        gfx_add_test(gfx_renderer_geometry_allocation_tests
            SOURCES geometry_allocation_test.cpp
            MODULE_BASE_DIRECTORY ${PROJECT_SOURCE_DIR}
            MODULES ${PROJECT_SOURCE_DIR}/tests/assets/assets_test_support.cppm
            LIBRARIES gfx::renderer_assets gfx::asset_import gfx::gfx
            GPU_TESTS ^Gpu/)
        target_compile_definitions(gfx_renderer_geometry_allocation_tests PRIVATE
            GFX_TEST_VULKAN_LAYER_DIRECTORY="${GFX_VULKAN_VALIDATION_LAYER_DIRECTORY}")
        target_include_directories(gfx_renderer_geometry_allocation_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/graphics/vulkan)
    endif()
endif()
