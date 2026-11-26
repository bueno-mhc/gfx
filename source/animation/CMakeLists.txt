# ==============================================================================
# The animation libraries (docs/animation-design.md). A0 builds the runtime:
#   gfx::animation   enumerations, handles, errors, joint transforms, skeletons, poses, masks, clips and their sampling,
#                    root motion, blending, events, skins, meshes, CPU skinning, the `.gfxanim` format, animation graphs
#                    (A3), the library, characters, the execution policy and the CPU resolver (A3)
#                    (`import gfx.animation;`), on gfx::core (and the profiler) only: no graphics, no physics, which the
#                    build checks (gfx_require_decoupled) along with the modules its sources import (tests/animation).
#   gfx::animation_import  (A2, option GFX_BUILD_ANIMATION_IMPORT) the importers and asset compiler: glTF 2.0 through
#                    cgltf, FBX and OBJ through ufbx, BVH, Collada and the other formats of assimp, settings, keyframe
#                    reduction, the `.gfxanim` writer's front end (`import gfx.animation.import;`), and the build-time tool
#                    gfx_animation_importer behind gfx_add_animation_assets() (cmake/GfxAnimationAssets.cmake).
#   gfx::animation_gpu  (A4, option GFX_BUILD_ANIMATION_GPU) the GPU resolver: meshes uploaded once, palettes per frame in
#                    a transient region, one fused morph + skinning compute pass (positions equal the CPU's bit for bit),
#                    palettes for vertex-shader skinning (shaders/include/gfx/animation/skinning.glsl, which applications
#                    add to their gfx_add_shaders() include directories: GFX_ANIMATION_SHADER_INCLUDE_DIRECTORY)
#                    (`import gfx.animation.gpu;`), on the graphics library; A5: texture animation (bone matrix, vertex
#                    animation and morph-target textures, TexturePlayback, texture-played characters;
#                    shaders/include/gfx/animation/bone_texture.glsl).
#   gfx::animation_physics  (A7, option GFX_BUILD_ANIMATION_PHYSICS) the bridge to the physics libraries: ground probes
#                    answered by a physics world's queries (`import gfx.animation.physics;`); ragdolls in A8 and A9. The
#                    runtime's adaptive layers (gfx.animation.procedural) need no physics: the game's collision may answer
#                    their probes instead.
# ==============================================================================
include(GfxDependencies)
include(GfxDecoupling)
gfx_require_simde()

set(GFX_ANIMATION_FORBIDDEN_DEPENDENCIES gfx gfx_platform gfx_platform_graphics gfx_ui gfx_ui_platform gfx_ui_atlas_tools
    gfx_physics_common gfx_physics_components gfx_physics gfx_camera
    CACHE INTERNAL "Targets the animation runtime must not depend on")

add_library(gfx_animation)
add_library(gfx::animation ALIAS gfx_animation)
target_sources(gfx_animation
    PUBLIC
        FILE_SET public_modules TYPE CXX_MODULES
        BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        FILES
            animation.cppm
            enums.cppm
            handles.cppm
            errors.cppm
            runtime/runtime.cppm
            runtime/transform.cppm
            runtime/skeleton.cppm
            runtime/pose.cppm
            runtime/clip.cppm
            runtime/blending.cppm
            runtime/events.cppm
            runtime/skinning.cppm
            format/format.cppm
            graph/graph.cppm
            graph/definition.cppm
            graph/animation_graph.cppm
            system/system.cppm
            ik/ik.cppm
            procedural/procedural.cppm
    PRIVATE
        errors.cpp
        runtime/skeleton.cpp
        runtime/pose.cpp
        runtime/clip.cpp
        runtime/blending.cpp
        runtime/events.cpp
        runtime/skinning.cpp
        runtime/pose_kernels.cpp   # plain translation unit: SIMDe's headers cannot share one with import std
        format/format.cpp
        graph/animation_graph.cpp
        system/system.cpp
        ik/ik.cpp
        procedural/procedural.cpp)

target_compile_features(gfx_animation PUBLIC cxx_std_23)
target_link_libraries(gfx_animation
    PUBLIC gfx::core gfx::profiler
    PRIVATE gfx::project_options gfx::simde)
gfx_require_decoupled(gfx_animation FORBIDDEN ${GFX_ANIMATION_FORBIDDEN_DEPENDENCIES})

if(GFX_BUILD_ANIMATION_GPU)
    add_library(gfx_animation_gpu)
    add_library(gfx::animation_gpu ALIAS gfx_animation_gpu)
    target_sources(gfx_animation_gpu
        PUBLIC
            FILE_SET public_modules TYPE CXX_MODULES
            BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
            FILES gpu/gpu.cppm gpu/textures.cppm
        PRIVATE gpu/gpu.cpp gpu/textures.cpp)
    target_compile_features(gfx_animation_gpu PUBLIC cxx_std_23)
    target_link_libraries(gfx_animation_gpu
        PUBLIC gfx::animation gfx::graphics
        PRIVATE gfx::project_options)
    set(GFX_ANIMATION_SHADER_INCLUDE_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/gpu/shaders/include
        CACHE INTERNAL "Where #include \"gfx/animation/skinning.glsl\" is found")
    include(GfxShaders)
    gfx_add_shaders(gfx_animation_gpu
        MODULE gfx.animation.gpu.shaders
        NAMESPACE gfx::animation::shaders
        INCLUDE_DIRECTORIES ${GFX_ANIMATION_SHADER_INCLUDE_DIRECTORY}
        SHADERS gpu/shaders/skinning.comp gpu/shaders/pose_evaluation.comp)
    gfx_require_decoupled(gfx_animation_gpu FORBIDDEN gfx_platform gfx_platform_graphics gfx_ui gfx_ui_platform gfx_ui_atlas_tools
                          gfx_physics_common gfx_physics_components gfx_physics gfx_camera)
endif()

if(GFX_BUILD_ANIMATION_PHYSICS)
    add_library(gfx_animation_physics)
    add_library(gfx::animation_physics ALIAS gfx_animation_physics)
    target_sources(gfx_animation_physics
        PUBLIC
            FILE_SET public_modules TYPE CXX_MODULES
            BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
            FILES physics/physics.cppm physics/ragdoll.cppm physics/active.cppm
        PRIVATE physics/physics_probe.cpp physics/ragdoll.cpp physics/active.cpp)
    target_compile_features(gfx_animation_physics PUBLIC cxx_std_23)
    target_link_libraries(gfx_animation_physics
        PUBLIC gfx::animation gfx::physics
        PRIVATE gfx::project_options)
    # Graphics only through the physics library's GPU backend, when it is built (as gfx_physics itself).
    set(_gfx_animation_physics_forbidden gfx_platform gfx_platform_graphics gfx_ui gfx_ui_platform gfx_ui_atlas_tools gfx_camera)
    if(NOT GFX_PHYSICS_BACKEND_GPU_XPBD)
        list(APPEND _gfx_animation_physics_forbidden gfx)
    endif()
    gfx_require_decoupled(gfx_animation_physics FORBIDDEN ${_gfx_animation_physics_forbidden})
endif()

if(GFX_BUILD_ANIMATION_GPU AND GFX_BUILD_ANIMATION_PHYSICS AND GFX_PHYSICS_BACKEND_GPU_XPBD)
    # The GPU resolver and the GPU physics backend together (AG4: ground probes answered by a GPU world's query batch).
    add_library(gfx_animation_gpu_physics)
    add_library(gfx::animation_gpu_physics ALIAS gfx_animation_gpu_physics)
    target_sources(gfx_animation_gpu_physics
        PUBLIC
            FILE_SET public_modules TYPE CXX_MODULES
            BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
            FILES gpu_physics/gpu_physics.cppm
        PRIVATE gpu_physics/gpu_physics.cpp)
    target_compile_features(gfx_animation_gpu_physics PUBLIC cxx_std_23)
    target_link_libraries(gfx_animation_gpu_physics
        PUBLIC gfx::animation_gpu gfx::animation_physics gfx::physics
        PRIVATE gfx::project_options)
    gfx_require_decoupled(gfx_animation_gpu_physics FORBIDDEN gfx_platform gfx_platform_graphics gfx_ui gfx_ui_platform gfx_ui_atlas_tools gfx_camera)
endif()

if(GFX_BUILD_ANIMATION_IMPORT)
    # The importers: three readers fetched and pinned (cgltf, ufbx, assimp), JSON settings through nlohmann.
    gfx_require_cgltf()
    gfx_require_ufbx()
    gfx_require_assimp()
    gfx_require_nlohmann_json()
    add_library(gfx_animation_import)
    add_library(gfx::animation_import ALIAS gfx_animation_import)
    target_sources(gfx_animation_import
        PUBLIC
            FILE_SET public_modules TYPE CXX_MODULES
            BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
            FILES
                import/import.cppm
                import/scene.cppm
                import/settings.cppm
                import/registry.cppm
                import/compiler.cppm
        PRIVATE
            import/settings.cpp
            import/settings_json.cpp    # plain translation unit: nlohmann's headers cannot share one with import std
            import/registry.cpp
            import/gltf_importer.cpp
            import/fbx_importer.cpp
            import/assimp_importer.cpp
            import/assimp_scene.cpp     # plain translation unit: assimp's C++ headers cannot share one with import std
            import/compiler.cpp)
    target_compile_features(gfx_animation_import PUBLIC cxx_std_23)
    target_link_libraries(gfx_animation_import
        PUBLIC gfx::animation
        PRIVATE gfx::project_options gfx::cgltf gfx::ufbx gfx::assimp gfx::nlohmann_json)
    gfx_require_decoupled(gfx_animation_import FORBIDDEN ${GFX_ANIMATION_FORBIDDEN_DEPENDENCIES})

    # The build-time tool.
    add_executable(gfx_animation_importer import/tools/importer_tool.cpp)
    target_link_libraries(gfx_animation_importer PRIVATE gfx::animation_import gfx::project_options)
    include(GfxRuntimeDeployment)
    gfx_deploy_runtime_dependencies(gfx_animation_importer)
endif()
