# Tests of the animation libraries. The runtime's tests link gfx::animation only: it works without graphics or physics.
gfx_add_test(gfx_animation_tests
    SOURCES
        foundations_test.cpp
        skeleton_test.cpp
        pose_test.cpp
        format_test.cpp
        clip_test.cpp
        blend_test.cpp
        skinning_test.cpp
        event_test.cpp
    MODULES animation_test_support.cppm
    LIBRARIES gfx::animation)

# The per-frame paths allocate nothing (global operator new counted: an executable of its own).
gfx_add_test(gfx_animation_allocation_tests
    SOURCES allocation_test.cpp
    MODULES animation_test_support.cppm
    LIBRARIES gfx::animation)

# The runtime's sources import only core, the profiler and the animation modules (the link check is
# gfx_require_decoupled in source/animation/CMakeLists.txt).
set(_gfx_import_check ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxCheckModuleImports.cmake)
add_test(NAME AnimationDecoupling.RuntimeImportsOnlyCoreAndAnimation
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${PROJECT_SOURCE_DIR}/source/animation "-DALLOWED=gfx.core;gfx.profiler;gfx.animation"
                 -P ${_gfx_import_check})
