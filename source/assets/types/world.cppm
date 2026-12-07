/// @file world.cppm
/// @brief Worlds streamed in cells (docs/asset-manager-design.md §9, docs/asset-formats.md "Worlds"): positions anywhere as a
///        64-bit cell and a float offset in it (WorldPosition), a world's data layers and cells (WorldAsset, `GWLD`) and each
///        cell's manifest — the assets it needs and their instances, placed relative to the cell's corner (WorldCellAsset,
///        `GCEL`).
///
/// A world is a grid of square cells over X and Z (WORLD_CELL_SIZE meters by default, unbounded in Y) in data layers; a cell
/// holds the instances whose bounds' centers fall in it, its bounds those instances' (they may reach past the cell). Positions
/// are exact at any distance from the origin: the cell is an integer, the offset a float within the cell; conversions to the
/// floats graphics and physics use are relative to an origin the application picks (relative_position()), so they stay
/// precise near it. Readers validate a whole world or manifest before accepting it; writers are deterministic.
export module gfx.assets.types:world;

import std;
export import gfx.core.math; // relative_position() gives a Vector3
import gfx.assets.enums;
import gfx.assets.errors;
import gfx.assets.handles;
import gfx.assets.core;

export namespace gfx::assets
{

/// @brief A cell of a world's grid (along X and Z).
struct WorldCellCoordinates
{
    std::int64_t x = 0; ///< Along X.
    std::int64_t z = 0; ///< Along Z.

    [[nodiscard]] constexpr auto operator<=>(const WorldCellCoordinates&) const noexcept = default;
};

/// @brief A position anywhere in a world: a cell along each axis (cells of the world's size, Y included) and meters from that
///        cell's corner, each in [0, cell size) once normalized.
struct WorldPosition
{
    std::array<std::int64_t, 3> cell{}; ///< The cell along X, Y and Z.
    std::array<float, 3> offset{};      ///< Meters from the cell's corner.

    [[nodiscard]] auto operator==(const WorldPosition&) const -> bool = default;
};

/// @brief The position @p meters from the world's origin, in cells of @p cell_size meters (the offset rounded once).
[[nodiscard]] auto world_position(std::array<double, 3> meters,
                                  float cell_size) noexcept -> WorldPosition;

/// @brief The position @p local meters from the corner of grid cell @p cell (Y from 0), normalized.
[[nodiscard]] auto world_position(WorldCellCoordinates cell,
                                  std::array<float, 3> local,
                                  float cell_size) noexcept -> WorldPosition;

/// @brief @p position with each offset brought into [0, @p cell_size), whole cells moved into the cell (exact in the cell; the
///        offset rounded once).
[[nodiscard]] auto normalized_position(WorldPosition position,
                                       float cell_size) noexcept -> WorldPosition;

/// @brief @p position moved by @p delta meters, normalized.
[[nodiscard]] auto translated_position(WorldPosition position,
                                       std::array<double, 3> delta,
                                       float cell_size) noexcept -> WorldPosition;

/// @brief Meters from @p from to @p to (the cells' difference exact while below 2^53 cells, the offsets' difference exact).
[[nodiscard]] auto world_difference(const WorldPosition& to,
                                    const WorldPosition& from,
                                    float cell_size) noexcept -> std::array<double, 3>;

/// @brief @p position relative to @p origin as the floats graphics and physics use (precise near the origin: rebase it as the
///        camera moves).
[[nodiscard]] auto relative_position(const WorldPosition& position,
                                     const WorldPosition& origin,
                                     float cell_size) noexcept -> Vector3;

/// @brief The grid cell of @p position (its X and Z cells).
[[nodiscard]] constexpr auto
world_cell(const WorldPosition& position) noexcept -> WorldCellCoordinates
{
    return WorldCellCoordinates{.x = position.cell[0], .z = position.cell[2]};
}

/// @brief An axis-aligned box relative to a cell's corner.
struct WorldBounds
{
    std::array<float, 3> minimum{}; ///< Its smallest corner.
    std::array<float, 3> maximum{}; ///< Its largest corner.

    [[nodiscard]] auto operator==(const WorldBounds&) const -> bool = default;
};

/// @brief A data layer of a world: its name and its cells (contiguous in the world's cell table).
struct WorldLayer
{
    std::string_view name{};     ///< Its name (UTF-8, unique in the world).
    std::uint32_t first_cell = 0; ///< Its first cell.
    std::uint32_t cell_count = 0; ///< Its cells.
};

/// @brief A cell of a world.
struct WorldCell
{
    WorldCellCoordinates coordinates{}; ///< Where it is.
    std::uint32_t layer = 0;            ///< Its data layer.
    AssetGuid manifest{};               ///< Its manifest (a WorldCellAsset).
    WorldBounds bounds{};               ///< The bounds of its instances, relative to its corner (x × size, 0, z × size).
    std::uint32_t assets = 0;           ///< Assets its manifest lists.
    std::uint32_t instances = 0;        ///< Instances its manifest holds.

    [[nodiscard]] auto operator==(const WorldCell&) const -> bool = default;
};

/// @brief An asset a cell's manifest lists.
struct WorldCellReference
{
    AssetGuid guid{};                               ///< The asset.
    std::uint32_t variant = 0;                      ///< Its variant.
    WorldCellAssetFlag flags = WorldCellAssetFlag::NONE; ///< Whether other cells use it too.

    [[nodiscard]] auto operator==(const WorldCellReference&) const -> bool = default;
};

/// @brief An instance in a cell: an asset placed relative to the cell's corner, with its collision shape.
struct WorldInstance
{
    std::uint32_t asset = 0;                               ///< What it draws: an index into the cell's assets.
    std::uint32_t collision = WORLD_NO_ASSET;              ///< Its collision shape: an index into the cell's assets, or none.
    std::array<float, 3> translation{};                    ///< Meters from the cell's corner.
    std::array<float, 4> rotation{0.0F, 0.0F, 0.0F, 1.0F}; ///< A unit quaternion (x, y, z, w).
    std::array<float, 3> scale{1.0F, 1.0F, 1.0F};          ///< Along its own axes.

    [[nodiscard]] auto operator==(const WorldInstance&) const -> bool = default;
};

/// @brief What write_world() writes.
struct WorldDescription
{
    float cell_size = WORLD_CELL_SIZE;   ///< A cell's side in meters.
    std::vector<std::string> layers{};   ///< The data layers' names, in order.
    std::vector<WorldCell> cells{};      ///< The cells, layer after layer (each layer's in the order its pack stores them).
};

/// @brief What write_world_cell() writes.
struct WorldCellDescription
{
    WorldCellCoordinates coordinates{};          ///< The cell.
    std::uint32_t layer = 0;                     ///< Its data layer.
    float cell_size = WORLD_CELL_SIZE;           ///< The world's cell size.
    WorldBounds bounds{};                        ///< Its instances' bounds, relative to its corner.
    std::vector<WorldCellReference> assets{};    ///< The assets it needs.
    std::vector<WorldInstance> instances{};      ///< Its instances.
};

/// @brief A world read in place (see the file's description).
class WorldView
{
public:
    WorldView() = default;

    /// @brief Checks @p bytes whole (header, layers, cells, names): CORRUPT for damaged or inconsistent bytes (two cells at one
    ///        place of a layer included), UNSUPPORTED_VERSION for a version this build does not read.
    [[nodiscard]] static auto parse(std::span<const std::byte> bytes) noexcept -> std::expected<WorldView, AssetError>;

    [[nodiscard]] auto valid() const noexcept -> bool { return !m_bytes.empty(); }             ///< Whether it views a world.
    [[nodiscard]] auto bytes() const noexcept -> std::span<const std::byte> { return m_bytes; } ///< The bytes it views.
    [[nodiscard]] auto cell_size() const noexcept -> float { return m_cell_size; }            ///< A cell's side in meters.
    [[nodiscard]] auto layer_count() const noexcept -> std::uint32_t { return m_layer_count; } ///< Data layers.
    [[nodiscard]] auto cell_count() const noexcept -> std::uint32_t { return m_cell_count; }   ///< Cells (every layer).
    [[nodiscard]] auto minimum_cell() const noexcept -> WorldCellCoordinates { return m_minimum; } ///< The smallest coordinates of a cell.
    [[nodiscard]] auto maximum_cell() const noexcept -> WorldCellCoordinates { return m_maximum; } ///< The largest coordinates of a cell.

    [[nodiscard]] auto layer(std::uint32_t index) const noexcept -> WorldLayer; ///< Layer @p index (< layer_count()).
    [[nodiscard]] auto cell(std::uint32_t index) const noexcept -> WorldCell;   ///< Cell @p index (< cell_count()).

    /// @brief The layer named @p name.
    [[nodiscard]] auto find_layer(std::string_view name) const noexcept -> std::optional<std::uint32_t>;

private:
    std::span<const std::byte> m_bytes{};
    float m_cell_size = 0.0F;
    std::uint32_t m_layer_count = 0;
    std::uint32_t m_cell_count = 0;
    WorldCellCoordinates m_minimum{};
    WorldCellCoordinates m_maximum{};
};

/// @brief A cell's manifest read in place (see the file's description).
class WorldCellView
{
public:
    WorldCellView() = default;

    /// @brief Checks @p bytes whole (header, assets, instances): CORRUPT for damaged or inconsistent bytes (an instance naming
    ///        an asset the cell does not list, a rotation that is not a unit quaternion), UNSUPPORTED_VERSION for a version this
    ///        build does not read.
    [[nodiscard]] static auto parse(std::span<const std::byte> bytes) noexcept -> std::expected<WorldCellView, AssetError>;

    [[nodiscard]] auto valid() const noexcept -> bool { return !m_bytes.empty(); }                   ///< Whether it views a manifest.
    [[nodiscard]] auto bytes() const noexcept -> std::span<const std::byte> { return m_bytes; }       ///< The bytes it views.
    [[nodiscard]] auto coordinates() const noexcept -> WorldCellCoordinates { return m_coordinates; } ///< The cell.
    [[nodiscard]] auto layer() const noexcept -> std::uint32_t { return m_layer; }                    ///< Its data layer.
    [[nodiscard]] auto cell_size() const noexcept -> float { return m_cell_size; }                   ///< The world's cell size.
    [[nodiscard]] auto bounds() const noexcept -> WorldBounds { return m_bounds; }                    ///< Its instances' bounds.
    [[nodiscard]] auto asset_count() const noexcept -> std::uint32_t { return m_asset_count; }       ///< Assets it lists.
    [[nodiscard]] auto instance_count() const noexcept -> std::uint32_t { return m_instance_count; } ///< Its instances.

    [[nodiscard]] auto asset(std::uint32_t index) const noexcept -> WorldCellReference; ///< Asset @p index (< asset_count()).
    [[nodiscard]] auto instance(std::uint32_t index) const noexcept -> WorldInstance;   ///< Instance @p index (< instance_count()).

private:
    std::span<const std::byte> m_bytes{};
    WorldCellCoordinates m_coordinates{};
    std::uint32_t m_layer = 0;
    float m_cell_size = 0.0F;
    WorldBounds m_bounds{};
    std::uint32_t m_asset_count = 0;
    std::uint32_t m_instance_count = 0;
};

/// @brief The bytes of a world: WORLD_FORMAT_VERSION, deterministic. DECODE_FAILED when @p description is inconsistent
///        (WorldView::parse() would refuse the result).
[[nodiscard]] auto write_world(const WorldDescription& description) -> std::expected<std::vector<std::byte>, AssetError>;

/// @brief The bytes of a cell's manifest: WORLD_FORMAT_VERSION, deterministic. DECODE_FAILED when @p description is inconsistent
///        (WorldCellView::parse() would refuse the result).
[[nodiscard]] auto write_world_cell(const WorldCellDescription& description) -> std::expected<std::vector<std::byte>, AssetError>;

/// @brief The key of a world's cell, for derive_asset_guid(): "cell/<layer>/<x>/<z>".
[[nodiscard]] auto world_cell_key(std::string_view layer,
                                  WorldCellCoordinates coordinates) -> std::string;

/// @brief A world as the AssetManager loads it (its cells' manifests are other assets, requested by a streamer).
struct WorldAsset
{
    static constexpr std::string_view ASSET_TYPE_NAME = WORLD_ASSET_TYPE_NAME;

    std::vector<std::byte> bytes{}; ///< The world.
    WorldView view{};               ///< Its view (of bytes: their storage moves with the vector).

    WorldAsset() = default;
    WorldAsset(WorldAsset&&) noexcept = default;
    auto operator=(WorldAsset&&) noexcept -> WorldAsset& = default;
    WorldAsset(const WorldAsset&) = delete;
    auto operator=(const WorldAsset&) -> WorldAsset& = delete;
    ~WorldAsset() = default;

    /// @brief Reads a world (WorldView::parse()'s errors).
    static auto decode(const DecodeInput& input) -> std::expected<WorldAsset, AssetError>;

    /// @brief No world (an invalid view).
    static auto placeholder() -> WorldAsset;

    /// @brief The memory it holds.
    [[nodiscard]] auto memory_bytes() const noexcept -> std::uint64_t
    {
        return sizeof(WorldAsset) + bytes.capacity();
    }
};

/// @brief A cell's manifest as the AssetManager loads it (the assets it lists are requested by a streamer, not loaded with it).
struct WorldCellAsset
{
    static constexpr std::string_view ASSET_TYPE_NAME = WORLD_CELL_ASSET_TYPE_NAME;

    std::vector<std::byte> bytes{}; ///< The manifest.
    WorldCellView view{};           ///< Its view (of bytes).

    WorldCellAsset() = default;
    WorldCellAsset(WorldCellAsset&&) noexcept = default;
    auto operator=(WorldCellAsset&&) noexcept -> WorldCellAsset& = default;
    WorldCellAsset(const WorldCellAsset&) = delete;
    auto operator=(const WorldCellAsset&) -> WorldCellAsset& = delete;
    ~WorldCellAsset() = default;

    /// @brief Reads a manifest (WorldCellView::parse()'s errors).
    static auto decode(const DecodeInput& input) -> std::expected<WorldCellAsset, AssetError>;

    /// @brief No cell (an invalid view).
    static auto placeholder() -> WorldCellAsset;

    /// @brief The memory it holds.
    [[nodiscard]] auto memory_bytes() const noexcept -> std::uint64_t
    {
        return sizeof(WorldCellAsset) + bytes.capacity();
    }
};

} // namespace gfx::assets

// One instantiation of each handle for every importer (docs: §6 defect 13).
template class gfx::Handle<gfx::assets::AssetTag<gfx::assets::WorldAsset>>;
template class gfx::Handle<gfx::assets::AssetTag<gfx::assets::WorldCellAsset>>;
