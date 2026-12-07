// World cooking (cook_scene() with SceneCookSettings::world): the scene's instances placed in the cells of a grid, a manifest per
// cell and the world listing the cells; every part's pack order — cells along a Hilbert curve, each cell's manifest followed by
// the assets only it needs, the assets several cells need after every cell.
module gfx.assets.import;

import std;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

using Vector = std::array<double, 3>;
using Rotation = std::array<double, 4>; // x, y, z, w

/// A node's pose: scale, then rotation, then translation.
struct Pose
{
    Vector translation{};
    Rotation rotation{0.0, 0.0, 0.0, 1.0};
    Vector scale{1.0, 1.0, 1.0};
};

/// An instance placed in the world (before it joins its cell).
struct Placed
{
    std::uint32_t asset = 0;                  ///< The part it draws.
    std::uint32_t collision = WORLD_NO_ASSET; ///< The part of its collision shape, or none.
    Pose pose{};                              ///< In the world.
    Vector minimum{};                         ///< Its bounds in the world.
    Vector maximum{};
};

/// A cell being built.
struct CellDraft
{
    WorldCellCoordinates coordinates{};
    std::vector<Placed> instances{};
    std::uint64_t curve = 0; ///< Its position along the Hilbert curve.
};

/// @p first × @p second (Hamilton).
[[nodiscard]] auto
multiply(const Rotation& first,
         const Rotation& second) noexcept -> Rotation
{
    return {first[3] * second[0] + first[0] * second[3] + first[1] * second[2] - first[2] * second[1],
            first[3] * second[1] - first[0] * second[2] + first[1] * second[3] + first[2] * second[0],
            first[3] * second[2] + first[0] * second[1] - first[1] * second[0] + first[2] * second[3],
            first[3] * second[3] - first[0] * second[0] - first[1] * second[1] - first[2] * second[2]};
}

/// @p vector turned by @p rotation (a unit quaternion).
[[nodiscard]] auto
rotate(const Rotation& rotation,
       const Vector& vector) noexcept -> Vector
{
    // v + w t + q × t with t = 2 q × v.
    const Vector twice{2.0 * (rotation[1] * vector[2] - rotation[2] * vector[1]), 2.0 * (rotation[2] * vector[0] - rotation[0] * vector[2]),
                       2.0 * (rotation[0] * vector[1] - rotation[1] * vector[0])};
    return {vector[0] + rotation[3] * twice[0] + (rotation[1] * twice[2] - rotation[2] * twice[1]),
            vector[1] + rotation[3] * twice[1] + (rotation[2] * twice[0] - rotation[0] * twice[2]),
            vector[2] + rotation[3] * twice[2] + (rotation[0] * twice[1] - rotation[1] * twice[0])};
}

/// @p rotation made a unit quaternion (std::nullopt when it has no length or is not finite).
[[nodiscard]] auto
normalized(const Rotation& rotation) noexcept -> std::optional<Rotation>
{
    const double length = std::sqrt(rotation[0] * rotation[0] + rotation[1] * rotation[1] + rotation[2] * rotation[2] + rotation[3] * rotation[3]);
    if (!std::isfinite(length) || length <= 0.0)
    {
        return std::nullopt;
    }
    return Rotation{rotation[0] / length, rotation[1] / length, rotation[2] / length, rotation[3] / length};
}

/// @p point (in the space @p pose is relative to) placed by @p pose.
[[nodiscard]] auto
transform(const Pose& pose,
          const Vector& point) noexcept -> Vector
{
    const Vector rotated = rotate(pose.rotation, Vector{pose.scale[0] * point[0], pose.scale[1] * point[1], pose.scale[2] * point[2]});
    return {pose.translation[0] + rotated[0], pose.translation[1] + rotated[1], pose.translation[2] + rotated[2]};
}

/// @p local placed under @p parent: exact for uniform scales or axis-aligned children, a lossy scale otherwise (a parent's
/// non-uniform scale under a rotated child would shear, which a pose cannot hold).
[[nodiscard]] auto
compose(const Pose& parent,
        const Pose& local) noexcept -> Pose
{
    Pose pose;
    pose.translation = transform(parent, local.translation);
    pose.rotation = normalized(multiply(parent.rotation, local.rotation)).value_or(Rotation{0.0, 0.0, 0.0, 1.0});
    pose.scale = {parent.scale[0] * local.scale[0], parent.scale[1] * local.scale[1], parent.scale[2] * local.scale[2]};
    return pose;
}

/// Every node's pose in the world: INVALID_CONTENT for a cycle, a missing parent, a rotation that is not a quaternion or values
/// that are not finite.
[[nodiscard]] auto
world_poses(const ImportedScene& scene) -> std::expected<std::vector<Pose>, ImportError>
{
    const auto count = static_cast<std::uint32_t>(scene.nodes.size());
    std::vector<Pose> poses(count);
    std::vector<std::uint8_t> state(count, 0); // 0 unplaced, 1 on the current chain, 2 placed
    std::vector<std::uint32_t> chain;
    for (std::uint32_t node = 0; node < count; ++node)
    {
        // Up to a placed node (or a root), then placed from the top down.
        chain.clear();
        for (std::uint32_t at = node; at != NO_IMPORTED_INDEX && (at >= count || state[at] != 2); at = scene.nodes[at].parent)
        {
            if (at >= count || state[at] == 1)
            {
                return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("node {}'s hierarchy names a missing parent or has a cycle", node));
            }
            state[at] = 1;
            chain.push_back(at);
        }
        for (const std::uint32_t at : std::views::reverse(chain))
        {
            const ImportedSceneNode& source = scene.nodes[at];
            const std::optional<Rotation> rotation =
                normalized(Rotation{source.rotation[0], source.rotation[1], source.rotation[2], source.rotation[3]});
            const bool finite = std::ranges::all_of(source.translation, [](float value) { return std::isfinite(value); })
                                && std::ranges::all_of(source.scale, [](float value) { return std::isfinite(value); });
            if (!rotation || !finite)
            {
                return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("node '{}' has a pose that is not finite or a rotation without length", source.name));
            }
            const Pose local{.translation = {source.translation[0], source.translation[1], source.translation[2]},
                             .rotation = *rotation,
                             .scale = {source.scale[0], source.scale[1], source.scale[2]}};
            poses[at] = source.parent == NO_IMPORTED_INDEX ? local : compose(poses[source.parent], local);
            state[at] = 2;
        }
    }
    return poses;
}

/// The bounds of every mesh's positions (a mesh without positions: a point at its origin).
[[nodiscard]] auto
mesh_bounds(const ImportedScene& scene) -> std::vector<std::pair<Vector, Vector>>
{
    std::vector<std::pair<Vector, Vector>> bounds;
    bounds.reserve(scene.meshes.size());
    for (const ImportedMeshData& mesh : scene.meshes)
    {
        Vector minimum{std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()};
        Vector maximum{-minimum[0], -minimum[1], -minimum[2]};
        for (const ImportedPrimitive& primitive : mesh.primitives)
        {
            for (const std::array<float, 3>& position : primitive.positions)
            {
                for (std::size_t axis = 0; axis < 3; ++axis)
                {
                    minimum[axis] = std::min(minimum[axis], static_cast<double>(position[axis]));
                    maximum[axis] = std::max(maximum[axis], static_cast<double>(position[axis]));
                }
            }
        }
        if (!(minimum[0] <= maximum[0]))
        {
            minimum = {};
            maximum = {};
        }
        bounds.emplace_back(minimum, maximum);
    }
    return bounds;
}

/// The largest float not above @p value.
[[nodiscard]] auto
lower_float(double value) noexcept -> float
{
    auto rounded = static_cast<float>(value);
    return static_cast<double>(rounded) > value ? std::nextafter(rounded, -std::numeric_limits<float>::infinity()) : rounded;
}

/// The smallest float not below @p value.
[[nodiscard]] auto
upper_float(double value) noexcept -> float
{
    auto rounded = static_cast<float>(value);
    return static_cast<double>(rounded) < value ? std::nextafter(rounded, std::numeric_limits<float>::infinity()) : rounded;
}

} // namespace

auto
cook_scene_world(const ImportedScene& scene,
                 const SceneCookSettings& settings,
                 CookedScene& cooked) -> std::expected<void, ImportError>
{
    if (!settings.world)
    {
        return {};
    }
    const SceneWorldSettings& world = *settings.world;
    if (!std::isfinite(world.cell_size) || world.cell_size <= 0.0F || world.layer.empty() || world.layer.size() > MAXIMUM_WORLD_LAYER_NAME_BYTES
        || world.layer.find('\0') != std::string::npos)
    {
        return import_failure(ImportErrorCode::INVALID_CONTENT, "a world's cell size must be a positive number and its layer a name of 1 to 255 bytes");
    }
    if (settings.guid == AssetGuid{})
    {
        return import_failure(ImportErrorCode::INVALID_CONTENT, "a world needs the scene's GUID (SceneCookSettings::guid): its cells' GUIDs derive from it");
    }
    const double size = world.cell_size;

    // The parts by key; each mesh's instances draw "mesh/<index>" or "geometry/<index>", collide with "collision/<index>".
    std::map<std::string, std::uint32_t, std::less<>> parts;
    for (std::uint32_t index = 0; index < cooked.assets.size(); ++index)
    {
        parts.emplace(cooked.assets[index].key, index);
    }
    const auto part = [&](std::string_view key) -> std::optional<std::uint32_t>
    {
        const auto found = parts.find(key);
        return found == parts.end() ? std::nullopt : std::optional{found->second};
    };

    // Every node carrying a mesh placed in the cell of its bounds' center.
    const std::expected<std::vector<Pose>, ImportError> poses = world_poses(scene);
    if (!poses)
    {
        return std::unexpected(poses.error());
    }
    const std::vector<std::pair<Vector, Vector>> bounds = mesh_bounds(scene);
    std::map<std::pair<std::int64_t, std::int64_t>, CellDraft> drafts;
    for (std::uint32_t node = 0; node < scene.nodes.size(); ++node)
    {
        const std::uint32_t mesh = scene.nodes[node].mesh;
        if (mesh == NO_IMPORTED_INDEX)
        {
            continue;
        }
        if (mesh >= scene.meshes.size())
        {
            return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("node '{}' names a missing mesh", scene.nodes[node].name));
        }
        const std::optional<std::uint32_t> drawn = part(std::format("mesh/{}", mesh)).or_else([&] { return part(std::format("geometry/{}", mesh)); });
        if (!drawn)
        {
            return import_failure(ImportErrorCode::INTERNAL, std::format("mesh {} was not cooked", mesh));
        }
        Placed placed{.asset = *drawn, .collision = part(std::format("collision/{}", mesh)).value_or(WORLD_NO_ASSET), .pose = (*poses)[node]};
        placed.minimum = {std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()};
        placed.maximum = {-placed.minimum[0], -placed.minimum[1], -placed.minimum[2]};
        for (std::uint32_t corner = 0; corner < 8; ++corner)
        {
            const auto& [low, high] = bounds[mesh];
            const Vector point = transform(placed.pose, Vector{(corner & 1U) != 0 ? high[0] : low[0], (corner & 2U) != 0 ? high[1] : low[1],
                                                               (corner & 4U) != 0 ? high[2] : low[2]});
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                placed.minimum[axis] = std::min(placed.minimum[axis], point[axis]);
                placed.maximum[axis] = std::max(placed.maximum[axis], point[axis]);
            }
        }
        const double center_x = std::floor((placed.minimum[0] + placed.maximum[0]) * 0.5 / size);
        const double center_z = std::floor((placed.minimum[2] + placed.maximum[2]) * 0.5 / size);
        const auto limit = static_cast<double>(MAXIMUM_WORLD_CELL_COORDINATE);
        if (!(std::abs(center_x) <= limit) || !(std::abs(center_z) <= limit) || !std::isfinite(placed.minimum[1]) || !std::isfinite(placed.maximum[1]))
        {
            return import_failure(ImportErrorCode::INVALID_CONTENT,
                                  std::format("node '{}' lies beyond the cells a world can store (or its bounds are not finite)", scene.nodes[node].name));
        }
        const std::pair key{static_cast<std::int64_t>(center_x), static_cast<std::int64_t>(center_z)};
        CellDraft& draft = drafts[key];
        draft.coordinates = {.x = key.first, .z = key.second};
        draft.instances.push_back(placed);
        if (draft.instances.size() > MAXIMUM_WORLD_CELL_INSTANCES)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, std::format("cell ({}, {}) holds more than {} instances", key.first, key.second,
                                                                               MAXIMUM_WORLD_CELL_INSTANCES));
        }
    }
    if (drafts.empty() || drafts.size() > MAXIMUM_WORLD_CELLS)
    {
        return import_failure(drafts.empty() ? ImportErrorCode::INVALID_CONTENT : ImportErrorCode::LIMIT_EXCEEDED,
                              std::format("a world needs 1 to {} cells; the scene's instances fall in {}", MAXIMUM_WORLD_CELLS, drafts.size()));
    }

    // The cells along a Hilbert curve over their range (ties impossible: one cell per place).
    std::int64_t minimum_x = std::numeric_limits<std::int64_t>::max();
    std::int64_t minimum_z = std::numeric_limits<std::int64_t>::max();
    std::int64_t maximum_x = std::numeric_limits<std::int64_t>::min();
    std::int64_t maximum_z = std::numeric_limits<std::int64_t>::min();
    for (const auto& [key, draft] : drafts)
    {
        minimum_x = std::min(minimum_x, key.first);
        minimum_z = std::min(minimum_z, key.second);
        maximum_x = std::max(maximum_x, key.first);
        maximum_z = std::max(maximum_z, key.second);
    }
    const auto extent = static_cast<std::uint64_t>(std::max(maximum_x - minimum_x, maximum_z - minimum_z)) + 1;
    const auto order = static_cast<std::uint32_t>(std::bit_width(extent - 1));
    std::vector<CellDraft*> cells;
    for (auto& [key, draft] : drafts)
    {
        draft.curve = hilbert_index(order, static_cast<std::uint32_t>(key.first - minimum_x), static_cast<std::uint32_t>(key.second - minimum_z));
        cells.push_back(&draft);
    }
    std::ranges::sort(cells, {}, &CellDraft::curve);

    // Which cells list each part (shared when several do), then the manifests.
    std::vector<std::uint32_t> listing_cells(cooked.assets.size(), 0);
    std::vector<std::vector<std::uint32_t>> listed(cells.size());
    for (std::size_t rank = 0; rank < cells.size(); ++rank)
    {
        for (const Placed& placed : cells[rank]->instances)
        {
            for (const std::uint32_t asset : {placed.asset, placed.collision})
            {
                if (asset != WORLD_NO_ASSET && std::ranges::find(listed[rank], asset) == listed[rank].end())
                {
                    listed[rank].push_back(asset);
                    ++listing_cells[asset];
                }
            }
        }
        if (listed[rank].size() > MAXIMUM_WORLD_CELL_ASSETS)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, std::format("a cell lists more than {} assets", MAXIMUM_WORLD_CELL_ASSETS));
        }
    }
    const auto guid_of = [&](std::uint32_t asset) { return derive_asset_guid(settings.guid, cooked.assets[asset].key); };
    WorldDescription description{.cell_size = world.cell_size, .layers = {world.layer}};
    std::vector<CookedSceneAsset> manifests;
    for (std::size_t rank = 0; rank < cells.size(); ++rank)
    {
        const CellDraft& draft = *cells[rank];
        const Vector corner{static_cast<double>(draft.coordinates.x) * size, 0.0, static_cast<double>(draft.coordinates.z) * size};
        WorldCellDescription cell{.coordinates = draft.coordinates, .layer = 0, .cell_size = world.cell_size};
        for (const std::uint32_t asset : listed[rank])
        {
            cell.assets.push_back(WorldCellReference{.guid = guid_of(asset), .variant = 0,
                                                     .flags = listing_cells[asset] > 1 ? WorldCellAssetFlag::SHARED : WorldCellAssetFlag::NONE});
        }
        Vector minimum{std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()};
        Vector maximum{-minimum[0], -minimum[1], -minimum[2]};
        for (const Placed& placed : draft.instances)
        {
            const auto index_of = [&](std::uint32_t asset) {
                return asset == WORLD_NO_ASSET ? WORLD_NO_ASSET : static_cast<std::uint32_t>(std::ranges::find(listed[rank], asset) - listed[rank].begin());
            };
            WorldInstance instance{.asset = index_of(placed.asset), .collision = index_of(placed.collision)};
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                instance.translation[axis] = static_cast<float>(placed.pose.translation[axis] - corner[axis]);
                instance.scale[axis] = static_cast<float>(placed.pose.scale[axis]);
                minimum[axis] = std::min(minimum[axis], placed.minimum[axis] - corner[axis]);
                maximum[axis] = std::max(maximum[axis], placed.maximum[axis] - corner[axis]);
            }
            for (std::size_t component = 0; component < 4; ++component)
            {
                instance.rotation[component] = static_cast<float>(placed.pose.rotation[component]);
            }
            cell.instances.push_back(instance);
        }
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            cell.bounds.minimum[axis] = lower_float(minimum[axis]);
            cell.bounds.maximum[axis] = upper_float(maximum[axis]);
        }
        std::expected<std::vector<std::byte>, AssetError> bytes = write_world_cell(cell);
        if (!bytes)
        {
            return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("cell ({}, {}): {}", draft.coordinates.x, draft.coordinates.z, bytes.error().message));
        }
        const std::string key = world_cell_key(world.layer, draft.coordinates);
        description.cells.push_back(WorldCell{.coordinates = draft.coordinates,
                                              .layer = 0,
                                              .manifest = derive_asset_guid(settings.guid, key),
                                              .bounds = cell.bounds,
                                              .assets = static_cast<std::uint32_t>(cell.assets.size()),
                                              .instances = static_cast<std::uint32_t>(cell.instances.size())});
        manifests.push_back(CookedSceneAsset{.key = key, .type = asset_type_id<WorldCellAsset>(), .bytes = std::move(*bytes),
                                             .pack_order = std::uint64_t{rank + 1} << 32U});
    }
    std::expected<std::vector<std::byte>, AssetError> world_bytes = write_world(description);
    if (!world_bytes)
    {
        return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("the world: {}", world_bytes.error().message));
    }

    // Pack orders: what each cell needs (its listed assets, their dependencies, a virtualized geometry's page data) after its
    // manifest when only that cell needs it, after every cell when several do; what no cell needs last.
    constexpr std::uint32_t UNUSED = 0xFFFFFFFFU;
    std::vector<std::uint32_t> first_cell(cooked.assets.size(), UNUSED);
    std::vector<std::uint32_t> needing_cells(cooked.assets.size(), 0);
    std::vector<std::uint32_t> position(cooked.assets.size(), 0);
    std::vector<std::uint32_t> visited_by(cooked.assets.size(), UNUSED);
    std::vector<std::uint32_t> shared_position(cooked.assets.size(), 0);
    std::uint32_t shared_count = 0;
    std::vector<std::uint32_t> stack;
    for (std::uint32_t rank = 0; rank < cells.size(); ++rank)
    {
        std::uint32_t count = 0;
        for (const std::uint32_t root : listed[rank])
        {
            stack.assign(1, root);
            while (!stack.empty())
            {
                const std::uint32_t asset = stack.back();
                stack.pop_back();
                if (visited_by[asset] == rank)
                {
                    continue;
                }
                visited_by[asset] = rank;
                if (needing_cells[asset]++ == 0)
                {
                    first_cell[asset] = rank;
                    position[asset] = ++count;
                }
                else if (needing_cells[asset] == 2)
                {
                    shared_position[asset] = ++shared_count;
                }
                // Dependencies, then the page data, visited in their order (pushed last to first).
                if (const std::optional<std::uint32_t> pages = part(cooked.assets[asset].key + "/pages"))
                {
                    stack.push_back(*pages);
                }
                for (const std::uint32_t dependency : std::views::reverse(cooked.assets[asset].dependencies))
                {
                    stack.push_back(dependency);
                }
            }
        }
    }
    const std::uint64_t shared_order = (std::uint64_t{cells.size()} + 1) << 32U;
    for (std::uint32_t asset = 0; asset < cooked.assets.size(); ++asset)
    {
        cooked.assets[asset].pack_order = needing_cells[asset] == 0   ? std::numeric_limits<std::uint64_t>::max()
                                          : needing_cells[asset] == 1 ? ((std::uint64_t{first_cell[asset]} + 1) << 32U) | position[asset]
                                                                      : shared_order | shared_position[asset];
    }
    for (CookedSceneAsset& manifest : manifests)
    {
        cooked.assets.push_back(std::move(manifest));
    }
    cooked.assets.push_back(CookedSceneAsset{.key = std::string{WORLD_KEY}, .name = world.layer, .type = asset_type_id<WorldAsset>(), .bytes = std::move(*world_bytes),
                                             .pack_order = 0});
    return {};
}

} // namespace gfx::assets
