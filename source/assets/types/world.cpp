// Worlds: positions, the world and cell formats read and written (docs/asset-formats.md "Worlds").
module gfx.assets.types;

import std;
import gfx.core.binary;
import gfx.core.math;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.core;

namespace gfx::assets
{

namespace
{

constexpr std::array<std::byte, 4> WORLD_MAGIC{std::byte{'G'}, std::byte{'W'}, std::byte{'L'}, std::byte{'D'}};
constexpr std::array<std::byte, 4> CELL_MAGIC{std::byte{'G'}, std::byte{'C'}, std::byte{'E'}, std::byte{'L'}};

// World header (WORLD_HEADER_BYTES): magic[4] (0), version u16 (4), reserved u16 (6), cell size f32 (8), layers u32 (12),
// cells u32 (16), name bytes u32 (20), minimum cell x i32 (24), z i32 (28), maximum cell x i32 (32), z i32 (36), reserved to 64.
// Then the layers (WORLD_LAYER_BYTES each: name offset u32, name length u32, first cell u32, cells u32), the cells
// (WORLD_CELL_BYTES each: x i32 (0), z i32 (4), layer u32 (8), flags u32 (12, 0), manifest GUID high u64 (16), low u64 (24),
// bounds minimum f32×3 (32), maximum f32×3 (44), assets u32 (56), instances u32 (60)), the names (UTF-8).
constexpr std::size_t WORLD_HEADER_BYTES = 64;
constexpr std::size_t WORLD_LAYER_BYTES = 16;
constexpr std::size_t WORLD_CELL_BYTES = 64;

// Cell header (CELL_HEADER_BYTES): magic[4] (0), version u16 (4), reserved u16 (6), x i32 (8), z i32 (12), layer u32 (16),
// assets u32 (20), instances u32 (24), cell size f32 (28), bounds minimum f32×3 (32), maximum f32×3 (44), reserved u64 (56).
// Then the assets (CELL_ASSET_BYTES each: GUID high u64, low u64, variant u32, flags u32) and the instances
// (CELL_INSTANCE_BYTES each: asset u32 (0), collision u32 (4), translation f32×3 (8), rotation f32×4 (20), scale f32×3 (36)).
constexpr std::size_t CELL_HEADER_BYTES = 64;
constexpr std::size_t CELL_ASSET_BYTES = 24;
constexpr std::size_t CELL_INSTANCE_BYTES = 48;

/// How far a rotation's squared length may be from 1.
constexpr float UNIT_TOLERANCE = 1e-3F;

/// A world's or a cell's error.
[[nodiscard]] auto
corrupt(std::string_view message) -> std::unexpected<AssetError>
{
    return std::unexpected(AssetError{.code = AssetErrorCode::CORRUPT, .message = message});
}

/// A description the writer refuses.
[[nodiscard]] auto
refused(std::string_view message) -> std::unexpected<AssetError>
{
    return std::unexpected(AssetError{.code = AssetErrorCode::DECODE_FAILED, .message = message});
}

/// Whether every value of @p values is finite.
[[nodiscard]] auto
finite(std::span<const float> values) noexcept -> bool
{
    return std::ranges::all_of(values, [](float value) { return std::isfinite(value); });
}

/// Whether @p size is a usable cell size.
[[nodiscard]] auto
usable_cell_size(float size) noexcept -> bool
{
    return std::isfinite(size) && size > 0.0F;
}

/// Whether @p coordinates fit a cooked world's 32-bit records.
[[nodiscard]] auto
storable(WorldCellCoordinates coordinates) noexcept -> bool
{
    return std::abs(coordinates.x) <= MAXIMUM_WORLD_CELL_COORDINATE && std::abs(coordinates.z) <= MAXIMUM_WORLD_CELL_COORDINATE;
}

/// Whether @p bounds are finite and not inverted.
[[nodiscard]] auto
usable_bounds(const WorldBounds& bounds) noexcept -> bool
{
    return finite(bounds.minimum) && finite(bounds.maximum) && bounds.minimum[0] <= bounds.maximum[0] && bounds.minimum[1] <= bounds.maximum[1]
           && bounds.minimum[2] <= bounds.maximum[2];
}

/// Three floats at @p at of @p bytes.
[[nodiscard]] auto
load_vector(std::span<const std::byte> bytes,
            std::size_t at) noexcept -> std::array<float, 3>
{
    return {load_little_endian<float>(bytes, at), load_little_endian<float>(bytes, at + 4), load_little_endian<float>(bytes, at + 8)};
}

/// Bounds at @p at of @p bytes.
[[nodiscard]] auto
load_bounds(std::span<const std::byte> bytes,
            std::size_t at) noexcept -> WorldBounds
{
    return WorldBounds{.minimum = load_vector(bytes, at), .maximum = load_vector(bytes, at + 12)};
}

/// Appends @p value to @p bytes, little-endian.
template<class Value>
void
append(std::vector<std::byte>& bytes,
       Value value)
{
    const std::size_t at = bytes.size();
    bytes.resize(at + sizeof(Value));
    store_little_endian(std::span{bytes}, at, value);
}

/// Appends @p values to @p bytes.
void
append_floats(std::vector<std::byte>& bytes,
              std::span<const float> values)
{
    for (const float value : values)
    {
        append(bytes, value);
    }
}

/// Whether every byte of @p bytes is zero.
[[nodiscard]] auto
zero(std::span<const std::byte> bytes) noexcept -> bool
{
    return std::ranges::all_of(bytes, [](std::byte value) { return value == std::byte{0}; });
}

/// One axis of a position normalized: a whole number of cells moved from @p offset (meters, any size) into @p cell.
void
normalize_axis(std::int64_t& cell,
               double offset,
               float& stored,
               double size) noexcept
{
    // Whole cells first (exact in the cell), then the remainder rounded once; a remainder rounding to the size is the next
    // cell's corner.
    const double cells = std::floor(offset / size);
    cell += static_cast<std::int64_t>(cells);
    double remainder = offset - cells * size;
    if (remainder < 0.0)
    {
        remainder += size;
        cell -= 1;
    }
    auto rounded = static_cast<float>(remainder);
    if (static_cast<double>(rounded) >= size)
    {
        rounded = 0.0F;
        cell += 1;
    }
    stored = rounded;
}

} // namespace

// ========================================================================================================== Positions

auto
world_position(std::array<double, 3> meters,
               float cell_size) noexcept -> WorldPosition
{
    WorldPosition position{};
    for (std::size_t axis = 0; axis < 3; ++axis)
    {
        normalize_axis(position.cell[axis], meters[axis], position.offset[axis], static_cast<double>(cell_size));
    }
    return position;
}

auto
world_position(WorldCellCoordinates cell,
               std::array<float, 3> local,
               float cell_size) noexcept -> WorldPosition
{
    return normalized_position(WorldPosition{.cell = {cell.x, 0, cell.z}, .offset = local}, cell_size);
}

auto
normalized_position(WorldPosition position,
                    float cell_size) noexcept -> WorldPosition
{
    for (std::size_t axis = 0; axis < 3; ++axis)
    {
        normalize_axis(position.cell[axis], static_cast<double>(position.offset[axis]), position.offset[axis], static_cast<double>(cell_size));
    }
    return position;
}

auto
translated_position(WorldPosition position,
                    std::array<double, 3> delta,
                    float cell_size) noexcept -> WorldPosition
{
    for (std::size_t axis = 0; axis < 3; ++axis)
    {
        normalize_axis(position.cell[axis], static_cast<double>(position.offset[axis]) + delta[axis], position.offset[axis], static_cast<double>(cell_size));
    }
    return position;
}

auto
world_difference(const WorldPosition& to,
                 const WorldPosition& from,
                 float cell_size) noexcept -> std::array<double, 3>
{
    std::array<double, 3> meters{};
    for (std::size_t axis = 0; axis < 3; ++axis)
    {
        // The cells' difference in integers, the offsets' in doubles (exact: both are floats).
        const std::int64_t cells = to.cell[axis] - from.cell[axis];
        meters[axis] = static_cast<double>(cells) * static_cast<double>(cell_size)
                       + (static_cast<double>(to.offset[axis]) - static_cast<double>(from.offset[axis]));
    }
    return meters;
}

auto
relative_position(const WorldPosition& position,
                  const WorldPosition& origin,
                  float cell_size) noexcept -> Vector3
{
    const std::array<double, 3> meters = world_difference(position, origin, cell_size);
    return Vector3{.x = static_cast<float>(meters[0]), .y = static_cast<float>(meters[1]), .z = static_cast<float>(meters[2])};
}

auto
world_cell_key(std::string_view layer,
               WorldCellCoordinates coordinates) -> std::string
{
    return std::format("cell/{}/{}/{}", layer, coordinates.x, coordinates.z);
}

// ========================================================================================================== Worlds

auto
WorldView::parse(std::span<const std::byte> bytes) noexcept -> std::expected<WorldView, AssetError>
{
    // The header.
    if (bytes.size() < WORLD_HEADER_BYTES || !std::ranges::equal(bytes.first(4), WORLD_MAGIC))
    {
        return corrupt("not a world (magic GWLD)");
    }
    const auto version = load_little_endian<std::uint16_t>(bytes, 4);
    if (version == 0)
    {
        return corrupt("a world of version 0");
    }
    if (version > WORLD_FORMAT_VERSION)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::UNSUPPORTED_VERSION, .message = "a world of a newer version than this build reads"});
    }
    WorldView view;
    view.m_cell_size = load_little_endian<float>(bytes, 8);
    view.m_layer_count = load_little_endian<std::uint32_t>(bytes, 12);
    view.m_cell_count = load_little_endian<std::uint32_t>(bytes, 16);
    const auto name_bytes = load_little_endian<std::uint32_t>(bytes, 20);
    view.m_minimum = {.x = load_little_endian<std::int32_t>(bytes, 24), .z = load_little_endian<std::int32_t>(bytes, 28)};
    view.m_maximum = {.x = load_little_endian<std::int32_t>(bytes, 32), .z = load_little_endian<std::int32_t>(bytes, 36)};
    if (load_little_endian<std::uint16_t>(bytes, 6) != 0 || !zero(bytes.subspan(40, WORLD_HEADER_BYTES - 40)))
    {
        return corrupt("a world's reserved header bytes are not zero");
    }
    if (!usable_cell_size(view.m_cell_size) || view.m_layer_count == 0 || view.m_layer_count > MAXIMUM_WORLD_LAYERS || view.m_cell_count == 0
        || view.m_cell_count > MAXIMUM_WORLD_CELLS)
    {
        return corrupt("a world's cell size, layer count or cell count is out of range");
    }
    const std::uint64_t cells_at = WORLD_HEADER_BYTES + WORLD_LAYER_BYTES * std::uint64_t{view.m_layer_count};
    const std::uint64_t names_at = cells_at + WORLD_CELL_BYTES * std::uint64_t{view.m_cell_count};
    if (names_at + name_bytes != bytes.size())
    {
        return corrupt("a world's size disagrees with its counts");
    }
    if (!storable(view.m_minimum) || !storable(view.m_maximum) || view.m_minimum.x > view.m_maximum.x || view.m_minimum.z > view.m_maximum.z)
    {
        return corrupt("a world's cell range is out of range");
    }
    view.m_bytes = bytes;

    // The layers: names within the table, unique, cells contiguous in order.
    std::uint32_t next_cell = 0;
    for (std::uint32_t index = 0; index < view.m_layer_count; ++index)
    {
        const std::size_t at = WORLD_HEADER_BYTES + WORLD_LAYER_BYTES * index;
        const auto offset = load_little_endian<std::uint32_t>(bytes, at);
        const auto length = load_little_endian<std::uint32_t>(bytes, at + 4);
        const auto first = load_little_endian<std::uint32_t>(bytes, at + 8);
        const auto count = load_little_endian<std::uint32_t>(bytes, at + 12);
        if (length == 0 || length > MAXIMUM_WORLD_LAYER_NAME_BYTES || std::uint64_t{offset} + length > name_bytes || first != next_cell || count == 0
            || std::uint64_t{first} + count > view.m_cell_count)
        {
            return corrupt("a world's layer is out of range");
        }
        next_cell = first + count;
        const std::string_view name = view.layer(index).name;
        if (name.find('\0') != std::string_view::npos)
        {
            return corrupt("a world's layer name holds a NUL");
        }
        for (std::uint32_t other = 0; other < index; ++other)
        {
            if (view.layer(other).name == name)
            {
                return corrupt("a world names two layers alike");
            }
        }
    }
    if (next_cell != view.m_cell_count)
    {
        return corrupt("a world's layers do not cover its cells");
    }

    // The cells: in their layer, within the range, bounds usable, a manifest, assets and instances, unique per layer.
    WorldCellCoordinates smallest{.x = std::numeric_limits<std::int64_t>::max(), .z = std::numeric_limits<std::int64_t>::max()};
    WorldCellCoordinates largest{.x = std::numeric_limits<std::int64_t>::min(), .z = std::numeric_limits<std::int64_t>::min()};
    for (std::uint32_t layer = 0; layer < view.m_layer_count; ++layer)
    {
        const WorldLayer record = view.layer(layer);
        for (std::uint32_t index = record.first_cell; index < record.first_cell + record.cell_count; ++index)
        {
            const std::size_t at = static_cast<std::size_t>(cells_at) + WORLD_CELL_BYTES * index;
            const WorldCell cell = view.cell(index);
            if (cell.layer != layer || load_little_endian<std::uint32_t>(bytes, at + 12) != 0 || cell.manifest == AssetGuid{} || !usable_bounds(cell.bounds)
                || cell.assets == 0 || cell.assets > MAXIMUM_WORLD_CELL_ASSETS || cell.instances == 0 || cell.instances > MAXIMUM_WORLD_CELL_INSTANCES)
            {
                return corrupt("a world's cell is out of range");
            }
            if (cell.coordinates.x < view.m_minimum.x || cell.coordinates.x > view.m_maximum.x || cell.coordinates.z < view.m_minimum.z
                || cell.coordinates.z > view.m_maximum.z)
            {
                return corrupt("a world's cell lies outside the world's range");
            }
            smallest = {.x = std::min(smallest.x, cell.coordinates.x), .z = std::min(smallest.z, cell.coordinates.z)};
            largest = {.x = std::max(largest.x, cell.coordinates.x), .z = std::max(largest.z, cell.coordinates.z)};
        }
    }
    if (smallest != view.m_minimum || largest != view.m_maximum)
    {
        return corrupt("a world's cell range is not its cells' range");
    }
    try
    {
        // Two cells at one place of a layer: sorted keys.
        std::vector<std::array<std::int64_t, 3>> keys;
        keys.reserve(view.m_cell_count);
        for (std::uint32_t index = 0; index < view.m_cell_count; ++index)
        {
            const WorldCell cell = view.cell(index);
            keys.push_back({std::int64_t{cell.layer}, cell.coordinates.x, cell.coordinates.z});
        }
        std::ranges::sort(keys);
        if (std::ranges::adjacent_find(keys) != keys.end())
        {
            return corrupt("a world holds two cells at one place of a layer");
        }
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::OUT_OF_MEMORY, .message = "no memory to check a world's cells"});
    }
    return view;
}

auto
WorldView::layer(std::uint32_t index) const noexcept -> WorldLayer
{
    const std::size_t at = WORLD_HEADER_BYTES + WORLD_LAYER_BYTES * index;
    const std::size_t names_at = WORLD_HEADER_BYTES + WORLD_LAYER_BYTES * m_layer_count + WORLD_CELL_BYTES * m_cell_count;
    const auto offset = load_little_endian<std::uint32_t>(m_bytes, at);
    const auto length = load_little_endian<std::uint32_t>(m_bytes, at + 4);
    const std::span<const std::byte> name = m_bytes.subspan(names_at + offset, length);
    return WorldLayer{.name = std::string_view{reinterpret_cast<const char*>(name.data()), name.size()},
                      .first_cell = load_little_endian<std::uint32_t>(m_bytes, at + 8),
                      .cell_count = load_little_endian<std::uint32_t>(m_bytes, at + 12)};
}

auto
WorldView::cell(std::uint32_t index) const noexcept -> WorldCell
{
    const std::size_t at = WORLD_HEADER_BYTES + WORLD_LAYER_BYTES * m_layer_count + WORLD_CELL_BYTES * index;
    return WorldCell{.coordinates = {.x = load_little_endian<std::int32_t>(m_bytes, at), .z = load_little_endian<std::int32_t>(m_bytes, at + 4)},
                     .layer = load_little_endian<std::uint32_t>(m_bytes, at + 8),
                     .manifest = AssetGuid{load_little_endian<std::uint64_t>(m_bytes, at + 16), load_little_endian<std::uint64_t>(m_bytes, at + 24)},
                     .bounds = load_bounds(m_bytes, at + 32),
                     .assets = load_little_endian<std::uint32_t>(m_bytes, at + 56),
                     .instances = load_little_endian<std::uint32_t>(m_bytes, at + 60)};
}

auto
WorldView::find_layer(std::string_view name) const noexcept -> std::optional<std::uint32_t>
{
    for (std::uint32_t index = 0; index < m_layer_count; ++index)
    {
        if (layer(index).name == name)
        {
            return index;
        }
    }
    return std::nullopt;
}

auto
write_world(const WorldDescription& description) -> std::expected<std::vector<std::byte>, AssetError>
{
    // Layers, their names and cells first checked as parse() would.
    const auto layer_count = static_cast<std::uint32_t>(description.layers.size());
    const auto cell_count = static_cast<std::uint32_t>(description.cells.size());
    if (!usable_cell_size(description.cell_size) || layer_count == 0 || description.layers.size() > MAXIMUM_WORLD_LAYERS || cell_count == 0
        || description.cells.size() > MAXIMUM_WORLD_CELLS)
    {
        return refused("a world's cell size, layer count or cell count is out of range");
    }
    std::vector<std::uint32_t> firsts(layer_count, 0);
    std::vector<std::uint32_t> counts(layer_count, 0);
    std::uint32_t previous_layer = 0;
    WorldCellCoordinates smallest{.x = std::numeric_limits<std::int64_t>::max(), .z = std::numeric_limits<std::int64_t>::max()};
    WorldCellCoordinates largest{.x = std::numeric_limits<std::int64_t>::min(), .z = std::numeric_limits<std::int64_t>::min()};
    for (std::uint32_t index = 0; index < cell_count; ++index)
    {
        const WorldCell& cell = description.cells[index];
        if (cell.layer >= layer_count || cell.layer < previous_layer || !storable(cell.coordinates) || cell.manifest == AssetGuid{} || !usable_bounds(cell.bounds)
            || cell.assets == 0 || cell.assets > MAXIMUM_WORLD_CELL_ASSETS || cell.instances == 0 || cell.instances > MAXIMUM_WORLD_CELL_INSTANCES)
        {
            return refused("a world's cell is out of range or out of its layer's order");
        }
        if (counts[cell.layer] == 0)
        {
            firsts[cell.layer] = index;
        }
        ++counts[cell.layer];
        previous_layer = cell.layer;
        smallest = {.x = std::min(smallest.x, cell.coordinates.x), .z = std::min(smallest.z, cell.coordinates.z)};
        largest = {.x = std::max(largest.x, cell.coordinates.x), .z = std::max(largest.z, cell.coordinates.z)};
    }
    std::string names;
    for (std::uint32_t layer = 0; layer < layer_count; ++layer)
    {
        const std::string& name = description.layers[layer];
        if (counts[layer] == 0 || name.empty() || name.size() > MAXIMUM_WORLD_LAYER_NAME_BYTES || name.find('\0') != std::string::npos
            || std::ranges::count(description.layers, name) != 1)
        {
            return refused("a world's layer has no cells or an empty, long, duplicated or NUL-holding name");
        }
    }

    // The bytes.
    std::vector<std::byte> bytes(WORLD_MAGIC.begin(), WORLD_MAGIC.end());
    append(bytes, WORLD_FORMAT_VERSION);
    append(bytes, std::uint16_t{0});
    append(bytes, description.cell_size);
    append(bytes, layer_count);
    append(bytes, cell_count);
    std::uint32_t name_bytes = 0;
    for (const std::string& name : description.layers)
    {
        name_bytes += static_cast<std::uint32_t>(name.size());
    }
    append(bytes, name_bytes);
    append(bytes, static_cast<std::int32_t>(smallest.x));
    append(bytes, static_cast<std::int32_t>(smallest.z));
    append(bytes, static_cast<std::int32_t>(largest.x));
    append(bytes, static_cast<std::int32_t>(largest.z));
    bytes.resize(WORLD_HEADER_BYTES);
    std::uint32_t name_offset = 0;
    for (std::uint32_t layer = 0; layer < layer_count; ++layer)
    {
        append(bytes, name_offset);
        append(bytes, static_cast<std::uint32_t>(description.layers[layer].size()));
        append(bytes, firsts[layer]);
        append(bytes, counts[layer]);
        name_offset += static_cast<std::uint32_t>(description.layers[layer].size());
    }
    for (const WorldCell& cell : description.cells)
    {
        append(bytes, static_cast<std::int32_t>(cell.coordinates.x));
        append(bytes, static_cast<std::int32_t>(cell.coordinates.z));
        append(bytes, cell.layer);
        append(bytes, std::uint32_t{0});
        append(bytes, cell.manifest.high());
        append(bytes, cell.manifest.low());
        append_floats(bytes, cell.bounds.minimum);
        append_floats(bytes, cell.bounds.maximum);
        append(bytes, cell.assets);
        append(bytes, cell.instances);
    }
    for (const std::string& name : description.layers)
    {
        for (const char character : name)
        {
            bytes.push_back(static_cast<std::byte>(character));
        }
    }
    if (!WorldView::parse(bytes))
    {
        return refused("a world description the reader refuses (two cells at one place of a layer)");
    }
    return bytes;
}

// ========================================================================================================== Cells

auto
WorldCellView::parse(std::span<const std::byte> bytes) noexcept -> std::expected<WorldCellView, AssetError>
{
    // The header.
    if (bytes.size() < CELL_HEADER_BYTES || !std::ranges::equal(bytes.first(4), CELL_MAGIC))
    {
        return corrupt("not a world cell (magic GCEL)");
    }
    const auto version = load_little_endian<std::uint16_t>(bytes, 4);
    if (version == 0)
    {
        return corrupt("a world cell of version 0");
    }
    if (version > WORLD_FORMAT_VERSION)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::UNSUPPORTED_VERSION, .message = "a world cell of a newer version than this build reads"});
    }
    WorldCellView view;
    view.m_coordinates = {.x = load_little_endian<std::int32_t>(bytes, 8), .z = load_little_endian<std::int32_t>(bytes, 12)};
    view.m_layer = load_little_endian<std::uint32_t>(bytes, 16);
    view.m_asset_count = load_little_endian<std::uint32_t>(bytes, 20);
    view.m_instance_count = load_little_endian<std::uint32_t>(bytes, 24);
    view.m_cell_size = load_little_endian<float>(bytes, 28);
    view.m_bounds = load_bounds(bytes, 32);
    if (load_little_endian<std::uint16_t>(bytes, 6) != 0 || load_little_endian<std::uint64_t>(bytes, 56) != 0)
    {
        return corrupt("a world cell's reserved header bytes are not zero");
    }
    if (!storable(view.m_coordinates) || view.m_layer >= MAXIMUM_WORLD_LAYERS || view.m_asset_count == 0 || view.m_asset_count > MAXIMUM_WORLD_CELL_ASSETS
        || view.m_instance_count == 0 || view.m_instance_count > MAXIMUM_WORLD_CELL_INSTANCES || !usable_cell_size(view.m_cell_size)
        || !usable_bounds(view.m_bounds))
    {
        return corrupt("a world cell's header is out of range");
    }
    if (CELL_HEADER_BYTES + CELL_ASSET_BYTES * std::uint64_t{view.m_asset_count} + CELL_INSTANCE_BYTES * std::uint64_t{view.m_instance_count} != bytes.size())
    {
        return corrupt("a world cell's size disagrees with its counts");
    }
    view.m_bytes = bytes;

    // The assets and instances.
    for (std::uint32_t index = 0; index < view.m_asset_count; ++index)
    {
        const std::size_t at = CELL_HEADER_BYTES + CELL_ASSET_BYTES * index;
        const auto flags = load_little_endian<std::uint32_t>(bytes, at + 20);
        if (view.asset(index).guid == AssetGuid{} || (flags & ~std::to_underlying(WorldCellAssetFlag::SHARED)) != 0)
        {
            return corrupt("a world cell lists a nil asset or unknown flags");
        }
    }
    for (std::uint32_t index = 0; index < view.m_instance_count; ++index)
    {
        const WorldInstance instance = view.instance(index);
        const float length = instance.rotation[0] * instance.rotation[0] + instance.rotation[1] * instance.rotation[1]
                             + instance.rotation[2] * instance.rotation[2] + instance.rotation[3] * instance.rotation[3];
        if (instance.asset >= view.m_asset_count || (instance.collision != WORLD_NO_ASSET && instance.collision >= view.m_asset_count)
            || !finite(instance.translation) || !finite(instance.rotation) || !finite(instance.scale) || std::abs(length - 1.0F) > UNIT_TOLERANCE)
        {
            return corrupt("a world cell's instance names an asset it does not list, or is not finite, or its rotation is not a unit quaternion");
        }
    }
    return view;
}

auto
WorldCellView::asset(std::uint32_t index) const noexcept -> WorldCellReference
{
    const std::size_t at = CELL_HEADER_BYTES + CELL_ASSET_BYTES * index;
    return WorldCellReference{.guid = AssetGuid{load_little_endian<std::uint64_t>(m_bytes, at), load_little_endian<std::uint64_t>(m_bytes, at + 8)},
                              .variant = load_little_endian<std::uint32_t>(m_bytes, at + 16),
                              .flags = static_cast<WorldCellAssetFlag>(load_little_endian<std::uint32_t>(m_bytes, at + 20))};
}

auto
WorldCellView::instance(std::uint32_t index) const noexcept -> WorldInstance
{
    const std::size_t at = CELL_HEADER_BYTES + CELL_ASSET_BYTES * m_asset_count + CELL_INSTANCE_BYTES * index;
    WorldInstance instance{.asset = load_little_endian<std::uint32_t>(m_bytes, at),
                           .collision = load_little_endian<std::uint32_t>(m_bytes, at + 4),
                           .translation = load_vector(m_bytes, at + 8),
                           .scale = load_vector(m_bytes, at + 36)};
    for (std::size_t component = 0; component < 4; ++component)
    {
        instance.rotation[component] = load_little_endian<float>(m_bytes, at + 20 + component * 4);
    }
    return instance;
}

auto
write_world_cell(const WorldCellDescription& description) -> std::expected<std::vector<std::byte>, AssetError>
{
    // The header, then the assets and instances; checked by the reader.
    if (description.assets.empty() || description.assets.size() > MAXIMUM_WORLD_CELL_ASSETS || description.instances.empty()
        || description.instances.size() > MAXIMUM_WORLD_CELL_INSTANCES || !storable(description.coordinates) || description.layer >= MAXIMUM_WORLD_LAYERS)
    {
        return refused("a world cell's counts, coordinates or layer are out of range");
    }
    std::vector<std::byte> bytes(CELL_MAGIC.begin(), CELL_MAGIC.end());
    append(bytes, WORLD_FORMAT_VERSION);
    append(bytes, std::uint16_t{0});
    append(bytes, static_cast<std::int32_t>(description.coordinates.x));
    append(bytes, static_cast<std::int32_t>(description.coordinates.z));
    append(bytes, description.layer);
    append(bytes, static_cast<std::uint32_t>(description.assets.size()));
    append(bytes, static_cast<std::uint32_t>(description.instances.size()));
    append(bytes, description.cell_size);
    append_floats(bytes, description.bounds.minimum);
    append_floats(bytes, description.bounds.maximum);
    append(bytes, std::uint64_t{0});
    for (const WorldCellReference& asset : description.assets)
    {
        append(bytes, asset.guid.high());
        append(bytes, asset.guid.low());
        append(bytes, asset.variant);
        append(bytes, std::to_underlying(asset.flags));
    }
    for (const WorldInstance& instance : description.instances)
    {
        append(bytes, instance.asset);
        append(bytes, instance.collision);
        append_floats(bytes, instance.translation);
        append_floats(bytes, instance.rotation);
        append_floats(bytes, instance.scale);
    }
    if (!WorldCellView::parse(bytes))
    {
        return refused("a world cell description the reader refuses");
    }
    return bytes;
}

// ========================================================================================================== Asset types

auto
WorldAsset::decode(const DecodeInput& input) -> std::expected<WorldAsset, AssetError>
{
    WorldAsset asset{};
    asset.bytes.assign(input.bytes.begin(), input.bytes.end());
    std::expected<WorldView, AssetError> view = WorldView::parse(asset.bytes);
    if (!view)
    {
        return std::unexpected(view.error());
    }
    asset.view = *view;
    return asset;
}

auto
WorldAsset::placeholder() -> WorldAsset
{
    return WorldAsset{};
}

auto
WorldCellAsset::decode(const DecodeInput& input) -> std::expected<WorldCellAsset, AssetError>
{
    WorldCellAsset asset{};
    asset.bytes.assign(input.bytes.begin(), input.bytes.end());
    std::expected<WorldCellView, AssetError> view = WorldCellView::parse(asset.bytes);
    if (!view)
    {
        return std::unexpected(view.error());
    }
    asset.view = *view;
    return asset;
}

auto
WorldCellAsset::placeholder() -> WorldCellAsset
{
    return WorldCellAsset{};
}

} // namespace gfx::assets
