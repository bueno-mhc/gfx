// The AssetManager under threads: sixteen threads request, resolve and release while the owning thread pumps and evicts
// (a table smaller than the assets, so slots are reused all the time); references copied and dropped from many threads;
// shutdown with ten thousand requests in flight.
#include <gtest/gtest.h>

import std;
import gfx.assets;
import gfx.tests.assets_support;

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::guid;
using gfx::tests::TestNumber;

TEST(AssetConcurrencyTest, ManyThreadsRequestResolveAndReleaseWhileThePumpEvicts)
{
    // 2 000 assets for 1 024 slots: requests, references kept a while, resolutions; the pump evicts when the table fills.
    // The requesting threads wait for a new frame every 32 requests.
    // Most requests are replaced before their job starts (cancelled), so cancellation, publication, eviction and slot
    // reuse all run at once on many threads.
    constexpr std::uint64_t ASSETS = 2000;
    constexpr std::uint32_t THREADS = 16;
    constexpr std::uint32_t ITERATIONS = 6000;
    ThreadJobScheduler scheduler{4};
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, ASSETS);
    AssetManager manager{AssetManagerDescription{.configuration = {.maximum_assets = 1024, .jobs_in_flight = 64}, .source = &source, .jobs = &scheduler}};
    manager.register_type<TestNumber>();

    std::atomic<std::uint32_t> finished{0};
    std::atomic<std::uint64_t> wrong_values{0};
    std::atomic<std::uint64_t> ready_reads{0};
    std::atomic<std::uint64_t> refused{0};
    std::vector<std::jthread> threads;
    for (std::uint32_t thread = 0; thread < THREADS; ++thread)
    {
        threads.emplace_back([&, thread]
                             {
                                 // Each thread keeps up to eight references, replacing one at random each iteration.
                                 std::mt19937_64 random{thread + 1};
                                 std::array<AssetReference<TestNumber>, 8> kept{};
                                 std::array<std::uint64_t, 8> kept_numbers{};
                                 for (std::uint32_t iteration = 0; iteration < ITERATIONS; ++iteration)
                                 {
                                     const std::uint64_t number = random() % ASSETS;
                                     const std::size_t slot = random() % kept.size();
                                     kept[slot] = manager.request<TestNumber>(guid(number),
                                                                              {.priority = static_cast<RequestPriority>(random() % 5)});
                                     kept_numbers[slot] = number;
                                     if (!kept[slot])
                                     {
                                         refused.fetch_add(1, std::memory_order_relaxed);
                                     }

                                     // Whatever is kept resolves to its own value or the placeholder, never another's.
                                     for (std::size_t index = 0; index < kept.size(); ++index)
                                     {
                                         const std::uint64_t value = manager.get(kept[index]).value;
                                         if (value == 1000 + kept_numbers[index])
                                         {
                                             ready_reads.fetch_add(1, std::memory_order_relaxed);
                                         }
                                         else if (value != 0xDEAD)
                                         {
                                             wrong_values.fetch_add(1, std::memory_order_relaxed);
                                         }
                                     }
                                     std::this_thread::yield();

                                     // Paced with the pump (a frame at least every 32 requests), so loads, evictions and
                                     // reuse happen whatever the machine's load.
                                     if (iteration % 32 == 31)
                                     {
                                         const std::uint64_t seen = manager.frame();
                                         while (manager.frame() == seen)
                                         {
                                             std::this_thread::yield();
                                         }
                                     }
                                 }
                                 finished.fetch_add(1);
                             });
    }

    // The owning thread pumps; when the table is nearly full it evicts what nobody holds.
    std::uint64_t frame = 0;
    while (finished.load() < THREADS)
    {
        manager.pump(++frame);
        if (manager.statistics().live_assets > 900)
        {
            static_cast<void>(manager.evict_unreferenced(256));
        }
        std::this_thread::yield();
    }
    threads.clear();
    gfx::tests::pump_until(manager, frame, [&] { return manager.statistics().in_flight == 0 && manager.statistics().queued == 0; }, 100000);

    const AssetManagerStatistics statistics = manager.statistics();
    EXPECT_EQ(wrong_values.load(), 0U);
    // Enough of every path to matter: assets read READY, evicted and their slots reused (the table, smaller than the
    // assets and refilled faster than cancelled requests are reclaimed, also refuses requests: a full table's answer).
    EXPECT_GT(ready_reads.load(), 1000U);
    EXPECT_GT(statistics.ready, 1000U);
    EXPECT_GT(statistics.evicted, 500U);
    EXPECT_GT(statistics.cancelled, 1000U);
    EXPECT_GT(statistics.deduplicated, 0U);
    EXPECT_EQ(statistics.requests, std::uint64_t{THREADS} * ITERATIONS);
    EXPECT_EQ(statistics.capacity_failures, refused.load());
    EXPECT_LE(statistics.live_assets, 1024U);
    EXPECT_EQ(statistics.started, statistics.ready + statistics.failed);
    EXPECT_EQ(statistics.failed, 0U);
    std::cout << std::format("{} requests, {} deduplicated, {} started, {} cancelled, {} evicted, {} refused, {} frames\n",
                             statistics.requests, statistics.deduplicated, statistics.started, statistics.cancelled, statistics.evicted,
                             statistics.capacity_failures, frame);
}

TEST(AssetConcurrencyTest, ReferencesCopiedAndDroppedOnManyThreadsKeepTheirCount)
{
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 1);
    AssetManager manager{AssetManagerDescription{.source = &source}};
    manager.register_type<TestNumber>();
    const AssetReference<TestNumber> held = manager.request<TestNumber>(guid(0));
    manager.pump(1);
    std::atomic<std::uint64_t> wrong{0};
    {
        std::vector<std::jthread> threads;
        for (std::uint32_t thread = 0; thread < 16; ++thread)
        {
            threads.emplace_back([&]
                                 {
                                     for (std::uint32_t iteration = 0; iteration < 20000; ++iteration)
                                     {
                                         const AssetReference<TestNumber> copy = held;
                                         AssetReference<TestNumber> moved = copy;
                                         const AssetReference<TestNumber> taken = std::move(moved);
                                         if (manager.get(taken).value != 1000)
                                         {
                                             wrong.fetch_add(1);
                                         }
                                     }
                                 });
        }
        for (std::uint64_t frame = 2; frame < 50; ++frame)
        {
            manager.pump(frame);
            EXPECT_EQ(manager.evict_unreferenced(10), 0U);
        }
    }
    manager.pump(100);
    EXPECT_EQ(wrong.load(), 0U);
    EXPECT_EQ(manager.information(held.untyped().handle())->references, 1U);
}

TEST(AssetConcurrencyTest, ShutdownWithTenThousandRequestsInFlight)
{
    // Requests from four threads, a few frames of jobs (each read sleeping 50 µs), then everything released and the
    // manager destroyed while jobs still run: it waits for them, frees everything, hangs on nothing.
    ThreadJobScheduler scheduler{4};
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 10000);
    source.set_read_delay(std::chrono::milliseconds{2});
    const auto start = std::chrono::steady_clock::now();
    {
        AssetManager manager{AssetManagerDescription{.configuration = {.maximum_assets = 16384, .jobs_in_flight = 64}, .source = &source, .jobs = &scheduler}};
        manager.register_type<TestNumber>();
        std::array<std::vector<AssetReference<TestNumber>>, 4> references;
        {
            std::vector<std::jthread> threads;
            for (std::uint32_t thread = 0; thread < 4; ++thread)
            {
                threads.emplace_back([&, thread]
                                     {
                                         for (std::uint64_t number = thread; number < 10000; number += 4)
                                         {
                                             references[thread].push_back(manager.request<TestNumber>(guid(number)));
                                         }
                                     });
            }
        }
        for (std::uint64_t frame = 1; frame <= 3; ++frame)
        {
            manager.pump(frame);
        }
        const AssetManagerStatistics statistics = manager.statistics();
        const std::string summary = std::format("queued {} in flight {} started {} ready {} failed {} cancelled {} requests {} live {}", statistics.queued,
                                                statistics.in_flight, statistics.started, statistics.ready, statistics.failed, statistics.cancelled,
                                                statistics.requests, statistics.live_assets);
        EXPECT_GT(statistics.queued, 9000U) << summary;
        EXPECT_GT(statistics.in_flight, 0U) << summary;
        for (auto& list : references)
        {
            list.clear();
        }
    }
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds{30});
}

} // namespace
