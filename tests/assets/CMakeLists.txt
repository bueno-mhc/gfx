# Tests of the asset libraries. The runtime's tests link gfx::assets only: it works without graphics, physics or animation.
gfx_add_test(gfx_assets_tests
    SOURCES
        foundation_test.cpp
        manager_test.cpp
        concurrency_test.cpp
    MODULES assets_test_support.cppm
    LIBRARIES gfx::assets)

# The steady-state frames allocate nothing (global operator new counted: an executable of its own).
gfx_add_test(gfx_assets_allocation_tests
    SOURCES allocation_test.cpp
    MODULES assets_test_support.cppm
    LIBRARIES gfx::assets)

# The runtime's sources import only core, the profiler and the asset modules (the link check is gfx_require_decoupled in
# source/assets/CMakeLists.txt).
add_test(NAME AssetsDecoupling.RuntimeImportsOnlyCoreAndAssets
         COMMAND ${CMAKE_COMMAND} -DDIRECTORY=${PROJECT_SOURCE_DIR}/source/assets "-DALLOWED=gfx.core;gfx.profiler;gfx.assets"
                 -P ${PROJECT_SOURCE_DIR}/cmake/scripts/GfxCheckModuleImports.cmake)
