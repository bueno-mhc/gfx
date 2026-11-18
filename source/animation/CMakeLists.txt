# ==============================================================================
# The animation libraries (docs/animation-design.md). A0 builds the runtime:
#   gfx::animation   enumerations, handles, errors, joint transforms, skeletons, poses, masks, clips and their sampling,
#                    root motion, blending, events, skins, meshes, CPU skinning, the `.gfxanim` format
#                    (`import gfx.animation;`), on gfx::core (and the profiler) only: no graphics, no physics, which the
#                    build checks (gfx_require_decoupled) along with the modules its sources import (tests/animation).
# Later phases add gfx::animation_import (A2), gfx::animation_gpu (A4) and gfx::animation_physics (A7).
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
    PRIVATE
        errors.cpp
        runtime/skeleton.cpp
        runtime/pose.cpp
        runtime/clip.cpp
        runtime/blending.cpp
        runtime/events.cpp
        runtime/skinning.cpp
        runtime/pose_kernels.cpp   # plain translation unit: SIMDe's headers cannot share one with import std
        format/format.cpp)

target_compile_features(gfx_animation PUBLIC cxx_std_23)
target_link_libraries(gfx_animation
    PUBLIC gfx::core gfx::profiler
    PRIVATE gfx::project_options gfx::simde)
gfx_require_decoupled(gfx_animation FORBIDDEN ${GFX_ANIMATION_FORBIDDEN_DEPENDENCIES})
