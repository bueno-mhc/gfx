# The render graph's compile times: gfx_render_graph_benchmark [--frames 200] [--passes 200] [--check-targets] [--device N]
# [--only-when-asked]
# (benchmark.cpp tells what each does; targets in docs/PERFORMANCE.md).
add_executable(gfx_render_graph_benchmark benchmark.cpp)
target_link_libraries(gfx_render_graph_benchmark PRIVATE gfx::render_graph gfx::gfx gfx::project_options)
gfx_deploy_runtime_dependencies(gfx_render_graph_benchmark)

if(GFX_BUILD_TESTS)
    # A few frames: the harness runs (any build; no timing is judged).
    add_test(NAME RenderGraphBenchmark.Smoke COMMAND gfx_render_graph_benchmark --frames 10)
    set_tests_properties(RenderGraphBenchmark.Smoke PROPERTIES LABELS example SKIP_RETURN_CODE 77)
    gfx_use_gpu_in_tests(RenderGraphBenchmark.Smoke)

    # The targets: a cold compile of 200 passes under 1 ms, a cached one under 0.05 ms (optimized builds; with the other
    # benchmarks only when GFX_RUN_BENCHMARKS=1).
    add_test(NAME RenderGraphBenchmark.Gate COMMAND gfx_render_graph_benchmark --only-when-asked --frames 1000 --check-targets)
    set_tests_properties(RenderGraphBenchmark.Gate PROPERTIES LABELS benchmark SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
endif()
