// The water playground's scene (water_playground.cppm).
module physics_sandbox.water_playground;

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

// The playground, in meters: 128 x 96, the pond in its middle, its beach to the south (+z), the river from the north-west, the
// reservoir to the north-east, the outlet to the east.
constexpr float WEST = -64.0F;
constexpr float EAST = 64.0F;
constexpr float NORTH = -48.0F;
constexpr float SOUTH = 48.0F;
constexpr float SPACING = 0.5F; ///< Of the ground's heights.
constexpr std::uint32_t COLUMNS = 257;
constexpr std::uint32_t ROWS = 193;

constexpr WaterPoint POND_CENTER{.x = 8.0F, .z = -2.0F};
constexpr float POND_RADIUS_X = 34.0F;
constexpr float POND_RADIUS_Z = 26.0F;
constexpr float POND_BED = -3.5F;     ///< At its deepest.
constexpr float SHORE = 18.0F;        ///< The beach's waterline (z).
constexpr float BEACH_SLOPE = 0.08F;  ///< About 4.6 degrees.

/// The river's middle line, from beyond the playground's west edge to the pond.
constexpr std::array<WaterPoint, 6> RIVER{{{-66.0F, -36.0F}, {-46.0F, -36.0F}, {-36.0F, -30.0F}, {-30.0F, -18.0F}, {-26.0F, -8.0F}, {-15.0F, -3.0F}}};
constexpr float RIVER_HALF_WIDTH = 3.0F;
constexpr float RIVER_SOURCE_BED = 1.5F;
constexpr float RIVER_SLOPE = 0.013F;
constexpr WaterPoint WEIR_POINT{.x = -20.5F, .z = -5.5F};

// The reservoir, its spillway and its gate.
constexpr float RESERVOIR_WEST = 20.0F;
constexpr float RESERVOIR_EAST = 40.0F;
constexpr float RESERVOIR_NORTH = -46.0F;
constexpr float RESERVOIR_SOUTH = -30.0F;
constexpr float RESERVOIR_BED = 1.0F;
constexpr float RIM = 3.9F;
constexpr float SPILLWAY_X = 30.0F;
constexpr float SPILLWAY_HALF_WIDTH = 2.5F;
constexpr float SPILLWAY_END = -10.0F; ///< Where it meets the pond (z).
constexpr float GATE_Z = -28.0F;
constexpr Vector3 GATE_HALF_EXTENTS{5.0F, 1.7F, 0.12F};
constexpr float GATE_CLOSED_Y = RESERVOIR_BED + GATE_HALF_EXTENTS.y - 0.3F;
constexpr float GATE_TRAVEL = 3.4F;
constexpr float GATE_SECONDS = 1.5F; ///< To open or close.

// The outlet: a channel from the pond's east shore to the playground's east edge.
constexpr float OUTLET_Z = -2.0F;
constexpr float OUTLET_HALF_WIDTH = 3.0F;

constexpr std::size_t MAXIMUM_THROWN = 80;          ///< The playground's thrown things kept (the oldest goes),
constexpr std::size_t MAXIMUM_THROWN_STRESS = 260;  ///< the stress layout's.

constexpr DebugColor GROUND_COLOR{.red = 122, .green = 132, .blue = 88};
constexpr DebugColor ROCK_COLOR{.red = 126, .green = 122, .blue = 116};
constexpr DebugColor WOOD_COLOR{.red = 150, .green = 110, .blue = 70};
constexpr DebugColor CONCRETE_COLOR{.red = 165, .green = 165, .blue = 160};
constexpr DebugColor STEEL_COLOR{.red = 90, .green = 100, .blue = 115};

constexpr std::array<ThrowableInformation, THROWABLE_COUNT> THROWABLES{{{"beach ball", 60.0F, 0.5F},
                                                                       {"foam block", 150.0F, 0.15F},
                                                                       {"crate", 450.0F},
                                                                       {"barrel", 300.0F},
                                                                       {"log", 650.0F},
                                                                       {"block of ice", 917.0F},
                                                                       {"brick", 1800.0F},
                                                                       {"stone", 2600.0F}}};

[[nodiscard]] auto
smooth(float low,
       float high,
       float value) noexcept -> float
{
    const float share = std::clamp((value - low) / (high - low), 0.0F, 1.0F);
    return share * share * (3.0F - 2.0F * share);
}

/// The land around the water: low hills.
[[nodiscard]] auto
land(float x,
     float z) noexcept -> float
{
    return 2.2F + 0.35F * std::sin(0.11F * x + 0.5F) * std::cos(0.09F * z);
}

/// The distance from a place to the river's middle line, and how far along it (from its source) the nearest point is.
[[nodiscard]] auto
river_distance(float x,
               float z) noexcept -> std::pair<float, float>
{
    float nearest = std::numeric_limits<float>::max();
    float along = 0.0F;
    float start = 0.0F;
    for (std::size_t index = 0; index + 1 < RIVER.size(); ++index)
    {
        const WaterPoint from = RIVER[index];
        const WaterPoint to = RIVER[index + 1];
        const float dx = to.x - from.x;
        const float dz = to.z - from.z;
        const float length = std::hypot(dx, dz);
        const float share = std::clamp(((x - from.x) * dx + (z - from.z) * dz) / (length * length), 0.0F, 1.0F);
        const float distance = std::hypot(x - (from.x + share * dx), z - (from.z + share * dz));
        if (distance < nearest)
        {
            nearest = distance;
            along = start + share * length;
        }
        start += length;
    }
    return {nearest, along};
}

[[nodiscard]] auto
river_bed(float along) noexcept -> float
{
    return RIVER_SOURCE_BED - RIVER_SLOPE * along;
}

/// How far a place is outside the reservoir's rectangle (0 inside).
[[nodiscard]] auto
outside_reservoir(float x,
                  float z) noexcept -> float
{
    const float dx = std::max({RESERVOIR_WEST - x, x - RESERVOIR_EAST, 0.0F});
    const float dz = std::max({RESERVOIR_NORTH - z, z - RESERVOIR_SOUTH, 0.0F});
    return std::hypot(dx, dz);
}

[[nodiscard]] auto
rectangle(float x0,
          float z0,
          float x1,
          float z1) -> std::vector<WaterPoint>
{
    return {{.x = x0, .z = z0}, {.x = x1, .z = z0}, {.x = x1, .z = z1}, {.x = x0, .z = z1}};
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

/// A random orientation, mostly upright.
[[nodiscard]] auto
tumbled(std::mt19937& engine) -> Quaternion
{
    std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
    return gfx::normalized(Quaternion{0.4F * unit(engine), unit(engine), 0.4F * unit(engine), 1.0F});
}

} // namespace

auto
throwable_information(Throwable throwable) noexcept -> ThrowableInformation
{
    return THROWABLES[std::to_underlying(throwable)];
}

auto
WaterPlayground::ground(float x,
                        float z) noexcept -> float
{
    // The pond: a bowl to the north, a ramp to the beach to the south.
    const float across = std::hypot((x - POND_CENTER.x) / POND_RADIUS_X, (z - POND_CENTER.z) / POND_RADIUS_Z);
    const float bowl = POND_BED + 5.7F * across * across;
    const float ramp = std::max(-1.6F, (z - SHORE) * BEACH_SLOPE);
    const float beach = smooth(2.0F, 10.0F, z) * (1.0F - smooth(22.0F, 30.0F, std::abs(x - POND_CENTER.x)));
    const float pond = std::lerp(bowl, ramp, beach);

    // The land, a rim around the reservoir.
    const float outside = outside_reservoir(x, z);
    float height = std::max(land(x, z), std::lerp(RIM, land(x, z), smooth(4.0F, 8.0F, outside)));
    height = std::min(height, RESERVOIR_BED + (RIM - RESERVOIR_BED) * smooth(0.0F, 2.5F, outside));

    // The river, cut into the land from its source to the pond (each channel only within its banks: beyond, its banks' tops
    // would cut the land down).
    const auto [distance, along] = river_distance(x, z);
    if (distance < RIVER_HALF_WIDTH + 3.0F)
    {
        height = std::min(height, river_bed(along) + 3.0F * smooth(RIVER_HALF_WIDTH, RIVER_HALF_WIDTH + 3.0F, distance));
    }

    // The spillway, from the reservoir down to the pond.
    if (z > RESERVOIR_SOUTH - 1.0F && z < SPILLWAY_END + 4.0F && std::abs(x - SPILLWAY_X) < SPILLWAY_HALF_WIDTH + 2.0F)
    {
        const float bed = std::lerp(RESERVOIR_BED, -0.3F, std::clamp((z - RESERVOIR_SOUTH) / (SPILLWAY_END - RESERVOIR_SOUTH), 0.0F, 1.0F));
        height = std::min(height, bed + 3.2F * smooth(SPILLWAY_HALF_WIDTH, SPILLWAY_HALF_WIDTH + 2.0F, std::abs(x - SPILLWAY_X)));
    }

    // The outlet, from the pond's east shore to the east edge.
    if (x > 24.0F && std::abs(z - OUTLET_Z) < OUTLET_HALF_WIDTH + 3.0F)
    {
        const float bed = std::lerp(-0.6F, -0.8F, std::clamp((x - 30.0F) / (EAST - 30.0F), 0.0F, 1.0F));
        height = std::min(height, bed + 3.5F * smooth(OUTLET_HALF_WIDTH, OUTLET_HALF_WIDTH + 3.0F, std::abs(z - OUTLET_Z)));
    }
    return std::min(height, pond);
}

auto
WaterPlayground::start() noexcept -> Vector3
{
    constexpr float X = -2.0F; // (west of the wave machine's paddle)
    constexpr float Z = 27.0F;
    return {X, ground(X, Z) + 1.2F, Z};
}

auto
WaterPlayground::deep_end() noexcept -> WaterPoint
{
    return {.x = 4.0F, .z = -12.0F};
}

auto
WaterPlayground::waterline() noexcept -> WaterPoint
{
    return {.x = 8.0F, .z = SHORE - 1.0F};
}

auto
WaterPlayground::spillway_foot() noexcept -> WaterPoint
{
    return {.x = SPILLWAY_X, .z = -22.0F}; // (above the pond's level, which the spring raises a little)
}

auto
WaterPlayground::reservoir() noexcept -> WaterPoint
{
    return {.x = 30.0F, .z = -38.0F};
}

auto
WaterPlayground::river() noexcept -> WaterPoint
{
    return {.x = -40.0F, .z = -33.0F};
}

WaterPlayground::WaterPlayground(Scene& scene,
                                 PlaygroundLayout layout,
                                 const PlaygroundWater& finer)
    : m_scene{&scene}
    , m_layout{layout}
    , m_finer{finer}
{
    m_throwables = {make_shape(SphereShape{.radius = 0.35F}),
                    make_shape(BoxShape{.half_extents = {0.3F, 0.3F, 0.3F}}),
                    make_shape(BoxShape{.half_extents = {0.3F, 0.3F, 0.3F}}),
                    make_shape(CylinderShape{.half_height = 0.4F, .radius = 0.28F}),
                    make_shape(CapsuleShape{.half_height = 0.6F, .radius = 0.18F}),
                    make_shape(BoxShape{.half_extents = {0.3F, 0.3F, 0.3F}}),
                    make_shape(BoxShape{.half_extents = {0.22F, 0.1F, 0.11F}}),
                    make_shape(SphereShape{.radius = 0.24F})};
    if (layout == PlaygroundLayout::STRESS)
    {
        m_settings.discharge = FLOOD_DISCHARGE;
        m_settings.waves = true;
    }
    make_ground();
    make_obstacles();
    make_water();
    make_bodies();
}

void
WaterPlayground::make_ground()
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
WaterPlayground::make_obstacles()
{
    std::mt19937 engine{9};
    const auto stand = [this](const std::shared_ptr<const Shape>& shape, Vector3 at, DebugColor color, BodyKind kind = BodyKind::STATIC) {
        const std::array colliders{ColliderSpecification{.shape = shape}};
        return m_scene->add_body({.kind = kind, .pose = {.position = at}}, colliders, color).body->handle();
    };

    // Rocks in the river (one splits it, one lies under its surface) and in the pond.
    const auto on_river = [](float x, float z, float above) {
        const auto [distance, along] = river_distance(x, z);
        static_cast<void>(distance);
        return Vector3{x, river_bed(along) + above, z};
    };
    static_cast<void>(stand(rock(engine, {1.2F, 1.6F, 1.0F}), on_river(-41.0F, -35.0F, 0.2F), ROCK_COLOR));
    static_cast<void>(stand(rock(engine, {0.9F, 0.45F, 0.8F}), on_river(-33.0F, -24.0F, 0.0F), ROCK_COLOR));
    static_cast<void>(stand(rock(engine, {2.6F, 2.8F, 2.2F}), {-8.0F, -3.4F, -6.0F}, ROCK_COLOR));

    // A footbridge over the river, on four piers; a fence of posts thinner than a cell across half of it.
    static_cast<void>(stand(make_shape(BoxShape{.half_extents = {1.2F, 0.12F, 5.5F}}), on_river(-52.0F, -36.0F, 2.6F), WOOD_COLOR));
    for (const float along : {-0.8F, 0.8F})
    {
        for (const float aside : {-1.4F, 1.4F})
        {
            static_cast<void>(stand(make_shape(CylinderShape{.half_height = 1.6F, .radius = 0.22F}), on_river(-52.0F + along, -36.0F + aside, 1.0F), WOOD_COLOR));
        }
    }
    const auto post = make_shape(CylinderShape{.half_height = 1.0F, .radius = 0.045F});
    for (int index = 0; index < 8; ++index)
    {
        static_cast<void>(stand(post, on_river(-31.5F + 0.45F * static_cast<float>(index), -21.0F, 0.7F), WOOD_COLOR));
    }

    // The reservoir's gate (kinematic: it moves), the wave machine's paddle in the pond (more of them in the stress layout).
    m_gate = stand(make_shape(BoxShape{.half_extents = GATE_HALF_EXTENTS}), {SPILLWAY_X, GATE_CLOSED_Y, GATE_Z}, STEEL_COLOR, BodyKind::KINEMATIC);
    const auto add_paddle = [&](Vector3 center, Vector3 axis, Vector3 half_extents, float phase) {
        const Vector3 at{center.x, ground(center.x, center.z) + half_extents.y - 0.15F, center.z};
        m_paddles.push_back({.body = stand(make_shape(BoxShape{.half_extents = half_extents}), at, STEEL_COLOR, BodyKind::KINEMATIC), .center = at, .axis = axis, .phase = phase});
    };
    add_paddle({8.0F, 0.0F, 7.0F}, {0.0F, 0.0F, 1.0F}, {4.0F, 1.6F, 0.2F}, 0.0F);
    if (m_layout == PlaygroundLayout::STRESS)
    {
        add_paddle({-10.0F, 0.0F, -12.0F}, {1.0F, 0.0F, 0.0F}, {0.2F, 1.8F, 3.5F}, 1.3F);
        add_paddle({27.0F, 0.0F, -6.0F}, {1.0F, 0.0F, 0.0F}, {0.2F, 1.8F, 3.5F}, 2.6F);
        add_paddle({10.0F, 0.0F, -20.0F}, {0.0F, 0.0F, 1.0F}, {3.5F, 1.8F, 0.2F}, 4.0F);

        // A field of posts and stones: the river's and the pond's.
        std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
        const auto stone = rock(engine, {0.5F, 0.4F, 0.5F});
        for (int index = 0; index < 120; ++index)
        {
            const auto [x, z] = RIVER[1 + static_cast<std::size_t>(index) % 4];
            const WaterPoint next = RIVER[2 + static_cast<std::size_t>(index) % 4];
            const float share = static_cast<float>(index / 4) / 30.0F;
            static_cast<void>(stand(post, on_river(std::lerp(x, next.x, share) + 1.6F * unit(engine), std::lerp(z, next.z, share) + 1.6F * unit(engine), 0.7F), WOOD_COLOR));
        }
        for (int index = 0; index < 180; ++index)
        {
            const float x = -20.0F + 52.0F * (0.5F + 0.5F * unit(engine));
            const float z = -22.0F + 36.0F * (0.5F + 0.5F * unit(engine));
            static_cast<void>(stand(index % 3 == 0 ? stone : post, {x, ground(x, z) + (index % 3 == 0 ? 0.1F : 0.9F), z}, index % 3 == 0 ? ROCK_COLOR : WOOD_COLOR));
        }
    }
}

auto
WaterPlayground::inflow(float discharge) const -> gpu::WaterBoundaryDescription
{
    return {.kind = WaterBoundaryKind::INFLOW_DISCHARGE,
            .first = {.x = WEST, .z = RIVER[0].z - RIVER_HALF_WIDTH - 0.5F},
            .second = {.x = WEST, .z = RIVER[0].z + RIVER_HALF_WIDTH + 0.5F},
            .discharge = discharge};
}

auto
WaterPlayground::weir(float crest) const -> gpu::WaterBoundaryDescription
{
    // Across the river where it nears the pond.
    const WaterPoint from = RIVER[4];
    const WaterPoint to = RIVER[5];
    const float length = std::hypot(to.x - from.x, to.z - from.z);
    const WaterPoint across{.x = -(to.z - from.z) / length, .z = (to.x - from.x) / length};
    constexpr float HALF = RIVER_HALF_WIDTH + 1.5F;
    return {.kind = WaterBoundaryKind::WEIR,
            .first = {.x = WEIR_POINT.x - HALF * across.x, .z = WEIR_POINT.z - HALF * across.z},
            .second = {.x = WEIR_POINT.x + HALF * across.x, .z = WEIR_POINT.z + HALF * across.z},
            .level = crest};
}

auto
WaterPlayground::river_region(const gpu::WaterParameters& parameters) const -> gpu::WaterRegionDescription
{
    return {.mode = WaterRegionMode::RIVER, .area = rectangle(WEST - 1.0F, NORTH - 1.0F, -18.0F, 4.0F), .parameters = parameters};
}

auto
WaterPlayground::pond_region(const gpu::WaterParameters& parameters) const -> gpu::WaterRegionDescription
{
    return {.mode = WaterRegionMode::LAKE, .area = rectangle(-18.0F, -27.0F, EAST + 1.0F, SOUTH + 1.0F), .parameters = parameters};
}

auto
WaterPlayground::reservoir_region(const gpu::WaterParameters& parameters) const -> gpu::WaterRegionDescription
{
    // (Of cells of 25 cm where the distance to the player does not say: the gate closes their links.)
    return {.mode = WaterRegionMode::LAKE, .area = rectangle(RESERVOIR_WEST - 3.0F, NORTH - 1.0F, RESERVOIR_EAST + 3.0F, -27.0F), .parameters = parameters,
            .level = m_finer.radius > 0.0F ? std::nullopt : std::optional{m_finer.refined}};
}

void
WaterPlayground::make_water()
{
    // (Refined, the levels of the cells of 25 cm and more keep their place: only near the player are there finer ones.)
    const std::uint32_t refined = m_finer.refined;
    m_water = gpu::create_water(m_scene->world(), {.domain = {.minimum_x = WEST, .minimum_z = NORTH, .size_x = EAST - WEST, .size_z = SOUTH - NORTH},
                                                   .finest_cell_size = 0.25F / static_cast<float>(1U << refined),
                                                   .coarsest_level = 3 + refined,
                                                   .shoreline_level = refined,
                                                   .body_level = refined,
                                                   .influence_cells = 8U << refined,
                                                   .far_shoreline_level = refined + 1,
                                                   .far_body_level = refined + 2,
                                                   .obstacle_layers = ~CHARACTER_LAYER,
                                                   .coupling = m_settings.coupling,
                                                   .maximum_tiles = refined == 0 ? 512U : 1024U,
                                                   .debug_name = m_layout == PlaygroundLayout::STRESS ? "stress test" : "playground"});
    m_water->set_bathymetry({.minimum_x = WEST, .minimum_z = NORTH, .spacing = SPACING, .count_x = COLUMNS, .count_z = ROWS, .heights = m_heights});
    m_river = m_water->add_region(river_region(m_settings.river));
    m_pond = m_water->add_region(pond_region(m_settings.pond));
    m_reservoir = m_water->add_region(reservoir_region(m_settings.pond));
    m_inflow = m_water->add_boundary(inflow(m_settings.discharge));
    m_weir = m_water->add_boundary(weir(m_settings.crest));
    static_cast<void>(m_water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL,
                                             .first = {.x = EAST, .z = OUTLET_Z - OUTLET_HALF_WIDTH - 1.0F},
                                             .second = {.x = EAST, .z = OUTLET_Z + OUTLET_HALF_WIDTH + 1.0F},
                                             .level = POND_LEVEL,
                                             .sponge_width = 3.0F}));

    // The pond and the outlet at their level, the reservoir up to its gate, the river already running down its course.
    m_water->fill({.area = rectangle(-17.5F, -27.0F, EAST + 1.0F, SOUTH + 1.0F), .level = POND_LEVEL});
    m_water->fill({.area = rectangle(RESERVOIR_WEST - 3.0F, NORTH - 1.0F, RESERVOIR_EAST + 3.0F, GATE_Z - GATE_HALF_EXTENTS.z - 0.1F), .level = RESERVOIR_LEVEL});
    float along = 0.0F;
    for (std::size_t index = 0; index + 1 < RIVER.size(); ++index)
    {
        const WaterPoint from = RIVER[index];
        const WaterPoint to = RIVER[index + 1];
        const float length = std::hypot(to.x - from.x, to.z - from.z);
        const WaterPoint direction{.x = (to.x - from.x) / length, .z = (to.z - from.z) / length};
        const WaterPoint across{.x = -direction.z * (RIVER_HALF_WIDTH + 2.5F), .z = direction.x * (RIVER_HALF_WIDTH + 2.5F)};
        const float end = std::min(length, index + 2 == RIVER.size() ? std::hypot(WEIR_POINT.x - from.x, WEIR_POINT.z - from.z) : length);
        const WaterPoint stop{.x = from.x + direction.x * end, .z = from.z + direction.z * end};
        m_water->fill({.area = {{.x = from.x - across.x, .z = from.z - across.z},
                                {.x = stop.x - across.x, .z = stop.z - across.z},
                                {.x = stop.x + across.x, .z = stop.z + across.z},
                                {.x = from.x + across.x, .z = from.z + across.z}},
                       .level = std::max(river_bed(along + 0.5F * end) + 0.55F, m_settings.crest + 0.25F),
                       .velocity = {.x = 1.6F * direction.x, .z = 1.6F * direction.z}});
        along += length;
    }
}

void
WaterPlayground::seen_from(Vector3 at)
{
    // (The finest cells near the player, and those of 25 cm at least as far as without them.)
    const WaterPoint place{.x = at.x, .z = at.z};
    const std::array viewers{gpu::WaterViewer{.position = place, .radius = std::max(m_finer.radius, 0.1F), .level = m_finer.refined},
                             gpu::WaterViewer{.position = place, .radius = std::max(m_finer.focus_radius, 0.1F)}};
    if (m_finer.radius > 0.0F)
    {
        m_water->set_viewers(std::span{viewers}.first(m_finer.refined > 0 ? 2 : 1));
    }
}

void
WaterPlayground::make_bodies()
{
    std::uniform_real_distribution<float> unit{-1.0F, 1.0F};

    // The row of densities above the deep end, each block roped to the bed below it (slack when it floats).
    constexpr std::array DENSITIES{100.0F, 250.0F, 400.0F, 550.0F, 700.0F, 850.0F, 950.0F, 1200.0F};
    constexpr float BLOCK = 0.7F;
    const auto block = make_shape(BoxShape{.half_extents = {0.5F * BLOCK, 0.5F * BLOCK, 0.5F * BLOCK}});
    for (std::size_t index = 0; index < DENSITIES.size(); ++index)
    {
        const float x = -5.0F + 3.0F * static_cast<float>(index);
        constexpr float Z = -9.0F;
        const float bed = ground(x, Z);
        const std::array colliders{ColliderSpecification{.shape = block, .density = DENSITIES[index]}};
        const SceneBody& made = m_scene->add_body({.pose = {.position = {x, POND_LEVEL + 0.2F, Z}}}, colliders, palette(index));
        m_blocks.push_back({.body = made.body->handle(), .density = DENSITIES[index], .size = BLOCK});
        static_cast<void>(m_scene->add_joint(distance_joint({.first = made.body->handle(),
                                                             .anchor_first = {0.0F, -0.5F * BLOCK, 0.0F},
                                                             .anchor_second = {x, bed, Z},
                                                             .length = POND_LEVEL - bed + 0.5F,
                                                             .mode = DistanceMode::ROPE})));
    }

    // A boat in the shallows, its bow along +x.
    const std::array<Vector3, 10> hull{{{-1.6F, 0.35F, -0.7F}, {-1.6F, 0.35F, 0.7F}, {0.8F, 0.35F, -0.7F}, {0.8F, 0.35F, 0.7F}, {2.0F, 0.35F, 0.0F},
                                        {-1.5F, -0.3F, -0.45F}, {-1.5F, -0.3F, 0.45F}, {0.7F, -0.3F, -0.45F}, {0.7F, -0.3F, 0.45F}, {1.4F, -0.25F, 0.0F}}};
    const std::array boat{ColliderSpecification{.shape = make_shape(HullShape::from_points(hull)), .density = 260.0F}};
    m_boat = m_scene->add_body({.pose = {.position = {20.0F, 0.2F, 8.0F}}}, boat, palette(1)).body->handle();

    // Things the river carries down to the pond.
    for (int index = 0; index < 8; ++index)
    {
        const auto throwable = static_cast<Throwable>(index % 6);
        const float x = -60.0F + 2.5F * static_cast<float>(index);
        const std::array colliders{ColliderSpecification{.shape = m_throwables[std::to_underlying(throwable)], .density = throwable_information(throwable).density}};
        static_cast<void>(m_scene->add_body({.pose = {.position = {x, river_bed(x - RIVER[0].x) + 1.2F, RIVER[0].z + 1.5F * unit(m_engine)}, .orientation = tumbled(m_engine)}}, colliders,
                                            palette(static_cast<std::size_t>(index) + 2)));
    }

    // The stress layout: three hundred things afloat over the pond.
    if (m_layout == PlaygroundLayout::STRESS)
    {
        for (int index = 0; index < 300; ++index)
        {
            const auto throwable = static_cast<Throwable>(index % 6);
            const float x = -16.0F + 2.4F * static_cast<float>(index % 20);
            const float z = -20.0F + 2.4F * static_cast<float>(index / 20);
            const std::array colliders{ColliderSpecification{.shape = m_throwables[std::to_underlying(throwable)], .density = throwable_information(throwable).density}};
            static_cast<void>(m_scene->add_body({.pose = {.position = {x + 0.3F * unit(m_engine), std::max(POND_LEVEL, ground(x, z)) + 0.6F, z + 0.3F * unit(m_engine)}, .orientation = tumbled(m_engine)}},
                                                colliders, palette(static_cast<std::size_t>(index))));
        }
    }
}

auto
WaterPlayground::throw_object(Throwable throwable,
                              Vector3 at,
                              Vector3 velocity) -> RigidBodyHandle
{
    const std::size_t kept = m_layout == PlaygroundLayout::STRESS ? MAXIMUM_THROWN_STRESS : MAXIMUM_THROWN;
    while (m_thrown.size() >= kept)
    {
        static_cast<void>(m_scene->remove_body(m_thrown.front()));
        m_thrown.pop_front();
    }
    const std::array colliders{ColliderSpecification{.shape = m_throwables[std::to_underlying(throwable)], .density = throwable_information(throwable).density}};
    const SceneBody& body = m_scene->add_body({.pose = {.position = at, .orientation = tumbled(m_engine)},
                                               .linear_velocity = velocity,
                                               .linear_damping = throwable_information(throwable).air_drag,
                                               .motion_quality = MotionQuality::CONTINUOUS},
                                              colliders, palette(static_cast<std::size_t>(m_thrown_count) + 3));
    m_thrown.push_back(body.body->handle());
    ++m_thrown_count;
    return m_thrown.back();
}

void
WaterPlayground::move_gate(const PlaygroundSettings& settings,
                           double seconds)
{
    // Up or down at its speed, for the step that comes; the stress layout opens and closes it every 12 s by itself.
    const bool open = m_layout == PlaygroundLayout::STRESS ? std::fmod(seconds, 24.0) >= 12.0 : settings.gate_open;
    m_gate_opening = std::clamp(m_gate_opening + (open ? STEP : -STEP) / GATE_SECONDS, 0.0F, 1.0F);
    if (const SceneBody* gate = m_scene->find(m_gate); gate != nullptr)
    {
        gate->body->move_kinematic({.position = {SPILLWAY_X, GATE_CLOSED_Y + GATE_TRAVEL * smooth(0.0F, 1.0F, m_gate_opening), GATE_Z}}, STEP);
    }
}

void
WaterPlayground::move_paddles(const PlaygroundSettings& settings,
                              double seconds)
{
    // Each paddle where its sine puts it at the end of the step that comes (resting in its middle while the machine is off).
    const auto angular = static_cast<float>(2.0 * std::numbers::pi / std::max(0.2, static_cast<double>(settings.wave_period)));
    for (const Paddle& paddle : m_paddles)
    {
        const SceneBody* body = m_scene->find(paddle.body);
        if (body == nullptr)
        {
            continue;
        }
        const float offset = settings.waves ? settings.wave_amplitude * std::sin(angular * static_cast<float>(seconds) + paddle.phase) : 0.0F;
        const Vector3 target = paddle.center + paddle.axis * offset;
        const Vector3 now = body->current.position;
        // (A stopped machine returns to its middle at a meter a second at most.)
        const Vector3 step = target - now;
        const float length = gfx::length(step);
        const Vector3 limited = settings.waves || length < STEP ? target : now + step * (STEP / length);
        body->body->move_kinematic({.position = limited}, STEP);
    }
}

void
WaterPlayground::rain(double seconds)
{
    // A thing every other step from above the pond, of every kind but the sinking ones mostly.
    if (static_cast<std::uint64_t>(seconds / STEP) % 2 != 0)
    {
        return;
    }
    std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
    const auto index = static_cast<std::uint32_t>(m_engine() % 10U);
    const auto throwable = static_cast<Throwable>(index < 8 ? index % 6 : 6 + index % 2);
    const float x = 8.0F + 24.0F * unit(m_engine);
    const float z = -6.0F + 16.0F * unit(m_engine);
    static_cast<void>(throw_object(throwable, {x, 6.0F + 2.0F * unit(m_engine), z}, {2.0F * unit(m_engine), -4.0F, 2.0F * unit(m_engine)}));
}

void
WaterPlayground::update(const PlaygroundSettings& settings)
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
        m_water->update_region(m_river, river_region(settings.river));
    }
    if (!(settings.pond == m_settings.pond))
    {
        m_water->update_region(m_pond, pond_region(settings.pond));
        m_water->update_region(m_reservoir, reservoir_region(settings.pond));
    }
    if (!(settings.coupling == m_settings.coupling))
    {
        m_water->set_coupling(settings.coupling);
    }
    m_settings = settings;

    // The gate, the paddles and the rain: once a step (frames may come between steps).
    const std::uint64_t step = m_scene->world().statistics().step;
    if (step != m_moved_step || step == 0)
    {
        m_moved_step = step;
        const double seconds = static_cast<double>(step + 1) * STEP;
        move_gate(settings, seconds);
        move_paddles(settings, seconds);
        if (m_layout == PlaygroundLayout::STRESS)
        {
            rain(seconds);
        }
    }

    // What fell off the playground or left by the outlet: thrown things go, the rest comes down the river again.
    std::uint32_t row = 0;
    std::vector<RigidBodyHandle> gone;
    for (const SceneBody& body : m_scene->bodies())
    {
        if (body.kind != BodyKind::DYNAMIC || body.body->handle() == m_character)
        {
            continue;
        }
        const Vector3 at = body.current.position;
        if (at.x > EAST - 2.0F || at.x < WEST || at.z < NORTH || at.z > SOUTH || at.y < -10.0F)
        {
            if (std::ranges::contains(m_thrown, body.body->handle()))
            {
                gone.push_back(body.body->handle());
                continue;
            }
            const float x = WEST + 3.0F;
            body.body->set_pose({.position = {x, river_bed(x - RIVER[0].x) + 1.4F, RIVER[0].z + 1.2F * static_cast<float>(row++ % 3) - 1.2F}, .orientation = body.current.orientation});
            body.body->set_linear_velocity({1.5F, 0.0F, 0.0F});
            body.body->set_angular_velocity({});
            ++m_returned;
        }
    }
    for (const RigidBodyHandle handle : gone)
    {
        static_cast<void>(m_scene->remove_body(handle));
        std::erase(m_thrown, handle);
    }
}

} // namespace physics_sandbox
