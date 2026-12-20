// The world's dynamic bodies in the GPU backend's water (docs/water-design.md A8), on each GPU of the machine with the
// Vulkan validation layers: what lifts them is the weight of the water they displace, whatever their shape and however they
// lean; they float or sink by their density, right themselves, drift with a river and come to rest; the water makes way
// for them and none is lost; what they lose to it, it gains; they sleep on a lake and wake when it changes.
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

/// A body in the water and its collider.
struct Floating
{
    std::unique_ptr<RigidBody> body{};
    std::unique_ptr<Collider> collider{};

    [[nodiscard]] auto position() const -> Vector3
    {
        return body->state().pose.position;
    }

    [[nodiscard]] auto speed() const -> float
    {
        return length(body->state().linear_velocity);
    }
};

auto
put(PhysicsWorld& world,
    std::shared_ptr<const Shape> shape,
    float density,
    const RigidBodyDescription& body = {},
    const CollisionFilter& filter = {}) -> Floating
{
    Floating made{.body = world.create_rigid_body(body)};
    made.collider = made.body->add_collider({.shape = std::move(shape), .density = density, .filter = filter});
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
ball(float radius) -> std::shared_ptr<const Shape>
{
    return make_shape(SphereShape{.radius = radius});
}

/// A vector as text.
auto
text(Vector3 vector) -> std::string
{
    return std::format("({}, {}, {})", vector.x, vector.y, vector.z);
}

/// The state of a body among those in the water.
auto
in_water(const gpu::Water& water,
         const Floating& floating) -> std::optional<gpu::WaterBodyState>
{
    const std::vector<gpu::WaterBodyState> bodies = water.bodies();
    const auto found = std::ranges::find(bodies, floating.body->handle(), &gpu::WaterBodyState::body);
    return found != bodies.end() ? std::optional{*found} : std::nullopt;
}

/// How far the water reaches above each cell's floor: its depth and what the bodies take of it.
auto
surfaces_of(const std::vector<gpu::WaterTileContents>& tiles) -> std::vector<Cell>
{
    std::vector<Cell> cells = cells_of(tiles);
    std::size_t cell = 0;
    for (const gpu::WaterTileContents& tile : tiles)
    {
        for (std::uint32_t index = 0; index < tile.depths.size(); ++index)
        {
            if (index % WATER_TILE_CELLS < tile.cells_x && index / WATER_TILE_CELLS < tile.cells_z)
            {
                cells[cell].bed = tile.floors[index] + tile.displacements[index];
                ++cell;
            }
        }
    }
    return cells;
}

class GpuXpbdWaterBodiesTest : public WaterTest
{
protected:
    /// A closed lake around the origin, its bed @p depth meters down, its cells of 0.25 m.
    static auto lake(std::string name,
                     float size,
                     float depth = 2.0F) -> gpu::WaterDescription
    {
        return {.domain = {.minimum_x = -0.5F * size, .minimum_z = -0.5F * size, .size_x = size, .size_z = size},
                .coarsest_level = 0,
                .obstacle_layers = ~LayerMask::LAYER_2,
                .bed = -depth,
                .parameters = {.manning_coefficient = 0.0F},
                .debug_name = std::move(name)};
    }

    /// Lets a lake's waves out over its sides: what floats in it is not rocked by those it made long before.
    static auto open_sides(gpu::Water& water,
                           float size) -> void
    {
        const float half = 0.5F * size;
        const std::array<WaterPoint, 4> corners{{{-half, -half}, {half, -half}, {half, half}, {-half, half}}};
        for (std::size_t side = 0; side < corners.size(); ++side)
        {
            (void)water.add_boundary(
                {.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = corners[side], .second = corners[(side + 1) % corners.size()], .level = 0.0F, .sponge_width = 4.0F});
        }
    }

    /// Solid ground, its top at @p height (not an obstacle in the water: LAYER_2).
    static auto ground(PhysicsWorld& world,
                       float height) -> Floating
    {
        return put(world, box(40.0F, 1.0F, 40.0F), 1000.0F, {.kind = BodyKind::STATIC, .pose = {.position = {0.0F, height - 1.0F, 0.0F}}}, {.category = LayerMask::LAYER_2});
    }
};

/// Whether a point of a convex shape's frame lies in it.
auto
holds(const Shape& shape,
      Vector3 point) -> bool
{
    const float across = std::hypot(point.x, point.z);
    if (const auto* sphere = shape.get_if<SphereShape>())
    {
        return length(point) <= sphere->radius;
    }
    if (const auto* capsule = shape.get_if<CapsuleShape>())
    {
        return std::hypot(across, std::max(std::abs(point.y) - capsule->half_height, 0.0F)) <= capsule->radius;
    }
    if (const auto* cylinder = shape.get_if<CylinderShape>())
    {
        return across <= cylinder->radius && std::abs(point.y) <= cylinder->half_height;
    }
    if (const auto* cone = shape.get_if<ConeShape>())
    {
        return std::abs(point.y) <= cone->half_height && across <= cone->radius * (cone->half_height - point.y) / (2.0F * cone->half_height);
    }
    if (const auto* solid = shape.get_if<BoxShape>())
    {
        return std::abs(point.x) <= solid->half_extents.x && std::abs(point.y) <= solid->half_extents.y && std::abs(point.z) <= solid->half_extents.z;
    }
    if (const auto* hull = shape.get_if<HullShape>())
    {
        return std::ranges::all_of(hull->view().planes, [point](const Plane& plane) { return dot(plane.normal, point) <= plane.distance; });
    }
    if (const auto* compound = shape.get_if<CompoundShape>())
    {
        return std::ranges::any_of(compound->children(), [point](const CompoundChild& child) { return holds(*child.shape, transform_point(inverse(child.pose), point)); });
    }
    return false;
}

/// The volume of a shape under y = 0 and its center, by a fine grid.
auto
submerged(const Shape& shape,
          const Transform& pose) -> std::pair<double, Vector3>
{
    constexpr int COUNT = 72;
    const Aabb bounds = shape.bounds({});
    const Vector3 cell = (bounds.maximum - bounds.minimum) / static_cast<float>(COUNT);
    std::array<double, 3> sum{};
    std::size_t under = 0;
    for (int index = 0; index < COUNT * COUNT * COUNT; ++index)
    {
        const Vector3 local{bounds.minimum.x + (static_cast<float>(index % COUNT) + 0.5F) * cell.x, bounds.minimum.y + (static_cast<float>(index / COUNT % COUNT) + 0.5F) * cell.y,
                            bounds.minimum.z + (static_cast<float>(index / (COUNT * COUNT)) + 0.5F) * cell.z};
        const Vector3 point = transform_point(pose, local);
        if (point.y <= 0.0F && holds(shape, local))
        {
            sum[0] += static_cast<double>(point.x);
            sum[1] += static_cast<double>(point.y);
            sum[2] += static_cast<double>(point.z);
            ++under;
        }
    }
    const double volume = static_cast<double>(under) * cell.x * cell.y * cell.z;
    const double count = std::max(static_cast<double>(under), 1.0);
    return {volume, {static_cast<float>(sum[0] / count), static_cast<float>(sum[1] / count), static_cast<float>(sum[2] / count)}};
}

TEST_P(GpuXpbdWaterBodiesTest, EveryShapeIsLiftedByTheWeightOfTheWaterItDisplaces)
{
    // Each shape in still water, leaning as it may, half out of it or under it: the volume under the surface and the moment of
    // its lift, against a fine grid over the shape.
    std::vector<Vector3> corners;
    std::mt19937 engine{20251220};
    std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
    for (int corner = 0; corner < 24; ++corner)
    {
        corners.push_back(normalized(Vector3{unit(engine), unit(engine), unit(engine)}) * 0.6F);
    }
    const std::shared_ptr<const Shape> hull = make_shape(HullShape::from_points(corners));
    const std::array shapes{ball(0.6F),
                            make_shape(CapsuleShape{.half_height = 0.5F, .radius = 0.35F}),
                            make_shape(CylinderShape{.half_height = 0.4F, .radius = 0.5F}),
                            make_shape(ConeShape{.half_height = 0.6F, .radius = 0.6F}),
                            box(0.8F, 0.3F, 0.5F),
                            hull,
                            make_shape(CompoundShape{{{.shape = box(0.9F, 0.15F, 0.4F)}, {.shape = ball(0.35F), .pose = {.position = {0.5F, 0.5F, 0.0F}}}}})};
    const std::unique_ptr<PhysicsWorld> simulated = world(1);
    const gpu::WaterDomain domain{.minimum_x = 0.0F, .minimum_z = 0.0F, .size_x = 32.0F, .size_z = 48.0F};
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, {.domain = domain, .coarsest_level = 0, .bed = -4.0F, .debug_name = "shapes"});
    water->fill({.level = 0.0F});
    std::vector<Floating> floating;
    std::vector<Transform> poses;
    for (std::size_t index = 0; index < 4 * shapes.size(); ++index)
    {
        const Transform pose{.position = {4.0F + 8.0F * static_cast<float>(index % 4), 0.45F * unit(engine), 3.0F + 6.5F * static_cast<float>(index / 4)},
                             .orientation = normalized(Quaternion{unit(engine), unit(engine), unit(engine), unit(engine)})};
        poses.push_back(pose);
        floating.push_back(put(*simulated, shapes[index / 4], 700.0F, {.pose = pose}));
    }
    simulated->step(STEP);
    ASSERT_EQ(water->bodies().size(), floating.size());
    float worst = 0.0F;
    for (std::size_t index = 0; index < floating.size(); ++index)
    {
        const Shape& shape = *shapes[index / 4];
        const std::optional<gpu::WaterBodyState> state = in_water(*water, floating[index]);
        ASSERT_TRUE(state.has_value()) << index;
        const auto [volume, center] = submerged(shape, poses[index]);
        const MassProperties whole = shape.mass_properties(1.0F);
        EXPECT_NEAR(state->submerged_volume, volume, 0.02 * whole.mass) << to_string(shape.kind()) << " " << index;
        EXPECT_NEAR(state->submerged_share, volume / whole.mass, 0.02) << to_string(shape.kind()) << " " << index;
        EXPECT_EQ(state->surface, 0.0F);
        EXPECT_FLOAT_EQ(state->force.y, WATER_DENSITY * GRAVITY * state->submerged_volume);
        EXPECT_EQ(state->force.x, 0.0F);
        EXPECT_EQ(state->force.z, 0.0F);
        // The moment about the center of mass: that of the lift at the volume's center.
        const Vector3 arm = center - transform_point(poses[index], whole.center_of_mass);
        const Vector3 moment = cross(arm, Vector3{0.0F, state->force.y, 0.0F});
        const float off = length(state->torque - moment) / std::max(state->force.y, 1.0F);
        worst = std::max(worst, off);
        EXPECT_LT(off, 0.02F) << to_string(shape.kind()) << " " << index << ": " << text(state->torque) << " N m, " << text(moment) << " by the grid";
        EXPECT_GT(state->added_mass, 0.3F * WATER_DENSITY * state->submerged_volume);
    }
    RecordProperty("worst_arm", std::to_string(worst));

    // The cells around each hold as much as it displaces, whatever part of them it covers (but for the rounding of each to
    // WATER_BED_QUANTUM).
    std::vector<double> held(floating.size());
    for (const gpu::WaterTileContents& tile : water->read_tiles())
    {
        for (std::size_t cell = 0; cell < tile.displacements.size(); ++cell)
        {
            const float x = tile.minimum_x + (static_cast<float>(cell % WATER_TILE_CELLS) + 0.5F) * tile.cell_size;
            const float z = tile.minimum_z + (static_cast<float>(cell / WATER_TILE_CELLS) + 0.5F) * tile.cell_size;
            const auto nearest = std::ranges::min_element(poses, {}, [x, z](const Transform& pose) { return std::hypot(pose.position.x - x, pose.position.z - z); });
            held[static_cast<std::size_t>(nearest - poses.begin())] += static_cast<double>(tile.displacements[cell]) * tile.cell_size * tile.cell_size;
        }
    }
    double displaced = 0.0;
    for (std::size_t index = 0; index < floating.size(); ++index)
    {
        const double volume = in_water(*water, floating[index])->submerged_volume;
        displaced += volume;
        EXPECT_NEAR(held[index], volume, 1e-3 * volume + 1e-4) << to_string(shapes[index / 4]->kind()) << " " << index;
    }
    EXPECT_NEAR(water->statistics().displaced_volume, displaced, 1e-5 * displaced);
    EXPECT_EQ(water->statistics().bodies, floating.size());
}

TEST_P(GpuXpbdWaterBodiesTest, BallsFloatOrSinkByTheirDensity)
{
    // Dropped from just above: one half as heavy as water floats half in it, one a tenth as heavy on it, one nine tenths as
    // heavy almost under; one twice as heavy lies on the ground. (None may sleep: it would stay a wave's height off its place.)
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const Floating bottom = ground(*simulated, -2.0F);
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, lake("balls", 24.0F));
    open_sides(*water, 24.0F);
    water->fill({.level = 0.0F});
    const std::array densities{100.0F, 500.0F, 900.0F, 2000.0F};
    std::vector<Floating> balls;
    for (std::size_t index = 0; index < densities.size(); ++index)
    {
        balls.push_back(put(*simulated, ball(0.5F), densities[index], {.pose = {.position = {-7.5F + 5.0F * static_cast<float>(index), 0.75F, 0.0F}}, .allow_sleep = false}));
    }
    run(*simulated, 1200);
    const float volume = 4.0F / 3.0F * std::numbers::pi_v<float> * 0.125F;
    for (std::size_t index = 0; index < balls.size(); ++index)
    {
        const std::optional<gpu::WaterBodyState> state = in_water(*water, balls[index]);
        ASSERT_TRUE(state.has_value());
        const float share = std::min(densities[index] / WATER_DENSITY, 1.0F);
        EXPECT_NEAR(state->submerged_share, share, 0.01F) << densities[index];
        EXPECT_NEAR(state->force.y, share * volume * WATER_DENSITY * GRAVITY, 0.01F * volume * WATER_DENSITY * GRAVITY) << densities[index];
        EXPECT_NEAR(state->surface, 0.0F, 0.005F) << densities[index];
        EXPECT_LT(balls[index].speed(), 0.03F) << densities[index];
    }
    EXPECT_NEAR(balls[1].position().y, 0.0F, 0.01F);
    EXPECT_NEAR(balls[3].position().y, -1.5F, 0.01F);
    EXPECT_GT(balls[0].position().y, 0.25F);
    EXPECT_LT(water->statistics().maximum_speed, 0.05F);
}

TEST_P(GpuXpbdWaterBodiesTest, SinkingBodiesReachTheirTerminalSpeed)
{
    // Through 60 m of water: the speed at which the drag of a ball is its weight less that of the water it displaces.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, lake("deep", 16.0F, 60.0F));
    water->fill({.level = 0.0F});
    const Floating heavy = put(*simulated, ball(0.25F), 2000.0F, {.pose = {.position = {0.0F, -1.0F, 0.0F}}});
    run(*simulated, 480);
    const double excess = 1000.0 * GRAVITY * 4.0 / 3.0 * std::numbers::pi * 0.015625;
    const double expected = std::sqrt(2.0 * excess / (1000.0 * 0.47 * std::numbers::pi * 0.0625));
    EXPECT_NEAR(-heavy.body->state().linear_velocity.y, expected, 0.05 * expected);
    RecordProperty("speed", std::to_string(-heavy.body->state().linear_velocity.y));
    RecordProperty("expected", std::to_string(expected));
    ASSERT_TRUE(in_water(*water, heavy).has_value());
    EXPECT_FLOAT_EQ(in_water(*water, heavy)->submerged_share, 1.0F);
}

TEST_P(GpuXpbdWaterBodiesTest, APlateThrownFlatOnTheWaterStopsWithoutBouncingBack)
{
    // Two centimeters of foam, a square meter wide, at 30 m/s: the drag would take its speed three times over in a substep. It
    // takes what there is of it, and the plate rises no faster than its lightness takes it.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, lake("plate", 24.0F, 4.0F));
    open_sides(*water, 24.0F);
    water->fill({.level = 0.0F});
    const Floating plate = put(*simulated, box(0.5F, 0.01F, 0.5F), 300.0F, {.pose = {.position = {0.1F, 0.3F, -0.05F}}, .linear_velocity = {0.0F, -30.0F, 0.0F}});
    float upward = 0.0F;
    float fastest = 0.0F;
    for (int step = 0; step < 240; ++step)
    {
        simulated->step(STEP);
        upward = std::max(upward, plate.body->state().linear_velocity.y);
        fastest = std::max(fastest, plate.speed());
    }
    EXPECT_LT(fastest, 30.5F);
    EXPECT_LT(upward, 1.5F);
    EXPECT_LT(plate.speed(), 0.3F);
    EXPECT_GT(plate.position().y, -0.3F);
    RecordProperty("upward", std::to_string(upward));
}

TEST_P(GpuXpbdWaterBodiesTest, ATiltedBoxRightsItself)
{
    // A raft half as heavy as water, dropped leaning by 45 degrees: it lies flat, half in the water.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, lake("raft", 24.0F));
    open_sides(*water, 24.0F);
    water->fill({.level = 0.0F});
    const Floating raft = put(*simulated, box(1.0F, 0.25F, 0.75F), 500.0F,
                              {.pose = {.position = {0.0F, 0.5F, 0.0F}, .orientation = Quaternion::from_axis_angle(normalized(Vector3{1.0F, 0.0F, 0.5F}), 0.8F)}});
    run(*simulated, 1200);
    const Vector3 up = rotate(raft.body->state().pose.orientation, {0.0F, 1.0F, 0.0F});
    EXPECT_GT(up.y, 0.9995F);
    const std::optional<gpu::WaterBodyState> state = in_water(*water, raft);
    ASSERT_TRUE(state.has_value());
    EXPECT_NEAR(state->submerged_share, 0.5F, 0.01F);
    EXPECT_NEAR(raft.position().y, state->surface, 0.01F);
    EXPECT_LT(raft.speed(), 0.03F);
    EXPECT_LT(length(raft.body->state().angular_velocity), 0.03F);
}

TEST_P(GpuXpbdWaterBodiesTest, ABodyRaisesTheLakeItEnters)
{
    // Two cubic meters of raft put in a lake of 8 m x 8 m: its water stands 3.125 cm higher, not a drop more.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, lake("basin", 8.0F));
    water->fill({.level = 0.0F});
    simulated->step(STEP);
    const double whole = water->statistics().volume;
    EXPECT_NEAR(whole, 128.0, 1e-3);
    const Floating raft = put(*simulated, box(1.0F, 0.5F, 1.0F), 500.0F, {.pose = {.position = {0.5F, 0.6F, -0.25F}}, .allow_sleep = false});
    for (int step = 0; step < 1800; ++step)
    {
        simulated->step(STEP);
        ASSERT_NEAR(water->statistics().volume, whole, 1e-5 * whole) << "step " << step;
    }
    EXPECT_NEAR(water->statistics().displaced_volume, 2.0, 0.02);
    double surface = 0.0;
    std::size_t count = 0;
    float furthest = 0.0F; // a wave's height after half a minute in a basin nothing slows the water in
    for (const Cell& cell : surfaces_of(water->read_tiles()))
    {
        furthest = std::max(furthest, std::abs(cell.bed + cell.depth - 0.03125F));
        surface += static_cast<double>(cell.bed) + cell.depth;
        ++count;
    }
    EXPECT_LT(furthest, 0.03F);
    EXPECT_NEAR(surface / static_cast<double>(count), 0.03125, 0.0005);
    EXPECT_NEAR(raft.position().y, 0.03125F, 0.015F);
    RecordProperty("furthest", std::to_string(furthest));
}

TEST_P(GpuXpbdWaterBodiesTest, BodiesDriftWithARiver)
{
    // 1 m of water at 1.5 m/s: what floats in it goes with it, a crate let go at rest as a ball that came faster.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, {.domain = {.minimum_x = -32.0F, .minimum_z = -4.0F, .size_x = 64.0F, .size_z = 8.0F},
                                                                             .coarsest_level = 0,
                                                                             .parameters = {.manning_coefficient = 0.0F},
                                                                             .debug_name = "river"});
    (void)water->add_boundary({.kind = WaterBoundaryKind::INFLOW_DISCHARGE, .first = {-32.0F, -4.0F}, .second = {-32.0F, 4.0F}, .discharge = 12.0F});
    (void)water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = {32.0F, -4.0F}, .second = {32.0F, 4.0F}, .level = 1.0F, .sponge_width = 6.0F});
    water->fill({.level = 1.0F, .velocity = {.x = 1.5F}});
    const Floating crate = put(*simulated, box(0.3F, 0.3F, 0.3F), 500.0F, {.pose = {.position = {-28.0F, 1.0F, -1.5F}}});
    const Floating round = put(*simulated, ball(0.3F), 500.0F, {.pose = {.position = {-28.0F, 1.0F, 1.5F}}, .linear_velocity = {2.5F, 0.0F, 0.0F}});
    run(*simulated, 1000);
    ASSERT_LT(std::max(crate.position().x, round.position().x), 24.0F) << "already at the outflow";
    EXPECT_NEAR(crate.body->state().linear_velocity.x, 1.5F, 0.1F);
    EXPECT_NEAR(round.body->state().linear_velocity.x, 1.5F, 0.15F);
    EXPECT_LT(length(round.body->state().angular_velocity), 1.0F) << "the water turns a ball";
    EXPECT_GT(crate.position().x, -10.0F);
    EXPECT_NEAR(crate.position().z, -1.5F, 0.75F);
    const std::optional<gpu::WaterBodyState> state = in_water(*water, crate);
    ASSERT_TRUE(state.has_value());
    EXPECT_NEAR(state->water_velocity.x, 1.5F, 0.1F);
    RecordProperty("crate", std::to_string(crate.body->state().linear_velocity.x));
    RecordProperty("ball", std::to_string(round.body->state().linear_velocity.x));
}

TEST_P(GpuXpbdWaterBodiesTest, ALakeRestsAroundWhatFloatsAndWakesIt)
{
    // A raft already as deep in the lake as it floats, when the lake is filled around it: neither moves. It sleeps; a lake
    // filled higher wakes it, and it floats there until it sleeps again; a lake that goes drops it.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const Floating bottom = ground(*simulated, -2.0F);
    std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, lake("rest", 16.0F));
    water->fill({.level = 0.0F});
    const Floating raft = put(*simulated, box(0.5F, 0.25F, 0.5F), 500.0F, {.pose = {.position = {0.375F, 0.0F, 0.125F}}});
    for (int step = 0; step < 120; ++step)
    {
        simulated->step(STEP);
        ASSERT_LT(water->statistics().maximum_speed, 2e-3F) << "step " << step;
    }
    EXPECT_NEAR(raft.position().y, 0.0F, 1e-3F);
    EXPECT_FALSE(raft.body->state().awake) << "still awake after two seconds at rest";
    run(*simulated, 120);
    EXPECT_FALSE(raft.body->state().awake) << "woken by a lake at rest";

    water->fill({.level = 0.5F});
    run(*simulated, 2);
    EXPECT_TRUE(raft.body->state().awake) << "asleep under a lake half a meter higher";
    int steps = 0;
    while (raft.body->state().awake && steps < 3600)
    {
        simulated->step(STEP);
        ++steps;
    }
    EXPECT_FALSE(raft.body->state().awake) << "still awake after a minute";
    EXPECT_NEAR(raft.position().y, in_water(*water, raft)->surface, 0.02F);
    EXPECT_GT(raft.position().y, 0.4F);
    RecordProperty("steps", std::to_string(steps));

    water.reset();
    run(*simulated, 120);
    EXPECT_NEAR(raft.position().y, -1.75F, 0.02F);
}

TEST_P(GpuXpbdWaterBodiesTest, TheWaterTakesWhatABodyLoses)
{
    // A boat let go at 3 m/s in a wide lake: in two seconds (no wave is back from the shores) the water's momentum along its
    // way is what it and the water moving with it lost, and it left a wake.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, lake("wake", 48.0F, 1.0F));
    water->fill({.level = 0.0F});
    const Floating boat = put(*simulated, box(1.0F, 0.3F, 0.5F), 500.0F, {.pose = {.position = {-4.0F, 0.0F, 0.0F}}, .linear_velocity = {3.0F, 0.0F, 0.0F}});
    run(*simulated, 120);
    const float mass = 600.0F;
    ASSERT_TRUE(in_water(*water, boat).has_value());
    const float lost = (mass + in_water(*water, boat)->added_mass) * (3.0F - boat.body->state().linear_velocity.x);
    double gained = 0.0;
    float highest = 0.0F;
    float lowest = 0.0F;
    for (const Cell& cell : surfaces_of(water->read_tiles()))
    {
        gained += static_cast<double>(cell.momentum_x) * cell.size * cell.size * WATER_DENSITY;
        highest = std::max(highest, cell.bed + cell.depth);
        lowest = std::min(lowest, cell.bed + cell.depth);
    }
    EXPECT_GT(lost, 0.3F * mass) << "hardly slowed down";
    EXPECT_NEAR(gained, lost, 0.15 * lost);
    EXPECT_GT(highest, 0.01F);
    EXPECT_LT(highest, 0.5F);
    RecordProperty("lost", std::to_string(lost));
    RecordProperty("gained", std::to_string(gained));
    RecordProperty("highest", std::to_string(highest));
    RecordProperty("lowest", std::to_string(lowest));
}

TEST_P(GpuXpbdWaterBodiesTest, ABodyFallingIntoCoarseWaterRefinesItWithoutLoss)
{
    // A heavy ball at 10 m/s into a lake of 2 m cells: the tiles around it are fine before it is there, and no water comes or
    // goes, then nor later, when they are joined again.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const Floating bottom = ground(*simulated, -4.0F);
    gpu::WaterDescription description = lake("splash", 128.0F, 4.0F);
    description.coarsest_level = 3;
    description.coarsen_delay = 0.25F;
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, description);
    water->fill({.level = 0.0F});
    simulated->step(STEP);
    const double whole = water->statistics().volume;
    const std::uint32_t coarse = water->statistics().level_tiles[3];
    EXPECT_GT(coarse, 0U);
    const Floating rock = put(*simulated, ball(0.75F), 2500.0F, {.pose = {.position = {3.0F, 4.0F, -5.0F}}, .linear_velocity = {4.0F, -10.0F, 0.0F}});
    float highest = 0.0F;
    std::uint32_t finest = 0;
    for (int step = 0; step < 600; ++step)
    {
        simulated->step(STEP);
        const gpu::WaterStatistics now = water->statistics();
        ASSERT_NEAR(now.volume + now.dropped_volume, whole, 2e-5 * whole) << "step " << step;
        ASSERT_EQ(now.non_finite_cells, 0U);
        highest = std::max(highest, now.maximum_surface);
        finest = std::max(finest, now.level_tiles[0]);
        if (const std::optional<gpu::WaterBodyState> state = in_water(*water, rock); state.has_value())
        {
            EXPECT_GT(now.level_tiles[0], 0U) << "the ball is in coarse water at step " << step;
        }
    }
    EXPECT_GT(finest, 0U);
    EXPECT_GT(highest, 0.05F);
    EXPECT_LT(highest, 4.0F);
    EXPECT_NEAR(rock.position().y, -3.25F, 0.05F);
    RecordProperty("highest", std::to_string(highest));
}

TEST_P(GpuXpbdWaterBodiesTest, OnlyTheLayersOfTheWaterFloat)
{
    // Of three light balls, one in a layer the water does not know falls through it to the ground; the others float, one of
    // them in denser water beside it.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const Floating bottom = ground(*simulated, -2.0F);
    gpu::WaterDescription first = lake("fresh", 8.0F);
    first.coupling.layers = LayerMask::LAYER_1;
    gpu::WaterDescription second = lake("heavy", 8.0F);
    second.domain.minimum_x = 4.0F;
    second.coupling = {.density = 2000.0F};
    const std::unique_ptr<gpu::Water> fresh = gpu::create_water(*simulated, first);
    const std::unique_ptr<gpu::Water> heavy = gpu::create_water(*simulated, second);
    fresh->fill({.level = 0.0F});
    heavy->fill({.level = 0.0F});
    const Floating known = put(*simulated, ball(0.4F), 500.0F, {.pose = {.position = {-2.0F, 0.5F, 0.0F}}}, {.category = LayerMask::LAYER_1});
    const Floating unknown = put(*simulated, ball(0.4F), 500.0F, {.pose = {.position = {0.5F, 0.5F, 0.0F}}}, {.category = LayerMask::LAYER_3});
    const Floating denser = put(*simulated, ball(0.4F), 500.0F, {.pose = {.position = {8.0F, 0.5F, 0.0F}}}, {.category = LayerMask::LAYER_3});
    run(*simulated, 1200);
    EXPECT_NEAR(in_water(*fresh, known)->submerged_share, 0.5F, 0.05F); // (the waves of small lakes)
    EXPECT_FALSE(in_water(*fresh, unknown).has_value());
    EXPECT_NEAR(unknown.position().y, -1.6F, 0.02F);
    EXPECT_NEAR(in_water(*heavy, denser)->submerged_share, 0.25F, 0.05F);
    EXPECT_FALSE(in_water(*heavy, known).has_value());
    EXPECT_EQ(fresh->statistics().bodies, 1U);
    EXPECT_EQ(heavy->statistics().bodies, 1U);
}

TEST_P(GpuXpbdWaterBodiesTest, ManyBodiesOnABeachStayWhereBodiesMay)
{
    // Sixty bodies of every shape and density thrown into the surf of a beach, light ones among them, for twenty seconds: no
    // value that is not a number, none through the ground or thrown away, no water lost; the same steps give the same bits.
    std::vector<float> heights;
    for (int row = 0; row < 2; ++row)
    {
        for (int column = 0; column < 9; ++column)
        {
            heights.push_back(-2.5F + 0.4F * static_cast<float>(column));
        }
    }
    const auto simulate = [&](int steps) {
        const std::unique_ptr<PhysicsWorld> simulated = world();
        gpu::WaterDescription description = lake("beach", 32.0F, 2.5F);
        description.coarsest_level = 2;
        description.coarsen_delay = 0.25F;
        const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, description);
        water->set_bathymetry({.minimum_x = -16.0F, .minimum_z = -16.0F, .spacing = 4.0F, .count_x = 9, .count_z = 2, .heights = heights});
        water->set_bathymetry({.minimum_x = -16.0F, .minimum_z = -16.0F, .spacing = 4.0F, .count_x = 9, .count_z = 9, .heights = [&] {
                                   std::vector<float> all;
                                   for (int row = 0; row < 9; ++row)
                                   {
                                       all.append_range(heights | std::views::take(9));
                                   }
                                   return all;
                               }()});
        water->fill({.level = 0.0F});
        // The beach: a slab turned as the bed is.
        const float slope = std::atan(0.1F);
        Floating beach = put(*simulated, box(24.0F, 1.0F, 24.0F), 1000.0F,
                             {.kind = BodyKind::STATIC,
                              .pose = {.position = {0.0F, -0.9F - std::cos(slope), 0.0F}, .orientation = Quaternion::from_axis_angle({0.0F, 0.0F, 1.0F}, slope)}},
                             {.category = LayerMask::LAYER_2});
        std::vector<Floating> walls;
        for (const float side : {-1.0F, 1.0F})
        {
            walls.push_back(put(*simulated, box(0.5F, 8.0F, 20.0F), 1000.0F, {.kind = BodyKind::STATIC, .pose = {.position = {side * 16.5F, 0.0F, 0.0F}}}, {.category = LayerMask::LAYER_2}));
            walls.push_back(put(*simulated, box(20.0F, 8.0F, 0.5F), 1000.0F, {.kind = BodyKind::STATIC, .pose = {.position = {0.0F, 0.0F, side * 16.5F}}}, {.category = LayerMask::LAYER_2}));
        }
        std::mt19937 engine{7};
        std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
        const std::array shapes{ball(0.35F), box(0.4F, 0.2F, 0.3F), make_shape(CapsuleShape{.half_height = 0.4F, .radius = 0.2F}),
                                make_shape(CylinderShape{.half_height = 0.25F, .radius = 0.3F}), make_shape(ConeShape{.half_height = 0.4F, .radius = 0.35F})};
        std::vector<Floating> bodies;
        for (std::size_t index = 0; index < 60; ++index)
        {
            const float density = index % 6 == 0 ? 20.0F : 200.0F + 30.0F * static_cast<float>(index);
            bodies.push_back(put(*simulated, shapes[index % shapes.size()], density,
                                 {.pose = {.position = {-9.0F + 1.8F * static_cast<float>(index % 10), 1.5F + 0.3F * static_cast<float>(index % 3), -5.0F + 2.0F * static_cast<float>(index / 10)},
                                           .orientation = normalized(Quaternion{unit(engine), unit(engine), unit(engine), unit(engine)})},
                                  .linear_velocity = {4.0F * unit(engine), -4.0F, 4.0F * unit(engine)},
                                  .angular_velocity = {3.0F * unit(engine), 3.0F * unit(engine), 3.0F * unit(engine)}}));
        }
        simulated->step(STEP);
        const double whole = water->statistics().volume;
        double dropped = 0.0;
        for (int step = 1; step < steps; ++step)
        {
            simulated->step(STEP);
            const gpu::WaterStatistics now = water->statistics();
            dropped += now.dropped_volume;
            EXPECT_EQ(now.non_finite_cells, 0U) << "step " << step;
            EXPECT_NEAR(now.volume + dropped, whole, 3e-5 * whole) << "step " << step;
            for (std::size_t index = 0; index < bodies.size(); ++index)
            {
                const RigidBodyState state = bodies[index].body->state();
                const Vector3 place = state.pose.position;
                const float above = place.y + 0.9F - 0.1F * place.x;
                if (!std::isfinite(place.x) || above < -0.1F || place.y > 6.0F || length(state.linear_velocity) > 20.0F)
                {
                    ADD_FAILURE() << "body " << index << " at step " << step << ": " << text(place) << ", " << text(state.linear_velocity) << " m/s";
                    return std::pair{std::vector<gpu::WaterTileContents>{}, std::vector<RigidBodyState>{}};
                }
            }
        }
        std::vector<RigidBodyState> states;
        for (const Floating& body : bodies)
        {
            states.push_back(body.body->state());
        }
        return std::pair{water->read_tiles(), states};
    };
    const auto [tiles, states] = simulate(1200);
    ASSERT_EQ(states.size(), 60U);
    const auto [short_tiles, short_states] = simulate(200);
    const auto [again_tiles, again_states] = simulate(200);
    EXPECT_EQ(short_states, again_states);
    ASSERT_EQ(short_tiles.size(), again_tiles.size());
    for (std::size_t tile = 0; tile < short_tiles.size(); ++tile)
    {
        EXPECT_EQ(short_tiles[tile].depths, again_tiles[tile].depths) << tile;
        EXPECT_EQ(short_tiles[tile].momenta_x, again_tiles[tile].momenta_x) << tile;
        EXPECT_EQ(short_tiles[tile].displacements, again_tiles[tile].displacements) << tile;
    }
}

TEST_P(GpuXpbdWaterBodiesTest, ABodyOverTheSeamOfTilesLeavesTheSameInBoth)
{
    // A raft drifting over the corner of four tiles: what it takes of a cell is the same whichever tile holds it, so a lake at
    // rest with it stays at rest, and its place in the water goes with it without a trace.
    const std::unique_ptr<PhysicsWorld> simulated = world();
    const std::unique_ptr<gpu::Water> water = gpu::create_water(*simulated, lake("corner", 32.0F));
    water->fill({.level = 0.0F});
    const Floating raft = put(*simulated, box(1.0F, 0.25F, 1.0F), 500.0F,
                              {.pose = {.position = {0.0625F, 0.0F, -0.1875F}, .orientation = Quaternion::from_axis_angle({0.0F, 1.0F, 0.0F}, 0.3F)}});
    for (int step = 0; step < 60; ++step)
    {
        simulated->step(STEP);
        ASSERT_LT(water->statistics().maximum_speed, 2e-3F) << "step " << step;
    }

    // Moved away at once: nothing of it is left there.
    raft.body->set_pose({.position = {10.0F, 0.0F, 10.0F}});
    run(*simulated, 3);
    double held = 0.0;
    for (const gpu::WaterTileContents& tile : water->read_tiles())
    {
        for (std::uint32_t index = 0; index < tile.displacements.size(); ++index)
        {
            const float x = tile.minimum_x + (static_cast<float>(index % WATER_TILE_CELLS) + 0.5F) * tile.cell_size;
            const float z = tile.minimum_z + (static_cast<float>(index / WATER_TILE_CELLS) + 0.5F) * tile.cell_size;
            held += static_cast<double>(tile.displacements[index]) * tile.cell_size * tile.cell_size;
            EXPECT_TRUE(tile.displacements[index] == 0.0F || std::hypot(x - 10.0F, z - 10.0F) < 2.0F) << x << ", " << z;
        }
    }
    EXPECT_NEAR(held, water->statistics().displaced_volume, 0.02);
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         GpuXpbdWaterBodiesTest,
                         testing::ValuesIn(physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& device) { return "Device" + std::to_string(device.param); });

} // namespace
