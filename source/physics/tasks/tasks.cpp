// The physics library's thread pool: core's ThreadJobScheduler with its workers named in profiler traces.
module gfx.physics.tasks;

import std;
import gfx.profiler;

namespace gfx::physics
{

ThreadTaskScheduler::ThreadTaskScheduler(std::uint32_t threads)
    : ThreadJobScheduler(threads, [](std::uint32_t index) { profiler::set_thread_name(std::format("physics task {}", index)); })
{
}

} // namespace gfx::physics
