// Residency (AM2): CPU budgets evicting cached assets before admitting new ones, loads waiting over budget unless CRITICAL,
// type budgets, IO bytes per frame, PREFETCH-only assets evicted first, pins, the manager as a residency provider, and the
// governor's pressure levels and provider order.
#include <gtest/gtest.h>

import std;
import gfx.assets;
import gfx.tests.assets_support;

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::add_mesh;
using gfx::tests::guid;
using gfx::tests::pump_until;
using gfx::tests::TestMesh;
using gfx::tests::TestNumber;

TEST(AssetResidencyTest, CpuBudgetsEvictCachedAssetsBeforeAdmittingNewOnes)
{
    // Room for ten numbers (8 bytes each): ten loaded and released, ten others requested — the first ten make room.
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 20);
    AssetManager manager{AssetManagerDescription{.configuration = {.budgets = {.cpu_bytes = 80}}, .source = &source}};
    manager.register_type<TestNumber>();
    std::vector<AssetReference<TestNumber>> references;
    for (std::uint64_t number = 0; number < 10; ++number)
    {
        references.push_back(manager.request<TestNumber>(guid(number)));
    }
    std::uint64_t frame = 0;
    pump_until(manager, frame, [&] { return manager.statistics().ready == 10; }, 100);
    EXPECT_EQ(manager.usage(MemoryTier::CPU), 80U);
    references.clear();
    for (std::uint64_t number = 10; number < 20; ++number)
    {
        references.push_back(manager.request<TestNumber>(guid(number)));
    }
    pump_until(manager, frame,
               [&]
               {
                   EXPECT_LE(manager.usage(MemoryTier::CPU), 80U);
                   return manager.statistics().ready == 20;
               },
               100);
    for (std::uint64_t number = 10; number < 20; ++number)
    {
        EXPECT_EQ(manager.get(references[number - 10]).value, 1000 + number);
    }
    EXPECT_EQ(manager.statistics().budget_evictions, 10U);
    EXPECT_EQ(manager.statistics().evicted, 10U);
}

TEST(AssetResidencyTest, LoadsOverBudgetWaitUnlessCritical)
{
    // Ten numbers held fill the budget: a NORMAL request waits (deferred, not failed); a CRITICAL one goes over.
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 12);
    AssetManager manager{AssetManagerDescription{.configuration = {.budgets = {.cpu_bytes = 80}}, .source = &source}};
    manager.register_type<TestNumber>();
    std::vector<AssetReference<TestNumber>> held;
    for (std::uint64_t number = 0; number < 10; ++number)
    {
        held.push_back(manager.request<TestNumber>(guid(number)));
    }
    std::uint64_t frame = 0;
    pump_until(manager, frame, [&] { return manager.statistics().ready == 10; }, 100);
    AssetReference<TestNumber> waiting = manager.request<TestNumber>(guid(10));
    AssetReference<TestNumber> critical = manager.request<TestNumber>(guid(11), {.priority = RequestPriority::CRITICAL});
    for (std::uint32_t pumps = 0; pumps < 5; ++pumps)
    {
        manager.pump(++frame);
    }
    EXPECT_EQ(manager.state(waiting), AssetState::QUEUED);
    EXPECT_EQ(manager.state(critical), AssetState::READY);
    EXPECT_GT(manager.statistics().budget_deferrals, 0U);
    EXPECT_EQ(manager.statistics().overcommits, 1U);

    // Room again (two held released, cached, evicted to make room — the CRITICAL load still counts): the waiting load
    // starts.
    held[0].reset();
    held[1].reset();
    pump_until(manager, frame, [&] { return manager.state(waiting) == AssetState::READY; }, 100);
    EXPECT_EQ(manager.get(waiting).value, 1010U);
}

TEST(AssetResidencyTest, TypeBudgetsEvictOnlyTheirOwnType)
{
    // Meshes may hold two meshes' memory; numbers have no budget of their own.
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 4);
    for (std::uint64_t number = 0; number < 4; ++number)
    {
        add_mesh(source, 100 + number, 16);
    }
    AssetManager manager{AssetManagerDescription{.source = &source}};
    manager.register_type<TestNumber>();
    manager.register_type<TestMesh>({.cpu_budget = 2 * sizeof(TestMesh)});
    std::vector<UntypedAssetReference> references;
    for (std::uint64_t number = 0; number < 4; ++number)
    {
        references.push_back(manager.request<TestNumber>(guid(number)).untyped());
    }
    for (std::uint64_t number = 0; number < 2; ++number)
    {
        references.push_back(manager.request<TestMesh>(guid(100 + number)).untyped());
    }
    std::uint64_t frame = 0;
    pump_until(manager, frame, [&] { return manager.statistics().ready == 6; }, 100);
    references.clear();
    manager.pump(++frame);
    AssetReference<TestMesh> third = manager.request<TestMesh>(guid(102));
    pump_until(manager, frame, [&] { return manager.state(third) == AssetState::READY; }, 100);
    EXPECT_EQ(manager.statistics().budget_evictions, 1U) << "one mesh made room; the numbers stayed";
    EXPECT_EQ(manager.statistics().unreferenced, 5U);
}

TEST(AssetResidencyTest, IoBytesPerFrameSpreadLoadsOverFrames)
{
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 20);
    AssetManager manager{AssetManagerDescription{.configuration = {.budgets = {.io_bytes_per_frame = 16}}, .source = &source}};
    manager.register_type<TestNumber>();
    std::vector<AssetReference<TestNumber>> references;
    for (std::uint64_t number = 0; number < 20; ++number)
    {
        references.push_back(manager.request<TestNumber>(guid(number)));
    }
    std::uint64_t frame = 0;
    std::uint64_t started = 0;
    while (manager.statistics().ready < 20 && frame < 100)
    {
        manager.pump(++frame);
        EXPECT_LE(manager.statistics().started - started, 2U);
        started = manager.statistics().started;
    }
    EXPECT_EQ(frame, 10U);
}

TEST(AssetResidencyTest, PrefetchOnlyAssetsAreEvictedFirst)
{
    // Five PREFETCH and five NORMAL numbers cached: shrinking by five numbers' bytes evicts the PREFETCH ones, even though
    // the NORMAL ones were released before them.
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 10);
    AssetManager manager{AssetManagerDescription{.source = &source}};
    manager.register_type<TestNumber>();
    std::vector<AssetReference<TestNumber>> normal;
    std::vector<AssetReference<TestNumber>> prefetched;
    for (std::uint64_t number = 0; number < 5; ++number)
    {
        normal.push_back(manager.request<TestNumber>(guid(number)));
        prefetched.push_back(manager.request<TestNumber>(guid(5 + number), {.priority = RequestPriority::PREFETCH}));
    }
    std::uint64_t frame = 0;
    pump_until(manager, frame, [&] { return manager.statistics().ready == 10; }, 100);
    const std::vector<AssetHandle<TestNumber>> prefetched_handles = [&]
    {
        std::vector<AssetHandle<TestNumber>> handles;
        for (const AssetReference<TestNumber>& reference : prefetched)
        {
            handles.push_back(reference.handle());
        }
        return handles;
    }();
    normal.clear();
    manager.pump(++frame);
    prefetched.clear();
    manager.pump(++frame);
    EXPECT_EQ(manager.shrink(MemoryTier::CPU, 40, ResidencyPressure::HIGH), 40U);
    for (const AssetHandle<TestNumber> handle : prefetched_handles)
    {
        EXPECT_EQ(manager.state(handle), AssetState::EVICTING);
    }
    EXPECT_EQ(manager.statistics().unreferenced, 5U);
}

TEST(AssetResidencyTest, PinnedAssetsSurviveEviction)
{
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 2);
    AssetManager manager{AssetManagerDescription{.source = &source}};
    manager.register_type<TestNumber>();
    AssetReference<TestNumber> pinned = manager.request<TestNumber>(guid(0));
    AssetReference<TestNumber> other = manager.request<TestNumber>(guid(1));
    std::uint64_t frame = 0;
    pump_until(manager, frame, [&] { return manager.statistics().ready == 2; }, 100);
    const AssetHandle<TestNumber> handle = pinned.handle();
    ASSERT_TRUE(manager.pin(pinned));
    ASSERT_TRUE(manager.pin(pinned));
    EXPECT_EQ(manager.statistics().pinned, 1U);
    EXPECT_TRUE(manager.information(pinned.untyped().handle())->pinned);
    pinned.reset();
    other.reset();
    manager.pump(++frame);
    EXPECT_EQ(manager.evict_unreferenced(10), 1U);
    EXPECT_EQ(manager.state(handle), AssetState::READY);
    ASSERT_TRUE(manager.unpin(handle));
    manager.pump(++frame);
    EXPECT_EQ(manager.evict_unreferenced(10), 0U) << "pinned twice: still pinned";
    ASSERT_TRUE(manager.unpin(handle));
    EXPECT_FALSE(manager.unpin(handle));
    manager.pump(++frame);
    EXPECT_EQ(manager.evict_unreferenced(10), 1U);
    EXPECT_EQ(manager.statistics().pinned, 0U);
}

/// A provider holding @p used bytes of each tier, giving back what it is asked within what it holds, recording the order.
class FakeProvider final : public ResidencyProvider
{
public:
    FakeProvider(std::string name,
                 std::uint64_t used,
                 std::vector<std::string>& calls)
        : m_name{std::move(name)}
        , m_used{used}
        , m_calls{&calls}
    {
    }

    [[nodiscard]] auto residency_name() const noexcept -> std::string_view override
    {
        return m_name;
    }

    [[nodiscard]] auto usage([[maybe_unused]] MemoryTier tier) const noexcept -> std::uint64_t override
    {
        return m_used;
    }

    auto shrink([[maybe_unused]] MemoryTier tier,
                std::uint64_t bytes,
                ResidencyPressure pressure) noexcept -> std::uint64_t override
    {
        m_calls->push_back(std::format("{} {} {}", m_name, bytes, to_string(pressure)));
        const std::uint64_t freed = std::min(bytes, m_used / 2);
        m_used -= freed;
        return freed;
    }

private:
    std::string m_name;
    std::uint64_t m_used = 0;
    std::vector<std::string>* m_calls = nullptr;
};

TEST(AssetResidencyTest, TheGovernorShrinksProvidersInOrderAboveTheHighWaterMark)
{
    std::vector<std::string> calls;
    FakeProvider textures{"textures", 600, calls};
    FakeProvider geometry{"geometry", 400, calls};
    ResidencyGovernor governor{{.cpu_budget = 1000, .gpu_budget = 0, .high_water = 0.8}};
    governor.add(textures);
    governor.add(geometry);

    // 1 000 of 1 000: CRITICAL, 200 above the high-water mark: textures give up to half of theirs (200).
    ResidencyReport report = governor.update();
    EXPECT_EQ(report.tier(MemoryTier::CPU).pressure, ResidencyPressure::CRITICAL);
    EXPECT_EQ(report.tier(MemoryTier::CPU).freed, 200U);
    EXPECT_EQ(report.tier(MemoryTier::GPU).pressure, ResidencyPressure::NORMAL) << "no GPU budget: not governed";
    ASSERT_EQ(calls.size(), 1U);
    EXPECT_EQ(calls[0], "textures 200 CRITICAL");

    // 800 of 1 000: at the high-water mark, NORMAL. A budget of 850 puts the mark at 680: HIGH, 120 to give back, which
    // the textures give from their 400.
    calls.clear();
    EXPECT_EQ(governor.update().tier(MemoryTier::CPU).pressure, ResidencyPressure::NORMAL);
    EXPECT_TRUE(calls.empty());
    governor.set_budget(MemoryTier::CPU, 850);
    report = governor.update();
    EXPECT_EQ(report.tier(MemoryTier::CPU).pressure, ResidencyPressure::HIGH);
    EXPECT_EQ(report.tier(MemoryTier::CPU).freed, 120U);
    ASSERT_EQ(calls.size(), 1U);
    EXPECT_EQ(calls[0], "textures 120 HIGH");

    // A provider that cannot give enough: the next one gives the rest.
    calls.clear();
    governor.set_budget(MemoryTier::CPU, 500);
    report = governor.update();
    EXPECT_EQ(report.tier(MemoryTier::CPU).pressure, ResidencyPressure::CRITICAL);
    ASSERT_EQ(calls.size(), 2U);
    EXPECT_EQ(calls[0], "textures 280 CRITICAL");
    EXPECT_EQ(calls[1], "geometry 140 CRITICAL");
    governor.remove(geometry);
    EXPECT_EQ(governor.providers().size(), 1U);
    EXPECT_THROW(static_cast<void>(ResidencyGovernor{{.high_water = 1.5}}), AssetManagerError);
}

TEST(AssetResidencyTest, TheManagerIsAProviderOfItsCachedAssets)
{
    // Twenty numbers cached (160 bytes) under a governor allowing 100: it evicts down to the high-water mark (90).
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 20);
    AssetManager manager{AssetManagerDescription{.source = &source}};
    manager.register_type<TestNumber>();
    {
        std::vector<AssetReference<TestNumber>> references;
        for (std::uint64_t number = 0; number < 20; ++number)
        {
            references.push_back(manager.request<TestNumber>(guid(number)));
        }
        std::uint64_t frame = 0;
        pump_until(manager, frame, [&] { return manager.statistics().ready == 20; }, 100);
    }
    manager.pump(1000);
    ResidencyGovernor governor{{.cpu_budget = 100}};
    governor.add(manager);
    const ResidencyReport report = governor.update();
    EXPECT_EQ(report.tier(MemoryTier::CPU).pressure, ResidencyPressure::CRITICAL);
    EXPECT_EQ(report.tier(MemoryTier::CPU).freed, 72U);
    EXPECT_EQ(manager.usage(MemoryTier::CPU), 88U);
    EXPECT_EQ(manager.residency_name(), "assets");
}

} // namespace
