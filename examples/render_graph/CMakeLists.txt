# The render graph examples: seven pipelines declared as passes of one gfx::render_graph::RenderGraph.
#   gfx_render_graph_examples [--backend sdl3|glfw] [--pipeline <name>] [--device <index>] [--frames <count>] [--cycle <frames>]
#                             [--validation]
#   gfx_render_graph_examples --headless [--pipeline <name>|all] [--device <index>] [--frames <count>] [--size <width>x<height>]
#                             [--output <directory>] [--reference <directory>] [--validation]
# The program compiles its modules itself (scene, images, pipelines), as the other examples do.
add_executable(gfx_render_graph_examples)
target_sources(gfx_render_graph_examples
    PRIVATE
        render_graph_examples.cpp
        common/scene.cpp
        common/image.cpp
        common/pipelines.cpp
    PRIVATE
        FILE_SET CXX_MODULES
        FILES
            common/scene.cppm
            common/image.cppm
            common/pipelines.cppm)
target_link_libraries(gfx_render_graph_examples PRIVATE gfx::render_graph gfx::platform_graphics gfx::camera gfx::project_options)
gfx_deploy_runtime_dependencies(gfx_render_graph_examples)

# The shaders, compiled to SPIR-V at build time into the module render_graph_examples.shaders.
gfx_add_shaders(gfx_render_graph_examples
    MODULE render_graph_examples.shaders
    NAMESPACE render_graph_examples::shaders
    INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/shaders/include
    SHADERS
        shaders/scene.vert
        shaders/scene.frag
        shaders/haze.frag
        shaders/particle.vert
        shaders/particle.frag
        shaders/particles.comp
        shaders/pixel_art.comp
        shaders/toon.comp
        shaders/bloom_down.comp
        shaders/bloom_up.comp
        shaders/depth_of_field.comp
        shaders/motion_blur.comp
        shaders/tonemap.comp
        shaders/retro.comp
        shaders/haze.comp)

# A screenshot test per pipeline per GPU (physical devices 0 and 1: a missing one is skipped): 48 frames headless at
# 480 x 270 with the validation layers and their synchronization validation, the last frame compared with
# references/<pipeline>.png (written into the build tree too, screenshots/device<N>/<pipeline>.png, to look at). And the window,
# cycling through the pipelines.
if(GFX_BUILD_TESTS)
    set(_gfx_example_arguments "")
    set(_gfx_example_environment "")
    if(GFX_VULKAN_VALIDATION_LAYER_DIRECTORY)
        list(APPEND _gfx_example_arguments --validation)
        set(_gfx_example_environment "VK_ADD_LAYER_PATH=${GFX_VULKAN_VALIDATION_LAYER_DIRECTORY}")
    endif()
    foreach(_gfx_pipeline IN ITEMS pixel_art toon cinematic retro heat_haze particles multi_view)
        foreach(_gfx_device IN ITEMS 0 1)
            set(_gfx_test RenderGraphExamples.${_gfx_pipeline}.Device${_gfx_device})
            add_test(NAME ${_gfx_test}
                     COMMAND gfx_render_graph_examples --headless --pipeline ${_gfx_pipeline} --device ${_gfx_device} ${_gfx_example_arguments}
                             --output ${CMAKE_CURRENT_BINARY_DIR}/screenshots/device${_gfx_device}
                             --reference ${CMAKE_CURRENT_SOURCE_DIR}/references)
            set_tests_properties(${_gfx_test} PROPERTIES
                ENVIRONMENT "${_gfx_example_environment}"
                LABELS example
                SKIP_RETURN_CODE 77
                TIMEOUT 900)
            gfx_use_gpu_in_tests(${_gfx_test})
        endforeach()
    endforeach()
    if(GFX_BUILD_PLATFORM AND (GFX_PLATFORM_BACKEND_SDL3 OR GFX_PLATFORM_BACKEND_GLFW))
        add_test(NAME RenderGraphExamples.Window
                 COMMAND gfx_render_graph_examples --frames 140 --cycle 20 ${_gfx_example_arguments})
        set_tests_properties(RenderGraphExamples.Window PROPERTIES
            ENVIRONMENT "${_gfx_example_environment}"
            LABELS example
            SKIP_RETURN_CODE 77
            TIMEOUT 900)
        gfx_use_gpu_in_tests(RenderGraphExamples.Window)
    endif()
endif()
