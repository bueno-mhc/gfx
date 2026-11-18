/// @file tasks.cppm
/// @brief The task scheduler the physics library splits work over (the broad phase's pair search, Box3D's tasks, the
///        framework's loops, soft bodies). The scheduler itself lives in core (gfx.core.jobs, shared with the animation
///        library); the physics library keeps its names as aliases: TaskScheduler is gfx::JobScheduler, so an application
///        gives both libraries one job system. ThreadTaskScheduler is core's pool with its workers named in profiler traces
///        ("physics task 1" ...). Results never depend on the thread count: the library gives each range its own output and
///        merges them in order.
export module gfx.physics.tasks;

import std;
export import gfx.core.jobs;

export namespace gfx::physics
{

using TaskFunction = JobFunction;           ///< The work of a range [begin, end) of a parallel loop.
using StartedTask = StartedJob;             ///< A piece of work started on its own.
using TaskTicket = JobTicket;               ///< Names started work, for finish().
using TaskScheduler = JobScheduler;         ///< Runs the ranges of parallel loops (the application's job system, or one of the library's).
using InlineTaskScheduler = InlineJobScheduler; ///< Runs every range on the calling thread, in order.
using gfx::for_each_range;

/// @brief A pool of worker threads (core's ThreadJobScheduler) whose workers are named "physics task N" in profiler traces.
class ThreadTaskScheduler final : public ThreadJobScheduler
{
public:
    /// @param threads Threads running ranges, the caller included (at least 1; 1 runs everything on the caller).
    explicit ThreadTaskScheduler(std::uint32_t threads = std::max(1U, std::thread::hardware_concurrency()));
};

} // namespace gfx::physics
