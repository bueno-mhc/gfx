# The asset manager's micro benchmarks (Google Benchmark): gfx_asset_benchmark [--benchmark_filter=...]
# [--benchmark_repetitions=10] (benchmark.cpp tells what each measures). Numbers come from the optimized build; the macro
# simulation and the regression gate come in later phases (docs/asset-manager-design.md §12, §15).
include(GfxDependencies)
gfx_require_google_benchmark()

add_executable(gfx_asset_benchmark benchmark.cpp)
target_link_libraries(gfx_asset_benchmark PRIVATE gfx::assets gfx::google_benchmark gfx::project_options)
gfx_deploy_runtime_dependencies(gfx_asset_benchmark)

# The storage layer's IO throughput against the device: gfx_asset_io_benchmark [--directory <dir>] [--size <MiB>]
# [--block <KiB>] [--depths 8,16,32] [--threads 8] [--keep] (unbuffered reads of a file it writes).
add_executable(gfx_asset_io_benchmark io_benchmark.cpp)
target_link_libraries(gfx_asset_io_benchmark PRIVATE gfx::assets gfx::project_options)
gfx_deploy_runtime_dependencies(gfx_asset_io_benchmark)

if(GFX_BUILD_TESTS)
    # Every benchmark, briefly: the harnesses run (any build; no timing is judged).
    add_test(NAME AssetBenchmark.Smoke
             COMMAND gfx_asset_benchmark --benchmark_min_time=0.01s)
    add_test(NAME AssetBenchmark.IoSmoke
             COMMAND gfx_asset_io_benchmark --size 64 --depths 8)
    set_tests_properties(AssetBenchmark.Smoke AssetBenchmark.IoSmoke PROPERTIES LABELS example)
endif()
