// Virtual-texture tile and virtualized-geometry page latency at a paced frame rate (AM10.2; docs/asset-manager-design.md §12
// "VT tile / geometry page latency at 60 Hz: p50 ≤ 3, p99 ≤ 8 frames", results in docs/PERFORMANCE.md):
//   content, cooked once into --directory (kept while its stamp matches the options):
//     - a virtual texture of --texture-size² texels (a ground's colors, BC1, tiles of 128) laid on a square of the ground,
//       --texel-meters a texel;
//     - one virtualized geometry of four meshes (bumpy tori of --triangles triangles each, different waves), instanced on a
//       grid over the same square, every --spacing meters, scaled by --scale;
//   then, per scenario, from packs mounted for unbuffered reads (every read reaches the device), a VirtualTextureProvider and a
//   GeometryPageProvider over one sink — a simulated GPU (copies complete two frames later) or, with --device <index>, a
//   GraphicsGpuSink on that GPU's transfer queue —, their reads on a job scheduler (--threads), while a camera flies over the
//   ground 15 m up at the scenario's speed, frames paced at --frame-rate (60) in real time for --seconds:
//     - the texture's feedback as the GLSL include's would be: one pixel of each 8 × 8 square of a 1920 × 1080 view a frame (the
//       square's turn rotating), its ray down to the ground, the tile at the level whose texel covers the pixel (trilinear's
//       finer level, from the larger derivative);
//     - the geometry's as a GPU traversal's: select_geometry_groups() for every instance within --view-distance in front of the
//       camera (1.5 pixels of error), append_geometry_feedback();
//   then each provider's update(). Scenarios: flights at 10, 30 and 120 m/s along a circle, and cuts (30 m/s, a new place and
//   direction every 3 s). The tiles' and pages' latencies are the providers' own count (updates from the first feedback naming
//   them to their upload: frames_to_resolve) over the scenario, after the first frame both were READY; a renderer reads feedback
//   back its frames in flight later, which a pixel waits on top.
//
// Usage: gfx_streaming_latency [--seconds <s>] [--frame-rate <hz>] [--texture-size <texels>] [--texel-meters <m>]
//                              [--triangles <n>] [--scale <s>] [--spacing <m>] [--view-distance <m>] [--threads <n>]
//                              [--texture-slots <n>] [--geometry-slots <n>] [--loads-per-frame <n>] [--loads-in-flight <n>]
//                              [--speeds <a,b,...>]
//                              [--no-cuts] [--histograms] [--device <index>] [--directory <dir>] [--regenerate]
// Numbers come from the optimized build (python build.py --build-type Release, or the profile build).

#if defined(GFX_STREAMING_LATENCY_GPU)
import gfx;
import gfx.assets.graphics;
#endif
import std;
import gfx.core.jobs;
import gfx.assets.import;

namespace
{

using namespace gfx::assets;
using namespace gfx::assets::literals;
using gfx::JobScheduler;
using gfx::ThreadJobScheduler;

/// The program's options.
struct Options
{
    double seconds = 20.0;                 ///< Of each scenario.
    double frame_rate = 60.0;              ///< Frames a second (real time).
    std::uint32_t texture_size = 8192;     ///< Texels across and down.
    float texel_meters = 0.5F;             ///< Ground a texel covers.
    std::uint64_t triangles = 250'000;     ///< Of each mesh.
    float scale = 10.0F;                   ///< Of the instances (a torus is about 2.7 units across).
    float spacing = 48.0F;                 ///< Between the instances.
    float view_distance = 400.0F;          ///< Instances farther are not traversed.
    std::uint32_t threads = std::clamp(std::thread::hardware_concurrency() / 2, 2U, 8U); ///< Read jobs (and cooking).
    std::uint32_t texture_slots = 512;     ///< Tiles the pool holds.
    std::uint32_t geometry_slots = 256;    ///< Pages the pool holds.
    std::optional<std::uint32_t> loads_per_frame{}; ///< Each provider's loads started per update (default: the providers').
    std::optional<std::uint32_t> loads_in_flight{}; ///< Each provider's reads at once (default: the providers').
    std::vector<float> speeds{10.0F, 30.0F, 120.0F}; ///< Flights.
    bool cuts = true;                      ///< The cuts scenario.
    bool histograms = false;               ///< Prints each scenario's latency histograms.
    std::optional<std::size_t> device{};   ///< A GPU instead of the simulated one.
    std::filesystem::path directory = "gfx_streaming_latency_data"; ///< Where the content is cooked.
    bool regenerate = false;               ///< Cooks again.
};

/// The pack entries.
constexpr AssetGuid TEXTURE_GUID = "3a8c1e52-7b04-4f6d-9c21-5e7a0b3d4c01"_guid;
constexpr AssetGuid GEOMETRY_GUID = "3a8c1e52-7b04-4f6d-9c21-5e7a0b3d4c02"_guid;
constexpr AssetKey GEOMETRY_PAGES_KEY{.guid = "3a8c1e52-7b04-4f6d-9c21-5e7a0b3d4c03"_guid, .variant = 0};

/// Meshes of the geometry.
constexpr std::uint32_t MESHES = 4;

/// The view: 1920 × 1080 pixels, 60° vertically; feedback from one pixel of each 8 × 8 square a frame.
constexpr std::uint32_t VIEW_WIDTH = 1920;
constexpr std::uint32_t VIEW_HEIGHT = 1080;
constexpr float VERTICAL_FIELD_OF_VIEW = 1.0471976F;
constexpr std::uint32_t FEEDBACK_PERIOD = 8;
constexpr float CAMERA_HEIGHT = 15.0F;
constexpr float CAMERA_PITCH = -0.30F; ///< Radians below the horizon.
constexpr float PIXEL_ERROR = 1.5F;
constexpr double CUT_SECONDS = 3.0;

/// Parses the command line: std::nullopt (and a message) when it cannot.
auto
parse_options(std::span<char*> arguments) -> std::optional<Options>
{
    Options options;
    for (std::size_t index = 1; index < arguments.size(); ++index)
    {
        // Flags, then options taking one value.
        const std::string_view name = arguments[index];
        if (name == "--no-cuts")
        {
            options.cuts = false;
            continue;
        }
        if (name == "--regenerate")
        {
            options.regenerate = true;
            continue;
        }
        if (name == "--histograms")
        {
            options.histograms = true;
            continue;
        }
        if (index + 1 >= arguments.size())
        {
            std::cerr << std::format("{} needs a value\n", name);
            return std::nullopt;
        }
        const std::string_view value = arguments[++index];
        double number = 0.0;
        const bool numeric = std::from_chars(value.data(), value.data() + value.size(), number).ec == std::errc{} && number >= 0.0;
        if (name == "--seconds" && numeric && number > 0.0)
        {
            options.seconds = number;
        }
        else if (name == "--frame-rate" && numeric && number > 0.0)
        {
            options.frame_rate = number;
        }
        else if (name == "--texture-size" && numeric && number >= 512 && number <= 32768)
        {
            options.texture_size = static_cast<std::uint32_t>(number);
        }
        else if (name == "--texel-meters" && numeric && number > 0.0)
        {
            options.texel_meters = static_cast<float>(number);
        }
        else if (name == "--triangles" && numeric && number >= 1000)
        {
            options.triangles = static_cast<std::uint64_t>(number);
        }
        else if (name == "--scale" && numeric && number > 0.0)
        {
            options.scale = static_cast<float>(number);
        }
        else if (name == "--spacing" && numeric && number > 1.0)
        {
            options.spacing = static_cast<float>(number);
        }
        else if (name == "--view-distance" && numeric && number > 0.0)
        {
            options.view_distance = static_cast<float>(number);
        }
        else if (name == "--threads" && numeric && number >= 1)
        {
            options.threads = static_cast<std::uint32_t>(number);
        }
        else if (name == "--texture-slots" && numeric && number >= 64)
        {
            options.texture_slots = static_cast<std::uint32_t>(number);
        }
        else if (name == "--geometry-slots" && numeric && number >= 16)
        {
            options.geometry_slots = static_cast<std::uint32_t>(number);
        }
        else if (name == "--loads-per-frame" && numeric && number >= 1)
        {
            options.loads_per_frame = static_cast<std::uint32_t>(number);
        }
        else if (name == "--loads-in-flight" && numeric && number >= 1)
        {
            options.loads_in_flight = static_cast<std::uint32_t>(number);
        }
        else if (name == "--device" && numeric)
        {
            options.device = static_cast<std::size_t>(number);
        }
        else if (name == "--directory")
        {
            options.directory = std::filesystem::path{std::u8string{value.begin(), value.end()}};
        }
        else if (name == "--speeds")
        {
            options.speeds.clear();
            for (const auto part : std::views::split(value, ','))
            {
                const std::string_view text{part.begin(), part.end()};
                float speed = 0.0F;
                if (std::from_chars(text.data(), text.data() + text.size(), speed).ec != std::errc{} || speed <= 0.0F)
                {
                    std::cerr << std::format("--speeds: '{}' is not a speed\n", text);
                    return std::nullopt;
                }
                options.speeds.push_back(speed);
            }
        }
        else
        {
            std::cerr << std::format("unknown option or value: {} {}\n", name, value);
            return std::nullopt;
        }
    }
    return options;
}

/// UTF-8 text of @p path.
auto
utf8(const std::filesystem::path& path) -> std::string
{
    const std::u8string text = path.generic_u8string();
    return std::string{text.begin(), text.end()};
}

// ================================================================================================= Content

/// The ground's colors: grass, rock and sand from a few waves (a pattern with detail at every scale).
class GroundSource final : public TiledImageSource
{
public:
    GroundSource(std::uint32_t size,
                 JobScheduler& jobs)
        : m_size{size}
        , m_jobs{jobs}
    {
    }

    [[nodiscard]] auto width() const noexcept -> std::uint32_t override
    {
        return m_size;
    }

    [[nodiscard]] auto height() const noexcept -> std::uint32_t override
    {
        return m_size;
    }

    [[nodiscard]] auto format() const noexcept -> TextureFormat override
    {
        return TextureFormat::R8G8B8A8_SRGB;
    }

    [[nodiscard]] auto read_rows(std::uint32_t first_row,
                                 std::uint32_t rows,
                                 std::span<std::byte> texels) -> std::expected<void, ImportError> override
    {
        // Rows in parallel; each texel from its coordinates alone.
        gfx::for_each_range(&m_jobs, rows, 1, [&](std::uint32_t begin, std::uint32_t end)
        {
            for (std::uint32_t row = begin; row < end; ++row)
            {
                const float y = static_cast<float>(first_row + row);
                std::byte* out = texels.data() + std::size_t{row} * m_size * 4;
                for (std::uint32_t column = 0; column < m_size; ++column)
                {
                    const float x = static_cast<float>(column);
                    const float broad = std::sin(0.0021F * x + 0.3F) * std::cos(0.0017F * y - 0.2F);
                    const float middle = std::sin(0.023F * (0.8F * x + 0.6F * y)) * 0.5F + std::sin(0.051F * (0.3F * x - 0.95F * y)) * 0.3F;
                    const float fine = std::sin(0.37F * x + 1.3F * std::sin(0.11F * y)) * std::cos(0.41F * y);
                    const float rock = std::clamp(0.5F + 0.6F * broad + 0.25F * middle, 0.0F, 1.0F);
                    const float shade = 0.8F + 0.12F * middle + 0.08F * fine;
                    const auto channel = [shade](float grass, float stone, float mix) {
                        return static_cast<std::byte>(std::clamp((grass + (stone - grass) * mix) * shade * 255.0F, 0.0F, 255.0F));
                    };
                    out[std::size_t{column} * 4 + 0] = channel(0.28F, 0.52F, rock);
                    out[std::size_t{column} * 4 + 1] = channel(0.46F, 0.49F, rock);
                    out[std::size_t{column} * 4 + 2] = channel(0.18F, 0.44F, rock);
                    out[std::size_t{column} * 4 + 3] = std::byte{255};
                }
            }
        });
        return {};
    }

private:
    std::uint32_t m_size = 0;
    JobScheduler& m_jobs;
};

/// A mesh to cook.
struct SourceMesh
{
    std::vector<std::array<float, 3>> positions{};
    std::vector<std::array<float, 3>> normals{};
    std::vector<std::array<float, 2>> uvs{};
    std::vector<std::uint32_t> indices{};
};

/// A torus around Y (major radius 1, tube 0.35) of about @p triangles triangles displaced by waves whose frequencies depend on
/// @p variant: closed, curved, with detail at every scale (as gfx_geometry_benchmark's).
auto
bumpy_torus(std::uint64_t triangles,
            std::uint32_t variant) -> SourceMesh
{
    const auto around = static_cast<std::uint32_t>(std::max(16.0, std::round(std::sqrt(static_cast<double>(triangles)))));
    const std::uint32_t tube = std::max(8U, around / 2);
    constexpr float TAU = 6.283185307179586F;
    const auto shift = static_cast<float>(variant);
    SourceMesh mesh;
    mesh.positions.reserve(std::size_t{around + 1} * (tube + 1));
    mesh.normals.reserve(mesh.positions.capacity());
    mesh.uvs.reserve(mesh.positions.capacity());
    for (std::uint32_t i = 0; i <= around; ++i)
    {
        const float u = static_cast<float>(i % around) / static_cast<float>(around) * TAU;
        for (std::uint32_t j = 0; j <= tube; ++j)
        {
            const float v = static_cast<float>(j % tube) / static_cast<float>(tube) * TAU;
            const float minor = 0.35F * (1.0F + 0.08F * std::sin((13.0F + shift) * u) * std::sin((7.0F + shift) * v) +
                                         0.03F * std::sin((41.0F + 2.0F * shift) * u + 3.0F * v) * std::cos(29.0F * v) +
                                         0.01F * std::sin(151.0F * u) * std::sin((97.0F + shift) * v));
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

/// What the content's stamp holds: the options that change the packs.
auto
content_key(const Options& options) -> std::string
{
    return std::format("streaming latency content 1: texture {} BC1, {} triangles x {} meshes", options.texture_size, options.triangles, MESHES);
}

/// The packs, cooked when the stamp does not match (or --regenerate).
void
prepare_content(const Options& options)
{
    const std::filesystem::path texture_pack = options.directory / "texture.gfxpack";
    const std::filesystem::path geometry_pack = options.directory / "geometry.gfxpack";
    const std::filesystem::path stamp = options.directory / "content.txt";
    std::string written{};
    if (std::ifstream file{stamp}; file)
    {
        std::getline(file, written);
    }
    if (!options.regenerate && written == content_key(options) && std::filesystem::exists(texture_pack) && std::filesystem::exists(geometry_pack))
    {
        std::cout << std::format("content in {} (cooked earlier)\n", utf8(options.directory));
        return;
    }
    std::filesystem::create_directories(options.directory);
    ThreadJobScheduler jobs{options.threads};
    ThreadJobScheduler row_jobs{options.threads};

    // The texture: tiles cooked from the ground's rows; the head compressed, the tile data stored (read by ranges).
    auto start = std::chrono::steady_clock::now();
    GroundSource ground{options.texture_size, row_jobs};
    const std::array layers{VirtualTextureLayerSource{
        .source = &ground, .cook = {.encoding = TextureEncoding::BC1, .content = TextureContent::COLOR, .quality = BlockCompressionQuality::FAST}}};
    const AssetGuid tiles_guid = derive_asset_guid(TEXTURE_GUID, VIRTUAL_TEXTURE_TILES_KEY);
    MemoryTileWriter tiles;
    VirtualTextureCookStatistics texture_statistics;
    const std::expected<std::vector<std::byte>, ImportError> texture_head =
        cook_virtual_texture(layers, {.tile_size = 128, .address = VirtualTextureAddress::CLAMP}, AssetKey{.guid = tiles_guid}, tiles, &jobs, &texture_statistics);
    if (!texture_head)
    {
        throw std::runtime_error{std::format("the texture did not cook: {}", texture_head.error().message)};
    }
    {
        PackWriter writer{texture_pack};
        writer.add(PackEntryDescription{.guid = TEXTURE_GUID,
                                        .type = AssetTypeId::from_name(VIRTUAL_TEXTURE_ASSET_TYPE_NAME),
                                        .version = VIRTUAL_TEXTURE_FORMAT_VERSION,
                                        .path = "ground",
                                        .bytes = *texture_head});
        writer.add(PackEntryDescription{.guid = tiles_guid,
                                        .type = AssetTypeId::from_name(VIRTUAL_TEXTURE_TILES_TYPE_NAME),
                                        .version = VIRTUAL_TEXTURE_FORMAT_VERSION,
                                        .path = "ground/virtual_texture/tiles",
                                        .compression = CompressionKind::NONE,
                                        .bytes = tiles.bytes()});
        static_cast<void>(writer.finish());
    }
    std::cout << std::format("cooked a {0} x {0} virtual texture: {1} tiles, {2:.1f} MiB, {3:.2f} s\n", options.texture_size, texture_statistics.tiles,
                             static_cast<double>(texture_statistics.data_bytes) / (1024.0 * 1024.0),
                             std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());

    // The geometry: four meshes in one asset; the head compressed, the page data stored (read by ranges).
    start = std::chrono::steady_clock::now();
    std::vector<SourceMesh> meshes;
    for (std::uint32_t mesh = 0; mesh < MESHES; ++mesh)
    {
        meshes.push_back(bumpy_torus(options.triangles, mesh));
    }
    std::vector<GeometryMeshSource> sources;
    for (const SourceMesh& mesh : meshes)
    {
        sources.push_back(GeometryMeshSource{.positions = mesh.positions, .normals = mesh.normals, .uvs = mesh.uvs, .indices = mesh.indices});
    }
    GeometryCookStatistics geometry_statistics;
    const std::expected<CookedGeometry, ImportError> geometry = cook_geometry(sources, GeometryCookSettings{}, GEOMETRY_PAGES_KEY, &jobs, &geometry_statistics);
    if (!geometry)
    {
        throw std::runtime_error{std::format("the geometry did not cook: {}", geometry.error().message)};
    }
    {
        PackWriter writer{geometry_pack};
        writer.add(PackEntryDescription{.guid = GEOMETRY_GUID,
                                        .type = AssetTypeId::from_name(GEOMETRY_ASSET_TYPE_NAME),
                                        .version = GEOMETRY_FORMAT_VERSION,
                                        .path = "tori",
                                        .bytes = geometry->head});
        writer.add(PackEntryDescription{.guid = GEOMETRY_PAGES_KEY.guid,
                                        .type = AssetTypeId::from_name(GEOMETRY_PAGES_TYPE_NAME),
                                        .version = GEOMETRY_FORMAT_VERSION,
                                        .path = "tori/pages",
                                        .compression = CompressionKind::NONE,
                                        .bytes = geometry->pages});
        static_cast<void>(writer.finish());
    }
    std::cout << std::format("cooked a geometry of {} meshes, {} triangles: {:.1f} MiB of pages, {:.2f} s\n", MESHES, geometry_statistics.triangles,
                             static_cast<double>(geometry->pages.size()) / (1024.0 * 1024.0),
                             std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
    std::ofstream{stamp} << content_key(options) << '\n';
}

// ================================================================================================= The sink

/// The sink both providers share: simulated, or a GPU's.
class Sink
{
public:
    explicit Sink(const Options& options)
    {
#if defined(GFX_STREAMING_LATENCY_GPU)
        if (options.device)
        {
            // The device: a graphics and a transfer queue (the copies run on the transfer queue, the graphics family's when the
            // GPU has no other).
            m_instance = gfx::create_instance(gfx::BackendKind::VULKAN, {.application_name = "gfx_streaming_latency"});
            if (*options.device >= m_instance->physical_device_count())
            {
                throw std::runtime_error{std::format("physical device {} does not exist ({} here)", *options.device, m_instance->physical_device_count())};
            }
            gfx::PhysicalDevice& physical = m_instance->physical_device(*options.device);
            m_name = physical.properties().name;
            const std::array queues{gfx::QueueRequest{.type = gfx::QueueType::GRAPHICS, .count = 1, .priority = 1.0F},
                                    gfx::QueueRequest{.type = gfx::QueueType::TRANSFER, .count = 1, .priority = 0.5F}};
            m_device = physical.create_device({.queues = queues, .debug_name = "streaming latency"});
            m_graphics.emplace(gfx::assets::GraphicsGpuSinkDescription{.device = m_device.get(), .queue_type = gfx::QueueType::TRANSFER,
                                                                         .staging_bytes_per_frame = 16ULL * 1024ULL * 1024ULL, .frames_in_flight = 2,
                                                                         .debug_name = "streaming latency"});
            return;
        }
#else
        if (options.device)
        {
            throw std::runtime_error{"--device: this build has no graphics bridge (gfx::assets_graphics)"};
        }
#endif
        m_name = "simulated GPU (copies complete 2 frames later)";
        m_simulated.emplace(SimulatedGpuSinkDescription{.staging_bytes_per_frame = 16ULL * 1024ULL * 1024ULL, .frames_in_flight = 2, .fence_latency_frames = 2});
    }

    [[nodiscard]] auto get() noexcept -> GpuSink&
    {
#if defined(GFX_STREAMING_LATENCY_GPU)
        if (m_graphics)
        {
            return *m_graphics;
        }
#endif
        return *m_simulated;
    }

    [[nodiscard]] auto name() const noexcept -> const std::string&
    {
        return m_name;
    }

private:
    std::string m_name{};
#if defined(GFX_STREAMING_LATENCY_GPU)
    std::unique_ptr<gfx::Instance> m_instance{};
    std::unique_ptr<gfx::Device> m_device{};
    std::optional<gfx::assets::GraphicsGpuSink> m_graphics{};
#endif
    std::optional<SimulatedGpuSink> m_simulated{};
};

// ================================================================================================= A scenario

/// A flight: along a circle at a speed, or cuts (a new place and direction every CUT_SECONDS).
struct Scenario
{
    std::string name{};
    float speed = 0.0F;
    bool cuts = false;
};

/// What a scenario measured.
struct Result
{
    std::string name{};
    std::string sink{};
    std::uint64_t frames = 0;
    std::uint64_t late_frames = 0;          ///< Frames begun more than a frame after they were due.
    std::uint64_t ready_frame = 0;          ///< The first frame both were READY.
    std::vector<std::uint64_t> tile_frames{};  ///< Tiles resolved, by updates (after ready_frame).
    std::vector<std::uint64_t> page_frames{};  ///< Pages resolved, by updates.
    std::vector<double> texture_update_ms{};
    std::vector<double> geometry_update_ms{};
    std::vector<double> feedback_ms{};
    double texture_misses = 0.0;            ///< Distinct tiles missing a frame, mean.
    double page_misses = 0.0;
    std::uint64_t tiles_evicted = 0;
    std::uint64_t pages_evicted = 0;
};

/// The value at @p fraction of @p values (sorted in place).
auto
percentile(std::vector<double>& values,
           double fraction) -> double
{
    if (values.empty())
    {
        return 0.0;
    }
    std::ranges::sort(values);
    return values[std::min(values.size() - 1, static_cast<std::size_t>(fraction * static_cast<double>(values.size())))];
}

/// The bucket at @p fraction of the histogram @p counts (the last bucket: that many or more).
auto
histogram_percentile(std::span<const std::uint64_t> counts,
                     double fraction) -> std::uint64_t
{
    const std::uint64_t total = std::accumulate(counts.begin(), counts.end(), std::uint64_t{0});
    if (total == 0)
    {
        return 0;
    }
    const auto wanted = static_cast<std::uint64_t>(std::ceil(fraction * static_cast<double>(total)));
    std::uint64_t seen = 0;
    for (std::size_t bucket = 0; bucket < counts.size(); ++bucket)
    {
        seen += counts[bucket];
        if (seen >= wanted)
        {
            return bucket;
        }
    }
    return counts.size() - 1;
}

/// A camera: where it is and which way it looks (yaw about Y, from +X toward +Z).
struct Camera
{
    std::array<float, 3> position{};
    float yaw = 0.0F;
};

/// The instances: grid positions over the ground and each one's mesh.
struct Instance
{
    std::array<float, 3> position{};
    std::uint32_t mesh = 0;
};

/// Runs @p scenario: the providers made anew, paced frames, the latencies taken.
auto
run_scenario(const Options& options,
             const Scenario& scenario,
             VirtualFilesystem& filesystem,
             const VirtualTextureView& texture_view,
             const GeometryView& geometry_view,
             std::span<const Instance> instances,
             JobScheduler& jobs) -> Result
{
    Result result;
    result.name = scenario.name;
    Sink sink{options};
    result.sink = sink.name();
    const VirtualTextureLevel level0 = texture_view.level(0);
    const std::uint32_t slots_across = 16;
    const std::uint32_t slot_layers = std::max(1U, (options.texture_slots + slots_across * slots_across - 1) / (slots_across * slots_across));
    VirtualTextureProvider textures{{.filesystem = &filesystem,
                                     .sink = &sink.get(),
                                     .scheduler = &jobs,
                                     .pools = {{.tile_size = texture_view.tile_size(),
                                                .formats = {texture_view.layer(0).format},
                                                .slots_across = slots_across,
                                                .slots_down = slots_across,
                                                .array_layers = slot_layers}},
                                     .maximum_textures = 4,
                                     .page_table_entries = std::max(texture_view.tile_count(), 1024U),
                                     .loads_in_flight = options.loads_in_flight.value_or(VirtualTextureProviderDescription{}.loads_in_flight),
                                     .loads_per_frame = options.loads_per_frame.value_or(VirtualTextureProviderDescription{}.loads_per_frame),
                                     .name = "ground"}};
    GeometryPageProvider geometry{{.filesystem = &filesystem,
                                   .sink = &sink.get(),
                                   .scheduler = &jobs,
                                   .slot_bytes = geometry_view.page_bytes(),
                                   .slots = std::max(options.geometry_slots, geometry_view.root_page_count() + 16),
                                   .maximum_geometries = 4,
                                   .page_table_entries = geometry_view.page_count() + 64,
                                   .loads_in_flight = options.loads_in_flight.value_or(GeometryPageProviderDescription{}.loads_in_flight),
                                   .loads_per_frame = options.loads_per_frame.value_or(GeometryPageProviderDescription{}.loads_per_frame)}};
    const std::expected<VirtualTextureHandle, AssetError> texture = textures.add_texture(texture_view);
    const std::expected<GeometryHandle, AssetError> added = geometry.add_geometry(geometry_view);
    if (!texture || !added)
    {
        throw std::runtime_error{"the providers refused the content"};
    }
    const std::uint32_t texture_index = textures.information(*texture)->index;
    const std::uint32_t geometry_index = geometry.information(*added)->index;

    // The view's constants: the ground the texture covers, a pixel's angle, the traversal's lod scale.
    const float ground = static_cast<float>(level0.width) * options.texel_meters;
    const float tangent = std::tan(0.5F * VERTICAL_FIELD_OF_VIEW);
    const float aspect = static_cast<float>(VIEW_WIDTH) / static_cast<float>(VIEW_HEIGHT);
    const float pixel_angle = 2.0F * tangent / static_cast<float>(VIEW_HEIGHT);
    const float lod_scale = geometry_lod_scale(1.0F / tangent, static_cast<float>(VIEW_HEIGHT), PIXEL_ERROR);
    const float radius = 0.3F * ground;
    std::mt19937 generator{2026U};
    std::uniform_real_distribution<float> place{0.1F * ground, 0.9F * ground};
    std::uniform_real_distribution<float> turn{0.0F, 6.2831853F};

    std::vector<VirtualTextureFeedback> texture_feedback;
    texture_feedback.reserve(std::size_t{VIEW_WIDTH / FEEDBACK_PERIOD + 1} * (VIEW_HEIGHT / FEEDBACK_PERIOD + 1));
    std::vector<GeometryFeedback> page_feedback;
    std::vector<std::uint32_t> groups;
    std::array<std::uint64_t, VIRTUAL_TEXTURE_RESOLVE_BUCKETS> tiles_at_ready{};
    std::array<std::uint64_t, GEOMETRY_RESOLVE_BUCKETS> pages_at_ready{};
    std::uint64_t missing_tiles = 0;
    std::uint64_t missing_pages = 0;
    std::uint64_t measured = 0;
    Camera cut_camera{.position = {0.5F * ground, CAMERA_HEIGHT, 0.5F * ground}, .yaw = 0.0F};
    double next_cut = 0.0;

    const auto frames = static_cast<std::uint64_t>(std::ceil(options.seconds * options.frame_rate));
    const auto start = std::chrono::steady_clock::now();
    for (std::uint64_t frame = 1; frame <= frames; ++frame)
    {
        // The frame starts when it is due (yields: MinGW's sleeps are 15.6 ms coarse).
        const auto due = start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                     std::chrono::duration<double>(static_cast<double>(frame - 1) / options.frame_rate));
        while (std::chrono::steady_clock::now() < due)
        {
            std::this_thread::yield();
        }
        if (std::chrono::steady_clock::now() - due > std::chrono::duration<double>(1.0 / options.frame_rate))
        {
            ++result.late_frames;
        }
        const double time = static_cast<double>(frame - 1) / options.frame_rate;

        // The camera: along the circle at the speed (tangent), or cuts.
        Camera camera;
        if (scenario.cuts)
        {
            if (time >= next_cut)
            {
                cut_camera = Camera{.position = {place(generator), CAMERA_HEIGHT, place(generator)}, .yaw = turn(generator)};
                next_cut += CUT_SECONDS;
            }
            const std::array<float, 2> direction{std::cos(cut_camera.yaw), std::sin(cut_camera.yaw)};
            cut_camera.position[0] = std::clamp(cut_camera.position[0] + direction[0] * scenario.speed / static_cast<float>(options.frame_rate), 0.0F, ground);
            cut_camera.position[2] = std::clamp(cut_camera.position[2] + direction[1] * scenario.speed / static_cast<float>(options.frame_rate), 0.0F, ground);
            camera = cut_camera;
        }
        else
        {
            const auto angle = static_cast<float>(static_cast<double>(scenario.speed) * time / static_cast<double>(radius));
            camera.position = {0.5F * ground + radius * std::cos(angle), CAMERA_HEIGHT, 0.5F * ground + radius * std::sin(angle)};
            camera.yaw = angle + 1.5707963F;
        }
        const std::array<float, 3> forward{std::cos(camera.yaw) * std::cos(CAMERA_PITCH), std::sin(CAMERA_PITCH), std::sin(camera.yaw) * std::cos(CAMERA_PITCH)};
        const std::array<float, 3> right{-std::sin(camera.yaw), 0.0F, std::cos(camera.yaw)};
        const std::array<float, 3> up{right[1] * forward[2] - right[2] * forward[1], right[2] * forward[0] - right[0] * forward[2],
                                      right[0] * forward[1] - right[1] * forward[0]};

        // The texture's feedback: this frame's pixel of each 8 × 8 square, its ray down to the ground, the finer level wanted.
        const auto feedback_start = std::chrono::steady_clock::now();
        texture_feedback.clear();
        const std::uint32_t turn_index = static_cast<std::uint32_t>(frame % (FEEDBACK_PERIOD * FEEDBACK_PERIOD));
        const std::uint32_t offset_x = turn_index % FEEDBACK_PERIOD;
        const std::uint32_t offset_y = turn_index / FEEDBACK_PERIOD;
        for (std::uint32_t py = offset_y; py < VIEW_HEIGHT; py += FEEDBACK_PERIOD)
        {
            const float ny = (1.0F - 2.0F * (static_cast<float>(py) + 0.5F) / static_cast<float>(VIEW_HEIGHT)) * tangent;
            for (std::uint32_t px = offset_x; px < VIEW_WIDTH; px += FEEDBACK_PERIOD)
            {
                const float nx = (2.0F * (static_cast<float>(px) + 0.5F) / static_cast<float>(VIEW_WIDTH) - 1.0F) * tangent * aspect;
                const std::array<float, 3> ray{forward[0] + nx * right[0] + ny * up[0], forward[1] + nx * right[1] + ny * up[1],
                                               forward[2] + nx * right[2] + ny * up[2]};
                if (ray[1] >= -1e-4F)
                {
                    continue;
                }
                const float length = std::sqrt(ray[0] * ray[0] + ray[1] * ray[1] + ray[2] * ray[2]);
                const float t = -camera.position[1] / ray[1];
                const float x = camera.position[0] + t * ray[0];
                const float z = camera.position[2] + t * ray[2];
                if (x < 0.0F || z < 0.0F || x >= ground || z >= ground)
                {
                    continue;
                }
                // The larger derivative: the pixel's footprint along the ray's grazing direction.
                const float distance = t * length;
                const float grazing = std::max(-ray[1] / length, 0.05F);
                const float footprint = distance * pixel_angle / grazing;
                const float lod = std::log2(std::max(footprint / options.texel_meters, 1.0F));
                const std::uint32_t level = std::min(static_cast<std::uint32_t>(lod), texture_view.level_count() - 1);
                const VirtualTextureLevel at = texture_view.level(level);
                const auto tile_x = std::min(static_cast<std::uint32_t>(x / ground * static_cast<float>(at.width)) / texture_view.tile_size(), at.tiles_x - 1);
                const auto tile_y = std::min(static_cast<std::uint32_t>(z / ground * static_cast<float>(at.height)) / texture_view.tile_size(), at.tiles_y - 1);
                texture_feedback.push_back(make_virtual_texture_feedback({.texture = texture_index, .level = level, .x = tile_x, .y = tile_y}));
            }
        }

        // The geometry's: every instance in front of the camera within the view distance, traversed in its own frame.
        page_feedback.clear();
        for (const Instance& instance : instances)
        {
            const std::array<float, 3> offset{instance.position[0] - camera.position[0], instance.position[1] - camera.position[1],
                                              instance.position[2] - camera.position[2]};
            const float distance = std::sqrt(offset[0] * offset[0] + offset[1] * offset[1] + offset[2] * offset[2]);
            const float ahead = offset[0] * forward[0] + offset[1] * forward[1] + offset[2] * forward[2];
            if (distance > options.view_distance || ahead < -2.0F * options.scale)
            {
                continue;
            }
            const GeometryLodView lod{.camera = {-offset[0] / options.scale, -offset[1] / options.scale, -offset[2] / options.scale},
                                      .lod_scale = lod_scale,
                                      .near_distance = 0.05F / options.scale};
            groups.clear();
            select_geometry_groups(geometry_view, instance.mesh, lod, groups);
            append_geometry_feedback(geometry_view, geometry_index, groups, page_feedback);
        }
        result.feedback_ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - feedback_start).count());

        // The providers' updates, timed on this thread.
        textures.submit_feedback(texture_feedback);
        geometry.submit_feedback(page_feedback);
        const auto updates_start = std::chrono::steady_clock::now();
        textures.update(frame);
        const auto texture_done = std::chrono::steady_clock::now();
        geometry.update(frame);
        const auto geometry_done = std::chrono::steady_clock::now();

        // Measured from the first frame both are READY: the histograms then, the update times and misses after.
        const bool ready = textures.state(*texture) == VirtualTextureState::READY && geometry.state(*added) == GeometryState::READY;
        if (ready && result.ready_frame == 0)
        {
            result.ready_frame = frame;
            tiles_at_ready = textures.statistics().frames_to_resolve;
            pages_at_ready = geometry.statistics().frames_to_resolve;
        }
        else if (result.ready_frame != 0)
        {
            result.texture_update_ms.push_back(std::chrono::duration<double, std::milli>(texture_done - updates_start).count());
            result.geometry_update_ms.push_back(std::chrono::duration<double, std::milli>(geometry_done - texture_done).count());
            missing_tiles += textures.statistics().misses;
            missing_pages += geometry.statistics().misses;
            ++measured;
        }
        result.frames = frame;
    }
    if (result.ready_frame == 0)
    {
        throw std::runtime_error{std::format("{}: the texture or the geometry never became READY", scenario.name)};
    }
    const VirtualTextureStatistics& texture_statistics = textures.statistics();
    const GeometryStreamingStatistics& geometry_statistics = geometry.statistics();
    for (std::size_t bucket = 0; bucket < tiles_at_ready.size(); ++bucket)
    {
        result.tile_frames.push_back(texture_statistics.frames_to_resolve[bucket] - tiles_at_ready[bucket]);
    }
    for (std::size_t bucket = 0; bucket < pages_at_ready.size(); ++bucket)
    {
        result.page_frames.push_back(geometry_statistics.frames_to_resolve[bucket] - pages_at_ready[bucket]);
    }
    result.texture_misses = measured == 0 ? 0.0 : static_cast<double>(missing_tiles) / static_cast<double>(measured);
    result.page_misses = measured == 0 ? 0.0 : static_cast<double>(missing_pages) / static_cast<double>(measured);
    result.tiles_evicted = texture_statistics.total_evicted;
    result.pages_evicted = geometry_statistics.total_evicted;
    std::cout << std::format("{}: {} frames, READY at frame {}\n", scenario.name, result.frames, result.ready_frame);
    return result;
}

} // namespace

auto
main(int argument_count,
     char** arguments) -> int
{
    const std::optional<Options> parsed = parse_options(std::span{arguments, static_cast<std::size_t>(argument_count)});
    if (!parsed)
    {
        return 2;
    }
    const Options& options = *parsed;
    try
    {
        prepare_content(options);

        // The packs, mounted for unbuffered reads; the heads read once (the views stay the caller's).
        ThreadPoolIoBackend io{2};
        VirtualFilesystem filesystem{io};
        for (const char* name : {"texture.gfxpack", "geometry.gfxpack"})
        {
            if (!filesystem.mount({.path = utf8(options.directory / name), .access = MountAccess::READ, .unbuffered = true}))
            {
                throw std::runtime_error{std::format("cannot mount {}", name)};
            }
        }
        const auto read_head = [&filesystem](AssetKey key) {
            const std::optional<VirtualEntry> entry = filesystem.find(key);
            if (!entry)
            {
                throw std::runtime_error{"a head is missing from the packs"};
            }
            ReadScratch scratch;
            std::vector<std::byte> bytes(static_cast<std::size_t>(entry->size));
            if (filesystem.read(*entry, scratch, bytes) != AssetErrorCode::NONE)
            {
                throw std::runtime_error{"a head cannot be read"};
            }
            return bytes;
        };
        const std::vector<std::byte> texture_head = read_head({.guid = TEXTURE_GUID});
        const std::vector<std::byte> geometry_head = read_head({.guid = GEOMETRY_GUID});
        const std::expected<VirtualTextureView, AssetError> texture_view = VirtualTextureView::parse(texture_head);
        const std::expected<GeometryView, AssetError> geometry_view = GeometryView::parse(geometry_head);
        if (!texture_view || !geometry_view)
        {
            throw std::runtime_error{"a head does not parse"};
        }

        // The instances: a grid over the ground, each a mesh chosen by its place.
        const float ground = static_cast<float>(texture_view->width()) * options.texel_meters;
        std::vector<Instance> instances;
        for (float z = 0.5F * options.spacing; z < ground; z += options.spacing)
        {
            for (float x = 0.5F * options.spacing; x < ground; x += options.spacing)
            {
                const auto hash = static_cast<std::uint32_t>(x * 7.0F + z * 13.0F);
                instances.push_back(Instance{.position = {x, 0.0F, z}, .mesh = hash % MESHES});
            }
        }

        std::vector<Scenario> scenarios;
        for (const float speed : options.speeds)
        {
            scenarios.push_back(Scenario{.name = std::format("flight {:g} m/s", speed), .speed = speed});
        }
        if (options.cuts)
        {
            scenarios.push_back(Scenario{.name = std::format("cuts every {:g} s, 30 m/s", CUT_SECONDS), .speed = 30.0F, .cuts = true});
        }
        ThreadJobScheduler jobs{options.threads};
        std::vector<Result> results;
        for (const Scenario& scenario : scenarios)
        {
            results.push_back(run_scenario(options, scenario, filesystem, *texture_view, *geometry_view, instances, jobs));
        }
        const std::string sink_name = results.empty() ? std::string{} : results.front().sink;

        // The report.
        const double frame_ms = 1000.0 / options.frame_rate;
        std::cout << std::format("\n# Streaming latency\n\n{} frames a second for {:g} s a scenario; a {} x {} virtual texture ({} tiles, pool of {} slots) over {:g} m; "
                                 "{} instances of {} meshes of {} triangles ({} pages, pool of {} slots); {} read jobs; loads per update {} (texture) "
                                 "and {} (geometry), in flight {} and {}; {}.\n"
                                 "Latencies: updates from the first feedback naming a tile or page to its upload, after the first frame both were READY "
                                 "(a renderer reads its feedback back its frames in flight later: add those).\n\n",
                                 options.frame_rate, options.seconds, texture_view->width(), texture_view->height(), texture_view->tile_count(),
                                 options.texture_slots, ground, instances.size(), MESHES, options.triangles, geometry_view->page_count(),
                                 options.geometry_slots, options.threads,
                                 options.loads_per_frame.value_or(VirtualTextureProviderDescription{}.loads_per_frame),
                                 options.loads_per_frame.value_or(GeometryPageProviderDescription{}.loads_per_frame),
                                 options.loads_in_flight.value_or(VirtualTextureProviderDescription{}.loads_in_flight),
                                 options.loads_in_flight.value_or(GeometryPageProviderDescription{}.loads_in_flight), sink_name)
                  << "| Scenario | READY at frame | Late frames | Tiles resolved | Tile p50 / p95 / p99 frames | Pages resolved | Page p50 / p95 / p99 frames | "
                     "Missing tiles / pages a frame | Texture update p50 / p99 / max ms | Geometry update p50 / p99 / max ms | Feedback p50 ms | Evicted tiles / pages |\n"
                  << "|---|---:|---:|---:|---|---:|---|---|---|---|---:|---|\n";
        for (Result& result : results)
        {
            // Percentiles first (they sort), then the maxima.
            const double texture_p50 = percentile(result.texture_update_ms, 0.5);
            const double texture_p99 = percentile(result.texture_update_ms, 0.99);
            const double texture_maximum = result.texture_update_ms.empty() ? 0.0 : result.texture_update_ms.back();
            const double geometry_p50 = percentile(result.geometry_update_ms, 0.5);
            const double geometry_p99 = percentile(result.geometry_update_ms, 0.99);
            const double geometry_maximum = result.geometry_update_ms.empty() ? 0.0 : result.geometry_update_ms.back();
            const double feedback_p50 = percentile(result.feedback_ms, 0.5);
            const std::uint64_t tiles = std::accumulate(result.tile_frames.begin(), result.tile_frames.end(), std::uint64_t{0});
            const std::uint64_t pages = std::accumulate(result.page_frames.begin(), result.page_frames.end(), std::uint64_t{0});
            std::cout << std::format("| {} | {} | {} | {} | {} / {} / {} | {} | {} / {} / {} | {:.1f} / {:.1f} | {:.3f} / {:.3f} / {:.3f} | {:.3f} / {:.3f} / {:.3f} | "
                                     "{:.2f} | {} / {} |\n",
                                     result.name, result.ready_frame, result.late_frames, tiles, histogram_percentile(result.tile_frames, 0.5),
                                     histogram_percentile(result.tile_frames, 0.95), histogram_percentile(result.tile_frames, 0.99), pages,
                                     histogram_percentile(result.page_frames, 0.5), histogram_percentile(result.page_frames, 0.95),
                                     histogram_percentile(result.page_frames, 0.99), result.texture_misses, result.page_misses,
                                     texture_p50, texture_p99, texture_maximum, geometry_p50, geometry_p99, geometry_maximum, feedback_p50,
                                     result.tiles_evicted, result.pages_evicted);
        }
        std::cout << std::format("\nA frame is {:.2f} ms.\n", frame_ms);
        if (options.histograms)
        {
            // Resolved tiles and pages by frames (buckets with none left out; the last bucket counts that many or more).
            for (const Result& result : results)
            {
                for (const auto& [what, counts] : {std::pair{"tiles", std::span<const std::uint64_t>{result.tile_frames}},
                                                   std::pair{"pages", std::span<const std::uint64_t>{result.page_frames}}})
                {
                    std::cout << std::format("{}, {} by frames:", result.name, what);
                    for (std::size_t bucket = 0; bucket < counts.size(); ++bucket)
                    {
                        if (counts[bucket] != 0)
                        {
                            std::cout << std::format(" {}:{}", bucket, counts[bucket]);
                        }
                    }
                    std::cout << '\n';
                }
            }
        }
    }
    catch (const std::exception& error)
    {
        std::cerr << std::format("gfx_streaming_latency: {}\n", error.what());
        return 1;
    }
    return 0;
}
