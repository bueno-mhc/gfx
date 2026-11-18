# The animation benchmark: gfx_animation_benchmark [--modes raw,system] [--characters 100,500] [--threads 1,6,0] [--frames 200]
# [--warm-up 20] [--vertices 0] (benchmark.cpp tells what each does). A10 adds every budget of docs/animation-design.md §6, baselines and
# a gate.
add_executable(gfx_animation_benchmark benchmark.cpp)
target_link_libraries(gfx_animation_benchmark PRIVATE gfx::animation gfx::project_options)
gfx_deploy_runtime_dependencies(gfx_animation_benchmark)

if(GFX_BUILD_TESTS)
    # A few frames of a few characters on one and two threads: the harness runs (any build; no timing is judged).
    add_test(NAME AnimationBenchmark.Smoke
             COMMAND gfx_animation_benchmark --characters 20 --threads 1,2 --frames 5 --warm-up 1 --vertices 100)
    set_tests_properties(AnimationBenchmark.Smoke PROPERTIES LABELS example)
endif()
