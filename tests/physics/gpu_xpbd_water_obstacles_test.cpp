// What stands in the GPU backend's water (docs/water-design.md A6), on each GPU of the machine with the Vulkan validation
// layers: the world's static and kinematic colliders. Rocks split rivers and floods rise over them; a bridge's deck above
// the water changes not one bit, its piers take the head their drag does; fences let through what their gaps are worth;
// gates hold water back and let it go; a block moves through a lake and the water stays the same; lakes stay at rest around
// all of them; the bed baked from the world's ground is the ground.
#include "water_test.hpp"

namespace
{

using namespace gfx::physics;
using namespace gfx::tests::water;
namespace gpu = gfx::physics::gpu_xpbd;
using gfx::Quaternion;
using gfx::Transform;
using gfx::Vector3;
using gpu::WaterPoint;

/// What stands in the water: its body and its collider.
struct Standing
{
    std::unique_ptr<RigidBody> body{};
    std::unique_ptr<Collider> collider{};
};

auto
stand(PhysicsWorld& world,
      std::shared_ptr<const Shape> shape,
      const Transform& pose,
      BodyKind kind = BodyKind::STATIC,
      const CollisionFilter& filter = {}) -> Standing
{
    Standing made{.body = world.create_rigid_body({.kind = kind, .pose = pose})};
    made.collider = made.body->add_collider({.shape = std::move(shape), .filter = filter});
    return made;
}

auto
box(float half_x,
    float half_y,
    float half_z) -> std::shared_ptr<const Shape>
{
    return make_shape(BoxShape{.half_extents = {half_x, half_y, half_z}});
}

auto
post(float radius) -> std::shared_ptr<const Shape>
{
    return make_shape(CylinderShape{.half_height = 3.0F, .radius = radius});
}

auto
turned(float angle) -> Quaternion
{
    return Quaternion::from_axis_angle({0.0F, 1.0F, 0.0F}, angle);
}

/// The cell holding a point.
auto
cell_at(const std::vector<Cell>& cells,
        float x,
        float z) -> Cell
{
    const auto found = std::ranges::find_if(cells, [x, z](const Cell& cell) { return std::abs(cell.x - x) <= 0.5F * cell.size && std::abs(cell.z - z) <= 0.5F * cell.size; });
    EXPECT_NE(found, cells.end()) << "no cell at (" << x << ", " << z << ")";
    return found == cells.end() ? Cell{} : *found;
}

/// Whether a line x passes through a cell.
auto
on_line(const Cell& cell,
        float x) -> bool
{
    return x >= cell.x - 0.5F * cell.size && x < cell.x + 0.5F * cell.size;
}

/// The discharge through the cells on the line x, in m³/s.
auto
discharge_at(const std::vector<Cell>& cells,
             float x) -> double
{
    double discharge = 0.0;
    for (const Cell& cell : cells)
    {
        discharge += on_line(cell, x) ? static_cast<double>(cell.momentum_x) * cell.size : 0.0;
    }
    return discharge;
}

/// The mean energy head (the surface and the velocity's) of the cells on the line x.
auto
head_at(const std::vector<Cell>& cells,
        float x) -> double
{
    double head = 0.0;
    double width = 0.0;
    for (const Cell& cell : cells)
    {
        if (on_line(cell, x) && cell.depth > 0.0F)
        {
            const double speed = std::hypot(cell.momentum_x, cell.momentum_z) / static_cast<double>(cell.depth);
            head += (static_cast<double>(cell.bed) + cell.depth + speed * speed / (2.0 * GRAVITY)) * cell.size;
            width += cell.size;
        }
    }
    return width > 0.0 ? head / width : 0.0;
}

/// Checks that two waters are the same to the last bit, and names the first value that is not.
void
expect_same(const std::vector<gpu::WaterTileContents>& first,
            const std::vector<gpu::WaterTileContents>& second)
{
    ASSERT_EQ(first.size(), second.size());
    for (std::size_t tile = 0; tile < first.size(); ++tile)
    {
        const gpu::WaterTileContents& one = first[tile];
        const gpu::WaterTileContents& other = second[tile];
        ASSERT_EQ(std::tie(one.level, one.minimum_x, one.minimum_z), std::tie(other.level, other.minimum_x, other.minimum_z));
        const auto expect_plane = [&](std::string_view name, const std::vector<float>& a, const std::vector<float>& b) {
            const auto found = std::ranges::mismatch(a, b);
            ASSERT_EQ(found.in1, a.end()) << name << " of cell " << std::distance(a.begin(), found.in1) << " of the tile of level " << one.level << " at (" << one.minimum_x << ", "
                                          << one.minimum_z << "): " << *found.in1 << " and " << *found.in2;
        };
        expect_plane("the bed", one.beds, other.beds);
        expect_plane("the floor", one.floors, other.floors);
        expect_plane("the share along x", one.open_x, other.open_x);
        expect_plane("the share along z", one.open_z, other.open_z);
        expect_plane("the depth", one.depths, other.depths);
        expect_plane("the momentum along x", one.momenta_x, other.momenta_x);
        expect_plane("the momentum along z", one.momenta_z, other.momenta_z);
    }
}

class GpuXpbdWaterObstaclesTest : public WaterTest
{
protected:
    /// 64 m x 64 m around the origin, as fine as 0.25 m, its bed 2 m down.
    static auto lake(std::string name) -> gpu::WaterDescription
    {
        return {.domain = {.minimum_x = -32.0F, .minimum_z = -32.0F, .size_x = 64.0F, .size_z = 64.0F},
                .coarsest_level = 3,
                .coarsen_delay = 0.25F,
                .bed = -2.0F,
                .still_speed = 0.0F, // (simulated whole though it rests)
                .parameters = {.manning_coefficient = 0.0F},
                .debug_name = std::move(name)};
    }

    /// A channel of 1 m cells, 64 m long and 8 m wide, along x.
    static auto coarse_channel(std::string name) -> gpu::WaterDescription
    {
        return {.domain = {.minimum_x = -32.0F, .minimum_z = 0.0F, .size_x = 64.0F, .size_z = 8.0F},
                .finest_cell_size = 1.0F,
                .coarsest_level = 0,
                .still_speed = 0.0F,
                .parameters = {.manning_coefficient = 0.0F},
                .debug_name = std::move(name)};
    }

    /// Adds a row of posts across such a channel at @p x, one in each cell.
    static void add_posts(PhysicsWorld& world,
                          float x,
                          float radius,
                          std::vector<Standing>& standing)
    {
        for (int row = 0; row < 8; ++row)
        {
            standing.push_back(stand(world, post(radius), {.position = {x, 1.0F, static_cast<float>(row) + 0.5F}}));
        }
    }
};

TEST_P(GpuXpbdWaterObstaclesTest, ARockSplitsARiver)
{
    // 1 m of water at 1.5 m/s around a round rock 4 m across, in a river 16 m wide.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const Standing rock = stand(*simulated, make_shape(CylinderShape{.half_height = 2.0F, .radius = 2.0F}), {});
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, {.domain = {.minimum_x = -32.0F, .minimum_z = -8.0F, .size_x = 64.0F, .size_z = 16.0F},
                                                                             .coarsest_level = 1,
                                                                             .parameters = {.manning_coefficient = 0.02F},
                                                                             .debug_name = "river with a rock"});
    (void)water->add_boundary({.kind = WaterBoundaryKind::INFLOW_DISCHARGE, .first = {-32.0F, -8.0F}, .second = {-32.0F, 8.0F}, .discharge = 24.0F});
    (void)water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = {32.0F, -8.0F}, .second = {32.0F, 8.0F}, .level = 1.0F, .sponge_width = 6.0F});
    water->fill({.level = 1.0F, .velocity = {.x = 1.5F}});
    simulated->step(STEP);
    const double start = water->statistics().volume;
    double given = 0.0;
    const auto advance = [&](int steps) {
        for (int step = 0; step < steps; ++step)
        {
            simulated->step(STEP);
            given += water->statistics().boundary_volume;
            ASSERT_EQ(water->statistics().non_finite_cells, 0U);
        }
    };
    advance(1800);

    // What passes, in the mean of a few seconds (the wake swings).
    constexpr int LOOKS = 12;
    std::array<double, 3> passing{};
    double beside = 0.0;
    double behind = 0.0;
    for (int look = 0; look < LOOKS; ++look)
    {
        advance(30);
        const std::vector<Cell> cells = cells_of(water->read_tiles());
        passing[0] += discharge_at(cells, -10.1F) / LOOKS;
        passing[1] += discharge_at(cells, 0.1F) / LOOKS;
        passing[2] += discharge_at(cells, 10.1F) / LOOKS;
        const Cell next = cell_at(cells, 0.1F, 3.1F);
        const Cell after = cell_at(cells, 3.6F, 0.1F);
        beside += static_cast<double>(next.momentum_x / next.depth) / LOOKS;
        behind += static_cast<double>(after.momentum_x / after.depth) / LOOKS;
        for (const Cell& cell : cells)
        {
            if (std::hypot(cell.x, cell.z) < 1.8F)
            {
                EXPECT_EQ(cell.depth, 0.0F) << "water in the rock at (" << cell.x << ", " << cell.z << ")";
                EXPECT_EQ(cell.size, 0.25F) << "coarse cells at the rock";
            }
        }
    }
    for (const double discharge : passing)
    {
        // (Beside the rock the means of cells differ a little from what passes their faces.)
        EXPECT_NEAR(discharge, 24.0, 1.2);
    }
    EXPECT_GT(beside, 1.8);
    EXPECT_LT(behind, 0.6);
    EXPECT_NEAR(water->statistics().volume - start, given, 2e-4 * start);
    EXPECT_EQ(water->statistics().obstacles, 1U);
    EXPECT_EQ(water->statistics().clamped_cells, 0U);
    RecordProperty("beside", std::to_string(beside));
    RecordProperty("behind", std::to_string(behind));
}

TEST_P(GpuXpbdWaterObstaclesTest, ABridgeAboveTheWaterChangesNotOneBit)
{
    // A dam breaks under a bridge whose deck stays above the water, and beside a wall of another layer: as without them.
    std::array<std::vector<gpu::WaterTileContents>, 2> left{};
    for (const bool bridged : {false, true})
    {
        const std::unique_ptr<PhysicsWorld> simulated = world();
        std::vector<Standing> standing;
        if (bridged)
        {
            standing.push_back(stand(*simulated, box(1.5F, 0.25F, 20.0F), {.position = {4.0F, 1.75F, 4.0F}, .orientation = turned(0.3F)}));
            standing.push_back(stand(*simulated, box(0.2F, 2.0F, 20.0F), {.position = {-6.0F, 0.0F, 0.0F}}, BodyKind::STATIC, {.category = LayerMask::LAYER_3}));
            standing.push_back(stand(*simulated, make_shape(SphereShape{.radius = 0.5F}), {.position = {10.0F, 3.0F, 4.0F}}, BodyKind::KINEMATIC));
        }
        gpu::WaterDescription description = lake("under a bridge");
        description.bed = 0.0F;
        description.obstacle_layers = ALL_LAYERS ^ LayerMask::LAYER_3;
        const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, description);
        water->fill({.area = rectangle(-33.0F, -33.0F, 0.0F, 33.0F), .level = 1.4F});
        water->fill({.area = rectangle(0.0F, -33.0F, 33.0F, 33.0F), .level = 0.4F});
        run(*simulated, 120);
        left[bridged ? 1 : 0] = water->read_tiles();
        EXPECT_EQ(water->statistics().obstacles, bridged ? 2U : 0U);
        EXPECT_LT(water->statistics().maximum_surface, 1.5F);
    }
    expect_same(left[0], left[1]);
}

TEST_P(GpuXpbdWaterObstaclesTest, PiersTakeTheHeadTheirDragDoes)
{
    // Piers a quarter of a cell wide in a row across a channel: the water's head falls there by C (1 - φ) / φ u² / 2g.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    std::vector<Standing> piers;
    add_posts(*simulated, 0.5F, 0.125F, piers);
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, coarse_channel("piers"));
    (void)water->add_boundary({.kind = WaterBoundaryKind::INFLOW_DISCHARGE, .first = {-32.0F, 0.0F}, .second = {-32.0F, 8.0F}, .discharge = 8.0F});
    (void)water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = {32.0F, 0.0F}, .second = {32.0F, 8.0F}, .level = 1.0F, .sponge_width = 10.0F});
    (void)water->add_region({.parameters = {.manning_coefficient = 0.0F, .form_drag_coefficient = 4.0F}});
    water->fill({.level = 1.0F, .velocity = {.x = 1.0F}});
    run(*simulated, 9000);
    const std::vector<Cell> cells = cells_of(water->read_tiles());
    const Cell among = cell_at(cells, 0.4F, 4.4F);
    const double speed = static_cast<double>(among.momentum_x) / among.depth;
    const double lost = head_at(cells, -4.6F) - head_at(cells, 5.4F);
    const double expected = 4.0 * (0.25 / 0.75) * speed * speed / (2.0 * GRAVITY);
    EXPECT_NEAR(discharge_at(cells, -4.6F), 8.0, 0.05);
    EXPECT_NEAR(discharge_at(cells, 5.4F), 8.0, 0.05);
    EXPECT_NEAR(lost, expected, 0.1 * expected);
    RecordProperty("lost", std::to_string(lost));
    RecordProperty("expected", std::to_string(expected));
}

TEST_P(GpuXpbdWaterObstaclesTest, FencesLetThroughWhatTheirGapsAreWorth)
{
    // A fence of posts thinner than a cell across the way from deep water to a drop: what passes is critical flow at the
    // head before it, through the open share of its width.
    for (const float radius : {0.125F, 0.25F, 0.375F})
    {
        const std::unique_ptr<PhysicsWorld> simulated = world();
        std::vector<Standing> fence;
        add_posts(*simulated, 0.5F, radius, fence);
        gpu::WaterDescription description = coarse_channel("fence");
        description.parameters.form_drag_coefficient = 0.0F;
        const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, description);
        std::vector<float> heights;
        for (std::size_t place = 0; place < std::size_t{64 * 8}; ++place)
        {
            heights.push_back(place % 64 < 33 ? 0.0F : -3.0F);
        }
        water->set_bathymetry({.minimum_x = -31.5F, .minimum_z = 0.5F, .spacing = 1.0F, .count_x = 64, .count_z = 8, .heights = heights});
        (void)water->add_boundary({.kind = WaterBoundaryKind::INFLOW_LEVEL, .first = {-32.0F, 0.0F}, .second = {-32.0F, 8.0F}, .level = 1.0F, .sponge_width = 8.0F});
        (void)water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = {32.0F, 0.0F}, .second = {32.0F, 8.0F}, .level = -2.0F, .sponge_width = 8.0F});
        water->fill({.area = rectangle(-33.0F, -1.0F, 1.0F, 9.0F), .level = 1.0F});
        water->fill({.area = rectangle(1.0F, -1.0F, 33.0F, 9.0F), .level = -2.0F});
        run(*simulated, 7200);
        const std::vector<gpu::WaterTileContents> tiles = water->read_tiles();
        const std::vector<Cell> cells = cells_of(tiles);
        const double share = 1.0 - 2.0 * static_cast<double>(radius);
        const double head = head_at(cells, -3.6F);
        const double worth = 8.0 * share * std::pow(2.0 / 3.0, 1.5) * std::sqrt(static_cast<double>(GRAVITY)) * std::pow(head, 1.5);
        const double passing = discharge_at(cells, -3.6F);
        EXPECT_NEAR(passing, worth, 0.05 * worth) << "posts " << 2.0F * radius << " m wide, a head of " << head << " m";
        for (const gpu::WaterTileContents& tile : tiles)
        {
            for (std::uint32_t index = 0; index < tile.open_x.size(); ++index)
            {
                const float x = tile.minimum_x + (static_cast<float>(index % WATER_TILE_CELLS) + 0.5F) * tile.cell_size;
                if (index / WATER_TILE_CELLS < tile.cells_z)
                {
                    const double open = std::abs(x - 0.5F) < 0.1F ? share : 1.0;
                    ASSERT_NEAR(tile.open_x[index], open, 1e-4) << x;
                    ASSERT_NEAR(tile.open_z[index], open, 1e-4) << x;
                }
            }
        }
        RecordProperty(std::format("discharge_{}", static_cast<int>(100.0 * share)), std::to_string(passing / worth));
    }
}

TEST_P(GpuXpbdWaterObstaclesTest, WhatPassesUnderADeckIsTheSameFromBothItsTiles)
{
    // A dam breaks under a deck on the border of two tiles; it stands in the deep water, and above the shallow one until the
    // wave is there. Each tile finds for itself what the deck leaves open at their border: in this small basin, the least
    // difference between the two would show as water made or lost.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const Standing deck = stand(*simulated, box(0.6F, 1.0F, 5.0F), {.position = {0.0F, 1.8F, 4.0F}});
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, {.domain = {.minimum_x = -8.0F, .size_x = 16.0F, .size_z = 8.0F},
                                                                             .coarsest_level = 0,
                                                                             .parameters = {.manning_coefficient = 0.0F},
                                                                             .debug_name = "under a deck"});
    water->fill({.area = rectangle(-9.0F, -1.0F, 0.0F, 9.0F), .level = 2.0F});
    water->fill({.area = rectangle(0.0F, -1.0F, 9.0F, 9.0F), .level = 0.5F});
    simulated->step(STEP);
    const double whole = water->statistics().volume;
    EXPECT_NEAR(whole, 64.0 * 2.5, 1e-4);
    float narrowest = 1.0F;
    for (int step = 0; step < 600; ++step)
    {
        simulated->step(STEP);
        ASSERT_NEAR(water->statistics().volume, whole, 3e-7 * whole) << "step " << step;
        if (step == 0)
        {
            for (const gpu::WaterTileContents& tile : water->read_tiles())
            {
                narrowest = std::min(narrowest, *std::ranges::min_element(tile.open_x));
            }
        }
    }
    EXPECT_NEAR(narrowest, 0.4F, 0.02F);
}

TEST_P(GpuXpbdWaterObstaclesTest, PostsNeedNoFinerTiles)
{
    // A forest of posts 0.2 m wide in a quiet lake: its tiles stay the coarsest ones, its water at rest.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    std::vector<Standing> posts;
    for (int index = 0; index < 100; ++index)
    {
        posts.push_back(stand(*simulated, post(0.1F), {.position = {-27.0F + 6.0F * static_cast<float>(index % 10), 0.0F, -27.0F + 6.0F * static_cast<float>(index / 10)}}));
    }
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, lake("posts"));
    water->fill({.level = 0.0F});
    run(*simulated, 60);
    const gpu::WaterStatistics now = water->statistics();
    EXPECT_EQ(now.level_tiles[3], now.active_tiles);
    EXPECT_EQ(now.maximum_speed, 0.0F);
    EXPECT_EQ(now.obstacles, 100U);
    std::ptrdiff_t narrowed_x = 0;
    std::ptrdiff_t narrowed_z = 0;
    for (const gpu::WaterTileContents& tile : water->read_tiles())
    {
        // (2 m cells.)
        narrowed_x += std::ranges::count_if(tile.open_x, [](float share) { return std::abs(share - 0.9F) < 1e-3F; });
        narrowed_z += std::ranges::count_if(tile.open_z, [](float share) { return std::abs(share - 0.9F) < 1e-3F; });
    }
    EXPECT_EQ(narrowed_x, 100);
    EXPECT_EQ(narrowed_z, 100);
}

TEST_P(GpuXpbdWaterObstaclesTest, AFloodRisesOverARockAndFallsBack)
{
    // A rock 1 m high in 0.5 m of water; the water outside rises to 1.5 m, then falls back.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    Standing rock = stand(*simulated, box(2.0F, 0.5F, 1.5F), {.position = {0.0F, 0.5F, 4.0F}});
    gpu::WaterDescription description = channel(true);
    description.parameters.manning_coefficient = 0.03F;
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, description);
    gpu::WaterBoundaryDescription outside{.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = {32.0F, 0.0F}, .second = {32.0F, 8.0F}, .level = 0.5F, .velocity = WaterPoint{}, .sponge_width = 8.0F};
    const WaterBoundaryHandle edge = water->add_boundary(outside);
    water->fill({.level = 0.5F});
    run(*simulated, 60);
    EXPECT_EQ(water->statistics().maximum_speed, 0.0F);
    const auto depths = [&] {
        const std::vector<Cell> cells = cells_of(water->read_tiles());
        return std::array{cell_at(cells, 0.1F, 4.1F).depth, cell_at(cells, -1.6F, 3.1F).depth, cell_at(cells, 6.1F, 4.1F).depth};
    };
    EXPECT_EQ(depths()[0], 0.0F);
    outside.level = 1.5F;
    water->update_boundary(edge, outside);
    run(*simulated, 3600);
    std::array<float, 3> now = depths();
    EXPECT_NEAR(now[0], 0.5F, 0.05F);
    EXPECT_NEAR(now[1], 0.5F, 0.05F);
    EXPECT_NEAR(now[2], 1.5F, 0.05F);
    outside.level = 0.5F;
    water->update_boundary(edge, outside);
    run(*simulated, 3600);
    now = depths();
    EXPECT_LT(now[0], 0.02F);
    EXPECT_LT(now[1], 0.02F);
    EXPECT_NEAR(now[2], 0.5F, 0.05F);

    // Taken away, it leaves the bed.
    rock.collider.reset();
    rock.body.reset();
    run(*simulated, 1800);
    now = depths();
    EXPECT_NEAR(now[0], 0.5F, 0.05F);
    EXPECT_NEAR(now[1], 0.5F, 0.05F);
    EXPECT_EQ(water->statistics().obstacles, 0U);
    EXPECT_EQ(water->statistics().clamped_cells, 0U);
}

TEST_P(GpuXpbdWaterObstaclesTest, WallsSlowTheWaterBesideThem)
{
    // A canal between two walls, falling 1 in 200: the cells beside the walls rub on them too, so that each cell's speed is
    // Manning's for its own hydraulic radius.
    constexpr float SLOPE = 0.005F;
    constexpr float ROUGHNESS = 0.03F;
    constexpr float DEPTH = 0.5F;
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const Standing first = stand(*simulated, box(40.0F, 4.0F, 1.0F), {});
    const Standing second = stand(*simulated, box(40.0F, 4.0F, 1.0F), {.position = {0.0F, 0.0F, 8.0F}});
    gpu::WaterDescription description = channel(true);
    description.parameters.manning_coefficient = ROUGHNESS;
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, description);
    water->set_bathymetry({.minimum_x = -32.0F, .minimum_z = 0.0F, .spacing = 64.0F, .count_x = 2, .count_z = 1, .heights = {32.0F * SLOPE, -32.0F * SLOPE}});
    const auto manning = [](float radius) { return std::pow(radius, 2.0F / 3.0F) * std::sqrt(SLOPE) / ROUGHNESS; };
    const float open = manning(DEPTH);
    const float beside = manning(DEPTH / (1.0F + DEPTH / 0.25F));
    (void)water->add_boundary({.kind = WaterBoundaryKind::INFLOW_DISCHARGE, .first = {-32.0F, 1.0F}, .second = {-32.0F, 7.0F}, .discharge = DEPTH * (5.5F * open + 0.5F * beside)});
    (void)water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = {32.0F, 1.0F}, .second = {32.0F, 7.0F}, .level = DEPTH - 32.0F * SLOPE, .sponge_width = 6.0F});
    for (float x = -32.0F; x < 32.0F; x += 4.0F)
    {
        water->fill({.area = rectangle(x, -1.0F, x + 4.0F, 9.0F), .level = DEPTH - (x + 2.0F) * SLOPE, .velocity = {.x = open}});
    }
    run(*simulated, 3600);
    const std::vector<Cell> cells = cells_of(water->read_tiles());
    for (const float x : {0.1F, 8.1F, 16.1F})
    {
        const Cell middle = cell_at(cells, x, 4.1F);
        const Cell low = cell_at(cells, x, 1.1F);
        const Cell high = cell_at(cells, x, 6.9F);
        EXPECT_NEAR(middle.momentum_x / middle.depth, open, 0.05F * open) << x;
        EXPECT_NEAR(low.momentum_x / low.depth, beside, 0.1F * beside) << x;
        EXPECT_NEAR(high.momentum_x / high.depth, beside, 0.1F * beside) << x;
        EXPECT_EQ(cell_at(cells, x, 0.6F).depth, 0.0F);
    }
}

TEST_P(GpuXpbdWaterObstaclesTest, GatesHoldWaterBackAndLetItGo)
{
    // A gate 10 cm thick across a channel between 1.5 m and 0.5 m of water, closed, raised, closed again.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const Transform closed{.position = {0.05F, 1.0F, 4.0F}};
    const Standing gate = stand(*simulated, box(0.05F, 1.5F, 5.0F), closed, BodyKind::KINEMATIC);
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, channel(true));
    water->fill({.area = reservoir(true), .level = 1.5F});
    water->fill({.area = rectangle(0.0F, -1.0F, 33.0F, 9.0F), .level = 0.5F});
    const auto upstream = [&] {
        double volume = 0.0;
        for (const Cell& cell : cells_of(water->read_tiles()))
        {
            volume += cell.x < 0.0F ? static_cast<double>(cell.depth) * cell.size * cell.size : 0.0;
        }
        return volume;
    };
    run(*simulated, 300);
    EXPECT_EQ(water->statistics().maximum_speed, 0.0F) << "water at rest behind a closed gate";
    EXPECT_EQ(upstream(), 32.0 * 8.0 * 1.5);
    const double whole = water->statistics().volume;

    // Raised: the dam breaks.
    gate.body->set_pose({.position = {0.05F, 4.0F, 4.0F}});
    run(*simulated, 60);
    const Stoker solution{1.5, 0.5};
    const double expected = 8.0 * solution.middle * solution.speed;
    EXPECT_NEAR(32.0 * 8.0 * 1.5 - upstream(), expected, 0.04 * expected);

    // Closed: no more passes.
    gate.body->set_pose(closed);
    simulated->step(STEP);
    const double held = upstream();
    run(*simulated, 300);
    EXPECT_NEAR(upstream(), held, 1e-3);
    EXPECT_NEAR(water->statistics().volume, whole, 1e-5 * whole);
    EXPECT_EQ(water->statistics().clamped_cells, 0U);
}

TEST_P(GpuXpbdWaterObstaclesTest, ABlockMovesThroughALakeAndTheWaterStays)
{
    // A kinematic block 3 m wide pushed through 2 m of water at 1.5 m/s, turning: the same water before and after.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const Standing block = stand(*simulated, box(1.5F, 2.0F, 1.0F), {.position = {-12.0F, -0.5F, 1.0F}}, BodyKind::KINEMATIC);
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, lake("block"));
    water->fill({.level = 0.0F});
    simulated->step(STEP);
    const double whole = water->statistics().volume;
    float highest = 0.0F;
    float fastest = 0.0F;
    for (int step = 1; step <= 960; ++step)
    {
        const float time = static_cast<float>(step) * STEP;
        block.body->move_kinematic({.position = {-12.0F + 1.5F * time, -0.5F, 1.0F}, .orientation = turned(0.4F * time)}, STEP);
        simulated->step(STEP);
        const gpu::WaterStatistics now = water->statistics();
        if (step % 60 == 0)
        {
            // (Beside the block: what its corners still hold stands in it.)
            for (const Cell& cell : cells_of(water->read_tiles()))
            {
                highest = std::hypot(cell.x - (-12.0F + 1.5F * time), cell.z - 1.0F) > 2.2F ? std::max(highest, cell.bed + cell.depth) : highest;
            }
        }
        fastest = std::max(fastest, now.maximum_speed);
        ASSERT_NEAR(now.volume, whole, 2e-5 * whole) << "step " << step;
        ASSERT_EQ(now.non_finite_cells, 0U) << "step " << step;
    }
    EXPECT_GT(highest, 0.05F) << "no bow wave";
    EXPECT_LT(highest, 0.4F);
    EXPECT_LT(fastest, 8.0F);
    EXPECT_EQ(water->statistics().clamped_cells, 0U);
    RecordProperty("highest", std::to_string(highest));
    RecordProperty("fastest", std::to_string(fastest));

    // Taken out: its place fills again, and the ground there is the bed.
    block.body->set_pose({.position = {0.0F, 20.0F, 0.0F}});
    run(*simulated, 300);
    for (const gpu::WaterTileContents& tile : water->read_tiles())
    {
        ASSERT_EQ(tile.floors, tile.beds);
        ASSERT_TRUE(std::ranges::all_of(tile.open_x, [](float share) { return share == 1.0F; }));
        ASSERT_TRUE(std::ranges::all_of(tile.depths, [](float depth) { return depth > 1.5F; }));
    }
    EXPECT_NEAR(water->statistics().volume, whole, 2e-5 * whole);
}

TEST_P(GpuXpbdWaterObstaclesTest, LakesStayAtRestAroundWhatStandsInThem)
{
    // Every kind of shape, static and kinematic, on the ground, hanging into the water, thin and thick: not a ripple.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::array corners{Vector3{-1.5F, -2.0F, -1.0F}, Vector3{1.0F, -2.0F, -1.5F}, Vector3{1.5F, -2.0F, 1.0F}, Vector3{-1.0F, -2.0F, 1.5F}, Vector3{0.2F, 1.0F, 0.1F}};
    const std::shared_ptr<const Shape> hull = make_shape(HullShape::from_points(corners));
    const std::shared_ptr<const Shape> table = make_shape(CompoundShape{{CompoundChild{.shape = box(2.0F, 0.2F, 2.0F)},
                                                                         CompoundChild{.shape = post(0.1F), .pose = {.position = {-1.8F, -1.0F, -1.8F}}},
                                                                         CompoundChild{.shape = post(0.4F), .pose = {.position = {1.5F, -1.0F, 1.5F}}}}});
    const Quaternion lying = Quaternion::from_axis_angle({1.0F, 0.0F, 0.0F}, 1.5707964F);
    std::vector<Standing> standing;
    standing.push_back(stand(*simulated, hull, {.position = {-20.0F, 0.0F, -20.0F}, .orientation = turned(0.7F)}));
    standing.push_back(stand(*simulated, table, {.position = {-5.0F, 0.1F, -20.0F}, .orientation = turned(0.2F)}));
    standing.push_back(stand(*simulated, make_shape(SphereShape{.radius = 1.5F}), {.position = {10.0F, 0.5F, -20.0F}}));
    standing.push_back(stand(*simulated, make_shape(SphereShape{.radius = 1.5F}), {.position = {20.0F, -1.9F, -20.0F}}, BodyKind::KINEMATIC));
    standing.push_back(stand(*simulated, make_shape(CapsuleShape{.half_height = 4.0F, .radius = 0.3F}), {.position = {-20.0F, -1.6F, 0.0F}, .orientation = lying}));
    standing.push_back(stand(*simulated, make_shape(ConeShape{.half_height = 1.5F, .radius = 2.0F}), {.position = {-5.0F, -0.5F, 0.0F}}));
    standing.push_back(stand(*simulated, box(6.0F, 2.5F, 0.1F), {.position = {10.0F, -1.0F, 0.0F}, .orientation = turned(0.5F)}));
    standing.push_back(stand(*simulated, box(5.0F, 2.5F, 0.08F), {.position = {10.0F, -1.0F, 15.0F}, .orientation = turned(-0.9F)}, BodyKind::KINEMATIC));
    standing.push_back(stand(*simulated, box(1.5F, 0.4F, 1.5F), {.position = {-15.0F, -0.3F, 15.0F}}, BodyKind::KINEMATIC));
    standing.push_back(stand(*simulated, make_shape(BoxShape{.half_extents = {1.0F, 1.5F, 1.0F}, .radius = 0.2F}), {.position = {-25.0F, -1.0F, 20.0F}, .orientation = turned(0.3F)}, BodyKind::KINEMATIC));
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, lake("lake with obstacles"));
    water->fill({.level = 0.0F});
    simulated->step(STEP);
    const double whole = water->statistics().volume;
    for (int step = 0; step < 240; ++step)
    {
        simulated->step(STEP);
        const gpu::WaterStatistics now = water->statistics();
        ASSERT_EQ(now.maximum_speed, 0.0F) << "step " << step;
        ASSERT_EQ(now.minimum_surface, 0.0F) << "step " << step;
        ASSERT_EQ(now.maximum_surface, 0.0F) << "step " << step;
        ASSERT_NEAR(now.volume, whole, 1e-6 * whole) << "step " << step;
    }
    EXPECT_EQ(water->statistics().obstacles, 12U);
    const std::vector<Cell> cells = cells_of(water->read_tiles());
    EXPECT_EQ(cell_at(cells, -5.1F, 0.1F).depth, 0.0F) << "water in the cone";
    EXPECT_EQ(cell_at(cells, 10.0F, 0.0F).depth, 0.0F) << "water in the wall";
    EXPECT_GT(cell_at(cells, -15.1F, 15.1F).depth, 1.9F) << "the ground risen to what hangs above it";
}

TEST_P(GpuXpbdWaterObstaclesTest, WaterRunsAroundObstaclesWithoutLossTheSameWayTwice)
{
    // A dam breaks around a block, a post, a deck hanging to near the bed over several tiles and a moving wall: not a liter is
    // made or lost (what a face lets through is the same from both its tiles), and the second run has the first one's bits.
    std::array<std::vector<gpu::WaterTileContents>, 2> left{};
    for (std::vector<gpu::WaterTileContents>& tiles : left)
    {
        const std::unique_ptr<PhysicsWorld> simulated = world();
        std::vector<Standing> standing;
        standing.push_back(stand(*simulated, box(1.0F, 3.0F, 2.0F), {.position = {4.0F, -1.0F, 3.0F}, .orientation = turned(0.6F)}));
        standing.push_back(stand(*simulated, post(0.08F), {.position = {2.0F, -1.0F, -3.0F}}));
        standing.push_back(stand(*simulated, box(12.0F, 1.3F, 1.0F), {.position = {0.0F, -0.3F, -8.0F}}));
        const Standing& moving = standing.emplace_back(stand(*simulated, box(0.8F, 2.0F, 0.1F), {.position = {-6.0F, -1.0F, 0.0F}}, BodyKind::KINEMATIC));
        const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, lake("twice"));
        water->fill({.area = rectangle(-33.0F, -33.0F, 0.0F, 33.0F), .level = 0.0F});
        water->fill({.area = rectangle(0.0F, -33.0F, 33.0F, 33.0F), .level = -1.0F});
        double whole = 0.0;
        for (int step = 1; step <= 180; ++step)
        {
            const float time = static_cast<float>(step) * STEP;
            moving.body->move_kinematic({.position = {-6.0F + 2.0F * time, -1.0F, 0.0F}, .orientation = turned(time)}, STEP);
            simulated->step(STEP);
            whole = step == 1 ? water->statistics().volume : whole;
            ASSERT_NEAR(water->statistics().volume, whole, 1e-6 * whole) << "step " << step;
        }
        EXPECT_EQ(water->statistics().clamped_cells, 0U);
        tiles = water->read_tiles();
    }
    EXPECT_FALSE(left[0].empty());
    expect_same(left[0], left[1]);
}

TEST_P(GpuXpbdWaterObstaclesTest, GroundWaterMayRiseOverKeepsItsTiles)
{
    // A river's bed beside a plain that floods to 1 m: the plain's tiles are there before the water, as coarse as may be.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    gpu::WaterDescription description = lake("flood plain");
    description.bed = 0.5F;
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, description);
    water->set_bathymetry({.minimum_x = -30.0F, .minimum_z = -32.0F, .spacing = 4.0F, .count_x = 3, .count_z = 17, .heights = std::vector<float>(std::size_t{3 * 17}, -1.0F)});
    water->fill({.area = rectangle(-33.0F, -33.0F, -19.0F, 33.0F), .level = 0.0F});
    run(*simulated, 60);
    const std::uint32_t without = water->statistics().active_tiles;
    const WaterRegionHandle plain = water->add_region({.area = rectangle(-33.0F, -33.0F, 20.0F, 33.0F), .parameters = {.manning_coefficient = 0.0F}, .flood_level = 1.0F});
    run(*simulated, 120);
    const gpu::WaterStatistics kept = water->statistics();
    EXPECT_GT(kept.active_tiles, without);
    float covered = 0.0F;
    for (const gpu::WaterTileContents& tile : water->read_tiles())
    {
        covered += tile.cell_size * tile.cell_size * static_cast<float>(tile.cells_x * tile.cells_z);
    }
    EXPECT_GE(covered, 52.0F * 64.0F);
    EXPECT_EQ(kept.maximum_speed, 0.0F);
    water->remove_region(plain);
    run(*simulated, 60);
    EXPECT_EQ(water->statistics().active_tiles, without);
}

TEST_P(GpuXpbdWaterObstaclesTest, TheBakedBedIsTheGround)
{
    // Hills of triangles, a slab on them, and a rock of another layer that is none of the ground.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const auto hills = [](float x, float z) { return 0.4F * std::sin(0.5F * x) + 0.3F * std::cos(0.4F * z); };
    std::vector<Vector3> vertices;
    std::vector<std::array<std::uint32_t, 3>> triangles;
    constexpr std::uint32_t SIDE = 41;
    for (std::uint32_t index = 0; index < SIDE * SIDE; ++index)
    {
        const float x = -10.0F + 0.5F * static_cast<float>(index % SIDE);
        const float z = -10.0F + 0.5F * static_cast<float>(index / SIDE);
        vertices.push_back({x, hills(x, z), z});
        if (index % SIDE + 1 < SIDE && index / SIDE + 1 < SIDE)
        {
            triangles.push_back({index, index + SIDE, index + 1});
            triangles.push_back({index + 1, index + SIDE, index + SIDE + 1});
        }
    }
    const Standing ground = stand(*simulated, make_shape(TriangleMeshShape{{.vertices = vertices, .triangles = triangles}}), {});
    const Standing slab = stand(*simulated, box(1.0F, 1.0F, 1.0F), {.position = {5.0F, 1.0F, 5.0F}});
    const Standing rock = stand(*simulated, box(1.0F, 3.0F, 1.0F), {.position = {-5.0F, 0.0F, -5.0F}}, BodyKind::STATIC, {.category = LayerMask::LAYER_3});
    simulated->step(STEP);
    const gpu::WaterDomain area{.minimum_x = -10.0F, .minimum_z = -10.0F, .size_x = 24.0F, .size_z = 20.0F};
    const gpu::Bathymetry bed = gpu::bake_bathymetry(*simulated, {.area = area, .spacing = 0.5F, .layers = ALL_LAYERS ^ LayerMask::LAYER_3, .missing = -7.0F});
    ASSERT_EQ(bed.count_x, 49U);
    ASSERT_EQ(bed.count_z, 41U);
    for (std::uint32_t index = 0; index < bed.heights.size(); ++index)
    {
        // (Not on the mesh's rim or the slab's edges, where a ray may pass on either side.)
        const float x = bed.minimum_x + bed.spacing * static_cast<float>(index % bed.count_x);
        const float z = bed.minimum_z + bed.spacing * static_cast<float>(index / bed.count_x);
        const float from_slab = std::max(std::abs(x - 5.0F), std::abs(z - 5.0F));
        if (std::abs(from_slab - 1.0F) < 0.1F || std::abs(std::abs(x) - 10.0F) < 0.1F || std::abs(z) > 9.9F)
        {
            continue;
        }
        const float expected = x > 10.0F ? -7.0F : (from_slab < 1.0F ? 2.0F : hills(x, z));
        ASSERT_NEAR(bed.heights[index], expected, 2e-3F) << "(" << x << ", " << z << ")";
    }

    // As a water's bed: the mesh is no obstacle, the slab stands on it all the same.
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, {.domain = {.minimum_x = -8.0F, .minimum_z = -8.0F, .size_x = 16.0F, .size_z = 16.0F},
                                                                             .coarsest_level = 1,
                                                                             .obstacle_layers = ALL_LAYERS ^ LayerMask::LAYER_3});
    water->set_bathymetry(bed);
    water->fill({.level = 0.75F});
    run(*simulated, 30);
    EXPECT_EQ(water->statistics().maximum_speed, 0.0F);
    EXPECT_EQ(water->statistics().obstacles, 1U);
    EXPECT_THROW((void)gpu::bake_bathymetry(*simulated, {.area = area, .spacing = 0.0F}), PhysicsError);
    EXPECT_THROW((void)gpu::bake_bathymetry(*simulated, {.area = {}, .spacing = 1.0F}), PhysicsError);
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         GpuXpbdWaterObstaclesTest,
                         testing::ValuesIn(physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& parameter) { return "Device" + std::to_string(parameter.param); });

} // namespace
