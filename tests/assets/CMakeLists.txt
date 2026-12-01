# Tests of the asset libraries. The runtime's tests link gfx::assets only: it works without graphics, physics or animation.
gfx_add_test(gfx_assets_tests
    SOURCES
        foundation_test.cpp
        manager_test.cpp
        concurrency_test.cpp
        storage_test.cpp
        pipeline_test.cpp
        residency_test.cpp
    MODULES assets_test_support.cppm
    LIBRARIES gfx::assets)

# The storage layer's readers under a deterministic mutation fuzzer (400 mutations per seed here; GFX_FUZZ_ITERATIONS=40000
# for a long campaign).
gfx_add_test(gfx_assets_fuzz_tests
    SOURCES fuzz_test.cpp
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
