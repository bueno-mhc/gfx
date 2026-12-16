// Micro benchmarks of the asset manager (Google Benchmark; docs/asset-manager-design.md §12): handle resolution (one
// handle, many handles, sixteen threads, and per-batch percentiles at sixteen threads), requests (deduplicated, new in
// batches), pump() with 100 000 live assets (jobs inline; and the whole pipeline: asynchronous fetches on the IO thread,
// decodes on workers, dependencies, uploads), latency histograms, and the storage layer. Run the optimized build for
// numbers:
//   build/release/benchmarks/assets/gfx_asset_benchmark [--benchmark_repetitions=10] [--benchmark_filter=Resolve]
// The gate (AM10.3): --record-baseline <dir> / --check-baseline <dir> run every benchmark ten times (the medians are judged)
// and write or compare this machine's baseline, <dir>/baseline-<FNV-1a 64 of "processor | operating system">.tsv, recorded
// with the same build and arguments: a median more than 5 % above the baseline's is measured again (--confirmations, 2; the
// best run is judged) and fails the run when it stays above. The design's targets (asset-manager-design.md §12) the micro
// benchmarks measure fail the run too (optimized builds): resolve ≤ 5 ns, p99 at 16 threads ≤ 15 ns, a deduplicated request
// ≤ 200 ns, a new batched one ≤ 1 µs, pump() ≤ 200 µs, metadata ≤ 128 bytes an asset, zstd on six workers ≥ 80 % of six
// times one. --only-when-asked exits 77 unless GFX_RUN_BENCHMARKS=1 (CTest: AssetBenchmark.Gate).
#include <benchmark/benchmark.h>

#include "environment.hpp"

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
    // Each thread on a core of its own: six workers are six cores, not three cores' two logical processors each (thread 0 is
    // Google Benchmark's own: its affinity is given back after).
    const unsigned long long previous = gfx::benchmark_environment::pin_thread_to_performance_core(static_cast<unsigned int>(state.thread_index()));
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
    gfx::benchmark_environment::restore_thread_affinity(previous);
}
BENCHMARK(decompress_scaling)->DenseThreadRange(1, 6)->UseRealTime();

void
compute_scaling(benchmark::State& state)
{
    // The processor's own scaling, for decompress_scaling: a dependent chain of integer operations per thread (no memory), so
    // what it loses with more threads is the clock (turbo frequencies fall as more cores run) or the core each thread got
    // (performance or efficiency core). Items a second at N threads ÷ (N × at one thread) is the most decompression can reach.
    const unsigned long long previous = gfx::benchmark_environment::pin_thread_to_performance_core(static_cast<unsigned int>(state.thread_index()));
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
    gfx::benchmark_environment::restore_thread_affinity(previous);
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

// ================================================================================================= The gate (AM10.3)

namespace gate
{

/// A median above the baseline's by more than this is a regression (the project's 5 %).
constexpr double REGRESSION_TOLERANCE = 0.05;

/// Repetitions of each benchmark when a baseline is recorded or checked (the medians of at least ten runs).
constexpr int GATE_REPETITIONS = 10;

/// Whole runs a recorded baseline is made of: each benchmark's baseline is the median of their medians (one run's medians
/// move by ±3 % with the machine's state: a baseline from one run made the next runs' fail).
constexpr int RECORDED_RUNS = 3;

/// Benchmarks whose time is not what they measure, judged against their targets only (not against the baseline's 5 %): the
/// whole pipeline's pump depends on how many loads other threads complete between pumps (±20 % run to run, measured); the
/// percentiles' and the metadata's single iteration time a setup whose result is a counter.
constexpr std::array UNGATED{
    std::string_view{"pump_pipeline_with_100000_live_assets/iterations:2000/manual_time"},
    std::string_view{"resolve_percentiles_at_sixteen_threads/iterations:1"},
    std::string_view{"metadata_per_asset/iterations:1"},
};

[[nodiscard]] auto
gated(std::string_view name) noexcept -> bool
{
    return !std::ranges::contains(UNGATED, name);
}

/// One benchmark's median over its repetitions: its real time a iteration (in its unit) and its counters.
struct Median
{
    std::string name{};
    double time = 0.0;
    std::string unit{};
    std::map<std::string, double, std::less<>> counters{};
};

/// The console reporter, keeping each benchmark's median (the aggregate "median" of its repetitions).
class MedianReporter final : public benchmark::ConsoleReporter
{
public:
    void ReportRuns(const std::vector<Run>& runs) override
    {
        ConsoleReporter::ReportRuns(runs);
        for (const Run& run : runs)
        {
            if (run.run_type == Run::RT_Aggregate && run.aggregate_name == "median" && run.skipped == benchmark::internal::NotSkipped)
            {
                Median median{.name = run.run_name.str(), .time = run.GetAdjustedRealTime(), .unit = benchmark::GetTimeUnitString(run.time_unit)};
                for (const auto& [name, counter] : run.counters)
                {
                    median.counters.emplace(name, counter.value);
                }
                m_medians.push_back(std::move(median));
            }
        }
    }

    [[nodiscard]] auto medians() const noexcept -> std::span<const Median>
    {
        return m_medians;
    }

    void clear() noexcept
    {
        m_medians.clear();
    }

private:
    std::vector<Median> m_medians{};
};

/// The gate's own options, taken out of the command line before Google Benchmark reads it.
struct Options
{
    std::optional<std::filesystem::path> check_baseline{};
    std::optional<std::filesystem::path> record_baseline{};
    std::uint32_t confirmations = 2;
    bool only_when_asked = false;
};

/// What the numbers were measured on (the baseline's name comes from it).
struct Environment
{
    std::string processor{};
    std::string operating_system{};
    std::string power_scheme{};
    std::string date{};
    std::string build{};

    [[nodiscard]] auto fingerprint() const -> std::string
    {
        return std::format("{} | {}", processor, operating_system);
    }
};

[[nodiscard]] auto
read_text(unsigned long (*reader)(char*, unsigned long) noexcept) -> std::string
{
    std::array<char, 256> text{};
    const unsigned long length = reader(text.data(), static_cast<unsigned long>(text.size()));
    return std::string{text.data(), length};
}

[[nodiscard]] auto
environment() -> Environment
{
    namespace machine = gfx::benchmark_environment;
    return Environment{.processor = read_text(machine::processor_name),
                       .operating_system = read_text(machine::operating_system),
                       .power_scheme = read_text(machine::power_scheme),
                       .date = std::format("{:%Y-%m-%d %H:%M} UTC", std::chrono::floor<std::chrono::minutes>(std::chrono::system_clock::now())),
#if defined(NDEBUG) && GFX_PROFILER_ENABLED
                       .build = "optimized build, profiler compiled in"
#elif defined(NDEBUG)
                       .build = "optimized build, profiler compiled out"
#else
                       .build = "debug build (numbers are not representative)"
#endif
    };
}

/// FNV-1a 64 of @p text, in hexadecimal (a baseline's file name).
[[nodiscard]] auto
fingerprint_hash(std::string_view text) -> std::string
{
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (const char character : text)
    {
        hash ^= static_cast<std::uint8_t>(character);
        hash *= 0x100000001b3ULL;
    }
    return std::format("{:016x}", hash);
}

[[nodiscard]] auto
baseline_path(const std::filesystem::path& directory,
              const Environment& machine) -> std::filesystem::path
{
    return directory / std::format("baseline-{}.tsv", fingerprint_hash(machine.fingerprint()));
}

/// The settings a baseline holds for: the build and the repetitions (the arguments given to Google Benchmark change what is
/// measured, so they are part of it too).
[[nodiscard]] auto
settings_text(const Environment& machine,
              std::span<const std::string> benchmark_arguments) -> std::string
{
    std::string text = std::format("{}; medians of {} repetitions", machine.build, GATE_REPETITIONS);
    for (const std::string& argument : benchmark_arguments)
    {
        text += ' ';
        text += argument;
    }
    return text;
}

struct BaselineRow
{
    std::string name{};
    double time = 0.0;
    std::string unit{};
};

struct Baseline
{
    std::string machine{};
    std::string settings{};
    std::string recorded{};
    std::vector<BaselineRow> rows{};
};

[[nodiscard]] auto
read_baseline(const std::filesystem::path& path) -> std::optional<Baseline>
{
    std::ifstream stream{path};
    if (!stream)
    {
        return std::nullopt;
    }
    Baseline baseline{};
    std::string line;
    while (std::getline(stream, line))
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        std::vector<std::string> fields;
        for (const auto part : std::views::split(line, '\t'))
        {
            fields.emplace_back(part.begin(), part.end());
        }
        if (line.starts_with('#') || fields.size() < 2)
        {
            continue;
        }
        if (fields[0] == "machine")
        {
            baseline.machine = fields[1];
        }
        else if (fields[0] == "settings")
        {
            baseline.settings = fields[1];
        }
        else if (fields[0] == "recorded")
        {
            baseline.recorded = fields[1];
        }
        else if (fields.size() >= 3 && fields[0] != "benchmark")
        {
            BaselineRow row{.name = fields[0], .unit = fields[2]};
            static_cast<void>(std::from_chars(fields[1].data(), fields[1].data() + fields[1].size(), row.time));
            baseline.rows.push_back(std::move(row));
        }
    }
    return baseline;
}

void
write_baseline(const std::filesystem::path& path,
               const Environment& machine,
               const std::string& settings,
               std::span<const Median> medians)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream stream{path, std::ios::binary};
    stream << "# gfx asset manager micro benchmarks baseline (gfx_asset_benchmark --record-baseline): each benchmark's median real "
              "time a iteration\n";
    stream << std::format("machine\t{}\nsettings\t{}\nrecorded\t{} (power scheme {})\nbenchmark\tmedian\tunit\n", machine.fingerprint(), settings,
                          machine.date, machine.power_scheme);
    for (const Median& median : medians)
    {
        stream << std::format("{}\t{:.6g}\t{}\n", median.name, median.time, median.unit);
    }
}

/// The design's targets (asset-manager-design.md §12) that the micro benchmarks measure, checked whatever the baseline:
/// a benchmark's median time (or one of its counters) at most the target.
struct Target
{
    std::string_view benchmark{};
    std::string_view counter{}; ///< Empty: the median time (in the benchmark's unit).
    double maximum = 0.0;
    std::string_view what{};
};

constexpr std::array TARGETS{
    Target{.benchmark = "resolve_one_handle", .maximum = 5.0, .what = "resolve, uncontended (ns)"},
    Target{.benchmark = "resolve_percentiles_at_sixteen_threads/iterations:1", .counter = "p99_ns", .maximum = 15.0, .what = "resolve at 16 threads, p99 (ns)"},
    Target{.benchmark = "request_deduplicated", .maximum = 200.0, .what = "request of a READY asset (ns)"},
    Target{.benchmark = "request_new_batched", .counter = "ns_per_request", .maximum = 1000.0, .what = "new request, batched (ns)"},
    Target{.benchmark = "pump_with_100000_live_assets/manual_time", .maximum = 200.0, .what = "pump() at 100 000 live assets (µs)"},
    Target{.benchmark = "pump_pipeline_with_100000_live_assets/iterations:2000/manual_time", .maximum = 200.0, .what = "pump(), whole pipeline (µs)"},
    Target{.benchmark = "metadata_per_asset/iterations:1", .counter = "bytes_per_asset", .maximum = 128.0, .what = "metadata per asset (bytes)"},
};

/// Decompression scaling to six workers: at least 80 % of six times one worker's throughput.
constexpr double MINIMUM_SCALING = 0.8;

[[nodiscard]] auto
find(std::span<const Median> medians,
     std::string_view name) -> const Median*
{
    const auto found = std::ranges::find(medians, name, &Median::name);
    return found == medians.end() ? nullptr : &*found;
}

/// A target missed: what, and the benchmarks that measure it (measured again before it counts).
struct Miss
{
    std::string message{};
    std::vector<std::string> benchmarks{};
};

/// The targets missed (empty: none; judged in optimized builds only).
[[nodiscard, maybe_unused]] auto
check_targets(std::span<const Median> medians) -> std::vector<Miss>
{
    std::vector<Miss> missed;
    for (const Target& target : TARGETS)
    {
        const Median* median = find(medians, target.benchmark);
        if (median == nullptr)
        {
            continue; // filtered out
        }
        double value = median->time;
        if (!target.counter.empty())
        {
            const auto counter = median->counters.find(target.counter);
            if (counter == median->counters.end())
            {
                missed.push_back({.message = std::format("{}: the counter {} is missing", target.benchmark, target.counter)});
                continue;
            }
            value = counter->second;
        }
        if (value > target.maximum)
        {
            missed.push_back({.message = std::format("{}: {:.4g}, target {:.4g}", target.what, value, target.maximum), .benchmarks = {std::string{target.benchmark}}});
        }
    }
    const Median* one = find(medians, "decompress_scaling/real_time/threads:1");
    const Median* six = find(medians, "decompress_scaling/real_time/threads:6");
    if (one != nullptr && six != nullptr && one->counters.contains("bytes_per_second") && six->counters.contains("bytes_per_second"))
    {
        const double scaling = six->counters.at("bytes_per_second") / (6.0 * one->counters.at("bytes_per_second"));
        if (scaling < MINIMUM_SCALING)
        {
            missed.push_back({.message = std::format("zstd decompression on six workers: {:.1f} % of six times one, target {:.0f} %", 100.0 * scaling,
                                                     100.0 * MINIMUM_SCALING),
                              .benchmarks = {one->name, six->name}});
        }
    }
    return missed;
}

/// A regex matching exactly @p names (Google Benchmark's filter).
[[nodiscard]] auto
filter_of(std::span<const std::string> names) -> std::string
{
    std::string filter = "^(";
    for (std::size_t index = 0; index < names.size(); ++index)
    {
        if (index > 0)
        {
            filter += '|';
        }
        for (const char character : names[index])
        {
            if (std::string_view{"\\^$.|?*+()[]{}"}.find(character) != std::string_view::npos)
            {
                filter += '\\';
            }
            filter += character;
        }
    }
    return filter + ")$";
}

} // namespace gate

} // namespace

auto
main(int argument_count,
     char** argument_values) -> int
{
    // The gate's options out of the command line; the rest is Google Benchmark's.
    gate::Options options;
    std::vector<char*> arguments{argument_values[0]};
    std::vector<std::string> benchmark_arguments;
    for (int index = 1; index < argument_count; ++index)
    {
        const std::string_view argument = argument_values[index];
        const auto value = [&](std::string_view name) -> std::optional<std::string_view> {
            if (index + 1 >= argument_count)
            {
                std::println(std::cerr, "gfx_asset_benchmark: {} needs a value", name);
                return std::nullopt;
            }
            return std::string_view{argument_values[++index]};
        };
        if (argument == "--check-baseline" || argument == "--record-baseline")
        {
            const std::optional<std::string_view> text = value(argument);
            if (!text)
            {
                return 2;
            }
            (argument == "--check-baseline" ? options.check_baseline : options.record_baseline) = std::filesystem::path{std::u8string{text->begin(), text->end()}};
        }
        else if (argument == "--confirmations")
        {
            const std::optional<std::string_view> text = value(argument);
            if (!text || std::from_chars(text->data(), text->data() + text->size(), options.confirmations).ec != std::errc{})
            {
                return 2;
            }
        }
        else if (argument == "--only-when-asked")
        {
            options.only_when_asked = true;
        }
        else
        {
            arguments.push_back(argument_values[index]);
            if (!argument.starts_with("--benchmark_out") && !argument.starts_with("--benchmark_filter") && !argument.starts_with("--benchmark_color"))
            {
                benchmark_arguments.emplace_back(argument);
            }
        }
    }
    if (options.only_when_asked)
    {
        const char* asked = std::getenv("GFX_RUN_BENCHMARKS");
        if (asked == nullptr || std::string_view{asked} != "1")
        {
            std::println("gfx_asset_benchmark: skipped (set GFX_RUN_BENCHMARKS=1 to run the gate)");
            return 77;
        }
    }
    const bool gating = options.check_baseline || options.record_baseline;
    std::string repetitions = std::format("--benchmark_repetitions={}", gate::GATE_REPETITIONS);
    std::string aggregates = "--benchmark_report_aggregates_only=true";
    std::string warm_up = "--benchmark_min_warmup_time=0.2";
    unsigned int cores = 0;
    if (gating)
    {
        // The medians of ten runs (the prompt's gate), each benchmark warmed up first; asked repetitions are replaced. On the
        // performance cores at high priority: a thread placed on an efficiency core from one run to the next moves a
        // nanosecond benchmark's median by 10 % (measured).
        std::erase_if(arguments, [](char* argument) {
            return std::string_view{argument}.starts_with("--benchmark_repetitions") || std::string_view{argument}.starts_with("--benchmark_min_warmup_time");
        });
        std::erase_if(benchmark_arguments, [](const std::string& argument) {
            return argument.starts_with("--benchmark_repetitions") || argument.starts_with("--benchmark_min_warmup_time");
        });
        arguments.push_back(repetitions.data());
        arguments.push_back(aggregates.data());
        arguments.push_back(warm_up.data());
        cores = gfx::benchmark_environment::prefer_performance_cores();
        std::println("gating on {} logical processors (the fastest cores), high priority", cores);
    }
    int count = static_cast<int>(arguments.size());
    arguments.push_back(nullptr);
    benchmark::Initialize(&count, arguments.data());
    if (benchmark::ReportUnrecognizedArguments(count, arguments.data()))
    {
        return 2;
    }
    gate::MedianReporter reporter;
    benchmark::RunSpecifiedBenchmarks(&reporter);
    if (!gating)
    {
        benchmark::Shutdown();
        return 0;
    }
    std::vector<gate::Median> medians{reporter.medians().begin(), reporter.medians().end()};
    if (options.record_baseline)
    {
        // A baseline: each benchmark's median over RECORDED_RUNS whole runs (its time and its counters).
        std::vector<std::vector<gate::Median>> runs{medians};
        for (int run = 1; run < gate::RECORDED_RUNS; ++run)
        {
            std::println("recording: run {} of {}", run + 1, gate::RECORDED_RUNS);
            reporter.clear();
            benchmark::RunSpecifiedBenchmarks(&reporter);
            runs.emplace_back(reporter.medians().begin(), reporter.medians().end());
        }
        for (gate::Median& median : medians)
        {
            std::vector<double> times;
            for (const std::vector<gate::Median>& run : runs)
            {
                if (const gate::Median* found = gate::find(run, median.name))
                {
                    times.push_back(found->time);
                }
            }
            std::ranges::sort(times);
            median.time = times[times.size() / 2];
        }
    }

    // The baseline (when asked, recorded with these settings) and the design's targets (optimized builds only: a debug build's
    // numbers say nothing about them). Benchmarks more than 5 % above the baseline, or in a missed target, are measured again
    // (--confirmations times); each one's best run is judged.
    const gate::Environment machine = gate::environment();
    const std::string settings = gate::settings_text(machine, benchmark_arguments) + std::format(", {} logical processors", cores);
    int exit_code = 0;
    if (options.record_baseline)
    {
        const std::filesystem::path path = gate::baseline_path(*options.record_baseline, machine);
        gate::write_baseline(path, machine, settings, medians);
        std::println("baseline written: {} ({})", path.string(), machine.fingerprint());
    }
    std::optional<gate::Baseline> baseline;
    std::filesystem::path baseline_file;
    if (options.check_baseline)
    {
        baseline_file = gate::baseline_path(*options.check_baseline, machine);
        baseline = gate::read_baseline(baseline_file);
        if (!baseline)
        {
            std::println("no baseline for this machine ({}: {}); record one with --record-baseline", baseline_file.string(), machine.fingerprint());
        }
        else if (baseline->settings != settings)
        {
            std::println("the baseline was recorded with other settings ({}; now {}): not compared", baseline->settings, settings);
            baseline.reset();
        }
    }
    const auto regressed = [&](const gate::Median& median) -> bool {
        if (!baseline || !gate::gated(median.name))
        {
            return false;
        }
        const auto row = std::ranges::find(baseline->rows, median.name, &gate::BaselineRow::name);
        return row != baseline->rows.end() && row->time > 0.0 && row->unit == median.unit
               && median.time > row->time * (1.0 + gate::REGRESSION_TOLERANCE);
    };
    const auto suspects_now = [&]() -> std::vector<std::string> {
        std::vector<std::string> names;
        for (const gate::Median& median : medians)
        {
            if (regressed(median))
            {
                names.push_back(median.name);
            }
        }
#if defined(NDEBUG)
        for (const gate::Miss& miss : gate::check_targets(medians))
        {
            for (const std::string& name : miss.benchmarks)
            {
                if (!std::ranges::contains(names, name))
                {
                    names.push_back(name);
                }
            }
        }
#endif
        return names;
    };
    std::vector<std::string> suspects = suspects_now();
    for (std::uint32_t confirmation = 0; confirmation < options.confirmations && !suspects.empty(); ++confirmation)
    {
        std::println("measuring again ({} of {}): {}", confirmation + 1, options.confirmations, gate::filter_of(suspects));
        reporter.clear();
        benchmark::RunSpecifiedBenchmarks(&reporter, gate::filter_of(suspects));
        for (const gate::Median& again : reporter.medians())
        {
            const auto kept = std::ranges::find(medians, again.name, &gate::Median::name);
            if (kept != medians.end() && again.time < kept->time)
            {
                *kept = again;
            }
        }
        suspects = suspects_now();
    }
    if (baseline)
    {
        std::println("\nAgainst the baseline of {} ({}):", baseline->recorded, baseline_file.string());
        std::uint32_t regressions = 0;
        for (const gate::Median& median : medians)
        {
            const auto row = std::ranges::find(baseline->rows, median.name, &gate::BaselineRow::name);
            if (row == baseline->rows.end())
            {
                std::println("  {:<72} {:>10.4g} {:<3} (not in the baseline)", median.name, median.time, median.unit);
                continue;
            }
            const double change = row->time > 0.0 ? median.time / row->time - 1.0 : 0.0;
            const bool failed = regressed(median);
            regressions += failed ? 1U : 0U;
            std::println("  {:<72} {:>10.4g} {:<3} baseline {:>10.4g} {:+6.1f} %{}", median.name, median.time, median.unit, row->time, 100.0 * change,
                         !gate::gated(median.name) ? "  (its target only)" : failed ? "  REGRESSION" : "");
        }
        if (regressions > 0)
        {
            std::println(std::cerr, "gfx_asset_benchmark: {} benchmark(s) regressed more than {:.0f} % against the baseline", regressions,
                         100.0 * gate::REGRESSION_TOLERANCE);
            exit_code = 1;
        }
    }
#if defined(NDEBUG)
    for (const gate::Miss& miss : gate::check_targets(medians))
    {
        std::println(std::cerr, "gfx_asset_benchmark: target missed — {}", miss.message);
        exit_code = 1;
    }
#else
    std::println("the design's targets are judged in optimized builds only");
#endif
    benchmark::Shutdown();
    return exit_code;
}
