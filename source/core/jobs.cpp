// The library's job schedulers: inline, and a pool of std::jthread workers that take ranges with an atomic counter while
// the caller takes some too and then waits for the last range, and that run started work from a queue. (Moved from the
// physics library's tasks.cpp; physics names its workers through the start hook.)
module gfx.core.jobs;

import std;

namespace gfx
{

namespace
{

/// The ranges of a loop of @p count items in pieces of @p size: [index · size, min(count, (index + 1) · size)).
struct Ranges
{
    std::uint32_t count = 0;
    std::uint32_t size = 1;

    [[nodiscard]] auto number() const noexcept -> std::uint32_t
    {
        return count == 0 ? 0 : (count + size - 1) / size;
    }
};

} // namespace

auto
JobScheduler::start(StartedJob job) -> JobTicket
{
    job();
    return {};
}

void
JobScheduler::finish(JobTicket /*ticket*/)
{
}

auto
JobScheduler::try_finish(JobTicket ticket) -> bool
{
    finish(ticket);
    return true;
}

void
JobScheduler::reserve(std::uint32_t /*started*/)
{
}

void
InlineJobScheduler::parallel_for(std::uint32_t count,
                                 std::uint32_t minimum_range,
                                 const JobFunction& job)
{
    const std::uint32_t size = std::max(1U, minimum_range);
    for (std::uint32_t begin = 0; begin < count; begin += size)
    {
        job(begin, std::min(count, begin + size));
    }
}

/// The pool: workers sleep on `work` until a loop is posted (its generation changes) or work is queued; they take
/// ranges until none is left and count the finished ones, or run the oldest queued work. The caller of a loop returns
/// when every range is done and no worker is still taking ranges, and marks the loop over (no job) before it does: a
/// worker woken late joins only a loop in progress, so that none reads the next loop's counter while thinking it is
/// this one's.
struct ThreadJobScheduler::State
{
    /// A started piece of work in its slot.
    struct Started
    {
        StartedJob job{};
        std::uint32_t generation = 0;
        bool done = true;
        std::exception_ptr failure{};
    };

    std::uint32_t threads = 1;
    std::mutex mutex{};
    std::condition_variable work{};
    std::condition_variable finished{};
    std::uint64_t generation = 0;
    std::uint32_t active = 0;
    bool stopping = false;

    // The loop being run.
    const JobFunction* job = nullptr;
    Ranges ranges{};
    std::atomic<std::uint32_t> next{0};
    std::atomic<std::uint32_t> done{0};
    std::exception_ptr failure{};

    /// Slots waiting for a thread, oldest first: a ring that grows (doubling) only when full, so a steady flow of started
    /// work allocates nothing (a std::deque allocated a block every 128 jobs and freed one every 128).
    struct SlotQueue
    {
        std::vector<std::uint32_t> items{};
        std::size_t head = 0;
        std::size_t count = 0;

        [[nodiscard]] auto empty() const noexcept -> bool
        {
            return count == 0;
        }

        void push_back(std::uint32_t slot)
        {
            // Full: a larger ring, oldest first from index 0.
            if (count == items.size())
            {
                std::vector<std::uint32_t> grown(std::max<std::size_t>(16, items.size() * 2));
                for (std::size_t index = 0; index < count; ++index)
                {
                    grown[index] = items[(head + index) % items.size()];
                }
                items = std::move(grown);
                head = 0;
            }
            items[(head + count) % items.size()] = slot;
            ++count;
        }

        [[nodiscard]] auto front() const noexcept -> std::uint32_t
        {
            return items[head];
        }

        /// Room for @p capacity slots (oldest first from index 0 when it grows).
        void reserve(std::size_t capacity)
        {
            if (capacity <= items.size())
            {
                return;
            }
            std::vector<std::uint32_t> grown(capacity);
            for (std::size_t index = 0; index < count; ++index)
            {
                grown[index] = items[(head + index) % items.size()];
            }
            items = std::move(grown);
            head = 0;
        }

        void pop_front() noexcept
        {
            head = (head + 1) % items.size();
            --count;
        }
    };

    // Started work: slots (reused), the queue of slots waiting for a thread (under mutex).
    std::vector<Started> started{};
    std::vector<std::uint32_t> free_slots{};
    SlotQueue queue{};
    std::uint32_t next_generation = 1;

    std::vector<std::jthread> workers{};

    /// Runs the oldest queued work; `lock` (held on entry and exit) is released while it runs.
    void run_queued(std::unique_lock<std::mutex>& lock)
    {
        const std::uint32_t slot = queue.front();
        queue.pop_front();
        StartedJob queued = std::move(started[slot].job);
        lock.unlock();
        std::exception_ptr thrown;
        try
        {
            queued();
        }
        catch (...)
        {
            thrown = std::current_exception();
        }
        lock.lock();
        started[slot].failure = thrown;
        started[slot].done = true;
        finished.notify_all();
    }

    /// Runs ranges until none is left.
    void run_ranges()
    {
        const std::uint32_t total = ranges.number();
        for (std::uint32_t index = next.fetch_add(1, std::memory_order_relaxed); index < total; index = next.fetch_add(1, std::memory_order_relaxed))
        {
            const std::uint32_t begin = index * ranges.size;
            try
            {
                (*job)(begin, std::min(ranges.count, begin + ranges.size));
            }
            catch (...)
            {
                const std::scoped_lock lock{mutex};
                failure = failure ? failure : std::current_exception();
            }
            done.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    void worker(const std::stop_token& stop)
    {
        std::uint64_t seen = 0;
        while (true)
        {
            {
                std::unique_lock lock{mutex};
                work.wait(lock, [&] { return stopping || stop.stop_requested() || generation != seen || !queue.empty(); });
                if (stopping || stop.stop_requested())
                {
                    return;
                }
                if (generation == seen)
                {
                    // Started work, then wait again.
                    run_queued(lock);
                    continue;
                }
                seen = generation;
                if (job == nullptr)
                {
                    // Woken late, for a loop that is over: joining it would take the next loop's ranges with this one's count.
                    continue;
                }
                ++active;
            }
            run_ranges();
            {
                const std::scoped_lock lock{mutex};
                --active;
            }
            finished.notify_all();
        }
    }
};

ThreadJobScheduler::ThreadJobScheduler(std::uint32_t threads,
                                       WorkerStartFunction on_worker_start)
    : m_state{std::make_unique<State>()}
{
    m_state->threads = std::max(1U, threads);
    for (std::uint32_t index = 1; index < m_state->threads; ++index)
    {
        m_state->workers.emplace_back([state = m_state.get(), index, on_worker_start](const std::stop_token& stop) {
            // The hook first (a profiler's thread name), then the work loop.
            if (on_worker_start)
            {
                on_worker_start(index);
            }
            state->worker(stop);
        });
    }
}

ThreadJobScheduler::~ThreadJobScheduler()
{
    {
        const std::scoped_lock lock{m_state->mutex};
        m_state->stopping = true;
    }
    m_state->work.notify_all();
    m_state->workers.clear();
}

void
ThreadJobScheduler::parallel_for(std::uint32_t count,
                                 std::uint32_t minimum_range,
                                 const JobFunction& job)
{
    // Ranges of at least the minimum, about four per thread; one thread or one range: on the caller.
    State& state = *m_state;
    const std::uint32_t wanted = std::max(1U, (count + state.threads * 4 - 1) / (state.threads * 4));
    const Ranges ranges{.count = count, .size = std::max(std::max(1U, minimum_range), wanted)};
    if (ranges.number() == 0)
    {
        return;
    }
    if (state.threads == 1 || ranges.number() == 1)
    {
        InlineJobScheduler{}.parallel_for(count, ranges.size, job);
        return;
    }
    {
        const std::scoped_lock lock{state.mutex};
        state.job = &job;
        state.ranges = ranges;
        state.next.store(0, std::memory_order_relaxed);
        state.done.store(0, std::memory_order_relaxed);
        state.failure = nullptr;
        ++state.generation;
    }
    state.work.notify_all();
    state.run_ranges();
    std::exception_ptr failure;
    {
        std::unique_lock lock{state.mutex};
        state.finished.wait(lock, [&] { return state.done.load(std::memory_order_acquire) == ranges.number() && state.active == 0; });
        state.job = nullptr;
        failure = state.failure;
    }
    if (failure)
    {
        std::rethrow_exception(failure);
    }
}

auto
ThreadJobScheduler::concurrency() const noexcept -> std::uint32_t
{
    return m_state->threads;
}

auto
ThreadJobScheduler::start(StartedJob job) -> JobTicket
{
    // One thread: at once on the caller.
    State& state = *m_state;
    if (state.threads == 1)
    {
        return JobScheduler::start(std::move(job));
    }

    // A slot for it, queued for the workers.
    JobTicket ticket{};
    {
        const std::scoped_lock lock{state.mutex};
        if (state.free_slots.empty())
        {
            state.free_slots.push_back(static_cast<std::uint32_t>(state.started.size()));
            state.started.emplace_back();
        }
        ticket.slot = state.free_slots.back();
        state.free_slots.pop_back();
        ticket.generation = state.next_generation;
        state.next_generation = state.next_generation == std::numeric_limits<std::uint32_t>::max() ? 1 : state.next_generation + 1;
        State::Started& slot = state.started[ticket.slot];
        slot.job = std::move(job);
        slot.generation = ticket.generation;
        slot.done = false;
        slot.failure = nullptr;
        state.queue.push_back(ticket.slot);
    }
    state.work.notify_one();
    return ticket;
}

void
ThreadJobScheduler::finish(JobTicket ticket)
{
    // Done at once (one thread), or wait: running queued work meanwhile, or sleeping until a worker finishes some.
    if (ticket.generation == 0)
    {
        return;
    }
    State& state = *m_state;
    std::unique_lock lock{state.mutex};
    if (state.started[ticket.slot].generation != ticket.generation)
    {
        return;
    }

    // The slot is indexed anew each time: queued work run here unlocks, and a start() meanwhile may grow the slots.
    while (!state.started[ticket.slot].done)
    {
        if (!state.queue.empty())
        {
            state.run_queued(lock);
        }
        else
        {
            state.finished.wait(lock);
        }
    }
    const std::exception_ptr failure = std::exchange(state.started[ticket.slot].failure, nullptr);
    state.started[ticket.slot].generation = 0;
    state.free_slots.push_back(ticket.slot);
    lock.unlock();
    if (failure)
    {
        std::rethrow_exception(failure);
    }
}

auto
ThreadJobScheduler::try_finish(JobTicket ticket) -> bool
{
    // Done: its slot freed (what it threw rethrown); not done: nothing run, false.
    if (ticket.generation == 0)
    {
        return true;
    }
    State& state = *m_state;
    std::unique_lock lock{state.mutex};
    if (state.started[ticket.slot].generation != ticket.generation)
    {
        return true;
    }
    if (!state.started[ticket.slot].done)
    {
        return false;
    }
    const std::exception_ptr failure = std::exchange(state.started[ticket.slot].failure, nullptr);
    state.started[ticket.slot].generation = 0;
    state.free_slots.push_back(ticket.slot);
    lock.unlock();
    if (failure)
    {
        std::rethrow_exception(failure);
    }
    return true;
}

void
ThreadJobScheduler::reserve(std::uint32_t started)
{
    // New slots join the free list; the free list and the queue get room for every slot.
    State& state = *m_state;
    const std::scoped_lock lock{state.mutex};
    state.free_slots.reserve(std::max<std::size_t>(started, state.started.size()));
    while (state.started.size() < started)
    {
        state.free_slots.push_back(static_cast<std::uint32_t>(state.started.size()));
        state.started.emplace_back();
    }
    state.queue.reserve(state.started.size());
}

} // namespace gfx
