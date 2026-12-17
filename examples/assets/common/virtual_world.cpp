/// @file virtual_world.cpp
/// @brief The asset examples' virtualized world: the plan, the meshes, the cooking, the activator, the streaming and drawing.
module asset_examples.virtual_world;

import std;
import gfx.core.jobs;
import asset_examples.content;

namespace asset_examples
{

namespace
{

namespace assets = gfx::assets;

/// Written into the content's stamp with its settings: content of another version is cooked again.
constexpr std::string_view CONTENT_VERSION = "virtual world 1";

/// Feedback entries each frame's shaders write at most (the terrain's fragments, the traversal: a buffer each).
constexpr std::uint32_t FEEDBACK_CAPACITY = 1U << 16U;

/// The rocks: three meshes, this wide (meters across their middle, about).
constexpr std::array<float, 3> ROCK_RADII{2.5F, 4.5F, 8.0F};

/// The tree: its trunk and crown (meters).
constexpr float TRUNK_HEIGHT = 4.4F;
constexpr float CROWN_BOTTOM = 2.2F;
constexpr float CROWN_TOP = 10.5F;
constexpr float CROWN_RADIUS = 3.0F;

/// A value of [0, 1] at each integer point of the plane (seeded).
auto
lattice(std::int32_t x,
        std::int32_t y,
        std::uint32_t seed = 0) noexcept -> float
{
    std::uint32_t hash = static_cast<std::uint32_t>(x) * 374761393U + static_cast<std::uint32_t>(y) * 668265263U + seed * 2246822519U;
    hash = (hash ^ (hash >> 13U)) * 1274126177U;
    return static_cast<float>((hash ^ (hash >> 16U)) & 0xFFFFFFU) / 16777215.0F;
}

/// Value noise of [0, 1]: the lattice interpolated smoothly.
auto
value_noise(float x,
            float y,
            std::uint32_t seed = 0) noexcept -> float
{
    const float floor_x = std::floor(x);
    const float floor_y = std::floor(y);
    const auto ix = static_cast<std::int32_t>(floor_x);
    const auto iy = static_cast<std::int32_t>(floor_y);
    const float tx = x - floor_x;
    const float ty = y - floor_y;
    const float sx = tx * tx * (3.0F - 2.0F * tx);
    const float sy = ty * ty * (3.0F - 2.0F * ty);
    const float top = std::lerp(lattice(ix, iy, seed), lattice(ix + 1, iy, seed), sx);
    const float bottom = std::lerp(lattice(ix, iy + 1, seed), lattice(ix + 1, iy + 1, seed), sx);
    return std::lerp(top, bottom, sy);
}

/// Hermite step from 0 at @p edge0 to 1 at @p edge1.
auto
smoothstep(float edge0,
           float edge1,
           float x) noexcept -> float
{
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0F, 1.0F);
    return t * t * (3.0F - 2.0F * t);
}

/// The ground's relief: a few decimeters of bumps a few meters across, which the terrain texture's smooth heights lack.
auto
relief(float x,
       float z) noexcept -> float
{
    return 0.20F * std::sin(0.83F * x + 0.4F) * std::sin(0.71F * z + 1.3F) + 0.12F * std::sin(1.37F * (0.6F * x + 0.8F * z) + 0.2F)
           + 0.20F * (value_noise(x * 0.45F, z * 0.45F, 11) - 0.5F);
}

/// Where the village is: the flattest place above the water and below the snow (terrain.cpp: from 68 m) within 150 m of the
/// origin (found once).
struct VillageSite
{
    float x = 0.0F;
    float z = 0.0F;
    float height = 0.0F;
};

auto
village_site() -> const VillageSite&
{
    static const VillageSite site = [] {
        VillageSite best{};
        float best_score = std::numeric_limits<float>::max();
        for (float z = -150.0F; z <= 150.0F; z += 6.0F)
        {
            for (float x = -150.0F; x <= 150.0F; x += 6.0F)
            {
                const float height = terrain(x, z).height;
                if (height < WATER_LEVEL + 6.0F || height > 50.0F)
                {
                    continue;
                }
                // The largest rise or fall within the plateau's reach, and a little for the distance from the middle.
                float roughness = 0.0F;
                for (const float radius : {20.0F, 40.0F})
                {
                    for (int direction = 0; direction < 8; ++direction)
                    {
                        const float angle = static_cast<float>(direction) * 0.7853982F;
                        roughness = std::max(roughness, std::abs(terrain(x + radius * std::cos(angle), z + radius * std::sin(angle)).height - height));
                    }
                }
                const float score = roughness + 0.004F * std::hypot(x, z);
                if (score < best_score)
                {
                    best_score = score;
                    best = {.x = x, .z = z, .height = height};
                }
            }
        }
        return best;
    }();
    return site;
}

/// A unit quaternion turning by @p yaw about +Y.
auto
yaw_rotation(float yaw) noexcept -> std::array<float, 4>
{
    return {0.0F, std::sin(yaw * 0.5F), 0.0F, std::cos(yaw * 0.5F)};
}

/// The ground's normal at (@p x, @p z): central differences of ground_height (the same at a patch's border as its neighbor's).
auto
ground_normal(float x,
              float z) noexcept -> std::array<float, 3>
{
    constexpr float H = 0.5F;
    const float dx = (ground_height(x + H, z) - ground_height(x - H, z)) / (2.0F * H);
    const float dz = (ground_height(x, z + H) - ground_height(x, z - H)) / (2.0F * H);
    const gfx::Vector3 normal = gfx::normalized(gfx::Vector3{.x = -dx, .y = 1.0F, .z = -dz});
    return {normal.x, normal.y, normal.z};
}

/// A cell's terrain patch: WORLD_PATCH_QUADS² quads of a meter from its corner (local coordinates: the node sits at the
/// corner), heights snapped to 1/4096 m (the cooker's grid then meets the neighbors' exactly), counter-clockwise from above.
auto
terrain_patch(std::string name,
              float corner_x,
              float corner_z) -> GeneratedMesh
{
    GeneratedMesh mesh{.name = std::move(name)};
    constexpr std::uint32_t SIDE = WORLD_PATCH_QUADS + 1;
    const float step = WORLD_CELL_SIZE / static_cast<float>(WORLD_PATCH_QUADS);
    mesh.positions.reserve(SIDE * SIDE);
    for (std::uint32_t row = 0; row < SIDE; ++row)
    {
        for (std::uint32_t column = 0; column < SIDE; ++column)
        {
            const float local_x = static_cast<float>(column) * step;
            const float local_z = static_cast<float>(row) * step;
            const float height = std::round(ground_height(corner_x + local_x, corner_z + local_z) * 4096.0F) / 4096.0F;
            mesh.positions.push_back({local_x, height, local_z});
            mesh.normals.push_back(ground_normal(corner_x + local_x, corner_z + local_z));
            mesh.uvs.push_back({local_x / WORLD_CELL_SIZE, local_z / WORLD_CELL_SIZE});
        }
    }
    for (std::uint32_t row = 0; row < WORLD_PATCH_QUADS; ++row)
    {
        for (std::uint32_t column = 0; column < WORLD_PATCH_QUADS; ++column)
        {
            const std::uint32_t v00 = row * SIDE + column;
            const std::uint32_t v10 = v00 + 1;
            const std::uint32_t v01 = v00 + SIDE;
            const std::uint32_t v11 = v01 + 1;
            mesh.indices.insert(mesh.indices.end(), {v00, v01, v10, v10, v01, v11});
        }
    }
    return mesh;
}

/// A closed surface of revolution about +Y through @p profile (radius, height) from bottom to top, its first and last points on
/// the axis (poles), @p segments around, each point's radius scaled by @p displacement(angle, height); normals from the
/// triangles.
template <class Displacement>
auto
revolved(std::string name,
         std::span<const std::array<float, 2>> profile,
         std::uint32_t segments,
         Displacement displacement) -> GeneratedMesh
{
    GeneratedMesh mesh{.name = std::move(name)};
    const auto rings = static_cast<std::uint32_t>(profile.size());
    mesh.positions.push_back({0.0F, profile.front()[1], 0.0F});
    mesh.uvs.push_back({0.5F, 0.0F});
    for (std::uint32_t ring = 1; ring + 1 < rings; ++ring)
    {
        for (std::uint32_t segment = 0; segment < segments; ++segment)
        {
            const float angle = 6.2831853F * static_cast<float>(segment) / static_cast<float>(segments);
            const float radius = profile[ring][0] * displacement(angle, profile[ring][1]);
            mesh.positions.push_back({radius * std::cos(angle), profile[ring][1], radius * std::sin(angle)});
            mesh.uvs.push_back({static_cast<float>(segment) / static_cast<float>(segments), static_cast<float>(ring) / static_cast<float>(rings)});
        }
    }
    mesh.positions.push_back({0.0F, profile.back()[1], 0.0F});
    mesh.uvs.push_back({0.5F, 1.0F});
    const auto ring_vertex = [segments](std::uint32_t ring, std::uint32_t segment) { return 1 + (ring - 1) * segments + segment % segments; };
    const auto top = static_cast<std::uint32_t>(mesh.positions.size() - 1);
    // Outward and counter-clockwise: going up a ring and along the angle (x toward z) turns the normal out.
    for (std::uint32_t segment = 0; segment < segments; ++segment)
    {
        mesh.indices.insert(mesh.indices.end(), {0U, ring_vertex(1, segment), ring_vertex(1, segment + 1)});
        mesh.indices.insert(mesh.indices.end(), {top, ring_vertex(rings - 2, segment + 1), ring_vertex(rings - 2, segment)});
    }
    for (std::uint32_t ring = 1; ring + 2 < rings; ++ring)
    {
        for (std::uint32_t segment = 0; segment < segments; ++segment)
        {
            const std::uint32_t a = ring_vertex(ring, segment);
            const std::uint32_t b = ring_vertex(ring, segment + 1);
            const std::uint32_t c = ring_vertex(ring + 1, segment);
            const std::uint32_t d = ring_vertex(ring + 1, segment + 1);
            mesh.indices.insert(mesh.indices.end(), {a, c, b, b, c, d});
        }
    }
    compute_normals(mesh);
    return mesh;
}

/// The tree's trunk: a tapering cylinder from 0.4 m below the ground.
auto
trunk_mesh() -> GeneratedMesh
{
    std::vector<std::array<float, 2>> profile{{0.0F, -0.4F}};
    for (int ring = 0; ring <= 8; ++ring)
    {
        const float t = static_cast<float>(ring) / 8.0F;
        profile.push_back({0.26F - 0.12F * t, -0.4F + t * (TRUNK_HEIGHT + 0.4F)});
    }
    profile.push_back({0.0F, TRUNK_HEIGHT});
    return revolved("trunk", profile, 16, [](float angle, float height) { return 1.0F + 0.06F * std::sin(5.0F * angle + 2.0F * height); });
}

/// The tree's crown: three tiers of a fir, their edges ragged by noise (a few thousand triangles).
auto
crown_mesh() -> GeneratedMesh
{
    // Each tier: from near the axis out to its skirt, then up to the next tier's start; the profile sampled finely.
    std::vector<std::array<float, 2>> profile{{0.0F, CROWN_BOTTOM}};
    constexpr int TIERS = 3;
    constexpr int SAMPLES = 14;
    for (int tier = 0; tier < TIERS; ++tier)
    {
        const float bottom = CROWN_BOTTOM + (CROWN_TOP - CROWN_BOTTOM) * static_cast<float>(tier) / static_cast<float>(TIERS) * 0.82F;
        const float top = tier + 1 == TIERS ? CROWN_TOP : CROWN_BOTTOM + (CROWN_TOP - CROWN_BOTTOM) * static_cast<float>(tier + 1) / static_cast<float>(TIERS) * 0.82F + 1.2F;
        const float radius = CROWN_RADIUS * (1.0F - 0.27F * static_cast<float>(tier));
        // The skirt: out from 0.35 of the radius to the whole, sloping down a little.
        for (int sample = 1; sample <= 3; ++sample)
        {
            const float t = static_cast<float>(sample) / 3.0F;
            profile.push_back({radius * (0.35F + 0.65F * t), bottom + 0.25F - 0.25F * t});
        }
        // The cone up to this tier's top (narrowing to 0.35 of the next tier's radius, or to the tip).
        const float end_radius = tier + 1 == TIERS ? 0.05F : 0.35F * CROWN_RADIUS * (1.0F - 0.27F * static_cast<float>(tier + 1));
        for (int sample = 1; sample <= SAMPLES; ++sample)
        {
            const float t = static_cast<float>(sample) / static_cast<float>(SAMPLES);
            profile.push_back({std::lerp(radius, end_radius, std::pow(t, 0.8F)), bottom + t * (top - bottom)});
        }
    }
    profile.push_back({0.0F, CROWN_TOP + 0.05F});
    return revolved("crown", profile, 64, [](float angle, float height) {
        const float clumps = value_noise(angle * 3.2F, height * 1.6F, 5);
        const float twigs = value_noise(angle * 11.0F, height * 4.5F, 9);
        return 0.82F + 0.28F * clumps + 0.08F * twigs;
    });
}

/// A stone wall: WALL_LENGTH along X, WALL_THICKNESS along Z, from 1.5 m below its origin (on the ground) to WALL_HEIGHT above;
/// its long faces of stones in courses, the mortar between them sunk (zero displacement along every face's border: the
/// faces meet at the box's edges).
auto
wall_mesh() -> GeneratedMesh
{
    GeneratedMesh mesh{.name = "wall"};
    constexpr float BOTTOM = -1.5F;
    const float half_length = WALL_LENGTH * 0.5F;
    const float half_thickness = WALL_THICKNESS * 0.5F;
    constexpr std::uint32_t ALONG = 80;  // 0.1 m
    constexpr std::uint32_t UP = 45;     // 0.1 m
    constexpr std::uint32_t ACROSS = 7;  // 0.1 m
    // The stones' displacement at (u along, v up) on face @p side: courses of 0.45 m, stones of 0.7 m offset every other course.
    const auto stones = [](float u, float v, float side) {
        const float course = std::floor(v / 0.45F);
        const float offset = std::fmod(course, 2.0F) * 0.35F;
        const float along = u + offset + side * 3.1F;
        const float stone = std::floor(along / 0.7F);
        const float du = std::min(along - stone * 0.7F, (stone + 1.0F) * 0.7F - along);
        const float dv = std::min(v - course * 0.45F, (course + 1.0F) * 0.45F - v);
        const float edge = std::min(du, dv);
        const float bulge = 0.035F * smoothstep(0.0F, 0.12F, edge) + 0.02F * (lattice(static_cast<std::int32_t>(stone), static_cast<std::int32_t>(course), 7) - 0.5F);
        return (edge < 0.025F ? -0.03F : bulge) + 0.008F * (value_noise(u * 9.0F, v * 9.0F, 3) - 0.5F);
    };
    // A grid face: origin + u·axis_u + v·axis_v, displaced along normal by displacement(u, v) faded to 0 at its border.
    const auto face = [&mesh](std::array<float, 3> origin, std::array<float, 3> axis_u, std::array<float, 3> axis_v, std::array<float, 3> normal,
                              std::uint32_t steps_u, std::uint32_t steps_v, float size_u, float size_v, auto displacement) {
        const auto first = static_cast<std::uint32_t>(mesh.positions.size());
        for (std::uint32_t j = 0; j <= steps_v; ++j)
        {
            for (std::uint32_t i = 0; i <= steps_u; ++i)
            {
                const float u = size_u * static_cast<float>(i) / static_cast<float>(steps_u);
                const float v = size_v * static_cast<float>(j) / static_cast<float>(steps_v);
                const float border = std::min({u, size_u - u, v, size_v - v});
                const float d = displacement(u, v) * smoothstep(0.0F, 0.06F, border);
                mesh.positions.push_back({origin[0] + u * axis_u[0] + v * axis_v[0] + d * normal[0], origin[1] + u * axis_u[1] + v * axis_v[1] + d * normal[1],
                                          origin[2] + u * axis_u[2] + v * axis_v[2] + d * normal[2]});
                mesh.uvs.push_back({u, v});
            }
        }
        for (std::uint32_t j = 0; j < steps_v; ++j)
        {
            for (std::uint32_t i = 0; i < steps_u; ++i)
            {
                const std::uint32_t a = first + j * (steps_u + 1) + i;
                const std::uint32_t b = a + 1;
                const std::uint32_t c = a + steps_u + 1;
                const std::uint32_t d = c + 1;
                // Counter-clockwise around the normal when axis_u × axis_v is the normal.
                mesh.indices.insert(mesh.indices.end(), {a, b, c, b, d, c});
            }
        }
    };
    const float height = WALL_HEIGHT - BOTTOM;
    const auto flat = [](float, float) { return 0.0F; };
    const auto top_noise = [](float u, float v) { return 0.02F * (value_noise(u * 5.0F, v * 5.0F, 4) - 0.5F); };
    // +Z face: u along +X, v up (X × Y = +Z). -Z face: u along -X, v up ((-X) × Y = -Z).
    face({-half_length, BOTTOM, half_thickness}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, ALONG, UP, WALL_LENGTH, height,
         [&](float u, float v) { return stones(u, v, 0.0F); });
    face({half_length, BOTTOM, -half_thickness}, {-1, 0, 0}, {0, 1, 0}, {0, 0, -1}, ALONG, UP, WALL_LENGTH, height,
         [&](float u, float v) { return stones(u, v, 1.0F); });
    // +X end: u along -Z, v up ((-Z) × Y = +X). -X end: u along +Z ((+Z) × Y = -X).
    face({half_length, BOTTOM, half_thickness}, {0, 0, -1}, {0, 1, 0}, {1, 0, 0}, ACROSS, UP, WALL_THICKNESS, height, flat);
    face({-half_length, BOTTOM, -half_thickness}, {0, 0, 1}, {0, 1, 0}, {-1, 0, 0}, ACROSS, UP, WALL_THICKNESS, height, flat);
    // Top: u along +Z, v along +X (Z × X = +Y). Bottom: u along +X, v along +Z (X × Z = -Y).
    face({-half_length, WALL_HEIGHT, -half_thickness}, {0, 0, 1}, {1, 0, 0}, {0, 1, 0}, ACROSS, ALONG, WALL_THICKNESS, WALL_LENGTH, top_noise);
    face({-half_length, BOTTOM, -half_thickness}, {1, 0, 0}, {0, 0, 1}, {0, -1, 0}, 1, 1, WALL_LENGTH, WALL_THICKNESS, flat);
    compute_normals(mesh);
    return mesh;
}

/// A small generator of uniform numbers (the plan's).
class Random
{
public:
    explicit Random(std::uint64_t seed) noexcept
        : m_state{seed * 0x9E3779B97F4A7C15ULL + 1}
    {
    }

    auto unit() noexcept -> float
    {
        m_state ^= m_state << 13U;
        m_state ^= m_state >> 7U;
        m_state ^= m_state << 17U;
        return static_cast<float>(m_state >> 40U) / 16777216.0F;
    }

    auto between(float low,
                 float high) noexcept -> float
    {
        return low + (high - low) * unit();
    }

private:
    std::uint64_t m_state = 1;
};

/// The ground's slope at (x, z): the rise per meter.
auto
slope(float x,
      float z) noexcept -> float
{
    const float dx = ground_height(x + 1.0F, z) - ground_height(x - 1.0F, z);
    const float dz = ground_height(x, z + 1.0F) - ground_height(x, z - 1.0F);
    return 0.5F * std::hypot(dx, dz);
}

/// The stamp's first line: what world.gfxpack holds.
auto
content_key(const VirtualWorldSettings& settings) -> std::string
{
    return std::format("{}, {} cells, detail {}, collision {}, props {}", CONTENT_VERSION, settings.cells, settings.detail, settings.collision ? "yes" : "no",
                       settings.props ? "yes" : "no");
}

/// The props' cylinder: radius 1 from y = -0.5 to 0.5, its caps flat (their rims' vertices apart from the side's).
auto
cylinder_mesh() -> GeneratedMesh
{
    const std::array<std::array<float, 2>, 6> profile{{{0.0F, -0.5F}, {1.0F, -0.5F}, {1.0F, -0.5F}, {1.0F, 0.5F}, {1.0F, 0.5F}, {0.0F, 0.5F}}};
    return revolved("cylinder", profile, 20, [](float, float) { return 1.0F; });
}

/// Linear RGBA8 packed for the cluster renderer (red in the low byte).
constexpr auto
packed_color(float red,
             float green,
             float blue) noexcept -> std::uint32_t
{
    const auto byte = [](float value) { return static_cast<std::uint32_t>(value * 255.0F + 0.5F); };
    return byte(red) | (byte(green) << 8U) | (byte(blue) << 16U) | (255U << 24U);
}

/// The pieces' colors (linear) and their materials (0: the color; 1: the terrain's texture).
constexpr std::array<std::uint32_t, 5> PIECE_COLORS{packed_color(0.30F, 0.30F, 0.22F), packed_color(0.42F, 0.40F, 0.37F), packed_color(0.24F, 0.15F, 0.08F),
                                                    packed_color(0.07F, 0.20F, 0.06F), packed_color(0.46F, 0.43F, 0.38F)};

} // namespace

// ================================================================================================= The plan and the content

auto
prop_mesh_guid(PropMesh mesh) -> assets::AssetGuid
{
    return assets::derive_asset_guid(VIRTUAL_WORLD_PROPS_GUID, std::format("mesh/{}", std::to_underlying(mesh)));
}

auto
ground_height(float x,
              float z) noexcept -> float
{
    const VillageSite& site = village_site();
    const float bumps = relief(x, z);
    const float outside = smoothstep(VILLAGE_INNER_RADIUS, VILLAGE_OUTER_RADIUS, std::hypot(x - site.x, z - site.z));
    return std::lerp(site.height + 0.35F * bumps, terrain(x, z).height + bumps, outside);
}

auto
plan_virtual_world(const VirtualWorldSettings& settings) -> WorldPlan
{
    WorldPlan plan{.cells = settings.cells, .extent = static_cast<float>(settings.cells) * WORLD_CELL_SIZE};
    const VillageSite& site = village_site();
    plan.village = {.x = site.x, .y = ground_height(site.x, site.z), .z = site.z};
    // The meshes: a patch per cell (row by row), then the three rocks, the trunk, the crown, the wall.
    const std::uint32_t patches = settings.cells * settings.cells;
    plan.mesh_pieces.assign(patches, WorldPiece::TERRAIN);
    plan.mesh_triangles.assign(patches, 2ULL * WORLD_PATCH_QUADS * WORLD_PATCH_QUADS);
    const auto rock_mesh_index = static_cast<std::uint32_t>(plan.mesh_pieces.size());
    for (std::size_t variant = 0; variant < ROCK_RADII.size(); ++variant)
    {
        plan.mesh_pieces.push_back(WorldPiece::ROCK);
        plan.mesh_triangles.push_back(2ULL * (2ULL << settings.detail) * ((1ULL << settings.detail) - 1ULL));
    }
    const auto trunk_index = static_cast<std::uint32_t>(plan.mesh_pieces.size());
    plan.mesh_pieces.insert(plan.mesh_pieces.end(), {WorldPiece::TRUNK, WorldPiece::CROWN, WorldPiece::WALL});
    plan.mesh_triangles.insert(plan.mesh_triangles.end(), {0, 0, 0}); // counted when the meshes are made
    const std::uint32_t crown_index = trunk_index + 1;
    const std::uint32_t wall_index = trunk_index + 2;

    // The village: an alley along X between two rows of walls, a plaza south of it with three ruined walls around it.
    const float alley_length = WALL_LENGTH * static_cast<float>(ALLEY_SEGMENTS);
    plan.alley_start = {.x = site.x - alley_length * 0.5F, .y = ground_height(site.x - alley_length * 0.5F, site.z), .z = site.z};
    plan.alley_end = {.x = site.x + alley_length * 0.5F, .y = ground_height(site.x + alley_length * 0.5F, site.z), .z = site.z};
    for (std::uint32_t segment = 0; segment < ALLEY_SEGMENTS; ++segment)
    {
        const float x = plan.alley_start.x + WALL_LENGTH * (static_cast<float>(segment) + 0.5F);
        for (const float side : {-1.0F, 1.0F})
        {
            const float z = site.z + side * (ALLEY_HALF_WIDTH + WALL_THICKNESS * 0.5F);
            plan.placements.push_back({.mesh = wall_index, .position = {.x = x, .y = ground_height(x, z), .z = z}, .yaw = 0.0F});
            ++plan.walls;
        }
    }
    plan.plaza = {.x = site.x, .y = ground_height(site.x, site.z + 17.0F), .z = site.z + 17.0F};
    for (const float degrees : {20.0F, 90.0F, 160.0F})
    {
        const float angle = degrees * 0.017453292F;
        const float x = plan.plaza.x + 13.5F * std::cos(angle);
        const float z = plan.plaza.z + 13.5F * std::sin(angle);
        plan.placements.push_back({.mesh = wall_index, .position = {.x = x, .y = ground_height(x, z), .z = z}, .yaw = -angle + 1.5707964F});
        ++plan.walls;
    }

    // Each cell: a rock now and then, trees where the ground is dry, not too steep and out of the village.
    const float corner = -plan.extent * 0.5F;
    Random random{settings.cells * 7919ULL + 17};
    for (std::uint32_t row = 0; row < settings.cells; ++row)
    {
        for (std::uint32_t column = 0; column < settings.cells; ++column)
        {
            const float x0 = corner + static_cast<float>(column) * WORLD_CELL_SIZE;
            const float z0 = corner + static_cast<float>(row) * WORLD_CELL_SIZE;
            const auto village_distance = [&](float x, float z) { return std::hypot(x - site.x, z - site.z); };
            const int rocks = random.unit() < 0.55F ? 1 : (random.unit() < 0.25F ? 2 : 0);
            for (int rock = 0; rock < rocks; ++rock)
            {
                const auto variant = std::min(static_cast<std::uint32_t>(random.unit() * 3.0F), 2U);
                const float x = random.between(x0 + 8.0F, x0 + WORLD_CELL_SIZE - 8.0F);
                const float z = random.between(z0 + 8.0F, z0 + WORLD_CELL_SIZE - 8.0F);
                const float yaw = random.between(0.0F, 6.2831853F);
                if (ground_height(x, z) < WATER_LEVEL + 0.5F || village_distance(x, z) < VILLAGE_OUTER_RADIUS + ROCK_RADII[variant])
                {
                    continue;
                }
                plan.placements.push_back({.mesh = rock_mesh_index + variant, .position = {.x = x, .y = ground_height(x, z) - 0.3F * ROCK_RADII[variant], .z = z}, .yaw = yaw});
                ++plan.rocks;
            }
            for (int tree = 0; tree < 14; ++tree)
            {
                const float x = random.between(x0 + 1.0F, x0 + WORLD_CELL_SIZE - 1.0F);
                const float z = random.between(z0 + 1.0F, z0 + WORLD_CELL_SIZE - 1.0F);
                const float yaw = random.between(0.0F, 6.2831853F);
                const float height = ground_height(x, z);
                if (height < WATER_LEVEL + 1.5F || slope(x, z) > 0.55F || village_distance(x, z) < VILLAGE_INNER_RADIUS + 4.0F || height > 70.0F)
                {
                    continue;
                }
                plan.placements.push_back({.mesh = trunk_index, .position = {.x = x, .y = height, .z = z}, .yaw = yaw});
                plan.placements.push_back({.mesh = crown_index, .position = {.x = x, .y = height, .z = z}, .yaw = yaw});
                ++plan.trees;
            }
        }
    }
    return plan;
}

auto
prepare_virtual_world(const std::filesystem::path& root,
                      const VirtualWorldSettings& settings,
                      gfx::JobScheduler& jobs) -> VirtualWorldContent
{
    VirtualWorldContent content{.plan = plan_virtual_world(settings)};
    WorldPlan& plan = content.plan;
    content.texture = prepare_terrain_texture(root, {.size = settings.texture_size, .encoding = settings.encoding}, settings.regenerate, jobs);

    // The meshes (also when the pack is there: their triangle counts are the HUD's).
    const std::uint32_t patches = settings.cells * settings.cells;
    const GeneratedMesh trunk = trunk_mesh();
    const GeneratedMesh crown = crown_mesh();
    const GeneratedMesh wall = wall_mesh();
    plan.mesh_triangles[patches + 3] = trunk.indices.size() / 3;
    plan.mesh_triangles[patches + 4] = crown.indices.size() / 3;
    plan.mesh_triangles[patches + 5] = wall.indices.size() / 3;
    content.instances = patches + static_cast<std::uint32_t>(plan.placements.size());
    content.triangles = std::uint64_t{patches} * plan.mesh_triangles[0];
    for (const Placement& placement : plan.placements)
    {
        content.triangles += plan.mesh_triangles[placement.mesh];
    }

    const std::filesystem::path pack = root / "world.gfxpack";
    const std::filesystem::path stamp = root / "world_version.txt";
    std::string written{};
    if (std::ifstream file{stamp}; file)
    {
        std::getline(file, written);
    }
    if (!settings.regenerate && written == content_key(settings) && std::filesystem::exists(pack))
    {
        content.world.bytes = std::filesystem::file_size(pack);
        std::println("world.gfxpack holds the world ({} bytes)", content.world.bytes);
        return content;
    }

    // The scene: the patches (one mesh each, at their cells' corners), the shared meshes placed by the plan.
    const std::filesystem::path source = root / "source";
    std::println("writing the world's sources ({0} x {0} cells, {1} rocks, {2} trees, {3} walls, {4} triangles at full detail) into {5}", settings.cells, plan.rocks,
                 plan.trees, plan.walls, content.triangles, path_text(source));
    std::filesystem::remove_all(source);
    std::vector<GeneratedMesh> meshes;
    std::vector<GeneratedNode> nodes;
    meshes.reserve(patches + 6);
    const float corner = -plan.extent * 0.5F;
    for (std::uint32_t row = 0; row < settings.cells; ++row)
    {
        for (std::uint32_t column = 0; column < settings.cells; ++column)
        {
            const float x0 = corner + static_cast<float>(column) * WORLD_CELL_SIZE;
            const float z0 = corner + static_cast<float>(row) * WORLD_CELL_SIZE;
            meshes.push_back(terrain_patch(std::format("terrain_{}_{}", column, row), x0, z0));
            meshes.back().material = 0;
            nodes.push_back({.name = std::format("terrain_{}_{}", column, row), .mesh = static_cast<std::uint32_t>(meshes.size() - 1), .translation = {x0, 0.0F, z0}});
        }
    }
    for (std::size_t variant = 0; variant < ROCK_RADII.size(); ++variant)
    {
        meshes.push_back(rock_mesh(std::format("rock_{}", variant), 2U << settings.detail, 1U << settings.detail, ROCK_RADII[variant],
                                   static_cast<std::uint32_t>(variant + 1)));
        meshes.back().material = 1;
    }
    meshes.push_back(trunk);
    meshes.back().material = 2;
    meshes.push_back(crown);
    meshes.back().material = 3;
    meshes.push_back(wall);
    meshes.back().material = 4;
    for (std::size_t index = 0; index < plan.placements.size(); ++index)
    {
        const Placement& placement = plan.placements[index];
        nodes.push_back({.name = std::format("{}_{}", meshes[placement.mesh].name, index),
                         .mesh = placement.mesh,
                         .translation = {placement.position.x, placement.position.y, placement.position.z},
                         .rotation = yaw_rotation(placement.yaw)});
    }
    const std::vector<GeneratedMaterial> materials{{.name = "ground", .base_color = {0.30F, 0.30F, 0.22F, 1.0F}, .roughness = 0.95F},
                                                   {.name = "rock", .base_color = {0.42F, 0.40F, 0.37F, 1.0F}, .roughness = 0.95F},
                                                   {.name = "bark", .base_color = {0.24F, 0.15F, 0.08F, 1.0F}, .roughness = 0.9F},
                                                   {.name = "needles", .base_color = {0.07F, 0.20F, 0.06F, 1.0F}, .roughness = 0.8F},
                                                   {.name = "stone", .base_color = {0.46F, 0.43F, 0.38F, 1.0F}, .roughness = 0.9F}};
    write_file(source / "world.gltf", gltf_text(meshes, materials, nodes));
    meshes.clear();
    nodes.clear();
    assets::AssetMeta meta{.guid = VIRTUAL_WORLD_GUID,
                           .scene_geometry = assets::SceneGeometrySettings{.minimum_triangles = 1, .cook = {.page_bytes = WORLD_PAGE_BYTES}},
                           .scene_world = assets::SceneWorldSettings{.cell_size = WORLD_CELL_SIZE}};
    if (settings.collision)
    {
        meta.scene_collision = assets::PhysicsShapeKind::TRIANGLE_MESH;
    }
    write_sidecar(source / "world.gltf", meta);

    std::vector<std::string> sources{"world.gltf"};
    if (settings.props)
    {
        // The props: plain meshes (their scene has no geometry settings), white (the draw tints them).
        const std::vector<GeneratedMesh> props{cylinder_mesh(), sphere_mesh("sphere", 1.0F, 24, 12), box_mesh("box", {0.5F, 0.5F, 0.5F})};
        const std::vector<GeneratedMaterial> white{{.name = "white", .base_color = {1.0F, 1.0F, 1.0F, 1.0F}, .roughness = 0.6F}};
        std::vector<GeneratedNode> placed;
        for (std::uint32_t index = 0; index < props.size(); ++index)
        {
            placed.push_back({.name = props[index].name, .mesh = index, .translation = {3.0F * static_cast<float>(index), 0.0F, 0.0F}});
        }
        write_file(source / "props.gltf", gltf_text(props, white, placed));
        write_sidecar(source / "props.gltf", assets::AssetMeta{.guid = VIRTUAL_WORLD_PROPS_GUID});
        sources.emplace_back("props.gltf");
    }
    content.world = cook_pack(source, sources, pack, root / "cache", &jobs);
    content.cooked = true;
    write_file(stamp, content_key(settings) + "\n");
    std::println("cooked {} assets into world.gfxpack ({} bytes): {} cooked, {} from the cache, {:.2f} s", content.world.assets, content.world.bytes,
                 content.world.cooked, content.world.cached, content.world.seconds);
    return content;
}

// ================================================================================================= The activator

namespace
{

/// What a cell draws: its instances, the geometries they use (held), how far its activation went.
struct CellDrawing
{
    std::vector<ClusterInstance> instances{};
    std::vector<WorldPiece> pieces{};
    std::vector<assets::AssetGuid> geometries{}; ///< Geometries acquired (released when the cell goes).
    std::uint64_t full_triangles = 0;
    std::uint32_t next = 0;                      ///< Instances of the manifest gone through.
    bool active = false;
};

/// The drawing activator: a cell's instances become cluster instances a few at a time within the update's budget; the
/// geometries they draw are added to the provider when a cell first uses them (removed when no cell does), and the cell is
/// active once every one of them is drawable (READY, or given up).
class DrawingActivator final : public assets::CellActivator
{
public:
    DrawingActivator(const assets::AssetManager& manager,
                     assets::GeometryPageProvider& provider,
                     const WorldPlan& plan)
        : m_manager{&manager}
        , m_provider{&provider}
    {
        // Which mesh each GUID is (the cooker names a scene's parts by GUIDs derived from the scene's).
        for (std::uint32_t mesh = 0; mesh < plan.mesh_pieces.size(); ++mesh)
        {
            m_pieces.emplace(assets::derive_asset_guid(VIRTUAL_WORLD_GUID, std::format("geometry/{}", mesh)),
                             Piece{.piece = plan.mesh_pieces[mesh], .triangles = plan.mesh_triangles[mesh]});
        }
    }

    auto activate(const assets::StreamedCell& cell,
                  const assets::ActivationBudget& budget) -> bool override
    {
        CellDrawing& drawing = m_cells[cell.index];
        const std::uint32_t count = cell.manifest != nullptr ? cell.manifest->instance_count() : 0;
        const gfx::Vector3 corner = assets::relative_position(cell.corner, assets::WorldPosition{}, WORLD_CELL_SIZE);
        while (drawing.next < count)
        {
            const assets::WorldInstance instance = cell.manifest->instance(drawing.next++);
            if (instance.asset >= cell.assets.size())
            {
                continue;
            }
            const assets::AssetGuid guid = cell.manifest->asset(instance.asset).guid;
            const auto handle = m_manager->handle_as<assets::GeometryAsset>(cell.assets[instance.asset].handle());
            const auto piece = m_pieces.find(guid);
            if (!handle.is_valid() || piece == m_pieces.end())
            {
                continue;
            }
            const std::optional<std::uint32_t> index = acquire(guid, handle, drawing);
            if (!index)
            {
                continue;
            }
            const assets::GeometryView& view = m_manager->get(handle).view;
            const gfx::Vector3 position = corner + gfx::Vector3{.x = instance.translation[0], .y = instance.translation[1], .z = instance.translation[2]};
            const std::uint32_t seed = (drawing.next * 2654435761U) >> 8U;
            drawing.instances.push_back({.position_scale = {position.x, position.y, position.z, instance.scale[0]},
                                         .rotation = {instance.rotation[0], instance.rotation[1], instance.rotation[2], instance.rotation[3]},
                                         .geometry = {*index, view.mesh_count(), PIECE_COLORS[std::to_underlying(piece->second.piece)],
                                                      (piece->second.piece == WorldPiece::TERRAIN ? 1U : 0U) | (seed << 8U)}});
            drawing.pieces.push_back(piece->second.piece);
            drawing.full_triangles += piece->second.triangles;
            if (budget.expired())
            {
                return false;
            }
        }
        // Active once its geometries can be drawn (their root pages in every page-table copy).
        for (const assets::AssetGuid& guid : drawing.geometries)
        {
            const assets::GeometryState state = m_provider->state(m_geometries.at(guid).handle);
            if (state != assets::GeometryState::READY && state != assets::GeometryState::ROOT_FAILED)
            {
                return false;
            }
        }
        if (!drawing.active)
        {
            drawing.active = true;
            m_changed = true;
        }
        return true;
    }

    auto deactivate(const assets::StreamedCell& cell,
                    const assets::ActivationBudget&) -> bool override
    {
        const auto found = m_cells.find(cell.index);
        if (found != m_cells.end())
        {
            for (const assets::AssetGuid& guid : found->second.geometries)
            {
                release(guid);
            }
            m_changed = m_changed || found->second.active;
            m_cells.erase(found);
        }
        return true;
    }

    /// The cells being drawn or activated.
    [[nodiscard]] auto cells() const noexcept -> const std::unordered_map<std::uint32_t, CellDrawing>&
    {
        return m_cells;
    }

    /// Whether a cell became active or went since the last call.
    auto take_changed() noexcept -> bool
    {
        return std::exchange(m_changed, false);
    }

    /// The deepest hierarchy and largest cluster among the geometries added so far.
    [[nodiscard]] auto hierarchy_depth() const noexcept -> std::uint32_t
    {
        return m_hierarchy_depth;
    }

    [[nodiscard]] auto cluster_triangles() const noexcept -> std::uint32_t
    {
        return m_cluster_triangles;
    }

    [[nodiscard]] auto geometries() const noexcept -> std::uint32_t
    {
        return static_cast<std::uint32_t>(m_geometries.size());
    }

    [[nodiscard]] auto added() const noexcept -> std::uint64_t
    {
        return m_added;
    }

    [[nodiscard]] auto removed() const noexcept -> std::uint64_t
    {
        return m_removed;
    }

    [[nodiscard]] auto failures() const noexcept -> std::uint64_t
    {
        return m_failures;
    }

private:
    struct Piece
    {
        WorldPiece piece = WorldPiece::TERRAIN;
        std::uint64_t triangles = 0;
    };

    struct Geometry
    {
        assets::GeometryHandle handle{};
        std::uint32_t index = 0;
        std::uint32_t users = 0;
    };

    /// The provider's index of @p guid's geometry, added at its first user (the cell, which holds its reference).
    auto acquire(const assets::AssetGuid& guid,
                 assets::AssetHandle<assets::GeometryAsset> handle,
                 CellDrawing& drawing) -> std::optional<std::uint32_t>
    {
        auto found = m_geometries.find(guid);
        if (found == m_geometries.end())
        {
            const assets::GeometryView& view = m_manager->get(handle).view;
            const std::expected<assets::GeometryHandle, assets::AssetError> added = m_provider->add_geometry(view);
            if (!added)
            {
                if (m_failures++ == 0)
                {
                    std::println(std::cerr, "a geometry cannot stream: {}", added.error().message);
                }
                return std::nullopt;
            }
            m_hierarchy_depth = std::max(m_hierarchy_depth, view.hierarchy_depth());
            m_cluster_triangles = std::max(m_cluster_triangles, view.maximum_cluster_triangles());
            found = m_geometries.emplace(guid, Geometry{.handle = *added, .index = m_provider->information(*added)->index}).first;
            ++m_added;
        }
        if (!std::ranges::contains(drawing.geometries, guid))
        {
            drawing.geometries.push_back(guid);
            ++found->second.users;
        }
        return found->second.index;
    }

    void release(const assets::AssetGuid& guid)
    {
        const auto found = m_geometries.find(guid);
        if (found != m_geometries.end() && --found->second.users == 0)
        {
            m_provider->remove_geometry(found->second.handle);
            m_geometries.erase(found);
            ++m_removed;
        }
    }

    const assets::AssetManager* m_manager = nullptr;
    assets::GeometryPageProvider* m_provider = nullptr;
    std::unordered_map<assets::AssetGuid, Piece> m_pieces{};
    std::unordered_map<assets::AssetGuid, Geometry> m_geometries{};
    std::unordered_map<std::uint32_t, CellDrawing> m_cells{};
    std::uint32_t m_hierarchy_depth = 0;
    std::uint32_t m_cluster_triangles = 0;
    std::uint64_t m_added = 0;
    std::uint64_t m_removed = 0;
    std::uint64_t m_failures = 0;
    bool m_changed = false;
};

} // namespace

// ================================================================================================= The world

struct VirtualWorld::State
{
    VirtualWorldDescription description;
    const VirtualWorldContent& prepared;
    MountedPack pack;
    assets::GraphicsGpuSink sink;
    assets::AssetManager manager;
    assets::ResidencyGovernor governor;
    assets::VirtualTextureFeedbackReadback texture_feedback;
    assets::VirtualTextureFeedbackReadback geometry_feedback;
    assets::GeometryPageProvider geometry;
    ClusterRenderer clusters;
    DrawingActivator drawing;
    assets::AssetReference<assets::WorldAsset> world{};
    assets::AssetReference<assets::VirtualTextureAsset> texture_head{};
    std::optional<assets::VirtualTextureProvider> textures{};
    assets::VirtualTextureHandle texture{};
    std::uint32_t texture_index = 0;
    std::optional<assets::WorldStreamer> streamer{};
    assets::StreamingSourceHandle camera{};
    std::vector<ClusterInstance> instances{};
    std::vector<ClusterRequest> requests{};
    VirtualWorldStatistics drawn{};
    std::uint64_t pumps = 0;
    std::optional<std::uint64_t> first_feedback_frame{};

    explicit State(const VirtualWorldDescription& world_description)
        : description{world_description}
        , prepared{*world_description.prepared}
        , pack{world_description.content / "world.gfxpack"}
        , sink{{.device = world_description.device, .queue_type = gfx::QueueType::TRANSFER, .frames_in_flight = FRAMES_IN_FLIGHT, .debug_name = "virtual world"}}
        // Two pumps a frame: memory reused only after the GPU finished every frame in flight (FRAMES_IN_FLIGHT + 1 frames).
        , manager{{.configuration = {.reclamation_frames = 2 * (FRAMES_IN_FLIGHT + 1)}, .source = &pack.source(), .jobs = world_description.jobs, .gpu = &sink}}
        , governor{assets::ResidencyGovernorDescription{}}
        , texture_feedback{{.device = world_description.device, .capacity = FEEDBACK_CAPACITY, .frames_in_flight = FRAMES_IN_FLIGHT, .debug_name = "terrain feedback"}}
        , geometry_feedback{{.device = world_description.device, .capacity = FEEDBACK_CAPACITY, .frames_in_flight = FRAMES_IN_FLIGHT, .debug_name = "geometry feedback"}}
        , geometry{assets::GeometryPageProviderDescription{.filesystem = &pack.filesystem(),
                                                           .sink = &sink,
                                                           .scheduler = world_description.jobs,
                                                           .slot_bytes = WORLD_PAGE_BYTES,
                                                           .slots = world_description.geometry_slots,
                                                           .maximum_geometries = 2048,
                                                           .page_table_entries = 1U << 19U,
                                                           .loads_in_flight = 64,
                                                           .loads_per_frame = 64,
                                                           .page_table_bytes_per_frame = 256 * 1024,
                                                           .name = "virtual world"}}
        , clusters{*world_description.device, world_description.color_format, 32768, 32768}
        , drawing{manager, geometry, world_description.prepared->plan}
    {
        // Both packs through one virtual filesystem.
        pack.mount(world_description.content / "terrain.gfxpack");
        manager.register_type<assets::VirtualTextureAsset>();
        manager.register_type<assets::GeometryAsset>();
        manager.register_type<assets::WorldAsset>();
        manager.register_type<assets::WorldCellAsset>();
        manager.register_type<assets::MaterialAsset>();
        manager.register_type<assets::TextureAsset>();
        manager.register_type<assets::MeshAsset>();
        manager.register_type<assets::BlobAsset>();
        if (world_description.register_types)
        {
            world_description.register_types(manager);
        }
        texture_head = manager.request<assets::VirtualTextureAsset>(TERRAIN_GUID, {.priority = assets::RequestPriority::HIGH});
        world = manager.request<assets::WorldAsset>(assets::derive_asset_guid(VIRTUAL_WORLD_GUID, assets::WORLD_KEY), {.priority = assets::RequestPriority::CRITICAL});
        clusters.set_provider(geometry);
        arrange_governor();
    }

    /// The governor's providers in the order they give memory back: the geometry's detail, the texture's, the streamer's radii,
    /// then the manager (what the cells released).
    void arrange_governor()
    {
        for (assets::ResidencyProvider* provider : std::vector(governor.providers().begin(), governor.providers().end()))
        {
            governor.remove(*provider);
        }
        governor.add(geometry);
        if (textures)
        {
            governor.add(*textures);
        }
        if (streamer)
        {
            governor.add(*streamer);
        }
        governor.add(manager);
    }

    ~State()
    {
        // The cells go back through every activator (the drawing one gives its geometries back) before anything else goes.
        if (streamer)
        {
            streamer->deactivate_all();
        }
    }

    State(const State&) = delete;
    auto operator=(const State&) -> State& = delete;

    void start_textures()
    {
        const assets::VirtualTextureView& head = manager.get(texture_head).view;
        textures.emplace(assets::VirtualTextureProviderDescription{.filesystem = &pack.filesystem(),
                                                                   .sink = &sink,
                                                                   .scheduler = description.jobs,
                                                                   .pools = {{.tile_size = head.tile_size(), .formats = {head.layer(0).format}, .array_layers = 8}},
                                                                   .maximum_textures = 4,
                                                                   .page_table_entries = std::max(head.tile_count(), 1024U),
                                                                   .loads_per_frame = 32,
                                                                   .name = "terrain"});
        arrange_governor();
        const std::expected<assets::VirtualTextureHandle, assets::AssetError> added = textures->add_texture(head);
        if (!added)
        {
            throw std::runtime_error{std::format("the terrain's texture cannot stream: {}", added.error().message)};
        }
        texture = *added;
        texture_index = textures->information(texture)->index;
    }

    void start_streaming(gfx::Vector3 eye,
                         gfx::Vector3 view)
    {
        std::vector<assets::CellActivator*> activators{&drawing};
        activators.insert(activators.end(), description.activators.begin(), description.activators.end());
        streamer.emplace(assets::WorldStreamerDescription{.manager = &manager,
                                                          .world = world,
                                                          .activators = activators,
                                                          .load_radius = description.load_radius,
                                                          .unload_radius = description.unload_radius,
                                                          .fast_travel_radius = WORLD_CELL_SIZE,
                                                          .relax_updates = 30});
        arrange_governor();
        camera = streamer->add_source({.position = position_of(eye), .view_direction = {view.x, view.y, view.z}});
        streamer->fast_travel(camera, position_of(eye));
    }

    /// The instances of every active cell, a request per mesh of each.
    void rebuild_instances()
    {
        instances.clear();
        requests.clear();
        drawn = {};
        for (const auto& [index, cell] : drawing.cells())
        {
            static_cast<void>(index);
            if (!cell.active)
            {
                continue;
            }
            instances.insert(instances.end(), cell.instances.begin(), cell.instances.end());
            drawn.full_triangles += cell.full_triangles;
            for (const WorldPiece piece : cell.pieces)
            {
                ++drawn.pieces[std::to_underlying(piece)];
            }
        }
        for (std::uint32_t instance = 0; instance < instances.size(); ++instance)
        {
            for (std::uint32_t mesh = 0; mesh < instances[instance].geometry[1]; ++mesh)
            {
                requests.push_back({.instance = instance, .mesh = mesh});
            }
        }
        drawn.instances = static_cast<std::uint32_t>(instances.size());
        clusters.set_instances(instances, requests, drawing.hierarchy_depth(), drawing.cluster_triangles());
    }
};

VirtualWorld::VirtualWorld(const VirtualWorldDescription& description)
    : m_state{std::make_unique<State>(description)}
{
}

VirtualWorld::~VirtualWorld() = default;

void
VirtualWorld::update(std::uint64_t frame,
                     gfx::Vector3 eye,
                     gfx::Vector3 velocity,
                     gfx::Vector3 view)
{
    State& state = *m_state;
    state.manager.pump(++state.pumps);
    if (!state.textures && state.manager.state(state.texture_head) == assets::AssetState::READY)
    {
        state.start_textures();
    }
    if (!state.streamer && state.manager.state(state.world) == assets::AssetState::READY)
    {
        state.start_streaming(eye, view);
    }
    if (state.streamer)
    {
        state.streamer->update_source(state.camera, {.position = position_of(eye), .velocity = {velocity.x, velocity.y, velocity.z}, .view_direction = {view.x, view.y, view.z}});
        state.streamer->update(frame);
    }
    state.manager.pump(++state.pumps);
    if (state.drawing.take_changed())
    {
        state.rebuild_instances();
    }
}

void
VirtualWorld::prepare(gfx::GraphicsRecorder& recorder,
                      const ExampleFrame& frame,
                      const gfx::camera::Camera& camera,
                      const ClusterSettings& settings)
{
    State& state = *m_state;
    if (state.first_feedback_frame && frame.gpu_frame >= *state.first_feedback_frame + FRAMES_IN_FLIGHT)
    {
        if (state.textures)
        {
            state.textures->submit_feedback(state.texture_feedback.entries(frame.gpu_frame - FRAMES_IN_FLIGHT));
        }
    }
    if (state.clusters.read_counts(frame.gpu_frame))
    {
        state.geometry.submit_feedback(state.geometry_feedback.geometry_entries(frame.gpu_frame - FRAMES_IN_FLIGHT));
    }
    static_cast<void>(state.governor.update());
    if (state.textures)
    {
        state.textures->update(frame.gpu_frame);
    }
    state.geometry.update(frame.gpu_frame);
    state.texture_feedback.record_reset(recorder, frame.gpu_frame);
    state.geometry_feedback.record_reset(recorder, frame.gpu_frame);
    state.first_feedback_frame = state.first_feedback_frame.value_or(frame.gpu_frame);
    state.clusters.record_traversal(recorder, frame.gpu_frame, state.sink.shader_index(state.geometry.current_page_table()),
                                    state.geometry_feedback.shader_index(frame.gpu_frame), camera, frame.extent, settings);
}

void
VirtualWorld::draw(gfx::RenderingCommands& commands,
                   const ExampleFrame& frame,
                   WorldView view,
                   bool wireframe) const
{
    const State& state = *m_state;
    const ClusterView cluster_view = view == WorldView::CLUSTERS ? ClusterView::CLUSTERS
                                     : view == WorldView::LEVELS ? ClusterView::LEVELS
                                     : view == WorldView::PAGES  ? ClusterView::PAGES
                                                                 : ClusterView::SHADED;
    std::optional<ClusterMaterial> material{};
    if (state.textures)
    {
        material = ClusterMaterial{.texture_table = state.sink.shader_index(state.textures->current_page_table()),
                                   .texture = state.texture_index,
                                   .feedback = state.texture_feedback.shader_index(frame.gpu_frame),
                                   .frame = frame.gpu_frame,
                                   .texture_view = std::to_underlying(view == WorldView::TEXTURE_LEVELS      ? TerrainView::LEVELS
                                                                     : view == WorldView::TEXTURE_FALLBACKS ? TerrainView::FALLBACKS
                                                                                                            : TerrainView::TEXTURE),
                                   .terrain_size = TERRAIN_SIZE,
                                   .water_level = WATER_LEVEL,
                                   .fog = {0.50F, 0.60F, 0.72F, 1.5F / std::max(state.description.load_radius, 1.0F)}};
    }
    state.clusters.draw(commands, frame.gpu_frame, state.sink.shader_index(state.geometry.current_page_table()), cluster_view, material ? &*material : nullptr);
    if (wireframe)
    {
        state.clusters.draw_wireframe(commands, frame.gpu_frame, state.sink.shader_index(state.geometry.current_page_table()));
    }
}

void
VirtualWorld::finish(gfx::GraphicsRecorder& recorder,
                     const ExampleFrame& frame)
{
    State& state = *m_state;
    state.texture_feedback.record_readback(recorder, frame.gpu_frame);
    state.geometry_feedback.record_readback(recorder, frame.gpu_frame);
    state.clusters.record_counts(recorder, frame.gpu_frame);
}

void
VirtualWorld::synchronize(std::vector<gfx::TimelineSemaphoreWait>& waits) const
{
    // The page tables and pages this frame reads were copied by the sink's submissions (submitted, maybe not completed).
    waits.push_back(m_state->sink.submissions_wait(gfx::PipelineStage::COMPUTE_SHADER | gfx::PipelineStage::VERTEX_SHADER | gfx::PipelineStage::FRAGMENT_SHADER));
}

auto
VirtualWorld::ready() const noexcept -> bool
{
    const State& state = *m_state;
    return state.textures && state.textures->state(state.texture) == assets::VirtualTextureState::READY && state.streamer
           && !state.streamer->fast_travel_progress().travelling && state.drawn.instances > 0;
}

auto
VirtualWorld::fast_travel(gfx::Vector3 destination) -> bool
{
    State& state = *m_state;
    if (!state.streamer)
    {
        return false;
    }
    state.streamer->fast_travel(state.camera, position_of(destination));
    return true;
}

auto
VirtualWorld::add_source(gfx::Vector3 position,
                         float radius_scale) -> std::optional<assets::StreamingSourceHandle>
{
    State& state = *m_state;
    if (!state.streamer)
    {
        return std::nullopt;
    }
    return state.streamer->add_source({.position = position_of(position), .radius_scale = radius_scale});
}

auto
VirtualWorld::active_at(gfx::Vector3 point) const noexcept -> bool
{
    const State& state = *m_state;
    if (!state.streamer)
    {
        return false;
    }
    const assets::WorldPosition position = position_of(point);
    const std::optional<std::uint32_t> cell = state.streamer->find_cell(0, {.x = position.cell[0], .z = position.cell[2]});
    return cell && state.streamer->cell_state(*cell) == assets::WorldCellState::ACTIVE;
}

auto
VirtualWorld::manager() noexcept -> assets::AssetManager&
{
    return m_state->manager;
}

auto
VirtualWorld::sink() noexcept -> assets::GraphicsGpuSink&
{
    return m_state->sink;
}

auto
VirtualWorld::governor() noexcept -> assets::ResidencyGovernor&
{
    return m_state->governor;
}

auto
VirtualWorld::streamer() const noexcept -> const assets::WorldStreamer*
{
    return m_state->streamer ? &*m_state->streamer : nullptr;
}

auto
VirtualWorld::streamer() noexcept -> assets::WorldStreamer*
{
    return m_state->streamer ? &*m_state->streamer : nullptr;
}

auto
VirtualWorld::textures() const noexcept -> const assets::VirtualTextureProvider*
{
    return m_state->textures ? &*m_state->textures : nullptr;
}

auto
VirtualWorld::geometry() const noexcept -> const assets::GeometryPageProvider&
{
    return m_state->geometry;
}

auto
VirtualWorld::clusters() const noexcept -> const ClusterRenderer&
{
    return m_state->clusters;
}

auto
VirtualWorld::world_view() const noexcept -> const assets::WorldView*
{
    return m_state->streamer ? &m_state->streamer->world() : nullptr;
}

auto
VirtualWorld::statistics() const noexcept -> VirtualWorldStatistics
{
    VirtualWorldStatistics statistics = m_state->drawn;
    statistics.geometries = m_state->drawing.geometries();
    statistics.geometries_added = m_state->drawing.added();
    statistics.geometries_removed = m_state->drawing.removed();
    statistics.geometries_refused = m_state->drawing.failures();
    return statistics;
}

auto
VirtualWorld::plan() const noexcept -> const WorldPlan&
{
    return m_state->prepared.plan;
}

auto
VirtualWorld::world_asset() const noexcept -> const assets::AssetReference<assets::WorldAsset>&
{
    return m_state->world;
}

auto
VirtualWorld::load_radius() const noexcept -> float
{
    return m_state->description.load_radius;
}

auto
VirtualWorld::unload_radius() const noexcept -> float
{
    return m_state->description.unload_radius;
}

auto
VirtualWorld::position_of(gfx::Vector3 point) -> assets::WorldPosition
{
    return assets::world_position(std::array{double{point.x}, double{point.y}, double{point.z}}, WORLD_CELL_SIZE);
}

// ================================================================================================= The map

namespace
{

/// The colors of WorldCellState (the map).
constexpr std::array<gfx::ui::Color, 6> STATE_COLORS{
    gfx::ui::Color::from_rgba8(46, 48, 54),   // UNLOADED
    gfx::ui::Color::from_rgba8(70, 110, 210), // REQUESTED
    gfx::ui::Color::from_rgba8(60, 180, 220), // LOADING
    gfx::ui::Color::from_rgba8(230, 200, 60), // LOADED
    gfx::ui::Color::from_rgba8(70, 190, 90),  // ACTIVE
    gfx::ui::Color::from_rgba8(220, 80, 60)}; // DEACTIVATING
constexpr std::array<std::string_view, 6> STATE_NAMES{"unloaded", "requested", "loading", "loaded", "active", "deactivating"};
constexpr gfx::ui::Color UNLOADED_TEXT_COLOR = gfx::ui::Color::from_rgba8(150, 154, 162);

} // namespace

void
draw_cell_map(gfx::ui::UiFrame& ui,
              const VirtualWorld& world,
              gfx::Vector3 eye,
              gfx::Vector3 forward,
              float side)
{
    const assets::WorldStreamer* streamer = world.streamer();
    if (streamer == nullptr)
    {
        return;
    }
    const assets::WorldView& view = streamer->world();
    const float extent = world.plan().extent;
    const float scale = side / extent;
    const float corner = -extent * 0.5F;
    const gfx::Vector2 origin = ui.cursor_screen_position();
    gfx::ui::DrawList& list = ui.window_draw_list();
    list.add_rectangle_filled({.left = origin.x, .top = origin.y, .right = origin.x + side, .bottom = origin.y + side}, gfx::ui::Color::from_rgba8(20, 22, 26));
    const float cell_pixels = WORLD_CELL_SIZE * scale;
    for (std::uint32_t index = 0; index < view.cell_count(); ++index)
    {
        const assets::WorldCell cell = view.cell(index);
        const float left = origin.x + (static_cast<float>(cell.coordinates.x) * WORLD_CELL_SIZE - corner) * scale;
        const float top = origin.y + (static_cast<float>(cell.coordinates.z) * WORLD_CELL_SIZE - corner) * scale;
        const gfx::ui::Color color = STATE_COLORS[std::to_underlying(streamer->cell_state(index))];
        list.add_rectangle_filled({.left = left + 0.5F, .top = top + 0.5F, .right = left + cell_pixels - 0.5F, .bottom = top + cell_pixels - 0.5F}, color);
    }
    const gfx::Vector2 at{.x = origin.x + (eye.x - corner) * scale, .y = origin.y + (eye.z - corner) * scale};
    const float factor = streamer->statistics().radius_factor;
    list.add_circle(at, world.load_radius() * factor * scale, gfx::ui::Color::from_rgba8(255, 255, 255, 200));
    list.add_circle(at, world.unload_radius() * factor * scale, gfx::ui::Color::from_rgba8(255, 255, 255, 90));
    const gfx::Vector2 flat{.x = forward.x, .y = forward.z};
    const float length = std::max(std::sqrt(flat.x * flat.x + flat.y * flat.y), 1e-6F);
    list.add_line(at, {.x = at.x + flat.x / length * 14.0F, .y = at.y + flat.y / length * 14.0F}, gfx::ui::Color::from_rgba8(255, 255, 255), 2.0F);
    list.add_circle_filled(at, 3.5F, gfx::ui::Color::from_rgba8(255, 255, 255));
    const gfx::Vector3 village = world.plan().village;
    list.add_circle({.x = origin.x + (village.x - corner) * scale, .y = origin.y + (village.z - corner) * scale}, VILLAGE_INNER_RADIUS * scale,
                    gfx::ui::Color::from_rgba8(240, 150, 60), 1.5F);
    ui.dummy({.x = side, .y = side});
    const assets::WorldStreamerStatistics statistics = streamer->statistics();
    for (std::size_t state = 0; state < STATE_NAMES.size(); ++state)
    {
        if (state % 3 != 0)
        {
            ui.same_line();
        }
        ui.text_colored(state == 0 ? UNLOADED_TEXT_COLOR : STATE_COLORS[state], "{} {}", STATE_NAMES[state], statistics.cells[state]);
    }
}

} // namespace asset_examples
