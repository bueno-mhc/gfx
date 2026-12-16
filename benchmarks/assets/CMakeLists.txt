# The asset manager's micro benchmarks (Google Benchmark): gfx_asset_benchmark [--benchmark_filter=...]
# [--benchmark_repetitions=10] [--check-baseline <dir>] [--record-baseline <dir>] (benchmark.cpp tells what each measures and
# how the gate judges). Numbers come from the optimized build; this machine's baselines are kept in baselines/.
include(GfxDependencies)
gfx_require_google_benchmark()

add_executable(gfx_asset_benchmark benchmark.cpp)
gfx_add_benchmark_environment(gfx_asset_benchmark)
target_link_libraries(gfx_asset_benchmark PRIVATE gfx::assets gfx::google_benchmark gfx::project_options)
gfx_deploy_runtime_dependencies(gfx_asset_benchmark)

# The storage layer's IO throughput against the device: gfx_asset_io_benchmark [--directory <dir>] [--size <MiB>]
# [--block <KiB>] [--depths 8,16,32] [--threads 8] [--keep] (unbuffered reads of a file it writes).
add_executable(gfx_asset_io_benchmark io_benchmark.cpp)
target_link_libraries(gfx_asset_io_benchmark PRIVATE gfx::assets gfx::project_options)
gfx_deploy_runtime_dependencies(gfx_asset_io_benchmark)

# Virtualized geometry (AM7.4): cooked sizes per codec and hierarchy width, page decoding, the graph's verification, request
# → first coarse mesh from a pack on disk, graph-first against interleaved reads, the CPU traversal 4- against 8-wide:
# gfx_geometry_benchmark [--triangles <n>] [--repetitions <n>] [--threads <n>] [--directory <dir>] (results in PERFORMANCE.md).
if(TARGET gfx_asset_import)
    add_executable(gfx_geometry_benchmark geometry_benchmark.cpp)
    target_link_libraries(gfx_geometry_benchmark PRIVATE gfx::asset_import gfx::project_options)
    gfx_deploy_runtime_dependencies(gfx_geometry_benchmark)
endif()

# Virtual-texture tile and virtualized-geometry page latency at a paced frame rate (AM10.2): a virtual texture and a
# geometry cooked into packs on disk, streamed back by both providers over a simulated GPU (or a GPU with --device) while a
# camera flies over them at 60 frames a second in real time: gfx_streaming_latency [--seconds <s>] [--device <index>] ...
# (streaming_latency.cpp lists its options; results in PERFORMANCE.md).
if(TARGET gfx_asset_import)
    add_executable(gfx_streaming_latency streaming_latency.cpp)
    target_link_libraries(gfx_streaming_latency PRIVATE gfx::asset_import gfx::project_options)
    if(TARGET gfx_assets_graphics)
        target_link_libraries(gfx_streaming_latency PRIVATE gfx::assets_graphics)
        target_compile_definitions(gfx_streaming_latency PRIVATE GFX_STREAMING_LATENCY_GPU)
    endif()
    gfx_deploy_runtime_dependencies(gfx_streaming_latency)
endif()

# World streaming end to end (AM8.3): a seeded world written into a pack on disk, streamed back by an AssetManager and a
# WorldStreamer while a source walks at each speed and fast-travels, 60 frames a second in real time (world_simulation.cpp
# lists its options); exit 1 when a source entered a cell before it was ACTIVE. With the physics bridge, --physics adds the
# PhysicsCellActivator over a reference physics world (results in PERFORMANCE.md).
add_executable(gfx_world_simulation world_simulation.cpp)
gfx_add_benchmark_environment(gfx_world_simulation)
target_link_libraries(gfx_world_simulation PRIVATE gfx::assets gfx::project_options)
if(TARGET gfx_assets_physics AND TARGET gfx_physics)
    target_link_libraries(gfx_world_simulation PRIVATE gfx::assets_physics gfx::physics)
    target_compile_definitions(gfx_world_simulation PRIVATE GFX_WORLD_SIMULATION_PHYSICS)
endif()
gfx_deploy_runtime_dependencies(gfx_world_simulation)

if(GFX_BUILD_TESTS)
    # Every benchmark, briefly: the harnesses run (any build; no timing is judged).
    add_test(NAME AssetBenchmark.Smoke
             COMMAND gfx_asset_benchmark --benchmark_min_time=0.01s)
    add_test(NAME AssetBenchmark.IoSmoke
             COMMAND gfx_asset_io_benchmark --size 64 --depths 8)
    set_tests_properties(AssetBenchmark.Smoke AssetBenchmark.IoSmoke PROPERTIES LABELS example)
    if(TARGET gfx_geometry_benchmark)
        add_test(NAME AssetBenchmark.GeometrySmoke
                 COMMAND gfx_geometry_benchmark --triangles 20000 --repetitions 2 --threads 4
                         --directory ${CMAKE_CURRENT_BINARY_DIR}/geometry_benchmark_data)
        set_tests_properties(AssetBenchmark.GeometrySmoke PROPERTIES LABELS example)
    endif()
    if(TARGET gfx_streaming_latency)
        # Small content, two short flights (no timing judged).
        add_test(NAME AssetBenchmark.StreamingLatencySmoke
                 COMMAND gfx_streaming_latency --seconds 2 --texture-size 1024 --triangles 20000 --speeds 30 --no-cuts
                         --directory ${CMAKE_CURRENT_BINARY_DIR}/streaming_latency_data)
        set_tests_properties(AssetBenchmark.StreamingLatencySmoke PROPERTIES LABELS example)
    endif()
    # A small world streamed at a walk and a run, and two fast travels: no cell entered before it is ACTIVE.
    set(_gfx_world_simulation_arguments --cells 24 --cell-size 32 --seconds 2 --speeds 6,60 --fast-travels 2
        --load-radius 96 --unload-radius 128 --directory ${CMAKE_CURRENT_BINARY_DIR}/world_simulation_data)
    if(TARGET gfx_assets_physics AND TARGET gfx_physics)
        list(APPEND _gfx_world_simulation_arguments --physics)
    endif()
    add_test(NAME WorldSimulation.Smoke
             COMMAND gfx_world_simulation ${_gfx_world_simulation_arguments})
    set_tests_properties(WorldSimulation.Smoke PROPERTIES LABELS example)

    # The soak, briefly: two simulated minutes of a small world, two milliseconds a frame (any build; no hitch judged; no
    # allocation on the frame's thread after its warm-up). Half a millisecond a frame (33 times real time) entered cells before
    # they were active when the processor was saturated (a parallel CTest run): the reads and decodes could not keep up.
    add_test(NAME WorldSimulation.SoakSmoke
             COMMAND gfx_world_simulation --soak 2 --soak-frame-ms 2 --cells 24 --cell-size 32 --load-radius 96 --unload-radius 128
                     --soak-budget-mib 8 --hitch-ms 1000 --check-allocations
                     --directory ${CMAKE_CURRENT_BINARY_DIR}/world_soak_smoke_data)
    set_tests_properties(WorldSimulation.SoakSmoke PROPERTIES LABELS example)

    # The gates (AM10.3; only with GFX_RUN_BENCHMARKS=1, an optimized build — the profile build is the one measured):
    # the micro benchmarks against this machine's baseline (5 % on medians of ten runs) and the design's targets; the world
    # simulation's scenarios against the targets with no allocation on the frame's thread; the soak, one simulated hour.
    add_test(NAME AssetBenchmark.Gate
             COMMAND gfx_asset_benchmark --only-when-asked --check-baseline ${CMAKE_CURRENT_SOURCE_DIR}/baselines)
    add_test(NAME WorldSimulation.Gate
             COMMAND gfx_world_simulation --only-when-asked --check-targets --check-allocations --pumps 2
                     --directory ${CMAKE_CURRENT_BINARY_DIR}/world_simulation_gate_data
                     --report ${CMAKE_CURRENT_BINARY_DIR}/world_simulation_gate.md)
    add_test(NAME WorldSimulation.Soak
             COMMAND gfx_world_simulation --only-when-asked --soak 60 --check-targets --check-allocations --pumps 2
                     --directory ${CMAKE_CURRENT_BINARY_DIR}/world_soak_data --report ${CMAKE_CURRENT_BINARY_DIR}/world_soak.md)
    set_tests_properties(AssetBenchmark.Gate WorldSimulation.Gate WorldSimulation.Soak
                         PROPERTIES LABELS benchmark SKIP_RETURN_CODE 77 RUN_SERIAL TRUE TIMEOUT 7200)
endif()
