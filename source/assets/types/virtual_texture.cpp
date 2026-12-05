// Virtual textures as cooked: the head's layout (docs/asset-formats.md "Virtual textures"), its writer and checked view, tile
// reads, the validator and the KTX2 export's level rebuilding.
module gfx.assets.types;

import std;
import gfx.core.enums;
import gfx.core.binary;
import gfx.assets.enums;
import gfx.assets.errors;
import gfx.assets.handles;
import gfx.assets.core;
import gfx.assets.storage;

namespace gfx::assets
{

namespace
{

// Header fields (offsets in bytes).
constexpr std::size_t MAGIC = 0;
constexpr std::size_t VERSION = 4;
constexpr std::size_t ADDRESS = 6;
constexpr std::size_t COMPRESSION = 7;
constexpr std::size_t WIDTH = 8;
constexpr std::size_t HEIGHT = 12;
constexpr std::size_t TILE_SIZE = 16;
constexpr std::size_t BORDER = 18;
constexpr std::size_t LAYER_COUNT = 20;
constexpr std::size_t LEVEL_COUNT = 21;
constexpr std::size_t HEADER_RESERVED_0 = 22;
constexpr std::size_t TILE_COUNT = 24;
constexpr std::size_t HEADER_RESERVED_1 = 28;
constexpr std::size_t DATA_GUID_HIGH = 32;
constexpr std::size_t DATA_GUID_LOW = 40;
constexpr std::size_t DATA_VARIANT = 48;
constexpr std::size_t HEADER_RESERVED_2 = 52;
constexpr std::size_t DATA_BYTES = 56;

// Layer record fields.
constexpr std::size_t LAYER_FORMAT = 0;
constexpr std::size_t LAYER_TILE_BYTES = 4;
constexpr std::size_t LAYER_RESERVED = 8;

// Level record fields.
constexpr std::size_t LEVEL_WIDTH = 0;
constexpr std::size_t LEVEL_HEIGHT = 4;
constexpr std::size_t LEVEL_TILES_X = 8;
constexpr std::size_t LEVEL_TILES_Y = 10;
constexpr std::size_t LEVEL_FIRST_TILE = 12;

// Directory entry fields.
constexpr std::size_t TILE_OFFSET = 0;
constexpr std::size_t TILE_STORED = 8;
constexpr std::size_t TILE_CHECKSUM = 12;

template<class Value>
[[nodiscard]] auto
load(std::span<const std::byte> bytes,
     std::size_t offset) noexcept -> Value
{
    return load_little_endian<Value>(bytes, offset);
}

[[nodiscard]] auto
corrupt(std::string_view message) noexcept -> std::unexpected<AssetError>
{
    return std::unexpected(AssetError{.code = AssetErrorCode::CORRUPT, .message = message});
}

/// Whether @p value names a TextureFormat a tile may have (blocks of 1 × 1 or 4 × 4 texels: the border is whole blocks).
[[nodiscard]] auto
tile_format(std::uint32_t value) noexcept -> std::optional<TextureFormat>
{
    for (const auto& name : EnumerationTraits<TextureFormat>::NAMES)
    {
        if (static_cast<std::uint32_t>(name.value) == value && name.value != TextureFormat::UNDEFINED)
        {
            const TextureFormatBlock block = texture_format_block(name.value);
            if (block.bytes != 0 && VIRTUAL_TEXTURE_BORDER % block.width == 0 && VIRTUAL_TEXTURE_BORDER % block.height == 0)
            {
                return name.value;
            }
        }
    }
    return std::nullopt;
}

/// Bytes of a head of @p layers layers, @p levels levels and @p tiles tiles.
[[nodiscard]] constexpr auto
head_bytes(std::uint64_t layers,
           std::uint64_t levels,
           std::uint64_t tiles) noexcept -> std::uint64_t
{
    return VIRTUAL_TEXTURE_HEADER_BYTES + layers * VIRTUAL_TEXTURE_LAYER_BYTES + levels * VIRTUAL_TEXTURE_LEVEL_BYTES
           + tiles * layers * VIRTUAL_TEXTURE_TILE_ENTRY_BYTES;
}

[[nodiscard]] auto
valid_tile_size(std::uint32_t size) noexcept -> bool
{
    return size >= MINIMUM_VIRTUAL_TEXTURE_TILE_SIZE && size <= MAXIMUM_VIRTUAL_TEXTURE_TILE_SIZE && std::has_single_bit(size);
}

/// A tile's decoded layer as block rows: what seams and exports compare and copy.
struct TileBlocks
{
    std::uint32_t blocks_across = 0;   // stored tile, in blocks
    std::uint32_t border_blocks = 0;   // border, in blocks (across and down)
    std::uint32_t core_blocks = 0;     // core, in blocks
    std::uint32_t block_bytes = 0;
    std::uint32_t border_rows = 0;     // border, in block rows
    std::uint32_t core_rows = 0;       // core, in block rows
    std::uint32_t rows = 0;            // stored tile, in block rows

    [[nodiscard]] auto row_bytes() const noexcept -> std::size_t
    {
        return std::size_t{blocks_across} * block_bytes;
    }
};

[[nodiscard]] auto
tile_blocks(const VirtualTextureView& view,
            TextureFormat format) noexcept -> TileBlocks
{
    const TextureFormatBlock block = texture_format_block(format);
    return TileBlocks{.blocks_across = view.stored_tile_size() / block.width,
                      .border_blocks = VIRTUAL_TEXTURE_BORDER / block.width,
                      .core_blocks = view.tile_size() / block.width,
                      .block_bytes = block.bytes,
                      .border_rows = VIRTUAL_TEXTURE_BORDER / block.height,
                      .core_rows = view.tile_size() / block.height,
                      .rows = view.stored_tile_size() / block.height};
}

/// Reads and decodes every layer of tile @p index into @p layers (one buffer per layer, sized here).
[[nodiscard]] auto
read_tile_layers(const VirtualTextureView& view,
                 VirtualTileReader& data,
                 std::uint32_t index,
                 std::vector<std::byte>& stored,
                 std::vector<std::vector<std::byte>>& layers) -> AssetErrorCode
{
    const auto [first, end] = view.tile_range(index);
    stored.resize(static_cast<std::size_t>(end - first));
    if (!data.read(first, stored))
    {
        return AssetErrorCode::READ_FAILED;
    }
    layers.resize(view.layer_count());
    for (std::uint32_t layer = 0; layer < view.layer_count(); ++layer)
    {
        const VirtualTextureTile tile = view.tile(index, layer);
        layers[layer].resize(view.layer(layer).tile_bytes);
        const auto offset = static_cast<std::size_t>(tile.offset - first);
        const AssetErrorCode code = read_virtual_tile(view, index, layer, std::span<const std::byte>{stored}.subspan(offset, tile.stored), layers[layer]);
        if (code != AssetErrorCode::NONE)
        {
            return code;
        }
    }
    return AssetErrorCode::NONE;
}

} // namespace

auto
virtual_texture_levels(std::uint32_t width,
                       std::uint32_t height,
                       std::uint32_t tile_size) -> std::optional<std::vector<VirtualTextureLevel>>
{
    if (width == 0 || height == 0 || width > MAXIMUM_VIRTUAL_TEXTURE_SIZE || height > MAXIMUM_VIRTUAL_TEXTURE_SIZE || !valid_tile_size(tile_size))
    {
        return std::nullopt;
    }
    std::vector<VirtualTextureLevel> levels;
    std::uint32_t first_tile = 0;
    for (std::uint32_t level = 0;; ++level)
    {
        // Halved as mip levels are (at least one texel), down to the first level of a single tile.
        const std::uint32_t level_width = std::max(1U, width >> level);
        const std::uint32_t level_height = std::max(1U, height >> level);
        const VirtualTextureLevel record{.width = level_width,
                                         .height = level_height,
                                         .tiles_x = (level_width + tile_size - 1) / tile_size,
                                         .tiles_y = (level_height + tile_size - 1) / tile_size,
                                         .first_tile = first_tile};
        levels.push_back(record);
        first_tile += record.tiles_x * record.tiles_y;
        if (record.tiles_x == 1 && record.tiles_y == 1)
        {
            return levels;
        }
    }
}

auto
write_virtual_texture_head(const VirtualTextureHeadDescription& description) -> std::expected<std::vector<std::byte>, AssetError>
{
    // The description checked, then written; the result read back as a last check.
    const auto refused = [](std::string_view message) { return std::unexpected(AssetError{.code = AssetErrorCode::DECODE_FAILED, .message = message}); };
    const std::optional<std::vector<VirtualTextureLevel>> levels = virtual_texture_levels(description.width, description.height, description.tile_size);
    if (!levels)
    {
        return refused("a virtual texture's size or tile size is out of range");
    }
    if (description.layers.empty() || description.layers.size() > MAXIMUM_VIRTUAL_TEXTURE_LAYERS)
    {
        return refused("a virtual texture has 1 to MAXIMUM_VIRTUAL_TEXTURE_LAYERS layers");
    }
    const std::uint32_t tile_count = levels->back().first_tile + 1;
    if (description.tiles.size() != std::size_t{tile_count} * description.layers.size())
    {
        return refused("a virtual texture's directory needs one entry per tile and layer");
    }
    if (description.data.guid == AssetGuid{})
    {
        return refused("a virtual texture's tile data needs a GUID");
    }
    const std::uint32_t stored_size = description.tile_size + 2 * VIRTUAL_TEXTURE_BORDER;
    std::vector<std::byte> head(static_cast<std::size_t>(head_bytes(description.layers.size(), levels->size(), tile_count)));
    std::ranges::copy(std::as_bytes(std::span{VIRTUAL_TEXTURE_MAGIC}), head.begin());
    store_little_endian(std::span{head}, VERSION, VIRTUAL_TEXTURE_FORMAT_VERSION);
    store_little_endian(std::span{head}, ADDRESS, std::to_underlying(description.address));
    store_little_endian(std::span{head}, COMPRESSION, std::to_underlying(description.compression));
    store_little_endian(std::span{head}, WIDTH, description.width);
    store_little_endian(std::span{head}, HEIGHT, description.height);
    store_little_endian(std::span{head}, TILE_SIZE, static_cast<std::uint16_t>(description.tile_size));
    store_little_endian(std::span{head}, BORDER, static_cast<std::uint16_t>(VIRTUAL_TEXTURE_BORDER));
    store_little_endian(std::span{head}, LAYER_COUNT, static_cast<std::uint8_t>(description.layers.size()));
    store_little_endian(std::span{head}, LEVEL_COUNT, static_cast<std::uint8_t>(levels->size()));
    store_little_endian(std::span{head}, TILE_COUNT, tile_count);
    store_little_endian(std::span{head}, DATA_GUID_HIGH, description.data.guid.high());
    store_little_endian(std::span{head}, DATA_GUID_LOW, description.data.guid.low());
    store_little_endian(std::span{head}, DATA_VARIANT, description.data.variant);
    store_little_endian(std::span{head}, DATA_BYTES, description.data_bytes);
    std::size_t at = VIRTUAL_TEXTURE_HEADER_BYTES;
    for (const TextureFormat format : description.layers)
    {
        if (!tile_format(static_cast<std::uint32_t>(format)))
        {
            return refused("a virtual texture layer's format must be a format of 1 x 1 or 4 x 4 blocks");
        }
        store_little_endian(std::span{head}, at + LAYER_FORMAT, static_cast<std::uint32_t>(format));
        store_little_endian(std::span{head}, at + LAYER_TILE_BYTES, static_cast<std::uint32_t>(texture_level_bytes(format, stored_size, stored_size)));
        at += VIRTUAL_TEXTURE_LAYER_BYTES;
    }
    for (const VirtualTextureLevel& level : *levels)
    {
        store_little_endian(std::span{head}, at + LEVEL_WIDTH, level.width);
        store_little_endian(std::span{head}, at + LEVEL_HEIGHT, level.height);
        store_little_endian(std::span{head}, at + LEVEL_TILES_X, static_cast<std::uint16_t>(level.tiles_x));
        store_little_endian(std::span{head}, at + LEVEL_TILES_Y, static_cast<std::uint16_t>(level.tiles_y));
        store_little_endian(std::span{head}, at + LEVEL_FIRST_TILE, level.first_tile);
        at += VIRTUAL_TEXTURE_LEVEL_BYTES;
    }
    for (const VirtualTextureTile& tile : description.tiles)
    {
        store_little_endian(std::span{head}, at + TILE_OFFSET, tile.offset);
        store_little_endian(std::span{head}, at + TILE_STORED, tile.stored);
        store_little_endian(std::span{head}, at + TILE_CHECKSUM, tile.checksum);
        at += VIRTUAL_TEXTURE_TILE_ENTRY_BYTES;
    }
    const std::expected<VirtualTextureView, AssetError> check = VirtualTextureView::parse(head);
    if (!check)
    {
        return refused(check.error().message);
    }
    return head;
}

auto
VirtualTextureView::parse(std::span<const std::byte> head) noexcept -> std::expected<VirtualTextureView, AssetError>
{
    // The header.
    if (head.size() < VIRTUAL_TEXTURE_HEADER_BYTES)
    {
        return corrupt("a virtual texture's head is shorter than its header");
    }
    if (!std::ranges::equal(head.first(4), std::as_bytes(std::span{VIRTUAL_TEXTURE_MAGIC})))
    {
        return corrupt("not a virtual texture (magic)");
    }
    const auto version = load<std::uint16_t>(head, VERSION);
    if (version == 0)
    {
        return corrupt("a virtual texture's version is 0");
    }
    if (version > VIRTUAL_TEXTURE_FORMAT_VERSION)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::DECODE_FAILED, .message = "a virtual texture of a newer format version"});
    }
    VirtualTextureView view;
    const auto address = load<std::uint8_t>(head, ADDRESS);
    const auto compression = load<std::uint8_t>(head, COMPRESSION);
    if (address > std::to_underlying(VirtualTextureAddress::WRAP) || compression > std::to_underlying(CompressionKind::LZ4))
    {
        return corrupt("a virtual texture's address or compression is unknown");
    }
    view.m_address = static_cast<VirtualTextureAddress>(address);
    view.m_compression = static_cast<CompressionKind>(compression);
    view.m_width = load<std::uint32_t>(head, WIDTH);
    view.m_height = load<std::uint32_t>(head, HEIGHT);
    if (view.m_width > MAXIMUM_VIRTUAL_TEXTURE_SIZE || view.m_height > MAXIMUM_VIRTUAL_TEXTURE_SIZE)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::LIMIT_EXCEEDED, .message = "a virtual texture larger than MAXIMUM_VIRTUAL_TEXTURE_SIZE"});
    }
    view.m_tile_size = load<std::uint16_t>(head, TILE_SIZE);
    view.m_layer_count = load<std::uint8_t>(head, LAYER_COUNT);
    view.m_level_count = load<std::uint8_t>(head, LEVEL_COUNT);
    view.m_tile_count = load<std::uint32_t>(head, TILE_COUNT);
    if (load<std::uint16_t>(head, BORDER) != VIRTUAL_TEXTURE_BORDER || load<std::uint16_t>(head, HEADER_RESERVED_0) != 0 || load<std::uint32_t>(head, HEADER_RESERVED_1) != 0
        || load<std::uint32_t>(head, HEADER_RESERVED_2) != 0)
    {
        return corrupt("a virtual texture's border or reserved fields are wrong");
    }
    if (view.m_layer_count == 0 || view.m_layer_count > MAXIMUM_VIRTUAL_TEXTURE_LAYERS)
    {
        return corrupt("a virtual texture's layer count is out of range");
    }
    const std::optional<std::vector<VirtualTextureLevel>> levels = virtual_texture_levels(view.m_width, view.m_height, view.m_tile_size);
    if (!levels || levels->size() != view.m_level_count || levels->back().first_tile + 1 != view.m_tile_count)
    {
        return corrupt("a virtual texture's size, tile size, levels and tiles disagree");
    }
    view.m_data = AssetKey{.guid = AssetGuid{load<std::uint64_t>(head, DATA_GUID_HIGH), load<std::uint64_t>(head, DATA_GUID_LOW)},
                           .variant = load<std::uint32_t>(head, DATA_VARIANT)};
    view.m_data_bytes = load<std::uint64_t>(head, DATA_BYTES);
    if (view.m_data.guid == AssetGuid{})
    {
        return corrupt("a virtual texture names no tile data");
    }
    if (head.size() != head_bytes(view.m_layer_count, view.m_level_count, view.m_tile_count))
    {
        return corrupt("a virtual texture's head is not the size its counts make");
    }
    view.m_head = head;

    // Layers, levels (exactly the ones the size makes), directory (every entry within the data, a tile's layers in a row).
    const std::uint32_t stored_size = view.stored_tile_size();
    for (std::uint32_t layer = 0; layer < view.m_layer_count; ++layer)
    {
        const std::size_t at = VIRTUAL_TEXTURE_HEADER_BYTES + std::size_t{layer} * VIRTUAL_TEXTURE_LAYER_BYTES;
        const std::optional<TextureFormat> format = tile_format(load<std::uint32_t>(head, at + LAYER_FORMAT));
        if (!format || load<std::uint32_t>(head, at + LAYER_TILE_BYTES) != texture_level_bytes(*format, stored_size, stored_size)
            || load<std::uint64_t>(head, at + LAYER_RESERVED) != 0)
        {
            return corrupt("a virtual texture's layer record is wrong (format, tile bytes)");
        }
    }
    for (std::uint32_t index = 0; index < view.m_level_count; ++index)
    {
        const VirtualTextureLevel expected = (*levels)[index];
        const VirtualTextureLevel level = view.level(index);
        if (level.width != expected.width || level.height != expected.height || level.tiles_x != expected.tiles_x || level.tiles_y != expected.tiles_y
            || level.first_tile != expected.first_tile)
        {
            return corrupt("a virtual texture's level record disagrees with its size");
        }
    }
    for (std::uint32_t index = 0; index < view.m_tile_count; ++index)
    {
        std::uint64_t next = 0;
        for (std::uint32_t layer = 0; layer < view.m_layer_count; ++layer)
        {
            const VirtualTextureTile tile = view.tile(index, layer);
            const std::uint32_t tile_bytes = view.layer(layer).tile_bytes;
            if (tile.stored == 0 || tile.stored > tile_bytes || (view.m_compression == CompressionKind::NONE && tile.stored != tile_bytes)
                || tile.offset > view.m_data_bytes || tile.stored > view.m_data_bytes - tile.offset || (layer > 0 && tile.offset != next))
            {
                return corrupt("a virtual texture's directory entry is outside its data or out of order");
            }
            next = tile.offset + tile.stored;
        }
    }
    return view;
}

auto
VirtualTextureView::layer(std::uint32_t index) const noexcept -> VirtualTextureLayer
{
    const std::size_t at = VIRTUAL_TEXTURE_HEADER_BYTES + std::size_t{index} * VIRTUAL_TEXTURE_LAYER_BYTES;
    return VirtualTextureLayer{.format = static_cast<TextureFormat>(load<std::uint32_t>(m_head, at + LAYER_FORMAT)),
                               .tile_bytes = load<std::uint32_t>(m_head, at + LAYER_TILE_BYTES)};
}

auto
VirtualTextureView::level(std::uint32_t index) const noexcept -> VirtualTextureLevel
{
    const std::size_t at = VIRTUAL_TEXTURE_HEADER_BYTES + std::size_t{m_layer_count} * VIRTUAL_TEXTURE_LAYER_BYTES + std::size_t{index} * VIRTUAL_TEXTURE_LEVEL_BYTES;
    return VirtualTextureLevel{.width = load<std::uint32_t>(m_head, at + LEVEL_WIDTH),
                               .height = load<std::uint32_t>(m_head, at + LEVEL_HEIGHT),
                               .tiles_x = load<std::uint16_t>(m_head, at + LEVEL_TILES_X),
                               .tiles_y = load<std::uint16_t>(m_head, at + LEVEL_TILES_Y),
                               .first_tile = load<std::uint32_t>(m_head, at + LEVEL_FIRST_TILE)};
}

auto
VirtualTextureView::tile_index(std::uint32_t level,
                               std::uint32_t x,
                               std::uint32_t y) const noexcept -> std::uint32_t
{
    const VirtualTextureLevel record = this->level(level);
    return record.first_tile + y * record.tiles_x + x;
}

auto
VirtualTextureView::tile(std::uint32_t index,
                         std::uint32_t layer) const noexcept -> VirtualTextureTile
{
    const std::size_t at = VIRTUAL_TEXTURE_HEADER_BYTES + std::size_t{m_layer_count} * VIRTUAL_TEXTURE_LAYER_BYTES + std::size_t{m_level_count} * VIRTUAL_TEXTURE_LEVEL_BYTES
                           + (std::size_t{index} * m_layer_count + layer) * VIRTUAL_TEXTURE_TILE_ENTRY_BYTES;
    return VirtualTextureTile{.offset = load<std::uint64_t>(m_head, at + TILE_OFFSET),
                              .stored = load<std::uint32_t>(m_head, at + TILE_STORED),
                              .checksum = load<std::uint32_t>(m_head, at + TILE_CHECKSUM)};
}

auto
VirtualTextureView::tile_range(std::uint32_t index) const noexcept -> std::pair<std::uint64_t, std::uint64_t>
{
    const VirtualTextureTile first = tile(index, 0);
    const VirtualTextureTile last = tile(index, m_layer_count - 1);
    return {first.offset, last.offset + last.stored};
}

auto
read_virtual_tile(const VirtualTextureView& view,
                  std::uint32_t index,
                  std::uint32_t layer,
                  std::span<const std::byte> stored,
                  std::span<std::byte> texels) noexcept -> AssetErrorCode
{
    const VirtualTextureTile tile = view.tile(index, layer);
    const std::uint32_t tile_bytes = view.layer(layer).tile_bytes;
    if (stored.size() != tile.stored || texels.size() != tile_bytes || static_cast<std::uint32_t>(xxh3_64(stored)) != tile.checksum)
    {
        return AssetErrorCode::CORRUPT;
    }
    if (tile.stored == tile_bytes)
    {
        std::ranges::copy(stored, texels.begin());
        return AssetErrorCode::NONE;
    }
    return decompress(view.compression(), stored, texels) ? AssetErrorCode::NONE : AssetErrorCode::CORRUPT;
}

auto
MemoryTileReader::read(std::uint64_t offset,
                       std::span<std::byte> bytes) noexcept -> bool
{
    if (offset > m_data.size() || bytes.size() > m_data.size() - offset)
    {
        return false;
    }
    std::ranges::copy(m_data.subspan(static_cast<std::size_t>(offset), bytes.size()), bytes.begin());
    return true;
}

auto
validate_virtual_texture(const VirtualTextureView& view,
                         VirtualTileReader& data,
                         std::uint32_t limit) -> std::vector<std::string>
{
    std::vector<std::string> problems;
    const auto report = [&](std::string problem) {
        if (problems.size() < limit)
        {
            problems.push_back(std::move(problem));
        }
    };
    if (view.level(view.level_count() - 1).tiles_x != 1 || view.level(view.level_count() - 1).tiles_y != 1)
    {
        report("the tail level has more than one tile");
    }

    // Each tile decoded with its right and lower neighbors (across the edges when wrapping and the level is whole tiles):
    // the border the tile holds on that side equals the neighbor's core next to it, and the other way, block by block.
    std::vector<std::byte> stored;
    std::vector<std::vector<std::byte>> tile;
    std::vector<std::vector<std::byte>> neighbor;
    const bool wrap = view.address() == VirtualTextureAddress::WRAP;
    for (std::uint32_t level_index = 0; level_index < view.level_count() && problems.size() < limit; ++level_index)
    {
        const VirtualTextureLevel level = view.level(level_index);
        const bool wrap_x = wrap && level.width % view.tile_size() == 0 && level.tiles_x > 1;
        const bool wrap_y = wrap && level.height % view.tile_size() == 0 && level.tiles_y > 1;
        for (std::uint32_t y = 0; y < level.tiles_y && problems.size() < limit; ++y)
        {
            for (std::uint32_t x = 0; x < level.tiles_x && problems.size() < limit; ++x)
            {
                const std::uint32_t index = view.tile_index(level_index, x, y);
                if (const AssetErrorCode code = read_tile_layers(view, data, index, stored, tile); code != AssetErrorCode::NONE)
                {
                    report(std::format("level {} tile ({}, {}): {}", level_index, x, y, to_string(code)));
                    continue;
                }
                for (const bool across : {true, false})
                {
                    const bool last = across ? x + 1 == level.tiles_x : y + 1 == level.tiles_y;
                    if (last && !(across ? wrap_x : wrap_y))
                    {
                        continue;
                    }
                    const std::uint32_t other_x = across ? (last ? 0 : x + 1) : x;
                    const std::uint32_t other_y = across ? y : (last ? 0 : y + 1);
                    if (read_tile_layers(view, data, view.tile_index(level_index, other_x, other_y), stored, neighbor) != AssetErrorCode::NONE)
                    {
                        continue; // reported when its own turn comes
                    }
                    for (std::uint32_t layer = 0; layer < view.layer_count(); ++layer)
                    {
                        const TileBlocks blocks = tile_blocks(view, view.layer(layer).format);
                        bool equal = true;
                        if (across)
                        {
                            // Every block row: this tile's right border = the neighbor's first core columns; the
                            // neighbor's left border = this tile's last core columns.
                            for (std::uint32_t row = 0; row < blocks.rows && equal; ++row)
                            {
                                const std::size_t base = row * blocks.row_bytes();
                                const std::size_t width = std::size_t{blocks.border_blocks} * blocks.block_bytes;
                                const std::size_t border_right = base + std::size_t{blocks.border_blocks + blocks.core_blocks} * blocks.block_bytes;
                                const std::size_t core_left = base + std::size_t{blocks.border_blocks} * blocks.block_bytes;
                                const std::size_t core_right = base + std::size_t{blocks.core_blocks} * blocks.block_bytes;
                                equal = std::ranges::equal(std::span{tile[layer]}.subspan(border_right, width), std::span{neighbor[layer]}.subspan(core_left, width))
                                        && std::ranges::equal(std::span{neighbor[layer]}.subspan(base, width), std::span{tile[layer]}.subspan(core_right, width));
                            }
                        }
                        else
                        {
                            // The bottom border rows = the neighbor's first core rows, and the other way.
                            const std::size_t rows = std::size_t{blocks.border_rows} * blocks.row_bytes();
                            const std::size_t border_bottom = std::size_t{blocks.border_rows + blocks.core_rows} * blocks.row_bytes();
                            const std::size_t core_top = std::size_t{blocks.border_rows} * blocks.row_bytes();
                            const std::size_t core_bottom = std::size_t{blocks.core_rows} * blocks.row_bytes();
                            equal = std::ranges::equal(std::span{tile[layer]}.subspan(border_bottom, rows), std::span{neighbor[layer]}.subspan(core_top, rows))
                                    && std::ranges::equal(std::span{neighbor[layer]}.subspan(0, rows), std::span{tile[layer]}.subspan(core_bottom, rows));
                        }
                        if (!equal)
                        {
                            report(std::format("level {} tile ({}, {}) layer {}: its border differs from tile ({}, {})", level_index, x, y, layer, other_x, other_y));
                        }
                    }
                }
            }
        }
    }
    return problems;
}

auto
export_virtual_texture(const VirtualTextureView& view,
                       VirtualTileReader& data,
                       std::uint32_t layer) -> std::expected<TextureAsset, AssetError>
{
    // Level after level, each tile's core block rows copied to where they belong, cut at the level's edges.
    const TextureFormat format = view.layer(layer).format;
    const TextureFormatBlock block = texture_format_block(format);
    const TileBlocks blocks = tile_blocks(view, format);
    TextureAsset texture{};
    texture.width = view.width();
    texture.height = view.height();
    texture.mip_levels = view.level_count();
    texture.format = format;
    std::vector<std::byte> stored;
    std::vector<std::vector<std::byte>> tile;
    for (std::uint32_t level_index = 0; level_index < view.level_count(); ++level_index)
    {
        const VirtualTextureLevel level = view.level(level_index);
        const std::uint32_t level_blocks_x = (level.width + block.width - 1) / block.width;
        const std::uint32_t level_blocks_y = (level.height + block.height - 1) / block.height;
        const std::size_t level_row_bytes = std::size_t{level_blocks_x} * block.bytes;
        const std::size_t first = texture.texels.size();
        texture.texels.resize(first + level_row_bytes * level_blocks_y);
        for (std::uint32_t y = 0; y < level.tiles_y; ++y)
        {
            for (std::uint32_t x = 0; x < level.tiles_x; ++x)
            {
                if (read_tile_layers(view, data, view.tile_index(level_index, x, y), stored, tile) != AssetErrorCode::NONE)
                {
                    return std::unexpected(AssetError{.code = AssetErrorCode::CORRUPT, .message = "a virtual texture's tile cannot be read"});
                }
                const std::uint32_t column = x * blocks.core_blocks;
                const std::uint32_t columns = std::min(blocks.core_blocks, level_blocks_x - column);
                for (std::uint32_t row = 0; row < blocks.core_rows && y * blocks.core_rows + row < level_blocks_y; ++row)
                {
                    const std::size_t source = (std::size_t{blocks.border_rows} + row) * blocks.row_bytes() + std::size_t{blocks.border_blocks} * block.bytes;
                    const std::size_t destination = first + (std::size_t{y} * blocks.core_rows + row) * level_row_bytes + std::size_t{column} * block.bytes;
                    std::ranges::copy(std::span{tile[layer]}.subspan(source, std::size_t{columns} * block.bytes), texture.texels.begin() + static_cast<std::ptrdiff_t>(destination));
                }
            }
        }
    }
    return texture;
}

auto
VirtualTextureAsset::decode(const DecodeInput& input) -> std::expected<VirtualTextureAsset, AssetError>
{
    VirtualTextureAsset asset;
    asset.bytes.assign(input.bytes.begin(), input.bytes.end());
    std::expected<VirtualTextureView, AssetError> view = VirtualTextureView::parse(asset.bytes);
    if (!view)
    {
        AssetError error = view.error();
        error.guid = input.guid;
        return std::unexpected(error);
    }
    asset.view = *view;
    return asset;
}

auto
VirtualTextureAsset::placeholder() -> VirtualTextureAsset
{
    return VirtualTextureAsset{};
}

} // namespace gfx::assets
