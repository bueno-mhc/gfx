// The asset pipeline (AM2): asynchronous fetches through the IO thread or the pump, dependencies (hard and soft, shared,
// failing, cyclic, from packs), GPU uploads through the null and simulated sinks (fences, staging budgets, parts, failures,
// release at eviction and shutdown), latency histograms, stall counting, merged pack reads handed over in place, chaos
// (IO faults, GPU failures and latency, tight budgets) and shutdown with ten thousand loads in flight.
#include <gtest/gtest.h>

import std;
import gfx.core.binary;
import gfx.assets;
import gfx.tests.assets_support;

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::add_mesh;
using gfx::tests::guid;
using gfx::tests::mesh_matches;
using gfx::tests::pump_until;
using gfx::tests::ScratchDirectory;
using gfx::tests::TestMesh;
using gfx::tests::TestNumber;

/// The current test's name, for its scratch directory.
auto
test_name() -> std::string
{
    const ::testing::TestInfo* info = ::testing::UnitTest::GetInstance()->current_test_info();
    return std::format("{}_{}", info->test_suite_name(), info->name());
}

/// Hard (or soft) dependencies on numbers @p numbers.
auto
on_numbers(std::initializer_list<std::uint64_t> numbers,
           AssetDependencyFlag flags = AssetDependencyFlag::HARD) -> std::vector<AssetDependency>
{
    std::vector<AssetDependency> dependencies;
    for (const std::uint64_t number : numbers)
    {
        dependencies.push_back(AssetDependency{.guid = guid(number), .flags = flags});
    }
    return dependencies;
}

// ================================================================================================= Histograms

TEST(LatencyHistogramTest, PercentilesAreWithinTheBucketsResolution)
{
    // 1 to 10 000 microseconds once each: every percentile within 1/32 of the exact one.
    LatencyHistogram histogram;
    for (std::int64_t value = 1; value <= 10000; ++value)
    {
        histogram.record(std::chrono::microseconds{value});
    }
    const LatencySummary summary = histogram.summary();
    EXPECT_EQ(summary.count, 10000U);
    EXPECT_EQ(summary.maximum, std::chrono::microseconds{10000});
    EXPECT_NEAR(static_cast<double>(summary.mean.count()), 5000.5e3, 1.0);
    for (const auto& [measured, exact] : {std::pair{summary.p50, 5000e3}, std::pair{summary.p90, 9000e3}, std::pair{summary.p99, 9900e3}, std::pair{summary.p999, 9990e3}})
    {
        EXPECT_NEAR(static_cast<double>(measured.count()), exact, exact / 32.0);
    }
    histogram.clear();
    EXPECT_EQ(histogram.summary().count, 0U);
    EXPECT_EQ(histogram.percentile(0.5), std::chrono::nanoseconds{0});

    // Small values are exact.
    for (std::int64_t value = 0; value < 16; ++value)
    {
        histogram.record(std::chrono::nanoseconds{value});
    }
    EXPECT_EQ(histogram.percentile(0.0), std::chrono::nanoseconds{0});
    EXPECT_EQ(histogram.percentile(1.0), std::chrono::nanoseconds{15});
}

// ================================================================================================= Asynchronous fetches

TEST(AssetPipelineTest, AsynchronousSourcesLoadThroughTheIoThread)
{
    // Fetches complete 200 µs after their submission on the IO thread; decodes on four workers.
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 2000);
    source.set_asynchronous(true, std::chrono::microseconds{200}, 64);
    ThreadJobScheduler scheduler{4};
    AssetManager manager{AssetManagerDescription{.configuration = {.fetches_in_flight = 64}, .source = &source, .jobs = &scheduler}};
    manager.register_type<TestNumber>();
    std::vector<AssetReference<TestNumber>> references;
    for (std::uint64_t number = 0; number < 2000; ++number)
    {
        references.push_back(manager.request<TestNumber>(guid(number), {.priority = number % 2 == 0 ? RequestPriority::HIGH : RequestPriority::LOW}));
    }
    std::uint64_t frame = 0;
    pump_until(manager, frame, [&] { return manager.statistics().ready == 2000; }, 1000000);
    for (std::uint64_t number = 0; number < 2000; ++number)
    {
        ASSERT_EQ(manager.get(references[number]).value, 1000 + number);
    }
    const AssetManagerStatistics statistics = manager.statistics();
    EXPECT_EQ(statistics.fetching, 0U);
    EXPECT_EQ(statistics.in_flight, 0U);
    EXPECT_EQ(source.fetches_in_flight(), 0U);

    // Every stage recorded once per asset; the fetch took its latency at least.
    EXPECT_EQ(manager.latency(LatencyStage::TOTAL).count, 2000U);
    EXPECT_EQ(manager.latency(LatencyStage::IO).count, 2000U);
    EXPECT_GE(manager.latency(LatencyStage::IO).p50, std::chrono::microseconds{150});
    EXPECT_GE(manager.latency(LatencyStage::TOTAL).maximum, manager.latency(LatencyStage::IO).maximum);
    EXPECT_EQ(manager.latency(RequestPriority::HIGH).count + manager.latency(RequestPriority::LOW).count, 2000U);
    EXPECT_EQ(manager.latency<TestNumber>().count, 2000U);
    manager.clear_latencies();
    EXPECT_EQ(manager.latency(LatencyStage::TOTAL).count, 0U);
}

TEST(AssetPipelineTest, AsynchronousSourcesLoadThroughThePumpWithoutAnIoThread)
{
    // No IO thread and no scheduler: pump() submits, collects and decodes.
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 300);
    source.set_asynchronous(true, std::chrono::microseconds{0}, 16);
    AssetManager manager{AssetManagerDescription{.configuration = {.fetches_in_flight = 16, .io_thread = false}, .source = &source}};
    manager.register_type<TestNumber>();
    std::vector<AssetReference<TestNumber>> references;
    for (std::uint64_t number = 0; number < 300; ++number)
    {
        references.push_back(manager.request<TestNumber>(guid(number)));
    }
    std::uint64_t frame = 0;
    const std::uint32_t frames = pump_until(manager, frame, [&] { return manager.statistics().ready == 300; }, 10000);
    EXPECT_LT(frames, 300U);
    for (std::uint64_t number = 0; number < 300; ++number)
    {
        ASSERT_EQ(manager.get(references[number]).value, 1000 + number);
    }
}

TEST(AssetPipelineTest, InjectedFetchFailuresFailTheirAssetsAndTheRetryLoads)
{
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 10);
    source.set_asynchronous(true);
    source.fail_reads({.guid = guid(3)}, 1, AssetErrorCode::CORRUPT);
    ThreadJobScheduler scheduler{2};
    AssetManager manager{AssetManagerDescription{.source = &source, .jobs = &scheduler}};
    manager.register_type<TestNumber>();
    AssetReference<TestNumber> broken = manager.request<TestNumber>(guid(3));
    AssetReference<TestNumber> fine = manager.request<TestNumber>(guid(4));
    std::uint64_t frame = 0;
    pump_until(manager, frame, [&] { return manager.statistics().ready + manager.statistics().failed == 2; }, 100000);
    EXPECT_EQ(manager.error(broken).code, AssetErrorCode::CORRUPT);
    EXPECT_EQ(manager.get(fine).value, 1004U);

    // Evicted, requested again: loaded.
    broken.reset();
    manager.pump(++frame);
    EXPECT_EQ(manager.evict_unreferenced(10), 1U);
    broken = manager.request<TestNumber>(guid(3));
    pump_until(manager, frame, [&] { return manager.state(broken) == AssetState::READY; }, 100000);
    EXPECT_EQ(manager.get(broken).value, 1003U);
}

// ================================================================================================= Dependencies

TEST(AssetPipelineTest, HardDependenciesAreReadyFirstAndHeldWithTheAsset)
{
    // A mesh needing two numbers (hard) and a third (soft): READY only once both hard ones are, holding all three; its
    // decoder got their handles in the declared order; released with it.
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 3);
    source.set_asynchronous(true, std::chrono::microseconds{300});
    std::vector<AssetDependency> dependencies = on_numbers({0, 1});
    dependencies.push_back(AssetDependency{.guid = guid(2), .flags = AssetDependencyFlag::NONE});
    add_mesh(source, 10, 100, dependencies);
    ThreadJobScheduler scheduler{4};
    AssetManager manager{AssetManagerDescription{.source = &source, .jobs = &scheduler}};
    manager.register_type<TestNumber>();
    manager.register_type<TestMesh>();
    AssetReference<TestMesh> mesh = manager.request<TestMesh>(guid(10));
    std::uint64_t frame = 0;
    bool checked = false;
    pump_until(manager, frame,
               [&]
               {
                   if (manager.state(mesh) != AssetState::READY)
                   {
                       return false;
                   }
                   const TestMesh& view = manager.get(mesh);
                   for (std::uint32_t index = 0; index < 2; ++index)
                   {
                       EXPECT_EQ(manager.state(view.dependencies[index]), AssetState::READY);
                   }
                   checked = true;
                   return true;
               },
               100000);
    ASSERT_TRUE(checked);
    const TestMesh& view = manager.get(mesh);
    ASSERT_EQ(view.dependency_count, 3U);
    EXPECT_TRUE(mesh_matches(view, 10, 100));
    const std::optional<AssetInformation> information = manager.information(mesh.untyped().handle());
    ASSERT_TRUE(information);
    EXPECT_EQ(information->dependencies, 3U);
    EXPECT_EQ(manager.information(view.dependencies[0])->depth, 1U);
    EXPECT_EQ(manager.statistics().dependency_requests, 3U);

    // Nothing else references the numbers: the mesh holds them; once it is evicted, they are cached and evictable.
    pump_until(manager, frame, [&] { return manager.statistics().ready == 4; }, 100000);
    const UntypedAssetHandle first = view.dependencies[0];
    mesh.reset();
    manager.pump(++frame);
    EXPECT_EQ(manager.statistics().unreferenced, 1U);
    EXPECT_EQ(manager.evict_unreferenced(1), 1U);
    manager.pump(++frame);
    EXPECT_EQ(manager.statistics().unreferenced, 3U);
    EXPECT_EQ(manager.evict_unreferenced(10), 3U);
    EXPECT_EQ(manager.state(first), AssetState::EVICTING);
}

TEST(AssetPipelineTest, FailedHardDependenciesFailTheAssetAndSoftOnesDoNot)
{
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 4);
    source.fail_reads({.guid = guid(0)}, 1);
    source.fail_reads({.guid = guid(1)}, 1);
    add_mesh(source, 10, 16, on_numbers({0}));
    add_mesh(source, 11, 16, on_numbers({1}, AssetDependencyFlag::NONE));
    std::vector<AssetDependency> unknown = on_numbers({500});
    add_mesh(source, 12, 16, unknown);
    add_mesh(source, 13, 16, on_numbers({501}, AssetDependencyFlag::NONE));
    ThreadJobScheduler scheduler{2};
    AssetManager manager{AssetManagerDescription{.source = &source, .jobs = &scheduler}};
    manager.register_type<TestNumber>();
    manager.register_type<TestMesh>();
    std::array<AssetReference<TestMesh>, 4> meshes{};
    for (std::uint64_t index = 0; index < meshes.size(); ++index)
    {
        meshes[index] = manager.request<TestMesh>(guid(10 + index));
    }
    std::uint64_t frame = 0;
    pump_until(manager, frame,
               [&] { return std::ranges::all_of(meshes, [&](const auto& mesh) { return manager.state(mesh) == AssetState::READY || manager.state(mesh) == AssetState::LOAD_FAILED; }); },
               100000);
    EXPECT_EQ(manager.error(meshes[0]).code, AssetErrorCode::DEPENDENCY_FAILED);
    EXPECT_EQ(manager.state(meshes[1]), AssetState::READY);
    EXPECT_EQ(manager.error(meshes[2]).code, AssetErrorCode::DEPENDENCY_FAILED);
    EXPECT_EQ(manager.state(meshes[3]), AssetState::READY);
    EXPECT_EQ(manager.statistics().dependency_failures, 2U);
    EXPECT_EQ(manager.get(meshes[0]).size, 0U) << "a failed asset resolves to its placeholder";
}

TEST(AssetPipelineTest, DependencyCyclesFailInsteadOfWaitingForever)
{
    // 10 → 11 → 12 → 10, all hard: every member fails (one beyond the depth, the others on it), within a few frames.
    MemoryAssetSource source;
    add_mesh(source, 10, 8, std::vector{AssetDependency{.guid = guid(11)}});
    add_mesh(source, 11, 8, std::vector{AssetDependency{.guid = guid(12)}});
    add_mesh(source, 12, 8, std::vector{AssetDependency{.guid = guid(10)}});
    AssetManager manager{AssetManagerDescription{.source = &source}};
    manager.register_type<TestMesh>();
    AssetReference<TestMesh> mesh = manager.request<TestMesh>(guid(10));
    std::uint64_t frame = 0;
    pump_until(manager, frame, [&] { return manager.statistics().failed == 3; }, 1000);
    EXPECT_EQ(manager.statistics().failed, 3U);
    const AssetErrorCode code = manager.error(mesh).code;
    EXPECT_TRUE(code == AssetErrorCode::DEPENDENCY_DEPTH || code == AssetErrorCode::DEPENDENCY_FAILED) << to_string(code);
    EXPECT_EQ(manager.statistics().dependency_failures, 3U);

    // Nothing stays held: the cycle's members are evictable once the root is released.
    mesh.reset();
    pump_until(manager, frame, [&] { return manager.statistics().unreferenced == 3; }, 100);
    EXPECT_EQ(manager.evict_unreferenced(10), 3U);
}

TEST(AssetPipelineTest, DependenciesSharedByManyAssetsLoadOnce)
{
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 2);
    for (std::uint64_t number = 0; number < 100; ++number)
    {
        add_mesh(source, 100 + number, 32, on_numbers({0, 1}));
    }
    ThreadJobScheduler scheduler{4};
    AssetManager manager{AssetManagerDescription{.source = &source, .jobs = &scheduler}};
    manager.register_type<TestNumber>();
    manager.register_type<TestMesh>();
    std::vector<AssetReference<TestMesh>> meshes;
    for (std::uint64_t number = 0; number < 100; ++number)
    {
        meshes.push_back(manager.request<TestMesh>(guid(100 + number)));
    }
    std::uint64_t frame = 0;
    pump_until(manager, frame, [&] { return manager.statistics().ready == 102; }, 100000);
    EXPECT_EQ(source.reads(), 102U);
    EXPECT_EQ(manager.statistics().dependency_requests, 200U);
    for (std::uint64_t number = 0; number < 100; ++number)
    {
        EXPECT_TRUE(mesh_matches(manager.get(meshes[number]), 100 + number, 32));
    }
}

TEST(AssetPipelineTest, PackDependenciesRoundTripAndAreRequested)
{
    // A pack declaring dependencies: written, validated, read back, and loaded through PackAssetSource.
    std::vector<std::byte> pack;
    {
        PackWriter writer{pack};
        for (std::uint64_t number = 0; number < 3; ++number)
        {
            const std::array<std::byte, 8> bytes = gfx::tests::number_bytes(1000 + number);
            writer.add({.guid = guid(number), .type = asset_type_id<TestNumber>(), .bytes = bytes});
        }
        const std::vector<AssetDependency> dependencies{AssetDependency{.guid = guid(0)}, AssetDependency{.guid = guid(2), .flags = AssetDependencyFlag::NONE}};
        const std::array<std::byte, 4> mesh{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
        writer.add({.guid = guid(10), .type = asset_type_id<TestMesh>(), .bytes = mesh, .dependencies = dependencies});
        static_cast<void>(writer.finish());
    }
    const std::expected<PackView, PackReadError> view = PackView::parse(pack);
    ASSERT_TRUE(view) << to_string(view.error().problem);
    const std::uint32_t mesh_entry = *view->find({.guid = guid(10)});
    std::array<AssetDependency, 4> read{};
    ASSERT_EQ(view->dependencies(mesh_entry, read), 2U);
    EXPECT_EQ(read[0], (AssetDependency{.guid = guid(0)}));
    EXPECT_EQ(read[1], (AssetDependency{.guid = guid(2), .flags = AssetDependencyFlag::NONE}));
    EXPECT_EQ(view->dependency_count(*view->find({.guid = guid(1)})), 0U);
    EXPECT_EQ(view->header().version_minor, PACK_VERSION_MINOR);

    // A writer refuses an entry depending on itself.
    std::vector<std::byte> refused;
    PackWriter writer{refused};
    const std::array self{AssetDependency{.guid = guid(5)}};
    EXPECT_THROW(writer.add({.guid = guid(5), .type = asset_type_id<TestNumber>(), .dependencies = self}), AssetManagerError);

    // Loaded from a mounted pack: the mesh's hard dependency READY first, the soft one requested.
    const ScratchDirectory directory{test_name()};
    gfx::tests::write_file(directory.file("dependencies.gfxpack"), pack);
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    ASSERT_TRUE(filesystem.mount({.path = directory.file("dependencies.gfxpack"), .unbuffered = false}));
    PackAssetSource packs{filesystem};
    ThreadJobScheduler scheduler{2};
    AssetManager manager{AssetManagerDescription{.source = &packs, .jobs = &scheduler}};
    manager.register_type<TestNumber>();
    manager.register_type<TestMesh>();
    AssetReference<TestMesh> mesh = manager.request<TestMesh>(guid(10));
    std::uint64_t frame = 0;
    pump_until(manager, frame, [&] { return manager.statistics().ready == 3; }, 100000);
    ASSERT_EQ(manager.state(mesh), AssetState::READY);
    EXPECT_EQ(manager.get(mesh).dependency_count, 2U);
    EXPECT_EQ(manager.statistics().dependency_requests, 2U);
}

TEST(AssetPipelineTest, DamagedDependencySectionsAreRefused)
{
    // The dependency ranges changed (resealed so the structure checks judge): refused with MALFORMED_SECTION.
    std::vector<std::byte> pack;
    {
        PackWriter writer{pack};
        const std::array<std::byte, 8> bytes = gfx::tests::number_bytes(7);
        const std::array dependencies{AssetDependency{.guid = guid(1)}};
        writer.add({.guid = guid(0), .type = asset_type_id<TestNumber>(), .bytes = bytes, .dependencies = dependencies});
        writer.add({.guid = guid(1), .type = asset_type_id<TestNumber>(), .bytes = bytes});
        static_cast<void>(writer.finish());
    }
    ASSERT_TRUE(PackView::parse(pack));
    const std::uint64_t metadata = gfx::load_little_endian<std::uint64_t>(pack, 24);
    const std::uint32_t sections = gfx::load_little_endian<std::uint32_t>(pack, 40);
    ASSERT_EQ(sections, 6U);
    for (std::uint32_t section = 0; section < sections; ++section)
    {
        const std::size_t record = static_cast<std::size_t>(metadata) + std::size_t{section} * PACK_SECTION_RECORD_BYTES;
        const std::uint32_t kind = gfx::load_little_endian<std::uint32_t>(pack, record);
        const std::uint64_t offset = gfx::load_little_endian<std::uint64_t>(pack, record + 8);
        std::vector<std::byte> damaged = pack;
        if (kind == std::to_underlying(PackSection::DEPENDENCY_RANGES))
        {
            // The first range claims a second dependency.
            gfx::store_little_endian<std::uint32_t>(damaged, static_cast<std::size_t>(metadata + offset + 4), 2);
        }
        else if (kind == std::to_underlying(PackSection::DEPENDENCIES))
        {
            // The dependency names its own entry.
            gfx::store_little_endian<std::uint64_t>(damaged, static_cast<std::size_t>(metadata + offset + 8), guid(0).low());
        }
        else
        {
            continue;
        }
        gfx::tests::reseal_pack(damaged);
        const std::expected<PackView, PackReadError> view = PackView::parse(damaged);
        ASSERT_FALSE(view) << "section " << kind;
        EXPECT_EQ(view.error().problem, PackProblem::MALFORMED_SECTION);
    }
}

// ================================================================================================= Uploads

TEST(AssetPipelineTest, UploadsMakeAssetsReadyOnceTheirFencePasses)
{
    // A sink whose copies complete three frames after their submission: READY then, the buffer holding the bytes.
    MemoryAssetSource source;
    add_mesh(source, 1, 3000);
    SimulatedGpuSink sink{{.fence_latency_frames = 3, .keep_buffer_contents = true}};
    AssetManager manager{AssetManagerDescription{.source = &source, .gpu = &sink}};
    manager.register_type<TestMesh>();
    AssetReference<TestMesh> mesh = manager.request<TestMesh>(guid(1));
    std::uint64_t frame = 0;
    manager.pump(++frame);
    EXPECT_EQ(manager.state(mesh), AssetState::UPLOADING);
    EXPECT_EQ(manager.statistics().fenced, 1U);
    manager.pump(++frame);
    manager.pump(++frame);
    EXPECT_EQ(manager.state(mesh), AssetState::UPLOADING);
    manager.pump(++frame);
    ASSERT_EQ(manager.state(mesh), AssetState::READY);
    const TestMesh& view = manager.get(mesh);
    EXPECT_TRUE(mesh_matches(view, 1, 3000));
    EXPECT_EQ(view.upload_calls, 1U);
    const std::span<const std::byte> contents = sink.contents(view.buffer);
    ASSERT_EQ(contents.size(), 3000U);
    EXPECT_TRUE(std::ranges::equal(contents, std::span{view.bytes}.first(3000)));
    EXPECT_EQ(manager.statistics().gpu_bytes, 3000U);
    EXPECT_EQ(manager.usage(MemoryTier::GPU), 3000U);
    EXPECT_EQ(manager.usage(MemoryTier::CPU), sizeof(TestMesh));

    // Released and evicted: its buffer destroyed once the GPU is done with it, nothing counted any more.
    const GpuBufferHandle buffer = view.buffer;
    mesh.reset();
    manager.pump(++frame);
    EXPECT_EQ(manager.evict_unreferenced(1), 1U);
    EXPECT_EQ(manager.statistics().gpu_bytes, 0U);
    pump_until(manager, frame, [&] { return !sink.exists(buffer); }, 20);
    EXPECT_FALSE(sink.exists(buffer));
    EXPECT_EQ(sink.statistics().live_buffers, 0U);
    EXPECT_EQ(sink.statistics().misuses, 0U);
}

TEST(AssetPipelineTest, UploadBudgetsSpreadUploadsOverFrames)
{
    // 20 meshes of 1 500 bytes and 2 KiB of staging a frame: at most two uploads' worth a frame, every byte arrives.
    MemoryAssetSource source;
    for (std::uint64_t number = 0; number < 20; ++number)
    {
        add_mesh(source, number, 1500);
    }
    SimulatedGpuSink sink{{.fence_latency_frames = 1, .keep_buffer_contents = true}};
    AssetManager manager{AssetManagerDescription{.configuration = {.budgets = {.upload_bytes_per_frame = 2048}}, .source = &source, .gpu = &sink}};
    manager.register_type<TestMesh>();
    std::vector<AssetReference<TestMesh>> meshes;
    for (std::uint64_t number = 0; number < 20; ++number)
    {
        meshes.push_back(manager.request<TestMesh>(guid(number)));
    }
    std::uint64_t frame = 0;
    std::uint64_t copied = 0;
    while (manager.statistics().ready < 20 && frame < 200)
    {
        manager.pump(++frame);
        const std::uint64_t now = sink.statistics().bytes_copied;
        EXPECT_LE(now - copied, 2048U + TestMesh::PART) << "frame " << frame;
        copied = now;
    }
    ASSERT_EQ(manager.statistics().ready, 20U);
    EXPECT_GE(frame, 14U);
    EXPECT_GT(manager.statistics().upload_deferrals, 0U);
    for (std::uint64_t number = 0; number < 20; ++number)
    {
        const TestMesh& view = manager.get(meshes[number]);
        EXPECT_TRUE(std::ranges::equal(sink.contents(view.buffer), std::span{view.bytes}.first(1500))) << number;
    }
    EXPECT_EQ(sink.statistics().bytes_copied, 20U * 1500U);
    EXPECT_EQ(manager.latency(LatencyStage::UPLOAD).count, 20U);
}

TEST(AssetPipelineTest, FailedUploadsFailTheAssetAndReleaseWhatWasMade)
{
    // One mesh refuses its upload; the sink fails every third creation; whatever was made is released by shutdown.
    MemoryAssetSource source;
    for (std::uint64_t number = 0; number < 30; ++number)
    {
        add_mesh(source, number, 64, {}, 0, number == 5 ? std::optional{std::byte{0xEE}} : std::nullopt);
    }
    SimulatedGpuSink sink{{.fence_latency_frames = 2, .fail_every_creation = 3}};
    std::uint64_t frame = 0;
    {
        ThreadJobScheduler scheduler{2};
        AssetManager manager{AssetManagerDescription{.source = &source, .jobs = &scheduler, .gpu = &sink}};
        manager.register_type<TestMesh>();
        std::vector<AssetReference<TestMesh>> meshes;
        for (std::uint64_t number = 0; number < 30; ++number)
        {
            meshes.push_back(manager.request<TestMesh>(guid(number)));
        }
        pump_until(manager, frame, [&] { return manager.statistics().ready + manager.statistics().failed == 30; }, 100000);
        EXPECT_EQ(manager.error(meshes[5]).code, AssetErrorCode::UPLOAD_FAILED);
        std::uint32_t failed = 0;
        for (const AssetReference<TestMesh>& mesh : meshes)
        {
            if (manager.state(mesh) == AssetState::LOAD_FAILED)
            {
                EXPECT_EQ(manager.error(mesh).code, AssetErrorCode::UPLOAD_FAILED);
                ++failed;
            }
        }
        EXPECT_GE(failed, 9U);
        EXPECT_EQ(sink.statistics().live_buffers, 30U - failed);
        EXPECT_EQ(manager.statistics().gpu_bytes, std::uint64_t{30U - failed} * 64U);
        meshes.clear();
    }

    // The manager released every buffer: destroyed once the GPU caught up.
    for (std::uint32_t later = 0; later < 4; ++later)
    {
        sink.begin_frame(++frame);
    }
    EXPECT_EQ(sink.statistics().live_buffers, 0U);
    EXPECT_EQ(sink.statistics().misuses, 0U);
}

TEST(AssetPipelineTest, TypesWithAGpuPartAreReadyWithoutASink)
{
    MemoryAssetSource source;
    add_mesh(source, 1, 100);
    AssetManager manager{AssetManagerDescription{.source = &source}};
    manager.register_type<TestMesh>();
    AssetReference<TestMesh> mesh = manager.request<TestMesh>(guid(1));
    manager.pump(1);
    ASSERT_EQ(manager.state(mesh), AssetState::READY);
    EXPECT_EQ(manager.get(mesh).upload_calls, 0U);
}

TEST(AssetPipelineTest, TheNullSinkCompletesEverySubmissionAtOnce)
{
    MemoryAssetSource source;
    add_mesh(source, 1, 2000);
    NullGpuSink sink;
    AssetManager manager{AssetManagerDescription{.source = &source, .gpu = &sink}};
    manager.register_type<TestMesh>();
    AssetReference<TestMesh> mesh = manager.request<TestMesh>(guid(1));
    manager.pump(1);
    ASSERT_EQ(manager.state(mesh), AssetState::READY);
    EXPECT_EQ(sink.statistics().bytes_copied, 2000U);
    EXPECT_EQ(sink.completed(), (GpuFence{1}));
}

// ================================================================================================= Stalls, pack reads

TEST(AssetPipelineTest, StallsAreCountedAboveTheThreshold)
{
    // The first pump reads (and waits 2 ms for) the asset itself (no scheduler): a stall; the others do nothing.
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 4);
    source.set_read_delay(std::chrono::milliseconds{2});
    AssetManager manager{AssetManagerDescription{.configuration = {.stall_threshold = std::chrono::microseconds{500}}, .source = &source}};
    manager.register_type<TestNumber>();
    AssetReference<TestNumber> number = manager.request<TestNumber>(guid(0));
    for (std::uint64_t frame = 1; frame <= 5; ++frame)
    {
        manager.pump(frame);
    }
    EXPECT_EQ(manager.statistics().stalls, 1U);
    EXPECT_GE(manager.statistics().longest_pump, std::chrono::microseconds{500}) << "the operating system may sleep a little less than asked";
}

TEST(AssetPipelineTest, AsynchronousPackReadsMergeNeighborsAndHandOverStoredEntriesInPlace)
{
    // 200 numbers stored uncompressed (8 bytes do not shrink) in one pack: read in merged reads, handed over in place; the
    // same through a mapped mount (nothing read).
    const ScratchDirectory directory{test_name()};
    std::vector<std::byte> pack;
    {
        PackWriter writer{pack};
        for (std::uint64_t number = 0; number < 200; ++number)
        {
            const std::array<std::byte, 8> bytes = gfx::tests::number_bytes(1000 + number);
            writer.add({.guid = guid(number), .type = asset_type_id<TestNumber>(), .bytes = bytes});
        }
        static_cast<void>(writer.finish());
    }
    gfx::tests::write_file(directory.file("numbers.gfxpack"), pack);
    for (const MountAccess access : {MountAccess::READ, MountAccess::MAPPED})
    {
        ThreadPoolIoBackend io{2};
        VirtualFilesystem filesystem{io};
        ASSERT_TRUE(filesystem.mount({.path = directory.file("numbers.gfxpack"), .access = access}));
        PackAssetSource source{filesystem};
        ThreadJobScheduler scheduler{4};
        AssetManager manager{AssetManagerDescription{.configuration = {.fetches_in_flight = 64}, .source = &source, .jobs = &scheduler}};
        manager.register_type<TestNumber>();
        std::vector<AssetReference<TestNumber>> references;
        for (std::uint64_t number = 0; number < 200; ++number)
        {
            references.push_back(manager.request<TestNumber>(guid(number)));
        }
        std::uint64_t frame = 0;
        pump_until(manager, frame, [&] { return manager.statistics().ready == 200; }, 100000);
        for (std::uint64_t number = 0; number < 200; ++number)
        {
            ASSERT_EQ(manager.get(references[number]).value, 1000 + number);
        }
        const PackAssetSourceStatistics statistics = source.statistics();
        EXPECT_EQ(statistics.entries, 200U);
        EXPECT_EQ(statistics.in_place, 200U);
        EXPECT_EQ(statistics.failures, 0U);
        if (access == MountAccess::READ)
        {
            EXPECT_LT(statistics.reads, 200U);
            EXPECT_GT(statistics.merged_entries, 0U);
            EXPECT_GT(statistics.staging_buffers, 0U);
        }
        else
        {
            EXPECT_EQ(statistics.reads, 0U);
        }
    }
}

TEST(AssetPipelineTest, CompressedPackEntriesAreExpandedByTheirWorkers)
{
    const ScratchDirectory directory{test_name()};
    std::vector<std::byte> pack;
    std::vector<std::vector<std::byte>> contents;
    {
        PackWriter writer{pack, {.chunk_bytes = 1024}};
        for (std::uint64_t number = 0; number < 40; ++number)
        {
            contents.push_back(gfx::tests::prose(3000, number));
            writer.add({.guid = guid(number), .type = asset_type_id<TestMesh>(), .compression = number % 2 == 0 ? CompressionKind::ZSTD : CompressionKind::LZ4,
                        .bytes = contents.back()});
        }
        static_cast<void>(writer.finish());
    }
    gfx::tests::write_file(directory.file("meshes.gfxpack"), pack);
    CompletionPortIoBackend io{16};
    VirtualFilesystem filesystem{io};
    ASSERT_TRUE(filesystem.mount({.path = directory.file("meshes.gfxpack")}));
    PackAssetSource source{filesystem};
    ThreadJobScheduler scheduler{4};
    NullGpuSink sink;
    AssetManager manager{AssetManagerDescription{.source = &source, .jobs = &scheduler, .gpu = &sink}};
    manager.register_type<TestMesh>();
    std::vector<AssetReference<TestMesh>> meshes;
    for (std::uint64_t number = 0; number < 40; ++number)
    {
        meshes.push_back(manager.request<TestMesh>(guid(number)));
    }
    std::uint64_t frame = 0;
    pump_until(manager, frame, [&] { return manager.statistics().ready == 40; }, 100000);
    for (std::uint64_t number = 0; number < 40; ++number)
    {
        const TestMesh& view = manager.get(meshes[number]);
        ASSERT_TRUE(std::ranges::equal(std::span{view.bytes}.first(view.size), contents[number])) << number;
    }
    EXPECT_EQ(source.statistics().in_place, 0U);
    EXPECT_EQ(sink.statistics().bytes_copied, 40U * 3000U);
}

// ================================================================================================= Chaos, shutdown

TEST(AssetPipelineTest, ChaosLeavesEveryAssetReadyOrFailedAndNothingLeaks)
{
    // A pack read through injected IO failures, damage and latency; meshes with dependencies on numbers; a GPU sink failing
    // every seventh creation, with little staging and fence latency; tight CPU and GPU budgets; requests and releases at
    // random over 400 frames, each waiting for the loads it started. Every asset ends READY with its own bytes or failed with a reason; no misuse of the sink;
    // nothing alive once the manager is gone.
    const ScratchDirectory directory{test_name()};
    {
        const std::string path = directory.file("chaos.gfxpack");
        PackWriter writer{std::filesystem::path{std::u8string{path.begin(), path.end()}}};
        for (std::uint64_t number = 0; number < 64; ++number)
        {
            const std::array<std::byte, 8> bytes = gfx::tests::number_bytes(1000 + number);
            writer.add({.guid = guid(number), .type = asset_type_id<TestNumber>(), .bytes = bytes});
        }
        for (std::uint64_t number = 0; number < 256; ++number)
        {
            std::vector<std::byte> bytes(200 + number * 7 % 1800);
            for (std::size_t index = 0; index < bytes.size(); ++index)
            {
                bytes[index] = static_cast<std::byte>((100 + number + index) % 251U);
            }
            const std::vector<AssetDependency> dependencies{AssetDependency{.guid = guid(number % 64)},
                                                            AssetDependency{.guid = guid((number * 7) % 64), .flags = AssetDependencyFlag::NONE}};
            writer.add({.guid = guid(100 + number), .type = asset_type_id<TestMesh>(), .compression = number % 3 == 0 ? CompressionKind::NONE : CompressionKind::LZ4,
                        .bytes = bytes, .dependencies = dependencies});
        }
        static_cast<void>(writer.finish());
    }
    ThreadPoolIoBackend inner{2};
    FaultInjectingIoBackend io{inner, {.seed = 11, .failure_probability = 0.05, .damage_probability = 0.05, .latency = std::chrono::microseconds{300}}};
    VirtualFilesystem filesystem{io};
    for (std::uint32_t attempt = 0; attempt < 50 && !filesystem.find({.guid = guid(0)}); ++attempt)
    {
        static_cast<void>(filesystem.mount({.path = directory.file("chaos.gfxpack"), .unbuffered = false}));
    }
    ASSERT_TRUE(filesystem.find({.guid = guid(0)}));
    PackAssetSource source{filesystem, {.fetch_capacity = 32}};
    SimulatedGpuSink sink{{.staging_bytes_per_frame = 8192, .fence_latency_frames = 2, .fail_every_creation = 7}};
    std::uint64_t frame = 0;
    {
        ThreadJobScheduler scheduler{4};
        AssetManager manager{AssetManagerDescription{
            .configuration = {.maximum_assets = 512,
                              .fetches_in_flight = 32,
                              .budgets = {.cpu_bytes = 48 * sizeof(TestMesh), .gpu_bytes = 40000, .io_bytes_per_frame = 64 * 1024, .uploads_per_frame = 8}},
            .source = &source,
            .jobs = &scheduler,
            .gpu = &sink}};
        manager.register_type<TestNumber>();
        manager.register_type<TestMesh>();
        std::mt19937 random{3};
        std::vector<std::pair<std::uint64_t, AssetReference<TestMesh>>> held;
        for (std::uint32_t round = 0; round < 400; ++round)
        {
            // A few requests (some CRITICAL), a few releases, the pump; the residency limits hold within what CRITICAL loads
            // may add.
            for (std::uint32_t request = 0; request < 3; ++request)
            {
                const std::uint64_t number = random() % 256;
                held.emplace_back(number, manager.request<TestMesh>(guid(100 + number), {.priority = random() % 16 == 0 ? RequestPriority::CRITICAL : RequestPriority::NORMAL}));
            }
            while (held.size() > 24)
            {
                held.erase(held.begin() + static_cast<std::ptrdiff_t>(random() % held.size()));
            }
            manager.pump(++frame);
            const auto waited = std::chrono::steady_clock::now() + std::chrono::milliseconds{20};
            while (manager.statistics().in_flight > 0 && std::chrono::steady_clock::now() < waited)
            {
                std::this_thread::yield();
            }
            for (const auto& [number, mesh] : held)
            {
                if (manager.state(mesh) == AssetState::READY)
                {
                    const TestMesh& view = manager.get(mesh);
                    ASSERT_EQ(view.size, 200 + number * 7 % 1800);
                    ASSERT_EQ(view.bytes[0], static_cast<std::byte>((100 + number) % 251U));
                }
                else if (manager.state(mesh) == AssetState::LOAD_FAILED)
                {
                    const AssetErrorCode code = manager.error(mesh).code;
                    ASSERT_TRUE(code == AssetErrorCode::READ_FAILED || code == AssetErrorCode::CORRUPT || code == AssetErrorCode::UPLOAD_FAILED
                                || code == AssetErrorCode::DEPENDENCY_FAILED)
                        << to_string(code);
                }
            }
        }

        // Everything held settles.
        pump_until(manager, frame,
                   [&]
                   {
                       return std::ranges::all_of(held, [&](const auto& entry)
                                                  { return manager.state(entry.second) == AssetState::READY || manager.state(entry.second) == AssetState::LOAD_FAILED; });
                   },
                   100000);
        for (const auto& [number, mesh] : held)
        {
            ASSERT_TRUE(manager.state(mesh) == AssetState::READY || manager.state(mesh) == AssetState::LOAD_FAILED) << number;
        }
        const AssetManagerStatistics statistics = manager.statistics();
        const std::string summary = std::format("ready {} failed {} cancelled {} evicted {} budget evictions {} deferrals {} overcommits {} uploads {} "
                                                "upload deferrals {} started {} requests {}",
                                                statistics.ready, statistics.failed, statistics.cancelled, statistics.evicted, statistics.budget_evictions,
                                                statistics.budget_deferrals, statistics.overcommits, statistics.uploads, statistics.upload_deferrals,
                                                statistics.started, statistics.requests);
        EXPECT_GT(statistics.ready, 50U) << summary;
        EXPECT_GT(statistics.failed, 0U);
        EXPECT_GT(statistics.budget_evictions, 0U);
        EXPECT_EQ(sink.statistics().misuses, 0U);
        EXPECT_GT(io.failures() + io.damages(), 0U);
    }
    for (std::uint32_t later = 0; later < 4; ++later)
    {
        sink.begin_frame(++frame);
    }
    EXPECT_EQ(sink.statistics().live_buffers, 0U);
    EXPECT_EQ(sink.statistics().misuses, 0U);
}

TEST(AssetPipelineTest, ShutdownWithTenThousandLoadsInFlightThroughTheIoThread)
{
    // Ten thousand requests, fetches taking a millisecond: the manager goes while most are queued or being fetched.
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 10000);
    source.set_asynchronous(true, std::chrono::milliseconds{1}, 64);
    ThreadJobScheduler scheduler{4};
    const auto began = std::chrono::steady_clock::now();
    {
        AssetManager manager{AssetManagerDescription{.configuration = {.maximum_assets = 16384, .fetches_in_flight = 64}, .source = &source, .jobs = &scheduler}};
        manager.register_type<TestNumber>();
        std::vector<AssetReference<TestNumber>> references;
        references.reserve(10000);
        for (std::uint64_t number = 0; number < 10000; ++number)
        {
            references.push_back(manager.request<TestNumber>(guid(number)));
        }
        manager.pump(1);
        manager.pump(2);
        EXPECT_GT(manager.statistics().queued + manager.statistics().in_flight, 9000U);
        references.clear();
    }
    EXPECT_LT(std::chrono::steady_clock::now() - began, std::chrono::seconds{20});
    EXPECT_EQ(source.fetches_in_flight(), 0U);
}

} // namespace
