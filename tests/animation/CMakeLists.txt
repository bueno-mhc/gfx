# Tests of the animation libraries. The runtime's tests link gfx::animation only: it works without graphics or physics.
gfx_add_test(gfx_animation_tests
    SOURCES
        foundations_test.cpp
        hot_reload_test.cpp
        skeleton_test.cpp
        pose_test.cpp
        format_test.cpp
        clip_test.cpp
        blend_test.cpp
        skinning_test.cpp
        event_test.cpp
        asset_sections_test.cpp
        graph_test.cpp
        system_test.cpp
        ik_test.cpp
        procedural_test.cpp
    MODULES animation_test_support.cppm
    LIBRARIES gfx::animation)

# The per-frame paths allocate nothing (global operator new counted: an executable of its own).
gfx_add_test(gfx_animation_allocation_tests
    SOURCES allocation_test.cpp
    MODULES animation_test_support.cppm
    LIBRARIES gfx::animation)

# The importers and the asset compiler on sources the tests write (glTF, FBX, OBJ, BVH and Collada; assimp against cgltf
# and ufbx on the same scenes).
if(GFX_BUILD_ANIMATION_IMPORT)
    gfx_add_test(gfx_animation_import_tests
        SOURCES import_test.cpp
        MODULES import_test_support.cppm
        LIBRARIES gfx::animation_import)

    # The importers and the compiler under a deterministic mutation fuzzer (200 mutations per source and importer here;
    # GFX_FUZZ_ITERATIONS=20000 for a long campaign).
    gfx_add_test(gfx_animation_fuzz_tests
        SOURCES fuzz_test.cpp
        MODULES import_test_support.cppm
        LIBRARIES gfx::animation_import)

    # An asset imported by the build (assets/capture.bvh through assimp, with its settings) and embedded in the program:
    # verified by a static_assert, read at run time. The program itself links the runtime only.
    include(GfxAnimationAssets)
    gfx_add_test(gfx_animation_embed_tests
        SOURCES embed_test.cpp
        LIBRARIES gfx::animation)
    gfx_add_animation_assets(gfx_animation_embed_tests
        NAME capture
        SOURCES assets/capture.bvh
        SETTINGS assets/capture.json
        EMBED MODULE gfx.tests.capture_asset NAMESPACE gfx::tests)
endif()

# The GPU resolver on every GPU of the machine with the Vulkan validation layers (found by tests/graphics/vulkan; its
# fixtures in vulkan_test.hpp).
if(GFX_BUILD_ANIMATION_GPU)
    gfx_add_test(gfx_animation_gpu_tests
        SOURCES gpu_test.cpp texture_test.cpp gpu_evaluation_test.cpp
        MODULES animation_test_support.cppm
        LIBRARIES gfx::animation_gpu
        GPU_TESTS ^Gpu/)
    set(_gfx_animation_layer_directory "")
    if(GFX_VULKAN_VALIDATION_LAYER_DIRECTORY)
        set(_gfx_animation_layer_directory "${GFX_VULKAN_VALIDATION_LAYER_DIRECTORY}")
    endif()
    target_compile_definitions(gfx_animation_gpu_tests PRIVATE GFX_TEST_VULKAN_LAYER_DIRECTORY="${_gfx_animation_layer_directory}")
    target_include_directories(gfx_animation_gpu_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/graphics/vulkan)
    gfx_add_shaders(gfx_animation_gpu_tests
        MODULE gfx.tests.animation_shaders
        NAMESPACE gfx::tests::animation_shaders
        INCLUDE_DIRECTORIES ${GFX_ANIMATION_SHADER_INCLUDE_DIRECTORY}
        SHADERS shaders/vertex_skinning.comp shaders/texture_sampling.comp shaders/copy_words.comp)
endif()

# The animation libraries on real physics worlds (the CPU backends): ground probes (A7), ragdolls (A8, A9).
if(GFX_BUILD_ANIMATION_PHYSICS)
    gfx_add_test(gfx_animation_physics_tests
        SOURCES physics_probe_test.cpp ragdoll_test.cpp active_ragdoll_test.cpp
        MODULES animation_test_support.cppm
        LIBRARIES gfx::animation_physics
        GPU_TESTS ".*GPU_XPBD.*")
endif()

# GPU adaptive movement (AG4): the GPU resolver's ground probes answered by a GPU XPBD world, against the CPU path, on every
# GPU of the machine with the validation layers.
if(TARGET gfx_animation_gpu_physics)
    gfx_add_test(gfx_animation_gpu_physics_tests
        SOURCES gpu_physics_test.cpp
        MODULES animation_test_support.cppm
        LIBRARIES gfx::animation_gpu_physics gfx::animation_physics
        GPU_TESTS ^Gpu/)
    set(_gfx_animation_layer_directory "")
    if(GFX_VULKAN_VALIDATION_LAYER_DIRECTORY)
        set(_gfx_animation_layer_directory "${GFX_VULKAN_VALIDATION_LAYER_DIRECTORY}")
    endif()
    target_compile_definitions(gfx_animation_gpu_physics_tests PRIVATE GFX_TEST_VULKAN_LAYER_DIRECTORY="${_gfx_animation_layer_directory}")
    target_include_directories(gfx_animation_gpu_physics_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/graphics/vulkan)
    gfx_add_shaders(gfx_animation_gpu_physics_tests
        MODULE gfx.tests.animation_physics_shaders
        NAMESPACE gfx::tests::animation_physics_shaders
        SHADERS shaders/copy_words.comp)
endif()

# The runtime's sources import only core, the profiler and the animation modules (the link check is
# gfx_require_decoupled in source/animation/CMakeLists.txt).
set(_gfx_import_check ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxCheckModuleImports.cmake)
add_test(NAME AnimationDecoupling.RuntimeImportsOnlyCoreAndAnimation
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${PROJECT_SOURCE_DIR}/source/animation "-DALLOWED=gfx.core;gfx.profiler;gfx.animation" "-DEXCLUDE=gpu;physics;gpu_physics"
                 -P ${_gfx_import_check})
add_test(NAME AnimationDecoupling.PhysicsBridgeImportsOnlyPhysicsAndAnimation
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${PROJECT_SOURCE_DIR}/source/animation/physics
                 "-DALLOWED=gfx.core;gfx.profiler;gfx.animation;gfx.physics" -P ${_gfx_import_check})
add_test(NAME AnimationDecoupling.GpuResolverImportsOnlyGraphicsAndAnimation
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${PROJECT_SOURCE_DIR}/source/animation/gpu
                 "-DALLOWED=gfx.core;gfx.profiler;gfx.animation;gfx.enums;gfx.errors;gfx.handles;gfx.interface"
                 -P ${_gfx_import_check})
