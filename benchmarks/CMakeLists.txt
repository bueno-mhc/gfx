# ==============================================================================
# Benchmarks: programs measuring the libraries' speed (docs/profiler-performance-design.md, PF3). With the tests, each
# registers a CTest test with the label "benchmark" that runs only when GFX_RUN_BENCHMARKS=1 is in the environment
# (skipped otherwise: they take minutes), and a short smoke run (label "example") in the default runs.
# Measure with the profile build: python build.py --profile, then
#   GFX_RUN_BENCHMARKS=1 ctest --test-dir build/profile -L benchmark --output-on-failure
# ==============================================================================
include(GfxRuntimeDeployment)

# What the benchmarks share: the machine they run on (processor, operating system, power scheme, the process's memory), read
# in a plain translation unit (common/environment.cpp) each benchmark compiles itself (a library would synthesize its own
# std module).
set(GFX_BENCHMARK_COMMON_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/common)
function(gfx_add_benchmark_environment target)
    target_sources(${target} PRIVATE ${GFX_BENCHMARK_COMMON_DIRECTORY}/environment.cpp)
    target_include_directories(${target} PRIVATE ${GFX_BENCHMARK_COMMON_DIRECTORY})
    if(WIN32)
        target_link_libraries(${target} PRIVATE psapi)
    endif()
endfunction()

# The physics benchmark: every scene on Box3D and the GPU backend (and the reference backend when asked).
if(TARGET gfx_physics)
    add_subdirectory(physics)
endif()
# The animation benchmark: characters sampled, blended and posed (later: every stage of the animation system).
if(TARGET gfx_animation)
    add_subdirectory(animation)
endif()
# The render graph's compile times (a frame of 200 passes, cold and cached).
if(TARGET gfx_render_graph AND GFX_BACKEND_VULKAN)
    add_subdirectory(render_graph)
endif()
# The asset manager's micro benchmarks (Google Benchmark): resolution, requests, the pump.
if(TARGET gfx_assets)
    add_subdirectory(assets)
endif()
