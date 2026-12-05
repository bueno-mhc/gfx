// Virtual textures (AM6.1): cooked tile by tile from sources read in bands of rows — every texel of every tile against a
// reference (cores and borders, levels made by the box filter, edges clamped or wrapped), encoded layers (BC7 color, BC5
// normal maps) that pass the validator with the same bytes on one thread or eight, the Hilbert order on disk, damage found
// (heads, tiles, swapped entries), memory bounded by the source's width, settings refused, and sidecars cooked into packs
// whose tile data is read by ranges through the virtual filesystem.
#include <gtest/gtest.h>

import std;
import gfx.core.jobs;
import gfx.assets.import;
import gfx.tests.assets_support;

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::ScratchDirectory;

/// The test's name, for scratch directories.
auto
test_name() -> std::string
{
    const testing::TestInfo* information = testing::UnitTest::GetInstance()->current_test_info();
    return std::format("{}_{}", information->test_suite_name(), information->name());
}

/// UTF-8 text of @p path ('/' separators).
auto
utf8(const std::filesystem::path& path) -> std::string
{
    const std::u8string text = path.generic_u8string();
    return std::string{text.begin(), text.end()};
}

/// Writes @p bytes to @p path.
void
write_file(const std::filesystem::path& path,
           std::span<const std::byte> bytes)
{
    std::ofstream file{path, std::ios::binary | std::ios::trunc};
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

/// Writes @p text to @p path.
void
write_text(const std::filesystem::path& path,
           std::string_view text)
{
    write_file(path, std::as_bytes(std::span{text}));
}

/// Channel @p channel of the pattern's texel (@p x, @p y): neighbors differ, nothing repeats within a few hundred texels.
[[nodiscard]] constexpr auto
pattern(std::uint32_t x,
        std::uint32_t y,
        std::uint32_t channel) noexcept -> std::uint8_t
{
    std::uint32_t hash = x * 0x9E3779B1U ^ (y + 0x632BE5ABU) * 0x85EBCA77U ^ channel * 0xC2B2AE3DU;
    hash ^= hash >> 15U;
    hash *= 0x2C1B3C6DU;
    hash ^= hash >> 12U;
    return static_cast<std::uint8_t>(hash >> 24U);
}

/// A procedural image read in bands: the pattern in R8, R8G8B8A8 (UNORM or sRGB) or R16 (the code repeated in both bytes).
class PatternSource final : public TiledImageSource
{
public:
    PatternSource(std::uint32_t width,
                  std::uint32_t height,
                  TextureFormat format)
        : m_width{width}
        , m_height{height}
        , m_format{format}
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

    [[nodiscard]] auto format() const noexcept -> TextureFormat override
    {
        return m_format;
    }

    [[nodiscard]] auto read_rows(std::uint32_t first_row,
                                 std::uint32_t rows,
                                 std::span<std::byte> texels) -> std::expected<void, ImportError> override
    {
        const std::size_t texel_bytes = texture_level_bytes(m_format, 1, 1);
        EXPECT_EQ(texels.size(), std::size_t{rows} * m_width * texel_bytes);
        EXPECT_LE(std::uint64_t{first_row} + rows, m_height);
        EXPECT_EQ(first_row, m_next_row) << "rows are read in order, once";
        m_next_row = first_row + rows;
        m_largest_read = std::max(m_largest_read, rows);
        for (std::uint32_t row = 0; row < rows; ++row)
        {
            for (std::uint32_t x = 0; x < m_width; ++x)
            {
                std::byte* texel = texels.data() + (std::size_t{row} * m_width + x) * texel_bytes;
                for (std::size_t component = 0; component < texel_bytes; ++component)
                {
                    const auto channel = static_cast<std::uint32_t>(m_format == TextureFormat::R16_UNORM ? 0 : component);
                    texel[component] = static_cast<std::byte>(pattern(x, first_row + row, channel));
                }
            }
        }
        return {};
    }

    /// @brief The most rows one read asked for.
    [[nodiscard]] auto largest_read() const noexcept -> std::uint32_t
    {
        return m_largest_read;
    }

private:
    std::uint32_t m_width = 0;
    std::uint32_t m_height = 0;
    TextureFormat m_format = TextureFormat::UNDEFINED;
    std::uint32_t m_next_row = 0;
    std::uint32_t m_largest_read = 0;
};

/// A source that reports what the test wants and fails its reads.
class BrokenSource final : public TiledImageSource
{
public:
    BrokenSource(std::uint32_t width,
                 std::uint32_t height,
                 TextureFormat format)
        : m_width{width}
        , m_height{height}
        , m_format{format}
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

    [[nodiscard]] auto format() const noexcept -> TextureFormat override
    {
        return m_format;
    }

    [[nodiscard]] auto read_rows(std::uint32_t,
                                 std::uint32_t,
                                 std::span<std::byte>) -> std::expected<void, ImportError> override
    {
        return import_failure(ImportErrorCode::INPUT_OUTPUT, "the disk is gone");
    }

private:
    std::uint32_t m_width = 0;
    std::uint32_t m_height = 0;
    TextureFormat m_format = TextureFormat::UNDEFINED;
};

/// A level of a reference: float RGBA as the cooker holds it.
struct ReferenceLevel
{
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<float> values{};

    [[nodiscard]] auto at(std::uint32_t x,
                          std::uint32_t y,
                          std::uint32_t channel) const noexcept -> float
    {
        return values[(std::size_t{y} * width + x) * 4 + channel];
    }
};

/// The pattern's levels (R8G8B8A8_UNORM or R8_UNORM, @p channels of them), made as the cooker makes them: a 2 × 2 box of the
/// level above with the same operations in the same order, clamped at odd edges.
auto
reference_levels(std::uint32_t width,
                 std::uint32_t height,
                 std::uint32_t channels,
                 std::uint32_t tile_size) -> std::vector<ReferenceLevel>
{
    const std::vector<VirtualTextureLevel> layout = *virtual_texture_levels(width, height, tile_size);
    std::vector<ReferenceLevel> levels;
    ReferenceLevel first{.width = width, .height = height, .values = std::vector<float>(std::size_t{width} * height * 4)};
    for (std::uint32_t y = 0; y < height; ++y)
    {
        for (std::uint32_t x = 0; x < width; ++x)
        {
            for (std::uint32_t channel = 0; channel < 4; ++channel)
            {
                first.values[(std::size_t{y} * width + x) * 4 + channel] =
                    channel < channels ? static_cast<float>(pattern(x, y, channel)) / 255.0F : (channel == 3 ? 1.0F : 0.0F);
            }
        }
    }
    levels.push_back(std::move(first));
    for (std::size_t index = 1; index < layout.size(); ++index)
    {
        const ReferenceLevel& above = levels.back();
        ReferenceLevel level{.width = layout[index].width, .height = layout[index].height};
        level.values.resize(std::size_t{level.width} * level.height * 4);
        for (std::uint32_t y = 0; y < level.height; ++y)
        {
            const std::uint32_t top = std::min(2 * y, above.height - 1);
            const std::uint32_t bottom = std::min(2 * y + 1, above.height - 1);
            for (std::uint32_t x = 0; x < level.width; ++x)
            {
                const std::uint32_t left = std::min(2 * x, above.width - 1);
                const std::uint32_t right = std::min(2 * x + 1, above.width - 1);
                for (std::uint32_t channel = 0; channel < 4; ++channel)
                {
                    level.values[(std::size_t{y} * level.width + x) * 4 + channel] =
                        ((above.at(left, top, channel) + above.at(right, top, channel)) + (above.at(left, bottom, channel) + above.at(right, bottom, channel))) * 0.25F;
                }
            }
        }
        levels.push_back(std::move(level));
    }
    return levels;
}

/// @p value as an 8-bit unsigned normalized code, as the cooker quantizes it.
[[nodiscard]] auto
code(float value) noexcept -> std::uint8_t
{
    const float clamped = value > 0.0F ? std::min(value, 1.0F) : 0.0F;
    return static_cast<std::uint8_t>(std::lround(clamped * 255.0F));
}

/// @p coordinate mapped into [0, @p size) as the cooker maps it.
[[nodiscard]] auto
mapped(std::int64_t coordinate,
       std::uint32_t size,
       VirtualTextureAddress address) noexcept -> std::uint32_t
{
    const auto extent = static_cast<std::int64_t>(size);
    return address == VirtualTextureAddress::WRAP ? static_cast<std::uint32_t>(((coordinate % extent) + extent) % extent)
                                                  : static_cast<std::uint32_t>(std::clamp<std::int64_t>(coordinate, 0, extent - 1));
}

/// Layer @p layer of tile @p index of @p view read from @p data and decompressed (empty on failure, reported).
auto
read_tile(const VirtualTextureView& view,
          std::span<const std::byte> data,
          std::uint32_t index,
          std::uint32_t layer) -> std::vector<std::byte>
{
    const VirtualTextureTile tile = view.tile(index, layer);
    std::vector<std::byte> texels(view.layer(layer).tile_bytes);
    const AssetErrorCode code = read_virtual_tile(view, index, layer, data.subspan(static_cast<std::size_t>(tile.offset), tile.stored), texels);
    EXPECT_EQ(code, AssetErrorCode::NONE) << "tile " << index << " layer " << layer;
    return code == AssetErrorCode::NONE ? texels : std::vector<std::byte>{};
}

/// Checks every texel of every tile of the levels @p first_level to @p end_level of a KEEP-cooked pattern (@p channels
/// channels of 8 bits) against the reference: cores and borders, at the coordinates the address mode maps them to.
void
expect_tiles_match(const VirtualTextureView& view,
                   std::span<const std::byte> data,
                   const std::vector<ReferenceLevel>& reference,
                   std::uint32_t channels,
                   std::uint32_t end_level)
{
    const std::uint32_t stored = view.stored_tile_size();
    std::uint64_t mismatches = 0;
    for (std::uint32_t level_index = 0; level_index < end_level; ++level_index)
    {
        const VirtualTextureLevel level = view.level(level_index);
        const ReferenceLevel& expected = reference[level_index];
        for (std::uint32_t tile_y = 0; tile_y < level.tiles_y; ++tile_y)
        {
            for (std::uint32_t tile_x = 0; tile_x < level.tiles_x; ++tile_x)
            {
                const std::vector<std::byte> texels = read_tile(view, data, view.tile_index(level_index, tile_x, tile_y), 0);
                ASSERT_EQ(texels.size(), std::size_t{stored} * stored * channels);
                for (std::uint32_t y = 0; y < stored; ++y)
                {
                    const std::uint32_t source_y = mapped(std::int64_t{tile_y} * view.tile_size() - VIRTUAL_TEXTURE_BORDER + y, level.height, view.address());
                    for (std::uint32_t x = 0; x < stored; ++x)
                    {
                        const std::uint32_t source_x = mapped(std::int64_t{tile_x} * view.tile_size() - VIRTUAL_TEXTURE_BORDER + x, level.width, view.address());
                        for (std::uint32_t channel = 0; channel < channels; ++channel)
                        {
                            const auto actual = std::to_integer<std::uint8_t>(texels[(std::size_t{y} * stored + x) * channels + channel]);
                            const std::uint8_t wanted = code(expected.at(source_x, source_y, channel));
                            if (actual != wanted && ++mismatches <= 5)
                            {
                                ADD_FAILURE() << "level " << level_index << " tile (" << tile_x << ", " << tile_y << ") texel (" << x << ", " << y << ") channel "
                                              << channel << ": " << int{actual} << " for " << int{wanted};
                            }
                        }
                    }
                }
            }
        }
    }
    EXPECT_EQ(mismatches, 0U);
}

/// Cooks @p layers with @p settings into memory: the head (checked by the test) and the data.
struct Cooked
{
    std::vector<std::byte> head{};
    std::vector<std::byte> data{};
    VirtualTextureCookStatistics statistics{};
};

auto
cook(std::span<const VirtualTextureLayerSource> layers,
     const VirtualTextureCookSettings& settings,
     JobScheduler* scheduler = nullptr) -> Cooked
{
    Cooked cooked;
    MemoryTileWriter writer;
    std::expected<std::vector<std::byte>, ImportError> head =
        cook_virtual_texture(layers, settings, AssetKey{.guid = *AssetGuid::parse("1a2b3c4d-5e6f-4071-8293-a4b5c6d7e8f9")}, writer, scheduler, &cooked.statistics);
    EXPECT_TRUE(head) << (head ? std::string{} : head.error().message);
    if (head)
    {
        cooked.head = std::move(*head);
    }
    cooked.data = writer.take();
    return cooked;
}

TEST(VirtualTextureTest, HilbertOrderVisitsNeighborsOneAfterAnother)
{
    // Each order's curve is a permutation of the grid whose consecutive cells touch, from the lower-left corner to the
    // lower-right one (so groups along a band join).
    static_assert(hilbert_index(3, 0, 0) == 0);
    static_assert(hilbert_index(3, 7, 0) == 63);
    for (std::uint32_t order = 0; order <= 5; ++order)
    {
        const std::uint32_t side = 1U << order;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> cells(std::size_t{side} * side, {~0U, ~0U});
        for (std::uint32_t y = 0; y < side; ++y)
        {
            for (std::uint32_t x = 0; x < side; ++x)
            {
                const std::uint64_t index = hilbert_index(order, x, y);
                ASSERT_LT(index, cells.size());
                ASSERT_EQ(cells[index].first, ~0U) << "order " << order << ": two cells at " << index;
                cells[index] = {x, y};
            }
        }
        for (std::size_t index = 1; index < cells.size(); ++index)
        {
            const auto [x0, y0] = cells[index - 1];
            const auto [x1, y1] = cells[index];
            EXPECT_EQ((x0 > x1 ? x0 - x1 : x1 - x0) + (y0 > y1 ? y0 - y1 : y1 - y0), 1U) << "order " << order << " step " << index;
        }
    }
}

TEST(VirtualTextureTest, TilesHoldTheirCoresAndTheirNeighborsBorders)
{
    // 1000 × 700 RGBA8 kept as it is: every texel of every tile of every level equals the reference's at the coordinates its
    // place in the tile maps to (edges repeated).
    PatternSource source{1000, 700, TextureFormat::R8G8B8A8_UNORM};
    const VirtualTextureLayerSource layer{.source = &source, .cook = {.encoding = TextureEncoding::KEEP}};
    const Cooked cooked = cook(std::span{&layer, 1}, VirtualTextureCookSettings{});
    const std::expected<VirtualTextureView, AssetError> view = VirtualTextureView::parse(cooked.head);
    ASSERT_TRUE(view) << view.error().message;
    EXPECT_EQ(view->width(), 1000U);
    EXPECT_EQ(view->height(), 700U);
    EXPECT_EQ(view->tile_size(), VIRTUAL_TEXTURE_TILE_SIZE);
    EXPECT_EQ(view->address(), VirtualTextureAddress::CLAMP);
    ASSERT_EQ(view->level_count(), 4U); // 8 × 6, 4 × 3, 2 × 2, then the tail
    EXPECT_EQ(view->level(0).tiles_x, 8U);
    EXPECT_EQ(view->level(0).tiles_y, 6U);
    EXPECT_EQ(view->level(3).tiles_x * view->level(3).tiles_y, 1U);
    EXPECT_EQ(view->layer(0).format, TextureFormat::R8G8B8A8_UNORM);
    EXPECT_EQ(view->data_bytes(), cooked.data.size());
    EXPECT_EQ(cooked.statistics.tiles, view->tile_count());
    EXPECT_EQ(cooked.statistics.data_bytes, cooked.data.size());
    EXPECT_EQ(cooked.statistics.texels_read, 1000U * 700U);
    EXPECT_LE(source.largest_read(), VIRTUAL_TEXTURE_SOURCE_ROWS);
    EXPECT_LT(cooked.data.size(), std::uint64_t{view->tile_count()} * view->layer(0).tile_bytes) << "the tiles are compressed";

    const std::vector<ReferenceLevel> reference = reference_levels(1000, 700, 4, VIRTUAL_TEXTURE_TILE_SIZE);
    expect_tiles_match(*view, cooked.data, reference, 4, view->level_count());

    MemoryTileReader reader{cooked.data};
    EXPECT_EQ(validate_virtual_texture(*view, reader), std::vector<std::string>{});

    // On disk, each band's tiles follow their groups' Hilbert curves.
    for (std::uint32_t level_index = 0; level_index < view->level_count(); ++level_index)
    {
        const VirtualTextureLevel level = view->level(level_index);
        for (std::uint32_t band = 0; band * VIRTUAL_TEXTURE_ORDER_GROUP < level.tiles_y; ++band)
        {
            std::vector<std::pair<std::uint64_t, std::uint64_t>> order; // (curve key, offset)
            for (std::uint32_t y = band * VIRTUAL_TEXTURE_ORDER_GROUP; y < std::min(level.tiles_y, (band + 1) * VIRTUAL_TEXTURE_ORDER_GROUP); ++y)
            {
                for (std::uint32_t x = 0; x < level.tiles_x; ++x)
                {
                    const std::uint64_t key = (std::uint64_t{x / VIRTUAL_TEXTURE_ORDER_GROUP} << 6U) + hilbert_index(3, x % VIRTUAL_TEXTURE_ORDER_GROUP, y % VIRTUAL_TEXTURE_ORDER_GROUP);
                    order.emplace_back(key, view->tile(view->tile_index(level_index, x, y), 0).offset);
                }
            }
            std::ranges::sort(order);
            EXPECT_TRUE(std::ranges::is_sorted(order, {}, &std::pair<std::uint64_t, std::uint64_t>::second)) << "level " << level_index << " band " << band;
        }
    }

    // The KTX2 export: every level rebuilt from the cores, level 0 the source itself.
    const std::expected<TextureAsset, AssetError> exported = export_virtual_texture(*view, reader, 0);
    ASSERT_TRUE(exported) << exported.error().message;
    EXPECT_EQ(exported->mip_levels, view->level_count());
    EXPECT_EQ(exported->width, 1000U);
    EXPECT_EQ(exported->height, 700U);
    std::vector<std::byte> source_texels(std::size_t{1000} * 700 * 4);
    PatternSource again{1000, 700, TextureFormat::R8G8B8A8_UNORM};
    ASSERT_TRUE(again.read_rows(0, 700, source_texels));
    EXPECT_TRUE(std::ranges::equal(std::span{exported->texels}.first(source_texels.size()), source_texels));
    const std::expected<std::vector<std::byte>, AssetError> ktx = write_texture(*exported, 3);
    ASSERT_TRUE(ktx) << ktx.error().message;
    const std::expected<TextureAsset, AssetError> reread = TextureAsset::decode(DecodeInput{.bytes = *ktx});
    ASSERT_TRUE(reread) << reread.error().message;
    EXPECT_EQ(reread->texels, exported->texels);
}

TEST(VirtualTextureTest, EncodedLayersPassTheValidatorWithTheSameBytesOnAnyNumberOfThreads)
{
    // A color layer (sRGB → BC7) and a normal map (→ BC5, renormalized levels) of 300 × 200 in tiles of 64.
    class NormalSource final : public TiledImageSource
    {
    public:
        [[nodiscard]] auto width() const noexcept -> std::uint32_t override
        {
            return 300;
        }

        [[nodiscard]] auto height() const noexcept -> std::uint32_t override
        {
            return 200;
        }

        [[nodiscard]] auto format() const noexcept -> TextureFormat override
        {
            return TextureFormat::R8G8B8A8_UNORM;
        }

        [[nodiscard]] auto read_rows(std::uint32_t first_row,
                                     std::uint32_t rows,
                                     std::span<std::byte> texels) -> std::expected<void, ImportError> override
        {
            for (std::uint32_t row = 0; row < rows; ++row)
            {
                for (std::uint32_t x = 0; x < 300; ++x)
                {
                    const float nx = std::sin(static_cast<float>(x) * 0.05F);
                    const float ny = std::cos(static_cast<float>(first_row + row) * 0.07F);
                    const float length = std::sqrt(nx * nx + ny * ny + 4.0F);
                    const std::array normal{nx / length, ny / length, 2.0F / length};
                    std::byte* texel = texels.data() + (std::size_t{row} * 300 + x) * 4;
                    for (std::size_t component = 0; component < 3; ++component)
                    {
                        texel[component] = static_cast<std::byte>(std::lround((normal[component] + 1.0F) * 127.5F));
                    }
                    texel[3] = std::byte{255};
                }
            }
            return {};
        }
    };
    const auto cook_with = [](JobScheduler* scheduler) {
        PatternSource color{300, 200, TextureFormat::R8G8B8A8_SRGB};
        NormalSource normal;
        const std::array layers{
            VirtualTextureLayerSource{.source = &color, .cook = {.quality = BlockCompressionQuality::FAST}},
            VirtualTextureLayerSource{.source = &normal, .cook = {.content = TextureContent::NORMAL_MAP}},
        };
        return cook(layers, VirtualTextureCookSettings{.tile_size = 64}, scheduler);
    };
    const Cooked alone = cook_with(nullptr);
    ThreadJobScheduler scheduler{8};
    const Cooked together = cook_with(&scheduler);
    EXPECT_EQ(alone.head, together.head);
    EXPECT_EQ(alone.data, together.data);

    const std::expected<VirtualTextureView, AssetError> view = VirtualTextureView::parse(alone.head);
    ASSERT_TRUE(view) << view.error().message;
    ASSERT_EQ(view->layer_count(), 2U);
    EXPECT_EQ(view->layer(0).format, TextureFormat::BC7_SRGB_BLOCK);
    EXPECT_EQ(view->layer(1).format, TextureFormat::BC5_UNORM_BLOCK);
    EXPECT_EQ(view->layer(0).tile_bytes, 72U * 72U); // BC7: a byte a texel
    EXPECT_EQ(view->layer(1).tile_bytes, 72U * 72U);
    MemoryTileReader reader{alone.data};
    EXPECT_EQ(validate_virtual_texture(*view, reader), std::vector<std::string>{});

    // A tile's layers are stored one after the other: one read fetches them all.
    const auto [first, end] = view->tile_range(view->tile_index(0, 2, 1));
    EXPECT_EQ(view->tile(view->tile_index(0, 2, 1), 0).offset, first);
    EXPECT_EQ(view->tile(view->tile_index(0, 2, 1), 1).offset + view->tile(view->tile_index(0, 2, 1), 1).stored, end);

    // The normal map's export decodes to unit normals at every level.
    const std::expected<TextureAsset, AssetError> exported = export_virtual_texture(*view, reader, 1);
    ASSERT_TRUE(exported) << exported.error().message;
    EXPECT_EQ(exported->format, TextureFormat::BC5_UNORM_BLOCK);
    EXPECT_EQ(exported->mip_levels, view->level_count());
}

TEST(VirtualTextureTest, WrappedTexturesBorrowTheirBordersFromTheOppositeEdges)
{
    // Whole tiles (512 × 256 in tiles of 128: the validator checks the seams across the edges too) and partial ones (300 ×
    // 200 in tiles of 64), one channel kept as it is.
    for (const auto& [width, height, tile_size] : {std::tuple{512U, 256U, 128U}, std::tuple{300U, 200U, 64U}})
    {
        SCOPED_TRACE(std::format("{} x {}, tiles of {}", width, height, tile_size));
        PatternSource source{width, height, TextureFormat::R8_UNORM};
        const VirtualTextureLayerSource layer{.source = &source, .cook = {.encoding = TextureEncoding::KEEP}};
        const Cooked cooked = cook(std::span{&layer, 1}, VirtualTextureCookSettings{.tile_size = tile_size, .address = VirtualTextureAddress::WRAP});
        const std::expected<VirtualTextureView, AssetError> view = VirtualTextureView::parse(cooked.head);
        ASSERT_TRUE(view) << view.error().message;
        EXPECT_EQ(view->address(), VirtualTextureAddress::WRAP);
        EXPECT_EQ(view->layer(0).format, TextureFormat::R8_UNORM);
        expect_tiles_match(*view, cooked.data, reference_levels(width, height, 1, tile_size), 1, view->level_count());
        MemoryTileReader reader{cooked.data};
        EXPECT_EQ(validate_virtual_texture(*view, reader), std::vector<std::string>{});

        // The first tile's left border is the last columns of the texture.
        const std::vector<std::byte> first = read_tile(*view, cooked.data, view->tile_index(0, 0, 0), 0);
        const std::uint32_t stored = view->stored_tile_size();
        for (std::uint32_t x = 0; x < VIRTUAL_TEXTURE_BORDER; ++x)
        {
            EXPECT_EQ(std::to_integer<std::uint8_t>(first[std::size_t{VIRTUAL_TEXTURE_BORDER} * stored + x]),
                      pattern(width - VIRTUAL_TEXTURE_BORDER + x, 0, 0));
        }
    }
}

TEST(VirtualTextureTest, DamagedHeadsTilesAndDirectoriesAreFound)
{
    PatternSource source{600, 300, TextureFormat::R8G8B8A8_UNORM};
    const VirtualTextureLayerSource layer{.source = &source, .cook = {.encoding = TextureEncoding::KEEP}};
    const Cooked cooked = cook(std::span{&layer, 1}, VirtualTextureCookSettings{.tile_size = 64});
    const std::expected<VirtualTextureView, AssetError> view = VirtualTextureView::parse(cooked.head);
    ASSERT_TRUE(view) << view.error().message;

    // Heads: a field changed, or the head cut short.
    const auto damaged = [&](std::size_t offset, std::byte value) {
        std::vector<std::byte> head = cooked.head;
        head[offset] = value;
        return head;
    };
    const std::size_t directory = VIRTUAL_TEXTURE_HEADER_BYTES + VIRTUAL_TEXTURE_LAYER_BYTES + std::size_t{view->level_count()} * VIRTUAL_TEXTURE_LEVEL_BYTES;
    const std::vector<std::pair<std::string_view, std::vector<std::byte>>> heads{
        {"magic", damaged(0, std::byte{'X'})},
        {"version 0", damaged(4, std::byte{0})},
        {"address", damaged(6, std::byte{7})},
        {"compression", damaged(7, std::byte{9})},
        {"width", damaged(9, std::byte{0x40})},
        {"tile size", damaged(16, std::byte{100})},
        {"border", damaged(18, std::byte{5})},
        {"layer count", damaged(20, std::byte{0})},
        {"level count", damaged(21, std::byte{9})},
        {"reserved", damaged(22, std::byte{1})},
        {"tile count", damaged(24, std::byte{0xFF})},
        {"layer format", damaged(VIRTUAL_TEXTURE_HEADER_BYTES, std::byte{0x7F})},
        {"level record", damaged(VIRTUAL_TEXTURE_HEADER_BYTES + VIRTUAL_TEXTURE_LAYER_BYTES, std::byte{0x11})},
        {"entry size", damaged(directory + 8 + 3, std::byte{0x40})},
        {"entry offset", damaged(directory + 7, std::byte{0x40})},
        {"cut short", std::vector<std::byte>{cooked.head.begin(), cooked.head.end() - 1}},
    };
    for (const auto& [what, head] : heads)
    {
        const std::expected<VirtualTextureView, AssetError> parsed = VirtualTextureView::parse(head);
        ASSERT_FALSE(parsed) << what;
        EXPECT_EQ(parsed.error().code, AssetErrorCode::CORRUPT) << what;
    }
    const std::expected<VirtualTextureView, AssetError> newer = VirtualTextureView::parse(damaged(4, std::byte{2}));
    ASSERT_FALSE(newer);
    EXPECT_EQ(newer.error().code, AssetErrorCode::DECODE_FAILED);

    // A byte of a tile changed: that tile no longer reads; the validator names it.
    std::vector<std::byte> data = cooked.data;
    const std::uint32_t victim = view->tile_index(0, 3, 2);
    data[static_cast<std::size_t>(view->tile(victim, 0).offset + 5)] ^= std::byte{0x5A};
    std::vector<std::byte> texels(view->layer(0).tile_bytes);
    const VirtualTextureTile tile = view->tile(victim, 0);
    EXPECT_EQ(read_virtual_tile(*view, victim, 0, std::span{data}.subspan(static_cast<std::size_t>(tile.offset), tile.stored), texels), AssetErrorCode::CORRUPT);
    MemoryTileReader damaged_reader{data};
    EXPECT_FALSE(validate_virtual_texture(*view, damaged_reader).empty());

    // Two tiles' entries swapped: each reads, but the seams no longer join.
    std::vector<std::byte> swapped = cooked.head;
    const std::size_t one = directory + std::size_t{view->tile_index(0, 1, 1)} * VIRTUAL_TEXTURE_TILE_ENTRY_BYTES;
    const std::size_t other = directory + std::size_t{view->tile_index(0, 4, 3)} * VIRTUAL_TEXTURE_TILE_ENTRY_BYTES;
    std::swap_ranges(swapped.begin() + static_cast<std::ptrdiff_t>(one), swapped.begin() + static_cast<std::ptrdiff_t>(one + VIRTUAL_TEXTURE_TILE_ENTRY_BYTES),
                     swapped.begin() + static_cast<std::ptrdiff_t>(other));
    const std::expected<VirtualTextureView, AssetError> swapped_view = VirtualTextureView::parse(swapped);
    ASSERT_TRUE(swapped_view) << swapped_view.error().message;
    MemoryTileReader reader{cooked.data};
    const std::vector<std::string> seams = validate_virtual_texture(*swapped_view, reader);
    EXPECT_FALSE(seams.empty());

    // Random damage to the head is refused or parses into something the validator can walk.
    std::mt19937 generator{20261205};
    for (int round = 0; round < 1000; ++round)
    {
        std::vector<std::byte> head = cooked.head;
        const std::size_t at = std::uniform_int_distribution<std::size_t>{0, head.size() - 1}(generator);
        head[at] ^= static_cast<std::byte>(std::uniform_int_distribution<int>{1, 255}(generator));
        const std::expected<VirtualTextureView, AssetError> parsed = VirtualTextureView::parse(head);
        if (parsed)
        {
            MemoryTileReader walker{cooked.data};
            static_cast<void>(validate_virtual_texture(*parsed, walker, 4));
        }
    }
}

TEST(VirtualTextureTest, LargeSourcesAreCookedInMemoryBoundedByTheirWidth)
{
    // A source four times taller holds the same rows at once: the cooker keeps about a tile row per level, never a level.
    const auto peak = [](std::uint32_t height) {
        PatternSource source{1024, height, TextureFormat::R8_UNORM};
        const VirtualTextureLayerSource layer{.source = &source, .cook = {.encoding = TextureEncoding::KEEP}};
        MemoryTileWriter discard{true};
        VirtualTextureCookStatistics statistics;
        const std::expected<std::vector<std::byte>, ImportError> head =
            cook_virtual_texture(std::span{&layer, 1}, VirtualTextureCookSettings{.compression = CompressionKind::NONE},
                                 AssetKey{.guid = *AssetGuid::parse("1a2b3c4d-5e6f-4071-8293-a4b5c6d7e8f9")}, discard, nullptr, &statistics);
        EXPECT_TRUE(head) << (head ? std::string{} : head.error().message);
        EXPECT_EQ(statistics.texels_read, std::uint64_t{1024} * height);
        EXPECT_EQ(discard.written(), statistics.data_bytes);
        EXPECT_TRUE(discard.bytes().empty());
        return statistics;
    };
    const VirtualTextureCookStatistics shorter = peak(2048);
    const VirtualTextureCookStatistics taller = peak(8192);
    EXPECT_LE(taller.peak_row_bytes, shorter.peak_row_bytes + shorter.peak_row_bytes / 8) << "the height barely matters";
    const std::uint64_t level_bytes = std::uint64_t{1024} * 8192 * 4 * sizeof(float);
    const std::uint64_t window_bytes = 2 * std::uint64_t{VIRTUAL_TEXTURE_TILE_SIZE + 2 * VIRTUAL_TEXTURE_BORDER + 4} * 1024 * 4 * sizeof(float);
    EXPECT_LE(taller.peak_row_bytes, window_bytes);
    EXPECT_LT(taller.peak_row_bytes * 16, level_bytes);
    // Cooked tiles wait for their group's last row: at most a group of tile rows per level.
    const std::uint64_t tile_bytes = std::uint64_t{VIRTUAL_TEXTURE_TILE_SIZE + 2 * VIRTUAL_TEXTURE_BORDER} * (VIRTUAL_TEXTURE_TILE_SIZE + 2 * VIRTUAL_TEXTURE_BORDER);
    EXPECT_LE(taller.peak_pending_bytes, 2 * std::uint64_t{VIRTUAL_TEXTURE_ORDER_GROUP} * (1024 / VIRTUAL_TEXTURE_TILE_SIZE) * tile_bytes);
    EXPECT_EQ(taller.stored_tiles, 0U) << "nothing is compressed: nothing counts as stored for not shrinking";
}

TEST(VirtualTextureTest, LayersAndSettingsTheCookerCannotUseAreRefused)
{
    PatternSource small{256, 256, TextureFormat::R8G8B8A8_UNORM};
    PatternSource other_size{128, 256, TextureFormat::R8G8B8A8_UNORM};
    BrokenSource astc{256, 256, TextureFormat::ASTC_4x4_UNORM_BLOCK};
    BrokenSource huge{MAXIMUM_VIRTUAL_TEXTURE_SIZE * 2, 64, TextureFormat::R8_UNORM};
    BrokenSource broken{256, 256, TextureFormat::R8_UNORM};
    const auto refused = [](std::span<const VirtualTextureLayerSource> layers, const VirtualTextureCookSettings& settings) {
        MemoryTileWriter writer;
        const std::expected<std::vector<std::byte>, ImportError> head = cook_virtual_texture(layers, settings, AssetKey{}, writer);
        EXPECT_FALSE(head);
        return head ? ImportErrorCode::NONE : head.error().code;
    };
    const VirtualTextureLayerSource good{.source = &small};
    EXPECT_EQ(refused({}, {}), ImportErrorCode::INVALID_CONTENT);
    const std::array five{good, good, good, good, good};
    EXPECT_EQ(refused(five, {}), ImportErrorCode::INVALID_CONTENT);
    const std::array mismatched{good, VirtualTextureLayerSource{.source = &other_size}};
    EXPECT_EQ(refused(mismatched, {}), ImportErrorCode::INVALID_CONTENT);
    EXPECT_EQ(refused(std::span{&good, 1}, {.tile_size = 100}), ImportErrorCode::INVALID_CONTENT);
    EXPECT_EQ(refused(std::span{&good, 1}, {.tile_size = 512}), ImportErrorCode::INVALID_CONTENT);
    const VirtualTextureLayerSource compressed{.source = &astc};
    EXPECT_EQ(refused(std::span{&compressed, 1}, {}), ImportErrorCode::UNSUPPORTED);
    const VirtualTextureLayerSource too_wide{.source = &huge};
    EXPECT_EQ(refused(std::span{&too_wide, 1}, {}), ImportErrorCode::LIMIT_EXCEEDED);
    const VirtualTextureLayerSource failing{.source = &broken, .cook = {.encoding = TextureEncoding::KEEP}};
    EXPECT_EQ(refused(std::span{&failing, 1}, {}), ImportErrorCode::INPUT_OUTPUT);
    const VirtualTextureLayerSource nothing{};
    EXPECT_EQ(refused(std::span{&nothing, 1}, {}), ImportErrorCode::INVALID_CONTENT);

    // Imported textures: the first image of what is read; compressed blocks decoded; ASTC refused.
    ImportedTexture texture{.width = 4, .height = 4, .layers = 2, .format = TextureFormat::R8_UNORM, .texels = std::vector<std::byte>(32)};
    texture.texels[16] = std::byte{9};
    std::expected<ImportedTextureSource, ImportError> image = ImportedTextureSource::make(texture);
    ASSERT_TRUE(image) << image.error().message;
    std::array<std::byte, 16> rows{};
    ASSERT_TRUE(image->read_rows(0, 4, rows));
    EXPECT_EQ(rows, (std::array<std::byte, 16>{}));
    ImportedTexture blocks{.width = 4, .height = 4, .format = TextureFormat::ASTC_4x4_UNORM_BLOCK, .texels = std::vector<std::byte>(16)};
    EXPECT_FALSE(ImportedTextureSource::make(blocks));
    ImportedTexture short_texture{.width = 4, .height = 4, .format = TextureFormat::R8_UNORM, .texels = std::vector<std::byte>(15)};
    EXPECT_FALSE(ImportedTextureSource::make(short_texture));
}

TEST(VirtualTextureTest, SidecarsCookVirtualTexturesIntoPacksReadByRanges)
{
    // A color image and a normal map beside it, one sidecar making them a virtual texture of two layers.
    const ScratchDirectory directory{test_name()};
    const std::filesystem::path root = directory.path();
    std::vector<std::byte> color_samples(std::size_t{300} * 200 * 4);
    std::vector<std::byte> normal_samples(std::size_t{300} * 200 * 4);
    for (std::uint32_t y = 0; y < 200; ++y)
    {
        for (std::uint32_t x = 0; x < 300; ++x)
        {
            for (std::uint32_t channel = 0; channel < 4; ++channel)
            {
                color_samples[(std::size_t{y} * 300 + x) * 4 + channel] = static_cast<std::byte>(pattern(x, y, channel));
            }
            normal_samples[(std::size_t{y} * 300 + x) * 4 + 0] = static_cast<std::byte>(128 + (x % 32));
            normal_samples[(std::size_t{y} * 300 + x) * 4 + 1] = static_cast<std::byte>(128 - (y % 32));
            normal_samples[(std::size_t{y} * 300 + x) * 4 + 2] = std::byte{230};
            normal_samples[(std::size_t{y} * 300 + x) * 4 + 3] = std::byte{255};
        }
    }
    write_file(root / "ground.png", gfx::tests::write_png(300, 200, 4, 8, color_samples));
    write_file(root / "ground_normal.png", gfx::tests::write_png(300, 200, 4, 8, normal_samples));
    const std::string sidecar = R"({"format": "gfx.asset.meta", "version": 1, "guid": "5e6f7081-92a3-4b4c-8d5e-6f708192a3b4",
                                   "cook": {"quality": "FAST"},
                                   "virtual_texture": {"tile_size": 64, "address": "WRAP",
                                                       "layers": [{"source": "ground_normal.png", "content": "NORMAL_MAP"}]},
                                   "variants": [{"variant": 1, "drop_mip_levels": 1}]})";
    write_text(root / "ground.png.meta", sidecar);

    // The sidecar round trips.
    const std::expected<AssetMeta, ImportError> meta = parse_meta(sidecar);
    ASSERT_TRUE(meta) << meta.error().message;
    ASSERT_TRUE(meta->virtual_texture);
    EXPECT_EQ(meta->virtual_texture->settings.tile_size, 64U);
    EXPECT_EQ(meta->virtual_texture->settings.address, VirtualTextureAddress::WRAP);
    ASSERT_EQ(meta->virtual_texture->layers.size(), 1U);
    EXPECT_EQ(meta->virtual_texture->layers[0].cook.content, TextureContent::NORMAL_MAP);
    EXPECT_EQ(parse_meta(format_meta(*meta)), *meta);
    AssetMeta plain{.guid = meta->guid, .virtual_texture = VirtualTextureMeta{}};
    EXPECT_TRUE(format_meta(plain).contains("\"virtual_texture\": {}"));
    EXPECT_EQ(parse_meta(format_meta(plain)), plain);
    EXPECT_NE(settings_text(*meta, ImportKind::TEXTURE), settings_text(plain, ImportKind::TEXTURE));
    for (const std::string_view wrong : {R"("virtual_texture": {"tile_size": 100})", R"("virtual_texture": {"layers": [{}]})",
                                         R"("virtual_texture": {"layers": ["x"]})", R"("virtual_texture": {"address": "MIRROR"})",
                                         R"("virtual_texture": {"layers": [{"source": "a"}, {"source": "b"}, {"source": "c"}, {"source": "d"}]})"})
    {
        const std::expected<AssetMeta, ImportError> refused =
            parse_meta(std::format(R"({{"format": "gfx.asset.meta", "version": 1, "guid": "5e6f7081-92a3-4b4c-8d5e-6f708192a3b4", {}}})", wrong));
        ASSERT_FALSE(refused) << wrong;
        EXPECT_EQ(refused.error().code, ImportErrorCode::INVALID_CONTENT) << wrong;
    }

    // Cooked: the head under the sidecar's GUID, the tile data under the derived one; the variant skipped with a warning.
    DerivedDataCache cache{utf8(root / "cache")};
    ThreadJobScheduler scheduler{4};
    AssetCooker cooker{CookerDescription{.cache = &cache, .scheduler = &scheduler, .root = utf8(root)}};
    std::expected<std::vector<CookedAsset>, ImportError> cooked = cooker.cook(utf8(root / "ground.png"));
    ASSERT_TRUE(cooked) << cooked.error().message;
    ASSERT_EQ(cooked->size(), 2U);
    const CookedAsset& head = (*cooked)[0];
    const CookedAsset& tiles = (*cooked)[1];
    EXPECT_EQ(head.guid, meta->guid);
    EXPECT_EQ(head.type, asset_type_id<VirtualTextureAsset>());
    EXPECT_EQ(tiles.guid, derive_asset_guid(meta->guid, VIRTUAL_TEXTURE_TILES_KEY));
    EXPECT_EQ(tiles.type, AssetTypeId::from_name(VIRTUAL_TEXTURE_TILES_TYPE_NAME));
    EXPECT_TRUE(head.dependencies.empty()) << "the tile data is read by ranges, never loaded whole";
    EXPECT_TRUE(std::ranges::any_of(head.files, [](const std::string& file) { return file.ends_with("ground_normal.png"); }));
    EXPECT_FALSE(cooker.diagnostics().entries().empty());
    const std::expected<VirtualTextureView, AssetError> view = VirtualTextureView::parse(head.bytes);
    ASSERT_TRUE(view) << view.error().message;
    EXPECT_EQ(view->data(), (AssetKey{.guid = tiles.guid}));
    EXPECT_EQ(view->layer(0).format, TextureFormat::BC7_SRGB_BLOCK);
    EXPECT_EQ(view->layer(1).format, TextureFormat::BC5_UNORM_BLOCK);
    MemoryTileReader reader{tiles.bytes};
    EXPECT_EQ(validate_virtual_texture(*view, reader), std::vector<std::string>{});

    // Cooked again: both from the cache, the same bytes; the normal map changed: cooked again.
    std::expected<std::vector<CookedAsset>, ImportError> again = cooker.cook(utf8(root / "ground.png"));
    ASSERT_TRUE(again) << again.error().message;
    ASSERT_EQ(again->size(), 2U);
    EXPECT_TRUE((*again)[0].cached);
    EXPECT_TRUE((*again)[1].cached);
    EXPECT_EQ((*again)[0].bytes, head.bytes);
    EXPECT_EQ((*again)[1].bytes, tiles.bytes);
    normal_samples[0] = std::byte{40};
    write_file(root / "ground_normal.png", gfx::tests::write_png(300, 200, 4, 8, normal_samples));
    std::expected<std::vector<CookedAsset>, ImportError> changed = cooker.cook(utf8(root / "ground.png"));
    ASSERT_TRUE(changed) << changed.error().message;
    EXPECT_FALSE((*changed)[0].cached);
    EXPECT_NE((*changed)[1].bytes, tiles.bytes);

    // Packed, mounted and loaded: the head through the AssetManager, its tiles read by ranges of the pack, stored as they are.
    ASSERT_TRUE(write_asset_pack(*changed, utf8(root / "ground.gfxpack")));
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    ASSERT_TRUE(filesystem.mount({.path = utf8(root / "ground.gfxpack"), .access = MountAccess::MAPPED}));
    PackAssetSource packs{filesystem};
    AssetManager manager{AssetManagerDescription{.source = &packs}};
    manager.register_type<VirtualTextureAsset>();
    AssetReference<VirtualTextureAsset> texture = manager.request<VirtualTextureAsset>(meta->guid);
    std::uint64_t frame = 0;
    while (manager.state(texture) != AssetState::READY && manager.state(texture) != AssetState::LOAD_FAILED && frame < 100000)
    {
        manager.pump(++frame);
    }
    ASSERT_EQ(manager.state(texture), AssetState::READY);
    const VirtualTextureView& loaded = manager.get(texture).view;
    ASSERT_TRUE(loaded.valid());
    const std::optional<VirtualEntry> entry = filesystem.find(loaded.data());
    ASSERT_TRUE(entry);
    EXPECT_EQ(entry->size, loaded.data_bytes());
    EXPECT_TRUE(filesystem.stored_uncompressed(*entry));
    const std::optional<StoredRange> range = filesystem.stored_range(*entry);
    ASSERT_TRUE(range);
    ASSERT_FALSE(range->mapped.empty());
    const std::span<const std::byte> stored = range->mapped.subspan(static_cast<std::size_t>(range->first), static_cast<std::size_t>(range->end - range->first));
    EXPECT_TRUE(std::ranges::equal(stored, (*changed)[1].bytes));
    MemoryTileReader ranges{stored};
    EXPECT_EQ(validate_virtual_texture(loaded, ranges), std::vector<std::string>{});
}

} // namespace
