/// @file virtual_texture.cppm
/// @brief Virtual textures as cooked (docs/asset-formats.md "Virtual textures"): a **head** — header, layers, levels and the
///        tile directory, small, loaded whole as a VirtualTextureAsset and kept resident — and the **tile data**, a pack entry
///        stored as it is and read by ranges, tile by tile (never loaded whole).
///
/// Every level is cut into square tiles of tile_size() core texels plus VIRTUAL_TEXTURE_BORDER texels of border on each side
/// taken from the neighbors (or the edge, or the opposite edge), so a tile is filtered on its own. Levels go down to the
/// first one that fits in a single tile: the **tail**, which providers keep resident. Each tile holds every layer (albedo,
/// normal, ...), each in its own GPU format (raw blocks: BC tiles need no transcoding), compressed alone (zstd, LZ4 or
/// stored). Within a level, tiles are stored in groups of VIRTUAL_TEXTURE_ORDER_GROUP × VIRTUAL_TEXTURE_ORDER_GROUP along a
/// Hilbert curve, group after group along each band of tile rows (neighbors near each other on disk); the directory is
/// indexed by level, row and column.
///
/// VirtualTextureView::parse() checks a head whole once (sizes, counts, formats, every directory entry within the data);
/// lookups after that need no checks. read_virtual_tile() checks one tile's stored bytes (size, XXH3) and decompresses them.
/// validate_virtual_texture() checks a whole virtual texture against its data (every tile, every seam);
/// export_virtual_texture() rebuilds a layer's levels as a TextureAsset (written as KTX2 by write_texture()).
export module gfx.assets.types:virtual_texture;

import std;
import gfx.assets.enums;
import gfx.assets.errors;
import gfx.assets.handles;
import gfx.assets.core;
import :texture;

export namespace gfx::assets
{

/// @brief A layer of a virtual texture: the format of its tiles.
struct VirtualTextureLayer
{
    TextureFormat format = TextureFormat::UNDEFINED; ///< Its texel format (raw GPU blocks).
    std::uint32_t tile_bytes = 0;                    ///< Bytes of one tile (core and border) decompressed.
};

/// @brief A level of a virtual texture.
struct VirtualTextureLevel
{
    std::uint32_t width = 0;      ///< Texels across.
    std::uint32_t height = 0;     ///< Texels down.
    std::uint32_t tiles_x = 0;    ///< Tiles across.
    std::uint32_t tiles_y = 0;    ///< Tiles down.
    std::uint32_t first_tile = 0; ///< Directory index of its tile (0, 0).
};

/// @brief Where one tile of one layer is in the tile data.
struct VirtualTextureTile
{
    std::uint64_t offset = 0;   ///< First byte in the tile data.
    std::uint32_t stored = 0;   ///< Bytes stored (the layer's tile_bytes: stored as they are; fewer: compressed).
    std::uint32_t checksum = 0; ///< Low 32 bits of the XXH3 (64 bits) of the stored bytes.
};

/// @brief What a virtual texture's head says (written by write_virtual_texture_head()).
struct VirtualTextureHeadDescription
{
    std::uint32_t width = 0;                                    ///< Texels across (level 0).
    std::uint32_t height = 0;                                   ///< Texels down (level 0).
    std::uint32_t tile_size = VIRTUAL_TEXTURE_TILE_SIZE;        ///< Core texels of a tile.
    VirtualTextureAddress address = VirtualTextureAddress::CLAMP; ///< What borders hold at the edges.
    CompressionKind compression = CompressionKind::ZSTD;        ///< How tiles are compressed (stored when it does not shrink).
    std::vector<TextureFormat> layers{};                        ///< Each layer's format (1 to MAXIMUM_VIRTUAL_TEXTURE_LAYERS).
    AssetKey data{};                                            ///< The pack entry holding the tile data.
    std::uint64_t data_bytes = 0;                               ///< Bytes of the tile data.
    std::vector<VirtualTextureTile> tiles{};                    ///< The directory: tile after tile (level, row, column),
                                                                ///< each its layers in order.
};

/// @brief The levels of a @p width × @p height virtual texture of @p tile_size tiles: halved down to the first level that
///        fits in one tile (std::nullopt for sizes or tile sizes out of range).
[[nodiscard]] auto virtual_texture_levels(std::uint32_t width,
                                          std::uint32_t height,
                                          std::uint32_t tile_size) -> std::optional<std::vector<VirtualTextureLevel>>;

/// @brief The position of (@p x, @p y) along the Hilbert curve filling a 2^@p order × 2^@p order grid (the tile order within
///        a level).
[[nodiscard]] constexpr auto
hilbert_index(std::uint32_t order,
              std::uint32_t x,
              std::uint32_t y) noexcept -> std::uint64_t
{
    // Quadrant by quadrant from the largest, each sub-square rotated so the curve stays continuous (the classic xy2d).
    const std::uint32_t last = order == 0 ? 0U : (1U << order) - 1U;
    std::uint64_t index = 0;
    for (std::uint32_t side = order == 0 ? 0U : 1U << (order - 1U); side > 0; side >>= 1U)
    {
        const std::uint32_t right = (x & side) != 0 ? 1U : 0U;
        const std::uint32_t up = (y & side) != 0 ? 1U : 0U;
        index += std::uint64_t{side} * side * ((3U * right) ^ up);
        if (up == 0)
        {
            if (right == 1)
            {
                x = last - x;
                y = last - y;
            }
            const std::uint32_t swapped = x;
            x = y;
            y = swapped;
        }
    }
    return index;
}

/// @brief The bytes of a virtual texture's head: VIRTUAL_TEXTURE_FORMAT_VERSION, deterministic. DECODE_FAILED when the
///        description is inconsistent (sizes, layers, formats, a directory of the wrong length).
[[nodiscard]] auto write_virtual_texture_head(const VirtualTextureHeadDescription& description) -> std::expected<std::vector<std::byte>, AssetError>;

/// @brief A virtual texture's head, checked: a view of bytes the caller keeps alive.
class VirtualTextureView
{
public:
    VirtualTextureView() = default;

    /// @brief Checks @p head whole (see the file's description): CORRUPT for damaged or inconsistent bytes, DECODE_FAILED for a
    ///        version this build does not read, LIMIT_EXCEEDED above MAXIMUM_VIRTUAL_TEXTURE_SIZE.
    [[nodiscard]] static auto parse(std::span<const std::byte> head) noexcept -> std::expected<VirtualTextureView, AssetError>;

    /// @brief Whether it views a head (a default-constructed view does not).
    [[nodiscard]] auto valid() const noexcept -> bool
    {
        return !m_head.empty();
    }

    [[nodiscard]] auto width() const noexcept -> std::uint32_t { return m_width; }             ///< Texels across (level 0).
    [[nodiscard]] auto height() const noexcept -> std::uint32_t { return m_height; }           ///< Texels down (level 0).
    [[nodiscard]] auto tile_size() const noexcept -> std::uint32_t { return m_tile_size; }     ///< Core texels of a tile.
    [[nodiscard]] auto border() const noexcept -> std::uint32_t { return VIRTUAL_TEXTURE_BORDER; } ///< Border texels.
    [[nodiscard]] auto stored_tile_size() const noexcept -> std::uint32_t { return m_tile_size + 2 * VIRTUAL_TEXTURE_BORDER; } ///< Texels across a stored tile.
    [[nodiscard]] auto address() const noexcept -> VirtualTextureAddress { return m_address; } ///< What borders hold at the edges.
    [[nodiscard]] auto compression() const noexcept -> CompressionKind { return m_compression; } ///< How tiles are compressed.
    [[nodiscard]] auto layer_count() const noexcept -> std::uint32_t { return m_layer_count; } ///< Layers.
    [[nodiscard]] auto level_count() const noexcept -> std::uint32_t { return m_level_count; } ///< Levels (the last is the tail).
    [[nodiscard]] auto tile_count() const noexcept -> std::uint32_t { return m_tile_count; }   ///< Tiles of every level (per layer).
    [[nodiscard]] auto data() const noexcept -> AssetKey { return m_data; }                    ///< The pack entry of its tile data.
    [[nodiscard]] auto data_bytes() const noexcept -> std::uint64_t { return m_data_bytes; }   ///< Bytes of its tile data.
    [[nodiscard]] auto head() const noexcept -> std::span<const std::byte> { return m_head; }  ///< The bytes it views.

    /// @brief Layer @p index (< layer_count()).
    [[nodiscard]] auto layer(std::uint32_t index) const noexcept -> VirtualTextureLayer;

    /// @brief Level @p index (< level_count()).
    [[nodiscard]] auto level(std::uint32_t index) const noexcept -> VirtualTextureLevel;

    /// @brief The directory index of tile (@p x, @p y) of level @p level (each within range).
    [[nodiscard]] auto tile_index(std::uint32_t level,
                                  std::uint32_t x,
                                  std::uint32_t y) const noexcept -> std::uint32_t;

    /// @brief The tile at directory index @p index (< tile_count()) of layer @p layer.
    [[nodiscard]] auto tile(std::uint32_t index,
                            std::uint32_t layer) const noexcept -> VirtualTextureTile;

    /// @brief [first byte, end) of every layer of the tile at directory index @p index in the tile data (they are stored one
    ///        after the other: one read fetches them all).
    [[nodiscard]] auto tile_range(std::uint32_t index) const noexcept -> std::pair<std::uint64_t, std::uint64_t>;

private:
    std::span<const std::byte> m_head{};
    std::uint32_t m_width = 0;
    std::uint32_t m_height = 0;
    std::uint32_t m_tile_size = 0;
    VirtualTextureAddress m_address = VirtualTextureAddress::CLAMP;
    CompressionKind m_compression = CompressionKind::NONE;
    std::uint32_t m_layer_count = 0;
    std::uint32_t m_level_count = 0;
    std::uint32_t m_tile_count = 0;
    AssetKey m_data{};
    std::uint64_t m_data_bytes = 0;
};

/// @brief Checks @p stored (the stored bytes of tile @p index's layer @p layer, as read) against the directory (size, XXH3)
///        and decompresses them into @p texels (exactly the layer's tile_bytes): NONE, or CORRUPT. Allocates nothing.
[[nodiscard]] auto read_virtual_tile(const VirtualTextureView& view,
                                     std::uint32_t index,
                                     std::uint32_t layer,
                                     std::span<const std::byte> stored,
                                     std::span<std::byte> texels) noexcept -> AssetErrorCode;

/// @brief Reads ranges of a virtual texture's tile data (the validator's and the exporter's access to it).
class VirtualTileReader
{
public:
    virtual ~VirtualTileReader() = default;

    /// @brief Reads @p bytes.size() bytes from @p offset of the tile data into @p bytes: false when it cannot.
    [[nodiscard]] virtual auto read(std::uint64_t offset,
                                    std::span<std::byte> bytes) noexcept -> bool = 0;

protected:
    VirtualTileReader() = default;
    VirtualTileReader(const VirtualTileReader&) = default;
    auto operator=(const VirtualTileReader&) -> VirtualTileReader& = default;
};

/// @brief A VirtualTileReader over tile data in memory.
class MemoryTileReader final : public VirtualTileReader
{
public:
    explicit MemoryTileReader(std::span<const std::byte> data) noexcept
        : m_data{data}
    {
    }

    [[nodiscard]] auto read(std::uint64_t offset,
                            std::span<std::byte> bytes) noexcept -> bool override;

private:
    std::span<const std::byte> m_data;
};

/// @brief What is wrong with a virtual texture and its tile data, named (empty: nothing): a tile that cannot be read or does
///        not decode, a seam where a tile's border differs from its neighbor's core (WRAP: across the edges too; compared
///        block by block — BC blocks are encoded alone, so equal texels give equal blocks), a tail level of more than one
///        tile. At most @p limit problems.
[[nodiscard]] auto validate_virtual_texture(const VirtualTextureView& view,
                                            VirtualTileReader& data,
                                            std::uint32_t limit = 32) -> std::vector<std::string>;

/// @brief Layer @p layer's levels rebuilt from the tiles' cores (cropped to each level's size; blocks copied as they are), as a
///        TextureAsset of view.level_count() levels — the KTX2 export of a virtual texture is write_texture() of it. CORRUPT
///        when a tile cannot be read.
[[nodiscard]] auto export_virtual_texture(const VirtualTextureView& view,
                                          VirtualTileReader& data,
                                          std::uint32_t layer) -> std::expected<TextureAsset, AssetError>;

/// @brief A virtual texture's head as the AssetManager loads it: kept resident while the texture is used; its tiles are read
///        from the tile data entry view.data() by whoever streams them (AM6.2's provider).
struct VirtualTextureAsset
{
    static constexpr std::string_view ASSET_TYPE_NAME = VIRTUAL_TEXTURE_ASSET_TYPE_NAME;

    std::vector<std::byte> bytes{}; ///< The head.
    VirtualTextureView view{};      ///< Its view (of bytes: their storage moves with the vector).

    VirtualTextureAsset() = default;
    VirtualTextureAsset(VirtualTextureAsset&&) noexcept = default;
    auto operator=(VirtualTextureAsset&&) noexcept -> VirtualTextureAsset& = default;
    VirtualTextureAsset(const VirtualTextureAsset&) = delete;
    auto operator=(const VirtualTextureAsset&) -> VirtualTextureAsset& = delete;
    ~VirtualTextureAsset() = default;

    /// @brief Reads a head (VirtualTextureView::parse()'s errors).
    static auto decode(const DecodeInput& input) -> std::expected<VirtualTextureAsset, AssetError>;

    /// @brief No texture (an invalid view).
    static auto placeholder() -> VirtualTextureAsset;
};

} // namespace gfx::assets
