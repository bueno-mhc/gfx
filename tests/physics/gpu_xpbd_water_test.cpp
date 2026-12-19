// The GPU backend's water (docs/water-design.md), on each GPU of the machine with the Vulkan validation layers: a lake
// over a bumpy bed with dry islands stays at rest to the last bit, dam breaks follow Ritter's (dry bed) and Stoker's (wet
// bed) solutions along both axes, a closed basin keeps its water, a square column collapses symmetrically, the same steps
// give the same bits, steps whose water outruns its updates are run again with more, beds and fills land where they are
// described, bodies move as without it, and what cannot be simulated is refused.
#include "vulkan_test.hpp"

import gfx.physics;
import gfx.physics.gpu_xpbd;

namespace
{

using namespace gfx::physics;
namespace gpu = gfx::physics::gpu_xpbd;
using gpu::WaterPoint;

constexpr float STEP = 1.0F / 60.0F;
constexpr float GRAVITY = 9.81F;

/// Every physical device of the machine that runs gfx.
auto
physical_devices() -> std::vector<std::size_t>
{
    return gfx::tests::usable_physical_devices();
}

/// A rectangle's corners.
auto
rectangle(float minimum_x,
          float minimum_z,
          float maximum_x,
          float maximum_z) -> std::vector<WaterPoint>
{
    return {{.x = minimum_x, .z = minimum_z}, {.x = maximum_x, .z = minimum_z}, {.x = maximum_x, .z = maximum_z}, {.x = minimum_x, .z = maximum_z}};
}

/// A cell read back: its center, bed, depth and momentum.
struct Cell
{
    float x = 0.0F;
    float z = 0.0F;
    float size = 0.0F;
    float bed = 0.0F;
    float depth = 0.0F;
    float momentum_x = 0.0F;
    float momentum_z = 0.0F;
};

/// Every cell of @p tiles.
auto
cells_of(const std::vector<gpu::WaterTileContents>& tiles) -> std::vector<Cell>
{
    std::vector<Cell> cells;
    for (const gpu::WaterTileContents& tile : tiles)
    {
        for (std::uint32_t index = 0; index < tile.depths.size(); ++index)
        {
            cells.push_back({.x = tile.minimum_x + (static_cast<float>(index % WATER_TILE_CELLS) + 0.5F) * tile.cell_size,
                             .z = tile.minimum_z + (static_cast<float>(index / WATER_TILE_CELLS) + 0.5F) * tile.cell_size,
                             .size = tile.cell_size,
                             .bed = tile.beds[index],
                             .depth = tile.depths[index],
                             .momentum_x = tile.momenta_x[index],
                             .momentum_z = tile.momenta_z[index]});
        }
    }
    return cells;
}

/// The volume of @p cells.
auto
volume_of(const std::vector<Cell>& cells) -> double
{
    double volume = 0.0;
    for (const Cell& cell : cells)
    {
        volume += static_cast<double>(cell.depth) * cell.size * cell.size;
    }
    return volume;
}

/// The depth @p distance meters beyond a dam of @p upstream meters of water over a dry bed, @p time seconds after it broke
/// (Ritter 1892).
auto
ritter_depth(double upstream,
             double distance,
             double time) -> double
{
    const double wave = std::sqrt(GRAVITY * upstream);
    const double place = distance / time;
    if (place <= -wave)
    {
        return upstream;
    }
    if (place >= 2.0 * wave)
    {
        return 0.0;
    }
    const double speed = 2.0 * wave - place;
    return speed * speed / (9.0 * GRAVITY);
}

/// Stoker's solution (1957) of a dam of @p upstream meters breaking over @p downstream meters of still water: the depth
/// between the rarefaction and the shock, the water's speed there and the shock's.
struct Stoker
{
    double upstream = 0.0;
    double downstream = 0.0;
    double middle = 0.0;
    double speed = 0.0;
    double shock = 0.0;

    Stoker(double above,
           double below)
        : upstream{above}
        , downstream{below}
    {
        // The depth at which the speed behind the rarefaction is the one behind the shock.
        double low = below;
        double high = above;
        for (int step = 0; step < 100; ++step)
        {
            middle = 0.5 * (low + high);
            const double behind_rarefaction = 2.0 * (std::sqrt(GRAVITY * above) - std::sqrt(GRAVITY * middle));
            const double behind_shock = (middle - below) * std::sqrt(0.5 * GRAVITY * (1.0 / middle + 1.0 / below));
            (behind_rarefaction > behind_shock ? low : high) = middle;
            speed = behind_rarefaction;
        }
        shock = middle * speed / (middle - below);
    }

    [[nodiscard]] auto depth(double distance,
                             double time) const -> double
    {
        const double wave = std::sqrt(GRAVITY * upstream);
        const double place = distance / time;
        if (place <= -wave)
        {
            return upstream;
        }
        if (place <= speed - std::sqrt(GRAVITY * middle))
        {
            const double behind = 2.0 * wave - place;
            return behind * behind / (9.0 * GRAVITY);
        }
        return place <= shock ? middle : downstream;
    }
};

/// A world on each GPU, with the validation layers.
class GpuXpbdWaterTest : public gfx::tests::VulkanDeviceTest,
                         public testing::WithParamInterface<std::size_t>
{
protected:
    [[nodiscard]] auto physical_device() -> gfx::PhysicalDevice& override
    {
        return m_instance->physical_device(GetParam());
    }

    [[nodiscard]] auto world(std::uint32_t sub_steps = 4) -> std::unique_ptr<PhysicsWorld>
    {
        return gpu::create_physics_world({.gravity = {.y = -GRAVITY}, .solver = {.sub_steps = sub_steps}}, *m_device);
    }

    static void run(PhysicsWorld& world,
                    std::uint32_t steps)
    {
        for (std::uint32_t step = 0; step < steps; ++step)
        {
            world.step(STEP);
        }
    }

    /// A channel 64 m long and 8 m wide of 0.25 m cells, the dam across its middle (@p along_x: the water runs along x).
    static auto channel(bool along_x) -> gpu::WaterDescription
    {
        const gpu::WaterDomain domain = along_x ? gpu::WaterDomain{.minimum_x = -32.0F, .minimum_z = 0.0F, .size_x = 64.0F, .size_z = 8.0F}
                                                : gpu::WaterDomain{.minimum_x = 0.0F, .minimum_z = -32.0F, .size_x = 8.0F, .size_z = 64.0F};
        return {.domain = domain, .coarsest_level = 0, .parameters = {.manning_coefficient = 0.0F}, .debug_name = "channel"};
    }

    /// The reservoir of a channel's dam.
    static auto reservoir(bool along_x) -> std::vector<WaterPoint>
    {
        return along_x ? rectangle(-33.0F, -1.0F, 0.0F, 9.0F) : rectangle(-1.0F, -33.0F, 9.0F, 0.0F);
    }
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
        *simulated, {.domain = {.minimum_x = -8.0F, .minimum_z = -8.0F, .size_x = 16.0F, .size_z = 16.0F}, .coarsest_level = 0, .debug_name = "lake"});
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
    simulated->step(1e-6F);
    const std::vector<gpu::WaterTileContents> tiles = water->read_tiles();
    ASSERT_EQ(tiles.size(), 2U) << "15 m x 7 m rounded up to 16 m x 8 m";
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

TEST_P(GpuXpbdWaterTest, BodiesMoveAsWithoutIt)
{
    // A box falls onto a floor in two worlds, one holding a water running beside it: the same bits; the water's passes are
    // timed as a phase of their own.
    std::vector<RigidBodyState> states;
    for (const bool with_water : {false, true})
    {
        const std::unique_ptr<PhysicsWorld> simulated = world();
        std::unique_ptr<gpu::Water> water;
        if (with_water)
        {
            water = gpu::create_water(*simulated, channel(true));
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
