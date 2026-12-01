// The asset manager's steady-state frames allocate nothing: this executable counts every operator new (on every thread:
// the job scheduler's workers too) while frames request new and cached assets, resolve, release, pump, evict and reclaim
// — once the warm-up has grown every pool to its working size.
#include <gtest/gtest.h>

import std;
import gfx.assets;
import gfx.tests.assets_support;

namespace
{

std::atomic<bool> g_counting{false};
std::atomic<std::uint64_t> g_allocations{0};

} // namespace

// Global allocation functions of this executable: counted while g_counting is set. Never inlined, like the deletes: an
// optimized caller would otherwise pair malloc() with operator delete (-Wmismatched-new-delete in Release builds).
[[gnu::noinline]] auto
operator new(std::size_t size) -> void*
{
    if (g_counting.load(std::memory_order_relaxed))
    {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* memory = std::malloc(size == 0 ? 1 : size); memory != nullptr)
    {
        return memory;
    }
    throw std::bad_alloc{};
}

[[gnu::noinline]] auto
operator new[](std::size_t size) -> void*
{
    return operator new(size);
}

[[gnu::noinline]] void
operator delete(void* memory) noexcept
{
    std::free(memory);
}

[[gnu::noinline]] void
operator delete[](void* memory) noexcept
{
    std::free(memory);
}

[[gnu::noinline]] void
operator delete(void* memory,
                std::size_t) noexcept
{
    std::free(memory);
}

[[gnu::noinline]] void
operator delete[](void* memory,
                  std::size_t) noexcept
{
    std::free(memory);
}

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::guid;
using gfx::tests::TestNumber;

/// One frame of an application: 48 of 512 assets requested (some new, some cached), resolved, a batch of 16 more, every
/// reference dropped, the pump, eviction of 64 unreferenced ones.
void
frame_of_work(AssetManager& manager,
              std::uint64_t frame,
              std::mt19937& random,
              std::array<AssetReference<TestNumber>, 64>& references,
              std::array<AssetGuid, 16>& batch)
{
    for (std::size_t index = 0; index < 48; ++index)
    {
        references[index] = manager.request<TestNumber>(guid(random() % 512), {.priority = static_cast<RequestPriority>(random() % 5)});
    }
    for (AssetGuid& member : batch)
    {
        member = guid(random() % 512);
    }
    manager.request_batch<TestNumber>(batch, {}, std::span{references}.subspan(48));
    std::uint64_t sum = 0;
    for (const AssetReference<TestNumber>& reference : references)
    {
        sum += manager.get(reference).value + static_cast<std::uint64_t>(manager.state(reference));
    }
    static_cast<void>(sum);
    manager.pump(frame);
    for (AssetReference<TestNumber>& reference : references)
    {
        reference.reset();
    }
    manager.pump(frame);
    static_cast<void>(manager.evict_unreferenced(64));
}

TEST(AssetAllocationTest, SteadyStateFramesAllocateNothing)
{
    for (const bool threaded : {false, true})
    {
        // Warm-up: every pool (slots, payloads, the scheduler's queues, the counters' thread shards) at its working size.
        ThreadJobScheduler scheduler{4};
        MemoryAssetSource source;
        gfx::tests::add_numbers(source, 512);
        AssetManager manager{AssetManagerDescription{.configuration = {.maximum_assets = 1024}, .source = &source, .jobs = threaded ? &scheduler : nullptr}};
        manager.register_type<TestNumber>();
        std::mt19937 random{7};
        std::array<AssetReference<TestNumber>, 64> references{};
        std::array<AssetGuid, 16> batch{};
        std::uint64_t frame = 0;
        for (std::uint32_t warm_up = 0; warm_up < 200; ++warm_up)
        {
            frame_of_work(manager, ++frame, random, references, batch);
        }

        // The hook counts (a string too long for its own buffer allocates once).
        g_allocations = 0;
        g_counting = true;
        {
            const std::string allocated(100, 'x');
            ASSERT_EQ(g_allocations.load(), 1U) << allocated.size();
        }

        // Counted frames.
        g_allocations = 0;
        for (std::uint32_t counted = 0; counted < 200; ++counted)
        {
            frame_of_work(manager, ++frame, random, references, batch);
        }
        g_counting = false;
        EXPECT_EQ(g_allocations.load(), 0U) << (threaded ? "with a thread scheduler" : "jobs on the owning thread");
        const AssetManagerStatistics statistics = manager.statistics();
        EXPECT_GT(statistics.evicted, 1000U);
        EXPECT_GT(statistics.ready, 1000U);
        EXPECT_EQ(statistics.failed, 0U);
        gfx::tests::pump_until(manager, frame, [&] { return manager.statistics().in_flight == 0; }, 100000);
    }
}

} // namespace
