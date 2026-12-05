// Virtual-texture cooking: sources read in bands of rows, levels made row by row as their rows arrive, tile rows cut, tiles
// encoded on the application's jobs, compressed and written in groups along Hilbert curves (docs/asset-formats.md
// "Virtual textures").
module gfx.assets.import;

import std;
import gfx.core.enums;
import gfx.core.jobs;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

static_assert(std::has_single_bit(VIRTUAL_TEXTURE_ORDER_GROUP), "groups are stored along a Hilbert curve: a power of two");

/// Tiles across a group as a Hilbert curve's order.
constexpr std::uint32_t GROUP_ORDER = static_cast<std::uint32_t>(std::countr_zero(VIRTUAL_TEXTURE_ORDER_GROUP));

/// How a format's texels are stored.
struct TexelLayout
{
    std::uint32_t channels = 0;        // 1, 2 or 4
    std::uint32_t component_bytes = 0; // 1, 2 or 4
    bool floating = false;             // 16- or 32-bit floats (else unsigned normalized)
    bool srgb = false;                 // red, green and blue sRGB-encoded

    [[nodiscard]] constexpr auto texel_bytes() const noexcept -> std::uint32_t
    {
        return channels * component_bytes;
    }
};

/// The layout of @p format's texels, or std::nullopt when a TiledImageSource does not read it.
[[nodiscard]] constexpr auto
texel_layout(TextureFormat format) noexcept -> std::optional<TexelLayout>
{
    switch (format)
    {
        case TextureFormat::R8_UNORM:
            return TexelLayout{.channels = 1, .component_bytes = 1};
        case TextureFormat::R8G8_UNORM:
            return TexelLayout{.channels = 2, .component_bytes = 1};
        case TextureFormat::R8G8B8A8_UNORM:
            return TexelLayout{.channels = 4, .component_bytes = 1};
        case TextureFormat::R8G8B8A8_SRGB:
            return TexelLayout{.channels = 4, .component_bytes = 1, .srgb = true};
        case TextureFormat::R16_UNORM:
            return TexelLayout{.channels = 1, .component_bytes = 2};
        case TextureFormat::R16G16_UNORM:
            return TexelLayout{.channels = 2, .component_bytes = 2};
        case TextureFormat::R16G16B16A16_UNORM:
            return TexelLayout{.channels = 4, .component_bytes = 2};
        case TextureFormat::R16_SFLOAT:
            return TexelLayout{.channels = 1, .component_bytes = 2, .floating = true};
        case TextureFormat::R16G16_SFLOAT:
            return TexelLayout{.channels = 2, .component_bytes = 2, .floating = true};
        case TextureFormat::R16G16B16A16_SFLOAT:
            return TexelLayout{.channels = 4, .component_bytes = 2, .floating = true};
        case TextureFormat::R32_SFLOAT:
            return TexelLayout{.channels = 1, .component_bytes = 4, .floating = true};
        case TextureFormat::R32G32_SFLOAT:
            return TexelLayout{.channels = 2, .component_bytes = 4, .floating = true};
        case TextureFormat::R32G32B32A32_SFLOAT:
            return TexelLayout{.channels = 4, .component_bytes = 4, .floating = true};
        default:
            return std::nullopt;
    }
}

/// sRGB codes in linear light, and the linear values where each code gives way to the next.
struct SrgbTables
{
    std::array<float, 256> to_linear{};  // code → linear value
    std::array<float, 255> thresholds{}; // the linear value of code + 0.5: from it on, code + 1 is the nearest
};

[[nodiscard]] auto
srgb_tables() noexcept -> const SrgbTables&
{
    static const SrgbTables tables = [] {
        const auto decode = [](double encoded) noexcept -> double {
            return encoded <= 0.04045 ? encoded / 12.92 : std::pow((encoded + 0.055) / 1.055, 2.4);
        };
        SrgbTables made{};
        for (std::size_t code = 0; code < made.to_linear.size(); ++code)
        {
            made.to_linear[code] = static_cast<float>(decode(static_cast<double>(code) / 255.0));
        }
        for (std::size_t code = 0; code < made.thresholds.size(); ++code)
        {
            made.thresholds[code] = static_cast<float>(decode((static_cast<double>(code) + 0.5) / 255.0));
        }
        return made;
    }();
    return tables;
}

/// The nearest sRGB code of the linear value @p value (each code's own linear value gives that code back).
[[nodiscard]] auto
srgb_code(float value) noexcept -> std::uint8_t
{
    if (!(value > 0.0F))
    {
        return 0;
    }
    const std::array<float, 255>& thresholds = srgb_tables().thresholds;
    return static_cast<std::uint8_t>(std::upper_bound(thresholds.begin(), thresholds.end(), value) - thresholds.begin());
}

/// @p value clamped to [0, 1] (NaN: 0) and scaled to @p maximum, rounded.
[[nodiscard]] auto
unorm_code(float value,
           float maximum) noexcept -> std::uint32_t
{
    const float clamped = value > 0.0F ? std::min(value, 1.0F) : 0.0F;
    return static_cast<std::uint32_t>(std::lround(clamped * maximum));
}

/// Reads the texel at @p texel into @p values (RGBA; missing channels 0, alpha 1; sRGB channels in linear light).
void
decode_texel(const TexelLayout& layout,
             const std::byte* texel,
             float* values) noexcept
{
    values[0] = 0.0F;
    values[1] = 0.0F;
    values[2] = 0.0F;
    values[3] = 1.0F;
    for (std::uint32_t channel = 0; channel < layout.channels; ++channel)
    {
        const std::byte* component = texel + channel * layout.component_bytes;
        if (layout.component_bytes == 1)
        {
            const auto code = std::to_integer<std::uint32_t>(*component);
            values[channel] = layout.srgb && channel < 3 ? srgb_tables().to_linear[code] : static_cast<float>(code) / 255.0F;
        }
        else if (layout.component_bytes == 2)
        {
            std::uint16_t bits = 0;
            std::memcpy(&bits, component, sizeof(bits));
            values[channel] = layout.floating ? static_cast<float>(std::bit_cast<std::float16_t>(bits)) : static_cast<float>(bits) / 65535.0F;
        }
        else
        {
            std::memcpy(&values[channel], component, sizeof(float));
        }
    }
}

/// Writes @p values (RGBA, as decode_texel() reads them) as a texel of @p layout at @p texel.
void
encode_texel(const TexelLayout& layout,
             const float* values,
             std::byte* texel) noexcept
{
    for (std::uint32_t channel = 0; channel < layout.channels; ++channel)
    {
        std::byte* component = texel + channel * layout.component_bytes;
        if (layout.component_bytes == 1)
        {
            *component = static_cast<std::byte>(layout.srgb && channel < 3 ? srgb_code(values[channel]) : unorm_code(values[channel], 255.0F));
        }
        else if (layout.component_bytes == 2)
        {
            const std::uint16_t bits = layout.floating ? std::bit_cast<std::uint16_t>(static_cast<std::float16_t>(values[channel]))
                                                       : static_cast<std::uint16_t>(unorm_code(values[channel], 65535.0F));
            std::memcpy(component, &bits, sizeof(bits));
        }
        else
        {
            std::memcpy(component, &values[channel], sizeof(float));
        }
    }
}

/// @p coordinate (a level's texel, possibly outside it) mapped into [0, @p size) by @p address.
[[nodiscard]] constexpr auto
address_texel(std::int64_t coordinate,
              std::uint32_t size,
              VirtualTextureAddress address) noexcept -> std::uint32_t
{
    const auto extent = static_cast<std::int64_t>(size);
    if (address == VirtualTextureAddress::WRAP)
    {
        return static_cast<std::uint32_t>(((coordinate % extent) + extent) % extent);
    }
    return static_cast<std::uint32_t>(std::clamp<std::int64_t>(coordinate, 0, extent - 1));
}

/// One layer as cooked.
struct LayerPlan
{
    TiledImageSource* source = nullptr;
    TexelLayout layout{};                             // of the source's texels (the tiles before encoding)
    TextureFormat working = TextureFormat::UNDEFINED; // the source's format
    TextureFormat cooked = TextureFormat::UNDEFINED;  // the tiles' format
    TextureCookSettings cook{};
    std::uint32_t tile_bytes = 0;
    bool normal_map = false; // renormalized when levels are made
};

/// A cooked tile waiting for the rest of its group.
struct CookedTile
{
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::array<std::vector<std::byte>, MAXIMUM_VIRTUAL_TEXTURE_LAYERS> layers{};
};

/// The tiles of a band of tile rows, written once every row is cut.
struct Group
{
    std::uint32_t rows = 0;
    std::uint64_t bytes = 0;
    std::vector<CookedTile> tiles{};
};

/// A level being made: its rows as they arrive (float RGBA, layer after layer), those still needed kept.
struct LevelState
{
    VirtualTextureLevel record{};
    std::uint32_t produced = 0;                  // rows made so far
    std::uint32_t window_first = 0;              // the row window.front() is
    std::deque<std::vector<float>> window{};     // rows still needed
    std::uint32_t head_rows = 0;                 // WRAP: its first rows, kept to the end
    std::vector<std::vector<float>> head{};
    std::vector<std::vector<float>> spare{};     // row storage to reuse
    std::uint32_t emitted = 0;                   // tile rows cut
    std::map<std::uint32_t, Group> groups{};     // bands of tile rows not written yet
};

class VirtualTextureCooker
{
public:
    VirtualTextureCooker(std::vector<LayerPlan> layers,
                         std::vector<VirtualTextureLevel> levels,
                         const VirtualTextureCookSettings& settings,
                         VirtualTileWriter& output,
                         JobScheduler* scheduler,
                         VirtualTextureCookStatistics& statistics)
        : m_layers{std::move(layers)}
        , m_tile_size{settings.tile_size}
        , m_stored_size{settings.tile_size + 2 * VIRTUAL_TEXTURE_BORDER}
        , m_address{settings.address}
        , m_compression{settings.compression}
        , m_compression_level{settings.compression_level}
        , m_output{output}
        , m_scheduler{scheduler}
        , m_statistics{statistics}
    {
        // Each level's state; WRAP keeps a level's first rows (the borders of its last tile row and its first tile row).
        m_levels.resize(levels.size());
        for (std::size_t index = 0; index < levels.size(); ++index)
        {
            m_levels[index].record = levels[index];
            m_levels[index].head_rows = m_address == VirtualTextureAddress::WRAP ? std::min(levels[index].height, m_tile_size + VIRTUAL_TEXTURE_BORDER) : 0;
        }
        const VirtualTextureLevel& tail = levels.back();
        m_directory.resize(std::size_t{tail.first_tile + tail.tiles_x * tail.tiles_y} * m_layers.size());
    }

    [[nodiscard]] auto run(AssetKey data) -> std::expected<std::vector<std::byte>, ImportError>
    {
        // Level 0's rows read from the sources a band at a time; everything else follows from push_row().
        const std::uint32_t width = m_levels.front().record.width;
        const std::uint32_t height = m_levels.front().record.height;
        std::vector<std::vector<std::byte>> reads(m_layers.size());
        for (std::size_t layer = 0; layer < m_layers.size(); ++layer)
        {
            reads[layer].resize(std::size_t{VIRTUAL_TEXTURE_SOURCE_ROWS} * width * m_layers[layer].layout.texel_bytes());
        }
        for (std::uint32_t first = 0; first < height; first += VIRTUAL_TEXTURE_SOURCE_ROWS)
        {
            const std::uint32_t rows = std::min(VIRTUAL_TEXTURE_SOURCE_ROWS, height - first);
            for (std::size_t layer = 0; layer < m_layers.size(); ++layer)
            {
                const std::size_t bytes = std::size_t{rows} * width * m_layers[layer].layout.texel_bytes();
                std::expected<void, ImportError> read = m_layers[layer].source->read_rows(first, rows, std::span{reads[layer]}.first(bytes));
                if (!read)
                {
                    return std::unexpected(std::move(read.error()));
                }
            }
            m_statistics.texels_read += std::uint64_t{rows} * width * m_layers.size();
            for (std::uint32_t row = 0; row < rows; ++row)
            {
                std::vector<float> values = take_row(0);
                for (std::size_t layer = 0; layer < m_layers.size(); ++layer)
                {
                    const TexelLayout& layout = m_layers[layer].layout;
                    const std::byte* texels = reads[layer].data() + std::size_t{row} * width * layout.texel_bytes();
                    float* target = values.data() + layer * std::size_t{width} * 4;
                    for (std::uint32_t x = 0; x < width; ++x)
                    {
                        decode_texel(layout, texels + std::size_t{x} * layout.texel_bytes(), target + std::size_t{x} * 4);
                    }
                }
                std::expected<void, ImportError> pushed = push_row(0, std::move(values));
                if (!pushed)
                {
                    return std::unexpected(std::move(pushed.error()));
                }
            }
        }

        // Every level made, cut and written.
        for (std::size_t index = 0; index < m_levels.size(); ++index)
        {
            const LevelState& level = m_levels[index];
            if (level.produced != level.record.height || level.emitted != level.record.tiles_y || !level.groups.empty())
            {
                return import_failure(ImportErrorCode::INTERNAL, std::format("level {} of the virtual texture was not finished", index));
            }
        }

        // The head last: its directory is complete now.
        VirtualTextureHeadDescription head{.width = width,
                                           .height = height,
                                           .tile_size = m_tile_size,
                                           .address = m_address,
                                           .compression = m_compression,
                                           .data = data,
                                           .data_bytes = m_data_bytes,
                                           .tiles = std::move(m_directory)};
        for (const LayerPlan& layer : m_layers)
        {
            head.layers.push_back(layer.cooked);
        }
        std::expected<std::vector<std::byte>, AssetError> written = write_virtual_texture_head(head);
        if (!written)
        {
            return import_failure(ImportErrorCode::INTERNAL, std::format("the virtual texture's head was refused: {}", written.error().message));
        }
        m_statistics.data_bytes = m_data_bytes;
        return std::move(*written);
    }

private:
    /// Floats of one row of level @p index (every layer).
    [[nodiscard]] auto row_floats(std::size_t index) const noexcept -> std::size_t
    {
        return m_layers.size() * std::size_t{m_levels[index].record.width} * 4;
    }

    /// Storage for a row of level @p index (reused when one was dropped).
    [[nodiscard]] auto take_row(std::size_t index) -> std::vector<float>
    {
        LevelState& level = m_levels[index];
        if (!level.spare.empty())
        {
            std::vector<float> row = std::move(level.spare.back());
            level.spare.pop_back();
            return row;
        }
        return std::vector<float>(row_floats(index));
    }

    /// The tile row of level @p index cut @p order-th (WRAP: the first last, once the level's last rows exist).
    [[nodiscard]] auto tile_row_at(std::size_t index,
                                   std::uint32_t order) const noexcept -> std::uint32_t
    {
        const std::uint32_t rows = m_levels[index].record.tiles_y;
        return m_address == VirtualTextureAddress::WRAP && rows > 1 ? (order + 1) % rows : order;
    }

    /// The last row of level @p index tile row @p tile_row reads.
    [[nodiscard]] auto last_needed(std::size_t index,
                                   std::uint32_t tile_row) const noexcept -> std::uint32_t
    {
        const std::uint32_t height = m_levels[index].record.height;
        const std::uint64_t end = std::uint64_t{tile_row} * m_tile_size + m_tile_size + VIRTUAL_TEXTURE_BORDER;
        if (m_address == VirtualTextureAddress::WRAP)
        {
            // The first tile row's upper border is the level's last rows; rows past the end wrap to the head.
            return tile_row == 0 || end > height ? height - 1 : static_cast<std::uint32_t>(end - 1);
        }
        return static_cast<std::uint32_t>(std::min<std::uint64_t>(height - 1, end - 1));
    }

    /// The first row of level @p index tile row @p tile_row reads from the window (WRAP: rows of the head aside).
    [[nodiscard]] auto first_needed(std::size_t index,
                                    std::uint32_t tile_row) const noexcept -> std::uint32_t
    {
        const std::uint32_t height = m_levels[index].record.height;
        if (m_address == VirtualTextureAddress::WRAP && tile_row == 0)
        {
            return height - std::min(height, VIRTUAL_TEXTURE_BORDER);
        }
        const std::uint64_t first = std::uint64_t{tile_row} * m_tile_size;
        return first >= VIRTUAL_TEXTURE_BORDER ? static_cast<std::uint32_t>(first - VIRTUAL_TEXTURE_BORDER) : 0;
    }

    /// Row @p row of level @p index, or nullptr when it is not kept.
    [[nodiscard]] auto row(std::size_t index,
                           std::uint32_t row) const noexcept -> const float*
    {
        const LevelState& level = m_levels[index];
        if (row < level.head.size())
        {
            return level.head[row].data();
        }
        if (row < level.window_first || row - level.window_first >= level.window.size())
        {
            return nullptr;
        }
        return level.window[row - level.window_first].data();
    }

    /// Updates the peaks of rows and cooked tiles held.
    void account() noexcept
    {
        std::uint64_t floats = 0;
        for (std::size_t index = 0; index < m_levels.size(); ++index)
        {
            const LevelState& level = m_levels[index];
            floats += (level.window.size() + level.head.size() + level.spare.size()) * row_floats(index);
        }
        m_statistics.peak_row_bytes = std::max(m_statistics.peak_row_bytes, floats * sizeof(float));
        m_statistics.peak_pending_bytes = std::max(m_statistics.peak_pending_bytes, m_pending_bytes);
    }

    /// Adds row produced of level @p index: cuts the tile rows that now have their rows, makes the level below's rows that
    /// now can be, and drops the rows nothing needs any more.
    [[nodiscard]] auto push_row(std::size_t index,
                                std::vector<float>&& values) -> std::expected<void, ImportError>
    {
        {
            LevelState& level = m_levels[index];
            if (level.produced < level.head_rows)
            {
                level.head.push_back(values);
            }
            if (level.window.empty())
            {
                level.window_first = level.produced;
            }
            level.window.push_back(std::move(values));
            ++level.produced;
        }
        account();

        // Tile rows whose rows all exist, in their order.
        while (m_levels[index].emitted < m_levels[index].record.tiles_y)
        {
            const std::uint32_t tile_row = tile_row_at(index, m_levels[index].emitted);
            if (m_levels[index].produced <= last_needed(index, tile_row))
            {
                break;
            }
            std::expected<void, ImportError> cut = cut_tile_row(index, tile_row);
            if (!cut)
            {
                return cut;
            }
            ++m_levels[index].emitted;
        }

        // The level below's rows whose two rows above exist.
        if (index + 1 < m_levels.size())
        {
            while (m_levels[index + 1].produced < m_levels[index + 1].record.height)
            {
                const std::uint32_t next = m_levels[index + 1].produced;
                const std::uint32_t bottom = std::min(2 * next + 1, m_levels[index].record.height - 1);
                if (bottom >= m_levels[index].produced)
                {
                    break;
                }
                std::vector<float> made = take_row(index + 1);
                std::expected<void, ImportError> reduced = reduce_row(index, next, made);
                if (!reduced)
                {
                    return reduced;
                }
                std::expected<void, ImportError> pushed = push_row(index + 1, std::move(made));
                if (!pushed)
                {
                    return pushed;
                }
            }
        }
        drop_rows(index);
        return {};
    }

    /// Drops the rows of level @p index its next tile row and the level below no longer need (all of them once both are done).
    void drop_rows(std::size_t index)
    {
        LevelState& level = m_levels[index];
        std::uint32_t keep = level.record.height;
        if (level.emitted < level.record.tiles_y)
        {
            keep = std::min(keep, first_needed(index, tile_row_at(index, level.emitted)));
        }
        if (index + 1 < m_levels.size() && m_levels[index + 1].produced < m_levels[index + 1].record.height)
        {
            keep = std::min(keep, std::min(2 * m_levels[index + 1].produced, level.record.height - 1));
        }
        while (!level.window.empty() && level.window_first < keep)
        {
            level.spare.push_back(std::move(level.window.front()));
            level.window.pop_front();
            ++level.window_first;
        }
        if (keep == level.record.height && level.produced == level.record.height)
        {
            // Done: its storage goes.
            level.window.clear();
            level.head = {};
            level.spare = {};
        }
    }

    /// Makes row @p next of the level below @p index into @p made: a 2 × 2 box of the rows and columns above (clamped at
    /// odd edges), normal maps renormalized.
    [[nodiscard]] auto reduce_row(std::size_t index,
                                  std::uint32_t next,
                                  std::vector<float>& made) const -> std::expected<void, ImportError>
    {
        const VirtualTextureLevel& above = m_levels[index].record;
        const VirtualTextureLevel& below = m_levels[index + 1].record;
        const float* top = row(index, std::min(2 * next, above.height - 1));
        const float* bottom = row(index, std::min(2 * next + 1, above.height - 1));
        if (top == nullptr || bottom == nullptr)
        {
            return import_failure(ImportErrorCode::INTERNAL, std::format("a row of level {} was dropped before level {} was made from it", index, index + 1));
        }
        for (std::size_t layer = 0; layer < m_layers.size(); ++layer)
        {
            const float* upper = top + layer * std::size_t{above.width} * 4;
            const float* lower = bottom + layer * std::size_t{above.width} * 4;
            float* target = made.data() + layer * std::size_t{below.width} * 4;
            const bool unorm = !m_layers[layer].layout.floating;
            for (std::uint32_t x = 0; x < below.width; ++x)
            {
                const std::size_t left = std::size_t{std::min(2 * x, above.width - 1)} * 4;
                const std::size_t right = std::size_t{std::min(2 * x + 1, above.width - 1)} * 4;
                float* texel = target + std::size_t{x} * 4;
                for (std::size_t channel = 0; channel < 4; ++channel)
                {
                    texel[channel] = ((upper[left + channel] + upper[right + channel]) + (lower[left + channel] + lower[right + channel])) * 0.25F;
                }
                if (m_layers[layer].normal_map)
                {
                    // Unsigned normalized normals are encoded as (n + 1) / 2; floats hold n.
                    std::array<float, 3> normal{};
                    for (std::size_t component = 0; component < 3; ++component)
                    {
                        normal[component] = unorm ? texel[component] * 2.0F - 1.0F : texel[component];
                    }
                    const float length = std::sqrt(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]);
                    normal = length > 1e-6F ? std::array{normal[0] / length, normal[1] / length, normal[2] / length} : std::array{0.0F, 0.0F, 1.0F};
                    for (std::size_t component = 0; component < 3; ++component)
                    {
                        texel[component] = unorm ? (normal[component] + 1.0F) * 0.5F : normal[component];
                    }
                }
            }
        }
        return {};
    }

    /// One layer of one tile: quantized to the source's format, encoded, compressed alone (stored when that does not shrink
    /// it) into @p stored.
    [[nodiscard]] auto cook_tile_layer(std::size_t layer,
                                       std::span<const float* const> rows,
                                       std::span<const std::uint32_t> columns,
                                       std::uint32_t level_width,
                                       std::vector<std::byte>& texels,
                                       std::vector<std::byte>& compressed,
                                       std::vector<std::byte>& stored) const -> std::expected<void, ImportError>
    {
        const LayerPlan& plan = m_layers[layer];
        const std::uint32_t texel_bytes = plan.layout.texel_bytes();
        const std::size_t layer_offset = layer * std::size_t{level_width} * 4;
        texels.resize(std::size_t{m_stored_size} * m_stored_size * texel_bytes);
        for (std::uint32_t y = 0; y < m_stored_size; ++y)
        {
            const float* source = rows[y] + layer_offset;
            std::byte* target = texels.data() + std::size_t{y} * m_stored_size * texel_bytes;
            for (std::uint32_t x = 0; x < m_stored_size; ++x)
            {
                encode_texel(plan.layout, source + std::size_t{columns[x]} * 4, target + std::size_t{x} * texel_bytes);
            }
        }

        // Encoded (BC blocks are encoded alone: the same texels give the same blocks in any tile).
        std::span<const std::byte> raw = texels;
        std::expected<TextureAsset, ImportError> encoded;
        if (plan.cooked != plan.working)
        {
            ImportedTexture tile{.width = m_stored_size,
                                 .height = m_stored_size,
                                 .format = plan.working,
                                 .color_space = plan.layout.srgb ? TextureColorSpace::SRGB : TextureColorSpace::LINEAR,
                                 .texels = texels};
            encoded = process_texture(tile, plan.cook, nullptr);
            if (!encoded)
            {
                return std::unexpected(std::move(encoded.error()));
            }
            if (encoded->format != plan.cooked || encoded->texels.size() != plan.tile_bytes)
            {
                return import_failure(ImportErrorCode::INTERNAL, std::format("a tile was encoded to {} bytes of {} for {} bytes of {}", encoded->texels.size(),
                                                                             to_string(encoded->format), plan.tile_bytes, to_string(plan.cooked)));
            }
            raw = encoded->texels;
        }

        // Compressed alone; stored as it is when that does not shrink it.
        if (m_compression != CompressionKind::NONE)
        {
            compressed.resize(compress_bound(m_compression, raw.size()));
            const std::size_t written = compress(m_compression, m_compression_level, raw, compressed);
            if (written > 0 && written < raw.size())
            {
                stored.assign(compressed.begin(), compressed.begin() + static_cast<std::ptrdiff_t>(written));
                return {};
            }
        }
        stored.assign(raw.begin(), raw.end());
        return {};
    }

    /// Cuts tile row @p tile_row of level @p index: its tiles cooked on the scheduler, then held in their group (written
    /// once the group's every row is cut).
    [[nodiscard]] auto cut_tile_row(std::size_t index,
                                    std::uint32_t tile_row) -> std::expected<void, ImportError>
    {
        const VirtualTextureLevel record = m_levels[index].record;

        // The stored rows, resolved once for every tile of the row.
        std::vector<const float*> rows(m_stored_size);
        for (std::uint32_t y = 0; y < m_stored_size; ++y)
        {
            const std::int64_t texel = std::int64_t{tile_row} * m_tile_size - std::int64_t{VIRTUAL_TEXTURE_BORDER} + y;
            const std::uint32_t mapped = address_texel(texel, record.height, m_address);
            rows[y] = row(index, mapped);
            if (rows[y] == nullptr)
            {
                return import_failure(ImportErrorCode::INTERNAL, std::format("row {} of level {} was dropped before its tile row {} was cut", mapped, index, tile_row));
            }
        }

        // Each tile on its own: the same bytes on any number of threads.
        std::vector<CookedTile> tiles(record.tiles_x);
        std::mutex mutex;
        std::optional<ImportError> failure;
        for_each_range(m_scheduler, record.tiles_x, 1, [&](std::uint32_t begin, std::uint32_t end) {
            try
            {
                std::vector<std::uint32_t> columns(m_stored_size);
                std::vector<std::byte> texels;
                std::vector<std::byte> compressed;
                for (std::uint32_t tile = begin; tile < end; ++tile)
                {
                    for (std::uint32_t x = 0; x < m_stored_size; ++x)
                    {
                        const std::int64_t texel = std::int64_t{tile} * m_tile_size - std::int64_t{VIRTUAL_TEXTURE_BORDER} + x;
                        columns[x] = address_texel(texel, record.width, m_address);
                    }
                    tiles[tile].x = tile;
                    tiles[tile].y = tile_row;
                    for (std::size_t layer = 0; layer < m_layers.size(); ++layer)
                    {
                        std::expected<void, ImportError> cooked = cook_tile_layer(layer, rows, columns, record.width, texels, compressed, tiles[tile].layers[layer]);
                        if (!cooked)
                        {
                            const std::scoped_lock lock{mutex};
                            if (!failure)
                            {
                                failure = std::move(cooked.error());
                            }
                            return;
                        }
                    }
                }
            }
            catch (const std::bad_alloc&)
            {
                const std::scoped_lock lock{mutex};
                if (!failure)
                {
                    failure = ImportError{.code = ImportErrorCode::LIMIT_EXCEEDED, .message = "no memory to cook a tile row"};
                }
            }
        });
        if (failure)
        {
            return std::unexpected(std::move(*failure));
        }

        // Held in its group until every row of the group is cut.
        const std::uint32_t group_index = tile_row / VIRTUAL_TEXTURE_ORDER_GROUP;
        Group& group = m_levels[index].groups[group_index];
        for (CookedTile& tile : tiles)
        {
            for (std::size_t layer = 0; layer < m_layers.size(); ++layer)
            {
                group.bytes += tile.layers[layer].size();
                m_pending_bytes += tile.layers[layer].size();
            }
            group.tiles.push_back(std::move(tile));
        }
        ++group.rows;
        m_statistics.tiles += record.tiles_x;
        account();
        if (group.rows == std::min(VIRTUAL_TEXTURE_ORDER_GROUP, record.tiles_y - group_index * VIRTUAL_TEXTURE_ORDER_GROUP))
        {
            return write_group(index, group_index);
        }
        return {};
    }

    /// Writes group @p group_index of level @p index: its tiles along the Hilbert curve of their group of tile columns, each
    /// tile's layers one after the other, the directory filled.
    [[nodiscard]] auto write_group(std::size_t index,
                                   std::uint32_t group_index) -> std::expected<void, ImportError>
    {
        LevelState& level = m_levels[index];
        auto found = level.groups.find(group_index);
        Group group = std::move(found->second);
        level.groups.erase(found);
        const auto key = [](const CookedTile& tile) noexcept -> std::uint64_t {
            const std::uint64_t column_group = tile.x / VIRTUAL_TEXTURE_ORDER_GROUP;
            return (column_group << (2 * GROUP_ORDER))
                   + hilbert_index(GROUP_ORDER, tile.x % VIRTUAL_TEXTURE_ORDER_GROUP, tile.y % VIRTUAL_TEXTURE_ORDER_GROUP);
        };
        std::ranges::sort(group.tiles, std::less{}, key);
        for (const CookedTile& tile : group.tiles)
        {
            const std::size_t entry = std::size_t{level.record.first_tile} + std::size_t{tile.y} * level.record.tiles_x + tile.x;
            for (std::size_t layer = 0; layer < m_layers.size(); ++layer)
            {
                const std::vector<std::byte>& bytes = tile.layers[layer];
                m_directory[entry * m_layers.size() + layer] = VirtualTextureTile{.offset = m_data_bytes,
                                                                                  .stored = static_cast<std::uint32_t>(bytes.size()),
                                                                                  .checksum = static_cast<std::uint32_t>(xxh3_64(bytes))};
                if (m_compression != CompressionKind::NONE && bytes.size() == m_layers[layer].tile_bytes)
                {
                    ++m_statistics.stored_tiles;
                }
                std::expected<void, ImportError> written = m_output.write(bytes);
                if (!written)
                {
                    return written;
                }
                m_data_bytes += bytes.size();
            }
        }
        m_pending_bytes -= group.bytes;
        return {};
    }

    std::vector<LayerPlan> m_layers;
    std::uint32_t m_tile_size = 0;
    std::uint32_t m_stored_size = 0;
    VirtualTextureAddress m_address = VirtualTextureAddress::CLAMP;
    CompressionKind m_compression = CompressionKind::NONE;
    int m_compression_level = 0;
    VirtualTileWriter& m_output;
    JobScheduler* m_scheduler = nullptr;
    VirtualTextureCookStatistics& m_statistics;
    std::vector<LevelState> m_levels{};
    std::vector<VirtualTextureTile> m_directory{};
    std::uint64_t m_data_bytes = 0;
    std::uint64_t m_pending_bytes = 0;
};

} // namespace

auto
tiled_image_format(TextureFormat format) noexcept -> bool
{
    return texel_layout(format).has_value();
}

auto
ImportedTextureSource::make(const ImportedTexture& texture) -> std::expected<ImportedTextureSource, ImportError>
{
    if (texture.width == 0 || texture.height == 0 || texture.texels.size() != texture.total_bytes())
    {
        return import_failure(ImportErrorCode::INVALID_CONTENT, "the texture's shape and texels disagree");
    }
    ImportedTextureSource source{};
    source.m_width = texture.width;
    source.m_height = texture.height;
    const auto first_image = static_cast<std::size_t>(texture_level_bytes(texture.format, texture.width, texture.height));
    if (texture_format_block(texture.format).width > 1)
    {
        // Blocks decoded: only the first image of the decoded texture is kept.
        ImportedTexture first = texture;
        first.depth = 1;
        first.layers = 1;
        first.faces = 1;
        first.mip_levels = 1;
        first.texels.resize(first_image);
        std::expected<ImportedTexture, ImportError> decoded = decode_texture_blocks(first);
        if (!decoded)
        {
            return std::unexpected(std::move(decoded.error()));
        }
        source.m_format = decoded->format;
        source.m_texels = std::move(decoded->texels);
    }
    else
    {
        source.m_format = texture.format;
        source.m_texels.assign(texture.texels.begin(), texture.texels.begin() + static_cast<std::ptrdiff_t>(first_image));
    }
    if (!tiled_image_format(source.m_format))
    {
        return import_failure(ImportErrorCode::UNSUPPORTED, std::format("{} texels are not read for virtual textures", to_string(source.m_format)));
    }
    return source;
}

auto
ImportedTextureSource::read_rows(std::uint32_t first_row,
                                 std::uint32_t rows,
                                 std::span<std::byte> texels) -> std::expected<void, ImportError>
{
    const std::size_t row_bytes = static_cast<std::size_t>(texture_level_bytes(m_format, m_width, 1));
    if (std::uint64_t{first_row} + rows > m_height || texels.size() != row_bytes * rows)
    {
        return import_failure(ImportErrorCode::INTERNAL, std::format("rows [{}, {}) of {} were read into {} bytes", first_row, std::uint64_t{first_row} + rows, m_height,
                                                                     texels.size()));
    }
    std::memcpy(texels.data(), m_texels.data() + row_bytes * first_row, texels.size());
    return {};
}

auto
MemoryTileWriter::write(std::span<const std::byte> bytes) -> std::expected<void, ImportError>
{
    try
    {
        if (!m_discard)
        {
            m_bytes.insert(m_bytes.end(), bytes.begin(), bytes.end());
        }
        m_written += bytes.size();
        return {};
    }
    catch (const std::bad_alloc&)
    {
        return import_failure(ImportErrorCode::LIMIT_EXCEEDED, "no memory for the tile data");
    }
}

auto
cook_virtual_texture(std::span<const VirtualTextureLayerSource> layers,
                     const VirtualTextureCookSettings& settings,
                     AssetKey data,
                     VirtualTileWriter& output,
                     JobScheduler* scheduler,
                     VirtualTextureCookStatistics* statistics) -> std::expected<std::vector<std::byte>, ImportError>
{
    // The layers, sizes and settings checked before anything is read.
    if (layers.empty() || layers.size() > MAXIMUM_VIRTUAL_TEXTURE_LAYERS)
    {
        return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("a virtual texture has 1 to {} layers, not {}", MAXIMUM_VIRTUAL_TEXTURE_LAYERS, layers.size()));
    }
    for (const VirtualTextureLayerSource& layer : layers)
    {
        if (layer.source == nullptr)
        {
            return import_failure(ImportErrorCode::INVALID_CONTENT, "a virtual texture's layer has no source");
        }
    }
    const std::uint32_t width = layers.front().source->width();
    const std::uint32_t height = layers.front().source->height();
    if (width == 0 || height == 0)
    {
        return import_failure(ImportErrorCode::INVALID_CONTENT, "a virtual texture's source has no texels");
    }
    if (width > MAXIMUM_VIRTUAL_TEXTURE_SIZE || height > MAXIMUM_VIRTUAL_TEXTURE_SIZE)
    {
        return import_failure(ImportErrorCode::LIMIT_EXCEEDED,
                              std::format("a virtual texture of {} × {} texels is larger than {} across or down", width, height, MAXIMUM_VIRTUAL_TEXTURE_SIZE));
    }
    if (settings.tile_size < MINIMUM_VIRTUAL_TEXTURE_TILE_SIZE || settings.tile_size > MAXIMUM_VIRTUAL_TEXTURE_TILE_SIZE || !std::has_single_bit(settings.tile_size))
    {
        return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("a virtual texture's tiles are a power of two from {} to {} texels, not {}",
                                                                            MINIMUM_VIRTUAL_TEXTURE_TILE_SIZE, MAXIMUM_VIRTUAL_TEXTURE_TILE_SIZE, settings.tile_size));
    }
    if (settings.compression != CompressionKind::NONE && settings.compression != CompressionKind::ZSTD && settings.compression != CompressionKind::LZ4)
    {
        return import_failure(ImportErrorCode::INVALID_CONTENT, "a virtual texture's tiles are compressed with zstd or LZ4, or stored");
    }
    std::optional<std::vector<VirtualTextureLevel>> levels = virtual_texture_levels(width, height, settings.tile_size);
    if (!levels)
    {
        return import_failure(ImportErrorCode::INTERNAL, "the virtual texture's levels could not be laid out");
    }

    try
    {
        const std::uint32_t stored = settings.tile_size + 2 * VIRTUAL_TEXTURE_BORDER;
        std::vector<LayerPlan> plans;
        for (std::size_t index = 0; index < layers.size(); ++index)
        {
            const VirtualTextureLayerSource& layer = layers[index];
            if (layer.source->width() != width || layer.source->height() != height)
            {
                return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("layer {} is {} × {} texels, layer 0 {} × {}", index, layer.source->width(),
                                                                                    layer.source->height(), width, height));
            }
            const TextureFormat working = layer.source->format();
            const std::optional<TexelLayout> layout = texel_layout(working);
            if (!layout)
            {
                return import_failure(ImportErrorCode::UNSUPPORTED, std::format("layer {}: {} texels are not read for virtual textures", index, to_string(working)));
            }
            LayerPlan plan{.source = layer.source,
                           .layout = *layout,
                           .working = working,
                           .cooked = cooked_texture_format(working, layer.cook),
                           .cook = layer.cook,
                           .normal_map = layer.cook.content == TextureContent::NORMAL_MAP && layout->channels >= 3};
            plan.cook.generate_mipmaps = false;
            const TextureFormatBlock block = texture_format_block(plan.cooked);
            if (block.bytes == 0 || VIRTUAL_TEXTURE_BORDER % block.width != 0 || VIRTUAL_TEXTURE_BORDER % block.height != 0)
            {
                return import_failure(ImportErrorCode::UNSUPPORTED, std::format("layer {}: {} tiles are not made", index, to_string(plan.cooked)));
            }
            plan.tile_bytes = static_cast<std::uint32_t>(texture_level_bytes(plan.cooked, stored, stored));
            plans.push_back(plan);
        }

        VirtualTextureCookStatistics local{};
        if (statistics != nullptr)
        {
            *statistics = {};
        }
        VirtualTextureCooker cooker{std::move(plans), std::move(*levels), settings, output, scheduler, statistics != nullptr ? *statistics : local};
        return cooker.run(data);
    }
    catch (const std::bad_alloc&)
    {
        return import_failure(ImportErrorCode::LIMIT_EXCEEDED, "no memory to cook the virtual texture");
    }
}

} // namespace gfx::assets
