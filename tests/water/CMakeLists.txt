# Tests of the water library on its own (gfx::water, with no physics backend linked): waters stepped by WaterSimulation on every GPU
# of the machine with the Vulkan validation layers (found by tests/graphics/vulkan; its fixtures in vulkan_test.hpp), and what a device
# without compute is told (the graphics tests' fake device). The scheme's own tests - dam breaks, rivers, levels, obstacles, floating
# bodies, what a water shows - run it inside the GPU physics backend's worlds (tests/physics), and one of them compares the two ways
# of stepping bit for bit.
gfx_add_test(gfx_water_tests
    SOURCES water_foundations_test.cpp water_simulation_test.cpp water_floating_test.cpp
    MODULES ${PROJECT_SOURCE_DIR}/tests/graphics/interface/fake_backend.cppm
    MODULE_BASE_DIRECTORY ${PROJECT_SOURCE_DIR}/tests/graphics/interface
    LIBRARIES gfx::water gfx::gfx
    GPU_TESTS ".*Device[0-9].*")
target_compile_definitions(gfx_water_tests PRIVATE GFX_TEST_VULKAN_LAYER_DIRECTORY="${GFX_VULKAN_VALIDATION_LAYER_DIRECTORY}")
target_include_directories(gfx_water_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/graphics/vulkan)

# Waters in physics worlds of every backend of the build (gfx::water_physics): Box3D's, the reference backend's, the GPU's own.
set(_gfx_water_worlds gfx::physics)
if(TARGET gfx::physics_gpu_xpbd)
    list(APPEND _gfx_water_worlds gfx::physics_gpu_xpbd)
endif()
gfx_add_test(gfx_water_physics_tests
    SOURCES water_physics_test.cpp
    LIBRARIES gfx::water_physics ${_gfx_water_worlds} gfx::gfx
    GPU_TESTS ".*Device.*")
target_compile_definitions(gfx_water_physics_tests PRIVATE
    GFX_TEST_GPU_XPBD=$<BOOL:$<TARGET_EXISTS:gfx::physics_gpu_xpbd>>
    GFX_TEST_VULKAN_LAYER_DIRECTORY="${GFX_VULKAN_VALIDATION_LAYER_DIRECTORY}")
target_include_directories(gfx_water_physics_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/graphics/vulkan)

# Their drawing on its own (gfx::water_renderer): pictures drawn offscreen on every GPU, with no window, no physics world and no
# renderer of a scene; the camera only makes the matrices.
gfx_add_test(gfx_water_renderer_tests
    SOURCES water_renderer_test.cpp
    MODULES ${PROJECT_SOURCE_DIR}/tests/graphics/interface/fake_backend.cppm
    MODULE_BASE_DIRECTORY ${PROJECT_SOURCE_DIR}/tests/graphics/interface
    LIBRARIES gfx::water_renderer gfx::camera gfx::gfx
    GPU_TESTS ".*Device[0-9].*")
target_compile_definitions(gfx_water_renderer_tests PRIVATE GFX_TEST_VULKAN_LAYER_DIRECTORY="${GFX_VULKAN_VALIDATION_LAYER_DIRECTORY}")
target_include_directories(gfx_water_renderer_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/graphics/vulkan)

# The simulation's sources import graphics' interface, the profiler and physics' shapes and world interface: no physics backend, no
# platform, UI or camera, and not its drawing (the link side is checked when CMake configures: gfx_require_decoupled).
add_test(NAME WaterDecoupling.SourcesImportNoPhysicsBackend
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${PROJECT_SOURCE_DIR}/source/water
                 "-DALLOWED=gfx.core;gfx.profiler;gfx.enums;gfx.errors;gfx.handles;gfx.interface;gfx.water.enums;gfx.water.handles;gfx.water.errors;gfx.water.shaders;gfx.physics.enums;gfx.physics.handles;gfx.physics.errors;gfx.physics.primitives;gfx.physics.shapes;gfx.physics.interface;gfx.physics.debug_draw;gfx.physics.tasks;gfx.physics.gpu_common"
                 "-DEXCLUDE=renderer;physics" -P ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxCheckModuleImports.cmake)
add_test(NAME WaterDecoupling.WorldWatersImportNoPhysicsBackend
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${PROJECT_SOURCE_DIR}/source/water/physics
                 "-DALLOWED=gfx.core;gfx.profiler;gfx.enums;gfx.handles;gfx.interface;gfx.water;gfx.physics.enums;gfx.physics.handles;gfx.physics.interface;gfx.physics.shapes;gfx.physics.world"
                 -P ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxCheckModuleImports.cmake)
add_test(NAME WaterDecoupling.DrawingImportsOnlyTheWaterAndGraphics
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${PROJECT_SOURCE_DIR}/source/water/renderer
                 "-DALLOWED=gfx.core;gfx.enums;gfx.errors;gfx.handles;gfx.interface;gfx.water;gfx.physics.handles;gfx.physics.primitives;gfx.physics.shapes"
                 -P ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxCheckModuleImports.cmake)
