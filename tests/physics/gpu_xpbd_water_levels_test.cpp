// The tiles of the GPU backend's water (docs/water-design.md A5), on each GPU of the machine with the Vulkan validation
// layers: only ground with water has tiles, as fine as shorelines, moving bodies, regions and boundaries ask, a level apart at
// most; a lake at rest keeps every bit while a body passes over it and its tiles are split and joined; dam breaks cross the
// seams between levels as their solution does, with the same water on both sides; floods give the dry ground they reach
// tiles, and none to the hills above them; ground dry for a while loses its tiles, their films counted; a pool without room
// refuses tiles and keeps the water; the same steps give the same bits.
#include "water_test.hpp"

namespace
{

using namespace gfx::physics;
using namespace gfx::tests::water;
namespace gpu = gfx::physics::gpu_xpbd;
using gfx::Vector3;
using gpu::WaterPoint;

class GpuXpbdWaterLevelsTest : public WaterTest
{
protected:
    /// 64 m x 64 m around the origin: one tile of level 3, 64 of level 0.
    static auto lake(std::string name) -> gpu::WaterDescription
    {
        return {.domain = {.minimum_x = -32.0F, .minimum_z = -32.0F, .size_x = 64.0F, .size_z = 64.0F},
                .coarsest_level = 3,
                .coarsen_delay = 0.25F,
                .still_speed = 0.0F, // (simulated whole though it rests)
                .parameters = {.manning_coefficient = 0.0F},
                .debug_name = std::move(name)};
    }

    /// A grid over that domain: 2 m deep in the middle, hills above 0 near two corners.
    static auto valley() -> gpu::Bathymetry
    {
        gpu::Bathymetry grid{.minimum_x = -33.0F, .minimum_z = -33.0F, .spacing = 0.73F, .count_x = 92, .count_z = 92};
        for (std::uint32_t z = 0; z < grid.count_z; ++z)
        {
            for (std::uint32_t x = 0; x < grid.count_x; ++x)
            {
                const float along = static_cast<float>(x + z) / 182.0F - 0.5F;
                grid.heights.push_back(-2.0F + 24.0F * along * along + 0.2F * std::sin(0.9F * static_cast<float>(x)) * std::cos(0.7F * static_cast<float>(z)));
            }
        }
        return grid;
    }
};

/// The tiles in the order of their places.
auto
sorted(std::vector<gpu::WaterTileContents> tiles) -> std::vector<gpu::WaterTileContents>
{
    std::ranges::sort(tiles, {}, [](const gpu::WaterTileContents& tile) { return std::tuple{tile.level, tile.minimum_z, tile.minimum_x}; });
    return tiles;
}

/// Checks that no two tiles overlap, and that those side by side are at most a level apart.
void
expect_balanced(const std::vector<gpu::WaterTileContents>& tiles)
{
    const auto size = [](const gpu::WaterTileContents& tile) { return tile.cell_size * static_cast<float>(WATER_TILE_CELLS); };
    for (std::size_t first = 0; first < tiles.size(); ++first)
    {
        for (std::size_t second = first + 1; second < tiles.size(); ++second)
        {
            const gpu::WaterTileContents& a = tiles[first];
            const gpu::WaterTileContents& b = tiles[second];
            const float overlap_x = std::min(a.minimum_x + size(a), b.minimum_x + size(b)) - std::max(a.minimum_x, b.minimum_x);
            const float overlap_z = std::min(a.minimum_z + size(a), b.minimum_z + size(b)) - std::max(a.minimum_z, b.minimum_z);
            EXPECT_FALSE(overlap_x > 0.0F && overlap_z > 0.0F) << "tiles overlap at " << a.minimum_x << ", " << a.minimum_z;
            if ((overlap_x == 0.0F && overlap_z > 0.0F) || (overlap_z == 0.0F && overlap_x > 0.0F))
            {
                EXPECT_LE(std::max(a.level, b.level) - std::min(a.level, b.level), 1U)
                    << "levels " << a.level << " and " << b.level << " side by side at " << a.minimum_x << ", " << a.minimum_z << " and " << b.minimum_x << ", " << b.minimum_z;
            }
        }
    }
}

/// The tile holding a point.
auto
tile_at(const std::vector<gpu::WaterTileContents>& tiles,
        float x,
        float z) -> const gpu::WaterTileContents*
{
    const auto found = std::ranges::find_if(tiles, [&](const gpu::WaterTileContents& tile) {
        const float size = tile.cell_size * static_cast<float>(WATER_TILE_CELLS);
        return x >= tile.minimum_x && x < tile.minimum_x + size && z >= tile.minimum_z && z < tile.minimum_z + size;
    });
    return found == tiles.end() ? nullptr : &*found;
}

TEST_P(GpuXpbdWaterLevelsTest, AQuietLakeKeepsEveryBitWhileItsTilesAreSplitAndJoined)
{
    // A lake between two hills: fine tiles along its shores, coarse ones in its middle, none on the hills.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, lake("quiet lake"));
    water->set_bathymetry(valley());
    water->fill({.level = 0.0F});
    simulated->step(STEP);
    const std::vector<gpu::WaterTileContents> first = sorted(water->read_tiles());
    expect_balanced(first);
    const gpu::WaterStatistics filled = water->statistics();
    EXPECT_GT(filled.level_tiles[0], 4U);
    EXPECT_GT(filled.level_tiles[1] + filled.level_tiles[2], 2U);
    EXPECT_EQ(tile_at(first, -31.0F, -31.0F), nullptr) << "a tile on the hill";
    EXPECT_EQ(filled.maximum_speed, 0.0F);
    const auto expect_at_rest = [&water](std::uint32_t step) {
        const gpu::WaterStatistics now = water->statistics();
        ASSERT_EQ(now.maximum_speed, 0.0F) << "step " << step;
        ASSERT_EQ(now.minimum_surface, 0.0F) << "step " << step;
        ASSERT_EQ(now.maximum_surface, 0.0F) << "step " << step;
        ASSERT_EQ(now.clamped_cells, 0U) << "step " << step;
        ASSERT_EQ(now.refused_tiles, 0U) << "step " << step;
    };
    for (std::uint32_t step = 0; step < 60; ++step)
    {
        simulated->step(STEP);
        ASSERT_NO_FATAL_FAILURE(expect_at_rest(step));
    }
    const std::vector<gpu::WaterTileContents> settled = sorted(water->read_tiles());
    expect_balanced(settled);

    // A body carried across it at the surface (W5 makes it push the water): the tiles ahead of it are split before it
    // arrives, and joined behind it.
    const std::unique_ptr<RigidBody> boat = simulated->create_rigid_body({.kind = BodyKind::KINEMATIC, .pose = {.position = {.x = 24.0F, .z = -24.0F}}});
    const std::unique_ptr<Collider> hull = boat->add_collider({.shape = make_shape(BoxShape{.half_extents = {.x = 1.0F, .y = 0.5F, .z = 1.0F}})});
    std::uint32_t splits = 0;
    std::uint32_t joins = 0;
    for (std::uint32_t step = 0; step < 240; ++step)
    {
        const float way = 48.0F * static_cast<float>(step + 1) / 240.0F;
        const Vector3 place{24.0F - way, 0.0F, -24.0F + way};
        boat->move_kinematic({.position = place}, STEP);
        simulated->step(STEP);
        ASSERT_NO_FATAL_FAILURE(expect_at_rest(step));
        splits += water->statistics().split_tiles;
        joins += water->statistics().joined_tiles;
        if (step >= 10 && step % 20 == 0)
        {
            const std::vector<gpu::WaterTileContents> tiles = water->read_tiles();
            expect_balanced(tiles);
            const gpu::WaterTileContents* under = tile_at(tiles, place.x, place.z);
            ASSERT_NE(under, nullptr) << "step " << step;
            EXPECT_EQ(under->level, 0U) << "step " << step;
        }
    }
    EXPECT_GT(splits, 4U);
    EXPECT_GT(joins, 4U);

    // Gone, its tiles are joined again: those from before, with the same bits.
    boat->set_pose({.position = {.y = 100.0F}});
    run(*simulated, 120);
    EXPECT_EQ(sorted(water->read_tiles()), settled);
}

TEST_P(GpuXpbdWaterLevelsTest, DamBreaksCrossSeamsAsTheirSolutionDoes)
{
    // A dam of 2 m over 1 m of still water: the shock enters a region of finer cells and leaves it, along each axis and both
    // ways. The water is the same on every line along the channel, nothing is lost, and the fine cells improve the solution.
    const Stoker solution{2.0, 1.0};
    for (const bool along_x : {true, false})
    {
        for (const float direction : {1.0F, -1.0F})
        {
            SCOPED_TRACE(std::format("along {}, toward {}", along_x ? "x" : "z", direction));
            std::array<double, 2> errors{};
            for (const bool refined : {false, true})
            {
                const std::unique_ptr<PhysicsWorld> simulated = world();
                gpu::WaterDescription description = channel(along_x);
                description.coarsest_level = 2;
                description.shoreline_level = 2;
                description.body_level = 2;
                const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, description);
                const auto along_channel = [along_x](float from, float to) { return along_x ? rectangle(from, -1.0F, to, 9.0F) : rectangle(-1.0F, from, 9.0F, to); };
                if (refined)
                {
                    (void)water->add_region({.area = direction > 0.0F ? along_channel(8.5F, 15.5F) : along_channel(-15.5F, -8.5F), .parameters = description.parameters, .level = 0});
                }
                water->fill({.level = 1.0F});
                simulated->step(STEP);
                run(*simulated, 3); // (a level a step)
                EXPECT_EQ(water->statistics().level_tiles[0] > 0, refined);
                expect_balanced(water->read_tiles());
                const double still = water->statistics().volume;
                EXPECT_EQ(water->statistics().maximum_speed, 0.0F);
                EXPECT_NEAR(still, 64.0 * 8.0, 1e-9);
                water->fill({.area = direction > 0.0F ? along_channel(-33.0F, 0.0F) : along_channel(0.0F, 33.0F), .level = 2.0F});
                const std::uint32_t steps = 180;
                for (std::uint32_t step = 0; step < steps; ++step)
                {
                    simulated->step(STEP);
                    EXPECT_NEAR(water->statistics().volume, 64.0 * 8.0 * 1.5, 1e-6 * 64.0 * 8.0 * 1.5) << "step " << step;
                }
                const double time = static_cast<double>(steps) * STEP;
                const std::vector<Cell> cells = cells_of(water->read_tiles());
                double error = 0.0;
                std::map<std::pair<float, float>, float> lines;
                for (const Cell& cell : cells)
                {
                    const float distance = along_x ? cell.x : cell.z;
                    error += std::abs(cell.depth - solution.depth(direction * distance, time)) * cell.size * cell.size;
                    EXPECT_EQ(along_x ? cell.momentum_z : cell.momentum_x, 0.0F) << "at " << cell.x << ", " << cell.z;
                    const auto [line, added] = lines.emplace(std::pair{distance, cell.size}, cell.depth);
                    EXPECT_EQ(line->second, cell.depth) << "at " << cell.x << ", " << cell.z;
                }
                errors[refined ? 1 : 0] = error / (64.0 * 8.0 * 1.5);
            }
            RecordProperty(std::format("coarse_{}_{}", along_x ? "x" : "z", direction > 0.0F ? "up" : "down"), std::to_string(errors[0]));
            RecordProperty(std::format("refined_{}_{}", along_x ? "x" : "z", direction > 0.0F ? "up" : "down"), std::to_string(errors[1]));
            std::println("dam break over still water, along {} toward {:+.0f}: error {:.3f} % on 1 m cells, {:.3f} % with a region of 0.25 m cells", along_x ? "x" : "z",
                         direction, 100.0 * errors[0], 100.0 * errors[1]);
            EXPECT_LT(errors[0], 0.02);
            EXPECT_LE(errors[1], errors[0]);
        }
    }
}

TEST_P(GpuXpbdWaterLevelsTest, WavesPassSeamsWithoutAnEcho)
{
    // A low wave in a channel of 1 m cells whose middle is made of 0.25 m ones, and in one of 0.25 m cells only: behind the
    // seams, the water is as still as without them. (The wave: 24 m long, 5 cm high, running toward +x in still water 2 m
    // deep.) And not a drop of water is made or lost: to a millionth over 3500 updates.
    std::array<float, 2> passed{};
    std::array<float, 2> behind{};
    for (const bool seams : {true, false})
    {
        const std::unique_ptr<PhysicsWorld> simulated = world();
        gpu::WaterDescription description = channel(true);
        description.domain.minimum_x = -64.0F;
        description.domain.size_x = 128.0F;
        description.coarsest_level = seams ? 2 : 0;
        description.shoreline_level = description.coarsest_level;
        description.body_level = description.coarsest_level;
        const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, description);
        if (seams)
        {
            (void)water->add_region({.area = rectangle(0.5F, -1.0F, 15.5F, 9.0F), .parameters = description.parameters, .level = 0});
        }
        water->fill({.level = 2.0F});
        run(*simulated, 4);
        const float speed = std::sqrt(GRAVITY * 2.0F);
        for (int strip = 0; strip < 24; ++strip)
        {
            // A wave running one way: u = 2 (sqrt(g h) - sqrt(g h0)).
            const float place = (static_cast<float>(strip) + 0.5F) / 24.0F;
            const float height = std::round(0.05F * std::pow(std::sin(std::numbers::pi_v<float> * place), 2.0F) * 4096.0F) / 4096.0F;
            const float from = -50.0F + static_cast<float>(strip);
            water->fill({.area = rectangle(from, -1.0F, from + 1.0F, 9.0F), .level = 2.0F + height, .velocity = {.x = 2.0F * (std::sqrt(GRAVITY * (2.0F + height)) - speed)}});
        }
        simulated->step(STEP);
        const double volume = water->statistics().volume;
        run(*simulated, static_cast<std::uint32_t>(65.0F / speed / STEP));
        for (const Cell& cell : cells_of(water->read_tiles()))
        {
            const float height = std::abs(cell.bed + cell.depth - 2.0F);
            passed[seams ? 1 : 0] = std::max(passed[seams ? 1 : 0], cell.x > 16.0F ? height : 0.0F);
            behind[seams ? 1 : 0] = std::max(behind[seams ? 1 : 0], cell.x < 8.0F ? height : 0.0F);
        }
        std::println("a wave of 5 cm {}: {:.2f} cm beyond x = 16 m, {:.4f} cm behind x = 8 m; the volume changed by {:+.2e} of itself",
                     seams ? "across two seams" : "on one level", 100.0F * passed[seams ? 1 : 0], 100.0F * behind[seams ? 1 : 0], water->statistics().volume / volume - 1.0);
        EXPECT_NEAR(water->statistics().volume, volume, 1e-6 * volume);
    }
    EXPECT_GT(passed[1], 0.9F * passed[0]);
    EXPECT_LT(behind[1], behind[0] + 0.002F * passed[0]);
}

TEST_P(GpuXpbdWaterLevelsTest, FloodsGiveTilesToTheGroundTheyReach)
{
    // A column of water collapses in the corner of a plain with a hill in its middle: the tiles follow the flood, no water
    // is lost at their edges, the hill's top gets none, and the balance holds at every step.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    gpu::WaterDescription description = lake("plain");
    description.parameters.manning_coefficient = 0.02F;
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, description);
    gpu::Bathymetry plain{.minimum_x = -32.5F, .minimum_z = -32.5F, .spacing = 0.5F, .count_x = 131, .count_z = 131};
    for (std::uint32_t z = 0; z < plain.count_z; ++z)
    {
        for (std::uint32_t x = 0; x < plain.count_x; ++x)
        {
            const float distance = std::hypot(-32.5F + 0.5F * static_cast<float>(x), -32.5F + 0.5F * static_cast<float>(z));
            plain.heights.push_back(std::max(0.0F, 8.0F - 0.5F * distance));
        }
    }
    water->set_bathymetry(plain);
    water->fill({.area = rectangle(-33.0F, -33.0F, -16.0F, -16.0F), .level = 4.0F});
    simulated->step(STEP);
    const double volume = water->statistics().volume;
    EXPECT_NEAR(volume, 16.0 * 16.0 * 4.0, 1.0);
    const std::uint32_t tiles = water->statistics().active_tiles;
    std::uint32_t activated = 0;
    double dropped = 0.0;
    for (std::uint32_t step = 0; step < 1500; ++step)
    {
        simulated->step(STEP);
        const gpu::WaterStatistics now = water->statistics();
        dropped += now.dropped_volume;
        ASSERT_NEAR(now.volume + dropped, volume, 1e-6 * volume) << "step " << step;
        ASSERT_EQ(now.non_finite_cells, 0U);
        activated += now.activated_tiles;
        if (step % 60 == 0)
        {
            expect_balanced(water->read_tiles());
        }
    }
    const std::vector<gpu::WaterTileContents> flooded = water->read_tiles();
    EXPECT_GT(activated, 10U);
    EXPECT_GT(water->statistics().active_tiles, tiles + 8);
    EXPECT_NE(tile_at(flooded, 30.0F, 30.0F), nullptr) << "the flood did not reach the far corner";
    for (const Cell& cell : cells_of(flooded))
    {
        EXPECT_TRUE(cell.depth <= 1e-3F || cell.bed < 4.5F) << "water at " << cell.x << ", " << cell.z << " on the hill";
    }
}

TEST_P(GpuXpbdWaterLevelsTest, DryGroundLosesItsTilesAndTheirFilmsAreCounted)
{
    // Water poured on a slope runs out at its foot: its tiles go, and every liter is found in the figures: what the boundary
    // took, and the films left on dropped tiles.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, lake("slope"));
    water->set_bathymetry({.minimum_x = -32.0F, .minimum_z = -32.0F, .spacing = 64.0F, .count_x = 2, .count_z = 2, .heights = {16.0F, 0.0F, 16.0F, 0.0F}});
    (void)water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_FREE, .first = {.x = 32.0F, .z = -32.0F}, .second = {.x = 32.0F, .z = 32.0F}});
    water->fill({.area = rectangle(-8.0F, -8.0F, 0.0F, 8.0F), .level = 11.0F});
    simulated->step(STEP);
    const double poured = water->statistics().volume;
    EXPECT_GT(poured, 100.0);
    double given = 0.0;
    double dropped = 0.0;
    std::uint32_t dropped_tiles = 0;
    std::uint32_t most = 0;
    for (std::uint32_t step = 0; step < 1500; ++step)
    {
        simulated->step(STEP);
        const gpu::WaterStatistics now = water->statistics();
        given += now.boundary_volume;
        dropped += now.dropped_volume;
        dropped_tiles += now.dropped_tiles;
        most = std::max(most, now.active_tiles);
    }
    const gpu::WaterStatistics last = water->statistics();
    std::println("{:.1f} m3 poured: {:.1f} ran out, {:.3f} m3 of films on {} dropped tiles, {:.3f} left on {} (of {} at most)", poured, -given, dropped, dropped_tiles, last.volume,
                 last.active_tiles, most);
    EXPECT_GT(dropped_tiles, 4U);
    EXPECT_LT(last.active_tiles, 2 * most / 3);
    EXPECT_NEAR(last.volume, poured + given - dropped, 1e-6 * poured);
}

TEST_P(GpuXpbdWaterLevelsTest, RegionsBoundariesAndShorelinesAreAsFineAsTheyAsk)
{
    // A deep lake, whole: one tile of level 3, until something asks for more.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    gpu::WaterDescription description = lake("basin");
    description.shoreline_level = 1;
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, description);
    water->fill({.level = 5.0F});
    run(*simulated, 3);
    EXPECT_EQ(water->statistics().active_tiles, 1U);
    EXPECT_EQ(water->statistics().level_tiles[3], 1U);

    const WaterRegionHandle region = water->add_region({.area = rectangle(-20.0F, -20.0F, -18.0F, -18.0F), .parameters = description.parameters, .level = 0});
    (void)water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = {.x = 32.0F, .z = 10.0F}, .second = {.x = 32.0F, .z = 12.0F}, .level = 5.0F});
    run(*simulated, 4);
    const std::vector<gpu::WaterTileContents> tiles = water->read_tiles();
    expect_balanced(tiles);
    EXPECT_EQ(tile_at(tiles, -19.0F, -19.0F)->level, 0U);
    EXPECT_EQ(tile_at(tiles, 31.0F, 11.0F)->level, 1U);
    EXPECT_GE(tile_at(tiles, 20.0F, -20.0F)->level, 2U);
    EXPECT_EQ(water->statistics().maximum_speed, 0.0F);

    // An island risen above the surface is a shoreline.
    water->set_bathymetry({.minimum_x = 10.0F, .minimum_z = -30.0F, .spacing = 2.0F, .count_x = 3, .count_z = 3, .heights = {0.0F, 0.0F, 0.0F, 0.0F, 7.0F, 0.0F, 0.0F, 0.0F, 0.0F}});
    run(*simulated, 4);
    EXPECT_EQ(tile_at(water->read_tiles(), 12.0F, -28.0F)->level, 1U);

    // The region gone, its tiles are joined.
    water->remove_region(region);
    run(*simulated, 60);
    EXPECT_GE(tile_at(water->read_tiles(), -19.0F, -19.0F)->level, 2U);
}

TEST_P(GpuXpbdWaterLevelsTest, CellsGrowWithTheDistanceToTheViewers)
{
    // A lake of 256 m x 256 m, its tiles 8 m wide at level 0, 64 m at level 3: finest around the one who sees it, a level more
    // each time the distance doubles, not one bit of its water moved while they walk through it.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    gpu::WaterDescription description = lake("seen");
    description.domain = {.minimum_x = -128.0F, .minimum_z = -128.0F, .size_x = 256.0F, .size_z = 256.0F};
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, description);
    water->fill({.level = 2.0F});
    run(*simulated, 3);
    ASSERT_EQ(water->statistics().active_tiles, 16U);

    // A level a step.
    constexpr float RADIUS = 12.0F;
    const auto look_from = [&water](float x, float z) {
        const gpu::WaterViewer viewer{.position = {.x = x, .z = z}, .radius = RADIUS};
        water->set_viewers(std::span{&viewer, 1});
    };
    look_from(-60.0F, -60.0F);
    for (std::uint32_t level = 3; level > 0; --level)
    {
        EXPECT_EQ(tile_at(water->read_tiles(), -60.0F, -60.0F)->level, level);
        run(*simulated, 1);
    }

    // As fine as its distance asks, and no finer than twice that (what the balance and its three brothers need).
    const auto expect_by_distance = [&](float x, float z) {
        const std::vector<gpu::WaterTileContents> tiles = water->read_tiles();
        expect_balanced(tiles);
        std::array<std::uint32_t, 4> found{};
        for (const gpu::WaterTileContents& tile : tiles)
        {
            const float size = tile.cell_size * static_cast<float>(WATER_TILE_CELLS);
            const float away = std::hypot(std::max({tile.minimum_x - x, x - tile.minimum_x - size, 0.0F}), std::max({tile.minimum_z - z, z - tile.minimum_z - size, 0.0F}));
            const std::uint32_t wanted = away <= RADIUS ? 0U : away <= 2.0F * RADIUS ? 1U : away <= 4.0F * RADIUS ? 2U : 3U;
            EXPECT_LE(tile.level, wanted) << "at " << tile.minimum_x << ", " << tile.minimum_z << ", " << away << " m away";
            if (tile.level < 3)
            {
                // (Some tile of the four that would be joined is as near as a tile of this level may be.)
                const float outer = 2.0F * size;
                const float low_x = -128.0F + outer * std::floor((tile.minimum_x + 128.0F) / outer);
                const float low_z = -128.0F + outer * std::floor((tile.minimum_z + 128.0F) / outer);
                const float around = std::hypot(std::max({low_x - x, x - low_x - outer, 0.0F}), std::max({low_z - z, z - low_z - outer, 0.0F}));
                EXPECT_LE(around, RADIUS * static_cast<float>(1U << tile.level) + outer) << "level " << tile.level << " at " << tile.minimum_x << ", " << tile.minimum_z;
            }
            ++found[tile.level];
        }
        for (const std::uint32_t count : found)
        {
            EXPECT_GT(count, 0U);
        }
    };
    run(*simulated, 30);
    expect_by_distance(-60.0F, -60.0F);
    const std::uint32_t settled = water->statistics().active_tiles;

    // They walk through it: fine tiles come along, and what they left is joined.
    for (std::uint32_t step = 0; step < 240; ++step)
    {
        look_from(-60.0F + 0.5F * static_cast<float>(step), -60.0F + 0.4F * static_cast<float>(step));
        run(*simulated, 1);
        const gpu::WaterStatistics now = water->statistics();
        ASSERT_EQ(now.maximum_speed, 0.0F) << "step " << step;
        ASSERT_EQ(now.volume, 256.0 * 256.0 * 2.0) << "step " << step;
    }
    run(*simulated, 40);
    expect_by_distance(-60.0F + 0.5F * 239.0F, -60.0F + 0.4F * 239.0F);
    EXPECT_LT(water->statistics().active_tiles, 2 * settled);

    // A second one asks for less far away: the nearest counts.
    const std::array both{gpu::WaterViewer{.position = {.x = 60.0F, .z = 36.0F}, .radius = RADIUS}, gpu::WaterViewer{.position = {.x = -100.0F, .z = -100.0F}, .radius = 4.0F, .level = 1}};
    water->set_viewers(both);
    run(*simulated, 60);
    const std::vector<gpu::WaterTileContents> tiles = water->read_tiles();
    expect_balanced(tiles);
    EXPECT_EQ(tile_at(tiles, -100.0F, -100.0F)->level, 1U);
    EXPECT_EQ(tile_at(tiles, 60.0F, 36.0F)->level, 0U);

    // None: the lake is whole again.
    water->set_viewers({});
    run(*simulated, 90);
    EXPECT_EQ(water->statistics().active_tiles, 16U);
}

TEST_P(GpuXpbdWaterLevelsTest, ShorelinesAndBodiesFarFromTheViewersHaveCoarserCells)
{
    // A lake between two hills, a crate afloat near each end of it. Without a viewer every shore and both crates have the finest
    // cells; seen from one end, those of the other are coarser, and there is as much water as before.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    gpu::WaterDescription description = lake("two ends");
    description.domain = {.minimum_x = -128.0F, .minimum_z = -32.0F, .size_x = 256.0F, .size_z = 64.0F};
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, description);
    water->set_bathymetry({.minimum_x = -130.0F, .minimum_z = -33.0F, .spacing = 65.0F, .count_x = 5, .count_z = 2, .heights = {6.0F, -2.0F, -2.0F, -2.0F, 6.0F, 6.0F, -2.0F, -2.0F, -2.0F, 6.0F}});
    water->fill({.level = 0.0F});
    std::array<std::unique_ptr<RigidBody>, 2> crates{};
    std::array<std::unique_ptr<Collider>, 2> hulls{};
    for (std::size_t index = 0; index < crates.size(); ++index)
    {
        crates[index] = simulated->create_rigid_body({.pose = {.position = {index == 0 ? -40.0F : 40.0F, 0.0F, 0.0F}}});
        hulls[index] = crates[index]->add_collider({.shape = make_shape(BoxShape{.half_extents = {0.4F, 0.4F, 0.4F}}), .density = 500.0F});
    }
    run(*simulated, 60);
    const auto finest_near = [&water](float from, float to) {
        std::uint32_t finest = 9;
        for (const gpu::WaterTileContents& tile : water->read_tiles())
        {
            finest = tile.minimum_x < to && tile.minimum_x + tile.cell_size * static_cast<float>(WATER_TILE_CELLS) > from ? std::min(finest, tile.level) : finest;
        }
        return finest;
    };
    constexpr float SHORE = 81.0F; ///< Where the bed is at the surface.
    EXPECT_EQ(finest_near(-SHORE, -SHORE + 1.0F), 0U);
    EXPECT_EQ(finest_near(SHORE - 1.0F, SHORE), 0U);
    EXPECT_EQ(finest_near(39.0F, 41.0F), 0U);
    const gpu::WaterStatistics before = water->statistics();

    const gpu::WaterViewer viewer{.position = {.x = -SHORE, .z = 0.0F}, .radius = 12.0F};
    water->set_viewers({&viewer, 1});
    double dropped = 0.0;
    for (std::uint32_t step = 0; step < 120; ++step)
    {
        run(*simulated, 1);
        const gpu::WaterStatistics now = water->statistics();
        dropped += now.dropped_volume;
        ASSERT_EQ(now.refused_tiles, 0U) << "step " << step;
        ASSERT_EQ(now.clamped_cells, 0U) << "step " << step;
        ASSERT_NEAR(now.volume + dropped, before.volume, 1e-6 * before.volume) << "step " << step;
    }
    const std::vector<gpu::WaterTileContents> tiles = water->read_tiles();
    expect_balanced(tiles);
    EXPECT_EQ(tile_at(tiles, -SHORE + 0.5F, 0.0F)->level, 0U);
    EXPECT_EQ(finest_near(SHORE - 1.0F, SHORE), description.far_shoreline_level);
    EXPECT_EQ(finest_near(39.0F, 41.0F), description.far_body_level);
    EXPECT_LT(water->statistics().active_tiles, 2 * before.active_tiles / 3);
    EXPECT_LT(water->statistics().maximum_speed, 0.5F) << "a shore made coarser hardly moves its water";

    // The far crate floats on its coarse cells as the near one does on fine ones.
    for (const std::unique_ptr<RigidBody>& crate : crates)
    {
        EXPECT_NEAR(crate->state().pose.position.y, 0.0F, 0.05F) << crate->state().pose.position.x;
    }
}

TEST_P(GpuXpbdWaterLevelsTest, RiversFarFromTheViewersKeepTheirDischarge)
{
    // A canal of 8 m, fed at one end and open at the other, seen from far away: its cells are half a meter wide, and what runs in
    // is what is there and what ran out.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    gpu::WaterDescription description = lake("far canal");
    description.domain = {.minimum_x = 0.0F, .minimum_z = -8.0F, .size_x = 32.0F, .size_z = 16.0F};
    description.parameters.manning_coefficient = 0.03F;
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, description);
    // (A bed of 1 in 100, banks of 45 degrees.)
    water->set_bathymetry({.minimum_x = -1.0F, .minimum_z = -8.0F, .spacing = 4.0F, .count_x = 10, .count_z = 5, .heights = [] {
        std::vector<float> heights;
        for (const float bank : {4.0F, 0.0F, 0.0F, 0.0F, 4.0F})
        {
            for (std::uint32_t x = 0; x < 10; ++x)
            {
                heights.push_back(bank - 0.04F * static_cast<float>(x));
            }
        }
        return heights;
    }()});
    const gpu::WaterViewer viewer{.position = {.x = 16.0F, .z = 400.0F}, .radius = 12.0F};
    water->set_viewers({&viewer, 1});
    constexpr float DISCHARGE = 6.0F; ///< In m3/s.
    (void)water->add_boundary({.kind = WaterBoundaryKind::INFLOW_DISCHARGE, .first = {.x = 0.0F, .z = -3.0F}, .second = {.x = 0.0F, .z = 3.0F}, .discharge = DISCHARGE});
    (void)water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_FREE, .first = {.x = 32.0F, .z = -5.0F}, .second = {.x = 32.0F, .z = 5.0F}});
    double given = 0.0;
    double dropped = 0.0;
    double last_second = 0.0;
    constexpr std::uint32_t STEPS = 2400;
    for (std::uint32_t step = 0; step < STEPS; ++step)
    {
        run(*simulated, 1);
        const gpu::WaterStatistics now = water->statistics();
        given += now.boundary_volume;
        dropped += now.dropped_volume;
        last_second += step + 60 >= STEPS ? now.boundary_volume : 0.0;
        ASSERT_EQ(now.level_tiles[0], 0U) << "step " << step;
        ASSERT_EQ(now.clamped_cells, 0U) << "step " << step;
        ASSERT_NEAR(now.volume + dropped, given, 1e-4 * DISCHARGE) << "step " << step;
    }
    EXPECT_GT(water->statistics().volume, 50.0);
    EXPECT_NEAR(last_second, 0.0, 0.05 * DISCHARGE) << "as much runs out as runs in";
    expect_balanced(water->read_tiles());
}

TEST_P(GpuXpbdWaterLevelsTest, ASplashFarAwayReachesTheViewer)
{
    // A block of 2 m falls into a pond 60 m from the one who looks. It lands in the finest cells; its wave then runs through larger
    // ones and arrives when it does through the finest ones everywhere, lower by what they cannot hold.
    constexpr float VIEWER = -50.0F;
    constexpr float SPLASH = 10.0F;
    constexpr std::uint32_t STEPS = 900; ///< (Before the first wave thrown back by a wall is there.)
    struct Arrival
    {
        float crest = 0.0F;        ///< The highest surface where the viewer is, in m,
        std::uint32_t arrived = 0; ///< and the first step it stood at half that height.
        std::uint32_t tiles = 0;   ///< In the end.
        std::uint32_t landed = 9;  ///< The level of the cells the block fell into.
    };
    const auto drop = [&](bool seen) {
        const std::unique_ptr<PhysicsWorld> simulated = world();
        gpu::WaterDescription description = lake("far splash");
        description.domain = {.minimum_x = -64.0F, .minimum_z = -32.0F, .size_x = 128.0F, .size_z = 64.0F};
        const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, description);
        water->fill({.level = 2.0F});
        if (seen)
        {
            const gpu::WaterViewer viewer{.position = {.x = VIEWER, .z = 0.0F}, .radius = 12.0F};
            water->set_viewers({&viewer, 1});
        }
        else
        {
            (void)water->add_region({.parameters = description.parameters, .level = 0});
        }
        run(*simulated, 60);
        const std::unique_ptr<RigidBody> block = simulated->create_rigid_body({.pose = {.position = {SPLASH, 4.5F, 0.0F}}});
        const std::unique_ptr<Collider> hull = block->add_collider({.shape = make_shape(BoxShape{.half_extents = {1.0F, 1.0F, 1.0F}}), .density = 700.0F});
        Arrival arrival{};
        std::vector<float> heights;
        for (std::uint32_t step = 0; step < STEPS; ++step)
        {
            const gpu::WaterSampleTicket ticket = water->request_samples(std::array{WaterPoint{.x = VIEWER, .z = 0.0F}, WaterPoint{.x = SPLASH, .z = 0.0F}});
            run(*simulated, 1);
            const std::optional<std::vector<gpu::WaterSample>> found = water->samples(ticket);
            heights.push_back(found ? found->front().surface - 2.0F : 0.0F);
            if (arrival.landed == 9 && found && block->state().pose.position.y < 3.0F)
            {
                arrival.landed = found->back().level;
            }
        }
        arrival.crest = std::ranges::max(heights);
        arrival.arrived = static_cast<std::uint32_t>(std::ranges::find_if(heights, [&](float height) { return height >= 0.5F * arrival.crest; }) - heights.begin());
        arrival.tiles = water->statistics().active_tiles;
        EXPECT_NEAR(water->statistics().volume, 128.0 * 64.0 * 2.0, 1e-6 * 128.0 * 64.0 * 2.0);
        std::println("{}: a crest of {:.1f} mm, there after {:.2f} s; {} tiles", seen ? "cells by the distance" : "the finest cells everywhere", 1000.0F * arrival.crest,
                     static_cast<float>(arrival.arrived) * STEP, arrival.tiles);
        return arrival;
    };
    const Arrival finest = drop(false);
    const Arrival seen = drop(true);
    EXPECT_EQ(seen.landed, 0U);
    EXPECT_NEAR(static_cast<float>(seen.arrived) * STEP, static_cast<float>(finest.arrived) * STEP, 0.3F);
    EXPECT_GT(seen.crest, 0.45F * finest.crest);
    EXPECT_LE(seen.crest, 1.01F * finest.crest);
    EXPECT_LT(seen.tiles, finest.tiles / 2);
}

TEST_P(GpuXpbdWaterLevelsTest, ViewersGiveNoTilesToDryGround)
{
    // A pond on the left half, dry ground on the right: who stands there asks for nothing.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, lake("pond"));
    water->set_bathymetry({.minimum_x = -33.0F, .minimum_z = -33.0F, .spacing = 33.0F, .count_x = 3, .count_z = 3, .heights = {-3.0F, 3.0F, 3.0F, -3.0F, 3.0F, 3.0F, -3.0F, 3.0F, 3.0F}});
    water->fill({.level = -1.0F});
    run(*simulated, 60);
    const std::uint32_t before = water->statistics().active_tiles;
    const gpu::WaterViewer dry{.position = {.x = 24.0F, .z = 0.0F}, .radius = 4.0F};
    water->set_viewers({&dry, 1});
    run(*simulated, 60);
    EXPECT_LE(water->statistics().active_tiles, before);
    EXPECT_EQ(tile_at(water->read_tiles(), 24.0F, 0.0F), nullptr);
}

TEST_P(GpuXpbdWaterLevelsTest, APoolWithoutRoomRefusesTilesAndKeepsTheWater)
{
    // Room for 16 tiles where a fine region asks for 64: what fits is split, the rest refused; nothing moves in the lake.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    gpu::WaterDescription description = lake("full pool");
    description.maximum_tiles = 16;
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, description);
    water->fill({.level = 2.0F});
    simulated->step(STEP);
    (void)water->add_region({.parameters = description.parameters, .level = 0});
    std::uint32_t refused = 0;
    for (std::uint32_t step = 0; step < 20; ++step)
    {
        simulated->step(STEP);
        const gpu::WaterStatistics now = water->statistics();
        refused += now.refused_tiles;
        ASSERT_LE(now.active_tiles, 16U);
        ASSERT_EQ(now.maximum_speed, 0.0F);
        ASSERT_EQ(now.volume, 64.0 * 64.0 * 2.0);
    }
    EXPECT_GT(refused, 0U);
    EXPECT_GT(water->statistics().active_tiles, 8U);
    expect_balanced(water->read_tiles());
}

TEST_P(GpuXpbdWaterLevelsTest, TheSameStepsGiveTheSameTilesAndBits)
{
    // A column collapses in a valley while a body crosses it: every step's figures and the last one's bits, twice; and the
    // valley keeps its water while its tiles come and go.
    std::array<std::vector<gpu::WaterStatistics>, 2> figures;
    std::array<std::vector<gpu::WaterTileContents>, 2> tiles;
    for (std::size_t round = 0; round < 2; ++round)
    {
        const std::unique_ptr<PhysicsWorld> simulated = world();
        const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, lake("splash"));
        water->set_bathymetry(valley());
        water->fill({.level = -0.5F});
        water->fill({.area = rectangle(-4.0F, -4.0F, 4.0F, 4.0F), .level = 1.5F});
        const std::unique_ptr<RigidBody> boat =
            simulated->create_rigid_body({.kind = BodyKind::KINEMATIC, .pose = {.position = {.x = 20.0F, .y = -0.5F, .z = -20.0F}}, .linear_velocity = {.x = -8.0F, .z = 8.0F}});
        const std::unique_ptr<Collider> hull = boat->add_collider({.shape = make_shape(BoxShape{.half_extents = {.x = 1.0F, .y = 0.5F, .z = 1.0F}})});
        std::uint32_t changes = 0;
        for (std::uint32_t step = 0; step < 300; ++step)
        {
            simulated->step(STEP);
            gpu::WaterStatistics now = water->statistics();
            changes += now.split_tiles + now.joined_tiles;
            figures[round].push_back(now);
            ASSERT_EQ(now.clamped_cells, 0U) << "step " << step;
        }
        EXPECT_GT(changes, 10U);
        tiles[round] = water->read_tiles();
        expect_balanced(tiles[round]);
        double dropped = 0.0;
        for (const gpu::WaterStatistics& step : figures[round])
        {
            dropped += step.dropped_volume;
        }
        EXPECT_NEAR(figures[round].back().volume + dropped, figures[round].front().volume, 1e-6 * figures[round].front().volume);
    }
    EXPECT_EQ(tiles[0], tiles[1]);
    for (std::size_t step = 0; step < figures[0].size(); ++step)
    {
        EXPECT_EQ(figures[0][step].volume, figures[1][step].volume) << "step " << step;
        EXPECT_EQ(figures[0][step].active_tiles, figures[1][step].active_tiles) << "step " << step;
        EXPECT_EQ(figures[0][step].maximum_speed, figures[1][step].maximum_speed) << "step " << step;
    }
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         GpuXpbdWaterLevelsTest,
                         testing::ValuesIn(physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& parameter) { return "Device" + std::to_string(parameter.param); });

} // namespace
