// Virtual textures in the renderer's materials (render-design.md R9) on every GPU of the machine, with the validation layers and
// synchronization validation: noise textures cooked by gfx::asset_import, streamed by a VirtualTextureProvider into a GraphicsGpuSink
// and sampled by the resolve through gfx::renderer_assets's TexturePageSource. Once the tiles the views' feedback asks for are
// resident, every pixel's base color is the CPU's sampling of the exported levels (trilinear, anisotropic, wrapped and clamped);
// one feedback buffer streams textures and virtualized geometry together as two buffers do.
#include <gtest/gtest.h>

#include "renderer_test_support.hpp"
#include "lit_reader.hpp"
#include "geometry_test_support.hpp"

import gfx.core.binary;

namespace
{

using namespace gfx::tests::renderer_geometry;
using gfx::renderer_assets::StreamingFeedback;
using gfx::renderer_assets::StreamingFeedbackDescription;
using gfx::renderer_assets::TexturePageSource;
using gfx::renderer_assets::TexturePageSourceDescription;
using gfx::tests::renderer_lit::LitReadback;
using gfx::tests::renderer_lit::LitReader;
using gfx::tests::TestVirtualTexture;

constexpr std::uint32_t TILE = 64;
constexpr Extent PLANE_EXTENT{.width = 256, .height = 128, .depth = 1};

/// A procedural RGBA8 image: a hash per texel (neighbors unrelated, so a texel read from the wrong place or level shows).
class NoiseSource final : public assets::TiledImageSource
{
public:
    NoiseSource(std::uint32_t width,
                std::uint32_t height,
                std::uint32_t seed) noexcept
        : m_width{width}
        , m_height{height}
        , m_seed{seed}
    {
    }

    [[nodiscard]] auto width() const noexcept -> std::uint32_t override
    {
        return m_width;
    }

    [[nodiscard]] auto height() const noexcept -> std::uint32_t override
    {
        return m_height;
    }

    [[nodiscard]] auto format() const noexcept -> assets::TextureFormat override
    {
        return assets::TextureFormat::R8G8B8A8_UNORM;
    }

    [[nodiscard]] auto read_rows(std::uint32_t first_row,
                                 std::uint32_t rows,
                                 std::span<std::byte> texels) -> std::expected<void, assets::ImportError> override
    {
        for (std::uint32_t y = 0; y < rows; ++y)
        {
            for (std::uint32_t x = 0; x < m_width; ++x)
            {
                std::uint32_t value = m_seed * 0x9E3779B1U ^ (x * 0x85EBCA6BU) ^ ((first_row + y) * 0xC2B2AE35U);
                value ^= value >> 15U;
                value *= 0x2C1B3C6DU;
                value ^= value >> 12U;
                gfx::store_little_endian<std::uint32_t>(texels, (std::size_t{y} * m_width + x) * 4, value);
            }
        }
        return {};
    }

private:
    std::uint32_t m_width = 0;
    std::uint32_t m_height = 0;
    std::uint32_t m_seed = 0;
};

/// A level of a cooked texture, exported (RGBA8), filtered on the CPU as the GPU's sampler does.
struct LevelImage
{
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::byte> texels{};

    [[nodiscard]] auto texel(std::int64_t x,
                             std::int64_t y,
                             std::uint32_t channel,
                             assets::VirtualTextureAddress address) const -> double
    {
        const auto wrap = [](std::int64_t value, std::int64_t size) { return ((value % size) + size) % size; };
        const std::int64_t column = address == assets::VirtualTextureAddress::WRAP ? wrap(x, width) : std::clamp<std::int64_t>(x, 0, width - 1);
        const std::int64_t row = address == assets::VirtualTextureAddress::WRAP ? wrap(y, height) : std::clamp<std::int64_t>(y, 0, height - 1);
        return std::to_integer<std::uint32_t>(texels[static_cast<std::size_t>((row * width + column) * 4 + channel)]) / 255.0;
    }

    /// The bilinear sample at (@p u, @p v).
    [[nodiscard]] auto bilinear(double u,
                                double v,
                                assets::VirtualTextureAddress address) const -> std::array<double, 4>
    {
        if (address == assets::VirtualTextureAddress::WRAP)
        {
            u -= std::floor(u);
            v -= std::floor(v);
        }
        else
        {
            u = std::clamp(u, 0.0, 1.0);
            v = std::clamp(v, 0.0, 1.0);
        }
        const double x = u * width - 0.5;
        const double y = v * height - 0.5;
        const double left = std::floor(x);
        const double top = std::floor(y);
        const double fx = x - left;
        const double fy = y - top;
        const auto column = static_cast<std::int64_t>(left);
        const auto row = static_cast<std::int64_t>(top);
        std::array<double, 4> color{};
        for (std::uint32_t channel = 0; channel < 4; ++channel)
        {
            const double upper = texel(column, row, channel, address) * (1 - fx) + texel(column + 1, row, channel, address) * fx;
            const double lower = texel(column, row + 1, channel, address) * (1 - fx) + texel(column + 1, row + 1, channel, address) * fx;
            color[channel] = upper * (1 - fy) + lower * fy;
        }
        return color;
    }
};

/// A cooked noise texture and the exported levels of each of its layers.
struct CookedTexture
{
    TestVirtualTexture texture{};
    assets::VirtualTextureView view{};
    assets::VirtualTextureAddress address = assets::VirtualTextureAddress::CLAMP;
    std::vector<std::vector<LevelImage>> layers{};
    assets::VirtualTextureHandle handle{};
};

/// A virtual texture of @p layer_count layers of noise (each its own), RGBA8 kept as it is, in tiles of TILE.
auto
cook_noise(std::uint32_t seed,
           std::uint32_t width,
           std::uint32_t height,
           assets::VirtualTextureAddress address,
           std::uint32_t layer_count = 1) -> std::unique_ptr<CookedTexture>
{
    auto cooked = std::make_unique<CookedTexture>();
    cooked->address = address;
    cooked->texture = TestVirtualTexture{.guid = gfx::tests::guid(2 * seed, 0x9A), .data_guid = gfx::tests::guid(2 * seed + 1, 0x9A)};
    std::vector<std::unique_ptr<NoiseSource>> sources;
    std::vector<assets::VirtualTextureLayerSource> layers;
    for (std::uint32_t layer = 0; layer < layer_count; ++layer)
    {
        sources.push_back(std::make_unique<NoiseSource>(width, height, seed + 1000 * layer));
        layers.push_back({.source = sources.back().get(), .cook = {.encoding = assets::TextureEncoding::KEEP, .content = assets::TextureContent::DATA}});
    }
    assets::MemoryTileWriter writer;
    const std::expected<std::vector<std::byte>, assets::ImportError> head =
        assets::cook_virtual_texture(layers, {.tile_size = TILE, .address = address}, assets::AssetKey{.guid = cooked->texture.data_guid}, writer);
    if (!head)
    {
        ADD_FAILURE() << head.error().message;
        return cooked;
    }
    cooked->texture.head = *head;
    cooked->texture.data = writer.take();
    const std::expected<assets::VirtualTextureView, assets::AssetError> view = assets::VirtualTextureView::parse(cooked->texture.head);
    if (!view)
    {
        ADD_FAILURE() << view.error().message;
        return cooked;
    }
    cooked->view = *view;
    assets::MemoryTileReader reader{cooked->texture.data};
    for (std::uint32_t layer = 0; layer < layer_count; ++layer)
    {
        const std::expected<assets::TextureAsset, assets::AssetError> exported = assets::export_virtual_texture(cooked->view, reader, layer);
        if (!exported)
        {
            ADD_FAILURE() << exported.error().message;
            return cooked;
        }
        std::vector<LevelImage>& levels = cooked->layers.emplace_back();
        for (std::uint32_t level = 0; level < exported->mip_levels; ++level)
        {
            const std::uint32_t level_width = std::max(1U, exported->width >> level);
            const std::uint32_t level_height = std::max(1U, exported->height >> level);
            const auto offset = static_cast<std::ptrdiff_t>(exported->level_offset(level));
            levels.push_back(LevelImage{.width = level_width,
                                        .height = level_height,
                                        .texels = {exported->texels.begin() + offset,
                                                   exported->texels.begin() + offset + std::ptrdiff_t{level_width} * level_height * 4}});
        }
    }
    return cooked;
}

struct Double2
{
    double x = 0.0;
    double y = 0.0;
};

/// gfx/renderer/virtual_texture.glsl's virtual_texture_trilinear() on the exported levels of layer @p layer (every tile resident).
auto
trilinear(const CookedTexture& texture,
          std::uint32_t layer,
          Double2 uv,
          double lod) -> std::array<double, 4>
{
    const std::vector<LevelImage>& images = texture.layers[layer];
    const auto levels = static_cast<std::uint32_t>(images.size());
    const double clamped = std::max(lod, 0.0);
    const auto finer = static_cast<std::uint32_t>(std::floor(clamped));
    const double blend = clamped - std::floor(clamped);
    const std::array<double, 4> first = images[std::min(finer, levels - 1)].bilinear(uv.x, uv.y, texture.address);
    if (blend == 0.0 || finer + 1 >= levels)
    {
        return first;
    }
    const std::array<double, 4> second = images[finer + 1].bilinear(uv.x, uv.y, texture.address);
    std::array<double, 4> mixed{};
    for (std::size_t channel = 0; channel < 4; ++channel)
    {
        mixed[channel] = first[channel] + (second[channel] - first[channel]) * blend;
    }
    return mixed;
}

/// gfx/renderer/virtual_texture.glsl's virtual_texture_sample() of layer @p layer with mip bias @p bias, and the samples it took.
auto
sample(const CookedTexture& texture,
       std::uint32_t layer,
       Double2 uv,
       Double2 uv_dx,
       Double2 uv_dy,
       std::uint32_t bias,
       std::uint32_t* taken = nullptr) -> std::array<double, 4>
{
    const double width = texture.layers[layer].front().width;
    const double height = texture.layers[layer].front().height;
    const Double2 dx{.x = uv_dx.x * width, .y = uv_dx.y * height};
    const Double2 dy{.x = uv_dy.x * width, .y = uv_dy.y * height};
    const double length_x = dx.x * dx.x + dx.y * dx.y;
    const double length_y = dy.x * dy.x + dy.y * dy.y;
    const Double2 major = length_x >= length_y ? uv_dx : uv_dy;
    const double major_length = std::sqrt(std::max(length_x, length_y));
    const double minor_length = std::sqrt(std::min(length_x, length_y));
    const double samples = std::clamp(std::ceil(major_length / std::max(minor_length, 1.0e-10) - RENDERER_ANISOTROPY_TOLERANCE_256THS / 256.0), 1.0, double{RENDERER_MAXIMUM_ANISOTROPY});
    const double lod = std::log2(std::max(major_length / samples, 1.0e-10)) + bias;
    if (taken != nullptr)
    {
        *taken = static_cast<std::uint32_t>(samples);
    }
    std::array<double, 4> sum{};
    for (std::uint32_t index = 0; index < static_cast<std::uint32_t>(samples); ++index)
    {
        const double along = (index + 0.5) / samples - 0.5;
        const std::array<double, 4> taken_sample = trilinear(texture, layer, {.x = uv.x + major.x * along, .y = uv.y + major.y * along}, lod);
        for (std::size_t channel = 0; channel < 4; ++channel)
        {
            sum[channel] += taken_sample[channel] / samples;
        }
    }
    return sum;
}

/// A UDIM set on the CPU: its cells' textures row after row (nullptr: missing).
struct CpuUdimSet
{
    std::uint32_t columns = 0;
    std::uint32_t rows = 0;
    std::vector<const CookedTexture*> cells{};

    /// gfx/renderer/virtual_texture.glsl's virtual_texture_cell().
    [[nodiscard]] auto cell(Double2 uv,
                            Double2& within) const -> const CookedTexture*
    {
        const auto column = std::clamp(static_cast<std::int64_t>(std::floor(uv.x)), std::int64_t{0}, std::int64_t{columns} - 1);
        const auto row = std::clamp(static_cast<std::int64_t>(std::floor(uv.y)), std::int64_t{0}, std::int64_t{rows} - 1);
        within = {.x = uv.x - static_cast<double>(column), .y = uv.y - static_cast<double>(row)};
        return cells[static_cast<std::size_t>(row * columns + column)];
    }

    /// gfx/renderer/virtual_texture.glsl's virtual_texture_sample_set() (every tile resident), and the samples it took.
    [[nodiscard]] auto sample(std::uint32_t layer,
                              Double2 uv,
                              Double2 uv_dx,
                              Double2 uv_dy,
                              std::uint32_t* taken = nullptr) const -> std::array<double, 4>
    {
        Double2 within{};
        const CookedTexture* center = cell(uv, within);
        if (center == nullptr)
        {
            return {};
        }
        const double width = center->layers[layer].front().width;
        const double height = center->layers[layer].front().height;
        const Double2 dx{.x = uv_dx.x * width, .y = uv_dx.y * height};
        const Double2 dy{.x = uv_dy.x * width, .y = uv_dy.y * height};
        const double length_x = dx.x * dx.x + dx.y * dx.y;
        const double length_y = dy.x * dy.x + dy.y * dy.y;
        const Double2 major = length_x >= length_y ? uv_dx : uv_dy;
        const double major_length = std::sqrt(std::max(length_x, length_y));
        const double minor_length = std::sqrt(std::min(length_x, length_y));
        const double samples = std::clamp(std::ceil(major_length / std::max(minor_length, 1.0e-10) - RENDERER_ANISOTROPY_TOLERANCE_256THS / 256.0), 1.0, double{RENDERER_MAXIMUM_ANISOTROPY});
        const double lod = std::log2(std::max(major_length / samples, 1.0e-10));
        if (taken != nullptr)
        {
            *taken = static_cast<std::uint32_t>(samples);
        }
        std::array<double, 4> sum{};
        for (std::uint32_t index = 0; index < static_cast<std::uint32_t>(samples); ++index)
        {
            const double along = (index + 0.5) / samples - 0.5;
            Double2 sample_within{};
            const CookedTexture* texture = cell({.x = uv.x + major.x * along, .y = uv.y + major.y * along}, sample_within);
            if (texture == nullptr)
            {
                continue;
            }
            const std::array<double, 4> taken_sample = trilinear(*texture, layer, sample_within, lod);
            for (std::size_t channel = 0; channel < 4; ++channel)
            {
                sum[channel] += taken_sample[channel] / samples;
            }
        }
        return sum;
    }
};

/// A quad of 16 × 8 m in the z = 0 plane facing +z, its texture coordinates (0, 0) top left to (1, 1) bottom right: an orthographic
/// view of PLANE_EXTENT over it shows (u, v) = ((x + ½) / 256, (y + ½) / 128) at pixel (x, y).
auto
quad_mesh() -> MeshData
{
    MeshData mesh{};
    mesh.vertices = {MeshVertex{.position = {.x = -8, .y = -4}, .normal = {.z = 1}, .uv = {.x = 0, .y = 1}},
                     MeshVertex{.position = {.x = 8, .y = -4}, .normal = {.z = 1}, .uv = {.x = 1, .y = 1}},
                     MeshVertex{.position = {.x = 8, .y = 4}, .normal = {.z = 1}, .uv = {.x = 1, .y = 0}},
                     MeshVertex{.position = {.x = -8, .y = 4}, .normal = {.z = 1}, .uv = {.x = 0, .y = 0}}};
    mesh.indices = {0, 1, 2, 0, 2, 3};
    return mesh;
}

auto
plane_view(double x) -> ViewDescription
{
    return {.camera = {.projection = camera::OrthographicProjection{.left = -8.0F, .right = 8.0F, .bottom = -4.0F, .top = 4.0F, .near_plane = 0.1F, .far_plane = 100.0F},
                       .position = {.x = static_cast<float>(x), .z = 10.0F}},
            .extent = PLANE_EXTENT,
            .culling = CullingMode::NONE,
            .debug_name = "test plane view"};
}

/// The texture coordinates' transform applied as the renderer applies it (scene.glsl's slot_uv()).
auto
transformed(const TextureTransform& transform,
            Double2 uv,
            bool translate) -> Double2
{
    const double cosine = std::cos(static_cast<double>(transform.rotation));
    const double sine = std::sin(static_cast<double>(transform.rotation));
    const double sx = transform.scale.x;
    const double sy = transform.scale.y;
    return {.x = cosine * sx * uv.x + sine * sy * uv.y + (translate ? transform.offset.x : 0.0),
            .y = -sine * sx * uv.x + cosine * sy * uv.y + (translate ? transform.offset.y : 0.0)};
}

/// The fixture: the geometry fixture (its file system, sink and geometry streaming), plus a VirtualTextureProvider over the sink and
/// the TexturePageSource.
class TextureRendererTest : public GeometryRendererTest
{
protected:
    void release_device_objects() override
    {
        m_textures.reset();
        m_texture_provider.reset();
        m_feedback.reset();
        GeometryRendererTest::release_device_objects();
    }

    /// Writes the page data of @p geometries and @p textures into packs and mounts them (once a test: the file system keeps what it
    /// mapped).
    void write_packs(std::span<Cooked* const> geometries,
                     std::span<CookedTexture* const> textures)
    {
        m_scratch = std::make_unique<gfx::tests::ScratchDirectory>(test_name());
        if (!geometries.empty())
        {
            const std::filesystem::path path = m_scratch->path() / "geometry.gfxpack";
            {
                assets::PackWriter writer{path};
                for (const Cooked* cooked : geometries)
                {
                    writer.add(assets::PackEntryDescription{.guid = cooked->view.pages().guid,
                                                            .variant = cooked->view.pages().variant,
                                                            .type = assets::AssetTypeId::from_name(assets::GEOMETRY_PAGES_TYPE_NAME),
                                                            .version = assets::GEOMETRY_FORMAT_VERSION,
                                                            .compression = assets::CompressionKind::NONE,
                                                            .bytes = cooked->pages});
                }
                static_cast<void>(writer.finish());
            }
            ASSERT_TRUE(m_filesystem.mount({.path = utf8(path), .access = assets::MountAccess::MAPPED}));
        }
        std::vector<TestVirtualTexture> written;
        for (const CookedTexture* texture : textures)
        {
            written.push_back(texture->texture);
        }
        const std::filesystem::path path = m_scratch->path() / "textures.gfxpack";
        gfx::tests::write_virtual_texture_pack(path, written);
        ASSERT_TRUE(m_filesystem.mount({.path = utf8(path), .access = assets::MountAccess::MAPPED}));
    }

    /// Makes the sink, the providers and the sources over the mounted packs (each writing its feedback into @p feedback, else into its
    /// own), and adds @p geometries and @p textures.
    void make_sources(std::span<Cooked* const> geometries,
                      std::span<CookedTexture* const> textures,
                      StreamingFeedback* feedback = nullptr)
    {
        m_sink = std::make_unique<assets::GraphicsGpuSink>(
            assets::GraphicsGpuSinkDescription{.device = m_device.get(), .queue_type = QueueType::TRANSFER, .frames_in_flight = 2});
        if (!geometries.empty())
        {
            m_provider = std::make_unique<assets::GeometryPageProvider>(assets::GeometryPageProviderDescription{.filesystem = &m_filesystem,
                                                                                                               .sink = m_sink.get(),
                                                                                                               .slot_bytes = SLOT_BYTES,
                                                                                                               .slots = 256,
                                                                                                               .maximum_geometries = 4,
                                                                                                               .page_table_entries = 4096,
                                                                                                               .loads_in_flight = 16,
                                                                                                               .loads_per_frame = 16,
                                                                                                               .name = "test geometry"});
            m_source = std::make_unique<GeometryPageSource>(*m_device, gfx::renderer_assets::GeometryPageSourceDescription{
                                                                           .provider = m_provider.get(), .sink = m_sink.get(), .frames_in_flight = 2,
                                                                           .feedback = feedback});
            for (Cooked* cooked : geometries)
            {
                const std::expected<assets::GeometryHandle, assets::AssetError> handle = m_source->add_geometry(cooked->view);
                ASSERT_TRUE(handle) << handle.error().message;
                cooked->handle = *handle;
                cooked->index = m_provider->information(*handle)->index;
            }
            m_first = geometries.front()->handle;
        }
        m_texture_provider = std::make_unique<assets::VirtualTextureProvider>(assets::VirtualTextureProviderDescription{
            .filesystem = &m_filesystem,
            .sink = m_sink.get(),
            .pools = {assets::VirtualTexturePoolDescription{.tile_size = TILE, .formats = {assets::TextureFormat::R8G8B8A8_UNORM}, .slots_across = 8, .slots_down = 8, .array_layers = 2},
                      assets::VirtualTexturePoolDescription{.tile_size = TILE,
                                                            .formats = {assets::TextureFormat::R8G8B8A8_UNORM, assets::TextureFormat::R8G8B8A8_UNORM},
                                                            .slots_across = 4,
                                                            .slots_down = 4,
                                                            .array_layers = 2}},
            .maximum_textures = 4,
            .page_table_entries = 4096,
            .name = "test textures"});
        m_textures = std::make_unique<TexturePageSource>(*m_device, TexturePageSourceDescription{.provider = m_texture_provider.get(),
                                                                                                  .sink = m_sink.get(),
                                                                                                  .frames_in_flight = 2,
                                                                                                  .feedback = feedback});
        for (CookedTexture* texture : textures)
        {
            const std::expected<assets::VirtualTextureHandle, assets::AssetError> handle = m_textures->add_texture(texture->view);
            ASSERT_TRUE(handle) << handle.error().message;
            texture->handle = *handle;
            ASSERT_EQ(m_texture_provider->information(*handle)->levels, texture->layers.front().size());
        }
    }

    /// One frame: the sources fed and updated, the renderer declared, the readers' copies, executed after the sink's uploads, waited
    /// for.
    auto texture_frame(RenderGraph& graph,
                       Renderer& renderer,
                       std::span<const std::pair<ViewHandle, LitReader*>> reads) -> std::uint64_t
    {
        ++m_frame;
        graph.begin_frame(m_frame);
        if (m_source != nullptr)
        {
            m_source->update(graph);
        }
        m_textures->update(graph);
        m_texture_dropped += m_texture_provider->statistics().feedback_dropped;
        if (m_provider != nullptr)
        {
            m_geometry_dropped += m_provider->statistics().feedback_dropped;
        }
        renderer.declare(graph);
        for (const auto& [view, reader] : reads)
        {
            reader->declare(graph, renderer.outputs(view));
        }
        const std::array waits{m_sink->submissions_wait()};
        graph.execute({.waits = waits});
        graph.wait_idle();
        return m_frame;
    }

    /// Whether the textures' last update loaded, uploaded and missed nothing while the views asked for tiles.
    [[nodiscard]] auto textures_quiet() const -> bool
    {
        const assets::VirtualTextureStatistics& statistics = m_texture_provider->statistics();
        return statistics.feedback_entries > 0 && statistics.misses == 0 && statistics.loads_started == 0 && statistics.uploads_waiting == 0;
    }

    /// Runs frames until the textures (and the geometry, when streamed) stayed quiet for QUIET_FRAMES frames: every pixel reported
    /// its tiles (one pixel in RENDERER_FEEDBACK_PERIOD² a frame) and every page-table copy holds them.
    void settle(RenderGraph& graph,
                Renderer& renderer,
                std::span<const std::pair<ViewHandle, LitReader*>> reads)
    {
        constexpr std::uint32_t QUIET_FRAMES = RENDERER_FEEDBACK_PERIOD * RENDERER_FEEDBACK_PERIOD + 8;
        const auto start = std::chrono::steady_clock::now();
        std::uint32_t quiet = 0;
        while (quiet < QUIET_FRAMES)
        {
            ASSERT_LT(std::chrono::steady_clock::now() - start, STREAMING_TIME_LIMIT) << "the tiles did not settle";
            texture_frame(graph, renderer, reads);
            quiet = textures_quiet() && (m_provider == nullptr || settled()) ? quiet + 1 : 0;
        }
    }

    /// Each case's view (read by @p readers) against the CPU's sampling with mip bias @p bias.
    template<class Cases>
    void compare(const Cases& cases,
                 const std::vector<std::unique_ptr<LitReader>>& readers,
                 std::uint32_t bias);

    std::unique_ptr<StreamingFeedback> m_feedback{};
    std::unique_ptr<assets::VirtualTextureProvider> m_texture_provider{};
    std::unique_ptr<TexturePageSource> m_textures{};
    std::uint64_t m_texture_dropped{0};
    std::uint64_t m_geometry_dropped{0};
};

TEST_P(TextureRendererTest, StreamedTexturesShadeAsTheirLevelsFilteredOnTheCpu)
{
    std::unique_ptr<CookedTexture> wrapped = cook_noise(3, 512, 256, assets::VirtualTextureAddress::WRAP);
    std::unique_ptr<CookedTexture> clamped = cook_noise(5, 300, 200, assets::VirtualTextureAddress::CLAMP, 2);
    const std::array textures{wrapped.get(), clamped.get()};
    write_packs({}, textures);
    make_sources({}, textures);
    ASSERT_FALSE(HasFatalFailure());

    // Six quads seen by six orthographic views: isotropic footprints at fractional levels, wrapped across the texture's edges,
    // anisotropic along an axis and rotated, a clamped texture past its edges, and the second layer of that texture (in the second
    // pool: one of two layers).
    struct Case
    {
        const CookedTexture* texture = nullptr;
        std::uint32_t layer = 0;
        TextureTransform transform{};
        std::string_view name{};
    };
    const std::array cases{
        Case{.texture = wrapped.get(), .transform = {.scale = {.x = 1.1F, .y = 1.1F}}, .name = "isotropic"},
        Case{.texture = wrapped.get(), .transform = {.offset = {.x = 0.3F, .y = 0.7F}, .scale = {.x = 1.5F, .y = 1.5F}}, .name = "wrapped trilinear"},
        Case{.texture = wrapped.get(), .transform = {.scale = {.x = 3.7F, .y = 1.0F}}, .name = "anisotropic"},
        Case{.texture = wrapped.get(), .transform = {.rotation = 0.5F, .scale = {.x = 5.3F, .y = 0.9F}}, .name = "rotated anisotropic"},
        Case{.texture = clamped.get(), .transform = {.offset = {.x = -0.1F, .y = -0.1F}, .scale = {.x = 1.25F, .y = 1.25F}}, .name = "clamped"},
        Case{.texture = clamped.get(), .layer = 1, .transform = {.scale = {.x = 0.9F, .y = 1.3F}}, .name = "second layer"},
    };
    Renderer renderer{*m_device, renderer_description(static_cast<std::uint32_t>(cases.size()))};
    renderer.set_virtual_texture_source(m_textures.get());
    Scene& scene = renderer.scene();
    const MeshData quad = quad_mesh();
    const MeshHandle mesh = scene.add_mesh({.vertices = quad.vertices, .indices = quad.indices, .debug_name = "quad"});
    std::vector<ViewHandle> views;
    std::vector<std::unique_ptr<LitReader>> readers;
    std::vector<std::pair<ViewHandle, LitReader*>> reads;
    for (std::size_t index = 0; index < cases.size(); ++index)
    {
        MaterialDescription material{.shading_model = ShadingModel::UNLIT};
        material.textures[std::to_underlying(TextureSlot::BASE_COLOR)] =
            m_textures->material_texture(cases[index].texture->handle, cases[index].layer, cases[index].transform);
        const MaterialHandle handle = scene.add_material(material);
        const double x = 40.0 * static_cast<double>(index);
        scene.add_instance({.mesh = mesh, .material = handle, .transform = {.translation = {.x = x}}});
        views.push_back(renderer.add_view(plane_view(x)));
        readers.push_back(std::make_unique<LitReader>(*m_device, PLANE_EXTENT));
        reads.emplace_back(views.back(), readers.back().get());
    }
    RenderGraph graph{*m_device, {.frames_in_flight = 2, .reference_extent = PLANE_EXTENT, .debug_name = "test graph"}};
    settle(graph, renderer, reads);
    ASSERT_FALSE(HasFatalFailure());
    compare(cases, readers, 0);
    // Each pixel reports at most once a frame (one of RENDERER_FEEDBACK_PERIOD² in turn): the frames' buffers were cleared.
    const gfx::renderer_assets::StreamingFeedbackStatistics& statistics = m_textures->streaming_feedback().statistics();
    EXPECT_LE(statistics.texture_tiles, statistics.frames * cases.size() * PLANE_EXTENT.width * PLANE_EXTENT.height / (RENDERER_FEEDBACK_PERIOD * RENDERER_FEEDBACK_PERIOD));
    EXPECT_EQ(statistics.dropped, 0U);

    // Under memory pressure the provider raises its mip bias: every view samples a level coarser.
    static_cast<void>(m_texture_provider->shrink(assets::MemoryTier::GPU, 1, assets::ResidencyPressure::HIGH));
    ASSERT_EQ(m_texture_provider->mip_bias(), 1U);
    settle(graph, renderer, reads);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_EQ(m_texture_provider->mip_bias(), 1U) << "the bias relaxed before the views settled";
    compare(cases, readers, 1);
    EXPECT_EQ(m_texture_dropped, 0U) << "feedback entries naming no tile";
    EXPECT_GT(m_textures->streaming_feedback().statistics().texture_tiles, 0U);
    EXPECT_EQ(m_textures->streaming_feedback().statistics().geometry_pages, 0U);
}

template<class Cases>
void
TextureRendererTest::compare(const Cases& cases,
                             const std::vector<std::unique_ptr<LitReader>>& readers,
                             std::uint32_t bias)
{
    // Every pixel against the CPU's sampling at its texture coordinates (the G-buffer's base color: 8 bits, rounded).
    for (std::size_t index = 0; index < cases.size(); ++index)
    {
        const LitReadback readback = readers[index]->read();
        const auto& tested = cases[index];
        const Double2 uv_dx = transformed(tested.transform, {.x = 1.0 / PLANE_EXTENT.width}, false);
        const Double2 uv_dy = transformed(tested.transform, {.y = 1.0 / PLANE_EXTENT.height}, false);
        double largest = 0.0;
        double total = 0.0;
        std::uint32_t samples = 0;
        std::uint32_t reported = 0;
        for (std::uint32_t y = 0; y < PLANE_EXTENT.height; ++y)
        {
            for (std::uint32_t x = 0; x < PLANE_EXTENT.width; ++x)
            {
                const Double2 uv = transformed(tested.transform, {.x = (x + 0.5) / PLANE_EXTENT.width, .y = (y + 0.5) / PLANE_EXTENT.height}, true);
                const std::array<double, 4> expected = sample(*tested.texture, tested.layer, uv, uv_dx, uv_dy, bias, &samples);
                for (std::size_t channel = 0; channel < 3; ++channel)
                {
                    const double error = std::abs(readback.base_color[readback.pixel(x, y) * 4 + channel] - expected[channel] * 255.0);
                    largest = std::max(largest, error);
                    total += error;
                    if (error > 2.5 && reported < 5)
                    {
                        ADD_FAILURE() << tested.name << " (bias " << bias << "): pixel " << x << ", " << y << " channel " << channel << " is "
                                      << static_cast<int>(readback.base_color[readback.pixel(x, y) * 4 + channel]) << ", the CPU's sample "
                                      << expected[channel] * 255.0;
                        ++reported;
                    }
                }
            }
        }
        const double mean = total / (3.0 * PLANE_EXTENT.width * PLANE_EXTENT.height);
        std::println("{} (bias {}): {} samples a pixel, largest difference {:.3f} / 255, mean {:.3f} / 255", tested.name, bias, samples, largest, mean);
        EXPECT_LE(largest, 2.5) << tested.name << " (bias " << bias << ")";
        EXPECT_LE(mean, 0.6) << tested.name << " (bias " << bias << ")";
    }
}

TEST_P(TextureRendererTest, UdimSetsSampleEachCellsTextureAsTheCpuDoes)
{
    // A 2 × 2 set of 256 × 128 textures, its cell (0, 1) missing.
    static_assert(gfx::renderer_assets::udim_cell(1001) == std::pair{0U, 0U});
    static_assert(gfx::renderer_assets::udim_cell(1012) == std::pair{1U, 1U});
    std::unique_ptr<CookedTexture> first = cook_noise(11, 256, 128, assets::VirtualTextureAddress::CLAMP);
    std::unique_ptr<CookedTexture> second = cook_noise(12, 256, 128, assets::VirtualTextureAddress::CLAMP);
    std::unique_ptr<CookedTexture> fourth = cook_noise(13, 256, 128, assets::VirtualTextureAddress::CLAMP);
    std::unique_ptr<CookedTexture> other_size = cook_noise(14, 128, 128, assets::VirtualTextureAddress::CLAMP);
    const std::array textures{first.get(), second.get(), fourth.get(), other_size.get()};
    write_packs({}, textures);
    make_sources({}, textures);
    ASSERT_FALSE(HasFatalFailure());
    const std::array cells{first->handle, second->handle, assets::VirtualTextureHandle{}, fourth->handle};
    const gfx::renderer_assets::UdimSetHandle set = m_textures->add_udim_set({.columns = 2, .rows = 2, .cells = cells});
    CpuUdimSet cpu_set{.columns = 2, .rows = 2, .cells = {first.get(), second.get(), nullptr, fourth.get()}};

    // Refusals, every problem at once.
    try
    {
        const std::array refused{first->handle, other_size->handle, assets::VirtualTextureHandle{}};
        static_cast<void>(m_textures->add_udim_set({.columns = 2, .rows = 2, .cells = refused}));
        ADD_FAILURE() << "a set of the wrong cell count and texture sizes was accepted";
    }
    catch (const InvalidUsageError& error)
    {
        const std::string_view message = error.what();
        EXPECT_NE(message.find("3 cells given for a grid of 2 × 2"), std::string_view::npos) << message;
        EXPECT_NE(message.find("cell 1 is 128 × 128 texels"), std::string_view::npos) << message;
    }
    EXPECT_THROW(static_cast<void>(m_textures->material_texture(set, 1)), InvalidUsageError);

    // Two views: the set's four cells at nearly a level 1 (its missing cell samples 0; past the grid, the edge cells clamped), and an
    // anisotropic footprint whose samples cross the cells' edge at u = 1.
    struct Case
    {
        TextureTransform transform{};
        std::string_view name{};
    };
    const std::array cases{
        Case{.transform = {.offset = {.x = -0.05F, .y = -0.05F}, .scale = {.x = 2.2F, .y = 2.2F}}, .name = "four cells"},
        Case{.transform = {.offset = {.x = 0.01F}, .scale = {.x = 2.0F, .y = 0.55F}}, .name = "across the cells"},
    };
    Renderer renderer{*m_device, renderer_description(static_cast<std::uint32_t>(cases.size()))};
    renderer.set_virtual_texture_source(m_textures.get());
    Scene& scene = renderer.scene();
    const MeshData quad = quad_mesh();
    const MeshHandle mesh = scene.add_mesh({.vertices = quad.vertices, .indices = quad.indices, .debug_name = "quad"});
    std::vector<std::unique_ptr<LitReader>> readers;
    std::vector<std::pair<ViewHandle, LitReader*>> reads;
    for (std::size_t index = 0; index < cases.size(); ++index)
    {
        MaterialDescription material{.shading_model = ShadingModel::UNLIT};
        material.textures[std::to_underlying(TextureSlot::BASE_COLOR)] = m_textures->material_texture(set, 0, cases[index].transform);
        const double x = 40.0 * static_cast<double>(index);
        scene.add_instance({.mesh = mesh, .material = scene.add_material(material), .transform = {.translation = {.x = x}}});
        readers.push_back(std::make_unique<LitReader>(*m_device, PLANE_EXTENT));
        reads.emplace_back(renderer.add_view(plane_view(x)), readers.back().get());
    }
    RenderGraph graph{*m_device, {.frames_in_flight = 2, .reference_extent = PLANE_EXTENT, .debug_name = "test graph"}};
    settle(graph, renderer, reads);
    ASSERT_FALSE(HasFatalFailure());
    const auto compare_set = [&](std::string_view phase)
    {
    for (std::size_t index = 0; index < cases.size(); ++index)
    {
        const LitReadback readback = readers[index]->read();
        const Case& tested = cases[index];
        const Double2 uv_dx = transformed(tested.transform, {.x = 1.0 / PLANE_EXTENT.width}, false);
        const Double2 uv_dy = transformed(tested.transform, {.y = 1.0 / PLANE_EXTENT.height}, false);
        double largest = 0.0;
        std::uint32_t samples = 0;
        std::uint32_t missing = 0;
        std::uint32_t crossing = 0;
        std::uint32_t reported = 0;
        for (std::uint32_t y = 0; y < PLANE_EXTENT.height; ++y)
        {
            for (std::uint32_t x = 0; x < PLANE_EXTENT.width; ++x)
            {
                const Double2 uv = transformed(tested.transform, {.x = (x + 0.5) / PLANE_EXTENT.width, .y = (y + 0.5) / PLANE_EXTENT.height}, true);
                Double2 within{};
                missing += cpu_set.cell(uv, within) == nullptr ? 1U : 0U;
                Double2 left{};
                Double2 right{};
                const double half = std::abs(uv_dx.x) * 0.5;
                crossing += cpu_set.cell({.x = uv.x - half, .y = uv.y}, left) != cpu_set.cell({.x = uv.x + half, .y = uv.y}, right) ? 1U : 0U;
                const std::array<double, 4> expected = cpu_set.sample(0, uv, uv_dx, uv_dy, &samples);
                for (std::size_t channel = 0; channel < 3; ++channel)
                {
                    const double error = std::abs(readback.base_color[readback.pixel(x, y) * 4 + channel] - expected[channel] * 255.0);
                    largest = std::max(largest, error);
                    if (error > 2.5 && reported < 5)
                    {
                        ADD_FAILURE() << tested.name << ": pixel " << x << ", " << y << " channel " << channel << " is "
                                      << static_cast<int>(readback.base_color[readback.pixel(x, y) * 4 + channel]) << ", the CPU's sample "
                                      << expected[channel] * 255.0;
                        ++reported;
                    }
                }
            }
        }
        std::println("{}, {}: {} samples a pixel, {} pixels in a missing cell, {} across a cell edge, largest difference {:.3f} / 255", tested.name,
                     phase, samples, missing, crossing, largest);
        EXPECT_LE(largest, 2.5) << tested.name << ", " << phase;
    }
    };
    compare_set("as added");
    EXPECT_GT(m_texture_provider->information(first->handle)->resident_tiles, 1U) << "the cells' tiles were asked for";
    EXPECT_GT(m_texture_provider->information(fourth->handle)->resident_tiles, 1U) << "the cells' tiles were asked for";

    EXPECT_EQ(m_texture_dropped, 0U);

    // A texture of the set removed: its cell is missing from the next frame's set table (feedback of frames in flight may still name
    // it: the provider drops those entries, then no more).
    m_textures->remove_texture(fourth->handle);
    cpu_set.cells[3] = nullptr;
    settle(graph, renderer, reads);
    ASSERT_FALSE(HasFatalFailure());
    compare_set("a texture removed");
    EXPECT_EQ(m_texture_provider->statistics().feedback_dropped, 0U);
}

TEST_P(TextureRendererTest, OneFeedbackBufferStreamsTexturesAndGeometryAsTwoDo)
{
    std::unique_ptr<Cooked> torus_geometry = cook(12, torus(96, 32, 1.0F, 0.35F));
    std::unique_ptr<CookedTexture> noise = cook_noise(7, 512, 256, assets::VirtualTextureAddress::WRAP);

    // The same scene streamed twice: through one feedback buffer, then through each source's own.
    Cooked* const geometries[] = {torus_geometry.get()};
    CookedTexture* const textures[] = {noise.get()};
    write_packs(geometries, textures);
    ASSERT_FALSE(HasFatalFailure());
    std::array<LitReadback, 2> pictures{};
    std::array<gfx::renderer_assets::StreamingFeedbackStatistics, 2> feedback{};
    for (const bool shared : {true, false})
    {
        release_device_objects();
        m_frame = 0;
        m_texture_dropped = 0;
        m_geometry_dropped = 0;
        if (shared)
        {
            m_feedback = std::make_unique<StreamingFeedback>(*m_device, StreamingFeedbackDescription{.frames_in_flight = 2});
        }
        make_sources(geometries, textures, m_feedback.get());
        ASSERT_FALSE(HasFatalFailure());

        Renderer renderer{*m_device, description()};
        renderer.set_virtual_geometry_source(m_source.get());
        renderer.set_virtual_texture_source(m_textures.get());
        Scene& scene = renderer.scene();
        MaterialDescription material{.shading_model = ShadingModel::UNLIT};
        material.textures[std::to_underlying(TextureSlot::BASE_COLOR)] =
            m_textures->material_texture(noise->handle, 0, {.scale = {.x = 4.0F, .y = 1.5F}});
        const MaterialHandle handle = scene.add_material(material);
        const MeshHandle mesh = scene.add_virtualized_mesh(m_source->mesh_description(torus_geometry->handle, 0));
        scene.add_instance({.mesh = mesh, .material = handle, .transform = {.translation = {.x = 4.0, .y = 1.0, .z = 4.0}}});
        const ViewHandle view = renderer.add_view(camera_view({.x = 4.0F, .y = 2.6F, .z = 6.2F}, {.x = 4.0F, .y = 1.0F, .z = 4.0F}));
        LitReader reader{*m_device, EXTENT};
        const std::array reads{std::pair<ViewHandle, LitReader*>{view, &reader}};
        RenderGraph graph{*m_device, {.frames_in_flight = 2, .reference_extent = EXTENT, .debug_name = "test graph"}};
        settle(graph, renderer, reads);
        ASSERT_FALSE(HasFatalFailure());
        pictures[shared ? 0 : 1] = reader.read();
        EXPECT_EQ(m_texture_dropped, 0U) << (shared ? "shared: " : "own: ") << "texture feedback naming no tile";
        EXPECT_EQ(m_geometry_dropped, 0U) << (shared ? "shared: " : "own: ") << "geometry feedback naming no page";
        const gfx::renderer_assets::StreamingFeedbackStatistics& texture_feedback = m_textures->streaming_feedback().statistics();
        if (shared)
        {
            // One buffer read back once a frame, holding both kinds.
            feedback[0] = texture_feedback;
            EXPECT_EQ(texture_feedback.frames, m_frame - 1) << "one read-back a frame";
            EXPECT_GT(texture_feedback.texture_tiles, 0U);
            EXPECT_GT(texture_feedback.geometry_pages, 0U);
            EXPECT_EQ(&m_textures->streaming_feedback(), m_feedback.get());
        }
        else
        {
            feedback[1] = texture_feedback;
            EXPECT_GT(texture_feedback.texture_tiles, 0U);
            EXPECT_EQ(texture_feedback.geometry_pages, 0U) << "the texture source's own buffer holds no page";
            EXPECT_GT(m_source->statistics().feedback_pages, 0U);
        }
        graph.wait_idle();
    }

    // Both settled to the same picture.
    std::uint32_t covered = 0;
    std::uint32_t differing = 0;
    for (std::size_t pixel = 0; pixel < pictures[0].visibility.size() / 2; ++pixel)
    {
        covered += pictures[0].visibility[pixel * 2] != 0 ? 1U : 0U;
        differing += pictures[0].visibility[pixel * 2] != pictures[1].visibility[pixel * 2] || pictures[0].visibility[pixel * 2 + 1] != pictures[1].visibility[pixel * 2 + 1] ||
                             !std::equal(pictures[0].base_color.begin() + static_cast<std::ptrdiff_t>(pixel * 4),
                                         pictures[0].base_color.begin() + static_cast<std::ptrdiff_t>(pixel * 4 + 4),
                                         pictures[1].base_color.begin() + static_cast<std::ptrdiff_t>(pixel * 4))
                         ? 1U
                         : 0U;
    }
    std::println("{} pixels covered, {} differ; shared feedback: {} frames, {} tiles, {} pages", covered, differing, feedback[0].frames,
                 feedback[0].texture_tiles, feedback[0].geometry_pages);
    EXPECT_GT(covered, EXTENT.width * EXTENT.height / 8);
    EXPECT_EQ(differing, 0U);
}

auto
devices() -> std::vector<std::size_t>
{
    return gfx::tests::usable_physical_devices();
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         TextureRendererTest,
                         testing::ValuesIn(devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

} // namespace
