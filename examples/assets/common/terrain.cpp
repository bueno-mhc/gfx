/// @file terrain.cpp
/// @brief The asset examples' terrain: the height field, the colors' tiled source, the texture's cooking, the renderer.
module asset_examples.terrain;

import std;
import gfx.core.jobs;
import asset_examples.application;
import asset_examples.content;
import asset_examples.shaders;

namespace asset_examples
{

namespace
{

namespace assets = gfx::assets;

/// Written into the content's stamp with the size and encoding: content of another version is cooked again.
constexpr std::string_view CONTENT_VERSION = "virtual texture 1";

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

/// The stamp's first line: what the pack holds.
auto
content_key(const TerrainContent& content) -> std::string
{
    return std::format("{}, {} texels, {}", CONTENT_VERSION, content.size, gfx::to_string(content.encoding));
}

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

} // namespace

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

auto
prepare_terrain_texture(const std::filesystem::path& root,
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

TerrainRenderer::TerrainRenderer(gfx::Device& device,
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

void
TerrainRenderer::draw(gfx::RenderingCommands& commands,
                      const gfx::camera::Camera& camera,
                      const TerrainDraw& what) const
{
    const gfx::Vector3 eye = camera.position();
    const TerrainPush push{.view_projection = camera.view_projection(),
                           .camera = {eye.x, eye.y, eye.z, TERRAIN_SIZE},
                           .fog = {0.46F, 0.55F, 0.66F, 0.00045F},
                           .table = what.table,
                           .texture = what.texture,
                           .sampler_index = m_sampler->bindless_index().value(),
                           .feedback = what.feedback,
                           .frame = static_cast<std::uint32_t>(what.frame),
                           .flags = (m_encode_srgb ? 1U : 0U) | (static_cast<std::uint32_t>(what.view) << 1U) | (what.write_feedback ? 8U : 0U),
                           .grid = what.grid};
    commands.bind_pipeline(m_pipeline->handle());
    commands.push_constants(push);
    commands.draw({.vertex_count = what.grid * what.grid * 6});
}

} // namespace asset_examples
