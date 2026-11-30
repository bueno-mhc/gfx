# The headless example: gfx_headless_example [--device <index>] [--frames <count>] [--validation] [--image <file.ppm>]
add_executable(gfx_headless_example headless_example.cpp)
target_link_libraries(gfx_headless_example PRIVATE gfx::gfx gfx::project_options)
gfx_deploy_runtime_dependencies(gfx_headless_example)

# Its shaders, compiled to SPIR-V at build time and embedded in the module headless.shaders.
gfx_add_shaders(gfx_headless_example
    MODULE headless.shaders
    NAMESPACE headless::shaders
    SHADERS
        shaders/life.comp
        shaders/picture.vert
        shaders/picture.frag)

# One automated run per GPU (physical devices 0 and 1; a run whose device does not exist, or lacks gfx's core features,
# exits with 77 and is reported as skipped): 16 frames and the picture, with the validation layers when the tests found
# them (tests/graphics/vulkan); any difference from the CPU or validation error fails the run.
if(GFX_BUILD_TESTS)
    set(_gfx_example_arguments --frames 16)
    set(_gfx_example_environment "")
    if(GFX_VULKAN_VALIDATION_LAYER_DIRECTORY)
        list(APPEND _gfx_example_arguments --validation)
        set(_gfx_example_environment "VK_ADD_LAYER_PATH=${GFX_VULKAN_VALIDATION_LAYER_DIRECTORY}")
    endif()
    foreach(_gfx_device IN ITEMS 0 1)
        add_test(NAME HeadlessExample.Device${_gfx_device}
                 COMMAND gfx_headless_example --device ${_gfx_device} ${_gfx_example_arguments}
                         --image ${CMAKE_CURRENT_BINARY_DIR}/headless_device${_gfx_device}.ppm)
        set_tests_properties(HeadlessExample.Device${_gfx_device} PROPERTIES
            ENVIRONMENT "${_gfx_example_environment}"
            LABELS example
            SKIP_RETURN_CODE 77)
        gfx_use_gpu_in_tests(HeadlessExample.Device${_gfx_device})
    endforeach()
endif()
