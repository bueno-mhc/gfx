// The geometry page provider's updates allocate nothing once warm (AM7.2): this executable counts every operator new (on
// every thread: the job scheduler's workers too) while two toruses are streamed through a pool smaller than their pages —
// feedback from the CPU traversal, pages read, decoded and uploaded, evicted, slots quarantined and reused, page-table copies
// flushed — inline from a mapped pack and on jobs from an unbuffered one, once a first period grew every buffer.
#include <gtest/gtest.h>

import std;
import gfx.core.jobs;
import gfx.assets.import;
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

/// A torus around Y of @p around × @p tube quads, centered at @p center (positions and indices only).
auto
torus_triangles(std::uint32_t around,
                std::uint32_t tube,
                float major,
                float minor,
                std::array<float, 3> center,
                std::vector<std::array<float, 3>>& positions,
                std::vector<std::uint32_t>& indices) -> void
{
    constexpr float TAU = 6.283185307179586F;
    for (std::uint32_t i = 0; i < around; ++i)
    {
        const float u = static_cast<float>(i) / static_cast<float>(around) * TAU;
        for (std::uint32_t j = 0; j < tube; ++j)
        {
            const float v = static_cast<float>(j) / static_cast<float>(tube) * TAU;
            positions.push_back({center[0] + std::cos(u) * (major + minor * std::cos(v)), center[1] + minor * std::sin(v),
                                 center[2] + std::sin(u) * (major + minor * std::cos(v))});
        }
    }
    for (std::uint32_t i = 0; i < around; ++i)
    {
        for (std::uint32_t j = 0; j < tube; ++j)
        {
            const std::uint32_t a = i * tube + j;
            const std::uint32_t b = ((i + 1) % around) * tube + j;
            const std::uint32_t c = i * tube + (j + 1) % tube;
            const std::uint32_t d = ((i + 1) % around) * tube + (j + 1) % tube;
            indices.insert(indices.end(), {a, c, b, b, c, d});
        }
    }
}

TEST(GeometryAllocationTest, ProviderUpdatesAllocateNothingOnceWarm)
{
    // Two toruses, the camera orbiting at a distance swinging from near to far over a period of 240 updates: after one period,
    // the next allocates nothing.
    std::array<std::vector<std::byte>, 2> heads{};
    std::array<std::vector<std::byte>, 2> pages{};
    std::array<GeometryView, 2> views{};
    for (std::uint32_t index = 0; index < 2; ++index)
    {
        std::vector<std::array<float, 3>> positions;
        std::vector<std::uint32_t> indices;
        torus_triangles(index == 0 ? 96 : 64, index == 0 ? 48 : 32, index == 0 ? 1.0F : 0.8F, 0.3F, {index == 0 ? 0.0F : 3.0F, 0.0F, 0.0F}, positions, indices);
        const std::array sources{GeometryMeshSource{.positions = positions, .indices = indices}};
        std::expected<CookedGeometry, ImportError> cooked =
            cook_geometry(sources, GeometryCookSettings{.cluster_triangles = 64, .page_bytes = 16U * 1024U}, AssetKey{.guid = gfx::tests::guid(index, 0x6E2)});
        ASSERT_TRUE(cooked) << cooked.error().message;
        heads[index] = std::move(cooked->head);
        pages[index] = std::move(cooked->pages);
        views[index] = *GeometryView::parse(heads[index]);
    }
    for (const bool jobs : {false, true})
    {
        SCOPED_TRACE(jobs ? "on jobs" : "inline");
        gfx::tests::ScratchDirectory scratch{std::format("GeometryAllocationTest_{}", jobs)};
        {
            PackWriter writer{scratch.path() / "geometry.gfxpack"};
            for (std::uint32_t index = 0; index < 2; ++index)
            {
                writer.add(PackEntryDescription{.guid = views[index].pages().guid,
                                                .type = AssetTypeId::from_name(GEOMETRY_PAGES_TYPE_NAME),
                                                .version = GEOMETRY_FORMAT_VERSION,
                                                .compression = CompressionKind::NONE,
                                                .bytes = pages[index]});
            }
            static_cast<void>(writer.finish());
        }
        ThreadPoolIoBackend io{2};
        VirtualFilesystem filesystem{io};
        const std::u8string pack_path = (scratch.path() / "geometry.gfxpack").generic_u8string();
        ASSERT_TRUE(filesystem.mount({.path = std::string{pack_path.begin(), pack_path.end()}, .access = jobs ? MountAccess::READ : MountAccess::MAPPED}));
        SimulatedGpuSink sink;
        ThreadJobScheduler scheduler{3};
        const std::uint32_t pages_total = views[0].page_count() + views[1].page_count();
        const std::uint32_t roots = views[0].root_page_count() + views[1].root_page_count();
        GeometryPageProvider provider{{.filesystem = &filesystem,
                                       .sink = &sink,
                                       .scheduler = jobs ? &scheduler : nullptr,
                                       .slot_bytes = 16U * 1024U,
                                       .slots = roots + (pages_total - roots) / 3,
                                       .maximum_geometries = 4,
                                       .page_table_entries = 1024,
                                       .loads_in_flight = 8,
                                       .loads_per_frame = 4,
                                       .page_table_bytes_per_frame = 256}};
        std::array<std::uint32_t, 2> indices{};
        for (std::uint32_t index = 0; index < 2; ++index)
        {
            const std::expected<GeometryHandle, AssetError> handle = provider.add_geometry(views[index]);
            ASSERT_TRUE(handle) << handle.error().message;
            indices[index] = provider.information(*handle)->index;
        }
        constexpr std::uint64_t PERIOD = 240;
        std::vector<std::uint32_t> groups;
        groups.reserve(views[0].group_count() + views[1].group_count());
        std::vector<GeometryFeedback> feedback;
        feedback.reserve(pages_total);
        std::uint64_t frame = 0;
        const auto sweep = [&]
        {
            for (std::uint64_t update = 0; update < PERIOD; ++update)
            {
                const float phase = static_cast<float>(update) / static_cast<float>(PERIOD) * 6.283185307179586F;
                const float distance = 1.6F + 12.0F * (0.5F + 0.5F * std::sin(phase));
                const GeometryLodView lod{.camera = {1.5F + distance * std::cos(phase * 3.0F), 0.5F, distance * std::sin(phase * 3.0F)},
                                          .lod_scale = geometry_lod_scale(1.5F, 1080.0F, 1.0F) * provider.lod_scale_factor(),
                                          .near_distance = 0.01F};
                feedback.clear();
                for (std::uint32_t index = 0; index < 2; ++index)
                {
                    groups.clear();
                    select_geometry_groups(views[index], 0, lod, groups);
                    append_geometry_feedback(views[index], indices[index], groups, feedback);
                }
                provider.submit_feedback(feedback);
                provider.update(++frame);
                if (jobs)
                {
                    // Reads take real time: let them land (a spin — sleeps round up to the timer's 15.6 ms here).
                    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds{300};
                    while (std::chrono::steady_clock::now() < until)
                    {
                        std::this_thread::yield();
                    }
                }
            }
        };
        sweep();
        const std::uint64_t evicted = provider.statistics().total_evicted;
        const std::uint64_t uploaded = provider.statistics().total_uploaded;
        g_allocations = 0;
        g_counting = true;
        sweep();
        g_counting = false;
        EXPECT_EQ(g_allocations.load(), 0U);
        EXPECT_GT(provider.statistics().total_evicted, evicted) << "the counted period evicted pages";
        EXPECT_GT(provider.statistics().total_uploaded, uploaded) << "the counted period uploaded pages";
        EXPECT_EQ(provider.statistics().total_failures, 0U);
    }
}

} // namespace
