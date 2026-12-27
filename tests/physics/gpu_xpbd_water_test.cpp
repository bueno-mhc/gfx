// The GPU backend's water (docs/water-design.md), on each GPU of the machine with the Vulkan validation layers: a lake
// over a bumpy bed with dry islands stays at rest to the last bit, dam breaks follow Ritter's (dry bed) and Stoker's (wet
// bed) solutions along both axes, a closed basin keeps its water, a square column collapses symmetrically, the same steps
// give the same bits, steps whose water outruns its updates are run again with more, beds and fills land where they are
// described, bodies move as without it, and what cannot be simulated is refused; rivers reach the uniform flow of their
// slope, follow their flow maps, regions have their own wind, springs and drains change the volume by what they say, waves
// leave through a sponge, weirs pass their discharge, domains may end inside a tile.
#include "water_test.hpp"

namespace
{

using namespace gfx::physics;
using namespace gfx::tests::water;
namespace gpu = gfx::physics::gpu_xpbd;
using gpu::WaterPoint;

class GpuXpbdWaterTest : public WaterTest
{
};

/// A dam break's depths against a solution: the sum of the errors over the solution's volume, and how far the front (the
/// last cell deeper than @p front_depth) is from the solution's, in cells.
struct DamBreakError
{
    double relative = 0.0;
    double front_cells = 0.0;
};

template<class Solution>
auto
dam_break_error(const std::vector<Cell>& cells,
                bool along_x,
                double front_depth,
                const Solution& solution) -> DamBreakError
{
    double error = 0.0;
    double total = 0.0;
    double front = -1e9;
    double expected_front = -1e9;
    for (const Cell& cell : cells)
    {
        const double distance = along_x ? cell.x : cell.z;
        const double expected = solution(distance);
        error += std::abs(cell.depth - expected);
        total += expected;
        if (cell.depth > front_depth)
        {
            front = std::max(front, distance);
        }
        if (expected > front_depth)
        {
            expected_front = std::max(expected_front, distance);
        }
    }
    return {.relative = error / total, .front_cells = std::abs(front - expected_front) / cells.front().size};
}

TEST_P(GpuXpbdWaterTest, ALakeOverABumpyBedStaysAtRestToTheLastBit)
{
    // Hills, some above the water (dry islands), under a lake of 3 m.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water = gpu::create_water(
        *simulated, {.domain = {.minimum_x = -8.0F, .minimum_z = -8.0F, .size_x = 16.0F, .size_z = 16.0F}, .coarsest_level = 0, .still_speed = 0.0F, .debug_name = "lake"});
    gpu::Bathymetry hills{.minimum_x = -9.0F, .minimum_z = -9.0F, .spacing = 0.37F, .count_x = 50, .count_z = 50};
    for (std::uint32_t z = 0; z < hills.count_z; ++z)
    {
        for (std::uint32_t x = 0; x < hills.count_x; ++x)
        {
            hills.heights.push_back(2.0F + 1.7F * std::sin(0.31F * static_cast<float>(x)) * std::cos(0.23F * static_cast<float>(z)));
        }
    }
    water->set_bathymetry(hills);
    water->fill({.level = 3.0F});
    simulated->step(STEP);
    const std::vector<gpu::WaterTileContents> first = water->read_tiles();
    ASSERT_EQ(first.size(), 4U);
    std::size_t wet = 0;
    for (const Cell& cell : cells_of(first))
    {
        wet += cell.depth > 0.0F ? 1U : 0U;
        EXPECT_EQ(cell.depth, std::max(3.0F - cell.bed, 0.0F));
    }
    EXPECT_GT(wet, 1000U);
    EXPECT_LT(wet, 4096U - 100U);

    // Ten thousand updates later, the same bits.
    run(*simulated, 2500);
    const gpu::WaterStatistics now = water->statistics();
    EXPECT_EQ(now.step, 2501U);
    EXPECT_GE(now.updates_per_substep, 1U);
    EXPECT_EQ(now.maximum_speed, 0.0F);
    EXPECT_EQ(now.minimum_surface, 3.0F);
    EXPECT_EQ(now.maximum_surface, 3.0F);
    EXPECT_EQ(now.clamped_cells, 0U);
    EXPECT_EQ(water->read_tiles(), first);

    // As still with a river's region over it (its surface has no slope), open to water at its level on two sides, beyond a
    // sponge on one of them, a drain at its level and a drowned weir.
    (void)water->add_region({.mode = WaterRegionMode::RIVER, .area = rectangle(-9.0F, -9.0F, 2.0F, 9.0F)});
    (void)water->add_boundary({.kind = WaterBoundaryKind::INFLOW_LEVEL, .first = {.x = -8.0F, .z = -8.0F}, .second = {.x = -8.0F, .z = 8.0F}, .level = 3.0F});
    (void)water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL,
                               .first = {.x = 8.0F, .z = -8.0F},
                               .second = {.x = 8.0F, .z = 8.0F},
                               .level = 3.0F,
                               .velocity = WaterPoint{},
                               .sponge_width = 4.0F});
    (void)water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = {.x = -3.0F, .z = -3.0F}, .second = {.x = 1.0F, .z = 2.0F}, .level = 3.0F});
    (void)water->add_boundary({.kind = WaterBoundaryKind::WEIR, .first = {.x = -6.0F, .z = 7.0F}, .second = {.x = 5.0F, .z = 4.0F}, .level = 2.5F});
    run(*simulated, 500);
    EXPECT_EQ(water->statistics().maximum_speed, 0.0F);
    EXPECT_EQ(water->statistics().boundary_volume, 0.0);
    EXPECT_EQ(water->read_tiles(), first);
}

TEST_P(GpuXpbdWaterTest, ADamBreakOverADryBedFollowsRitter)
{
    for (const bool along_x : {true, false})
    {
        const std::unique_ptr<PhysicsWorld> simulated = world();
        const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, channel(along_x));
        water->fill({.area = reservoir(along_x), .level = 2.0F});
        constexpr std::uint32_t STEPS = 120;
        run(*simulated, STEPS);
        const std::vector<Cell> cells = cells_of(water->read_tiles());
        const double time = STEPS * static_cast<double>(STEP);
        // The front where the water is a fortieth of the reservoir's depth: the film ahead of it, thinner, lags in any
        // scheme of finite volumes (6 cells at 2 cm, 13 at 2 mm; docs/water-design.md, "W1 as built").
        const DamBreakError error = dam_break_error(cells, along_x, 0.05, [time](double distance) { return ritter_depth(2.0, distance, time); });
        RecordProperty(along_x ? "relative_error_x" : "relative_error_z", std::to_string(error.relative));
        RecordProperty(along_x ? "front_cells_x" : "front_cells_z", std::to_string(error.front_cells));
        EXPECT_LT(error.relative, 0.03) << (along_x ? "along x" : "along z");
        EXPECT_LE(error.front_cells, 2.0) << (along_x ? "along x" : "along z");
        EXPECT_NEAR(volume_of(cells), 2.0 * 32.0 * 8.0, 2.0 * 32.0 * 8.0 * 1e-5);
        EXPECT_EQ(water->statistics().clamped_cells, 0U);
    }
}

TEST_P(GpuXpbdWaterTest, ADamBreakOverStillWaterFollowsStoker)
{
    const Stoker solution{2.0, 0.5};
    for (const bool along_x : {true, false})
    {
        const std::unique_ptr<PhysicsWorld> simulated = world();
        const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, channel(along_x));
        water->fill({.level = 0.5F});
        water->fill({.area = reservoir(along_x), .level = 2.0F});
        constexpr std::uint32_t STEPS = 150;
        run(*simulated, STEPS);
        const std::vector<Cell> cells = cells_of(water->read_tiles());
        const double time = STEPS * static_cast<double>(STEP);
        const DamBreakError error = dam_break_error(cells, along_x, 0.5 * (solution.middle + 0.5), [&](double distance) { return solution.depth(distance, time); });
        RecordProperty(along_x ? "relative_error_x" : "relative_error_z", std::to_string(error.relative));
        EXPECT_LT(error.relative, 0.03) << (along_x ? "along x" : "along z");
        EXPECT_LE(error.front_cells, 2.0) << (along_x ? "along x" : "along z");

        // The water between the rarefaction and the shock runs at one speed.
        for (const Cell& cell : cells)
        {
            const double place = (along_x ? cell.x : cell.z) / time;
            if (place > solution.speed - std::sqrt(GRAVITY * solution.middle) + 1.0 && place < solution.shock - 0.5)
            {
                EXPECT_NEAR((along_x ? cell.momentum_x : cell.momentum_z) / cell.depth, solution.speed, 0.05 * solution.speed);
            }
        }
    }
}

TEST_P(GpuXpbdWaterTest, ASquareColumnCollapsesSymmetrically)
{
    // A column in the middle of a square basin: its picture is its own mirror image and transpose, until well after the
    // waves came back from the walls; the basin keeps its water.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water = gpu::create_water(
        *simulated, {.domain = {.minimum_x = -8.0F, .minimum_z = -8.0F, .size_x = 16.0F, .size_z = 16.0F}, .coarsest_level = 0, .debug_name = "basin"});
    water->fill({.level = 0.5F});
    water->fill({.area = rectangle(-2.0F, -2.0F, 2.0F, 2.0F), .level = 2.0F});
    simulated->step(STEP);
    const double volume = volume_of(cells_of(water->read_tiles()));
    EXPECT_NEAR(volume, 16.0 * 16.0 * 0.5 + 4.0 * 4.0 * 1.5, 1e-3);
    run(*simulated, 300);
    std::map<std::pair<int, int>, Cell> cells;
    for (const Cell& cell : cells_of(water->read_tiles()))
    {
        cells.emplace(std::pair{static_cast<int>(std::floor(cell.x / 0.25F)), static_cast<int>(std::floor(cell.z / 0.25F))}, cell);
    }
    ASSERT_EQ(cells.size(), 64U * 64U);
    double asymmetry = 0.0;
    double moving = 0.0;
    std::vector<Cell> all;
    for (const auto& [place, cell] : cells)
    {
        const auto& [x, z] = place;
        asymmetry = std::max({asymmetry, std::abs(static_cast<double>(cell.depth) - cells.at({-1 - x, z}).depth),
                              std::abs(static_cast<double>(cell.depth) - cells.at({z, x}).depth)});
        moving = std::max(moving, std::abs(static_cast<double>(cell.momentum_x)));
        all.push_back(cell);
    }
    RecordProperty("asymmetry", std::to_string(asymmetry));
    EXPECT_LT(asymmetry, 1e-4);
    EXPECT_GT(moving, 0.01) << "the water still moves";
    EXPECT_NEAR(volume_of(all), volume, volume * 1e-5);
    const gpu::WaterStatistics now = water->statistics();
    EXPECT_NEAR(now.volume, volume, volume * 1e-5);
    EXPECT_EQ(now.wet_cells, 64U * 64U);
    EXPECT_EQ(now.clamped_cells, 0U);
    EXPECT_EQ(now.non_finite_cells, 0U);
}

TEST_P(GpuXpbdWaterTest, TheSameStepsGiveTheSameBitsAndCoarseTilesThoseOfTheirCellSize)
{
    // The same dam break twice on level 0, and on tiles of level 2 of a finest cell a quarter as large: the same cells.
    std::vector<std::vector<gpu::WaterTileContents>> results;
    for (const std::uint32_t level : {0U, 0U, 2U})
    {
        const std::unique_ptr<PhysicsWorld> simulated = world();
        gpu::WaterDescription description = channel(true);
        description.parameters.manning_coefficient = 0.03F;
        description.finest_cell_size = 0.25F / static_cast<float>(1U << level);
        description.coarsest_level = level;
        description.shoreline_level = level;
        description.body_level = level;
        const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, description);
        water->fill({.area = rectangle(-33.0F, -1.0F, 0.0F, 5.0F), .level = 2.0F});
        run(*simulated, 90);
        results.push_back(water->read_tiles());
        for (gpu::WaterTileContents& tile : results.back())
        {
            EXPECT_EQ(tile.level, level);
            tile.level = 0;
        }
    }
    EXPECT_EQ(results[0], results[1]);
    EXPECT_EQ(results[0], results[2]);
}

TEST_P(GpuXpbdWaterTest, WaterOutrunningItsUpdatesIsSteppedAgainWithMore)
{
    // Twenty meters of water appear at once: one update a step is far too long for its waves.
    const std::unique_ptr<PhysicsWorld> simulated = world(1);
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, channel(true));
    simulated->step(STEP);
    EXPECT_EQ(water->statistics().updates_per_substep, 1U);
    water->fill({.area = reservoir(true), .level = 20.0F});
    simulated->step(STEP);
    gpu::WaterStatistics now = water->statistics();
    EXPECT_EQ(now.replays, 1U);
    EXPECT_GE(now.updates_per_substep, 5U);
    EXPECT_LE(now.cfl, WATER_MAXIMUM_CFL);
    EXPECT_NEAR(now.volume, 20.0 * 32.0 * 8.0, 0.1);
    EXPECT_NEAR(now.volume_change, 20.0 * 32.0 * 8.0, 0.1);

    // The next steps are planned from it: no replay.
    run(*simulated, 10);
    now = water->statistics();
    EXPECT_EQ(now.replays, 0U);
    EXPECT_LE(now.cfl, WATER_PLANNED_CFL * 1.05F);
    EXPECT_NEAR(now.volume, 20.0 * 32.0 * 8.0, 0.1);

    // Cells far too small for the depth: refused, naming the remedy; the world's last state stays.
    water->fill({.level = 20000.0F});
    EXPECT_THROW(
        try { simulated->step(STEP); } catch (const PhysicsError& error) {
            EXPECT_NE(std::string{error.what()}.find("CFL"), std::string::npos) << error.what();
            throw;
        },
        PhysicsError);
}

TEST_P(GpuXpbdWaterTest, BedsAndFillsLandWhereTheyAreDescribed)
{
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, {.domain = {.minimum_x = 3.0F, .minimum_z = -5.0F, .size_x = 15.0F, .size_z = 7.0F},
                                                                             .coarsest_level = 0,
                                                                             .bed = -1.0F,
                                                                             .debug_name = "valley"});

    // A slope over the left half, then a plateau over a part of it; nothing else covers the right half.
    gpu::Bathymetry slope{.minimum_x = 3.0F, .minimum_z = -5.0F, .spacing = 1.0F, .count_x = 7, .count_z = 9};
    for (std::uint32_t z = 0; z < slope.count_z; ++z)
    {
        for (std::uint32_t x = 0; x < slope.count_x; ++x)
        {
            slope.heights.push_back(0.25F * static_cast<float>(x) - 0.125F * static_cast<float>(z));
        }
    }
    water->set_bathymetry(slope);
    const gpu::Bathymetry plateau{.minimum_x = 5.0F, .minimum_z = -4.0F, .spacing = 0.5F, .count_x = 4, .count_z = 4, .heights = std::vector<float>(16, 2.0F)};
    water->set_bathymetry(plateau);

    // A triangle of water running along z.
    const std::vector<WaterPoint> triangle{{.x = 11.0F, .z = -4.0F}, {.x = 17.0F, .z = -3.0F}, {.x = 13.0F, .z = 1.5F}};
    water->fill({.area = triangle, .level = 0.0F, .velocity = {.z = 0.0F}});

    // (A spring keeps the dry tile beside it.)
    (void)water->add_boundary({.kind = WaterBoundaryKind::INFLOW_DISCHARGE, .first = {.x = 4.0F, .z = 0.0F}, .second = {.x = 4.0F, .z = 0.0F}, .discharge = 1e-3F});
    simulated->step(1e-6F);
    const std::vector<gpu::WaterTileContents> tiles = water->read_tiles();
    ASSERT_EQ(tiles.size(), 2U);
    EXPECT_EQ(water->domain(), (gpu::WaterDomain{.minimum_x = 3.0F, .minimum_z = -5.0F, .size_x = 15.0F, .size_z = 7.0F}));
    EXPECT_EQ(tiles[1].cells_x, 28U);
    EXPECT_EQ(tiles[1].cells_z, 28U);
    EXPECT_EQ(tiles[0].minimum_x, 3.0F);
    EXPECT_EQ(tiles[1].minimum_x, 11.0F);
    std::size_t filled = 0;
    for (const Cell& cell : cells_of(tiles))
    {
        const bool on_plateau = cell.x >= 4.75F && cell.x <= 6.75F && cell.z >= -4.25F && cell.z <= -2.25F;
        const bool on_slope = cell.x <= 9.5F;
        const float along_x = std::min(cell.x - 3.0F, 6.0F);
        const float along_z = std::min(cell.z + 5.0F, 8.0F);
        const float expected = on_plateau ? 2.0F : (on_slope ? 0.25F * along_x - 0.125F * along_z : -1.0F);
        EXPECT_NEAR(cell.bed, expected, WATER_BED_QUANTUM) << "at (" << cell.x << ", " << cell.z << ")";
        bool inside = true;
        for (std::size_t corner = 0; corner < 3; ++corner)
        {
            const WaterPoint from = triangle[corner];
            const WaterPoint to = triangle[(corner + 1) % 3];
            inside = inside && (to.x - from.x) * (cell.z - from.z) - (to.z - from.z) * (cell.x - from.x) > 0.0F;
        }
        EXPECT_NEAR(cell.depth, inside ? 1.0F : 0.0F, 1e-3F) << "at (" << cell.x << ", " << cell.z << ")";
        filled += inside ? 1U : 0U;
    }
    EXPECT_GT(filled, 150U);

    // A later bathymetry moves the bed; the water keeps its depth.
    const double volume = water->statistics().volume;
    water->set_bathymetry({.minimum_x = -100.0F, .minimum_z = -100.0F, .spacing = 200.0F, .count_x = 2, .count_z = 2, .heights = std::vector<float>(4, 7.0F)});
    simulated->step(1e-6F);
    for (const Cell& cell : cells_of(water->read_tiles()))
    {
        ASSERT_EQ(cell.bed, 7.0F);
    }
    EXPECT_NEAR(water->statistics().volume, volume, volume * 1e-5);
}

// ===================================================================================================== rivers, regions, boundaries

/// The water crossing the column of cells at @p x, in m³/s.
auto
discharge_at(const std::vector<Cell>& cells,
             float x) -> double
{
    double discharge = 0.0;
    for (const Cell& cell : cells)
    {
        discharge += std::abs(cell.x - x) <= 0.5F * cell.size ? static_cast<double>(cell.momentum_x) * cell.size : 0.0;
    }
    return discharge;
}

TEST_P(GpuXpbdWaterTest, RiversReachTheUniformFlowOfTheirSlope)
{
    // Water in steps down a channel falling 1 in 200, too slow, fed 8 m³/s over its 8 m: it settles where friction balances
    // the slope, at the depth of Manning's formula, held at the outlet. Left to gravity, or pulled toward the
    // velocity of its slope: the same river.
    constexpr float SLOPE = 0.005F;
    constexpr float ROUGHNESS = 0.03F;
    const float depth = std::pow(1.0F * ROUGHNESS / std::sqrt(SLOPE), 0.6F);
    for (const WaterRegionMode mode : {WaterRegionMode::LAKE, WaterRegionMode::RIVER})
    {
        const std::unique_ptr<PhysicsWorld> simulated = world();
        const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, channel(true));
        water->set_bathymetry({.minimum_x = -32.0F, .minimum_z = 0.0F, .spacing = 64.0F, .count_x = 2, .count_z = 1, .heights = {32.0F * SLOPE, -32.0F * SLOPE}});
        (void)water->add_region({.mode = mode, .parameters = {.manning_coefficient = ROUGHNESS}});
        (void)water->add_boundary({.kind = WaterBoundaryKind::INFLOW_DISCHARGE, .first = {.x = -32.0F, .z = 0.0F}, .second = {.x = -32.0F, .z = 8.0F}, .discharge = 8.0F});
        (void)water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL,
                                   .first = {.x = 32.0F, .z = 0.0F},
                                   .second = {.x = 32.0F, .z = 8.0F},
                                   .level = depth - 32.0F * SLOPE,
                                   .sponge_width = 6.0F});
        for (float x = -32.0F; x < 32.0F; x += 4.0F)
        {
            water->fill({.area = rectangle(x, -1.0F, x + 4.0F, 9.0F), .level = depth - (x + 2.0F) * SLOPE, .velocity = {.x = 1.5F}});
        }
        double given = 0.0;
        double start = 0.0;
        for (int step = 0; step < 4800; ++step)
        {
            simulated->step(STEP);
            const gpu::WaterStatistics now = water->statistics();
            start = step == 0 ? now.volume : start;
            given += step == 0 ? 0.0 : now.boundary_volume;
        }
        const std::vector<Cell> cells = cells_of(water->read_tiles());
        for (const float x : {-28.125F, -15.875F, 0.125F, 16.125F, 24.125F})
        {
            EXPECT_NEAR(discharge_at(cells, x), 8.0, 0.08) << to_string(mode) << " at x = " << x;
        }
        for (const Cell& cell : cells)
        {
            if (std::abs(cell.x) < 16.0F)
            {
                EXPECT_NEAR(cell.depth, depth, 0.02F * depth) << to_string(mode) << " at (" << cell.x << ", " << cell.z << ")";
            }
        }

        // What the boundaries gave is what the water holds more than at the start.
        EXPECT_NEAR(volume_of(cells) - start, given, 0.01);
        EXPECT_EQ(water->statistics().clamped_cells, 0U);
        RecordProperty("froude_" + std::string{to_string(mode)}, std::to_string(1.0F / depth / std::sqrt(GRAVITY * depth)));
    }
}

TEST_P(GpuXpbdWaterTest, RiversFollowTheirFlowMaps)
{
    // A pool turned about its middle, as a vortex that fills it turns: water keeps that flow by itself but for its friction
    // (none here), so the pull reaches it everywhere, along the walls too.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water = gpu::create_water(
        *simulated, {.domain = {.minimum_x = -8.0F, .minimum_z = -8.0F, .size_x = 16.0F, .size_z = 16.0F}, .coarsest_level = 0, .debug_name = "pool"});
    const auto vortex = [](float x, float z) {
        constexpr float WAVE = std::numbers::pi_v<float> / 16.0F;
        return WaterPoint{.x = -0.5F * std::cos(WAVE * x) * std::sin(WAVE * z), .z = 0.5F * std::sin(WAVE * x) * std::cos(WAVE * z)};
    };
    gpu::WaterFlowMap turning{.minimum_x = -8.0F, .minimum_z = -8.0F, .spacing = 1.0F, .count_x = 17, .count_z = 17};
    for (int z = -8; z <= 8; ++z)
    {
        for (int x = -8; x <= 8; ++x)
        {
            turning.velocities.push_back(vortex(static_cast<float>(x), static_cast<float>(z)));
        }
    }
    (void)water->add_region({.mode = WaterRegionMode::RIVER, .parameters = {.manning_coefficient = 0.0F, .relaxation_time = 0.2F}, .flow_map = turning});
    water->fill({.level = 1.0F});
    run(*simulated, 600);
    float farthest = 0.0F;
    for (const Cell& cell : cells_of(water->read_tiles()))
    {
        const WaterPoint expected = vortex(cell.x, cell.z);
        farthest = std::max(farthest, std::hypot(cell.momentum_x / cell.depth - expected.x, cell.momentum_z / cell.depth - expected.z));
    }
    RecordProperty("farthest", std::to_string(farthest));
    EXPECT_LT(farthest, 0.02F);
}

TEST_P(GpuXpbdWaterTest, RegionsHaveTheirOwnWindAndOrder)
{
    // A wind of 50 N/m² over the middle of a channel 1 m deep: after a second, the water there runs at 5 cm/s; a later
    // region, still, lies over a part of it; both removed, the wind is the description's: none.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, channel(true));
    water->fill({.level = 1.0F});
    const gpu::WaterRegionDescription windy{.area = rectangle(-20.0F, -1.0F, 20.0F, 9.0F), .parameters = {.manning_coefficient = 0.0F, .wind_stress = {.x = 50.0F}}};
    const WaterRegionHandle wind = water->add_region(windy);
    const WaterRegionHandle still = water->add_region({.area = rectangle(6.0F, -1.0F, 30.0F, 9.0F), .parameters = {.manning_coefficient = 0.0F}});
    EXPECT_NE(wind, still);
    run(*simulated, 60);
    for (const Cell& cell : cells_of(water->read_tiles()))
    {
        const float speed = cell.momentum_x / cell.depth;
        if (cell.x > -14.0F && cell.x < 0.0F)
        {
            EXPECT_NEAR(speed, 0.05F, 0.0005F) << cell.x;
        }
        if (cell.x < -26.0F || cell.x > 12.0F)
        {
            EXPECT_NEAR(speed, 0.0F, 0.0005F) << cell.x;
        }
    }

    // The wind now the other way, over everything (the region's place stays: the still one is over it).
    gpu::WaterRegionDescription turned = windy;
    turned.area.clear();
    turned.parameters.wind_stress = {.x = -50.0F};
    water->update_region(wind, turned);
    run(*simulated, 60);
    for (const Cell& cell : cells_of(water->read_tiles()))
    {
        if (cell.x > -9.0F && cell.x < -5.0F)
        {
            EXPECT_NEAR(cell.momentum_x / cell.depth, 0.0F, 0.002F) << cell.x;
        }
    }
    water->remove_region(wind);
    water->remove_region(still);
    EXPECT_THROW(water->remove_region(wind), PhysicsError);
    EXPECT_THROW(water->update_region(still, windy), PhysicsError);
    const WaterRegionHandle again = water->add_region(windy);
    EXPECT_NE(again, wind) << "a new generation";
    simulated->step(STEP);
}

TEST_P(GpuXpbdWaterTest, SpringsAndDrainsChangeTheVolumeByWhatTheySay)
{
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water = gpu::create_water(
        *simulated, {.domain = {.minimum_x = 0.0F, .minimum_z = 0.0F, .size_x = 16.0F, .size_z = 16.0F}, .coarsest_level = 0, .debug_name = "tub"});
    water->fill({.level = 1.0F});
    simulated->step(STEP);
    const double start = water->statistics().volume;

    // Two springs: 0.5 m³/s at a point, 1 m³/s along a slanted line partly outside the domain (its part inside gives it all).
    const WaterBoundaryHandle point = water->add_boundary({.kind = WaterBoundaryKind::INFLOW_DISCHARGE, .first = {.x = 3.1F, .z = 3.1F}, .second = {.x = 3.1F, .z = 3.1F}, .discharge = 0.5F});
    const WaterBoundaryHandle line = water->add_boundary({.kind = WaterBoundaryKind::INFLOW_DISCHARGE, .first = {.x = 10.3F, .z = 5.0F}, .second = {.x = 18.0F, .z = 9.7F}, .discharge = 1.0F});
    double given = 0.0;
    for (int step = 0; step < 120; ++step)
    {
        simulated->step(STEP);
        given += water->statistics().boundary_volume;
    }
    EXPECT_NEAR(given, 1.5 * 2.0, 1e-3);
    EXPECT_NEAR(water->statistics().volume, start + 3.0, 2e-3);

    // The springs stopped, a drain at 0.8 m and a hole.
    water->remove_boundary(line);
    water->update_boundary(point, {.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = {.x = 2.0F, .z = 2.0F}, .second = {.x = 6.0F, .z = 2.0F}, .level = 0.8F});
    run(*simulated, 1800);
    gpu::WaterStatistics now = water->statistics();
    EXPECT_LE(now.volume, 0.8 * 256.0);
    EXPECT_GT(now.volume, 0.98 * 0.8 * 256.0) << "a drain takes the waves' crests too";
    const WaterBoundaryHandle hole = water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_FREE, .first = {.x = 6.0F, .z = 8.0F}, .second = {.x = 10.0F, .z = 8.0F}});
    run(*simulated, 1800);
    now = water->statistics();
    EXPECT_LT(now.volume, 0.4 * 256.0);
    EXPECT_LT(now.boundary_volume, 0.0);
    water->remove_boundary(hole);
    EXPECT_THROW(water->remove_boundary(hole), PhysicsError);
}

TEST_P(GpuXpbdWaterTest, WavesLeaveThroughASponge)
{
    // A pulse 5 cm high and 10 m long runs down a channel 2 m deep to an open end at 2 m: what comes back when the water
    // outside runs as the water inside, and when it is still, beyond a sponge.
    std::array<double, 2> returned{};
    for (const bool sponge : {false, true})
    {
        const std::unique_ptr<PhysicsWorld> simulated = world();
        const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, channel(true));
        water->fill({.level = 2.0F});
        water->fill({.area = rectangle(-33.0F, -1.0F, -28.0F, 9.0F), .level = 2.1F});
        (void)water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL,
                                   .first = {.x = 32.0F, .z = 0.0F},
                                   .second = {.x = 32.0F, .z = 8.0F},
                                   .level = 2.0F,
                                   .velocity = sponge ? std::optional{WaterPoint{}} : std::nullopt,
                                   .sponge_width = sponge ? 10.0F : 0.0F});
        const auto highest = [&water] {
            double height = 0.0;
            for (const Cell& cell : cells_of(water->read_tiles()))
            {
                height = std::max(height, std::abs(static_cast<double>(cell.bed) + cell.depth - 2.0));
            }
            return height;
        };
        run(*simulated, 420); // 7 s: the pulse in the middle
        const double incident = highest();
        EXPECT_NEAR(incident, 0.05, 0.005);
        run(*simulated, 840); // 21 s: back in the middle
        returned[sponge ? 1 : 0] = highest() / incident;
    }
    RecordProperty("returned_without", std::to_string(returned[0]));
    RecordProperty("returned_with", std::to_string(returned[1]));
    EXPECT_GT(returned[0], 0.2);
    EXPECT_LT(returned[1], 0.05);
}

/// Waves standing in a basin a meter deep between walls at 0 and 32 m along x and z: the height of those @p length long
/// (crests across x, or both ways) after the time waves take for @p meters, found in the surface and the momentum.
struct StandingWaves
{
    float length = 4.0F;
    bool both_ways = false;
    float reach = 0.0F;
    std::uint32_t level = 0;
    float meters = 8.0F;
};

auto
wave_height(PhysicsWorld& simulated,
            const StandingWaves& waves) -> double
{
    const gpu::WaterParameters parameters{.manning_coefficient = 0.0F, .ripple_reach = waves.reach};
    const std::unique_ptr<gpu::Water> water = gpu::create_water(simulated, {.domain = {.size_x = 32.0F, .size_z = 32.0F}, .coarsest_level = waves.level, .debug_name = "basin"});
    (void)water->add_region({.parameters = parameters, .level = waves.level});

    // Half a wave a centimeter up, half a wave a centimeter down.
    const float half = 0.5F * waves.length;
    const auto count = static_cast<int>(32.0F / half);
    water->fill({.level = 0.99F});
    for (int x = 0; x <= count; ++x)
    {
        for (int z = waves.both_ways ? 0 : count; z <= count; ++z)
        {
            if ((x + (waves.both_ways ? z : 0)) % 2 == 0)
            {
                const float at_x = static_cast<float>(x) * half;
                const float at_z = static_cast<float>(z) * half;
                water->fill({.area = rectangle(at_x - 0.5F * half, waves.both_ways ? at_z - 0.5F * half : -1.0F, at_x + 0.5F * half, waves.both_ways ? at_z + 0.5F * half : 33.0F),
                             .level = 1.01F});
            }
        }
    }
    const double speed = std::sqrt(9.81);
    for (int step = 0; step < static_cast<int>(std::lround(waves.meters / speed * 60.0)); ++step)
    {
        simulated.step(1.0F / 60.0F);
    }

    const double k = 2.0 * std::numbers::pi / waves.length;
    std::array<double, 3> sums{};
    double cells = 0.0;
    for (const Cell& cell : cells_of(water->read_tiles()))
    {
        const double along_z = waves.both_ways ? std::cos(k * cell.z) : 1.0;
        sums[0] += (cell.bed + cell.depth - 1.0) * std::cos(k * cell.x) * along_z;
        sums[1] += cell.momentum_x / speed * std::sin(k * cell.x) * along_z;
        sums[2] += waves.both_ways ? cell.momentum_z / speed * std::cos(k * cell.x) * std::sin(k * cell.z) : 0.0;
        cells += 1.0;
    }
    return std::hypot(sums[0], sums[1], sums[2]) / cells;
}

TEST_P(GpuXpbdWaterTest, RipplesFadeOverTheirReach)
{
    // A ripple WATER_RIPPLE_CELLS cells long keeps 1/e of its height over its reach, one twice as long e^(-1/4) of it; waves
    // running both ways lose what their own length says. Against the same waves without the fading, so that what the scheme
    // itself takes does not count. (Cells of 0.25 m: 4 m; of level 1: 8 m.)
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const auto kept = [&simulated](StandingWaves waves) {
        const double free = wave_height(*simulated, waves);
        waves.reach = 8.0F;
        return wave_height(*simulated, waves) / free;
    };
    EXPECT_NEAR(kept({.length = 4.0F}), std::exp(-1.0), 0.04);
    EXPECT_NEAR(kept({.length = 8.0F}), std::exp(-0.25), 0.04);
    EXPECT_NEAR(kept({.length = 8.0F, .both_ways = true}), std::exp(-0.5), 0.04);
    EXPECT_NEAR(kept({.length = 8.0F, .level = 1}), std::exp(-1.0), 0.04);
}

TEST_P(GpuXpbdWaterTest, FadingRipplesLeaveCurrentsAndStillWaterAlone)
{
    // A current in a channel, until the waves from its closed ends arrive, and a lake over a bumpy bed, with ripples that fade as
    // fast as they may.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    gpu::WaterDescription description = channel(true);
    description.parameters = {.manning_coefficient = 0.0F, .ripple_reach = 0.5F};
    const std::unique_ptr<gpu::Water> running = gpu::create_water(*simulated, description);
    running->fill({.level = 1.0F, .velocity = {.x = 1.0F}});
    const std::unique_ptr<gpu::Water> resting = gpu::create_water(
        *simulated, {.domain = {.size_x = 32.0F, .size_z = 32.0F}, .coarsest_level = 1, .parameters = {.ripple_reach = 0.5F}, .debug_name = "resting lake"});
    std::vector<float> heights;
    for (int index = 0; index < 33 * 33; ++index)
    {
        heights.push_back(0.4F * std::sin(0.7F * static_cast<float>(index % 33)) * std::cos(0.5F * static_cast<float>(index / 33)) - 0.3F);
    }
    resting->set_bathymetry({.spacing = 1.0F, .count_x = 33, .count_z = 33, .heights = heights});
    resting->fill({.level = 0.0F});
    run(*simulated, 60);
    float nearest = 32.0F; // of the cells the waves from the ends reached to the middle
    for (const Cell& cell : cells_of(running->read_tiles()))
    {
        if (std::abs(cell.x) < 12.0F)
        {
            ASSERT_EQ(cell.momentum_x, 1.0F) << cell.x << ", " << cell.z;
            ASSERT_EQ(cell.momentum_z, 0.0F) << cell.x << ", " << cell.z;
        }
        nearest = std::abs(cell.momentum_x - 1.0F) > 0.1F ? std::min(nearest, std::abs(cell.x)) : nearest;
    }
    EXPECT_LT(nearest, 30.0F) << "no wave came from the ends";
    EXPECT_EQ(resting->statistics().maximum_speed, 0.0F);
}

TEST_P(GpuXpbdWaterTest, WeirsPassTheirDischarge)
{
    // 4 m³/s over a crest at 1 m: the water stands above it by the head that passes them (C √g H^(3/2) per meter), straight
    // across the channel or slanted (longer: a smaller head); below the crest, nothing passes.
    for (const bool slanted : {false, true})
    {
        const std::unique_ptr<PhysicsWorld> simulated = world();
        const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, channel(true));
        const WaterPoint second{.x = slanted ? 8.0F : 0.0F, .z = 8.0F};
        (void)water->add_boundary({.kind = WaterBoundaryKind::WEIR, .first = {.x = 0.0F, .z = 0.0F}, .second = second, .level = 1.0F});
        water->fill({.area = slanted ? std::vector<WaterPoint>{{.x = -33.0F, .z = -1.0F}, {.x = -0.9F, .z = -1.0F}, {.x = 9.1F, .z = 9.0F}, {.x = -33.0F, .z = 9.0F}}
                                     : rectangle(-33.0F, -1.0F, 0.0F, 9.0F),
                     .level = 0.9375F});
        run(*simulated, 120);
        for (const Cell& cell : cells_of(water->read_tiles()))
        {
            const bool above = slanted ? cell.x <= cell.z : cell.x < 0.0F; // (the cells the weir runs through are upstream of it)
            ASSERT_EQ(cell.depth, above ? 0.9375F : 0.0F) << "at (" << cell.x << ", " << cell.z << ")";
        }
        (void)water->add_boundary({.kind = WaterBoundaryKind::INFLOW_DISCHARGE, .first = {.x = -32.0F, .z = 0.0F}, .second = {.x = -32.0F, .z = 8.0F}, .discharge = 4.0F});
        (void)water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_FREE, .first = {.x = 32.0F, .z = 0.0F}, .second = {.x = 32.0F, .z = 8.0F}});
        run(*simulated, 7200);
        const std::vector<Cell> cells = cells_of(water->read_tiles());
        double surface = 0.0;
        std::size_t counted = 0;
        for (const Cell& cell : cells)
        {
            if (cell.x > -8.0F && cell.x < -4.0F)
            {
                surface += cell.depth;
                ++counted;
            }
        }
        surface /= static_cast<double>(counted);
        const double length = std::hypot(second.x, second.z);
        const double head = std::pow(4.0 / (length * WATER_WEIR_COEFFICIENT * std::sqrt(GRAVITY)), 2.0 / 3.0);
        RecordProperty(slanted ? "head_slanted" : "head_straight", std::format("{:.4f} (formula {:.4f})", surface - 1.0, head));
        EXPECT_NEAR(surface - 1.0, head, (slanted ? 0.05 : 0.03) * head) << (slanted ? "slanted" : "straight");
        EXPECT_NEAR(discharge_at(cells, -15.875F), 4.0, 0.08);
        EXPECT_NEAR(discharge_at(cells, 24.125F), 4.0, 0.08);
    }
}

TEST_P(GpuXpbdWaterTest, DomainsMayEndInsideTheirTiles)
{
    // 10 m x 10 m: 40 cells along each side, a tile and a quarter. The walls stand where the domain ends: a column in its
    // middle collapses symmetrically, and nothing is lost.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water = gpu::create_water(
        *simulated, {.domain = {.minimum_x = -5.0F, .minimum_z = -5.0F, .size_x = 10.0F, .size_z = 10.0F}, .coarsest_level = 0, .debug_name = "small basin"});
    water->fill({.level = 0.5F});
    water->fill({.area = rectangle(-1.0F, -1.0F, 1.0F, 1.0F), .level = 2.0F});
    run(*simulated, 400);
    std::map<std::pair<int, int>, Cell> cells;
    for (const Cell& cell : cells_of(water->read_tiles()))
    {
        cells.emplace(std::pair{static_cast<int>(std::floor(cell.x / 0.25F)), static_cast<int>(std::floor(cell.z / 0.25F))}, cell);
    }
    ASSERT_EQ(cells.size(), 40U * 40U);
    double volume = 0.0;
    for (const auto& [place, cell] : cells)
    {
        const auto& [x, z] = place;
        EXPECT_NEAR(cell.depth, cells.at({-1 - x, z}).depth, 1e-4F);
        EXPECT_NEAR(cell.depth, cells.at({x, -1 - z}).depth, 1e-4F);
        volume += static_cast<double>(cell.depth) * cell.size * cell.size;
    }
    EXPECT_NEAR(volume, 100.0 * 0.5 + 4.0 * 1.5, 1e-3);

    // A domain of a whole number of cells of the coarsest level only after it is grown: 11 m becomes 12 m of 1 m cells.
    const std::unique_ptr<gpu::Water> coarse = gpu::create_water(*simulated, {.domain = {.size_x = 11.0F, .size_z = 4.0F}, .coarsest_level = 2});
    EXPECT_EQ(coarse->domain(), (gpu::WaterDomain{.size_x = 12.0F, .size_z = 4.0F}));
}

TEST_P(GpuXpbdWaterTest, BodiesMoveAsWithoutIt)
{
    // A box falls onto a floor in two worlds, one holding a water running over it that no body is in: the same bits; the
    // water's passes are timed as a phase of their own.
    std::vector<RigidBodyState> states;
    for (const bool with_water : {false, true})
    {
        const std::unique_ptr<PhysicsWorld> simulated = world();
        std::unique_ptr<gpu::Water> water;
        if (with_water)
        {
            gpu::WaterDescription description = channel(true);
            description.coupling.layers = LayerMask::NONE;
            water = gpu::create_water(*simulated, description);
            water->fill({.area = reservoir(true), .level = 1.0F});
        }
        const std::unique_ptr<RigidBody> ground = simulated->create_rigid_body({.kind = BodyKind::STATIC, .pose = {.position = {.y = -0.5F}}});
        const std::unique_ptr<Collider> floor = ground->add_collider({.shape = make_shape(BoxShape{.half_extents = {.x = 30, .y = 0.5F, .z = 30}})});
        const std::unique_ptr<RigidBody> body = simulated->create_rigid_body({.pose = {.position = {.y = 2.0F}}});
        const std::unique_ptr<Collider> box = body->add_collider({.shape = make_shape(BoxShape{.half_extents = {.x = 0.5F, .y = 0.5F, .z = 0.5F}})});
        run(*simulated, 60);
        states.push_back(body->state());
        const double seconds = simulated->statistics().phase_seconds[static_cast<std::size_t>(StepPhase::WATER)];
        EXPECT_EQ(seconds > 0.0, with_water) << seconds;
        if (with_water)
        {
            EXPECT_GT(water->statistics().maximum_speed, 0.5F);
            EXPECT_EQ(water->statistics().bodies, 0U);
            EXPECT_TRUE(water->bodies().empty());
        }
    }
    EXPECT_EQ(states[0].pose.position, states[1].pose.position);
    EXPECT_EQ(states[0].linear_velocity, states[1].linear_velocity);
    EXPECT_NEAR(states[1].pose.position.y, 0.5F, 0.02F);
}

TEST_P(GpuXpbdWaterTest, WhatCannotBeSimulatedIsRefused)
{
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const auto problem_of = [&simulated](const gpu::WaterDescription& description) -> std::string {
        try
        {
            (void)gpu::create_water(*simulated, description);
            return "accepted";
        }
        catch (const PhysicsError& error)
        {
            return error.what();
        }
    };
    const gpu::WaterDomain domain{.size_x = 64.0F, .size_z = 64.0F};
    EXPECT_NE(problem_of({}).find("a domain of 0 m x 0 m"), std::string::npos) << problem_of({});
    EXPECT_NE(problem_of({.domain = domain, .finest_cell_size = 0.0F}).find("a finest cell of 0 m"), std::string::npos);
    EXPECT_NE(problem_of({.domain = domain, .coarsest_level = 9}).find("a coarsest level of 9"), std::string::npos);
    EXPECT_NE(problem_of({.domain = domain, .coarsest_level = 0, .maximum_tiles = 63}).find("needs 64 tiles of level 0, the pool holds 63"), std::string::npos);
    EXPECT_NE(problem_of({.domain = domain, .still_speed = -1.0F}).find("a still speed of -1 m/s"), std::string::npos);
    const std::string several = problem_of({.domain = domain, .dry_depth = 0.0F, .maximum_speed = -1.0F, .parameters = {.manning_coefficient = -0.1F}});
    EXPECT_NE(several.find("a dry depth of 0 m"), std::string::npos) << several;
    EXPECT_NE(several.find("a maximum speed of -1 m/s"), std::string::npos) << several;
    EXPECT_NE(several.find("a Manning coefficient of -0.1"), std::string::npos) << several;

    // Edits that make no sense.
    std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, {.domain = domain, .debug_name = "pond"});
    EXPECT_THROW(water->set_bathymetry({.spacing = 1.0F, .count_x = 2, .count_z = 2, .heights = {1.0F}}), PhysicsError);
    EXPECT_THROW(water->set_bathymetry({.spacing = 1.0F, .count_x = 1, .count_z = 1, .heights = {std::numeric_limits<float>::infinity()}}), PhysicsError);
    EXPECT_THROW(water->fill({.area = {{.x = 0.0F, .z = 0.0F}, {.x = 1.0F, .z = 0.0F}}, .level = 1.0F}), PhysicsError);
    EXPECT_THROW(water->fill({.level = std::numeric_limits<float>::quiet_NaN()}), PhysicsError);
    EXPECT_TRUE(water->read_tiles().empty()) << "no step yet";
    const auto refused = [](const std::function<void()>& edit, std::string_view problem) {
        try
        {
            edit();
            ADD_FAILURE() << "accepted; expected: " << problem;
        }
        catch (const PhysicsError& error)
        {
            EXPECT_NE(std::string_view{error.what()}.find(problem), std::string_view::npos) << error.what();
        }
    };
    const WaterPoint middle{.x = 32.0F, .z = 32.0F};
    const WaterPoint farther{.x = 40.0F, .z = 32.0F};
    refused([&] { (void)water->add_region({.area = {middle, farther}}); }, "an area of 2 corners");
    refused([&] { (void)water->add_region({.parameters = {.ripple_reach = -1.0F}}); }, "a ripple reach of -1 m");
    refused([&] { (void)water->add_region({.mode = WaterRegionMode::RIVER, .parameters = {.relaxation_time = 0.0F}}); }, "a relaxation time of 0 s");
    refused([&] { (void)water->add_region({.flow_map = {.count_x = 1, .count_z = 1, .velocities = {{}}}}); }, "a flow map in a lake");
    refused([&] { (void)water->add_region({.mode = WaterRegionMode::RIVER, .flow_map = {.count_x = 2, .count_z = 2, .velocities = {{}}}}); }, "1 velocities for a flow map of 2 x 2");
    refused([&] { (void)water->add_boundary({.first = middle, .second = farther, .discharge = -1.0F}); }, "a discharge of -1");
    refused([&] { (void)water->add_boundary({.first = {.x = -20.0F}, .second = {.x = -10.0F}, .discharge = 1.0F}); }, "outside the domain");
    refused([&] { (void)water->add_boundary({.first = {.z = 8.0F}, .second = {.x = 0.2F, .z = 8.0F}, .discharge = 1.0F}); }, "a segment across the domain's edge");
    refused([&] { (void)water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_FREE, .first = middle, .second = farther, .sponge_width = 2.0F}); }, "a sponge of 2 m");
    refused([&] { (void)water->add_boundary({.kind = WaterBoundaryKind::WEIR, .first = middle, .second = middle}); }, "a weir of no length");
    refused([&] { water->remove_boundary(WaterBoundaryHandle{}); }, "the water 'pond' has no such boundary");
    const auto watch = [&water](const gpu::WaterViewer& viewer) { water->set_viewers(std::span{&viewer, 1}); };
    refused([&] { watch({.position = middle, .radius = 0.0F}); }, "a viewer at (32, 32) with the finest cells within 0 m");
    refused([&] { watch({.position = {.x = std::numeric_limits<float>::infinity()}}); }, "a viewer at (inf, 0) with the finest cells within 12 m");
    const std::uint32_t coarsest = water->description().coarsest_level;
    refused([&] { watch({.position = middle, .level = coarsest + 1}); }, std::format("a viewer with cells of level {}, the coarsest level being {}", coarsest + 1, coarsest));

    // A water dropped between steps leaves the world stepping; one that outlives its world says so.
    simulated->step(STEP);
    std::unique_ptr<gpu::Water> second = gpu::create_water(*simulated, {.domain = domain, .debug_name = "lake"});
    water.reset();
    simulated->step(STEP);
    EXPECT_EQ(second->statistics().step, 1U);
}

TEST_P(GpuXpbdWaterTest, AWaterOutlivingItsWorldSaysSo)
{
    std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, channel(true));
    water->fill({.level = 1.0F});
    simulated->step(STEP);
    simulated.reset();
    EXPECT_EQ(water->description().debug_name, "channel");
    for (const auto& use : std::array<std::function<void()>, 3>{[&] { (void)water->statistics(); }, [&] { water->fill({.level = 2.0F}); }, [&] { (void)water->read_tiles(); }})
    {
        try
        {
            use();
            ADD_FAILURE() << "accepted";
        }
        catch (const PhysicsError& error)
        {
            EXPECT_NE(std::string{error.what()}.find("the world of the water 'channel' was destroyed"), std::string::npos) << error.what();
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         GpuXpbdWaterTest,
                         testing::ValuesIn(physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& parameter) { return "Device" + std::to_string(parameter.param); });

TEST(GpuXpbdWaterBackendTest, OtherBackendsWorldsHoldNoWater)
{
    const std::unique_ptr<PhysicsWorld> reference = create_physics_world({}, PhysicsBackendKind::REFERENCE);
    try
    {
        (void)gpu::create_water(*reference, {.domain = {.size_x = 8.0F, .size_z = 8.0F}});
        ADD_FAILURE() << "accepted";
    }
    catch (const gfx::BackendCapabilityError& error)
    {
        EXPECT_NE(std::string{error.what()}.find("WATER"), std::string::npos) << error.what();
        EXPECT_NE(std::string{error.what()}.find("REFERENCE"), std::string::npos) << error.what();
    }
}

} // namespace
