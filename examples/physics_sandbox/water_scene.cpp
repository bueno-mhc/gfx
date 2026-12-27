// The valley of the water example (water_scene.cppm).
module physics_sandbox.water_scene;

import std;
import gfx.core.math;
import gfx.physics;
import gfx.physics.gpu_xpbd;
import physics_sandbox.scene;

namespace physics_sandbox
{

using namespace gfx::physics;
using gfx::Quaternion;
using gfx::Transform;
using gfx::Vector3;
namespace gpu = gfx::physics::gpu_xpbd;
using gpu::WaterPoint;

namespace
{

// The valley, in meters: 192 x 128, the river running to +x.
constexpr float WEST = -64.0F;
constexpr float EAST = 128.0F;
constexpr float NORTH = -64.0F;
constexpr float SOUTH = 64.0F;
constexpr float SPACING = 0.5F; ///< Of the ground's heights.
constexpr std::uint32_t COLUMNS = 385;
constexpr std::uint32_t ROWS = 257;
constexpr float MOUTH = 11.0F;  ///< Where the river falls into the lake.
constexpr float RIVER_HALF_WIDTH = 4.5F;
constexpr WaterPoint MEADOW{.x = -8.0F, .z = -15.0F};
constexpr WaterPoint BOAT_CENTER{.x = 90.0F, .z = 0.0F}; ///< The boat's way: a circle in the lake's far half.
constexpr float BOAT_RADIUS = 18.0F;
constexpr float BOAT_SPEED = 8.0F; ///< Faster than the waves there (5.4 m/s in 3 m of water): they follow it as a wedge.

constexpr DebugColor GROUND_COLOR{.red = 118, .green = 128, .blue = 84};
constexpr DebugColor ROCK_COLOR{.red = 126, .green = 122, .blue = 116};
constexpr DebugColor WOOD_COLOR{.red = 150, .green = 110, .blue = 70};
constexpr DebugColor CONCRETE_COLOR{.red = 165, .green = 165, .blue = 160};

[[nodiscard]] auto
smooth(float low,
       float high,
       float value) noexcept -> float
{
    const float share = std::clamp((value - low) / (high - low), 0.0F, 1.0F);
    return share * share * (3.0F - 2.0F * share);
}

/// The river's bed along x.
[[nodiscard]] auto
river_bed(float x) noexcept -> float
{
    return 1.8F - 0.004F * (x - WEST);
}

/// A rock: the hull of points about a ball, flattened.
[[nodiscard]] auto
rock(std::mt19937& engine,
     Vector3 size) -> std::shared_ptr<const Shape>
{
    std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
    std::vector<Vector3> points;
    while (points.size() < 22)
    {
        const Vector3 point{unit(engine), unit(engine), unit(engine)};
        const float distance = gfx::length(point);
        if (distance > 0.2F && distance < 1.0F)
        {
            const Vector3 out = point / distance;
            points.push_back({out.x * size.x, out.y * size.y, out.z * size.z});
        }
    }
    return make_shape(HullShape::from_points(points));
}

/// A river's stretch of the valley: between its banks' tops.
[[nodiscard]] auto
stretch(float from,
        float to,
        float half_width) -> std::vector<WaterPoint>
{
    std::vector<WaterPoint> area;
    constexpr float PART = 4.0F;
    const auto parts = static_cast<int>(std::ceil((to - from) / PART));
    for (int part = 0; part <= parts; ++part)
    {
        const float x = std::min(from + static_cast<float>(part) * PART, to);
        area.push_back({.x = x, .z = WaterScene::river_center(x) - half_width});
    }
    for (int part = parts; part >= 0; --part)
    {
        const float x = std::min(from + static_cast<float>(part) * PART, to);
        area.push_back({.x = x, .z = WaterScene::river_center(x) + half_width});
    }
    return area;
}

[[nodiscard]] auto
rectangle(float x0,
          float z0,
          float x1,
          float z1) -> std::vector<WaterPoint>
{
    return {{.x = x0, .z = z0}, {.x = x1, .z = z0}, {.x = x1, .z = z1}, {.x = x0, .z = z1}};
}

} // namespace

auto
WaterScene::river_center(float x) noexcept -> float
{
    return 5.0F * std::sin(0.07F * x);
}

auto
WaterScene::meadow() noexcept -> WaterPoint
{
    return MEADOW;
}

auto
WaterScene::ground(float x,
                   float z) noexcept -> float
{
    // The land falls toward the lake; a meadow lies low beside the river, reached only when it floods.
    const float hills = 0.8F + 0.8F * std::sin(0.13F * x + 0.4F) * std::cos(0.11F * z);
    const float off_river = std::abs(z - river_center(x));
    float land = std::lerp(river_bed(x) + 2.4F + hills * smooth(9.0F, 18.0F, off_river), 1.3F + 0.6F * hills, smooth(6.0F, 22.0F, x));
    const float meadow_share = (1.0F - smooth(8.0F, 12.0F, std::abs(x - MEADOW.x))) * (1.0F - smooth(6.0F, 9.5F, std::abs(z - MEADOW.z)));
    land = std::lerp(land, std::min(land, river_bed(x) + 1.4F), meadow_share);

    // The river's bed and banks, cut into it, down to its mouth (wide as its sill); the lake's bowl.
    if (x <= MOUTH + 0.01F)
    {
        const float mouth = x > MOUTH - 2.0F ? river_bed(x) + 6.0F * smooth(7.0F, 9.5F, std::abs(z - river_center(MOUTH))) : land;
        return std::min({land, mouth, river_bed(x) + 3.4F * smooth(RIVER_HALF_WIDTH, RIVER_HALF_WIDTH + 3.5F, off_river)});
    }
    const float across = std::hypot((x - 70.0F) / 66.0F, z / 44.0F);
    return std::min(land, -3.2F + 4.4F * across * across * across * across);
}

WaterScene::WaterScene(Scene& scene)
    : m_scene{&scene}
{
    make_ground();
    make_obstacles();
    make_water();
    make_bodies();
}

void
WaterScene::make_ground()
{
    m_heights.reserve(std::size_t{ROWS} * COLUMNS);
    for (std::uint32_t row = 0; row < ROWS; ++row)
    {
        for (std::uint32_t column = 0; column < COLUMNS; ++column)
        {
            m_heights.push_back(ground(WEST + static_cast<float>(column) * SPACING, NORTH + static_cast<float>(row) * SPACING));
        }
    }
    const auto field = make_shape(HeightFieldShape({.heights = std::mdspan<const float, std::dextents<std::size_t, 2>>{m_heights.data(), ROWS, COLUMNS},
                                                    .scale = {.x = SPACING, .y = 1.0F, .z = SPACING}}));
    const std::array colliders{ColliderSpecification{.shape = field}};
    static_cast<void>(m_scene->add_body({.kind = BodyKind::STATIC, .pose = {.position = {.x = WEST, .z = NORTH}}}, colliders, GROUND_COLOR));
}

void
WaterScene::make_obstacles()
{
    std::mt19937 engine{7};
    const auto stand = [this](const std::shared_ptr<const Shape>& shape, Vector3 at, DebugColor color, const Quaternion& turn = {}) {
        const std::array colliders{ColliderSpecification{.shape = shape}};
        static_cast<void>(m_scene->add_body({.kind = BodyKind::STATIC, .pose = {.position = at, .orientation = turn}}, colliders, color));
    };
    const auto on_river = [](float x, float aside, float above) { return Vector3{x, river_bed(x) + above, river_center(x) + aside}; };

    // Rocks: one that stands out of the river, one under its surface, an island and two more in the lake.
    stand(rock(engine, {1.4F, 1.9F, 1.2F}), on_river(-46.0F, 0.6F, 0.2F), ROCK_COLOR);
    stand(rock(engine, {1.0F, 0.55F, 0.9F}), on_river(-40.0F, -1.8F, 0.0F), ROCK_COLOR);
    stand(rock(engine, {1.1F, 1.6F, 1.0F}), on_river(-2.0F, 1.6F, 0.1F), ROCK_COLOR);
    stand(rock(engine, {4.0F, 4.2F, 3.4F}), {42.0F, -1.6F, 9.0F}, ROCK_COLOR);
    stand(rock(engine, {1.8F, 1.3F, 1.6F}), {30.0F, -2.6F, -9.0F}, ROCK_COLOR);
    stand(rock(engine, {1.3F, 2.6F, 1.5F}), {47.0F, -2.0F, -12.0F}, ROCK_COLOR);

    // A bridge on two rows of piers.
    constexpr float BRIDGE = -27.0F;
    stand(make_shape(BoxShape{.half_extents = {1.6F, 0.15F, 9.0F}}), on_river(BRIDGE, 0.0F, 3.1F), CONCRETE_COLOR);
    for (const float along : {-1.0F, 1.0F})
    {
        for (const float aside : {-1.7F, 1.7F})
        {
            stand(make_shape(CylinderShape{.half_height = 1.9F, .radius = 0.35F}), on_river(BRIDGE + along, aside, 1.1F), CONCRETE_COLOR);
        }
    }

    // A fence of posts thinner than a cell across the northern half of the river.
    const auto post = make_shape(CylinderShape{.half_height = 1.1F, .radius = 0.045F});
    for (int index = 0; index < 11; ++index)
    {
        stand(post, on_river(-14.0F, -5.2F + 0.5F * static_cast<float>(index), 0.8F), WOOD_COLOR);
    }

    // The sill the river falls over into the lake.
    stand(make_shape(BoxShape{.half_extents = {0.5F, 2.5F, 8.5F}}), {MOUTH, river_bed(MOUTH) - 2.45F, river_center(MOUTH)}, CONCRETE_COLOR);
}

auto
WaterScene::inflow(float discharge) const -> gpu::WaterBoundaryDescription
{
    return {.kind = WaterBoundaryKind::INFLOW_DISCHARGE,
            .first = {.x = WEST, .z = river_center(WEST) - RIVER_HALF_WIDTH},
            .second = {.x = WEST, .z = river_center(WEST) + RIVER_HALF_WIDTH},
            .discharge = discharge};
}

auto
WaterScene::weir(float crest) const -> gpu::WaterBoundaryDescription
{
    return {.kind = WaterBoundaryKind::WEIR,
            .first = {.x = MOUTH + 0.25F, .z = river_center(MOUTH) - 8.0F},
            .second = {.x = MOUTH + 0.25F, .z = river_center(MOUTH) + 8.0F},
            .level = crest};
}

auto
WaterScene::river(const gpu::WaterParameters& parameters) const -> gpu::WaterRegionDescription
{
    return {.mode = WaterRegionMode::RIVER, .area = rectangle(WEST - 1.0F, NORTH - 1.0F, MOUTH, SOUTH + 1.0F), .parameters = parameters};
}

auto
WaterScene::lake(const gpu::WaterParameters& parameters) const -> gpu::WaterRegionDescription
{
    return {.mode = WaterRegionMode::LAKE, .area = rectangle(MOUTH, NORTH - 1.0F, EAST + 1.0F, SOUTH + 1.0F), .parameters = parameters};
}

auto
WaterScene::flooded(const gpu::WaterParameters& parameters) const -> gpu::WaterRegionDescription
{
    // (The ground a flood may reach keeps its tiles while it is dry.)
    return {.mode = WaterRegionMode::RIVER,
            .area = rectangle(MEADOW.x - 9.0F, MEADOW.z - 7.0F, MEADOW.x + 9.0F, MEADOW.z + 7.0F),
            .parameters = parameters,
            .flood_level = river_bed(MEADOW.x) + 2.2F};
}

void
WaterScene::make_water()
{
    m_water = gpu::create_water(m_scene->world(), {.domain = {.minimum_x = WEST, .minimum_z = NORTH, .size_x = EAST - WEST, .size_z = SOUTH - NORTH},
                                                   .coarsest_level = 3,
                                                   .coupling = m_settings.coupling,
                                                   .maximum_tiles = 512,
                                                   .debug_name = "valley"});
    m_water->set_bathymetry({.minimum_x = WEST, .minimum_z = NORTH, .spacing = SPACING, .count_x = COLUMNS, .count_z = ROWS, .heights = m_heights});
    m_river = m_water->add_region(river(m_settings.river));
    m_lake = m_water->add_region(lake(m_settings.lake));
    m_meadow = m_water->add_region(flooded(m_settings.river));
    m_inflow = m_water->add_boundary(inflow(m_settings.discharge));
    static_cast<void>(m_water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL,
                                             .first = {.x = EAST, .z = -7.0F},
                                             .second = {.x = EAST, .z = 7.0F},
                                             .level = LAKE_LEVEL,
                                             .sponge_width = 3.0F}));
    m_weir = m_water->add_boundary(weir(m_settings.crest));

    // The lake at its level, the river already running, a stretch after the other down its slope.
    m_water->fill({.area = rectangle(MOUTH, NORTH - 1.0F, EAST + 1.0F, SOUTH + 1.0F), .level = LAKE_LEVEL});
    constexpr float STRETCH = 4.0F;
    for (float x = WEST; x < MOUTH - 0.5F; x += STRETCH)
    {
        const float to = std::min(x + STRETCH, MOUTH);
        const float slope = (river_center(to) - river_center(x)) / (to - x);
        m_water->fill({.area = stretch(x - (x == WEST ? 1.0F : 0.0F), to, RIVER_HALF_WIDTH + 3.0F),
                       .level = std::max(river_bed(0.5F * (x + to)) + 0.95F, m_settings.crest + 0.6F),
                       .velocity = {.x = 1.2F, .z = 1.2F * slope}});
    }
}

void
WaterScene::make_bodies()
{
    std::mt19937 engine{20261220};
    std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
    const auto crate = make_shape(BoxShape{.half_extents = {0.32F, 0.32F, 0.32F}});
    const auto plank = make_shape(BoxShape{.half_extents = {0.9F, 0.06F, 0.2F}});
    const auto log = make_shape(CapsuleShape{.half_height = 0.9F, .radius = 0.2F});
    const auto barrel = make_shape(CylinderShape{.half_height = 0.42F, .radius = 0.3F});
    const auto ball = make_shape(SphereShape{.radius = 0.35F});
    const auto cone = make_shape(ConeShape{.half_height = 0.45F, .radius = 0.4F});
    const auto boulder = rock(engine, {0.45F, 0.4F, 0.5F});
    const auto raft = make_shape(CompoundShape{{{.shape = make_shape(BoxShape{.half_extents = {1.3F, 0.06F, 1.0F}}), .pose = {.position = {0.0F, 0.26F, 0.0F}}},
                                                {.shape = make_shape(CylinderShape{.half_height = 1.3F, .radius = 0.2F}),
                                                 .pose = {.position = {0.0F, 0.0F, -0.7F}, .orientation = Quaternion::from_axis_angle({0.0F, 0.0F, 1.0F}, 0.5F * std::numbers::pi_v<float>)}},
                                                {.shape = make_shape(CylinderShape{.half_height = 1.3F, .radius = 0.2F}),
                                                 .pose = {.position = {0.0F, 0.0F, 0.7F}, .orientation = Quaternion::from_axis_angle({0.0F, 0.0F, 1.0F}, 0.5F * std::numbers::pi_v<float>)}}}});
    struct Kind
    {
        std::shared_ptr<const Shape> shape{};
        float density = 0.0F;
    };
    const std::array kinds{Kind{crate, 420.0F}, Kind{plank, 550.0F}, Kind{log, 650.0F}, Kind{barrel, 300.0F}, Kind{ball, 200.0F}, Kind{cone, 350.0F}};
    std::size_t count = 0;
    const auto put = [&](const Kind& kind, Vector3 at) {
        const std::array colliders{ColliderSpecification{.shape = kind.shape, .density = kind.density}};
        const Quaternion turn = gfx::normalized(Quaternion{0.3F * unit(engine), unit(engine), 0.3F * unit(engine), 1.0F});
        const SceneBody& body = m_scene->add_body({.pose = {.position = at, .orientation = turn}}, colliders, kind.density > 1000.0F ? ROCK_COLOR : palette(count++));
        return body.body->handle();
    };

    // Down the river, in the lake (its far half left to the water: wide tiles), and stones that sink.
    for (int index = 0; index < 22; ++index)
    {
        const float x = -60.0F + 3.0F * static_cast<float>(index);
        put(kinds[static_cast<std::size_t>(index) % kinds.size()], {x, river_bed(x) + 1.6F, river_center(x) + 2.2F * unit(engine)});
    }
    for (int index = 0; index < 16; ++index)
    {
        put(kinds[static_cast<std::size_t>(index) % kinds.size()], {21.0F + 2.3F * static_cast<float>(index), 0.6F, 14.0F * unit(engine)});
    }
    put({raft, 450.0F}, {24.0F, 0.3F, 4.0F});
    put({raft, 450.0F}, {52.0F, 0.3F, -3.0F});
    for (int index = 0; index < 7; ++index)
    {
        put({boulder, 2600.0F}, {22.0F + 5.0F * static_cast<float>(index), 1.5F, -6.0F + 8.0F * unit(engine)});
    }
    m_drifter = put({crate, 500.0F}, {-62.0F, river_bed(-62.0F) + 1.2F, river_center(-62.0F)});
    m_buoy = put({ball, 500.0F}, {34.0F, 0.3F, -2.0F});
    m_stone = put({boulder, 2600.0F}, {38.0F, 0.8F, 1.0F});

    // A boat, its bow along +x.
    const std::array<Vector3, 10> hull{{{-1.6F, 0.35F, -0.7F}, {-1.6F, 0.35F, 0.7F}, {0.8F, 0.35F, -0.7F}, {0.8F, 0.35F, 0.7F}, {2.0F, 0.35F, 0.0F},
                                        {-1.5F, -0.3F, -0.45F}, {-1.5F, -0.3F, 0.45F}, {0.7F, -0.3F, -0.45F}, {0.7F, -0.3F, 0.45F}, {1.4F, -0.25F, 0.0F}}};
    const std::array colliders{ColliderSpecification{.shape = make_shape(HullShape::from_points(hull)), .density = 260.0F}};
    m_boat = m_scene->add_body({.pose = {.position = {BOAT_CENTER.x - BOAT_RADIUS, 0.2F, BOAT_CENTER.z}, .orientation = Quaternion::from_axis_angle({0.0F, 1.0F, 0.0F}, -0.5F * std::numbers::pi_v<float>)}},
                               colliders, palette(1)).body->handle();
}

void
WaterScene::steer_boat()
{
    // Its thrust and its rudder, for the next step: once a step.
    const SceneBody* boat = m_scene->find(m_boat);
    const std::uint64_t step = m_scene->world().statistics().step;
    if (boat == nullptr || step == m_steered_step)
    {
        return;
    }
    m_steered_step = step;
    const RigidBodyState state = boat->body->state();
    const Vector3 bow = gfx::rotate(state.pose.orientation, {1.0F, 0.0F, 0.0F});
    const Vector3 out{state.pose.position.x - BOAT_CENTER.x, 0.0F, state.pose.position.z - BOAT_CENTER.z};
    const float distance = std::max(gfx::length(out), 0.1F);
    const Vector3 outward = out / distance;
    const float inward = std::clamp((distance - BOAT_RADIUS) / 8.0F, -1.0F, 1.0F);
    const Vector3 way = gfx::normalized(Vector3{outward.z - inward * outward.x, 0.0F, -outward.x - inward * outward.z});
    const float turn = std::atan2(bow.z * way.x - bow.x * way.z, bow.x * way.x + bow.z * way.z); // about +y, toward the way
    const float mass = boat->body->mass_properties().mass;
    const float thrust = mass * std::clamp(6.0F * (BOAT_SPEED - gfx::dot(state.linear_velocity, bow)), 0.0F, 14.0F);
    boat->body->apply_force({thrust * bow.x, 0.0F, thrust * bow.z});
    boat->body->apply_torque({0.0F, mass * (9.0F * turn - 5.0F * state.angular_velocity.y), 0.0F});
}

void
WaterScene::seen_from(Vector3 eye,
                      Vector3 forward)
{
    // Where the middle of the view meets the lake's level, or below the eye when it does not (it looks up, or far away).
    constexpr float FARTHEST = 120.0F; ///< In m.
    const float down = std::max(-forward.y, 1e-3F);
    const float away = (eye.y - LAKE_LEVEL) / down;
    const bool meets = away > 0.0F && away <= FARTHEST;
    const float distance = meets ? away : std::abs(eye.y - LAKE_LEVEL);
    const Vector3 place = meets ? eye + forward * away : eye;

    // The farther the eye, the more of the water is worth its finest cells, and the larger their pixels may be.
    const gpu::WaterViewer viewer{.position = {.x = place.x, .z = place.z}, .radius = std::max(12.0F, 0.4F * distance)};
    m_water->set_viewers({&viewer, 1});
}

void
WaterScene::update(const WaterSettings& settings)
{
    if (settings.discharge != m_settings.discharge)
    {
        m_water->update_boundary(m_inflow, inflow(settings.discharge));
    }
    if (settings.crest != m_settings.crest)
    {
        m_water->update_boundary(m_weir, weir(settings.crest));
    }
    if (!(settings.river == m_settings.river))
    {
        m_water->update_region(m_river, river(settings.river));
        m_water->update_region(m_meadow, flooded(settings.river));
    }
    if (!(settings.lake == m_settings.lake))
    {
        m_water->update_region(m_lake, lake(settings.lake));
    }
    if (!(settings.coupling == m_settings.coupling))
    {
        m_water->set_coupling(settings.coupling);
    }
    m_settings = settings;
    steer_boat();

    // What the lake's outlet took, or fell off the world, comes down the river again.
    std::uint32_t row = 0;
    for (const SceneBody& body : m_scene->bodies())
    {
        if (body.kind != BodyKind::DYNAMIC)
        {
            continue;
        }
        const Vector3 at = body.current.position;
        if (at.x > EAST - 1.5F || at.x < WEST || at.z < NORTH || at.z > SOUTH || at.y < -8.0F)
        {
            const float aside = 1.3F * static_cast<float>(row++ % 5) - 2.6F;
            const float x = WEST + 2.5F;
            body.body->set_pose({.position = {x, river_bed(x) + 1.5F, river_center(x) + aside}, .orientation = body.current.orientation});
            body.body->set_linear_velocity({1.5F, 0.0F, 0.0F});
            body.body->set_angular_velocity({});
            ++m_returned;
        }
    }
}

} // namespace physics_sandbox
