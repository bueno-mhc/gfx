// The asset manager's steady-state frames allocate nothing: this executable counts every operator new (on every thread:
// the job scheduler's workers and the IO thread too) while frames request new and cached assets, resolve, release, pump,
// evict and reclaim — once the warm-up has grown every pool to its working size. A second test runs the whole pipeline:
// asynchronous fetches through the IO thread, dependencies, GPU uploads through a simulated sink with fence latency. A third
// plays looping audio streams: the decode thread and the consumer's pulls allocate nothing once the streams are open. A fourth
// streams virtual-texture tiles through a small pool: a period of feedback, loads, uploads and evictions after a warm one.
#include <gtest/gtest.h>

import std;
import gfx.core.binary;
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
using gfx::tests::TestMesh;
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

/// One frame of the pipeline: 24 of 256 meshes requested (each needing two of 64 numbers), resolved, released, pumped,
/// 32 unreferenced assets evicted.
void
pipeline_frame(AssetManager& manager,
               std::uint64_t frame,
               std::mt19937& random,
               std::array<AssetReference<TestMesh>, 24>& references)
{
    for (AssetReference<TestMesh>& reference : references)
    {
        reference = manager.request<TestMesh>(guid(100 + random() % 256), {.priority = static_cast<RequestPriority>(random() % 5)});
    }
    std::uint64_t sum = 0;
    for (const AssetReference<TestMesh>& reference : references)
    {
        sum += manager.get(reference).size + static_cast<std::uint64_t>(manager.state(reference));
    }
    static_cast<void>(sum);
    manager.pump(frame);
    for (AssetReference<TestMesh>& reference : references)
    {
        reference.reset();
    }
    manager.pump(frame);
    static_cast<void>(manager.evict_unreferenced(32));
}

TEST(AssetAllocationTest, TheWholePipelineAllocatesNothingOnceWarm)
{
    // Warm-up: the pools, the IO stage's lists, the sink's tables, the dependency blocks at their working size.
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 64);
    for (std::uint64_t number = 0; number < 256; ++number)
    {
        const std::array dependencies{AssetDependency{.guid = guid(number % 64)}, AssetDependency{.guid = guid((number * 5) % 64), .flags = AssetDependencyFlag::NONE}};
        gfx::tests::add_mesh(source, 100 + number, static_cast<std::uint32_t>(64 + number * 13 % 2000), dependencies);
    }
    source.set_asynchronous(true, std::chrono::microseconds{50}, 64);
    ThreadJobScheduler scheduler{4};
    SimulatedGpuSink sink{{.staging_bytes_per_frame = 1024 * 1024, .fence_latency_frames = 2, .maximum_objects = 4096}};
    AssetManager manager{AssetManagerDescription{
        .configuration = {.maximum_assets = 1024, .fetches_in_flight = 64, .budgets = {.upload_bytes_per_frame = 64 * 1024}},
        .source = &source,
        .jobs = &scheduler,
        .gpu = &sink}};
    manager.register_type<TestNumber>();
    manager.register_type<TestMesh>();
    std::mt19937 random{11};
    std::array<AssetReference<TestMesh>, 24> references{};
    std::uint64_t frame = 0;
    for (std::uint32_t warm_up = 0; warm_up < 400; ++warm_up)
    {
        pipeline_frame(manager, ++frame, random, references);
    }

    // Counted frames.
    g_allocations = 0;
    g_counting = true;
    for (std::uint32_t counted = 0; counted < 300; ++counted)
    {
        pipeline_frame(manager, ++frame, random, references);
    }
    g_counting = false;
    EXPECT_EQ(g_allocations.load(), 0U);
    const AssetManagerStatistics statistics = manager.statistics();
    EXPECT_GT(statistics.ready, 500U);
    EXPECT_GT(statistics.uploads, 200U);
    EXPECT_GT(statistics.dependency_requests, 500U);
    EXPECT_EQ(statistics.failed, 0U);
    EXPECT_EQ(sink.statistics().misuses, 0U);
    gfx::tests::pump_until(manager, frame, [&] { return manager.statistics().in_flight == 0; }, 100000);
}


/// A consumer that sums what it receives (allocates nothing).
class SummingConsumer final : public AudioStreamConsumer
{
public:
    void consume(std::span<const float> frames,
                 AudioStreamFormat /*format*/) noexcept override
    {
        for (const float sample : frames)
        {
            m_sum += sample;
        }
    }

    [[nodiscard]] auto sum() const noexcept -> double
    {
        return m_sum;
    }

private:
    double m_sum = 0.0;
};

TEST(AssetAllocationTest, PlayingStreamsAllocateNothing)
{
    // A second of 16-bit stereo with a loop region; four looping streams decoded by the streamer's thread, pulled 10 ms at a time.
    AudioAsset sound{.codec = AudioCodec::PCM16, .channels = 2, .sample_rate = 48000, .frames = 48000, .loop_start = 4800, .loop_end = 43200};
    sound.data.resize(48000 * 2 * 2);
    for (std::size_t at = 0; at < 48000 * 2; ++at)
    {
        store_little_endian<std::int16_t>(sound.data, at * 2, static_cast<std::int16_t>((at * 97) % 20000));
    }
    AudioStreamer streamer;
    std::vector<std::unique_ptr<AudioStream>> streams;
    for (int index = 0; index < 4; ++index)
    {
        streams.push_back(*streamer.open(sound, {.loop = true}));
    }
    SummingConsumer consumer;
    const auto wait_for = [](const AudioStream& stream, std::uint64_t frames)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{30};
        while (stream.buffered_frames() < frames && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::yield();
        }
    };
    for (const auto& stream : streams)
    {
        wait_for(*stream, stream->capacity_frames());
    }
    g_allocations.store(0);
    g_counting.store(true);
    for (int tick = 0; tick < 600; ++tick)
    {
        for (const auto& stream : streams)
        {
            wait_for(*stream, 480);
            stream->pull(consumer, 480);
        }
    }
    g_counting.store(false);
    EXPECT_EQ(g_allocations.load(), 0U);
    for (const auto& stream : streams)
    {
        EXPECT_EQ(stream->statistics().frames_delivered, 600U * 480U);
        EXPECT_EQ(stream->statistics().underruns, 0U);
    }
    EXPECT_NE(consumer.sum(), 0.0);
}

TEST(AssetAllocationTest, VirtualTextureUpdatesAllocateNothingOnceWarm)
{
    // Two virtual textures in a pool of 16 slots, their feedback sweeping across tiles (tiles requested, read, uploaded,
    // evicted, slots quarantined and reused, page-table runs merged and flushed): after one period of the sweep, the next
    // allocates nothing — tiles read on the caller's thread from a mapped pack, and on jobs from an unbuffered one.
    for (const bool jobs : {false, true})
    {
        SCOPED_TRACE(jobs ? "on jobs" : "inline");
        const std::vector<TextureFormat> formats{TextureFormat::R8G8B8A8_UNORM, TextureFormat::BC1_RGBA_UNORM_BLOCK};
        const std::array textures{gfx::tests::make_test_virtual_texture(3, 257, 300, 64, formats), gfx::tests::make_test_virtual_texture(4, 300, 200, 64, formats)};
        gfx::tests::ScratchDirectory scratch{std::format("AssetAllocationTest_VirtualTextures_{}", jobs)};
        gfx::tests::write_virtual_texture_pack(scratch.path() / "textures.gfxpack", textures);
        ThreadPoolIoBackend io{2};
        VirtualFilesystem filesystem{io};
        const std::u8string pack_path = (scratch.path() / "textures.gfxpack").generic_u8string();
        ASSERT_TRUE(filesystem.mount({.path = std::string{pack_path.begin(), pack_path.end()}, .access = jobs ? MountAccess::READ : MountAccess::MAPPED}));
        SimulatedGpuSink sink;
        ThreadJobScheduler scheduler{3};
        VirtualTextureProvider provider{{.filesystem = &filesystem,
                                         .sink = &sink,
                                         .scheduler = jobs ? &scheduler : nullptr,
                                         .pools = {VirtualTexturePoolDescription{.tile_size = 64, .formats = formats, .slots_across = 4, .slots_down = 2, .array_layers = 2}},
                                         .maximum_textures = 4,
                                         .page_table_entries = 4096,
                                         .loads_per_frame = 4}};
        std::array<std::uint32_t, 2> indices{};
        for (std::size_t index = 0; index < textures.size(); ++index)
        {
            const std::expected<VirtualTextureHandle, AssetError> handle = provider.add_texture(*VirtualTextureView::parse(textures[index].head));
            ASSERT_TRUE(handle);
            indices[index] = provider.information(*handle)->index;
        }
        // 20 windows of 12 updates: a level-0 tile pair of the first texture, one tile of the second.
        constexpr std::uint64_t PERIOD = 20 * 12;
        std::vector<VirtualTextureFeedback> feedback;
        feedback.reserve(3);
        std::uint64_t frame = 0;
        const auto sweep = [&](std::uint64_t updates)
        {
            for (std::uint64_t update = 0; update < updates; ++update)
            {
                const std::uint32_t window = static_cast<std::uint32_t>((frame / 12) % 20);
                const std::uint32_t x = window * 3 % 5;
                const std::uint32_t y = window * 2 % 5;
                feedback.clear();
                feedback.push_back(make_virtual_texture_feedback({.texture = indices[0], .level = 0, .x = x, .y = y}));
                feedback.push_back(make_virtual_texture_feedback({.texture = indices[0], .level = 0, .x = (x + 1) % 5, .y = y}));
                feedback.push_back(make_virtual_texture_feedback({.texture = indices[1], .level = 0, .x = window % 5, .y = window % 4}));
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
        sweep(PERIOD);
        const std::uint64_t evicted = provider.statistics().total_evicted;
        g_allocations = 0;
        g_counting = true;
        sweep(PERIOD);
        g_counting = false;
        EXPECT_EQ(g_allocations.load(), 0U);
        EXPECT_GT(provider.statistics().total_evicted, evicted) << "the counted period evicted and reloaded tiles";
        EXPECT_EQ(provider.statistics().total_failures, 0U);
    }
}

} // namespace
