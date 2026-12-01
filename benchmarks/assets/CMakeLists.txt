# The asset manager's micro benchmarks (Google Benchmark): gfx_asset_benchmark [--benchmark_filter=...]
# [--benchmark_repetitions=10] (benchmark.cpp tells what each measures). Numbers come from the optimized build; the macro
# simulation and the regression gate come in later phases (docs/asset-manager-design.md §12, §15).
include(GfxDependencies)
gfx_require_google_benchmark()

add_executable(gfx_asset_benchmark benchmark.cpp)
target_link_libraries(gfx_asset_benchmark PRIVATE gfx::assets gfx::google_benchmark gfx::project_options)
gfx_deploy_runtime_dependencies(gfx_asset_benchmark)

if(GFX_BUILD_TESTS)
    # Every benchmark, briefly: the harness runs (any build; no timing is judged).
    add_test(NAME AssetBenchmark.Smoke
             COMMAND gfx_asset_benchmark --benchmark_min_time=0.01s)
    set_tests_properties(AssetBenchmark.Smoke PROPERTIES LABELS example)
endif()
