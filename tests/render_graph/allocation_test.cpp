// Steady frames of the render graph allocate nothing: this executable counts every operator new while frames are declared,
// compiled (from the cache) and executed on every GPU of the machine — recorded on the calling thread and by jobs, with split
// barriers and the asynchronous queues — after warm-up frames that make the plan, the frames in flight's transients, command
// buffers, events, views and query pools. (Allocations of the driver and the validation layers go through their own modules'
// allocators: not counted.)
#include <gtest/gtest.h>

#include "gpu_test_frame.hpp"

namespace
{

std::atomic<bool> g_counting{false};
std::atomic<std::uint64_t> g_allocations{0};

} // namespace

// Global allocation functions of this executable: counted while g_counting is set. Never inlined either: a caller that saw
// malloc() here and the deletion below would warn of mismatched functions (-Wmismatched-new-delete in Release builds).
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

// Never inlined: an optimized caller would otherwise see free() release memory from operator new
// (-Wmismatched-new-delete in Release builds).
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

using namespace gfx::tests::render_graph_gpu;

/// Frames run before counting: the plan (without, then with the history's previous version), each frame in flight's
/// resources, the timings read back.
constexpr std::uint32_t WARM_UP_FRAMES = 8;
/// Frames counted.
constexpr std::uint32_t COUNTED_FRAMES = 60;

class RenderGraphAllocationTest : public RenderGraphGpuTest
{
protected:
    /// Allocations during the counted frames of @p options recorded with @p scheduler.
    auto count_allocations(const RenderGraphOptions& options,
                           JobScheduler* scheduler) -> std::uint64_t
    {
        make_readbacks(2);
        RenderGraph graph{*m_device, {.frames_in_flight = 2, .scheduler = scheduler, .options = options, .debug_name = "allocation graph"}};
        std::uint64_t counted = 0;
        std::uint64_t first_frame = 0;
        for (std::uint32_t index = 0; index < WARM_UP_FRAMES + COUNTED_FRAMES; ++index)
        {
            const bool counting = index >= WARM_UP_FRAMES;
            g_allocations.store(0);
            g_counting.store(counting || index == 0);
            const std::uint64_t frame = m_timeline->begin_frame();
            graph.begin_frame(frame);
            declare_frame(graph, *m_readbacks[frame % 2]);
            graph.execute({.frame_signal = m_timeline->frame_signal()});
            g_counting.store(false);
            if (counting && g_allocations.load() != 0 && counted == 0)
            {
                ADD_FAILURE() << "frame " << frame << " (counted frame " << index - WARM_UP_FRAMES << ") allocated " << g_allocations.load()
                              << " times";
            }
            counted += counting ? g_allocations.load() : 0;
            first_frame = index == 0 ? g_allocations.load() : first_frame;
        }
        EXPECT_GT(first_frame, 0U) << "the first frame makes the plan and the frame in flight's resources: the counter counts";
        graph.wait_idle();
        EXPECT_EQ(graph.statistics().compilations, 2U) << "the plan stood once the history had its previous version";
        m_first_frame += WARM_UP_FRAMES + COUNTED_FRAMES;
        return counted;
    }
};

TEST_P(RenderGraphAllocationTest, FramesAlternatingBetweenCachedPlansAllocateNothing)
{
    // Three topologies in turn, each a cached plan with its transients in every frame in flight after the warm-up — longer here:
    // a plan's transients are made again once when a larger plan remade a heap they were placed in (in this order the last
    // such remake is at frame 12).
    constexpr std::uint32_t ALTERNATING_WARM_UP_FRAMES = 24;
    make_readbacks(2);
    RenderGraph graph{*m_device, {.frames_in_flight = 2, .debug_name = "alternating graph"}};
    std::uint64_t counted = 0;
    std::uint64_t builds_after_warm_up = 0;
    for (std::uint32_t index = 0; index < ALTERNATING_WARM_UP_FRAMES + COUNTED_FRAMES; ++index)
    {
        const bool counting = index >= ALTERNATING_WARM_UP_FRAMES;
        builds_after_warm_up = index == ALTERNATING_WARM_UP_FRAMES ? graph.statistics().slot_builds : builds_after_warm_up;
        g_allocations.store(0);
        g_counting.store(counting);
        const std::uint64_t frame = m_timeline->begin_frame();
        graph.begin_frame(frame);
        declare_variant(graph, *m_readbacks[frame % 2], (index * 7U / 3U) % 3U);
        graph.execute({.frame_signal = m_timeline->frame_signal()});
        g_counting.store(false);
        if (counting && g_allocations.load() != 0 && counted == 0)
        {
            ADD_FAILURE() << "frame " << frame << " (counted frame " << index - ALTERNATING_WARM_UP_FRAMES << ") allocated " << g_allocations.load()
                          << " times";
        }
        counted += counting ? g_allocations.load() : 0;
    }
    graph.wait_idle();
    EXPECT_EQ(counted, 0U);
    EXPECT_EQ(graph.statistics().slot_builds, builds_after_warm_up);
    EXPECT_EQ(graph.statistics().compilations, 3U);
    EXPECT_GT(graph.statistics().plan_switches, COUNTED_FRAMES / 2);
}

TEST_P(RenderGraphAllocationTest, SteadyFramesAllocateNothing)
{
    ThreadJobScheduler scheduler{4};
    EXPECT_EQ(count_allocations(RenderGraphOptions{}, nullptr), 0U) << "recorded on the calling thread";
    EXPECT_EQ(count_allocations(RenderGraphOptions{}, &scheduler), 0U) << "recorded by jobs";
    EXPECT_EQ(count_allocations(RenderGraphOptions{.split_barriers = true, .async_compute = AsyncQueuePolicy::ALWAYS, .async_transfer = AsyncQueuePolicy::ALWAYS},
                                &scheduler),
              0U)
        << "split barriers, asynchronous queues, recorded by jobs";
}

INSTANTIATE_TEST_SUITE_P(Gpu, RenderGraphAllocationTest, testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

} // namespace
