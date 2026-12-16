// Micro benchmarks of the asset manager (Google Benchmark; docs/asset-manager-design.md §12): handle resolution (one
// handle, many handles, sixteen threads, and per-batch percentiles at sixteen threads), requests (deduplicated, new in
// batches), pump() with 100 000 live assets (jobs inline; and the whole pipeline: asynchronous fetches on the IO thread,
// decodes on workers, dependencies, uploads), latency histograms, and the storage layer. Run the optimized build for
// numbers:
//   build/release/benchmarks/assets/gfx_asset_benchmark [--benchmark_repetitions=10] [--benchmark_filter=Resolve]
#include <benchmark/benchmark.h>

import std;
import gfx.assets;

namespace
{

using namespace gfx;
using namespace gfx::assets;

/// The benchmarks' asset: a number decoded from 8 bytes.
struct Number
{
    static constexpr std::string_view ASSET_TYPE_NAME = "BenchmarkNumber";

    std::uint64_t value = 0;

    static auto decode(const DecodeInput& input) -> std::expected<Number, AssetError>
    {
        std::uint64_t value = 0;
        std::memcpy(&value, input.bytes.data(), std::min(input.bytes.size(), sizeof(value)));
        return Number{.value = value};
    }

    static auto placeholder() -> Number
    {
        return Number{};
    }
};

[[nodiscard]] auto
guid(std::uint64_t number) -> AssetGuid
{
    return AssetGuid{0x5EED, number + 1};
}

/// The pipeline benchmark's asset: a number with a GPU buffer of 64 bytes uploaded through staging.
struct Mesh
{
    static constexpr std::string_view ASSET_TYPE_NAME = "BenchmarkMesh";

    std::uint64_t value = 0;
    GpuBufferHandle buffer{};

    static auto decode(const DecodeInput& input) -> std::expected<Mesh, AssetError>
    {
        std::uint64_t value = 0;
        std::memcpy(&value, input.bytes.data(), std::min(input.bytes.size(), sizeof(value)));
        return Mesh{.value = value};
    }

    static auto placeholder() -> Mesh
    {
        return Mesh{};
    }

    auto upload(GpuUploadContext& context) noexcept -> UploadResult
    {
        const auto created = context.create_buffer({.size = 64});
        const std::optional<StagingAllocation> staging = created ? context.allocate_staging(64) : std::nullopt;
        if (!staging)
        {
            return UploadResult{.status = UploadStatus::FAILURE};
        }
        buffer = *created;
        std::memcpy(staging->bytes.data(), &value, sizeof(value));
        context.copy_to_buffer(*staging, buffer);
        return UploadResult{.status = UploadStatus::DONE, .gpu_bytes = 64};
    }

    void release_gpu(GpuSink& sink) noexcept
    {
        sink.destroy(buffer);
    }
};

/// A manager of @p assets numbers, all requested and READY (references kept), jobs on the owning thread.
struct LoadedManager
{
    explicit LoadedManager(std::uint32_t assets,
                           std::uint32_t capacity = 0)
        : manager{AssetManagerDescription{.configuration = {.maximum_assets = capacity == 0 ? assets * 2 : capacity, .jobs_in_flight = 1024},
                                          .source = &source}}
    {
        manager.register_type<Number>();
        for (std::uint64_t number = 0; number < assets; ++number)
        {
            const std::uint64_t value = number * 3;
            source.add<Number>({.guid = guid(number)}, std::as_bytes(std::span{&value, 1}));
        }
        references.reserve(assets);
        for (std::uint64_t number = 0; number < assets; ++number)
        {
            references.push_back(manager.request<Number>(guid(number)));
        }
        while (manager.statistics().ready < assets)
        {
            manager.pump(++frame);
        }
    }

    MemoryAssetSource source;
    AssetManager manager;
    std::vector<AssetReference<Number>> references;
    std::uint64_t frame = 0;
};

// ================================================================================================= Resolution

void
resolve_one_handle(benchmark::State& state)
{
    // The same READY handle again and again: the cost of a resolution itself.
    LoadedManager loaded{16};
    const AssetHandle<Number> handle = loaded.references[3].handle();
    for (auto _ : state)
    {
        std::uint64_t value = loaded.manager.get(handle).value;
        benchmark::DoNotOptimize(value);
    }
}
BENCHMARK(resolve_one_handle);

void
resolve_many_handles(benchmark::State& state)
{
    // 100 000 READY assets resolved in a random order: the hot words and payloads mostly out of cache.
    static LoadedManager loaded{100000};
    std::vector<AssetHandle<Number>> handles;
    handles.reserve(loaded.references.size());
    for (const AssetReference<Number>& reference : loaded.references)
    {
        handles.push_back(reference.handle());
    }
    std::ranges::shuffle(handles, std::mt19937{5});
    std::size_t index = 0;
    for (auto _ : state)
    {
        std::uint64_t value = loaded.manager.get(handles[index]).value;
        benchmark::DoNotOptimize(value);
        index = index + 1 == handles.size() ? 0 : index + 1;
    }
}
BENCHMARK(resolve_many_handles);

/// 1 024 READY assets shared by the contended benchmarks (made once, by the first thread that needs them).
auto
shared_assets() -> LoadedManager&
{
    static LoadedManager loaded{1024};
    return loaded;
}

void
resolve_contended(benchmark::State& state)
{
    // One or sixteen threads resolving the same 1 024 handles.
    LoadedManager& loaded = shared_assets();
    std::vector<AssetHandle<Number>> handles;
    for (const AssetReference<Number>& reference : loaded.references)
    {
        handles.push_back(reference.handle());
    }
    std::size_t index = static_cast<std::size_t>(state.thread_index()) * 61;
    for (auto _ : state)
    {
        std::uint64_t value = loaded.manager.get(handles[index & 1023]).value;
        benchmark::DoNotOptimize(value);
        index += 7;
    }
}
BENCHMARK(resolve_contended)->Threads(1)->Threads(16)->UseRealTime();

void
resolve_percentiles_at_sixteen_threads(benchmark::State& state)
{
    // Sixteen threads resolve in batches of 256 timed with the steady clock; percentiles of the per-resolution time of
    // the batches (counters p50_ns, p99_ns, p999_ns).
    LoadedManager& loaded = shared_assets();
    std::vector<AssetHandle<Number>> handles;
    for (const AssetReference<Number>& reference : loaded.references)
    {
        handles.push_back(reference.handle());
    }
    constexpr std::uint32_t THREADS = 16;
    constexpr std::uint32_t BATCHES = 4000;
    constexpr std::uint32_t BATCH = 256;
    for (auto _ : state)
    {
        std::vector<std::vector<double>> times(THREADS);
        std::atomic<std::uint32_t> ready{0};
        {
            std::vector<std::jthread> threads;
            for (std::uint32_t thread = 0; thread < THREADS; ++thread)
            {
                threads.emplace_back([&, thread]
                                     {
                                         times[thread].reserve(BATCHES);
                                         ready.fetch_add(1);
                                         while (ready.load() < THREADS)
                                         {
                                         }
                                         std::size_t index = thread * 61;
                                         std::uint64_t sum = 0;
                                         for (std::uint32_t batch = 0; batch < BATCHES; ++batch)
                                         {
                                             const auto start = std::chrono::steady_clock::now();
                                             for (std::uint32_t resolution = 0; resolution < BATCH; ++resolution)
                                             {
                                                 sum += loaded.manager.get(handles[index & 1023]).value;
                                                 index += 7;
                                             }
                                             const auto end = std::chrono::steady_clock::now();
                                             times[thread].push_back(std::chrono::duration<double, std::nano>(end - start).count() / BATCH);
                                         }
                                         benchmark::DoNotOptimize(sum);
                                     });
            }
        }
        std::vector<double> all;
        for (const std::vector<double>& thread : times)
        {
            all.insert(all.end(), thread.begin(), thread.end());
        }
        std::ranges::sort(all);
        state.counters["p50_ns"] = all[all.size() / 2];
        state.counters["p99_ns"] = all[all.size() * 99 / 100];
        state.counters["p999_ns"] = all[all.size() * 999 / 1000];
    }
}
BENCHMARK(resolve_percentiles_at_sixteen_threads)->Iterations(1)->Unit(benchmark::kMillisecond);

// ================================================================================================= Requests

void
request_deduplicated(benchmark::State& state)
{
    // A request of a READY asset (a lookup and a reference taken) and its release.
    LoadedManager loaded{4096};
    std::uint64_t number = 0;
    for (auto _ : state)
    {
        AssetReference<Number> reference = loaded.manager.request<Number>(guid(number));
        benchmark::DoNotOptimize(reference);
        number = (number + 1) & 4095;
    }
}
BENCHMARK(request_deduplicated);

void
request_new_batched(benchmark::State& state)
{
    // Batches of 1 024 requests of assets not loaded (located, a slot each, its entry's word, one push for all); between
    // batches the references are dropped and the slots reclaimed (not timed). 8 192 assets requested in turn.
    MemoryAssetSource source;
    AssetManager manager{AssetManagerDescription{.configuration = {.maximum_assets = 4096}, .source = &source}};
    manager.register_type<Number>();
    for (std::uint64_t number = 0; number < 8192; ++number)
    {
        source.add<Number>({.guid = guid(number)}, std::as_bytes(std::span{&number, 1}));
    }
    std::vector<AssetGuid> guids(1024);
    std::vector<AssetReference<Number>> references(1024);
    std::uint64_t next = 0;
    std::uint64_t frame = 0;
    for (auto _ : state)
    {
        state.PauseTiming();
        for (AssetGuid& member : guids)
        {
            member = guid(next++ % 8192);
        }
        state.ResumeTiming();
        manager.request_batch<Number>(guids, {}, references);
        state.PauseTiming();
        for (AssetReference<Number>& reference : references)
        {
            reference.reset();
        }
        for (std::uint32_t pump = 0; pump < 3; ++pump)
        {
            manager.pump(++frame);
        }
        state.ResumeTiming();
    }
    state.SetItemsProcessed(state.iterations() * 1024);
    state.counters["ns_per_request"] = benchmark::Counter(static_cast<double>(state.iterations()) * 1024,
                                                          benchmark::Counter::kIsRate | benchmark::Counter::kInvert);
}
BENCHMARK(request_new_batched);

// ================================================================================================= Pump

void
pump_with_100000_live_assets(benchmark::State& state)
{
    // 100 000 READY assets stay referenced; each frame 17 assets not loaded are requested (1 000 a second at 60 frames a
    // second) and the 17 requested four frames before are released and evicted: the pump's own time (manual timing; with
    // no scheduler the 17 reads and decodes run inside it too).
    LoadedManager loaded{100000, 131072};
    for (std::uint64_t number = 100000; number < 200000; ++number)
    {
        loaded.source.add<Number>({.guid = guid(number)}, std::as_bytes(std::span{&number, 1}));
    }
    std::array<AssetReference<Number>, 17 * 4> churn{};
    std::size_t oldest = 0;
    std::uint64_t next = 100000;
    for (auto _ : state)
    {
        for (std::uint32_t index = 0; index < 17; ++index)
        {
            churn[oldest] = loaded.manager.request<Number>(guid(next));
            oldest = (oldest + 1) % churn.size();
            next = next + 1 == 200000 ? 100000 : next + 1;
        }
        const auto start = std::chrono::steady_clock::now();
        loaded.manager.pump(++loaded.frame);
        static_cast<void>(loaded.manager.evict_unreferenced(64));
        const auto end = std::chrono::steady_clock::now();
        state.SetIterationTime(std::chrono::duration<double>(end - start).count());
    }
    const AssetManagerStatistics statistics = loaded.manager.statistics();
    state.counters["live"] = statistics.live_assets;
    state.counters["ready_per_frame"] = static_cast<double>(statistics.ready - 100000) / static_cast<double>(state.iterations());
}
BENCHMARK(pump_with_100000_live_assets)->UseManualTime()->Unit(benchmark::kMicrosecond);

void
pump_pipeline_with_100000_live_assets(benchmark::State& state)
{
    // The whole pipeline: 100 000 READY numbers referenced; each frame 17 meshes not loaded are requested, each needing one
    // of the numbers (hard), fetched asynchronously on the IO thread (no latency), decoded on four workers, uploaded through
    // a null sink; the 17 requested four frames before are released and evicted. The pump's own time (manual timing);
    // frames are a millisecond apart (the workers and the IO thread finish meanwhile), 2 000 of them per repetition.
    MemoryAssetSource source;
    for (std::uint64_t number = 0; number < 100000; ++number)
    {
        const std::uint64_t value = number * 3;
        source.add<Number>({.guid = guid(number)}, std::as_bytes(std::span{&value, 1}));
    }
    for (std::uint64_t number = 100000; number < 200000; ++number)
    {
        const std::array dependencies{AssetDependency{.guid = guid(number % 100000)}};
        source.add<Mesh>({.guid = guid(number)}, std::as_bytes(std::span{&number, 1}), 0, dependencies);
    }
    source.set_asynchronous(true, std::chrono::microseconds{0}, 256);
    ThreadJobScheduler scheduler{4};
    NullGpuSink sink;
    AssetManager manager{AssetManagerDescription{.configuration = {.maximum_assets = 131072, .fetches_in_flight = 64}, .source = &source, .jobs = &scheduler, .gpu = &sink}};
    manager.register_type<Number>();
    manager.register_type<Mesh>();
    std::vector<AssetReference<Number>> references;
    references.reserve(100000);
    for (std::uint64_t number = 0; number < 100000; ++number)
    {
        references.push_back(manager.request<Number>(guid(number)));
    }
    std::uint64_t frame = 0;
    while (manager.statistics().ready < 100000)
    {
        manager.pump(++frame);
    }
    std::array<AssetReference<Mesh>, 17 * 4> churn{};
    std::size_t oldest = 0;
    std::uint64_t next = 100000;
    const std::uint64_t ready_before = manager.statistics().ready;
    for (auto _ : state)
    {
        for (std::uint32_t index = 0; index < 17; ++index)
        {
            churn[oldest] = manager.request<Mesh>(guid(next));
            oldest = (oldest + 1) % churn.size();
            next = next + 1 == 200000 ? 100000 : next + 1;
        }
        const auto start = std::chrono::steady_clock::now();
        manager.pump(++frame);
        static_cast<void>(manager.evict_unreferenced(64));
        const auto end = std::chrono::steady_clock::now();
        state.SetIterationTime(std::chrono::duration<double>(end - start).count());
        const auto next_frame = end + std::chrono::milliseconds{1};
        while (std::chrono::steady_clock::now() < next_frame)
        {
            std::this_thread::yield();
        }
    }
    const AssetManagerStatistics statistics = manager.statistics();
    state.counters["live"] = statistics.live_assets;
    state.counters["ready_per_frame"] = static_cast<double>(statistics.ready - ready_before) / static_cast<double>(state.iterations());
    state.counters["uploads"] = static_cast<double>(statistics.uploads);
}
BENCHMARK(pump_pipeline_with_100000_live_assets)->UseManualTime()->Iterations(2000)->Unit(benchmark::kMicrosecond);

void
latency_histogram_record(benchmark::State& state)
{
    // One value recorded (what the pipeline does per stage per asset).
    LatencyHistogram histogram;
    std::uint64_t value = 1000;
    for (auto _ : state)
    {
        histogram.record(std::chrono::nanoseconds{static_cast<std::int64_t>(value)});
        value = value * 6364136223846793005ULL + 1442695040888963407ULL;
        value = (value >> 40U) + 1;
    }
    std::uint64_t count = histogram.count();
    benchmark::DoNotOptimize(count);
}
BENCHMARK(latency_histogram_record);

void
metadata_per_asset(benchmark::State& state)
{
    // The table's own memory per asset (§12: at most 128 bytes) with 65 536 assets loaded: slot chunks, entry words, load
    // records, chunk pointer arrays, error messages (payloads excluded).
    for (auto _ : state)
    {
        LoadedManager loaded{65536, 65536};
        state.counters["bytes_per_asset"] = static_cast<double>(loaded.manager.statistics().metadata_bytes) / 65536.0;
    }
}
BENCHMARK(metadata_per_asset)->Iterations(1)->Unit(benchmark::kMillisecond);

// ================================================================================================= Storage

/// @p size bytes of text-like data (compressible like most cooked assets' metadata and meshes).
auto
compressible(std::size_t size) -> std::vector<std::byte>
{
    static constexpr std::string_view WORDS[] = {"vertex ", "index ", "normal ", "cluster ", "page ", "tile ", "cell ", "mip "};
    std::vector<std::byte> bytes;
    bytes.reserve(size);
    std::mt19937_64 random{3};
    while (bytes.size() < size)
    {
        for (const char character : WORDS[random() % std::size(WORDS)])
        {
            if (bytes.size() < size)
            {
                bytes.push_back(static_cast<std::byte>(character));
            }
        }
    }
    return bytes;
}

void
checksum_xxh3(benchmark::State& state)
{
    // XXH3 over 1 MiB: bytes a second.
    const std::vector<std::byte> bytes = compressible(1024 * 1024);
    for (auto _ : state)
    {
        std::uint64_t hash = xxh3_64(bytes);
        benchmark::DoNotOptimize(hash);
    }
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) * static_cast<std::int64_t>(bytes.size()));
}
BENCHMARK(checksum_xxh3);

void
decompress_chunk(benchmark::State& state)
{
    // One chunk of state.range(1) KiB decompressed (zstd level 3 or LZ4 fast): uncompressed bytes a second.
    const auto kind = static_cast<CompressionKind>(state.range(0));
    const std::vector<std::byte> input = compressible(static_cast<std::size_t>(state.range(1)) * 1024);
    std::vector<std::byte> stored(compress_bound(kind, input.size()));
    stored.resize(compress(kind, kind == CompressionKind::ZSTD ? 3 : 0, input, stored));
    std::vector<std::byte> output(input.size());
    for (auto _ : state)
    {
        bool decompressed = decompress(kind, stored, output);
        benchmark::DoNotOptimize(decompressed);
    }
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) * static_cast<std::int64_t>(input.size()));
    state.counters["ratio"] = static_cast<double>(input.size()) / static_cast<double>(stored.size());
}
BENCHMARK(decompress_chunk)
    ->ArgsProduct({{static_cast<std::int64_t>(CompressionKind::ZSTD), static_cast<std::int64_t>(CompressionKind::LZ4)}, {64, 128, 256}})
    ->ArgNames({"kind", "KiB"});

void
decompress_scaling(benchmark::State& state)
{
    // §12: zstd decompression scaling to 6 workers (≥ 80 % efficiency). Each thread decompresses its own 128 KiB chunk (zstd
    // level 3, a decompression context per thread as the decoding jobs have): bytes a second of all threads together, real
    // time. Efficiency = bytes a second at N threads ÷ (N × at one thread).
    const std::vector<std::byte> input = compressible(128 * 1024);
    std::vector<std::byte> stored(compress_bound(CompressionKind::ZSTD, input.size()));
    stored.resize(compress(CompressionKind::ZSTD, 3, input, stored));
    std::vector<std::byte> output(input.size());
    for (auto _ : state)
    {
        bool decompressed = decompress(CompressionKind::ZSTD, stored, output);
        benchmark::DoNotOptimize(decompressed);
    }
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) * static_cast<std::int64_t>(input.size()));
}
BENCHMARK(decompress_scaling)->DenseThreadRange(1, 6)->UseRealTime();

void
compute_scaling(benchmark::State& state)
{
    // The processor's own scaling, for decompress_scaling: a dependent chain of integer operations per thread (no memory), so
    // what it loses with more threads is the clock (turbo frequencies fall as more cores run) or the core each thread got
    // (performance or efficiency core). Items a second at N threads ÷ (N × at one thread) is the most decompression can reach.
    std::uint64_t value = 0x9E3779B97F4A7C15ULL + static_cast<std::uint64_t>(state.thread_index());
    for (auto _ : state)
    {
        for (int step = 0; step < 4096; ++step)
        {
            value ^= value << 13U;
            value ^= value >> 7U;
            value ^= value << 17U;
        }
        benchmark::DoNotOptimize(value);
    }
    state.SetItemsProcessed(static_cast<std::int64_t>(state.iterations()) * 4096);
}
BENCHMARK(compute_scaling)->DenseThreadRange(1, 6)->UseRealTime();

void
pack_lookup(benchmark::State& state)
{
    // A GUID found among 100 000 entries of a pack (binary search over the records).
    std::vector<std::byte> pack;
    {
        PackWriter writer{pack, {.entry_alignment = 16}};
        const std::array<std::byte, 16> bytes{};
        for (std::uint64_t number = 0; number < 100000; ++number)
        {
            writer.add({.guid = guid(number), .type = asset_type_id<Number>(), .compression = CompressionKind::NONE, .bytes = bytes});
        }
        static_cast<void>(writer.finish());
    }
    const PackView view = *PackView::parse(pack);
    std::mt19937_64 random{4};
    for (auto _ : state)
    {
        std::optional<std::uint32_t> found = view.find({.guid = guid(random() % 100000)});
        benchmark::DoNotOptimize(found);
    }
}
BENCHMARK(pack_lookup);

void
path_normalization(benchmark::State& state)
{
    // A typical cooked path (backslashes, upper case, eight segments) normalized into a buffer.
    std::array<char, MAXIMUM_ASSET_PATH_BYTES> output{};
    const std::string_view valid = "Content\\Worlds\\Island\\Cells\\Cell_0042_0017\\Props\\Rock_Large_03.MESH";
    for (auto _ : state)
    {
        std::expected<std::size_t, PathProblem> length = normalize_path(valid, output);
        benchmark::DoNotOptimize(length);
    }
}
BENCHMARK(path_normalization);

void
read_planning(benchmark::State& state)
{
    // 1 000 ranges of 4 files in random order planned into merged reads.
    std::mt19937_64 random{5};
    std::vector<ReadRange> source(1000);
    for (std::uint32_t index = 0; index < source.size(); ++index)
    {
        source[index] = ReadRange{.offset = random() % (1ULL << 30U), .size = 4096 + random() % 200000, .index = index};
    }
    std::vector<ReadRange> ranges(source.size());
    std::vector<PlannedRead> reads(source.size());
    for (auto _ : state)
    {
        std::ranges::copy(source, ranges.begin());
        std::size_t planned = plan_reads(ranges, {.alignment = 4096}, reads);
        benchmark::DoNotOptimize(planned);
    }
    state.SetItemsProcessed(static_cast<std::int64_t>(state.iterations()) * 1000);
}
BENCHMARK(read_planning);

} // namespace

BENCHMARK_MAIN();
