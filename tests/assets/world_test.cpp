// Worlds streamed in cells (AM8.1): positions exact far from the origin (a 64-bit cell and a float offset), the world and cell
// formats written and read back, inconsistent descriptions refused, damaged bytes found or read safely; scenes cooked as
// worlds — instances in the cells of their bounds' centers, placed by their nodes' composed poses relative to the cells'
// corners, assets several cells list marked shared, cells along a Hilbert curve, every part's pack order (a cell's own assets
// after its manifest, shared ones after every cell); hierarchies, poses and GUIDs refused.
#include <gtest/gtest.h>

import std;
import gfx.core.binary;
import gfx.core.jobs;
import gfx.assets.import;

namespace
{

using namespace gfx;
using namespace gfx::assets;

constexpr float CELL = 128.0F;

// ================================================================================================= Positions

TEST(WorldPositionTest, PositionsStayExactFarFromTheOrigin)
{
    // A trillion meters out: the cells hold the distance, the offsets stay exact.
    const WorldPosition far = world_position(std::array{1.0e12 + 0.25, -3.5, -1.0e12 - 0.75}, CELL);
    EXPECT_EQ(far.cell, (std::array<std::int64_t, 3>{7'812'500'000, -1, -7'812'500'001}));
    EXPECT_EQ(far.offset, (std::array{0.25F, 124.5F, 127.25F}));
    EXPECT_EQ(world_cell(far), (WorldCellCoordinates{.x = 7'812'500'000, .z = -7'812'500'001}));

    // Moved a billion meters and back: differences exact, relative positions exact near the origin chosen.
    const WorldPosition moved = translated_position(far, std::array{1.0e9, 0.0, -2.0e9}, CELL);
    EXPECT_EQ(world_difference(moved, far, CELL), (std::array{1.0e9, 0.0, -2.0e9}));
    EXPECT_EQ(translated_position(moved, std::array{-1.0e9, 0.0, 2.0e9}, CELL), far);
    const WorldPosition near = translated_position(far, std::array{1.5, 2.0, -3.0}, CELL);
    EXPECT_EQ(relative_position(near, far, CELL), (Vector3{.x = 1.5F, .y = 2.0F, .z = -3.0F}));

    // Offsets out of the cell carry whole cells; a remainder rounding up to the cell's size is the next cell's corner.
    const WorldPosition carried = normalized_position(WorldPosition{.cell = {0, 0, 0}, .offset = {128.0F, -0.5F, 300.0F}}, CELL);
    EXPECT_EQ(carried.cell, (std::array<std::int64_t, 3>{1, -1, 2}));
    EXPECT_EQ(carried.offset, (std::array{0.0F, 127.5F, 44.0F}));
    const WorldPosition corner = world_position(std::array{-1.0e-10, 0.0, 0.0}, CELL);
    EXPECT_EQ(corner.cell[0], 0);
    EXPECT_EQ(corner.offset[0], 0.0F);
    EXPECT_EQ(world_position(WorldCellCoordinates{.x = 3, .z = -2}, std::array{-1.0F, 5.0F, 130.0F}, CELL),
              (WorldPosition{.cell = {2, 0, -1}, .offset = {127.0F, 5.0F, 2.0F}}));

    // Random places: offsets within the cell, differences from the origin within the offset's rounding.
    std::mt19937_64 random{8};
    std::uniform_real_distribution<double> meters{-1.0e7, 1.0e7};
    const WorldPosition origin{};
    for (int sample = 0; sample < 10'000; ++sample)
    {
        const std::array place{meters(random), meters(random) * 1.0e-3, meters(random)};
        const WorldPosition position = world_position(place, 64.0F);
        const std::array<double, 3> back = world_difference(position, origin, 64.0F);
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            ASSERT_GE(position.offset[axis], 0.0F);
            ASSERT_LT(position.offset[axis], 64.0F);
            ASSERT_NEAR(back[axis], place[axis], 4.0e-6) << sample;
        }
        ASSERT_EQ(normalized_position(position, 64.0F), position);
    }
}

// ================================================================================================= Formats

/// A world of two layers.
auto
test_world() -> WorldDescription
{
    const auto manifest = [](std::uint64_t value) { return AssetGuid{0x1000 + value, 0x2000 + value}; };
    return WorldDescription{.cell_size = 64.0F,
                            .layers = {"default", "interiors"},
                            .cells = {WorldCell{.coordinates = {.x = -2, .z = 5}, .layer = 0, .manifest = manifest(1),
                                                .bounds = {.minimum = {-1.0F, -2.0F, 0.0F}, .maximum = {70.0F, 30.0F, 64.0F}}, .assets = 2, .instances = 3},
                                      WorldCell{.coordinates = {.x = 4, .z = -1}, .layer = 0, .manifest = manifest(2),
                                                .bounds = {.minimum = {0.0F, 0.0F, 0.0F}, .maximum = {1.0F, 1.0F, 1.0F}}, .assets = 1, .instances = 1},
                                      WorldCell{.coordinates = {.x = 0, .z = 0}, .layer = 0, .manifest = manifest(3),
                                                .bounds = {.minimum = {5.0F, 0.0F, 5.0F}, .maximum = {6.0F, 9.0F, 6.0F}}, .assets = 4, .instances = 40},
                                      WorldCell{.coordinates = {.x = 0, .z = 0}, .layer = 1, .manifest = manifest(4),
                                                .bounds = {.minimum = {1.0F, 1.0F, 1.0F}, .maximum = {2.0F, 2.0F, 2.0F}}, .assets = 1, .instances = 2}}};
}

/// A cell's manifest.
auto
test_cell() -> WorldCellDescription
{
    return WorldCellDescription{
        .coordinates = {.x = -2, .z = 5},
        .layer = 0,
        .cell_size = 64.0F,
        .bounds = {.minimum = {-1.0F, -2.0F, 0.0F}, .maximum = {70.0F, 30.0F, 64.0F}},
        .assets = {WorldCellReference{.guid = AssetGuid{7, 8}, .variant = 0, .flags = WorldCellAssetFlag::SHARED},
                   WorldCellReference{.guid = AssetGuid{9, 10}, .variant = 2}},
        .instances = {WorldInstance{.asset = 0, .collision = 1, .translation = {1.0F, 2.0F, 3.0F}, .rotation = {0.0F, 0.6F, 0.0F, 0.8F}, .scale = {2.0F, 2.0F, 2.0F}},
                      WorldInstance{.asset = 1, .translation = {60.0F, 0.0F, 10.0F}},
                      WorldInstance{.asset = 0, .collision = WORLD_NO_ASSET, .translation = {-1.0F, 0.0F, 63.0F}, .scale = {1.0F, 3.0F, 0.5F}}}};
}

/// Every value @p view holds, read (a damaged world that was accepted must still read within its bytes).
auto
read_everything(const WorldView& view) -> std::uint64_t
{
    std::uint64_t sum = 0;
    for (std::uint32_t layer = 0; layer < view.layer_count(); ++layer)
    {
        sum += view.layer(layer).name.size() + view.layer(layer).cell_count;
    }
    for (std::uint32_t cell = 0; cell < view.cell_count(); ++cell)
    {
        const WorldCell record = view.cell(cell);
        EXPECT_LT(record.layer, view.layer_count());
        sum += record.assets + record.instances;
    }
    return sum;
}

/// Every value @p view holds, read.
auto
read_everything(const WorldCellView& view) -> std::uint64_t
{
    std::uint64_t sum = 0;
    for (std::uint32_t asset = 0; asset < view.asset_count(); ++asset)
    {
        sum += view.asset(asset).variant;
    }
    for (std::uint32_t instance = 0; instance < view.instance_count(); ++instance)
    {
        const WorldInstance record = view.instance(instance);
        EXPECT_LT(record.asset, view.asset_count());
        sum += record.asset;
    }
    return sum;
}

TEST(WorldFormatTest, WorldsAndCellsRoundTripAndDamagesAreFoundOrReadSafely)
{
    // A world of two layers and a manifest, written and read back field by field.
    const WorldDescription description = test_world();
    const std::expected<std::vector<std::byte>, AssetError> world_bytes = write_world(description);
    ASSERT_TRUE(world_bytes) << world_bytes.error().message;
    EXPECT_EQ(world_bytes->size(), 64U + 2U * 16U + 4U * 64U + 16U);
    const std::expected<WorldView, AssetError> world = WorldView::parse(*world_bytes);
    ASSERT_TRUE(world) << world.error().message;
    EXPECT_EQ(world->cell_size(), 64.0F);
    ASSERT_EQ(world->layer_count(), 2U);
    ASSERT_EQ(world->cell_count(), 4U);
    EXPECT_EQ(world->layer(0).name, "default");
    EXPECT_EQ(world->layer(0).cell_count, 3U);
    EXPECT_EQ(world->layer(1).name, "interiors");
    EXPECT_EQ(world->layer(1).first_cell, 3U);
    EXPECT_EQ(world->find_layer("interiors"), 1U);
    EXPECT_EQ(world->find_layer("roofs"), std::nullopt);
    EXPECT_EQ(world->minimum_cell(), (WorldCellCoordinates{.x = -2, .z = -1}));
    EXPECT_EQ(world->maximum_cell(), (WorldCellCoordinates{.x = 4, .z = 5}));
    for (std::uint32_t cell = 0; cell < 4; ++cell)
    {
        EXPECT_EQ(world->cell(cell), description.cells[cell]) << cell;
    }
    EXPECT_EQ(write_world(description).value(), *world_bytes) << "deterministic";

    const WorldCellDescription cell_description = test_cell();
    const std::expected<std::vector<std::byte>, AssetError> cell_bytes = write_world_cell(cell_description);
    ASSERT_TRUE(cell_bytes) << cell_bytes.error().message;
    EXPECT_EQ(cell_bytes->size(), 64U + 2U * 24U + 3U * 48U);
    const std::expected<WorldCellView, AssetError> cell = WorldCellView::parse(*cell_bytes);
    ASSERT_TRUE(cell) << cell.error().message;
    EXPECT_EQ(cell->coordinates(), cell_description.coordinates);
    EXPECT_EQ(cell->cell_size(), 64.0F);
    EXPECT_EQ(cell->bounds(), cell_description.bounds);
    ASSERT_EQ(cell->asset_count(), 2U);
    ASSERT_EQ(cell->instance_count(), 3U);
    for (std::uint32_t asset = 0; asset < 2; ++asset)
    {
        EXPECT_EQ(cell->asset(asset), cell_description.assets[asset]);
    }
    for (std::uint32_t instance = 0; instance < 3; ++instance)
    {
        EXPECT_EQ(cell->instance(instance), cell_description.instances[instance]);
    }
    EXPECT_EQ(world_cell_key("default", {.x = -2, .z = 5}), "cell/default/-2/5");

    // Inconsistent descriptions refused by the writers.
    const auto refused_world = [](auto change) {
        WorldDescription changed = test_world();
        change(changed);
        return !write_world(changed).has_value();
    };
    EXPECT_TRUE(refused_world([](WorldDescription& changed) { changed.cells[1].coordinates = changed.cells[0].coordinates; })) << "two cells at one place";
    EXPECT_FALSE(refused_world([](WorldDescription& changed) { changed.cells[3].coordinates = changed.cells[0].coordinates; })) << "one place in two layers";
    EXPECT_TRUE(refused_world([](WorldDescription& changed) { std::swap(changed.cells[2], changed.cells[3]); })) << "layers out of order";
    EXPECT_TRUE(refused_world([](WorldDescription& changed) { changed.layers[1] = "default"; })) << "two layers named alike";
    EXPECT_TRUE(refused_world([](WorldDescription& changed) { changed.layers[1].clear(); }));
    EXPECT_TRUE(refused_world([](WorldDescription& changed) { changed.layers.emplace_back("empty"); })) << "a layer without cells";
    EXPECT_TRUE(refused_world([](WorldDescription& changed) { changed.cells[0].manifest = {}; }));
    EXPECT_TRUE(refused_world([](WorldDescription& changed) { changed.cells[0].assets = 0; }));
    EXPECT_TRUE(refused_world([](WorldDescription& changed) { changed.cells[0].coordinates.x = MAXIMUM_WORLD_CELL_COORDINATE + 1; }));
    EXPECT_TRUE(refused_world([](WorldDescription& changed) { changed.cells[0].bounds.minimum[1] = 100.0F; })) << "inverted bounds";
    EXPECT_TRUE(refused_world([](WorldDescription& changed) { changed.cell_size = 0.0F; }));
    const auto refused_cell = [](auto change) {
        WorldCellDescription changed = test_cell();
        change(changed);
        return !write_world_cell(changed).has_value();
    };
    EXPECT_TRUE(refused_cell([](WorldCellDescription& changed) { changed.instances[1].asset = 2; }));
    EXPECT_TRUE(refused_cell([](WorldCellDescription& changed) { changed.instances[1].collision = 5; }));
    EXPECT_TRUE(refused_cell([](WorldCellDescription& changed) { changed.instances[0].rotation = {0.0F, 0.0F, 0.0F, 2.0F}; }));
    EXPECT_TRUE(refused_cell([](WorldCellDescription& changed) { changed.instances[0].translation[2] = std::numeric_limits<float>::quiet_NaN(); }));
    EXPECT_TRUE(refused_cell([](WorldCellDescription& changed) { changed.assets[1].guid = {}; }));
    EXPECT_TRUE(refused_cell([](WorldCellDescription& changed) { changed.instances.clear(); }));

    // Damages found: versions, sizes, reserved bytes, a header range that is not the cells', flags.
    const auto damaged_world = [&](std::size_t at, std::byte value) {
        std::vector<std::byte> bytes = *world_bytes;
        bytes[at] = value;
        return WorldView::parse(bytes);
    };
    EXPECT_EQ(damaged_world(4, std::byte{0}).error().code, AssetErrorCode::CORRUPT);
    EXPECT_EQ(damaged_world(4, std::byte{2}).error().code, AssetErrorCode::UNSUPPORTED_VERSION);
    EXPECT_FALSE(damaged_world(50, std::byte{1})) << "reserved";
    EXPECT_FALSE(damaged_world(24, std::byte{0xFD})) << "the header's range is not the cells'";
    EXPECT_FALSE(WorldView::parse(std::span{*world_bytes}.first(world_bytes->size() - 1)));
    std::vector<std::byte> longer = *world_bytes;
    longer.push_back(std::byte{0});
    EXPECT_FALSE(WorldView::parse(longer));
    std::vector<std::byte> flagged = *cell_bytes;
    store_little_endian<std::uint32_t>(flagged, 64 + 20, 2);
    EXPECT_EQ(WorldCellView::parse(flagged).error().code, AssetErrorCode::CORRUPT);
    std::vector<std::byte> newer = *cell_bytes;
    store_little_endian<std::uint16_t>(newer, 4, WORLD_FORMAT_VERSION + 1);
    EXPECT_EQ(WorldCellView::parse(newer).error().code, AssetErrorCode::UNSUPPORTED_VERSION);

    // Random damages: refused, or read within the bytes with every reference in range.
    std::mt19937_64 random{81};
    std::uint32_t accepted = 0;
    for (int round = 0; round < 3000; ++round)
    {
        std::vector<std::byte> world_copy = *world_bytes;
        std::vector<std::byte> cell_copy = *cell_bytes;
        for (std::uint64_t change = 0; change <= random() % 4; ++change)
        {
            world_copy[random() % world_copy.size()] = static_cast<std::byte>(random() & 0xFFU);
            cell_copy[random() % cell_copy.size()] = static_cast<std::byte>(random() & 0xFFU);
        }
        if (const std::expected<WorldView, AssetError> view = WorldView::parse(world_copy))
        {
            static_cast<void>(read_everything(*view));
            ++accepted;
        }
        if (const std::expected<WorldCellView, AssetError> view = WorldCellView::parse(cell_copy))
        {
            static_cast<void>(read_everything(*view));
            ++accepted;
        }
    }
    EXPECT_GT(accepted, 0U) << "some damages only change values (bounds, translations)";
}

// ================================================================================================= Cooking

/// A box of half sizes @p half around its origin (8 corners, 12 triangles).
auto
box_mesh(std::string name,
         std::array<float, 3> half) -> ImportedMeshData
{
    ImportedPrimitive primitive;
    for (std::uint32_t corner = 0; corner < 8; ++corner)
    {
        primitive.positions.push_back({(corner & 1U) != 0 ? half[0] : -half[0], (corner & 2U) != 0 ? half[1] : -half[1], (corner & 4U) != 0 ? half[2] : -half[2]});
    }
    primitive.indices = {0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 1, 5, 4, 2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5};
    return ImportedMeshData{.name = std::move(name), .primitives = {std::move(primitive)}};
}

/// A town: a building of its own in each of 3 × 3 cells of 32 m (meshes 0 to 8), two trees in each (mesh 9, shared), and a
/// tree under a turned parent far off (cell (3, 2)).
auto
town() -> ImportedScene
{
    ImportedScene scene;
    for (std::uint32_t building = 0; building < 9; ++building)
    {
        scene.meshes.push_back(box_mesh(std::format("building_{}", building), {4.0F, 6.0F + static_cast<float>(building), 3.0F}));
    }
    scene.meshes.push_back(box_mesh("tree", {0.5F, 3.0F, 0.5F}));
    scene.nodes.push_back(ImportedSceneNode{.name = "town"});
    for (std::uint32_t building = 0; building < 9; ++building)
    {
        const float x = (static_cast<float>(building % 3) - 1.0F) * 32.0F;
        const float z = (static_cast<float>(building / 3) - 1.0F) * 32.0F;
        scene.nodes.push_back(ImportedSceneNode{.name = std::format("building_{}", building), .parent = 0, .translation = {x + 10.0F, 0.0F, z + 12.0F}, .mesh = building});
        scene.nodes.push_back(ImportedSceneNode{.name = "tree", .parent = 0, .translation = {x + 25.0F, 0.0F, z + 4.0F}, .mesh = 9});
        scene.nodes.push_back(ImportedSceneNode{.name = "tree", .parent = 0, .translation = {x + 3.0F, 1.0F, z + 28.0F}, .mesh = 9});
    }
    // A turned parent: 90° about Y takes its child's +X to -Z.
    const float half = std::sqrt(0.5F);
    scene.nodes.push_back(ImportedSceneNode{.name = "square", .translation = {100.0F, 0.0F, 100.0F}, .rotation = {0.0F, half, 0.0F, half}});
    scene.nodes.push_back(ImportedSceneNode{.name = "lone tree", .parent = static_cast<std::uint32_t>(scene.nodes.size() - 1), .translation = {10.0F, 2.0F, 0.0F},
                                            .scale = {2.0F, 2.0F, 2.0F}, .mesh = 9});
    return scene;
}

TEST(WorldCookTest, InstancesLandInTheCellsOfTheirCentersAndPacksOrderEachCellsAssets)
{
    const ImporterRegistry registry = ImporterRegistry::with_builtins();
    const AssetGuid guid{0x0123456789ABCDEFULL, 0x8000000000000042ULL};
    // Made anew where changed (copying an optional holding a string trips GCC's -O3 maybe-uninitialized warning).
    const auto town_settings = [&] {
        return SceneCookSettings{.collision = PhysicsShapeKind::CONVEX_HULL, .world = SceneWorldSettings{.cell_size = 32.0F, .layer = "town"}, .guid = guid};
    };
    const SceneCookSettings settings = town_settings();
    const ImportedScene scene = town();
    const std::expected<CookedScene, ImportError> cooked = cook_scene(scene, settings, registry, {});
    ASSERT_TRUE(cooked) << cooked.error().message;
    const auto part = [&](std::string_view key) -> const CookedSceneAsset* {
        const auto found = std::ranges::find(cooked->assets, key, &CookedSceneAsset::key);
        return found == cooked->assets.end() ? nullptr : &*found;
    };
    const CookedSceneAsset* world_part = part(WORLD_KEY);
    ASSERT_NE(world_part, nullptr);
    EXPECT_EQ(world_part->type, asset_type_id<WorldAsset>());
    EXPECT_EQ(cooked->assets.back().key, WORLD_KEY);
    const std::expected<WorldView, AssetError> world = WorldView::parse(world_part->bytes);
    ASSERT_TRUE(world) << world.error().message;
    ASSERT_EQ(world->layer_count(), 1U);
    EXPECT_EQ(world->layer(0).name, "town");
    EXPECT_EQ(world->cell_size(), 32.0F);
    ASSERT_EQ(world->cell_count(), 10U);
    EXPECT_EQ(world->minimum_cell(), (WorldCellCoordinates{.x = -1, .z = -1}));
    EXPECT_EQ(world->maximum_cell(), (WorldCellCoordinates{.x = 3, .z = 2}));

    // The cells along the Hilbert curve over their range (5 × 4 → order 3).
    std::vector<std::uint64_t> curve;
    for (std::uint32_t cell = 0; cell < world->cell_count(); ++cell)
    {
        const WorldCellCoordinates coordinates = world->cell(cell).coordinates;
        curve.push_back(hilbert_index(3, static_cast<std::uint32_t>(coordinates.x + 1), static_cast<std::uint32_t>(coordinates.z + 1)));
    }
    EXPECT_TRUE(std::ranges::is_sorted(curve));

    // Each town cell: its building and two trees; the building's mesh and hull its own, the tree's shared.
    std::uint32_t town_cells = 0;
    for (std::uint32_t index = 0; index < world->cell_count(); ++index)
    {
        const WorldCell record = world->cell(index);
        const std::string key = world_cell_key("town", record.coordinates);
        EXPECT_EQ(record.manifest, derive_asset_guid(guid, key));
        const CookedSceneAsset* manifest_part = part(key);
        ASSERT_NE(manifest_part, nullptr) << key;
        EXPECT_EQ(manifest_part->type, asset_type_id<WorldCellAsset>());
        EXPECT_EQ(manifest_part->pack_order, (std::uint64_t{index} + 1) << 32U) << "after the world, cell after cell";
        const std::expected<WorldCellView, AssetError> cell = WorldCellView::parse(manifest_part->bytes);
        ASSERT_TRUE(cell) << cell.error().message;
        EXPECT_EQ(cell->coordinates(), record.coordinates);
        EXPECT_EQ(cell->bounds(), record.bounds);
        EXPECT_EQ(cell->asset_count(), record.assets);
        EXPECT_EQ(cell->instance_count(), record.instances);
        if (record.coordinates == WorldCellCoordinates{.x = 3, .z = 2})
        {
            // (100, 0, 100) + (10, 2, 0) turned → (100, 2, 90): 4 m, 2 m up and 26 m from its cell's corner (96, 0, 64).
            ASSERT_EQ(cell->instance_count(), 1U);
            const WorldInstance lone = cell->instance(0);
            EXPECT_NEAR(lone.translation[0], 4.0F, 1e-4F);
            EXPECT_NEAR(lone.translation[1], 2.0F, 1e-4F);
            EXPECT_NEAR(lone.translation[2], 26.0F, 1e-4F);
            EXPECT_NEAR(lone.rotation[1], std::sqrt(0.5F), 1e-6F);
            EXPECT_EQ(lone.scale, (std::array{2.0F, 2.0F, 2.0F}));
            EXPECT_EQ(cell->asset(lone.asset).guid, derive_asset_guid(guid, "mesh/9"));
            EXPECT_EQ(cell->asset(lone.collision).guid, derive_asset_guid(guid, "collision/9"));
            EXPECT_NEAR(cell->bounds().minimum[1], 2.0F - 6.0F, 1e-4F) << "the tree's box, doubled";
            continue;
        }
        ++town_cells;
        ASSERT_EQ(cell->instance_count(), 3U);
        ASSERT_EQ(cell->asset_count(), 4U) << "the building's mesh and hull, the tree's mesh and hull";
        const std::uint32_t building = static_cast<std::uint32_t>(record.coordinates.x + 1) + 3U * static_cast<std::uint32_t>(record.coordinates.z + 1);
        const WorldInstance first = cell->instance(0);
        EXPECT_EQ(cell->asset(first.asset), (WorldCellReference{.guid = derive_asset_guid(guid, std::format("mesh/{}", building))}));
        EXPECT_EQ(cell->asset(first.collision).flags, WorldCellAssetFlag::NONE);
        EXPECT_EQ(first.translation, (std::array{10.0F, 0.0F, 12.0F})) << "relative to the cell's corner";
        EXPECT_EQ(cell->asset(cell->instance(1).asset).flags, WorldCellAssetFlag::SHARED);
        EXPECT_EQ(cell->instance(1).asset, cell->instance(2).asset);
        EXPECT_EQ(cell->instance(2).translation, (std::array{3.0F, 1.0F, 28.0F}));

        // Pack order: the building's mesh and hull right after this manifest, before the next.
        for (const std::string& own : {std::format("mesh/{}", building), std::format("collision/{}", building)})
        {
            EXPECT_GT(part(own)->pack_order, manifest_part->pack_order) << own;
            EXPECT_LT(part(own)->pack_order, manifest_part->pack_order + (std::uint64_t{1} << 32U)) << own;
        }
    }
    EXPECT_EQ(town_cells, 9U);
    const std::uint64_t after_cells = std::uint64_t{world->cell_count() + 1} << 32U;
    EXPECT_GT(part("mesh/9")->pack_order, after_cells) << "the tree: every cell needs it";
    EXPECT_GT(part("material/default")->pack_order, after_cells) << "every mesh's material";
    EXPECT_EQ(world_part->pack_order, 0U);

    // Deterministic on any number of threads; the same without a world, with no pack order and no world part.
    ThreadJobScheduler scheduler{4};
    const std::expected<CookedScene, ImportError> again = cook_scene(scene, settings, registry, {}, &scheduler);
    ASSERT_TRUE(again);
    EXPECT_EQ(*again, *cooked);
    SceneCookSettings plain = town_settings();
    plain.world.reset();
    const std::expected<CookedScene, ImportError> without = cook_scene(scene, plain, registry, {});
    ASSERT_TRUE(without);
    EXPECT_EQ(without->assets.size(), cooked->assets.size() - 11U);
    EXPECT_TRUE(std::ranges::all_of(without->assets, [](const CookedSceneAsset& asset) { return asset.pack_order == 0; }));

    // Refused: a cycle, a missing parent, a pose that is not finite, an instance beyond the cells a world stores, no GUID, a layer
    // without a name.
    const auto refused = [&](auto change, ImportErrorCode code = ImportErrorCode::INVALID_CONTENT) {
        ImportedScene changed = town();
        SceneCookSettings changed_settings = town_settings();
        change(changed, changed_settings);
        const std::expected<CookedScene, ImportError> result = cook_scene(changed, changed_settings, registry, {});
        return !result && result.error().code == code;
    };
    EXPECT_TRUE(refused([](ImportedScene& changed, SceneCookSettings&) { changed.nodes[0].parent = 1; })) << "a cycle";
    EXPECT_TRUE(refused([](ImportedScene& changed, SceneCookSettings&) { changed.nodes[0].parent = 999; })) << "a missing parent";
    EXPECT_TRUE(refused([](ImportedScene& changed, SceneCookSettings&) { changed.nodes[1].translation[0] = std::numeric_limits<float>::infinity(); }));
    EXPECT_TRUE(refused([](ImportedScene& changed, SceneCookSettings&) { changed.nodes[1].rotation = {0.0F, 0.0F, 0.0F, 0.0F}; }));
    EXPECT_TRUE(refused([](ImportedScene& changed, SceneCookSettings&) { changed.nodes[1].translation[0] = 1.0e12F; })) << "beyond 2^30 cells of 32 m";
    EXPECT_TRUE(refused([](ImportedScene&, SceneCookSettings& changed) { changed.guid = {}; }));
    EXPECT_TRUE(refused([](ImportedScene&, SceneCookSettings& changed) { changed.world->layer.clear(); }));
    EXPECT_TRUE(refused([](ImportedScene& changed, SceneCookSettings&) {
        for (ImportedSceneNode& node : changed.nodes)
        {
            node.mesh = NO_IMPORTED_INDEX;
        }
    })) << "a world of no instance";
}

} // namespace
