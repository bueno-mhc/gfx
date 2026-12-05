/// @file virtual_texture.cppm
/// @brief Cooking virtual textures (docs/asset-formats.md "Virtual textures"): sources read in bands of whole rows through
///        TiledImageSource, never whole, so a source larger than memory cooks in memory bounded by its width.
///
/// Level 0's rows come from the sources (VIRTUAL_TEXTURE_SOURCE_ROWS at a time); each lower level's rows are made as soon
/// as the two rows above them exist (a 2 × 2 box, clamped at odd edges; sRGB layers averaged in linear light, normal maps
/// renormalized), and a level keeps only the rows its next tile row and the level below still need (under WRAP also its
/// first rows, for the last tile row's borders and the first tile row, cut last). Each tile row is cut into tiles of
/// tile_size core texels plus VIRTUAL_TEXTURE_BORDER texels of border taken from the neighbors (or the edge repeated, or the
/// opposite edge), quantized to the source's format, encoded to the layer's cooked format (cooked_texture_format(): BC7,
/// BC5, BC4, BC6H or kept) and compressed alone, tile by tile on the application's JobScheduler — each tile on its own, so
/// the bytes do not depend on the number of threads. Tiles are written in groups of VIRTUAL_TEXTURE_ORDER_GROUP ×
/// VIRTUAL_TEXTURE_ORDER_GROUP along a Hilbert curve, group after group along each band of tile rows; the head (with its
/// directory) is made last.
export module gfx.assets.import:virtual_texture;

import std;
import gfx.core.jobs;
import gfx.assets;
import :context;
import :imported;

export namespace gfx::assets
{

/// @brief Texels read in bands of whole rows: what virtual textures are cooked from (a file read row by row, a procedural
///        image, or an imported texture: ImportedTextureSource).
class TiledImageSource
{
public:
    virtual ~TiledImageSource() = default;

    /// @brief Texels across.
    [[nodiscard]] virtual auto width() const noexcept -> std::uint32_t = 0;

    /// @brief Texels down.
    [[nodiscard]] virtual auto height() const noexcept -> std::uint32_t = 0;

    /// @brief The format of the texels it reads: R8, R8G8 or R8G8B8A8 (UNORM or sRGB), 16-bit UNORM, or 16- or 32-bit float of
    ///        one, two or four channels. The tiles are quantized to it before they are encoded (KEEP stores it).
    [[nodiscard]] virtual auto format() const noexcept -> TextureFormat = 0;

    /// @brief Reads rows [@p first_row, @p first_row + @p rows) whole into @p texels (format() texels, rows top to bottom,
    ///        tightly packed: exactly rows × width() texels).
    [[nodiscard]] virtual auto read_rows(std::uint32_t first_row,
                                         std::uint32_t rows,
                                         std::span<std::byte> texels) -> std::expected<void, ImportError> = 0;

protected:
    TiledImageSource() = default;
    TiledImageSource(const TiledImageSource&) = default;
    TiledImageSource(TiledImageSource&&) = default;
    auto operator=(const TiledImageSource&) -> TiledImageSource& = default;
    auto operator=(TiledImageSource&&) -> TiledImageSource& = default;
};

/// @brief Whether @p format is one a TiledImageSource may read (see TiledImageSource::format()).
[[nodiscard]] auto tiled_image_format(TextureFormat format) noexcept -> bool;

/// @brief An imported texture's first image (level 0, layer 0, face 0, slice 0) as a TiledImageSource.
class ImportedTextureSource final : public TiledImageSource
{
public:
    /// @brief @p texture's first image, its BC blocks decoded first (decode_texture_blocks()): UNSUPPORTED for formats a
    ///        TiledImageSource does not read (ASTC, signed BC4/BC5 decode to floats and are read), INVALID_CONTENT when its
    ///        texels disagree with its shape.
    [[nodiscard]] static auto make(const ImportedTexture& texture) -> std::expected<ImportedTextureSource, ImportError>;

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
                                 std::span<std::byte> texels) -> std::expected<void, ImportError> override;

private:
    ImportedTextureSource() = default;

    std::uint32_t m_width = 0;
    std::uint32_t m_height = 0;
    TextureFormat m_format = TextureFormat::UNDEFINED;
    std::vector<std::byte> m_texels{};
};

/// @brief Where a virtual texture's tile data goes, in order (a file, a pack entry being built, memory).
class VirtualTileWriter
{
public:
    virtual ~VirtualTileWriter() = default;

    /// @brief Appends @p bytes.
    [[nodiscard]] virtual auto write(std::span<const std::byte> bytes) -> std::expected<void, ImportError> = 0;

protected:
    VirtualTileWriter() = default;
    VirtualTileWriter(const VirtualTileWriter&) = default;
    auto operator=(const VirtualTileWriter&) -> VirtualTileWriter& = default;
};

/// @brief A VirtualTileWriter keeping the tile data in memory (or only counting it: discard).
class MemoryTileWriter final : public VirtualTileWriter
{
public:
    /// @brief Keeps what it is given, or, with @p discard, only counts it.
    explicit MemoryTileWriter(bool discard = false) noexcept
        : m_discard{discard}
    {
    }

    [[nodiscard]] auto write(std::span<const std::byte> bytes) -> std::expected<void, ImportError> override;

    /// @brief What was written (empty when discarding).
    [[nodiscard]] auto bytes() const noexcept -> std::span<const std::byte>
    {
        return m_bytes;
    }

    /// @brief Takes what was written.
    [[nodiscard]] auto take() noexcept -> std::vector<std::byte>
    {
        return std::exchange(m_bytes, {});
    }

    /// @brief Bytes written (kept or not).
    [[nodiscard]] auto written() const noexcept -> std::uint64_t
    {
        return m_written;
    }

private:
    bool m_discard = false;
    std::vector<std::byte> m_bytes{};
    std::uint64_t m_written = 0;
};

/// @brief One layer of a virtual texture to cook.
struct VirtualTextureLayerSource
{
    TiledImageSource* source = nullptr; ///< Its texels (every layer of one texture has the same size).
    TextureCookSettings cook{};         ///< Its encoding, content and BC7 quality (mip and supercompression settings unused).
};

/// @brief What cooking a virtual texture took.
struct VirtualTextureCookStatistics
{
    std::uint64_t texels_read = 0;        ///< Source texels read (every layer).
    std::uint64_t peak_row_bytes = 0;     ///< The most bytes of rows held at once (every level and layer, float RGBA).
    std::uint64_t peak_pending_bytes = 0; ///< The most bytes of cooked tiles held at once, waiting for the rest of their group.
    std::uint32_t tiles = 0;              ///< Tiles cooked (each with every layer).
    std::uint32_t stored_tiles = 0;       ///< Tile layers stored as they are (compression did not shrink them).
    std::uint64_t data_bytes = 0;         ///< Bytes of tile data written.
};

/// @brief Cooks the virtual texture @p layers make with @p settings (see the file's description): the tile data written to
///        @p output, the head returned (its directory naming @p data as the tile data's pack entry). INVALID_CONTENT for
///        layers that disagree, a tile size out of range or more than MAXIMUM_VIRTUAL_TEXTURE_LAYERS layers;
///        LIMIT_EXCEEDED above MAXIMUM_VIRTUAL_TEXTURE_SIZE; UNSUPPORTED for a source format it does not read; the sources',
///        the writer's and the encoder's errors. @p scheduler (may be null: the caller's thread) encodes the tiles.
///        Deterministic.
[[nodiscard]] auto cook_virtual_texture(std::span<const VirtualTextureLayerSource> layers,
                                        const VirtualTextureCookSettings& settings,
                                        AssetKey data,
                                        VirtualTileWriter& output,
                                        JobScheduler* scheduler = nullptr,
                                        VirtualTextureCookStatistics* statistics = nullptr) -> std::expected<std::vector<std::byte>, ImportError>;

} // namespace gfx::assets
