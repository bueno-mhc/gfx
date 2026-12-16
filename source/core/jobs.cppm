/// @file jobs.cppm
/// @brief The job scheduler the gfx libraries split work over (physics steps, animation updates): the application's job
///        system behind JobScheduler, or the library's InlineJobScheduler (on the caller) and ThreadJobScheduler (a pool
///        of std::jthread workers the caller joins). Parallel loops (parallel_for) and single pieces of work started and
///        finished later (start, finish). Results never depend on the thread count when each range writes only its own
///        items. Moved here from gfx.physics.tasks, which keeps its names (TaskScheduler, ...) as aliases.
export module gfx.core.jobs;

import std;

export namespace gfx
{

/// @brief The work of a range [begin, end) of a parallel loop; called concurrently from several threads (a lambda that
///        captures a pointer or two stays in std::function's own storage: no allocation).
using JobFunction = std::function<void(std::uint32_t begin, std::uint32_t end)>;

/// @brief A piece of work started on its own (JobScheduler::start()); as JobFunction, a small capture is stored inline.
using StartedJob = std::function<void()>;

/// @brief Called on each worker thread of a ThreadJobScheduler when it starts (index 1 to threads − 1), e.g. to name the
///        thread for a profiler.
using WorkerStartFunction = std::function<void(std::uint32_t worker)>;

/// @brief Names the work JobScheduler::start() began, for finish() (generation 0: it is done already).
struct JobTicket
{
    std::uint32_t slot = 0;       ///< The scheduler's.
    std::uint32_t generation = 0; ///< The scheduler's; 0: nothing to wait for.
};

/// @brief Runs the ranges of parallel loops (the application's job system, or one of the library's).
class JobScheduler
{
public:
    virtual ~JobScheduler() = default;

    /// @brief Calls @p job on ranges covering [0, @p count) once each, ranges of at least @p minimum_range items (but
    ///        the last), possibly at the same time on several threads, and returns when every range is done.
    /// @throws The first exception a range threw (the other ranges still run).
    virtual void parallel_for(std::uint32_t count,
                              std::uint32_t minimum_range,
                              const JobFunction& job) = 0;

    /// @brief How many ranges may run at once.
    [[nodiscard]] virtual auto concurrency() const noexcept -> std::uint32_t = 0;

    /// @brief Starts @p job: on another thread when one is free, otherwise later or on the caller. By default it runs at
    ///        once on the caller (and what it throws propagates from start()).
    /// @return What finish() takes, once.
    [[nodiscard]] virtual auto start(StartedJob job) -> JobTicket;

    /// @brief Waits until the work of @p ticket is done; the caller may run other started work meanwhile.
    /// @throws What the work threw.
    virtual void finish(JobTicket ticket);

    /// @brief Finishes @p ticket when its work is done — as finish(), which then waits for nothing — and returns true; returns
    ///        false at once, running nothing, while the work still runs or waits (call again later). By default finish(),
    ///        then true.
    /// @throws What the work threw.
    [[nodiscard]] virtual auto try_finish(JobTicket ticket) -> bool;

    /// @brief Makes room for @p started pieces of started work at once (started, not yet finished), so that starting up to
    ///        that many allocates nothing (an asset manager reserves its jobs in flight). By default nothing to reserve.
    virtual void reserve(std::uint32_t started);
};

/// @brief Calls @p function(begin, end) over [0, @p count): through @p scheduler's parallel_for() in ranges of at least
///        @p minimum_range items when it runs several at once and @p count makes two ranges or more, else once on the
///        caller. @p function must touch only its own items (the results are then those of one loop in order). Allocates
///        nothing: the job captures one pointer.
template<class Function>
void
for_each_range(JobScheduler* scheduler,
               std::size_t count,
               std::uint32_t minimum_range,
               const Function& function)
{
    if (scheduler == nullptr || scheduler->concurrency() < 2 || count < 2 * std::size_t{minimum_range})
    {
        function(std::uint32_t{0}, static_cast<std::uint32_t>(count));
        return;
    }
    const Function* shared = &function;
    scheduler->parallel_for(static_cast<std::uint32_t>(count), minimum_range, [shared](std::uint32_t begin, std::uint32_t end) { (*shared)(begin, end); });
}

/// @brief Runs every range on the calling thread, in order.
class InlineJobScheduler final : public JobScheduler
{
public:
    void parallel_for(std::uint32_t count,
                      std::uint32_t minimum_range,
                      const JobFunction& job) override;

    [[nodiscard]] auto concurrency() const noexcept -> std::uint32_t override
    {
        return 1;
    }
};

/// @brief A pool of worker threads; the calling thread runs ranges too while it waits. One parallel_for() at a time;
///        started work is queued for the workers (any thread may start and finish).
class ThreadJobScheduler : public JobScheduler
{
public:
    /// @param threads         Threads running ranges, the caller included (at least 1; 1 runs everything on the caller).
    /// @param on_worker_start Called first on each worker thread (may be empty).
    explicit ThreadJobScheduler(std::uint32_t threads = std::max(1U, std::thread::hardware_concurrency()),
                                WorkerStartFunction on_worker_start = {});
    ~ThreadJobScheduler() override;

    ThreadJobScheduler(const ThreadJobScheduler&) = delete;
    auto operator=(const ThreadJobScheduler&) -> ThreadJobScheduler& = delete;

    void parallel_for(std::uint32_t count,
                      std::uint32_t minimum_range,
                      const JobFunction& job) override;

    [[nodiscard]] auto concurrency() const noexcept -> std::uint32_t override;

    /// @brief Queues @p job for the workers (on the caller at once with one thread).
    [[nodiscard]] auto start(StartedJob job) -> JobTicket override;

    /// @brief Waits for @p ticket's work, running queued work while it waits.
    void finish(JobTicket ticket) override;

    /// @brief Finishes @p ticket when its work is done (true), else returns false at once without running queued work.
    [[nodiscard]] auto try_finish(JobTicket ticket) -> bool override;

    /// @brief Grows the slots of started work, their free list and the queue to @p started.
    void reserve(std::uint32_t started) override;

private:
    struct State;

private:
    std::unique_ptr<State> m_state;
};

} // namespace gfx
