// Virtualized geometry measured (AM7.4; docs/asset-manager-design.md §8 "Measured in AM7", results in docs/PERFORMANCE.md):
// a closed, bumpy torus of --triangles triangles is cooked with meshoptimizer's codecs and with DGF, with zstd, LZ4 and no
// compression, with 4- and 8-wide hierarchies, then:
//   1. the cooked sizes: the graph (the head without its root pages) in bytes per cluster, section by section, and its share
//      of the file; the page data in bytes per triangle; DGF's coverage (clusters in blocks, clusters through the fallback);
//   2. page decoding (read_geometry_page(): checksum, decompression, decoding into the GPU layout) of every page, per
//      configuration, in decoded bytes and triangles per second;
//   3. the graph's verification (GeometryView::parse()), its XXH3 and its copy into staging, in bytes per second, and, for
//      meshes from 1/64 of the size to the whole, the time parse() takes for the head of each: whether a single graph per
//      geometry stays cheap enough (no chunked graph);
//   4. request → first coarse mesh from a pack on disk, read around the operating system's cache: the head read through the
//      virtual filesystem, parsed, added to a GeometryPageProvider over a simulated GPU and its first update (root pages
//      decoded and uploaded, the page table's copy written): what a frame waits for until it can draw the coarse mesh;
//   5. the graph-first layout (the head holds the root pages: one read) against an interleaved one (the graph, then the root
//      pages from the page data: two dependent reads), as unbuffered reads of the pack;
//   6. the CPU traversal (select_geometry_clusters()) of 4- and 8-wide hierarchies from views near to far, every page
//      resident: per node visited and per million clusters selected.
// The GPU traversal's 4- against 8-wide timing is GeometryGpuMeasurementTest (gfx_geometry_gpu_tests).
//
// Usage: gfx_geometry_benchmark [--triangles <n>] [--repetitions <n>] [--threads <n>] [--directory <dir>]
// Numbers come from the optimized build (python build.py --build-type Release, or the profile build).

import std;
import gfx.core.jobs;
import gfx.assets.import;

namespace
{

using namespace gfx;
using namespace gfx::assets;
using namespace gfx::assets::literals;

/// Where timed loops leave their results (so that the optimizer keeps them).
std::atomic<std::uint64_t> g_sink{0};

/// The program's options.
struct Options
{
    std::uint64_t triangles = 1'000'000;         ///< Triangles of the largest mesh.
    std::uint32_t repetitions = 9;               ///< Runs of each timed measurement (the median is reported).
    std::uint32_t threads = std::max(1U, std::thread::hardware_concurrency());
    std::filesystem::path directory = "gfx_geometry_benchmark_data"; ///< Where the pack is written (and deleted after).
};

/// Parses the command line: std::nullopt (and a message) when it cannot.
auto
parse_options(std::span<char*> arguments) -> std::optional<Options>
{
    Options options;
    for (std::size_t index = 1; index < arguments.size(); ++index)
    {
        // Every option takes one value.
        const std::string_view name = arguments[index];
        if (index + 1 >= arguments.size())
        {
            std::cerr << std::format("{} needs a value\n", name);
            return std::nullopt;
        }
        const std::string_view value = arguments[++index];
        std::uint64_t number = 0;
        const bool numeric = std::from_chars(value.data(), value.data() + value.size(), number).ec == std::errc{};
        if (name == "--triangles" && numeric && number >= 1000)
        {
            options.triangles = number;
        }
        else if (name == "--repetitions" && numeric && number >= 1)
        {
            options.repetitions = static_cast<std::uint32_t>(number);
        }
        else if (name == "--threads" && numeric && number >= 1)
        {
            options.threads = static_cast<std::uint32_t>(number);
        }
        else if (name == "--directory")
        {
            options.directory = std::filesystem::path{std::u8string{value.begin(), value.end()}};
        }
        else
        {
            std::cerr << std::format("unknown option or value: {} {}\n", name, value);
            return std::nullopt;
        }
    }
    return options;
}

/// Seconds since @p start.
auto
seconds_since(std::chrono::steady_clock::time_point start) -> double
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

/// The median of @p values (sorted in place).
auto
median(std::vector<double>& values) -> double
{
    std::ranges::sort(values);
    return values.empty() ? 0.0 : values[values.size() / 2];
}

/// The median time of @p repetitions runs of @p work, in seconds.
template<class Work>
auto
timed(std::uint32_t repetitions,
      Work&& work) -> double
{
    std::vector<double> times;
    for (std::uint32_t run = 0; run < repetitions; ++run)
    {
        const auto start = std::chrono::steady_clock::now();
        work();
        times.push_back(seconds_since(start));
    }
    return median(times);
}

/// A mesh to cook.
struct SourceMesh
{
    std::vector<std::array<float, 3>> positions{};
    std::vector<std::array<float, 3>> normals{};
    std::vector<std::array<float, 2>> uvs{};
    std::vector<std::uint32_t> indices{};
};

/// A torus around Y (major radius 1) of about @p triangles triangles whose tube's radius (0.35) is displaced by waves of several
/// frequencies: a closed, curved surface with detail at every scale, its texture seams duplicating positions.
auto
bumpy_torus(std::uint64_t triangles) -> SourceMesh
{
    // around × tube quads, tube = around / 2: 2 × around × tube = around² triangles.
    const auto around = static_cast<std::uint32_t>(std::max(16.0, std::round(std::sqrt(static_cast<double>(triangles)))));
    const std::uint32_t tube = std::max(8U, around / 2);
    constexpr float TAU = 6.283185307179586F;
    SourceMesh mesh;
    mesh.positions.reserve(std::size_t{around + 1} * (tube + 1));
    mesh.normals.reserve(mesh.positions.capacity());
    mesh.uvs.reserve(mesh.positions.capacity());
    for (std::uint32_t i = 0; i <= around; ++i)
    {
        const float u = static_cast<float>(i % around) / static_cast<float>(around) * TAU;
        for (std::uint32_t j = 0; j <= tube; ++j)
        {
            // The same angles (i % around, j % tube) on both sides of a seam: identical positions.
            const float v = static_cast<float>(j % tube) / static_cast<float>(tube) * TAU;
            const float minor = 0.35F * (1.0F + 0.08F * std::sin(13.0F * u) * std::sin(7.0F * v) + 0.03F * std::sin(41.0F * u + 3.0F * v) * std::cos(29.0F * v) +
                                         0.01F * std::sin(151.0F * u) * std::sin(97.0F * v));
            const std::array<float, 3> normal{std::cos(u) * std::cos(v), std::sin(v), std::sin(u) * std::cos(v)};
            mesh.positions.push_back({std::cos(u) + normal[0] * minor, normal[1] * minor, std::sin(u) + normal[2] * minor});
            mesh.normals.push_back(normal);
            mesh.uvs.push_back({static_cast<float>(i) / static_cast<float>(around), static_cast<float>(j) / static_cast<float>(tube)});
        }
    }
    mesh.indices.reserve(std::size_t{around} * tube * 6);
    for (std::uint32_t i = 0; i < around; ++i)
    {
        for (std::uint32_t j = 0; j < tube; ++j)
        {
            const std::uint32_t a = i * (tube + 1) + j;
            const std::uint32_t b = (i + 1) * (tube + 1) + j;
            mesh.indices.insert(mesh.indices.end(), {a, a + 1, b, b, a + 1, b + 1});
        }
    }
    return mesh;
}

/// The page data's pack entry of the cooked geometries.
constexpr AssetKey PAGES_KEY{.guid = "6d0f3c2e-41a7-4b89-9e15-7a3c2d81f004"_guid, .variant = 0};

/// The head's pack entry.
constexpr AssetKey HEAD_KEY{.guid = "6d0f3c2e-41a7-4b89-9e15-7a3c2d81f003"_guid, .variant = 0};

/// A cooked configuration.
struct Cooked
{
    std::string name{};
    GeometryCookSettings settings{};
    GeometryCookStatistics statistics{};
    double cook_seconds = 0.0;
    std::vector<std::byte> head{};
    std::vector<std::byte> pages{};
    GeometryView view{};
};

/// @p mesh cooked with @p settings on @p scheduler (named @p name).
auto
cook(std::string name,
     const SourceMesh& mesh,
     const GeometryCookSettings& settings,
     JobScheduler& scheduler) -> std::unique_ptr<Cooked>
{
    auto cooked = std::make_unique<Cooked>();
    cooked->name = std::move(name);
    cooked->settings = settings;
    const std::array sources{GeometryMeshSource{.positions = mesh.positions, .normals = mesh.normals, .uvs = mesh.uvs, .indices = mesh.indices}};
    const auto start = std::chrono::steady_clock::now();
    std::expected<CookedGeometry, ImportError> result = cook_geometry(sources, settings, PAGES_KEY, &scheduler, &cooked->statistics);
    cooked->cook_seconds = seconds_since(start);
    if (!result)
    {
        throw std::runtime_error{std::format("cooking {} failed: {}", cooked->name, result.error().message)};
    }
    cooked->head = std::move(result->head);
    cooked->pages = std::move(result->pages);
    std::expected<GeometryView, AssetError> view = GeometryView::parse(cooked->head);
    if (!view)
    {
        throw std::runtime_error{std::format("{}: the head does not parse: {}", cooked->name, view.error().message)};
    }
    cooked->view = *view;
    return cooked;
}

/// Bytes of section @p section of @p view's head.
auto
section_bytes(const GeometryView& view,
              GeometrySection section) -> double
{
    return static_cast<double>(view.section(section).second);
}

/// Prints the cooked sizes of @p cooked (measurement 1).
void
print_sizes(std::span<const Cooked* const> cooked)
{
    std::cout << "\n## 1. Cooked sizes\n\n"
              << "| configuration | cook s | clusters | groups | nodes | pages (root) | graph B/cluster | nodes | groups | clusters | pages | "
                 "head KiB | graph share | page data B/triangle | DGF clusters (fallback) |\n"
              << "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|\n";
    for (const Cooked* entry : cooked)
    {
        // The graph: every section but the root pages' bytes.
        const GeometryView& view = entry->view;
        const double clusters = view.cluster_count();
        const double root_bytes = section_bytes(view, GeometrySection::ROOT_PAGES);
        const double graph = static_cast<double>(entry->head.size()) - root_bytes;
        const double file = static_cast<double>(entry->head.size() + entry->pages.size());
        const GeometryCookStatistics& statistics = entry->statistics;
        std::cout << std::format("| {} | {:.2f} | {} | {} | {} | {} ({}) | {:.1f} | {:.1f} | {:.1f} | {:.1f} | {:.1f} | {:.0f} | {:.2f} % | {:.2f} | {} |\n", entry->name,
                                 entry->cook_seconds, view.cluster_count(), view.group_count(), view.node_count(), view.page_count(), view.root_page_count(),
                                 graph / clusters, section_bytes(view, GeometrySection::NODES) / clusters, section_bytes(view, GeometrySection::GROUPS) / clusters,
                                 section_bytes(view, GeometrySection::CLUSTERS) / clusters,
                                 (section_bytes(view, GeometrySection::PAGES) + section_bytes(view, GeometrySection::PAGE_DEPENDENCIES)) / clusters,
                                 static_cast<double>(entry->head.size()) / 1024.0, 100.0 * graph / file,
                                 static_cast<double>(statistics.stored_bytes) / static_cast<double>(statistics.triangles),
                                 entry->settings.codec == GeometryCodec::DGF ? std::format("{} ({})", statistics.dgf_clusters, statistics.dgf_fallback_clusters) : "-");
    }
}

/// The stored bytes of page @p page of @p cooked (root pages from its head).
auto
stored_page(const Cooked& cooked,
            std::uint32_t page) -> std::span<const std::byte>
{
    if (page < cooked.view.root_page_count())
    {
        return cooked.view.root_page(page);
    }
    const GeometryPage record = cooked.view.page(page);
    return std::span<const std::byte>{cooked.pages}.subspan(static_cast<std::size_t>(record.offset), record.stored);
}

/// Prints how fast every page of @p cooked decodes (measurement 2).
void
print_decoding(std::span<const Cooked* const> cooked,
               const Options& options)
{
    std::cout << "\n## 2. Page decoding (checksum, decompression, decoding; one thread)\n\n"
              << "| configuration | stored MiB | decoded MiB | ms | decoded GiB/s | stored MiB/s | M triangles/s |\n"
              << "|---|---:|---:|---:|---:|---:|---:|\n";
    for (const Cooked* entry : cooked)
    {
        // Every page decoded once per run into one buffer (what a loading worker does).
        const GeometryView& view = entry->view;
        std::vector<std::byte> decoded(view.page_bytes());
        std::vector<std::byte> scratch(view.scratch_bytes());
        std::uint64_t stored = 0;
        std::uint64_t bytes = 0;
        for (std::uint32_t page = 0; page < view.page_count(); ++page)
        {
            stored += stored_page(*entry, page).size();
            bytes += view.page(page).decoded;
        }
        bool failed = false;
        const double seconds = timed(options.repetitions, [&]
        {
            for (std::uint32_t page = 0; page < view.page_count(); ++page)
            {
                const std::span<std::byte> destination = std::span{decoded}.first(view.page(page).decoded);
                failed |= read_geometry_page(view, page, stored_page(*entry, page), destination, scratch) != AssetErrorCode::NONE;
            }
        });
        if (failed)
        {
            throw std::runtime_error{std::format("{}: a page did not decode", entry->name)};
        }
        constexpr double MIB = 1024.0 * 1024.0;
        std::cout << std::format("| {} | {:.2f} | {:.2f} | {:.2f} | {:.2f} | {:.0f} | {:.1f} |\n", entry->name, static_cast<double>(stored) / MIB,
                                 static_cast<double>(bytes) / MIB, seconds * 1000.0, static_cast<double>(bytes) / seconds / (1024.0 * MIB),
                                 static_cast<double>(stored) / seconds / MIB, static_cast<double>(entry->statistics.cluster_triangles) / seconds / 1e6);
    }
}

/// Prints the graph's verification, hashing and copy speeds, and parse() against the head's size (measurement 3).
void
print_graph(std::span<const Cooked* const> sizes,
            const Options& options)
{
    std::cout << "\n## 3. The graph: verification, hashing, copy; one graph per geometry against its size\n\n"
              << "| source triangles | head KiB | graph KiB | parse() ms | parse() GiB/s | XXH3 GiB/s | copy GiB/s |\n"
              << "|---:|---:|---:|---:|---:|---:|---:|\n";
    for (const Cooked* entry : sizes)
    {
        // A run repeats each operation over about 64 MiB of heads (heads of small meshes parse in microseconds); the median
        // run divided by its repeats.
        const std::span<const std::byte> head = entry->head;
        const auto repeats = static_cast<std::uint32_t>(std::clamp<std::size_t>((64U << 20U) / head.size(), 1, 100'000));
        const std::uint32_t runs = options.repetitions;
        std::uint64_t sink = 0;
        const auto repeated = [&](auto&& work)
        {
            return timed(runs, [&]
            {
                for (std::uint32_t repeat = 0; repeat < repeats; ++repeat)
                {
                    work();
                }
            }) / repeats;
        };
        const double parse = repeated([&] { sink += GeometryView::parse(head).has_value() ? 1U : 0U; });
        const double hash = repeated([&] { sink += xxh3_64(head); });
        std::vector<std::byte> staging(head.size());
        const double copy = repeated([&]
        {
            std::memcpy(staging.data(), head.data(), head.size());
            sink += static_cast<std::uint64_t>(staging[staging.size() / 2]);
        });
        constexpr double GIB = 1024.0 * 1024.0 * 1024.0;
        const auto bytes = static_cast<double>(head.size());
        const double graph = bytes - section_bytes(entry->view, GeometrySection::ROOT_PAGES);
        std::cout << std::format("| {} | {:.0f} | {:.0f} | {:.3f} | {:.2f} | {:.2f} | {:.2f} |\n", entry->statistics.triangles, bytes / 1024.0, graph / 1024.0,
                                 parse * 1000.0, bytes / parse / GIB, bytes / hash / GIB, bytes / copy / GIB);
        g_sink.store(sink, std::memory_order_relaxed);
    }
}

/// Writes @p cooked's head and page data (both uncompressed, as the provider reads page data) into a pack at @p path.
void
write_pack(const std::filesystem::path& path,
           const Cooked& cooked)
{
    PackWriter writer{path};
    writer.add(PackEntryDescription{.guid = HEAD_KEY.guid,
                                    .type = AssetTypeId::from_name(GEOMETRY_ASSET_TYPE_NAME),
                                    .version = GEOMETRY_FORMAT_VERSION,
                                    .compression = CompressionKind::NONE,
                                    .bytes = cooked.head});
    writer.add(PackEntryDescription{.guid = PAGES_KEY.guid,
                                    .type = AssetTypeId::from_name(GEOMETRY_PAGES_TYPE_NAME),
                                    .version = GEOMETRY_FORMAT_VERSION,
                                    .compression = CompressionKind::NONE,
                                    .bytes = cooked.pages});
    static_cast<void>(writer.finish());
}

/// UTF-8 text of @p path.
auto
utf8(const std::filesystem::path& path) -> std::string
{
    const std::u8string text = path.generic_u8string();
    return std::string{text.begin(), text.end()};
}

/// Prints request → first coarse mesh from a pack on disk (measurement 4) and the two layouts' reads (measurement 5).
void
print_loading(const Cooked& cooked,
              const Options& options)
{
    // The pack, mounted for unbuffered reads (every read reaches the device).
    std::filesystem::create_directories(options.directory);
    const std::filesystem::path path = options.directory / "geometry_benchmark.gfxpack";
    write_pack(path, cooked);
    {
        ThreadPoolIoBackend io{2};
        VirtualFilesystem filesystem{io};
        if (!filesystem.mount({.path = utf8(path), .access = MountAccess::READ, .unbuffered = true}))
        {
            throw std::runtime_error{"cannot mount the pack"};
        }
        const std::optional<VirtualEntry> head_entry = filesystem.find(HEAD_KEY);
        const std::optional<VirtualEntry> pages_entry = filesystem.find(PAGES_KEY);
        if (!head_entry || !pages_entry)
        {
            throw std::runtime_error{"the pack's entries are missing"};
        }

        // Measurement 4: read, parse, add, first update; a provider made before each run (not timed).
        std::vector<double> reads;
        std::vector<double> parses;
        std::vector<double> firsts;
        std::vector<double> totals;
        ReadScratch scratch;
        std::vector<std::byte> head(static_cast<std::size_t>(head_entry->size));
        for (std::uint32_t run = 0; run < options.repetitions; ++run)
        {
            SimulatedGpuSink sink{SimulatedGpuSinkDescription{.staging_bytes_per_frame = 64ULL * 1024ULL * 1024ULL, .frames_in_flight = 2}};
            GeometryPageProvider provider{{.filesystem = &filesystem,
                                           .sink = &sink,
                                           .slot_bytes = cooked.view.page_bytes(),
                                           .slots = cooked.view.root_page_count() + 64,
                                           .maximum_geometries = 4,
                                           .page_table_entries = cooked.view.page_count() + 64}};
            const auto start = std::chrono::steady_clock::now();
            if (filesystem.read(*head_entry, scratch, head) != AssetErrorCode::NONE)
            {
                throw std::runtime_error{"the head cannot be read"};
            }
            const double read = seconds_since(start);
            const std::expected<GeometryView, AssetError> view = GeometryView::parse(head);
            const double parsed = seconds_since(start);
            if (!view)
            {
                throw std::runtime_error{"the head read does not parse"};
            }
            const std::expected<GeometryHandle, AssetError> handle = provider.add_geometry(*view);
            if (!handle)
            {
                throw std::runtime_error{std::format("the provider refused the geometry: {}", handle.error().message)};
            }
            provider.update(1);
            const double total = seconds_since(start);
            if (provider.page_state(*handle, 0) != GeometryPageState::RESIDENT)
            {
                throw std::runtime_error{"the root pages are not resident after the first update"};
            }
            reads.push_back(read);
            parses.push_back(parsed - read);
            firsts.push_back(total - parsed);
            totals.push_back(total);
        }
        std::cout << std::format("\n## 4. Request → first coarse mesh (a pack on disk, unbuffered; {} root pages, head {:.0f} KiB)\n\n", cooked.view.root_page_count(),
                                 static_cast<double>(head.size()) / 1024.0)
                  << "| head read ms | head read MiB/s | parse() ms | add + first update ms (root pages decoded, uploaded, page table written) | total ms |\n"
                  << "|---:|---:|---:|---:|---:|\n"
                  << std::format("| {:.3f} | {:.0f} | {:.3f} | {:.3f} | {:.3f} |\n", median(reads) * 1000.0,
                                 static_cast<double>(head.size()) / median(reads) / (1024.0 * 1024.0), median(parses) * 1000.0, median(firsts) * 1000.0,
                                 median(totals) * 1000.0);

        // Measurement 5: the head (graph + root pages) in one read, against the graph then the root pages from the page data.
        const std::optional<StoredRange> head_range = filesystem.stored_range(*head_entry);
        const std::optional<StoredRange> pages_range = filesystem.stored_range(*pages_entry);
        if (!head_range || !pages_range)
        {
            throw std::runtime_error{"no stored ranges"};
        }
        const std::uint64_t alignment = std::max<std::uint32_t>(head_range->alignment, 1);
        const auto aligned_read = [&](std::uint64_t first, std::uint64_t bytes, AlignedBuffer& buffer)
        {
            const std::uint64_t start = first / alignment * alignment;
            const std::uint64_t end = (first + bytes + alignment - 1) / alignment * alignment;
            if (!io.read(head_range->file, start, buffer.bytes().first(static_cast<std::size_t>(end - start))))
            {
                throw std::runtime_error{"an unbuffered read failed"};
            }
        };
        const std::uint64_t head_bytes = head_range->end - head_range->first;
        const auto root_bytes = static_cast<std::uint64_t>(section_bytes(cooked.view, GeometrySection::ROOT_PAGES));
        AlignedBuffer buffer{static_cast<std::size_t>(head_bytes + 2 * alignment), static_cast<std::size_t>(alignment)};
        std::vector<double> one;
        std::vector<double> two;
        for (std::uint32_t run = 0; run < options.repetitions * 4; ++run)
        {
            // Alternated, so that the device's state favors neither.
            auto start = std::chrono::steady_clock::now();
            aligned_read(head_range->first, head_bytes, buffer);
            one.push_back(seconds_since(start));
            start = std::chrono::steady_clock::now();
            aligned_read(head_range->first, head_bytes - root_bytes, buffer);
            aligned_read(pages_range->first, root_bytes, buffer);
            two.push_back(seconds_since(start));
        }
        std::cout << std::format("\n## 5. Graph first (one read of {:.0f} KiB) against interleaved (the graph, {:.0f} KiB, then the root pages, {:.0f} KiB)\n\n",
                                 static_cast<double>(head_bytes) / 1024.0, static_cast<double>(head_bytes - root_bytes) / 1024.0,
                                 static_cast<double>(root_bytes) / 1024.0)
                  << "| layout | median ms |\n|---|---:|\n"
                  << std::format("| graph first: one read | {:.3f} |\n| interleaved: two dependent reads | {:.3f} |\n", median(one) * 1000.0, median(two) * 1000.0);
    }
    std::error_code ignored;
    std::filesystem::remove_all(options.directory, ignored);
}

/// The views of the traversal measurement: around the torus, from inside its tube's reach to far away.
auto
traversal_views(std::uint32_t count) -> std::vector<GeometryLodView>
{
    std::vector<GeometryLodView> views;
    std::mt19937 generator{2026U};
    std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
    for (std::uint32_t index = 0; index < count; ++index)
    {
        // A direction, a distance between 0.5 and 40 (log-uniform).
        std::array<float, 3> direction{unit(generator), unit(generator), unit(generator)};
        const float length = std::max(1e-3F, std::hypot(direction[0], direction[1], direction[2]));
        const float distance = 0.5F * std::pow(80.0F, static_cast<float>(index) / static_cast<float>(count));
        views.push_back(GeometryLodView{.camera = {direction[0] / length * distance, direction[1] / length * distance, direction[2] / length * distance},
                                        .lod_scale = geometry_lod_scale(1.5F, 1080.0F, 1.0F),
                                        .near_distance = 0.01F});
    }
    return views;
}

/// Prints the CPU traversal of each of @p widths' cooked geometries (measurement 6).
void
print_traversal(std::span<const Cooked* const> widths,
                const Options& options)
{
    std::cout << "\n## 6. CPU traversal (select_geometry_clusters(), every page resident, 1 px on 1080 lines; one thread)\n\n"
              << "| hierarchy | depth | nodes | views | nodes visited / view | groups tested / view | clusters / view | µs / view | ns / node visited | ms / M clusters selected |\n"
              << "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|\n";
    const std::vector<GeometryLodView> views = traversal_views(256);
    for (const Cooked* entry : widths)
    {
        // Every view once per run; the counts from the first run.
        std::vector<std::uint32_t> clusters;
        clusters.reserve(entry->view.cluster_count());
        GeometryTraversalStatistics total{};
        for (const GeometryLodView& view : views)
        {
            GeometryTraversalStatistics counted{};
            clusters.clear();
            select_geometry_clusters(entry->view, 0, view, {}, clusters, &counted);
            total.nodes += counted.nodes;
            total.groups += counted.groups;
            total.clusters += counted.clusters;
        }
        const double seconds = timed(options.repetitions, [&]
        {
            for (const GeometryLodView& view : views)
            {
                clusters.clear();
                select_geometry_clusters(entry->view, 0, view, {}, clusters);
            }
        });
        const double count = static_cast<double>(views.size());
        std::cout << std::format("| {}-wide | {} | {} | {} | {:.0f} | {:.0f} | {:.0f} | {:.1f} | {:.2f} | {:.2f} |\n", entry->view.hierarchy_width(),
                                 entry->view.hierarchy_depth(), entry->view.node_count(), views.size(), total.nodes / count, total.groups / count,
                                 total.clusters / count, seconds / count * 1e6, seconds / total.nodes * 1e9, seconds / total.clusters * 1e9);
    }
}

} // namespace

auto
main(int argc,
     char** argv) -> int
{
    const std::optional<Options> options = parse_options(std::span{argv, static_cast<std::size_t>(argc)});
    if (!options)
    {
        std::cerr << "usage: gfx_geometry_benchmark [--triangles <n>] [--repetitions <n>] [--threads <n>] [--directory <dir>]\n";
        return 2;
    }
    try
    {
        // The meshes: the largest, then smaller ones for the graph's size measurement.
        ThreadJobScheduler scheduler{options->threads};
        const SourceMesh mesh = bumpy_torus(options->triangles);
        std::cout << std::format("# Virtualized geometry: {} triangles, {} vertices, {} threads\n", mesh.indices.size() / 3, mesh.positions.size(),
                                 options->threads);

        // Measurement 1: the configurations.
        const GeometryCookSettings meshopt{};
        std::vector<std::unique_ptr<Cooked>> cooked;
        cooked.push_back(cook("meshopt + zstd, 4-wide", mesh, meshopt, scheduler));
        cooked.push_back(cook("meshopt + LZ4, 4-wide", mesh, GeometryCookSettings{.compression = CompressionKind::LZ4, .compression_level = 0}, scheduler));
        cooked.push_back(cook("meshopt, stored, 4-wide", mesh, GeometryCookSettings{.compression = CompressionKind::NONE}, scheduler));
        cooked.push_back(cook("DGF + zstd, 4-wide", mesh, GeometryCookSettings{.codec = GeometryCodec::DGF}, scheduler));
        cooked.push_back(cook("DGF, stored, 4-wide", mesh, GeometryCookSettings{.compression = CompressionKind::NONE, .codec = GeometryCodec::DGF}, scheduler));
        cooked.push_back(cook("meshopt + zstd, 8-wide", mesh, GeometryCookSettings{.hierarchy_width = 8}, scheduler));
        cooked.push_back(cook("meshopt + zstd, 2-wide", mesh, GeometryCookSettings{.hierarchy_width = 2}, scheduler));
        std::vector<const Cooked*> all;
        for (const std::unique_ptr<Cooked>& entry : cooked)
        {
            all.push_back(entry.get());
        }
        print_sizes(all);
        print_decoding(std::span{all}.first(5), *options);

        // Measurement 3: the graph of meshes 1/64, 1/16, 1/4 of the size and whole.
        std::vector<std::unique_ptr<Cooked>> smaller;
        std::vector<const Cooked*> sizes;
        for (const std::uint64_t divisor : {64U, 16U, 4U})
        {
            smaller.push_back(cook("smaller", bumpy_torus(options->triangles / divisor), meshopt, scheduler));
            sizes.push_back(smaller.back().get());
        }
        sizes.push_back(all.front());
        print_graph(sizes, *options);

        // Measurements 4 and 5 (the default configuration), 6.
        print_loading(*all.front(), *options);
        const std::array widths{all[6], all[0], all[5]};
        print_traversal(widths, *options);
    }
    catch (const std::exception& error)
    {
        std::cerr << "gfx_geometry_benchmark: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
