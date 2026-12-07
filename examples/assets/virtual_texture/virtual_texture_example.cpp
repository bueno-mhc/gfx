/// @file virtual_texture_example.cpp
/// @brief gfx_virtual_texture_example: a terrain 2 km across colored by one virtual texture streamed tile by tile.
///
/// On its first run the example cooks a virtual texture (8192 x 8192 texels by default: a quarter meter each) from a tiled
/// image source that makes the terrain's colors row by row — water, sand, grass, rock by slope, snow by height, paths, a survey
/// grid, the hills' shading baked in — straight into a pack (the tile data stored uncompressed, each tile compressed alone);
/// the cooker never holds the image, only a few tile rows of each level. The AssetManager loads the texture's head from the
/// pack, and a VirtualTextureProvider streams its tiles into a pool on the GPU with a page table the terrain's fragment shader
/// reads (gfx/assets/virtual_texture.glsl): a tile not yet resident is sampled from its finest resident ancestor, so nothing
/// waits. One pixel of each 8 x 8 square a frame writes the tile it wanted into a feedback buffer, read back two frames later
/// (VirtualTextureFeedbackReadback) and turned into loads, coarse to fine, on jobs. The HUD shows the residency, the feedback's
/// hits and misses, the uploads and evictions, the page table's copies and the mip bias; a GPU budget on a ResidencyGovernor
/// puts the provider under pressure (it evicts and raises the mip bias, and grows back once the pressure is gone). Views show
/// the level each pixel reads and where it falls back to a coarser one.
///
///   gfx_virtual_texture_example [common options: see asset_examples.application] [--texture-size <texels>] [--grid <cells>]
///                               [--encoding bc1|bc7]
///
/// --script flies over the terrain: the overview, then a low flight, then a budget that forces the mip bias up, then the budget
/// lifted; it checks that every tile the view wants becomes resident each time, that the level the low view wants is the
/// finest, and that the pressure evicts and raises the bias and lifting it brings the bias back to 0.
import std;
import asset_examples.application;
import asset_examples.content;
import asset_examples.font;
import asset_examples.shaders;
import gfx.core.jobs;

namespace
{

namespace assets = gfx::assets;
using namespace gfx::assets::literals;
using asset_examples::ExampleFrame;

/// Written into the content's stamp with the texture's size and encoding: content of another version is cooked again.
constexpr std::string_view CONTENT_VERSION = "virtual texture 1";

/// The texture's head; its tile data is the GUID derived from it (as the cooker names it).
constexpr assets::AssetGuid TERRAIN_GUID = "7d4c2b1a-9e8f-4a6b-8c3d-2e1f0a9b8c01"_guid;

/// The terrain: meters across (centered on the origin) and the water's surface.
constexpr float TERRAIN_SIZE = 2048.0F;
constexpr float WATER_LEVEL = -28.0F;

/// Frames in flight of the feedback buffers (the application's).
constexpr std::uint32_t FEEDBACK_FRAMES = asset_examples::FRAMES_IN_FLIGHT;

/// Feedback entries a frame's shaders write at most (one pixel of each 8 x 8 square: 64 800 at 3840 x 2160).
constexpr std::uint32_t FEEDBACK_CAPACITY = 1U << 16U;

// ================================================================================================= The terrain

/// The ground's height at a point and its slopes along x and z.
struct TerrainPoint
{
    float height = 0.0F;
    float slope_x = 0.0F;
    float slope_z = 0.0F;
};

/// The height field of terrain.glsl's terrain_height() with its derivatives (each wave's, by the chain rule).
auto
terrain(float x,
        float z) noexcept -> TerrainPoint
{
    const float a = 0.0031F * x + 0.4F;
    const float b = 0.0027F * z - 0.3F;
    const float c = 0.0071F * (0.8F * x + 0.6F * z) + 1.1F;
    const float d = 0.0173F * (0.31F * x - 0.95F * z) + 1.3F;
    const float e = 0.0127F * x;
    const float f = 0.043F * x + 2.0F;
    const float g = 0.037F * z + 0.7F;
    const float m = 0.101F * (0.7F * x + 0.71F * z);
    const float sa = std::sin(a), ca = std::cos(a), sb = std::sin(b), cb = std::cos(b), sc = std::sin(c), cc = std::cos(c);
    const float sd = std::sin(d), cd = std::cos(d), se = std::sin(e), ce = std::cos(e), sf = std::sin(f), cf = std::cos(f);
    const float sg = std::sin(g), cg = std::cos(g), sm = std::sin(m), cm = std::cos(m);
    return TerrainPoint{
        .height = 62.0F * sa * cb + 30.0F * sc + 15.0F * sd * ce + 6.0F * sf * sg + 2.2F * sm,
        .slope_x = 62.0F * 0.0031F * ca * cb + 30.0F * 0.0071F * 0.8F * cc + 15.0F * (0.0173F * 0.31F * cd * ce - 0.0127F * sd * se) +
                   6.0F * 0.043F * cf * sg + 2.2F * 0.101F * 0.7F * cm,
        .slope_z = -62.0F * 0.0027F * sa * sb + 30.0F * 0.0071F * 0.6F * cc - 15.0F * 0.0173F * 0.95F * cd * ce + 6.0F * 0.037F * sf * cg +
                   2.2F * 0.101F * 0.71F * cm,
    };
}

/// Where the camera may be above the ground at (x, z): the ground or the water, whichever is higher.
auto
surface_height(float x,
               float z) noexcept -> float
{
    return std::max(terrain(x, z).height, WATER_LEVEL);
}

/// A value of [0, 1] at each integer point of the plane.
auto
lattice(std::int32_t x,
        std::int32_t y) noexcept -> float
{
    std::uint32_t hash = static_cast<std::uint32_t>(x) * 374761393U + static_cast<std::uint32_t>(y) * 668265263U;
    hash = (hash ^ (hash >> 13U)) * 1274126177U;
    return static_cast<float>((hash ^ (hash >> 16U)) & 0xFFFFFFU) / 16777215.0F;
}

/// Value noise: the lattice interpolated smoothly.
auto
value_noise(float x,
            float y) noexcept -> float
{
    const float floor_x = std::floor(x);
    const float floor_y = std::floor(y);
    const auto ix = static_cast<std::int32_t>(floor_x);
    const auto iy = static_cast<std::int32_t>(floor_y);
    const float tx = x - floor_x;
    const float ty = y - floor_y;
    const float sx = tx * tx * (3.0F - 2.0F * tx);
    const float sy = ty * ty * (3.0F - 2.0F * ty);
    const float top = std::lerp(lattice(ix, iy), lattice(ix + 1, iy), sx);
    const float bottom = std::lerp(lattice(ix, iy + 1), lattice(ix + 1, iy + 1), sx);
    return std::lerp(top, bottom, sy);
}

/// Hermite step from 0 at @p edge0 to 1 at @p edge1.
auto
smoothstep(float edge0,
           float edge1,
           float x) noexcept -> float
{
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0F, 1.0F);
    return t * t * (3.0F - 2.0F * t);
}

/// A linear color.
struct Color
{
    float red = 0.0F;
    float green = 0.0F;
    float blue = 0.0F;
};

auto
mix(Color first,
    Color second,
    float t) noexcept -> Color
{
    return Color{std::lerp(first.red, second.red, t), std::lerp(first.green, second.green, t), std::lerp(first.blue, second.blue, t)};
}

auto
scale(Color color,
      float factor) noexcept -> Color
{
    return Color{color.red * factor, color.green * factor, color.blue * factor};
}

/// sRGB-encoded bytes of linear values in [0, 1] (4096 steps).
const std::array<std::uint8_t, 4096> SRGB_BYTES = [] {
    std::array<std::uint8_t, 4096> bytes{};
    for (std::size_t index = 0; index < bytes.size(); ++index)
    {
        const double linear = static_cast<double>(index) / static_cast<double>(bytes.size() - 1);
        const double encoded = linear <= 0.0031308 ? linear * 12.92 : 1.055 * std::pow(linear, 1.0 / 2.4) - 0.055;
        bytes[index] = static_cast<std::uint8_t>(std::lround(std::clamp(encoded, 0.0, 1.0) * 255.0));
    }
    return bytes;
}();

auto
srgb_byte(float linear) noexcept -> std::byte
{
    return std::byte{SRGB_BYTES[static_cast<std::size_t>(std::clamp(linear, 0.0F, 1.0F) * 4095.0F + 0.5F)]};
}

/// The terrain's color at (x, z), shading included (linear).
auto
terrain_color(float x,
              float z) noexcept -> Color
{
    const TerrainPoint point = terrain(x, z);
    const float broad = value_noise(x * 0.031F, z * 0.031F);  // patches of 30 m
    const float medium = value_noise(x * 0.17F, z * 0.17F);   // of 6 m
    const float fine = value_noise(x * 1.9F, z * 1.9F);       // half a meter: grain only the finest level shows
    if (point.height < WATER_LEVEL)
    {
        const float depth = std::clamp((WATER_LEVEL - point.height) / 30.0F, 0.0F, 1.0F);
        return scale(mix({0.10F, 0.32F, 0.36F}, {0.02F, 0.07F, 0.16F}, depth), 0.94F + 0.12F * fine);
    }

    // Grass, sand by the water, rock where it is steep, snow high up where it is not.
    const float steep = 1.0F - 1.0F / std::sqrt(1.0F + point.slope_x * point.slope_x + point.slope_z * point.slope_z);
    Color color = scale(mix({0.06F, 0.13F, 0.03F}, {0.16F, 0.24F, 0.05F}, broad), 0.8F + 0.4F * medium);
    if (point.height < WATER_LEVEL + 2.5F + 2.0F * broad)
    {
        color = scale(Color{0.42F, 0.36F, 0.22F}, 0.85F + 0.3F * fine);
    }
    const float rock = smoothstep(0.28F, 0.40F, steep + 0.08F * (medium - 0.5F));
    color = mix(color, mix({0.13F, 0.12F, 0.11F}, {0.30F, 0.28F, 0.26F}, fine), rock);
    const float snow = smoothstep(68.0F, 76.0F, point.height + 10.0F * (broad - 0.5F)) * (1.0F - smoothstep(0.35F, 0.5F, steep));
    color = mix(color, scale(Color{0.85F, 0.88F, 0.92F}, 0.95F + 0.05F * fine), snow);

    // Two winding paths three meters wide, and a survey grid every 256 m: details the coarse levels blur away.
    const float first_path = std::abs(z - (230.0F * std::sin(x / 310.0F) + 70.0F * std::sin(x / 83.0F + 1.0F)));
    const float second_path = std::abs(x - (-260.0F + 190.0F * std::sin(z / 270.0F + 0.5F) + 45.0F * std::sin(z / 61.0F)));
    const float path = 1.0F - smoothstep(1.2F, 1.8F, std::min(first_path, second_path));
    color = mix(color, scale(Color{0.27F, 0.20F, 0.12F}, 0.8F + 0.4F * fine), path * (1.0F - 0.7F * rock));
    const float grid_x = std::abs(x - 256.0F * std::round(x / 256.0F));
    const float grid_z = std::abs(z - 256.0F * std::round(z / 256.0F));
    if (std::min(grid_x, grid_z) < 0.3F)
    {
        color = scale(color, 0.6F);
    }

    // The hills' shading, baked: the sun from the north-west.
    const float length = std::sqrt(point.slope_x * point.slope_x + 1.0F + point.slope_z * point.slope_z);
    const float sun = (0.45F * point.slope_x + 0.75F + 0.48F * point.slope_z) / length;
    return scale(color, 0.30F + 0.95F * std::max(sun, 0.0F));
}

/// The terrain's texture as a TiledImageSource: rows made on jobs when the cooker asks for them (R8G8B8A8_SRGB).
class TerrainSource final : public assets::TiledImageSource
{
public:
    TerrainSource(std::uint32_t size,
                  gfx::JobScheduler& jobs) noexcept
        : m_size{size}
        , m_jobs{&jobs}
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

    [[nodiscard]] auto format() const noexcept -> assets::TextureFormat override
    {
        return assets::TextureFormat::R8G8B8A8_SRGB;
    }

    [[nodiscard]] auto read_rows(std::uint32_t first_row,
                                 std::uint32_t rows,
                                 std::span<std::byte> texels) -> std::expected<void, assets::ImportError> override
    {
        // Each texel's center mapped onto the terrain (row 0 at z = -size / 2), a row a job.
        const float meters = TERRAIN_SIZE / static_cast<float>(m_size);
        gfx::for_each_range(m_jobs, rows, 1, [&](std::uint32_t begin, std::uint32_t end) {
            for (std::uint32_t row = begin; row < end; ++row)
            {
                const float z = (static_cast<float>(first_row + row) + 0.5F) * meters - 0.5F * TERRAIN_SIZE;
                std::byte* out = texels.data() + std::size_t{row} * m_size * 4;
                for (std::uint32_t column = 0; column < m_size; ++column)
                {
                    const float x = (static_cast<float>(column) + 0.5F) * meters - 0.5F * TERRAIN_SIZE;
                    const Color color = terrain_color(x, z);
                    out[std::size_t{column} * 4 + 0] = srgb_byte(color.red);
                    out[std::size_t{column} * 4 + 1] = srgb_byte(color.green);
                    out[std::size_t{column} * 4 + 2] = srgb_byte(color.blue);
                    out[std::size_t{column} * 4 + 3] = std::byte{255};
                }
            }
        });
        // Progress every tenth of the rows.
        m_rows += rows;
        const std::uint32_t tenth = m_rows * 10 / m_size;
        if (tenth != m_reported)
        {
            m_reported = tenth;
            std::println("  {} % of the rows made", tenth * 10);
        }
        return {};
    }

private:
    std::uint32_t m_size = 0;
    gfx::JobScheduler* m_jobs = nullptr;
    std::uint32_t m_rows = 0;
    std::uint32_t m_reported = 0;
};

// ================================================================================================= The content

/// What the content is (its stamp) and what cooking it did (the HUD).
struct TerrainContent
{
    std::uint32_t size = 8192;
    assets::TextureEncoding encoding = assets::TextureEncoding::BC1;
    double seconds = 0.0;            ///< Cooking took (0: cooked by an earlier run).
    std::uint32_t tiles = 0;         ///< Tiles cooked.
    std::uint64_t data_bytes = 0;    ///< The tile data's bytes.
    std::uint64_t pack_bytes = 0;    ///< The pack's size.
    std::uint64_t peak_row_bytes = 0; ///< The most row bytes the cooker held at once.
};

/// The stamp's first line: what the pack holds.
auto
content_key(const TerrainContent& content) -> std::string
{
    return std::format("{}, {} texels, {}", CONTENT_VERSION, content.size, gfx::to_string(content.encoding));
}

/// The pack holding the terrain's texture, cooked when it is missing or holds another texture (or when asked).
auto
prepare_content(const std::filesystem::path& root,
                TerrainContent content,
                bool regenerate,
                gfx::JobScheduler& jobs) -> TerrainContent
{
    const std::filesystem::path pack = root / "terrain.gfxpack";
    const std::filesystem::path stamp = root / "content_version.txt";
    std::string written{};
    std::string numbers{};
    if (std::ifstream file{stamp}; file)
    {
        std::getline(file, written);
        std::getline(file, numbers);
    }
    if (!regenerate && written == content_key(content) && std::filesystem::exists(pack))
    {
        // Cooked by an earlier run: what it did is in the stamp's second line.
        std::istringstream line{numbers};
        line >> content.tiles >> content.data_bytes >> content.peak_row_bytes;
        content.pack_bytes = std::filesystem::file_size(pack);
        std::println("terrain.gfxpack holds the texture ({} bytes)", content.pack_bytes);
        return content;
    }

    // The texture cooked from the terrain's rows (a second scheduler makes them: the cooker's runs the encoders).
    std::println("cooking a {} x {} virtual texture ({}) into {}", content.size, content.size, gfx::to_string(content.encoding), asset_examples::path_text(pack));
    const auto start = std::chrono::steady_clock::now();
    gfx::ThreadJobScheduler row_jobs{std::clamp(std::thread::hardware_concurrency() / 2, 2U, 8U)};
    TerrainSource source{content.size, row_jobs};
    const std::array layers{assets::VirtualTextureLayerSource{
        .source = &source, .cook = {.encoding = content.encoding, .content = assets::TextureContent::COLOR, .quality = assets::BlockCompressionQuality::FAST}}};
    const assets::AssetGuid tiles_guid = assets::derive_asset_guid(TERRAIN_GUID, assets::VIRTUAL_TEXTURE_TILES_KEY);
    assets::MemoryTileWriter writer;
    assets::VirtualTextureCookStatistics statistics;
    const std::expected<std::vector<std::byte>, assets::ImportError> head =
        assets::cook_virtual_texture(layers, {.tile_size = assets::VIRTUAL_TEXTURE_TILE_SIZE, .address = assets::VirtualTextureAddress::CLAMP},
                                     assets::AssetKey{.guid = tiles_guid}, writer, &jobs, &statistics);
    if (!head)
    {
        throw std::runtime_error{std::format("the terrain's texture did not cook: {}", head.error().message)};
    }

    // The pack: the head (compressed whole) and the tile data (stored as it is: the provider reads tiles by ranges).
    std::filesystem::create_directories(root);
    {
        assets::PackWriter writer_of_pack{pack};
        writer_of_pack.add(assets::PackEntryDescription{.guid = TERRAIN_GUID,
                                                        .type = assets::AssetTypeId::from_name(assets::VIRTUAL_TEXTURE_ASSET_TYPE_NAME),
                                                        .version = assets::VIRTUAL_TEXTURE_FORMAT_VERSION,
                                                        .path = "terrain/color",
                                                        .bytes = *head});
        writer_of_pack.add(assets::PackEntryDescription{.guid = tiles_guid,
                                                        .type = assets::AssetTypeId::from_name(assets::VIRTUAL_TEXTURE_TILES_TYPE_NAME),
                                                        .version = assets::VIRTUAL_TEXTURE_FORMAT_VERSION,
                                                        .path = "terrain/color/virtual_texture/tiles",
                                                        .compression = assets::CompressionKind::NONE,
                                                        .bytes = writer.bytes()});
        static_cast<void>(writer_of_pack.finish());
    }
    content.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    content.tiles = statistics.tiles;
    content.data_bytes = statistics.data_bytes;
    content.peak_row_bytes = statistics.peak_row_bytes;
    content.pack_bytes = std::filesystem::file_size(pack);
    asset_examples::write_file(stamp, std::format("{}\n{} {} {}\n", content_key(content), content.tiles, content.data_bytes, content.peak_row_bytes));
    std::println("cooked {} tiles ({} bytes of tile data, at most {} bytes of rows held) in {:.2f} s", content.tiles, content.data_bytes,
                 content.peak_row_bytes, content.seconds);
    return content;
}

// ================================================================================================= The renderer

/// terrain.vert's and terrain.frag's push constants (terrain.glsl): 128 bytes.
struct TerrainPush
{
    gfx::Matrix4 view_projection{};
    std::array<float, 4> camera{};
    std::array<float, 4> fog{};
    std::uint32_t table = 0;
    std::uint32_t texture = 0;
    std::uint32_t sampler_index = 0;
    std::uint32_t feedback = 0;
    std::uint32_t frame = 0;
    std::uint32_t flags = 0;
    std::uint32_t grid = 0;
    float water_level = WATER_LEVEL;
};
static_assert(sizeof(TerrainPush) == 128);

/// What the terrain shows.
enum class TerrainView : std::uint8_t
{
    TEXTURE,   ///< The texture.
    LEVELS,    ///< The level each pixel reads, a color each.
    FALLBACKS, ///< Where a coarser tile stands in for the one wanted.
};

constexpr std::array<std::string_view, 3> VIEW_NAMES{"Texture", "Levels read", "Fallbacks"};

/// The terrain's pipeline (no vertex buffer: the grid comes from the vertex index) and the pools' sampler.
class TerrainRenderer
{
public:
    TerrainRenderer(gfx::Device& device,
                    gfx::Format color_format)
        : m_encode_srgb{gfx::format_properties(color_format).numeric_type != gfx::FormatNumericType::SRGB}
    {
        m_vertex = device.create_shader_module(asset_examples::shaders::terrain_vert);
        m_fragment = device.create_shader_module(asset_examples::shaders::terrain_frag);
        const std::array formats{color_format};
        m_pipeline = device.create_graphics_pipeline(
            {.vertex_shader = m_vertex->handle(),
             .fragment_shader = m_fragment->handle(),
             .color_formats = formats,
             .depth_format = asset_examples::DEPTH_FORMAT,
             .state = {.rasterization = {.cull_mode = gfx::CullMode::NONE},
                       .depth_stencil = {.depth_test = true, .depth_write = true, .depth_compare = gfx::CompareOperation::GREATER_OR_EQUAL},
                       .debug_name = "virtual-texture terrain"}});
        // The pools have one level and borders: linear filtering, clamped to the slot's edge by the coordinates themselves.
        m_sampler = device.create_sampler({.mipmap_mode = gfx::SamplerMipmapMode::NEAREST,
                                           .address_mode_u = gfx::SamplerAddressMode::CLAMP_TO_EDGE,
                                           .address_mode_v = gfx::SamplerAddressMode::CLAMP_TO_EDGE,
                                           .address_mode_w = gfx::SamplerAddressMode::CLAMP_TO_EDGE,
                                           .maximum_level_of_detail = 0.0F,
                                           .debug_name = "virtual-texture pools"});
    }

    /// Draws the grid of @p grid² cells sampling the texture @p texture through page table @p table.
    void draw(gfx::RenderingCommands& commands,
              const gfx::camera::Camera& camera,
              std::uint32_t table,
              std::uint32_t texture,
              std::uint32_t feedback,
              std::uint64_t frame,
              std::uint32_t grid,
              TerrainView view,
              bool write_feedback) const
    {
        const gfx::Vector3 eye = camera.position();
        const TerrainPush push{.view_projection = camera.view_projection(),
                               .camera = {eye.x, eye.y, eye.z, TERRAIN_SIZE},
                               .fog = {0.46F, 0.55F, 0.66F, 0.00045F},
                               .table = table,
                               .texture = texture,
                               .sampler_index = m_sampler->bindless_index().value(),
                               .feedback = feedback,
                               .frame = static_cast<std::uint32_t>(frame),
                               .flags = (m_encode_srgb ? 1U : 0U) | (static_cast<std::uint32_t>(view) << 1U) | (write_feedback ? 8U : 0U),
                               .grid = grid};
        commands.bind_pipeline(m_pipeline->handle());
        commands.push_constants(push);
        commands.draw({.vertex_count = grid * grid * 6});
    }

private:
    bool m_encode_srgb = false;
    std::unique_ptr<gfx::ShaderModule> m_vertex{};
    std::unique_ptr<gfx::ShaderModule> m_fragment{};
    std::unique_ptr<gfx::GraphicsPipeline> m_pipeline{};
    std::unique_ptr<gfx::Sampler> m_sampler{};
};

// ================================================================================================= The example

/// The scripted run's phases.
enum class Phase : std::uint8_t
{
    LOADING,   ///< Until the texture is READY (its tail resident in every page-table copy).
    OVERVIEW,  ///< High above: until every tile the view wants is resident.
    FLIGHT,    ///< A low flight across the terrain (a fixed number of frames).
    SETTLE,    ///< Hovering where the flight ended: until every tile the view wants is resident.
    PRESSURE,  ///< A GPU budget a third of what is resident: until the provider evicted and raised the mip bias.
    RELAX,     ///< The budget lifted: until the bias is back to 0 and every tile wanted is resident again.
    DONE,      ///< A few more frames.
};

/// Frames of the low flight.
constexpr std::uint64_t FLIGHT_FRAMES = 360;

/// Values kept for the HUD's plots.
constexpr std::size_t PLOT_HISTORY = 240;

/// Everything the example runs.
struct Example
{
    asset_examples::ExampleApplication& app;
    TerrainContent content;
    std::uint32_t grid;
    gfx::ThreadJobScheduler jobs;
    asset_examples::MountedPack pack;
    assets::AssetManager manager;
    assets::GraphicsGpuSink sink;
    assets::ResidencyGovernor governor;
    assets::VirtualTextureFeedbackReadback feedback;
    std::optional<assets::VirtualTextureProvider> provider{};
    TerrainRenderer renderer;

    assets::AssetReference<assets::VirtualTextureAsset> head{};
    assets::VirtualTextureHandle texture{};
    std::uint32_t texture_index = 0;
    std::uint64_t pumps = 0;
    std::optional<std::uint64_t> first_feedback_frame{};
    double ready_at = -1.0;

    // The HUD's controls.
    std::size_t view = 0;
    bool write_feedback = true;
    bool budgeted = false;
    float budget_mebibytes = 4.0F;

    // What the last frames read back and did.
    std::uint32_t feedback_appended = 0;
    std::uint64_t feedback_overflows = 0;
    std::uint32_t finest_wanted = assets::MAXIMUM_VIRTUAL_TEXTURE_LEVELS;
    std::deque<float> misses_history{};
    std::deque<float> resident_history{};

    // The script.
    Phase phase = Phase::LOADING;
    double phase_started = 0.0;
    std::uint64_t phase_frame = 0;
    std::uint32_t flight_misses = 0;
    std::uint64_t budget_bytes = 0;
    std::uint64_t done_frames = 0;

    Example(asset_examples::ExampleApplication& application,
            const std::filesystem::path& root,
            TerrainContent cooked,
            std::uint32_t cells)
        : app{application}
        , content{cooked}
        , grid{cells}
        , jobs{std::clamp(std::thread::hardware_concurrency() / 2, 2U, 8U)}
        , pack{root / "terrain.gfxpack"}
        , manager{{.source = &pack.source(), .jobs = &jobs}}
        , sink{{.device = &application.device(), .queue_type = gfx::QueueType::TRANSFER, .frames_in_flight = FEEDBACK_FRAMES, .debug_name = "virtual texture"}}
        , governor{assets::ResidencyGovernorDescription{}}
        , feedback{{.device = &application.device(), .capacity = FEEDBACK_CAPACITY, .frames_in_flight = FEEDBACK_FRAMES, .debug_name = "terrain feedback"}}
        , renderer{application.device(), application.color_format()}
    {
        // The head through the asset manager (no GPU part: the provider makes the pools and page tables).
        manager.register_type<assets::VirtualTextureAsset>();
        head = manager.request<assets::VirtualTextureAsset>(TERRAIN_GUID, {.priority = assets::RequestPriority::HIGH});
    }

    /// The provider, once the head is READY: a pool for the texture's tile size and format, the texture added.
    void start_streaming()
    {
        const assets::VirtualTextureView& view_of_head = manager.get(head).view;
        provider.emplace(assets::VirtualTextureProviderDescription{
            .filesystem = &pack.filesystem(),
            .sink = &sink,
            .scheduler = &jobs,
            .pools = {{.tile_size = view_of_head.tile_size(), .formats = {view_of_head.layer(0).format}}},
            .maximum_textures = 4,
            .page_table_entries = std::max(view_of_head.tile_count(), 1024U),
            .name = "terrain"});
        governor.add(*provider);
        const std::expected<assets::VirtualTextureHandle, assets::AssetError> added = provider->add_texture(view_of_head);
        if (!added)
        {
            throw std::runtime_error{std::format("the terrain's texture cannot stream: {}", added.error().message)};
        }
        texture = *added;
        texture_index = provider->information(texture)->index;
    }

    /// The frame before the GPU's: the head's load, the script, the HUD.
    auto update(const ExampleFrame& frame,
                gfx::ui::UiFrame& ui) -> bool
    {
        manager.pump(++pumps);
        manager.pump(++pumps);
        if (!provider && manager.state(head) == assets::AssetState::READY)
        {
            start_streaming();
        }
        if (provider && ready_at < 0.0 && provider->state(texture) == assets::VirtualTextureState::READY)
        {
            ready_at = frame.time;
        }
        if (app.options().script)
        {
            advance_script(frame);
        }
        interface(ui);
        return phase != Phase::DONE || done_frames++ < 30;
    }

    /// Before the scene's pass: the feedback of the frame FRAMES_IN_FLIGHT ago (it completed: the frame timeline waited for
    /// it) given to the provider, the governor's pressure, the provider's update (its loads, uploads and this frame's page-table
    /// copy), this frame's feedback buffer cleared.
    void prepare(gfx::GraphicsRecorder& recorder,
                 const ExampleFrame& frame)
    {
        if (!provider)
        {
            return;
        }
        if (first_feedback_frame && frame.gpu_frame >= *first_feedback_frame + FEEDBACK_FRAMES)
        {
            const std::uint64_t read = frame.gpu_frame - FEEDBACK_FRAMES;
            const std::span<const assets::VirtualTextureFeedback> entries = feedback.entries(read);
            feedback_appended = feedback.appended(read);
            feedback_overflows += feedback_appended > entries.size() ? 1U : 0U;
            finest_wanted = assets::MAXIMUM_VIRTUAL_TEXTURE_LEVELS;
            for (const assets::VirtualTextureFeedback entry : entries)
            {
                finest_wanted = std::min(finest_wanted, assets::virtual_texture_feedback_tile(entry).level);
            }
            provider->submit_feedback(entries);
        }
        static_cast<void>(governor.update());
        provider->update(frame.gpu_frame);
        feedback.record_reset(recorder, frame.gpu_frame);
        first_feedback_frame = first_feedback_frame.value_or(frame.gpu_frame);

        const assets::VirtualTextureStatistics& statistics = provider->statistics();
        const auto keep = [](std::deque<float>& history, float value) {
            history.push_back(value);
            if (history.size() > PLOT_HISTORY)
            {
                history.pop_front();
            }
        };
        keep(misses_history, static_cast<float>(statistics.misses));
        keep(resident_history, static_cast<float>(statistics.resident_tiles));
    }

    /// The terrain, once the provider streams.
    void draw(gfx::RenderingCommands& commands,
              const ExampleFrame& frame)
    {
        if (!provider)
        {
            return;
        }
        renderer.draw(commands, app.camera(), sink.shader_index(provider->current_page_table()), texture_index, feedback.shader_index(frame.gpu_frame),
                      frame.gpu_frame, grid, static_cast<TerrainView>(view), write_feedback);
    }

    /// After the passes: this frame's feedback copied for the CPU.
    void finish(gfx::GraphicsRecorder& recorder,
                const ExampleFrame& frame)
    {
        if (provider)
        {
            feedback.record_readback(recorder, frame.gpu_frame);
        }
    }

    void advance_script(const ExampleFrame& frame);
    void interface(gfx::ui::UiFrame& ui);
};

/// The flight's camera at @p t in [0, 1]: from the west to the east of the terrain, 40 m above the ground, looking ahead and down.
auto
flight_pose(float t) -> std::pair<gfx::Vector3, float>
{
    const gfx::Vector3 from{.x = -700.0F, .z = -320.0F};
    const gfx::Vector3 to{.x = 520.0F, .z = 380.0F};
    const float x = std::lerp(from.x, to.x, t);
    const float z = std::lerp(from.z, to.z, t);
    // Higher where the ground ahead rises, so the camera never dips into a hill.
    float ground = surface_height(x, z);
    for (const float ahead : {10.0F, 25.0F, 50.0F})
    {
        ground = std::max(ground, surface_height(x + ahead * (to.x - from.x) / 1400.0F, z + ahead * (to.z - from.z) / 1400.0F));
    }
    const float yaw = std::atan2(-(to.x - from.x), -(to.z - from.z));
    return {gfx::Vector3{.x = x, .y = ground + 40.0F, .z = z}, yaw};
}

void
Example::advance_script(const ExampleFrame& frame)
{
    // Each phase waits for what it expects, within a time limit (paced by the window: generous); a phase that times out fails
    // its check and moves on.
    asset_examples::ScriptChecks& checks = app.checks();
    const double elapsed = frame.time - phase_started;
    const std::uint64_t frames = frame.index - phase_frame;
    const auto next = [&](Phase phase_now) {
        phase = phase_now;
        phase_started = frame.time;
        phase_frame = frame.index;
    };
    if (!provider)
    {
        if (elapsed > 120.0)
        {
            checks.check(false, std::format("the texture's head loads (state {})", manager.state(head)));
            next(Phase::DONE);
        }
        return;
    }
    const assets::VirtualTextureStatistics& statistics = provider->statistics();
    // Every tile the last feedback named is resident (in a frame that wrote feedback after a few updates of the phase).
    const bool settled = frames > 8 && statistics.unique_tiles > 0 && statistics.misses == 0;
    switch (phase)
    {
        case Phase::LOADING:
            if (provider->state(texture) == assets::VirtualTextureState::READY || elapsed > 120.0)
            {
                const std::optional<assets::VirtualTextureInformation> information = provider->information(texture);
                const assets::VirtualTextureView& view_of_head = manager.get(head).view;
                checks.check(provider->state(texture) == assets::VirtualTextureState::READY,
                             std::format("the texture is READY, its tail in every page-table copy ({:.0f} ms)", elapsed * 1000.0));
                checks.check(information && information->levels == view_of_head.level_count() && information->tiles == view_of_head.tile_count(),
                             std::format("{} levels, {} tiles, as the head says", view_of_head.level_count(), view_of_head.tile_count()));
                app.aim({.x = 0.0F, .y = 0.0F, .z = 0.0F}, 1700.0F, 0.6F, -0.85F);
                next(Phase::OVERVIEW);
            }
            break;
        case Phase::OVERVIEW:
            if (settled || elapsed > 60.0)
            {
                checks.check(settled, std::format("high above, every tile the view wants is resident after {} frames ({} tiles fed back)", frames,
                                                  statistics.unique_tiles));
                checks.check(statistics.total_uploaded > 1 && finest_wanted > 0,
                             std::format("{} tiles uploaded; the overview wants level {} at the finest, not 0", statistics.total_uploaded, finest_wanted));
                next(Phase::FLIGHT);
            }
            break;
        case Phase::FLIGHT:
        {
            const float t = static_cast<float>(frames) / static_cast<float>(FLIGHT_FRAMES);
            const auto [position, yaw] = flight_pose(std::min(t, 1.0F));
            app.place(position, yaw, -0.32F);
            flight_misses = std::max(flight_misses, statistics.misses);
            if (frames >= FLIGHT_FRAMES)
            {
                checks.check(statistics.total_uploaded > 0, std::format("the low flight streamed tiles in (at most {} tiles missing at a frame)", flight_misses));
                next(Phase::SETTLE);
            }
            break;
        }
        case Phase::SETTLE:
            if (settled || elapsed > 60.0)
            {
                checks.check(settled, std::format("hovering, every tile the view wants is resident after {} frames ({} tiles fed back)", frames,
                                                  statistics.unique_tiles));
                checks.check(finest_wanted == 0, std::format("the low view wants the finest level (level {})", finest_wanted));
                // A budget a third of what is resident: the governor's pressure on the provider.
                budget_bytes = std::max<std::uint64_t>(provider->usage(assets::MemoryTier::GPU) / 3, 1);
                budgeted = true;
                budget_mebibytes = static_cast<float>(budget_bytes) / (1024.0F * 1024.0F);
                governor.set_budget(assets::MemoryTier::GPU, budget_bytes);
                next(Phase::PRESSURE);
            }
            break;
        case Phase::PRESSURE:
        {
            const std::uint64_t held = provider->usage(assets::MemoryTier::GPU);
            if ((statistics.mip_bias > 0 && held <= budget_bytes && frames > 8) || elapsed > 60.0)
            {
                checks.check(statistics.mip_bias > 0, std::format("under a budget of {:.2f} MiB the mip bias went up to {}", budget_mebibytes, statistics.mip_bias));
                checks.check(held <= budget_bytes && statistics.total_evicted > 0,
                             std::format("tiles were evicted ({}): {:.2f} MiB held", statistics.total_evicted, static_cast<double>(held) / (1024.0 * 1024.0)));
                budgeted = false;
                governor.set_budget(assets::MemoryTier::GPU, 0);
                next(Phase::RELAX);
            }
            break;
        }
        case Phase::RELAX:
            if ((statistics.mip_bias == 0 && settled) || elapsed > 300.0)
            {
                checks.check(statistics.mip_bias == 0, std::format("the budget lifted, the mip bias is back to 0 after {} frames", frames));
                checks.check(settled && finest_wanted == 0, "every tile of the finest level the view wants is resident again");
                checks.check(statistics.total_failures == 0, std::format("no tile failed to load ({} uploaded, {} evicted)", statistics.total_uploaded,
                                                                         statistics.total_evicted));
                checks.check(feedback_overflows == 0, "no frame wrote more feedback than its buffer holds");
                next(Phase::DONE);
            }
            break;
        case Phase::DONE:
            break;
    }
}

void
Example::interface(gfx::ui::UiFrame& ui)
{
    // The HUD: the texture, the provider's residency and feedback, the controls.
    ui.set_next_window_position({.x = 12.0F, .y = 12.0F}, gfx::ui::UiCondition::ONCE);
    ui.set_next_window_background_alpha(0.85F);
    if (ui.begin_window("Virtual texture", gfx::ui::UiWindowFlag::ALWAYS_AUTO_RESIZE))
    {
        ui.text("Terrain {:.0f} m across, colored by one {} x {} texture ({:.2f} m a texel)", TERRAIN_SIZE, content.size, content.size,
                TERRAIN_SIZE / static_cast<float>(content.size));
        ui.text("Pack: {:.1f} MiB, {} tiles{}", static_cast<double>(content.pack_bytes) / (1024.0 * 1024.0), content.tiles,
                content.seconds > 0.0 ? std::format(" cooked in {:.1f} s (rows held at most {:.1f} MiB)", content.seconds,
                                                    static_cast<double>(content.peak_row_bytes) / (1024.0 * 1024.0))
                                      : std::string{" (cooked by an earlier run)"});
        if (!provider)
        {
            ui.text("Loading the head: {}", manager.state(head));
        }
        else
        {
            const assets::VirtualTextureView& view_of_head = manager.get(head).view;
            const assets::VirtualTextureStatistics& statistics = provider->statistics();
            ui.text("{} levels of {} texel tiles, {} format; {}{}", view_of_head.level_count(), view_of_head.tile_size(), view_of_head.layer(0).format,
                    provider->state(texture), ready_at >= 0.0 ? std::format(" after {:.0f} ms", ready_at * 1000.0) : std::string{});
            if (ui.collapsing_header("Residency", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                ui.progress_bar(statistics.capacity_tiles == 0 ? 0.0F : static_cast<float>(statistics.resident_tiles) / static_cast<float>(statistics.capacity_tiles),
                                {.x = 360.0F},
                                std::format("{} of {} slots, {:.1f} MiB", statistics.resident_tiles, statistics.capacity_tiles,
                                            static_cast<double>(statistics.resident_bytes) / (1024.0 * 1024.0)));
                ui.text("{} reads running, {} tiles waiting to load", statistics.loads_in_flight, statistics.requests);
                ui.text("This frame: {} uploaded, {} evicted, {} prefetched; in all {} uploaded, {} evicted, {} failed", statistics.tiles_uploaded,
                        statistics.tiles_evicted, statistics.prefetches_started, statistics.total_uploaded, statistics.total_evicted, statistics.total_failures);
                ui.text("Page table: {} copies of {:.1f} KiB, {:.1f} KiB written this frame", provider->copies(),
                        static_cast<double>(provider->page_table_words().size() * 4) / 1024.0, static_cast<double>(statistics.page_table_bytes) / 1024.0);
                ui.text("Mip bias: {}", statistics.mip_bias);
                const std::vector<float> resident{resident_history.begin(), resident_history.end()};
                ui.plot_lines("resident tiles", resident, {.minimum = 0.0F});
            }
            if (ui.collapsing_header("Feedback", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                ui.text("{} entries read back, {} distinct tiles: {} resident, {} missing", feedback_appended, statistics.unique_tiles, statistics.hits,
                        statistics.misses);
                ui.text("Hit rate over the run {:.1f} %; finest level wanted {}", statistics.hit_rate() * 100.0,
                        finest_wanted < assets::MAXIMUM_VIRTUAL_TEXTURE_LEVELS ? std::format("{}", finest_wanted) : std::string{"-"});
                ui.text("Tiles resident within {} updates of their first request (half), {} (95 %)", statistics.resolve_percentile(0.5),
                        statistics.resolve_percentile(0.95));
                const std::vector<float> misses{misses_history.begin(), misses_history.end()};
                ui.plot_lines("tiles missing", misses, {.minimum = 0.0F});
            }
            if (ui.collapsing_header("Controls", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                ui.combo("View", view, VIEW_NAMES);
                ui.checkbox("Feedback (off: what is resident stays)", write_feedback);
                if (ui.checkbox("GPU budget", budgeted))
                {
                    governor.set_budget(assets::MemoryTier::GPU, budgeted ? static_cast<std::uint64_t>(budget_mebibytes * 1024.0F * 1024.0F) : 0);
                }
                if (ui.slider("MiB", budget_mebibytes, 0.25F, 16.0F, "{:.2f}") && budgeted)
                {
                    governor.set_budget(assets::MemoryTier::GPU, static_cast<std::uint64_t>(budget_mebibytes * 1024.0F * 1024.0F));
                }
                ui.text("Pressure: {}", governor.report().tier(assets::MemoryTier::GPU).pressure);
                ui.text_wrapped("Right drag turns, middle drag pans, the wheel zooms; F flies (W A S D, Q E).");
            }
        }
    }
    ui.end_window();
}

/// The value of --texture-size (a power of two, 1024 to 32768).
auto
texture_size_option(std::vector<std::string>& extra) -> std::uint32_t
{
    const std::optional<std::string> text = asset_examples::take_option(extra, "--texture-size");
    if (!text)
    {
        return 8192;
    }
    std::uint32_t size = 0;
    const auto parsed = std::from_chars(text->data(), text->data() + text->size(), size);
    if (parsed.ec != std::errc{} || !std::has_single_bit(size) || size < 1024 || size > 32768)
    {
        throw std::invalid_argument{std::format("--texture-size takes a power of two from 1024 to 32768, not '{}'", *text)};
    }
    return size;
}

} // namespace

auto
main(int argc,
     char** argv) -> int
{
    try
    {
        std::expected<asset_examples::ExampleOptions, std::string> options =
            asset_examples::parse_example_options(std::span<char* const>{argv, static_cast<std::size_t>(argc)}, GFX_ASSET_EXAMPLE_CONTENT);
        if (!options)
        {
            std::println(std::cerr, "{}", options.error());
            return 2;
        }
        TerrainContent content{.size = texture_size_option(options->extra)};
        std::uint32_t grid = 512;
        if (const std::optional<std::string> text = asset_examples::take_option(options->extra, "--grid"))
        {
            const auto parsed = std::from_chars(text->data(), text->data() + text->size(), grid);
            if (parsed.ec != std::errc{} || grid < 16 || grid > 2048)
            {
                std::println(std::cerr, "--grid takes 16 to 2048 cells, not '{}'", *text);
                return 2;
            }
        }
        if (const std::optional<std::string> encoding = asset_examples::take_option(options->extra, "--encoding"))
        {
            if (*encoding != "bc1" && *encoding != "bc7")
            {
                std::println(std::cerr, "--encoding takes bc1 or bc7, not '{}'", *encoding);
                return 2;
            }
            content.encoding = *encoding == "bc1" ? assets::TextureEncoding::BC1 : assets::TextureEncoding::BC7;
        }
        if (!options->extra.empty())
        {
            std::println(std::cerr, "unknown option '{}'", options->extra.front());
            return 2;
        }
        const std::filesystem::path root = options->content;
        {
            gfx::ThreadJobScheduler cook_jobs{std::clamp(std::thread::hardware_concurrency() / 2, 2U, 8U)};
            content = prepare_content(root, content, options->regenerate, cook_jobs);
        }

        asset_examples::ExampleApplication app{{.title = "gfx virtual texture",
                                                .font = asset_examples::example_font,
                                                .font_size = 13.0F,
                                                .orbit = {.target = {.x = 0.0F, .y = 0.0F, .z = 0.0F},
                                                          .distance = 1700.0F,
                                                          .yaw = 0.6F,
                                                          .pitch = -0.85F,
                                                          .minimum_distance = 5.0F,
                                                          .maximum_distance = 6000.0F},
                                                .fly_speed = 60.0F},
                                               std::move(*options)};
        Example example{app, root, content, grid};
        return app.run({.update = [&](const ExampleFrame& frame, gfx::ui::UiFrame& ui) { return example.update(frame, ui); },
                        .prepare = [&](gfx::GraphicsRecorder& recorder, const ExampleFrame& frame) { example.prepare(recorder, frame); },
                        .draw = [&](gfx::RenderingCommands& commands, const ExampleFrame& frame) { example.draw(commands, frame); },
                        .finish = [&](gfx::GraphicsRecorder& recorder, const ExampleFrame& frame) { example.finish(recorder, frame); },
                        .synchronize = [&](const ExampleFrame&, std::vector<gfx::TimelineSemaphoreWait>& waits, std::vector<gfx::TimelineSemaphoreSignal>&)
                        { waits.push_back(example.sink.submissions_wait()); }});
    }
    catch (const asset_examples::ExampleSkipped& skipped)
    {
        std::println("{}", skipped.what());
        return 77;
    }
    catch (const std::exception& error)
    {
        std::println(std::cerr, "gfx_virtual_texture_example: {}", error.what());
        return 1;
    }
}
