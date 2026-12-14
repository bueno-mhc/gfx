// Hot reload in the asset manager (AM5.4): a new version loaded beside the old one and swapped in behind the same handle once
// READY; failed reloads keep the old version; failed assets become READY; GPU parts and dependencies follow the version;
// reloads asked for while loading or reloading run after; readers on other threads see one version or another.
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
using gfx::tests::mesh_matches;
using gfx::tests::number_bytes;
using gfx::tests::pump_until;
using gfx::tests::pump_until_time;
using gfx::tests::TestBlob;
using gfx::tests::TestMesh;
using gfx::tests::TestNumber;

/// Pumps until @p count reloads of @p handle ended (their events appended to @p events), for at most 10 seconds (loads
/// through an asynchronous source take their latency each).
auto
pump_until_reloaded(AssetManager& manager,
                    std::uint64_t& frame,
                    UntypedAssetHandle handle,
                    std::vector<AssetReload>& events,
                    std::size_t count = 1) -> bool
{
    const std::size_t wanted = events.size() + count;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (events.size() < wanted && std::chrono::steady_clock::now() < deadline)
    {
        manager.pump(++frame);
        for (const AssetReload& reload : manager.reloads())
        {
            if (reload.handle == handle)
            {
                events.push_back(reload);
            }
        }
        if (events.size() < wanted)
        {
            std::this_thread::yield();
        }
    }
    return events.size() >= wanted;
}

/// Pumps reclamation_frames + 1 frames: what was retired is reclaimed.
void
pump_past_reclamation(AssetManager& manager,
                      std::uint64_t& frame)
{
    for (std::uint32_t pumped = 0; pumped <= manager.configuration().reclamation_frames; ++pumped)
    {
        manager.pump(++frame);
    }
}

auto
blob_bytes(std::initializer_list<std::uint8_t> values) -> std::vector<std::byte>
{
    std::vector<std::byte> bytes;
    for (const std::uint8_t value : values)
    {
        bytes.push_back(static_cast<std::byte>(value));
    }
    return bytes;
}

TEST(AssetReloadTest, ANewVersionReplacesTheOldOneBehindTheSameHandle)
{
    MemoryAssetSource source;
    source.add<TestNumber>({.guid = guid(1)}, number_bytes(1000));
    AssetManager manager{AssetManagerDescription{.source = &source}};
    manager.register_type<TestNumber>();
    AssetReference<TestNumber> number = manager.request<TestNumber>(guid(1));
    std::uint64_t frame = 0;
    pump_until(manager, frame, [&] { return manager.state(number) == AssetState::READY; });
    ASSERT_EQ(manager.get(number).value, 1000U);
    const TestNumber* old_version = &manager.get(number);

    // The source holds other bytes now; reloaded, the same handle gives them, the old version readable until reclaimed.
    source.add<TestNumber>({.guid = guid(1)}, number_bytes(2000));
    EXPECT_FALSE(manager.information(number.untyped().handle())->reloading);
    ASSERT_TRUE(manager.reload(number));
    EXPECT_TRUE(manager.information(number.untyped().handle())->reloading);
    EXPECT_EQ(manager.statistics().reloading, 1U);
    std::vector<AssetReload> events;
    ASSERT_TRUE(pump_until_reloaded(manager, frame, number.untyped().handle(), events));
    EXPECT_EQ(events[0].error.code, AssetErrorCode::NONE);
    EXPECT_EQ(events[0].version, 1U);
    EXPECT_EQ(events[0].guid, guid(1));
    EXPECT_EQ(events[0].type, asset_type_id<TestNumber>());
    EXPECT_EQ(manager.state(number), AssetState::READY);
    EXPECT_EQ(manager.get(number).value, 2000U);
    EXPECT_EQ(old_version->value, 1000U) << "the old version stays readable in the frame it was replaced";
    const std::optional<AssetInformation> information = manager.information(number.untyped().handle());
    ASSERT_TRUE(information);
    EXPECT_EQ(information->version, 1U);
    EXPECT_FALSE(information->reloading);
    EXPECT_EQ(information->references, 1U);

    // A request finds the same asset; a reload by key gives version 2; the second slot goes back.
    AssetReference<TestNumber> again = manager.request<TestNumber>(guid(1));
    EXPECT_EQ(again.handle(), number.handle());
    source.add<TestNumber>({.guid = guid(1)}, number_bytes(3000));
    ASSERT_TRUE(manager.reload(guid(1)));
    ASSERT_TRUE(pump_until_reloaded(manager, frame, number.untyped().handle(), events));
    EXPECT_EQ(events[1].version, 2U);
    EXPECT_EQ(manager.get(again).value, 3000U);
    pump_past_reclamation(manager, frame);
    const AssetManagerStatistics statistics = manager.statistics();
    EXPECT_EQ(statistics.live_assets, 1U);
    EXPECT_EQ(statistics.reloads_started, 2U);
    EXPECT_EQ(statistics.reloads, 2U);
    EXPECT_EQ(statistics.reload_failures, 0U);
    EXPECT_EQ(statistics.reloading, 0U);
    EXPECT_EQ(statistics.ready, 1U) << "reloads are not loads";
    EXPECT_TRUE(manager.reloads().empty()) << "the list holds the last pump's reloads only";

    // Nothing to reload: a GUID the manager does not hold, an unknown one, a null handle.
    source.add<TestNumber>({.guid = guid(2)}, number_bytes(7));
    EXPECT_FALSE(manager.reload(guid(2)));
    EXPECT_FALSE(manager.reload(guid(99)));
    EXPECT_FALSE(manager.reload(UntypedAssetHandle{}));
}

TEST(AssetReloadTest, AFailedReloadKeepsTheOldVersionAndAFailedAssetCanReload)
{
    MemoryAssetSource source;
    source.add<TestBlob>({.guid = guid(1)}, blob_bytes({1, 2, 3}));
    source.add<TestBlob>({.guid = guid(2)}, blob_bytes({0xFF}));
    AssetManager manager{AssetManagerDescription{.source = &source}};
    manager.register_type<TestBlob>();
    AssetReference<TestBlob> good = manager.request<TestBlob>(guid(1));
    AssetReference<TestBlob> broken = manager.request<TestBlob>(guid(2));
    std::uint64_t frame = 0;
    pump_until(manager, frame, [&] { return manager.state(good) == AssetState::READY && manager.state(broken) == AssetState::LOAD_FAILED; });
    ASSERT_EQ(manager.get(good).size, 3U);

    // New bytes refused, then the source entry gone: the asset keeps its version, READY.
    std::vector<AssetReload> events;
    source.add<TestBlob>({.guid = guid(1)}, blob_bytes({0xFF, 0}));
    ASSERT_TRUE(manager.reload(good));
    ASSERT_TRUE(pump_until_reloaded(manager, frame, good.untyped().handle(), events));
    EXPECT_EQ(events.back().error.code, AssetErrorCode::DECODE_FAILED);
    EXPECT_EQ(events.back().version, 0U);
    EXPECT_EQ(manager.state(good), AssetState::READY);
    EXPECT_EQ(manager.get(good).size, 3U);
    EXPECT_EQ(manager.error(good).code, AssetErrorCode::NONE);
    ASSERT_TRUE(source.remove({.guid = guid(1)}));
    ASSERT_TRUE(manager.reload(good));
    ASSERT_TRUE(pump_until_reloaded(manager, frame, good.untyped().handle(), events));
    EXPECT_EQ(events.back().error.code, AssetErrorCode::NOT_FOUND);
    EXPECT_EQ(manager.get(good).size, 3U);

    // The broken asset fixed: READY after its reload, its error gone.
    source.add<TestBlob>({.guid = guid(2)}, blob_bytes({4, 5}));
    ASSERT_TRUE(manager.reload(broken));
    ASSERT_TRUE(pump_until_reloaded(manager, frame, broken.untyped().handle(), events));
    EXPECT_EQ(events.back().error.code, AssetErrorCode::NONE);
    EXPECT_EQ(events.back().version, 1U);
    EXPECT_EQ(manager.state(broken), AssetState::READY);
    EXPECT_EQ(manager.get(broken).size, 2U);
    EXPECT_EQ(manager.error(broken).code, AssetErrorCode::NONE);
    pump_past_reclamation(manager, frame);
    const AssetManagerStatistics statistics = manager.statistics();
    EXPECT_EQ(statistics.reload_failures, 2U);
    EXPECT_EQ(statistics.reloads, 1U);
    EXPECT_EQ(statistics.failed, 1U) << "failed reloads are not failed loads";
    EXPECT_EQ(statistics.live_assets, 2U);
}

TEST(AssetReloadTest, ReloadsAskedForWhileLoadingOrReloadingRunAfter)
{
    MemoryAssetSource source;
    source.set_asynchronous(true, std::chrono::microseconds{500});
    source.add<TestNumber>({.guid = guid(1)}, number_bytes(10));
    ThreadJobScheduler scheduler{2};
    AssetManager manager{AssetManagerDescription{.source = &source, .jobs = &scheduler}};
    manager.register_type<TestNumber>();
    std::uint64_t frame = 0;

    // Asked while QUEUED: the asset loads, then reloads.
    AssetReference<TestNumber> number = manager.request<TestNumber>(guid(1));
    ASSERT_TRUE(manager.reload(number));
    std::vector<AssetReload> events;
    ASSERT_TRUE(pump_until_reloaded(manager, frame, number.untyped().handle(), events));
    EXPECT_EQ(events[0].version, 1U);
    EXPECT_EQ(manager.get(number).value, 10U);

    // Asked twice at once: the second runs once the first ended.
    source.add<TestNumber>({.guid = guid(1)}, number_bytes(20));
    ASSERT_TRUE(manager.reload(number));
    ASSERT_TRUE(manager.reload(number));
    ASSERT_TRUE(pump_until_reloaded(manager, frame, number.untyped().handle(), events, 2));
    EXPECT_EQ(events[1].version, 2U);
    EXPECT_EQ(events[2].version, 3U);
    EXPECT_EQ(manager.get(number).value, 20U);
    EXPECT_EQ(manager.statistics().reloads_started, 3U);

    // A reference dropped while its reload runs: the asset stays cached, then can be evicted.
    source.add<TestNumber>({.guid = guid(1)}, number_bytes(30));
    ASSERT_TRUE(manager.reload(number));
    const UntypedAssetHandle handle = number.untyped().handle();
    number.reset();
    ASSERT_TRUE(pump_until_reloaded(manager, frame, handle, events));
    EXPECT_EQ(events.back().version, 4U);
    manager.pump(++frame);
    EXPECT_EQ(manager.statistics().unreferenced, 1U);
    EXPECT_EQ(manager.evict_unreferenced(10), 1U);
    pump_past_reclamation(manager, frame);
    EXPECT_EQ(manager.statistics().live_assets, 0U);
}

TEST(AssetReloadTest, GpuPartsAreReplacedOnceTheNewCopiesAreDone)
{
    // Copies complete three frames after their submission: the old version (and buffer) is served until the new one's
    // copies are done; the old buffer is destroyed after, once the GPU is done with it.
    MemoryAssetSource source;
    add_mesh(source, 1, 3000);
    SimulatedGpuSink sink{{.fence_latency_frames = 3, .keep_buffer_contents = true}};
    AssetManager manager{AssetManagerDescription{.source = &source, .gpu = &sink}};
    manager.register_type<TestMesh>();
    AssetReference<TestMesh> mesh = manager.request<TestMesh>(guid(1));
    std::uint64_t frame = 0;
    pump_until(manager, frame, [&] { return manager.state(mesh) == AssetState::READY; });
    const GpuBufferHandle old_buffer = manager.get(mesh).buffer;
    ASSERT_TRUE(sink.exists(old_buffer));

    std::vector<std::byte> bytes(2000);
    for (std::uint32_t index = 0; index < bytes.size(); ++index)
    {
        bytes[index] = static_cast<std::byte>((7 + index) % 233U);
    }
    source.add<TestMesh>({.guid = guid(1)}, bytes);
    ASSERT_TRUE(manager.reload(mesh));
    manager.pump(++frame);
    manager.pump(++frame);
    EXPECT_EQ(manager.state(mesh), AssetState::READY);
    EXPECT_EQ(manager.get(mesh).buffer, old_buffer);
    EXPECT_TRUE(mesh_matches(manager.get(mesh), 1, 3000));
    EXPECT_EQ(manager.statistics().gpu_bytes, 5000U) << "both versions are on the GPU while the new one's copies run";

    std::vector<AssetReload> events;
    ASSERT_TRUE(pump_until_reloaded(manager, frame, mesh.untyped().handle(), events));
    const TestMesh& view = manager.get(mesh);
    EXPECT_TRUE(mesh_matches(view, 7, 2000));
    EXPECT_NE(view.buffer, old_buffer);
    EXPECT_TRUE(std::ranges::equal(sink.contents(view.buffer), std::span{view.bytes}.first(2000)));
    EXPECT_EQ(manager.statistics().gpu_bytes, 2000U);
    pump_until(manager, frame, [&] { return !sink.exists(old_buffer); }, 20);
    EXPECT_FALSE(sink.exists(old_buffer));
    EXPECT_TRUE(sink.exists(view.buffer));
    EXPECT_EQ(sink.statistics().live_buffers, 1U);
    EXPECT_EQ(sink.statistics().misuses, 0U);
}

TEST(AssetReloadTest, DependenciesFollowTheVersion)
{
    MemoryAssetSource source;
    source.add<TestNumber>({.guid = guid(10)}, number_bytes(10));
    source.add<TestNumber>({.guid = guid(11)}, number_bytes(11));
    const std::array first{AssetDependency{.guid = guid(10)}};
    add_mesh(source, 1, 100, first);
    AssetManager manager{AssetManagerDescription{.source = &source}};
    manager.register_type<TestNumber>();
    manager.register_type<TestMesh>();
    AssetReference<TestMesh> mesh = manager.request<TestMesh>(guid(1));
    std::uint64_t frame = 0;
    pump_until(manager, frame, [&] { return manager.state(mesh) == AssetState::READY; });
    const UntypedAssetHandle old_dependency = manager.get(mesh).dependencies[0];
    ASSERT_EQ(manager.get(manager.handle_as<TestNumber>(old_dependency)).value, 10U);
    EXPECT_EQ(manager.information(old_dependency)->references, 1U);

    // The new version needs number 11: held from its load on; number 10 let go with the old version.
    const std::array second{AssetDependency{.guid = guid(11)}};
    add_mesh(source, 1, 100, second);
    ASSERT_TRUE(manager.reload(mesh));
    std::vector<AssetReload> events;
    ASSERT_TRUE(pump_until_reloaded(manager, frame, mesh.untyped().handle(), events));
    const UntypedAssetHandle new_dependency = manager.get(mesh).dependencies[0];
    EXPECT_NE(new_dependency, old_dependency);
    EXPECT_EQ(manager.get(manager.handle_as<TestNumber>(new_dependency)).value, 11U);
    EXPECT_EQ(manager.information(mesh.untyped().handle())->dependencies, 1U);
    pump_past_reclamation(manager, frame);
    EXPECT_EQ(manager.information(old_dependency)->references, 0U);
    EXPECT_EQ(manager.information(new_dependency)->references, 1U);
}

TEST(AssetReloadTest, ReadersOnOtherThreadsSeeOneVersionOrAnother)
{
    MemoryAssetSource source;
    source.add<TestNumber>({.guid = guid(1)}, number_bytes(100));
    ThreadJobScheduler scheduler{2};
    AssetManager manager{AssetManagerDescription{.source = &source, .jobs = &scheduler}};
    manager.register_type<TestNumber>();
    AssetReference<TestNumber> number = manager.request<TestNumber>(guid(1));
    std::uint64_t frame = 0;
    // Waited for by time: its decoding job runs on the scheduler's threads, which a loaded machine may not run within a count
    // of pumps (the readers then read the placeholder of an asset still DECODING: the failures seen under the full suite).
    pump_until_time(manager, frame, [&] { return manager.state(number) == AssetState::READY; });
    ASSERT_EQ(manager.state(number), AssetState::READY);

    // Three threads read without pause while 50 versions replace each other (the reloads start once every reader has read:
    // on a loaded machine the 50 reloads could otherwise end before a reader ran). A wrong value is kept with the asset's
    // state at that moment and the reader's count of reads, for the failure's message.
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> wrong{0};
    std::atomic<std::uint64_t> reads{0};
    std::atomic<int> started{0};
    std::array<std::atomic<std::uint64_t>, 3> first_wrong{};
    const AssetHandle<TestNumber> handle = number.handle();
    std::vector<std::jthread> readers;
    for (int reader = 0; reader < 3; ++reader)
    {
        readers.emplace_back([&]
                             {
                                 bool counted = false;
                                 std::uint64_t own_reads = 0;
                                 while (!stop.load(std::memory_order_relaxed))
                                 {
                                     const std::uint64_t value = manager.get(handle).value;
                                     if (value < 100 || value > 150)
                                     {
                                         const AssetState state = manager.state(handle);
                                         if (wrong.fetch_add(1, std::memory_order_relaxed) == 0)
                                         {
                                             first_wrong[0].store(value);
                                             first_wrong[1].store(static_cast<std::uint64_t>(state));
                                             first_wrong[2].store(own_reads);
                                         }
                                     }
                                     reads.fetch_add(1, std::memory_order_relaxed);
                                     ++own_reads;
                                     if (!counted)
                                     {
                                         counted = true;
                                         started.fetch_add(1);
                                     }
                                 }
                             });
    }
    // A failed assertion below returns: the readers stopped before they are joined (destroyed after this guard).
    const std::unique_ptr<std::atomic<bool>, void (*)(std::atomic<bool>*)> stop_readers{&stop, [](std::atomic<bool>* flag) { flag->store(true); }};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{30};
    while (started.load() < 3 && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::yield();
    }
    if (started.load() < 3)
    {
        stop.store(true);
        readers.clear();
        FAIL() << "the readers did not start within 30 s";
    }
    std::vector<AssetReload> events;
    for (std::uint64_t version = 1; version <= 50; ++version)
    {
        source.add<TestNumber>({.guid = guid(1)}, number_bytes(100 + version));
        ASSERT_TRUE(manager.reload(number));
        ASSERT_TRUE(pump_until_reloaded(manager, frame, number.untyped().handle(), events));
        ASSERT_EQ(manager.get(number).value, 100 + version);
    }
    stop.store(true);
    readers.clear();
    EXPECT_EQ(wrong.load(), 0U) << "first wrong value " << first_wrong[0].load() << " while the asset was "
                                << to_string(static_cast<AssetState>(first_wrong[1].load())) << ", after " << first_wrong[2].load()
                                << " reads of that reader (of " << reads.load() << " in all)";
    EXPECT_GT(reads.load(), 0U);
    EXPECT_EQ(manager.statistics().reloads, 50U);
}

} // namespace
