// Steady frames of the renderer allocate nothing: this executable counts every operator new while a scene with a moving instance
// and a moving camera is declared and rendered (two views, one with occlusion culling, counters read back each frame), after
// warm-up frames that upload the geometry, make the plans and the frames in flight's resources. (Allocations of the driver and
// the validation layers go through their own modules' allocators: not counted.)
#include <gtest/gtest.h>

#include "renderer_test_support.hpp"

namespace
{

std::atomic<bool> g_counting{false};
std::atomic<std::uint64_t> g_allocations{0};

/// Counts an allocation (never inlined: a debugger's breakpoint here shows where steady frames allocate).
[[gnu::noinline]] void
counted_allocation() noexcept
{
    g_allocations.fetch_add(1, std::memory_order_relaxed);
}

} // namespace

// Global allocation functions of this executable: counted while g_counting is set.
auto
operator new(std::size_t size) -> void*
{
    if (g_counting.load(std::memory_order_relaxed))
    {
        counted_allocation();
    }
    if (void* memory = std::malloc(size == 0 ? 1 : size); memory != nullptr)
    {
        return memory;
    }
    throw std::bad_alloc{};
}

auto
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

using namespace gfx::tests::renderer_gpu;

constexpr std::uint32_t WARM_UP_FRAMES = 8;
constexpr std::uint32_t COUNTED_FRAMES = 60;

class RendererAllocationTest : public RendererGpuTest
{
protected:
    [[nodiscard]] auto required_features() const -> std::vector<DeviceFeature> override
    {
        return {DeviceFeature::DRAW_INDIRECT_COUNT, DeviceFeature::MULTI_DRAW_INDIRECT, DeviceFeature::DRAW_INDIRECT_FIRST_INSTANCE,
                DeviceFeature::GEOMETRY_SHADER};
    }
};

TEST_P(RendererAllocationTest, SteadyFramesAllocateNothing)
{
    constexpr Extent EXTENT{.width = 160, .height = 90, .depth = 1};
    Renderer renderer{*m_device, renderer_description()};
    TestScene scene{};
    scene.build(renderer.scene());
    const auto view_at = [](std::uint32_t frame, CullingMode culling)
    {
        const auto f = static_cast<float>(frame);
        return ViewDescription{.camera = test_camera({.x = 2.0F * std::sin(0.1F * f), .y = 2.0F, .z = 6.0F}, {.y = 1.2F, .z = -5.0F}, 160.0F / 90.0F),
                               .extent = EXTENT,
                               .culling = culling};
    };
    const ViewHandle culled = renderer.add_view(view_at(0, CullingMode::FRUSTUM_AND_OCCLUSION));
    const ViewHandle frustum = renderer.add_view(view_at(0, CullingMode::FRUSTUM));
    ViewReader culled_reader{*m_device, EXTENT, 256};
    ViewReader frustum_reader{*m_device, EXTENT, 256};
    const std::array reads{std::pair{culled, &culled_reader}, std::pair{frustum, &frustum_reader}};
    FrameRunner runner{*m_device, EXTENT};
    std::uint64_t counted = 0;
    std::uint64_t first_frame = 0;
    std::uint32_t counters_read = 0;
    for (std::uint32_t index = 0; index < WARM_UP_FRAMES + COUNTED_FRAMES; ++index)
    {
        const bool counting = index >= WARM_UP_FRAMES;
        g_allocations.store(0);
        g_counting.store(counting || index == 0);
        renderer.update_view(culled, view_at(index, CullingMode::FRUSTUM_AND_OCCLUSION));
        renderer.update_view(frustum, view_at(index, CullingMode::FRUSTUM));
        renderer.scene().set_transform(scene.mover, TestScene::mover_transform(index));
        const std::uint64_t frame = runner.run(renderer, reads, false);
        // The counters of the frame before last (finished: its frame in flight's slot was waited for).
        counters_read += frame > 2 && renderer.counters(culled, frame - 2).has_value() ? 1U : 0U;
        g_counting.store(false);
        if (counting && g_allocations.load() != 0 && counted == 0)
        {
            ADD_FAILURE() << "frame " << frame << " (counted frame " << index - WARM_UP_FRAMES << ") allocated " << g_allocations.load() << " times";
        }
        counted += counting ? g_allocations.load() : 0;
        first_frame = index == 0 ? g_allocations.load() : first_frame;
    }
    runner.graph().wait_idle();
    EXPECT_GT(first_frame, 0U) << "the first frame makes the plan and the frame in flight's resources: the counter counts";
    EXPECT_EQ(counted, 0U);
    EXPECT_GT(counters_read, COUNTED_FRAMES / 2);
}

INSTANTIATE_TEST_SUITE_P(Gpu, RendererAllocationTest, testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

} // namespace
