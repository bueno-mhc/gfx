// gfx.core.jobs: the schedulers moved from the physics library (whose TaskSchedulerTest still covers loops and started
// work through its aliases): every index once in each, the worker start hook on every worker, for_each_range on the
// caller when there is nothing to split.
#include <gtest/gtest.h>

import std;
import gfx.core.jobs;

namespace
{

using namespace gfx;

TEST(JobSchedulerTest, EveryIndexRunsOnceWithEachScheduler)
{
    InlineJobScheduler inline_scheduler;
    ThreadJobScheduler thread_scheduler{6};
    for (JobScheduler* scheduler : std::array<JobScheduler*, 2>{&inline_scheduler, &thread_scheduler})
    {
        std::vector<std::atomic<int>> visits(10'000);
        scheduler->parallel_for(static_cast<std::uint32_t>(visits.size()), 64, [&visits](std::uint32_t begin, std::uint32_t end) {
            for (std::uint32_t index = begin; index < end; ++index)
            {
                visits[index].fetch_add(1, std::memory_order_relaxed);
            }
        });
        EXPECT_TRUE(std::ranges::all_of(visits, [](const std::atomic<int>& count) { return count.load() == 1; }));
    }
}

TEST(JobSchedulerTest, TheWorkerStartHookRunsOnEveryWorkerThread)
{
    std::mutex mutex;
    std::set<std::uint32_t> workers;
    std::set<std::thread::id> threads;
    {
        ThreadJobScheduler scheduler{5, [&](std::uint32_t worker) {
                                         const std::scoped_lock lock{mutex};
                                         workers.insert(worker);
                                         threads.insert(std::this_thread::get_id());
                                     }};
        EXPECT_EQ(scheduler.concurrency(), 5U);
    }
    EXPECT_EQ(workers, (std::set<std::uint32_t>{1, 2, 3, 4})) << "workers 1 to threads − 1; the caller is thread 0";
    EXPECT_EQ(threads.size(), 4U);
    EXPECT_FALSE(threads.contains(std::this_thread::get_id()));
}

TEST(JobSchedulerTest, ForEachRangeRunsOnTheCallerWhenThereIsNothingToSplit)
{
    ThreadJobScheduler scheduler{4};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges;
    const std::thread::id caller = std::this_thread::get_id();
    bool on_caller = true;
    for_each_range(&scheduler, 100, 64, [&](std::uint32_t begin, std::uint32_t end) {
        ranges.emplace_back(begin, end);
        on_caller = on_caller && std::this_thread::get_id() == caller;
    });
    EXPECT_EQ(ranges, (std::vector<std::pair<std::uint32_t, std::uint32_t>>{{0, 100}}));
    EXPECT_TRUE(on_caller);
    ranges.clear();
    for_each_range(nullptr, 7, 1, [&](std::uint32_t begin, std::uint32_t end) { ranges.emplace_back(begin, end); });
    EXPECT_EQ(ranges, (std::vector<std::pair<std::uint32_t, std::uint32_t>>{{0, 7}}));
}

TEST(JobSchedulerTest, ReservedStartedWorkRunsAndFinishesInAnyOrder)
{
    // Room for 64 at once, then 64 started together and finished last to first, three times (slots reused), and more than
    // reserved (the scheduler grows as before).
    for (const std::uint32_t threads : {1U, 4U})
    {
        ThreadJobScheduler scheduler{threads};
        InlineJobScheduler inline_scheduler;
        inline_scheduler.reserve(64);
        scheduler.reserve(64);
        std::atomic<std::uint32_t> done{0};
        for (std::uint32_t round = 0; round < 3; ++round)
        {
            std::vector<JobTicket> tickets;
            for (std::uint32_t index = 0; index < 64 + round * 40; ++index)
            {
                tickets.push_back(scheduler.start([&done] { done.fetch_add(1); }));
            }
            for (auto ticket = tickets.rbegin(); ticket != tickets.rend(); ++ticket)
            {
                scheduler.finish(*ticket);
            }
        }
        EXPECT_EQ(done.load(), 3U * 64U + 40U + 80U) << threads << " threads";
    }
}

TEST(JobSchedulerTest, TryFinishReturnsAtOnceWhileTheWorkRuns)
{
    // A job held by a flag: try_finish() is false (and runs nothing) until it returns, then true once; a job that throws
    // rethrows from try_finish(). The base class finishes at once.
    ThreadJobScheduler scheduler{2};
    std::atomic<bool> release{false};
    std::atomic<bool> done{false};
    const JobTicket ticket = scheduler.start([&] {
        while (!release.load())
        {
            std::this_thread::yield();
        }
        done.store(true);
    });
    for (int attempt = 0; attempt < 100; ++attempt)
    {
        EXPECT_FALSE(scheduler.try_finish(ticket));
    }
    release.store(true);
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds{30};
    bool finished = false;
    while (!finished && std::chrono::steady_clock::now() < limit)
    {
        finished = scheduler.try_finish(ticket);
    }
    EXPECT_TRUE(finished);
    EXPECT_TRUE(done.load());
    EXPECT_TRUE(scheduler.try_finish(ticket)) << "a finished ticket is finished";

    const JobTicket failing = scheduler.start([] { throw std::runtime_error{"failed"}; });
    bool thrown = false;
    const auto failing_limit = std::chrono::steady_clock::now() + std::chrono::seconds{30};
    while (!thrown && std::chrono::steady_clock::now() < failing_limit)
    {
        try
        {
            static_cast<void>(scheduler.try_finish(failing));
        }
        catch (const std::runtime_error&)
        {
            thrown = true;
        }
    }
    EXPECT_TRUE(thrown);

    InlineJobScheduler inline_scheduler;
    bool ran = false;
    EXPECT_TRUE(inline_scheduler.try_finish(inline_scheduler.start([&ran] { ran = true; })));
    EXPECT_TRUE(ran);
}

} // namespace
