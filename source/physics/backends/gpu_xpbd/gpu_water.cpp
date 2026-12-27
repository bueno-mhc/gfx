// Water: the application's object, and GpuWater: the tile pool on the GPU, what each step asks of the quadtree (fronts,
// shorelines, bodies, regions, obstacles) and the passes that follow (tiles started, split, joined), what the world's static
// and kinematic colliders make of their cells (beds raised, ways narrowed or closed), the edits' passes, what the water and
// the world's dynamic bodies do to each other before each substep (which tiles each is over, which sleeping ones wake), a step's
// updates (ghost cells, the seams between levels, then the fused update of water_update.comp), the tiles' summaries and what
// they decide: whether the updates were short enough (else the step is run again with more) and how many the next step takes.
// What it shows is in gpu_water_views.cpp and gpu_water_debug.cpp.
module;

#include <gfx/profiler.hpp>
#include <stddef.h>

module gfx.physics.gpu_xpbd;

import gfx.profiler;
import gfx.profiler.graphics;

import std;
import gfx.core.binary;
import gfx.core.handles;
import gfx.core.math;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.physics.enums;
import gfx.physics.errors;
import gfx.physics.handles;
import gfx.physics.debug_draw;
import gfx.physics.gpu_xpbd.shaders;
import :settings;
import :probing;
import :resources;
import :water;
import :water_quadtree;
import :water_state;
import :water_views;

namespace gfx::physics::gpu_xpbd
{

namespace
{

// ===================================================================================================== shared layouts

/// Values of a plane of a tile: its cells and their ghosts.
constexpr std::uint32_t TILE_ROW = WATER_TILE_CELLS + 2 * WATER_HALO_CELLS;
constexpr std::uint32_t TILE_VALUES = TILE_ROW * TILE_ROW;
constexpr std::uint64_t PLANE_BYTES = std::uint64_t{TILE_VALUES} * sizeof(float);
/// Planes of the water's state (depth, momentum along x and z, the depth's rounding rest) and of what it flows over (bed, bed raised by obstacles,
/// the bodies' displacement, the open share), and of what regions and boundaries make of its cells (marks, the flow map's
/// velocity, the boundary's share).
constexpr std::uint64_t STATE_TILE_BYTES = 4 * PLANE_BYTES;
constexpr std::uint64_t FIELD_TILE_BYTES = 4 * PLANE_BYTES;
constexpr std::uint64_t MARK_TILE_BYTES = 4 * PLANE_BYTES;
/// And of what the bodies in a cell give its water (the velocities it takes, how fast).
constexpr std::uint64_t PUSH_TILE_BYTES = 3 * PLANE_BYTES;
static_assert(WATER_MAXIMUM_TILES * std::max({STATE_TILE_BYTES, FIELD_TILE_BYTES, MARK_TILE_BYTES}) <= GPU_XPBD_STORAGE_BUFFER_RANGE, "a water's buffers must be addressable on every device");
/// The seams' fluxes of a tile: four sides, half a side of faces, four values.
constexpr std::uint64_t SEAM_TILE_BYTES = std::uint64_t{4} * (WATER_TILE_CELLS / 2) * 4 * sizeof(float);

/// What every pass of a water reads (WaterParameters in water.glsl).
struct GpuWaterParameters
{
    float minimum_x = 0.0F;        ///< The domain's corner.
    float minimum_z = 0.0F;
    float finest_cell_size = 0.0F; ///< Of level 0.
    float gravity = 0.0F;          ///< Downward, positive.
    float update_seconds = 0.0F;   ///< Of an update.
    float dry_depth = 0.0F;
    float maximum_speed = 0.0F;
    float default_bed = 0.0F;      ///< Where no bathymetry covers.
    std::uint32_t flux = 0;        ///< WaterFlux.
    std::uint32_t finest_cells_x = 0; ///< The domain in cells of level 0.
    std::uint32_t finest_cells_z = 0;
    std::uint32_t active_count = 0;   ///< Active tiles.
    std::uint32_t region_count = 0;   ///< Regions (the first: the description's parameters).
    std::uint32_t boundary_count = 0;
    std::uint32_t tiles = 0;          ///< Bindless indices: the headers,
    std::uint32_t active_tiles = 0;   ///< the active slots,
    std::uint32_t fields = 0;         ///< the fields,
    std::uint32_t marks = 0;          ///< the marks,
    std::uint32_t summaries = 0;      ///< the summaries,
    std::uint32_t bathymetries = 0;   ///< the bathymetries' records,
    std::uint32_t heights = 0;        ///< and heights,
    std::uint32_t regions = 0;        ///< the regions' records,
    std::uint32_t points = 0;         ///< their corners and flow velocities,
    std::uint32_t boundaries = 0;     ///< the boundaries' records,
    std::uint32_t seams = 0;          ///< the seams' fluxes,
    std::uint32_t obstacles = 0;      ///< the obstacles' records,
    std::uint32_t obstacle_lists = 0; ///< those over each tile,
    std::uint32_t shape_tables = 0;   ///< and the world's shape table.
    float obstacle_clearance = 0.0F;  ///< Under an obstacle standing on the bed at most.
    float minimum_open_share = 0.0F;  ///< Of a cell posts stand in.
    std::uint32_t coarsest_level = 0;
    std::uint32_t step_parameters = INVALID_BINDLESS_INDEX; ///< The world's step (GpuStepParameters: its bodies),
    std::uint32_t pushes = 0;         ///< what the bodies give the cells' water,
    std::uint32_t bodies = 0;         ///< the bodies' records,
    std::uint32_t pieces = 0;         ///< their pieces',
    std::uint32_t piece_states = 0;   ///< what a substep finds of those,
    std::uint32_t body_results = 0;   ///< and of the bodies;
    std::uint32_t body_lists = 0;     ///< the pieces over each tile,
    std::uint32_t tile_map = 0;       ///< and the tiles by level and place
    std::uint32_t tile_map_mask = 0;  ///< (its entries less one).
    float density = 0.0F;             ///< The water's.
    float buoyancy = 0.0F;            ///< WaterCoupling::buoyancy.
    float slow_drag_speed = 0.0F;     ///< A body's drag falls no more below it.
    float bob_damping = 0.0F;         ///< WaterCoupling::damping.
    std::uint32_t body_cells = 0;     ///< The pieces' shares of the cells (water_body_cells.comp),
    std::uint32_t body_entries = 0;   ///< and the first word of the entries in the bodies' lists.
    std::array<std::uint32_t, 2> reserved{};
};
static_assert(sizeof(GpuWaterParameters) == 192 && offsetof(GpuWaterParameters, tiles) == 56 && offsetof(GpuWaterParameters, coarsest_level) == 120);

/// A tile's header (WaterTile in water.glsl).
struct GpuWaterTile
{
    std::uint32_t x = 0;                      ///< Its place among the tiles of its level.
    std::uint32_t z = 0;
    std::uint32_t level = 0;                  ///< Its level.
    std::uint32_t sides = 0;                  ///< Beyond each half of each side (4 bits each, low x, high x, low z, high z).
    std::array<std::uint32_t, 8> neighbors{}; ///< Their slots.
    std::uint32_t cells_x = WATER_TILE_CELLS; ///< Its cells inside the domain.
    std::uint32_t cells_z = WATER_TILE_CELLS;
    std::uint32_t flags = 0;                  ///< TILE_HAS_BOUNDARY, TILE_STILL.
    std::uint32_t still_beyond = 0;           ///< Bit 2 side + half: one of the two tiles there is still, the other not.
};
static_assert(sizeof(GpuWaterTile) == 64);

/// GpuWaterTile::flags: a boundary (or its sponge) may reach the tile.
constexpr std::uint32_t TILE_HAS_BOUNDARY = 1;
constexpr std::uint32_t TILE_STILL = 2;

/// A region's record (WaterRegion in water.glsl).
struct GpuWaterRegion
{
    std::uint32_t mode = 0;           ///< WaterRegionMode.
    float manning = 0.0F;             ///< Roughness.
    float wind_x = 0.0F;              ///< Wind stress over the density.
    float wind_z = 0.0F;
    float form_drag = 0.0F;           ///< The posts' drag coefficient.
    float relaxation_rate = 0.0F;     ///< A river's, per second (a lake: 0).
    std::uint32_t first_corner = 0;   ///< Its polygon, among the points.
    std::uint32_t corner_count = 0;
    float flow_minimum_x = 0.0F;      ///< Its flow map.
    float flow_minimum_z = 0.0F;
    float flow_spacing = 1.0F;
    std::uint32_t flow_count_x = 0;
    std::uint32_t flow_count_z = 0;
    std::uint32_t first_velocity = 0; ///< Among the points.
    float ripple_fade = 0.0F;         ///< How its ripples fade: WATER_RIPPLE_CELLS² / (2 π² ripple_reach), per meter (0: they do not).
    std::uint32_t reserved = 0;
};
static_assert(sizeof(GpuWaterRegion) == 64);

/// A boundary's record (WaterBoundary in water.glsl).
struct GpuWaterBoundary
{
    std::uint32_t kind = 0;           ///< WaterBoundaryKind.
    std::uint32_t edge = 0;           ///< The side of the domain it lies on + 1 (0: inside).
    WaterPoint first{};               ///< Its segment inside the domain.
    WaterPoint second{};
    float level = 0.0F;               ///< Rounded as beds are.
    float discharge = 0.0F;           ///< m³/s; a weir: its C, less what the steps of its faces add to its length.
    float unit_discharge = 0.0F;      ///< m²/s.
    WaterPoint velocity{};            ///< Given, or the direction into the domain.
    std::uint32_t velocity_given = 0;
    float sponge_width = 0.0F;
    float inverse_length = 0.0F;      ///< 0 for a point.
    std::array<std::uint32_t, 2> reserved{};
};
static_assert(sizeof(GpuWaterBoundary) == 64);

/// A bathymetry's record (water_tiles.comp).
struct GpuBathymetry
{
    float minimum_x = 0.0F;
    float minimum_z = 0.0F;
    float spacing = 0.0F;
    std::uint32_t count_x = 0;
    std::uint32_t count_z = 0;
    std::uint32_t first = 0; ///< Its first height.
    std::array<std::uint32_t, 2> reserved{};
};
static_assert(sizeof(GpuBathymetry) == 32);

/// A tile's summary (SUMMARY_* in water.glsl).
struct GpuWaterSummary
{
    std::uint32_t wet_cells = 0;
    std::uint32_t non_finite_cells = 0;
    float minimum_surface = 0.0F;
    float maximum_surface = 0.0F;
    float depth_sum = 0.0F;
    float maximum_speed = 0.0F;
    float first_rate = 0.0F;   ///< The largest share of a cell crossed per second, in the step's first update,
    float maximum_rate = 0.0F; ///< in all of them.
    std::uint32_t clamped_cells = 0;
    std::array<float, 4> exchanged{}; ///< The depth the boundaries gave the cells of each quarter.
    std::uint32_t fronts = 0;         ///< Bit 2 side + half: water runs toward that half of that edge.
    std::uint32_t flowing_cells = 0;  ///< Cells deeper than a film (which hardly runs: a tile of them is dry ground).
    float open_surface = 0.0F;        ///< The highest surface of the cells nothing raises.
};
static_assert(sizeof(GpuWaterSummary) == 64);

/// Where the water of a split or joined tile comes from (a command of water_tiles.comp).
struct GpuWaterCommand
{
    std::uint32_t slot = 0;
    std::uint32_t reserved = 0;
    std::array<std::uint32_t, 4> sources{}; ///< Slots; NO_WATER_TILE: dry ground.
    std::array<std::uint32_t, 2> reserved_too{};
};
static_assert(sizeof(GpuWaterCommand) == 32);

/// An obstacle's record (Obstacle in water_obstacles.comp).
struct GpuWaterObstacle
{
    Vector3 position{};
    std::uint32_t shape = 0;      ///< A convex shape of the shape table.
    GpuVector orientation{};
    Vector3 minimum{};            ///< Its box.
    float width = 0.0F;           ///< Its least horizontal width.
    Vector3 maximum{};
    float ceiling = 0.0F;         ///< A kinematic one raises the bed to it at most where it covers a cell whole,
    std::uint32_t kinematic = 0;
    float level = 0.0F;           ///< and to this, the level of the water around it, where it covers a part of one.
    std::array<std::uint32_t, 2> reserved{};
};
static_assert(sizeof(GpuWaterObstacle) == 80 && offsetof(GpuWaterObstacle, width) == 44);

/// A tile and the obstacles, or the bodies' pieces, over it (a command of water_obstacles.comp, of water_bodies.comp).
struct GpuTileCommand
{
    std::uint32_t slot = 0;
    std::uint32_t first = 0; ///< Their first place in the lists,
    std::uint32_t count = 0; ///< and how many.
    std::uint32_t reserved = 0;
};
static_assert(sizeof(GpuTileCommand) == 16);

/// A piece over a tile (an entry of the bodies' lists: water_body_cells.comp finds its shares of the tile's values, then
/// water_bodies.comp sums them tile by tile).
struct GpuBodyEntry
{
    std::uint32_t piece = 0;
    std::uint32_t values = 0;      ///< Those of the tile it may be over: the lowest x and z, the highest x and z (a byte each).
    std::uint32_t first_share = 0; ///< Where their shares go.
    std::uint32_t slot = 0;        ///< The tile's.
};
static_assert(sizeof(GpuBodyEntry) == 16 && (WATER_TILE_CELLS + 2 * WATER_HALO_CELLS) <= 256);

/// No surface (NO_LEVEL in water_bodies.glsl).
constexpr float NO_LEVEL = -1.0e30F;

/// A body's record (WaterBody in water_bodies.glsl).
struct GpuWaterBody
{
    std::uint32_t slot = 0;        ///< In the world's arrays.
    std::uint32_t first_piece = 0; ///< Among the pieces' records.
    std::uint32_t piece_count = 0;
    float level = NO_LEVEL;        ///< The surface of the open water near it.
};
static_assert(sizeof(GpuWaterBody) == 16);

/// A convex piece of a body (WaterPiece in water_bodies.glsl).
struct GpuWaterPiece
{
    Vector3 position{};           ///< About its body's center of mass, in its frame.
    std::uint32_t shape = 0;      ///< A convex shape of the shape table.
    GpuVector orientation{};
    WaterPoint minimum{};         ///< What it does not leave in the step.
    WaterPoint maximum{};
    float volume = 0.0F;
    float drag = 0.0F;            ///< Its drag coefficient.
    float added_mass = 0.0F;      ///< The share of the water it displaces that moves with it.
    std::uint32_t body = 0;       ///< Among the bodies' records.
};
static_assert(sizeof(GpuWaterPiece) == 64);

/// Bytes of a piece's state in a substep (PieceState in water_bodies.glsl).
constexpr std::uint32_t PIECE_STATE_BYTES = 64;

/// What a substep finds of a body (BodyResult in water_couple.comp).
struct GpuWaterBodyResult
{
    Vector3 force{};          ///< Its lift and drag.
    float volume = 0.0F;      ///< Submerged.
    Vector3 torque{};
    float surface = 0.0F;     ///< Around it, at its center.
    WaterPoint velocity{};    ///< The water's around it.
    float share = 0.0F;       ///< Submerged, of its volume.
    float added_mass = 0.0F;
};
static_assert(sizeof(GpuWaterBodyResult) == 48);

/// What water does to a shape that moves through it: the drag coefficient of the area it shows, and the mass of the water
/// that moves with it, as a share of the water it displaces (textbook figures, between its attitudes).
struct ShapeInWater
{
    float drag = 1.0F;
    float added_mass = 0.5F;
};

[[nodiscard]] constexpr auto
in_water(ShapeKind kind) noexcept -> ShapeInWater
{
    switch (kind)
    {
        case ShapeKind::SPHERE:
            return {.drag = 0.47F, .added_mass = 0.5F};
        case ShapeKind::CAPSULE:
            return {.drag = 0.8F, .added_mass = 0.7F};
        case ShapeKind::CYLINDER:
            return {.drag = 0.9F, .added_mass = 0.8F};
        case ShapeKind::CONE:
            return {.drag = 0.6F, .added_mass = 0.6F};
        case ShapeKind::BOX:
            return {.drag = 1.05F, .added_mass = 0.7F};
        default:
            return {.drag = 0.9F, .added_mass = 0.65F};
    }
}

/// The place of a tile in the tile map (tile_map_entry() in water_lookup.glsl).
[[nodiscard]] constexpr auto
tile_map_entry(const TilePlace& place,
               std::uint32_t mask) noexcept -> std::uint32_t
{
    std::uint32_t hash = (place.x * 0x9E3779B1U) ^ (place.z * 0x85EBCA77U) ^ (place.level * 0xC2B2AE3DU);
    hash ^= hash >> 15U;
    return hash & mask;
}

/// The push constants of the water's passes (water.glsl).
struct WaterPush
{
    std::uint32_t parameters = 0; ///< Bindless indices: the parameters,
    std::uint32_t source = 0;     ///< the state read,
    std::uint32_t target = 0;     ///< the state written;
    std::uint32_t mode = 0;       ///< the pass's mode;
    std::uint32_t list = 0;       ///< a list of tiles or corners,
    std::uint32_t first = 0;      ///< its first entry used,
    std::uint32_t count = 0;      ///< how many (corners, or bathymetries laid).
    float level = 0.0F;           ///< A fill's surface
    float velocity_x = 0.0F;      ///< and velocity.
    float velocity_z = 0.0F;
    std::uint32_t commands = 0;   ///< The first command in the bodies' lists.
    std::uint32_t accumulate = 0; ///< The bodies' forces are added to another water's.
};

/// The parts of a tile's values the obstacles' passes and water_bodies.comp give a workgroup each (TILE_PARTS in their
/// shaders): a workgroup per tile left most of the GPU idle while a few walked their 1296 values.
constexpr std::uint32_t TILE_PARTS = 6;

/// A dispatch holds so many workgroups at most (capabilities.cpp).
constexpr std::uint32_t MOST_WORKGROUPS = 65535;

/// The modes of water_tiles.comp.
enum class TilePass : std::uint32_t
{
    ACTIVATE = 0,
    SAMPLE_BED = 1,
    FILL = 2,
    SPLIT = 3,
    JOIN = 4,
};

/// The level an obstacle thinner than the finest cells asks for: any.
constexpr std::uint32_t ANY_LEVEL = WATER_MAXIMUM_LEVEL + 1;

/// The modes of water_obstacles.comp.
enum class ObstaclePass : std::uint32_t
{
    RAISE = 0,
    OPEN = 1,
};

/// The modes of water_couple.comp and water_bodies.comp.
enum class BodyPass : std::uint32_t
{
    SURFACE = 0, ///< The bodies in the water as it is,
    LEVEL = 1,   ///< or in water at a level, before it is filled.
};

/// What the water did to a body at the end of a step.
struct BodyLoad
{
    std::uint32_t slot = 0;
    RigidBodyHandle body{};
    Vector3 force{};
    Vector3 torque{};
};

// ===================================================================================================== checks

constexpr std::string_view CREATE_WATER = "gpu_xpbd::create_water";

/// Throws a PhysicsError naming every problem of @p problems (nothing when there is none).
void
throw_problems(std::string_view operation,
               std::span<const std::string> problems,
               std::string_view suggestion)
{
    if (problems.empty())
    {
        return;
    }
    std::string text;
    for (const std::string& problem : problems)
    {
        text += text.empty() ? problem : "; " + problem;
    }
    throw PhysicsError({.backend = PhysicsBackendKind::GPU_XPBD, .operation = std::string{operation}, .problem = std::move(text), .suggestion = std::string{suggestion}});
}

/// The cells of the coarsest level along an extent of @p size meters: an even number (a tile's ghost cells beyond the
/// domain's edge mirror two of its own).
[[nodiscard]] auto
coarsest_cells(float size,
               const WaterDescription& description) noexcept -> double
{
    const double cell = static_cast<double>(description.finest_cell_size) * static_cast<double>(1U << description.coarsest_level);
    return 2.0 * std::ceil(static_cast<double>(size) / (2.0 * cell) - 1e-6);
}

/// The tiles of the coarsest level along an extent of @p size meters.
[[nodiscard]] auto
coarsest_tiles(float size,
               const WaterDescription& description) noexcept -> double
{
    return std::ceil(coarsest_cells(size, description) / WATER_TILE_CELLS);
}

/// The domain in cells of level 0.
[[nodiscard]] auto
finest_cells_of(const WaterDescription& description) noexcept -> std::array<std::uint32_t, 2>
{
    return {static_cast<std::uint32_t>(coarsest_cells(description.domain.size_x, description)) << description.coarsest_level,
            static_cast<std::uint32_t>(coarsest_cells(description.domain.size_z, description)) << description.coarsest_level};
}

/// A rectangle of the plane of the water.
struct PlaneBox
{
    WaterPoint minimum{};
    WaterPoint maximum{};
};

/// The part of a segment inside a rectangle, as the shares of its length where it enters and leaves (Liang and Barsky):
/// none when it leaves before it enters.
[[nodiscard]] auto
clipped(WaterPoint first,
        WaterPoint second,
        const PlaneBox& inside) noexcept -> std::array<float, 2>
{
    float enters = 0.0F;
    float leaves = 1.0F;
    for (const auto& [from, to, minimum, maximum] : {std::array{first.x, second.x, inside.minimum.x, inside.maximum.x}, std::array{first.z, second.z, inside.minimum.z, inside.maximum.z}})
    {
        if (to == from)
        {
            leaves = from >= minimum && from <= maximum ? leaves : -1.0F;
            continue;
        }
        const float at_minimum = (minimum - from) / (to - from);
        const float at_maximum = (maximum - from) / (to - from);
        enters = std::max(enters, std::min(at_minimum, at_maximum));
        leaves = std::min(leaves, std::max(at_minimum, at_maximum));
    }
    return {enters, leaves};
}

/// Whether a point is inside a polygon (none: everywhere), as water.glsl decides it.
[[nodiscard]] auto
inside_polygon(std::span<const WaterPoint> corners,
               WaterPoint point) noexcept -> bool
{
    bool inside = corners.empty();
    for (std::size_t index = 0; index < corners.size(); ++index)
    {
        const WaterPoint from = corners[index];
        const WaterPoint to = corners[(index + 1) % corners.size()];
        if ((from.z > point.z) != (to.z > point.z) && point.x < from.x + (point.z - from.z) * (to.x - from.x) / (to.z - from.z))
        {
            inside = !inside;
        }
    }
    return inside;
}

/// How much of a rectangle a polygon covers (none: everything).
[[nodiscard]] auto
covered_by(std::span<const WaterPoint> corners,
           const PlaneBox& area) noexcept -> TileCover
{
    for (std::size_t index = 0; index < corners.size(); ++index)
    {
        const auto [enters, leaves] = clipped(corners[index], corners[(index + 1) % corners.size()], area);
        if (leaves >= enters)
        {
            return TileCover::PARTLY;
        }
    }
    return inside_polygon(corners, {.x = 0.5F * (area.minimum.x + area.maximum.x), .z = 0.5F * (area.minimum.z + area.maximum.z)}) ? TileCover::WHOLE : TileCover::SKIP;
}

/// What is wrong with @p parameters.
[[nodiscard]] auto
parameter_problems(const WaterParameters& parameters,
                   WaterRegionMode mode) -> std::vector<std::string>
{
    std::vector<std::string> problems;
    if (!std::isfinite(parameters.manning_coefficient) || parameters.manning_coefficient < 0.0F)
    {
        problems.push_back(std::format("a Manning coefficient of {}", parameters.manning_coefficient));
    }
    if (!std::isfinite(parameters.wind_stress.x) || !std::isfinite(parameters.wind_stress.z))
    {
        problems.emplace_back("a wind stress that is not finite");
    }
    if (!std::isfinite(parameters.form_drag_coefficient) || parameters.form_drag_coefficient < 0.0F)
    {
        problems.push_back(std::format("a form drag coefficient of {}", parameters.form_drag_coefficient));
    }
    if (!std::isfinite(parameters.ripple_reach) || parameters.ripple_reach < 0.0F)
    {
        problems.push_back(std::format("a ripple reach of {} m", parameters.ripple_reach));
    }
    if (mode == WaterRegionMode::RIVER && (!std::isfinite(parameters.relaxation_time) || parameters.relaxation_time <= 0.0F))
    {
        problems.push_back(std::format("a relaxation time of {} s", parameters.relaxation_time));
    }
    return problems;
}

/// What is wrong with a polygon of @p corners (none: everywhere).
[[nodiscard]] auto
area_problems(std::span<const WaterPoint> corners) -> std::vector<std::string>
{
    std::vector<std::string> problems;
    if (!corners.empty() && corners.size() < 3)
    {
        problems.push_back(std::format("an area of {} corners", corners.size()));
    }
    if (!std::ranges::all_of(corners, [](const WaterPoint& corner) { return std::isfinite(corner.x) && std::isfinite(corner.z); }))
    {
        problems.emplace_back("a corner that is not finite");
    }
    return problems;
}

/// What is wrong with @p coupling.
[[nodiscard]] auto
coupling_problems(const WaterCoupling& coupling) -> std::vector<std::string>
{
    std::vector<std::string> problems;
    if (!std::isfinite(coupling.density) || coupling.density <= 0.0F)
    {
        problems.push_back(std::format("a water of {} kg/m^3", coupling.density));
    }
    if (!std::ranges::all_of(std::array{coupling.buoyancy, coupling.drag, coupling.added_mass, coupling.damping}, [](float scale) { return std::isfinite(scale) && scale >= 0.0F; }))
    {
        problems.push_back(std::format("bodies lifted {} times, dragged {} times, with {} times the added mass, their bobbing damped by {} of the critical", coupling.buoyancy, coupling.drag,
                                       coupling.added_mass, coupling.damping));
    }
    return problems;
}

/// @p description, checked.
[[nodiscard]] auto
checked(const WaterDescription& description) -> const WaterDescription&
{
    std::vector<std::string> problems;
    const auto require = [&problems](bool holds, std::string problem) {
        if (!holds)
        {
            problems.push_back(std::move(problem));
        }
    };
    const WaterDomain& domain = description.domain;
    const bool sized = std::isfinite(domain.minimum_x) && std::isfinite(domain.minimum_z) && std::isfinite(domain.size_x) && std::isfinite(domain.size_z) &&
                       domain.size_x > 0.0F && domain.size_z > 0.0F;
    require(sized, std::format("a domain of {} m x {} m at ({}, {})", domain.size_x, domain.size_z, domain.minimum_x, domain.minimum_z));
    const bool celled = std::isfinite(description.finest_cell_size) && description.finest_cell_size > 0.0F;
    require(celled, std::format("a finest cell of {} m", description.finest_cell_size));
    const bool leveled = description.coarsest_level <= WATER_MAXIMUM_LEVEL;
    require(leveled, std::format("a coarsest level of {} (at most {})", description.coarsest_level, WATER_MAXIMUM_LEVEL));
    require(description.maximum_tiles > 0 && description.maximum_tiles <= WATER_MAXIMUM_TILES,
            std::format("{} tiles (1 to {})", description.maximum_tiles, WATER_MAXIMUM_TILES));
    if (sized && celled && leveled)
    {
        const double tiles = coarsest_tiles(domain.size_x, description) * coarsest_tiles(domain.size_z, description);
        require(tiles <= static_cast<double>(description.maximum_tiles),
                std::format("the domain needs {:.0f} tiles of level {}, the pool holds {}", tiles, description.coarsest_level, description.maximum_tiles));
        const double finest = tiles * static_cast<double>(1U << (2 * description.coarsest_level));
        require(finest <= WATER_MAXIMUM_FINEST_TILES, std::format("a domain of {:.0f} tiles of the finest cells (at most {})", finest, WATER_MAXIMUM_FINEST_TILES));
    }
    require(description.shoreline_level <= description.coarsest_level && description.body_level <= description.coarsest_level,
            std::format("shorelines at level {} and bodies at level {}, the coarsest level being {}", description.shoreline_level, description.body_level,
                        description.coarsest_level));
    require(std::isfinite(description.look_ahead) && description.look_ahead >= 0.0F, std::format("a look-ahead of {} s", description.look_ahead));
    require(std::isfinite(description.coarsen_delay) && description.coarsen_delay >= 0.0F, std::format("a delay of {} s before tiles are joined", description.coarsen_delay));
    require(std::isfinite(description.bed), "a bed that is not a finite height");
    require(std::isfinite(description.dry_depth) && description.dry_depth > 0.0F, std::format("a dry depth of {} m", description.dry_depth));
    require(std::isfinite(description.obstacle_clearance) && description.obstacle_clearance >= 0.0F,
            std::format("a clearance of {} m under obstacles", description.obstacle_clearance));
    require(std::isfinite(description.maximum_speed) && description.maximum_speed > 0.0F, std::format("a maximum speed of {} m/s", description.maximum_speed));
    require(std::isfinite(description.still_speed) && description.still_speed >= 0.0F, std::format("a still speed of {} m/s", description.still_speed));
    problems.append_range(coupling_problems(description.coupling));
    problems.append_range(parameter_problems(description.parameters, WaterRegionMode::LAKE));
    throw_problems(CREATE_WATER, problems, "give a domain and cells of a positive size, a pool that holds the domain's coarsest tiles, and finite values");
    return description;
}

/// @p device, checked for what the water's passes need beyond the world's.
[[nodiscard]] auto
checked(Device& device,
        const GpuXpbdCapabilities& capabilities) -> Device&
{
    const DeviceLimits& limits = device.physical_device().properties().limits;
    const BindlessTableUsage bindless = device.bindless_usage();
    const std::uint32_t capacity = bindless.capacity[static_cast<std::size_t>(std::to_underlying(BindlessResourceKind::STORAGE_BUFFER))];
    const std::uint32_t used = bindless.used_by(BindlessResourceKind::STORAGE_BUFFER);
    const std::uint32_t free = capacity > used ? capacity - used : 0;
    const std::uint32_t invocations = std::min(limits.maximum_compute_workgroup_invocations, limits.maximum_compute_workgroup_size[0]);
    std::vector<MissingCapability> missing;
    if (invocations < WATER_WORKGROUP_SIZE)
    {
        missing.push_back({.name = "compute workgroup invocations (water)", .required = std::to_string(WATER_WORKGROUP_SIZE), .reported = std::to_string(invocations)});
    }
    if (free < WATER_STORAGE_BUFFERS)
    {
        missing.push_back({.name = "free bindless storage buffers (water)", .required = std::to_string(WATER_STORAGE_BUFFERS), .reported = std::to_string(free)});
    }
    if (!missing.empty())
    {
        throw_missing(CREATE_WATER, capabilities.device_name, missing);
    }
    return device;
}

/// @p height rounded to WATER_BED_QUANTUM (as water_tiles.comp rounds beds).
[[nodiscard]] auto
rounded_height(float height) noexcept -> float
{
    return std::floor(height / WATER_BED_QUANTUM + 0.5F) * WATER_BED_QUANTUM;
}

/// Whether @p newer covers @p older whole (each reaches half a spacing beyond its points).
[[nodiscard]] auto
covers(const Bathymetry& newer,
       const Bathymetry& older) noexcept -> bool
{
    const auto within = [&](float older_minimum, std::uint32_t older_count, float newer_minimum, std::uint32_t newer_count) {
        const float older_maximum = older_minimum + older.spacing * static_cast<float>(older_count - 1);
        const float newer_maximum = newer_minimum + newer.spacing * static_cast<float>(newer_count - 1);
        return older_minimum - 0.5F * older.spacing >= newer_minimum - 0.5F * newer.spacing && older_maximum + 0.5F * older.spacing <= newer_maximum + 0.5F * newer.spacing;
    };
    return within(older.minimum_x, older.count_x, newer.minimum_x, newer.count_x) && within(older.minimum_z, older.count_z, newer.minimum_z, newer.count_z);
}

/// @p region, checked.
[[nodiscard]] auto
checked(std::string_view operation,
        const WaterRegionDescription& region) -> const WaterRegionDescription&
{
    std::vector<std::string> problems = area_problems(region.area);
    problems.append_range(parameter_problems(region.parameters, region.mode));
    if (region.level && *region.level > WATER_MAXIMUM_LEVEL)
    {
        problems.push_back(std::format("a level of {} (at most {})", *region.level, WATER_MAXIMUM_LEVEL));
    }
    if (region.flood_level && !std::isfinite(*region.flood_level))
    {
        problems.emplace_back("a flood level that is not finite");
    }
    const WaterFlowMap& map = region.flow_map;
    if (map.count_x > 0 || map.count_z > 0 || !map.velocities.empty())
    {
        if (region.mode != WaterRegionMode::RIVER)
        {
            problems.emplace_back("a flow map in a lake");
        }
        if (map.velocities.empty() || map.velocities.size() != std::size_t{map.count_x} * map.count_z)
        {
            problems.push_back(std::format("{} velocities for a flow map of {} x {}", map.velocities.size(), map.count_x, map.count_z));
        }
        if (!(map.spacing > 0.0F) || !std::isfinite(map.spacing) || !std::isfinite(map.minimum_x) || !std::isfinite(map.minimum_z) ||
            !std::ranges::all_of(map.velocities, [](const WaterPoint& velocity) { return std::isfinite(velocity.x) && std::isfinite(velocity.z); }))
        {
            problems.emplace_back("a flow map whose place, spacing or velocities are not finite");
        }
    }
    throw_problems(operation, problems, "give three corners at least (or none: the whole domain), finite parameters, and a flow map to rivers only");
    return region;
}

/// The regions, or the boundaries, of a water: in the order they were added, each named by a handle.
template<class Description, class Tag>
class Described : private HandleIssuer
{
public:
    /// Adds @p description, last.
    auto add(const Description& description) -> Handle<Tag>
    {
        std::uint32_t slot = 0;
        if (m_free.empty())
        {
            slot = static_cast<std::uint32_t>(m_generations.size());
            m_generations.push_back(1);
        }
        else
        {
            slot = m_free.front();
            m_free.pop_front();
        }
        const auto handle = Handle<Tag>::create(handle_key(), slot, m_generations[slot]);
        m_entries.push_back({.handle = handle, .description = description});
        return handle;
    }

    /// The description @p handle names, or null.
    [[nodiscard]] auto find(Handle<Tag> handle) noexcept -> Description*
    {
        const auto found = std::ranges::find(m_entries, handle, &Entry::handle);
        return found != m_entries.end() ? &found->description : nullptr;
    }

    /// Removes what @p handle names (it names nothing afterwards).
    void remove(Handle<Tag> handle)
    {
        const std::uint32_t slot = handle.index(handle_key());
        std::erase_if(m_entries, [handle](const Entry& entry) { return entry.handle == handle; });
        m_generations[slot] = m_generations[slot] % MAXIMUM_HANDLE_GENERATION + 1;
        m_free.push_back(slot);
    }

    [[nodiscard]] auto count() const noexcept -> std::size_t
    {
        return m_entries.size();
    }

    /// The descriptions, in order.
    [[nodiscard]] auto descriptions() const -> std::vector<Description>
    {
        return m_entries | std::views::transform(&Entry::description) | std::ranges::to<std::vector>();
    }

private:
    struct Entry
    {
        Handle<Tag> handle{};
        Description description{};
    };
    std::vector<Entry> m_entries{};
    std::vector<std::uint32_t> m_generations{}; ///< By slot.
    std::deque<std::uint32_t> m_free{};         ///< Slots to reuse, the one freed longest ago first.
};

} // namespace

// ===================================================================================================== GpuWater::State

struct GpuWater::State
{
    using Edit = std::variant<Bathymetry, WaterFillDescription>;

    State(Device& target_device,
          const GpuXpbdCapabilities& capabilities,
          const WaterDescription& described,
          BetweenSteps run)
        : description{checked(described)}
        , device{&checked(target_device, capabilities)}
        , between_steps{std::move(run)}
        , tiles_pass{make_pipeline(target_device, shaders::water_tiles_comp, modules)}
        , marks_pass{make_pipeline(target_device, shaders::water_marks_comp, modules)}
        , obstacles_pass{make_pipeline(target_device, shaders::water_obstacles_comp, modules)}
        , ghosts_pass{make_pipeline(target_device, shaders::water_ghosts_comp, modules)}
        , seams_pass{make_pipeline(target_device, shaders::water_seams_comp, modules)}
        , update_pass{make_pipeline(target_device, shaders::water_update_comp, modules)}
        , summaries_pass{make_pipeline(target_device, shaders::water_summaries_comp, modules)}
        , couple_pass{make_pipeline(target_device, shaders::water_couple_comp, modules)}
        , body_cells_pass{make_pipeline(target_device, shaders::water_body_cells_comp, modules)}
        , bodies_pass{make_pipeline(target_device, shaders::water_bodies_comp, modules)}
        , pressure_pass{make_pipeline(target_device, shaders::water_pressure_comp, modules)}
        , views{target_device, description}
    {
    }

    // ------------------------------------------------------------------------------------------------ the application's side
    const WaterDescription description;
    mutable std::mutex mutex{};         ///< Protects the edits, the published figures and `gone`.
    std::vector<Edit> edits{};          ///< In the order they were made.
    Described<WaterRegionDescription, WaterRegionTag> regions{};
    Described<WaterBoundaryDescription, WaterBoundaryTag> boundaries{};
    WaterCoupling asked_coupling = description.coupling; ///< For the next step.
    std::vector<WaterViewer> asked_viewers{};            ///< The same.
    bool layout_edited = true;          ///< Regions or boundaries changed since the last step began.
    WaterStatistics published{};        ///< Of the last completed step,
    std::vector<WaterBodyState> published_bodies{}; ///< and the bodies in it.
    bool gone = false;                  ///< The world was destroyed.
    std::atomic<bool> released{false};  ///< The application's object was destroyed.

    // ------------------------------------------------------------------------------------------------ the GPU objects
    Device* device;
    BetweenSteps between_steps;
    std::vector<std::unique_ptr<ShaderModule>> modules{};
    std::shared_ptr<ComputePipeline> tiles_pass{};
    std::shared_ptr<ComputePipeline> marks_pass{};
    std::shared_ptr<ComputePipeline> obstacles_pass{};
    std::shared_ptr<ComputePipeline> ghosts_pass{};
    std::shared_ptr<ComputePipeline> seams_pass{};
    std::shared_ptr<ComputePipeline> update_pass{};
    std::shared_ptr<ComputePipeline> summaries_pass{};
    std::shared_ptr<ComputePipeline> couple_pass{};
    std::shared_ptr<ComputePipeline> body_cells_pass{};
    std::shared_ptr<ComputePipeline> bodies_pass{};
    std::shared_ptr<ComputePipeline> pressure_pass{};
    std::array<std::unique_ptr<Buffer>, 3> states{}; ///< The water: one is the step's start, the updates alternate on the others.
    std::unique_ptr<Buffer> fields{};
    std::unique_ptr<Buffer> marks{};
    std::unique_ptr<Buffer> tile_headers{};
    std::unique_ptr<Buffer> tile_lists{};            ///< The active slots, then the started ones, then the seams (slot * 4 + side);
                                                     ///< from moving_after() on, the slots that are not still.
    std::unique_ptr<Buffer> commands{};              ///< Of the split tiles, then of the joined ones.
    std::unique_ptr<Buffer> seams{};                 ///< The fluxes through them.
    std::unique_ptr<Buffer> summaries{};
    std::unique_ptr<Buffer> pushes{};                ///< What the bodies give the cells' water.
    GpuArray bathymetries{"GPU physics: water bathymetries", sizeof(GpuBathymetry)};
    GpuArray heights{"GPU physics: water bathymetry heights", sizeof(float)};
    GpuArray region_records{"GPU physics: water regions", sizeof(GpuWaterRegion)};
    GpuArray region_points{"GPU physics: water region corners and flows", sizeof(WaterPoint)};
    GpuArray boundary_records{"GPU physics: water boundaries", sizeof(GpuWaterBoundary)};
    HostBuffer parameters{"GPU physics: water parameters", MemoryLocation::HOST_UPLOAD, BufferUsage::STORAGE};
    HostBuffer corners{"GPU physics: water fill corners", MemoryLocation::HOST_UPLOAD, BufferUsage::STORAGE};
    HostBuffer obstacle_records{"GPU physics: water obstacles", MemoryLocation::HOST_UPLOAD, BufferUsage::STORAGE};
    HostBuffer obstacle_lists{"GPU physics: water obstacles of the tiles", MemoryLocation::HOST_UPLOAD, BufferUsage::STORAGE}; ///< Commands, then places in the records.
    GpuArray piece_states{"GPU physics: water pieces in a substep", PIECE_STATE_BYTES};
    GpuArray body_results{"GPU physics: water body results", sizeof(GpuWaterBodyResult)};
    GpuArray body_cells{"GPU physics: water pieces' shares of the cells", 4 * sizeof(float)};
    HostBuffer body_records{"GPU physics: water bodies", MemoryLocation::HOST_UPLOAD, BufferUsage::STORAGE};
    HostBuffer piece_records{"GPU physics: water pieces", MemoryLocation::HOST_UPLOAD, BufferUsage::STORAGE};
    HostBuffer body_lists{"GPU physics: water pieces of the tiles", MemoryLocation::HOST_UPLOAD, BufferUsage::STORAGE}; ///< How many over each slot, the commands, then places in the records.
    HostBuffer tile_map{"GPU physics: water tiles by place", MemoryLocation::HOST_UPLOAD, BufferUsage::STORAGE};
    HostBuffer body_readback{"GPU physics: water bodies readback", MemoryLocation::HOST_READBACK, BufferUsage::TRANSFER_DESTINATION};
    HostBuffer upload{"GPU physics: water upload", MemoryLocation::HOST_UPLOAD, BufferUsage::TRANSFER_SOURCE};
    HostBuffer readback{"GPU physics: water summaries readback", MemoryLocation::HOST_READBACK, BufferUsage::TRANSFER_DESTINATION};
    PassTimer passes{};
    WaterViews views;                                ///< What it shows.

    // ------------------------------------------------------------------------------------------------ the step's side
    std::array<std::uint32_t, 2> finest_cells{finest_cells_of(description)}; ///< The domain in cells of level 0.
    WaterQuadtree tree{finest_cells, description.coarsest_level, description.maximum_tiles}; ///< The tiles.
    std::vector<std::uint32_t> started{};        ///< The slots this step's passes start,
    std::vector<GpuWaterCommand> splits{};       ///< those of split tiles,
    std::vector<GpuWaterCommand> joins{};        ///< of joined ones.
    std::vector<std::uint32_t> seam_edges{};     ///< The edges of tiles beside coarser ones (slot * 4 + side).
    bool tiles_changed = false;                  ///< The headers and the lists must be uploaded.
    std::vector<std::uint8_t> disturbed{};       ///< By slot: something other than its water changed in the tile this step.
    std::vector<std::uint64_t> stood{};          ///< By slot: the hash of the obstacles over the tile in the last step.
    std::vector<std::uint32_t> moving{};         ///< The active slots that are not still.
    std::vector<std::uint32_t> stilled{};        ///< Those that became still this step.
    bool stillness_changed = false;              ///< The headers and the list of `moving` must be uploaded.
    float last_gravity = -1.0F;                  ///< The last step's.
    std::uint32_t uploaded_active = 0;           ///< The active tiles the lists on the GPU hold,
    std::uint32_t seams_after = 0;               ///< and the started ones before their seams.
    double dropped_volume = 0.0;                 ///< The film left on the tiles this step dropped.
    std::vector<Bathymetry> laid{};              ///< The bathymetries, oldest first.
    std::vector<std::uint32_t> first_heights{};  ///< Where each one's heights begin.
    std::uint32_t uploaded_bathymetries = 0;     ///< Of `laid`, on the GPU,
    std::uint32_t uploaded_heights = 0;          ///< and their heights.
    bool marks_changed = true;                   ///< The regions and boundaries must be uploaded, the marks made again.
    std::vector<GpuWaterRegion> region_data{};   ///< This step's regions (the first: the description's parameters),
    std::vector<WaterPoint> point_data{};        ///< their corners and flow velocities,
    std::vector<GpuWaterBoundary> boundary_data{}; ///< and boundaries.
    std::vector<std::uint32_t> region_levels{};  ///< The level each region asks for (none: WATER_MAXIMUM_LEVEL),
    std::vector<float> region_floods{};          ///< and the height water may rise to in it (none: -infinity).
    std::vector<GpuWaterObstacle> obstacles{};   ///< This step's, of its layers,
    std::vector<std::uint32_t> obstacle_levels{}; ///< and the coarsest tiles each may stand in, in the water.
    std::uint32_t shape_tables = 0;              ///< Where their shapes are.
    std::vector<std::uint8_t> reaching{};                 ///< By obstacle: whether it reaches into the water or stands on the bed of a
                                                          ///< tile it is over.
    std::vector<std::vector<std::uint32_t>> over{};       ///< By slot: the obstacles over the tile, in their order.
    std::vector<std::uint64_t> raised_by{};               ///< By slot: the hash of what raised its bed (0: nothing).
    std::vector<std::uint8_t> narrowed{};                 ///< By slot: whether its cells may not all be open.
    std::vector<std::uint32_t> obstacle_entries{};        ///< The lists of the tiles with commands.
    std::vector<GpuTileCommand> raises{};             ///< The tiles whose beds to raise again,
    std::vector<GpuTileCommand> raises_after_beds{};  ///< those to raise when their beds were sampled again,
    std::vector<GpuTileCommand> openings{};           ///< and those whose open shares to find.
    std::uint32_t obstacles_met = 0;                      ///< Obstacles over a tile,
    std::uint32_t obstacle_tiles = 0;                     ///< tiles under one.
    std::vector<GpuWaterBody> body_data{};                ///< The bodies this step may have in the water,
    std::vector<GpuWaterPiece> piece_data{};              ///< their pieces,
    std::vector<RigidBodyHandle> body_handles{};          ///< and their handles.
    std::vector<std::vector<std::uint32_t>> pieces_over{}; ///< By slot: the pieces over the tile.
    std::vector<std::uint8_t> held{};                     ///< By slot: whether the bodies may have left something in its cells.
    std::vector<GpuTileCommand> body_commands{};          ///< The tiles with pieces over them, then those to clear.
    std::vector<std::uint32_t> body_entries{};            ///< The lists of the first,
    std::vector<GpuBodyEntry> body_entry_records{};       ///< and as the GPU reads them.
    std::uint32_t body_shares = 0;                        ///< Their values, all together.
    std::uint32_t body_tiles = 0;                         ///< How many have pieces over them.
    std::uint32_t step_parameters = INVALID_BINDLESS_INDEX;
    bool several_waters = false;                          ///< Their forces are added to those of other waters.
    bool tile_map_current = false;                        ///< The tile map holds the tiles:
    std::vector<std::array<std::uint32_t, 4>> tile_map_data{}; ///< its entries {x, z, level, slot + 1 or 0}.
    std::vector<GpuWaterBodyResult> body_read{};          ///< This step's, by record.
    std::vector<BodyLoad> loads{};                        ///< The last completed step's, in slot order,
    std::unordered_map<std::uint32_t, BodyLoad> resting{}; ///< and those the sleeping bodies fell asleep with, by slot.
    std::vector<std::uint32_t> wakes{};                   ///< The sleeping bodies whose water changed.
    bool sources_refused = false;                ///< The pool lacked room for ground the boundaries give water to.
    std::vector<Edit> step_edits{};              ///< This step's.
    WaterCoupling coupling = description.coupling; ///< This step's.
    std::vector<WaterViewer> viewers{};            ///< The same.
    std::uint32_t start = 0;                     ///< The state the step starts from,
    std::uint32_t source = 0;                    ///< the one the next update reads,
    std::uint32_t target = 0;                    ///< and the one it writes.
    std::uint32_t recorded_updates = 0;          ///< Of this attempt.
    std::uint32_t updates = 1;                   ///< Per substep of the world.
    float last_step_seconds = 0.0F;
    float substep_seconds = 0.0F;
    float gravity = 0.0F;
    float rate = 0.0F;                           ///< The largest of the last step: cells crossed per second.
    std::uint32_t replays = 0;                   ///< Of this step.
    std::vector<GpuWaterSummary> read{};         ///< By slot (scratch).
    WaterStatistics statistics{};                ///< The accepted attempt's, published when the step completes.
    double volume = 0.0;                         ///< After the last step.
    std::uint64_t steps = 0;                     ///< Completed (0: the GPU holds no state yet).

    /// The slots in use are below this one.
    [[nodiscard]] auto slot_count() const noexcept -> std::uint32_t
    {
        return tree.active().empty() ? 0 : tree.active().back() + 1;
    }

    [[nodiscard]] auto active_count() const noexcept -> std::uint32_t
    {
        return static_cast<std::uint32_t>(tree.active().size());
    }

    /// Where the slots that are not still begin in `tile_lists`.
    [[nodiscard]] auto moving_after() const noexcept -> std::uint32_t
    {
        return 6 * description.maximum_tiles;
    }

    /// Whether a boundary, or its sponge, may reach a tile.
    [[nodiscard]] auto reached_by_boundary(const TilePlace& place) const noexcept -> bool;

    /// The area of a tile's cells inside the domain.
    [[nodiscard]] auto area(const TilePlace& place) const noexcept -> PlaneBox
    {
        const float cell = cell_size(place.level);
        const std::array<std::uint32_t, 2> cells = tree.cells(place);
        const WaterPoint minimum{.x = description.domain.minimum_x + static_cast<float>(place.x * WATER_TILE_CELLS) * cell,
                                 .z = description.domain.minimum_z + static_cast<float>(place.z * WATER_TILE_CELLS) * cell};
        return {.minimum = minimum, .maximum = {.x = minimum.x + static_cast<float>(cells[0]) * cell, .z = minimum.z + static_cast<float>(cells[1]) * cell}};
    }

    /// The box of the centers of a tile's finest cells: what a polygon covers of it, it does through them.
    [[nodiscard]] auto centers(const TilePlace& place) const noexcept -> PlaneBox
    {
        const float inset = 0.5F * description.finest_cell_size;
        PlaneBox inner = area(place);
        inner.minimum = {.x = inner.minimum.x + inset, .z = inner.minimum.z + inset};
        inner.maximum = {.x = inner.maximum.x - inset, .z = inner.maximum.z - inset};
        return inner;
    }

    /// Bounds of the bed over a tile (its lowest and its highest).
    [[nodiscard]] auto bed_bounds(const TilePlace& place) const noexcept -> std::array<float, 2>;

    /// Whether a boundary's segment runs through a tile (or along its edge of the domain).
    [[nodiscard]] auto runs_through(const GpuWaterBoundary& boundary,
                                    const TilePlace& place) const noexcept -> bool;

    /// Whether a boundary may give water to a tile whose lowest bed is @p lowest_bed.
    [[nodiscard]] auto gives_water(const GpuWaterBoundary& boundary,
                                   const TilePlace& place,
                                   float lowest_bed) const noexcept -> bool;

    /// What regions and boundaries want of a tile.
    void describe_tile(PooledTile& tile) const;

    /// Calls @p visitor with the active tiles a rectangle of the world meets.
    template<class Visitor>
    void visit_tiles(WaterPoint minimum,
                     WaterPoint maximum,
                     Visitor&& visitor) const;

    /// This step's obstacles: those of its layers that may meet its domain, the kinematic ones' ceilings, the finer tiles those
    /// that pierce the surface need (before the tiles change).
    void take_obstacles(std::span<const WaterObstacle> given);

    /// The coarsest levels a place may have by its distance to the viewers (WaterViewer; no viewers: by the description).
    struct PlaceLevels
    {
        std::uint32_t water = WATER_MAXIMUM_LEVEL; ///< Water where nothing else asks for a level,
        std::uint32_t shoreline = 0;               ///< shorelines, obstacles above the surface, boundaries,
        std::uint32_t bodies = 0;                  ///< and what is around the bodies.
    };
    [[nodiscard]] auto levels_at(const TilePlace& place) const noexcept -> PlaceLevels;

    /// Whether an obstacle in water up to @p level asks for finer cells than @p place has.
    [[nodiscard]] auto is_obstructed(const TilePlace& place,
                                     float level) const noexcept -> bool;

    /// What this step's obstacles do to its tiles (once they are decided).
    void plan_obstacles();

    /// Which of the world's bodies may be in the water this step, over which tiles (once these are decided); which sleeping
    /// ones wake.
    void plan_bodies(const WaterSurroundings& around,
                     float step_seconds);

    /// Which tiles are still this step (once everything else is planned).
    void plan_stillness(float step_seconds);

    /// Finds the sleeping bodies whose water changed since they fell asleep (@p known: those it may have had in it).
    void find_wakes(std::span<const WaterBody> bodies);

    /// This step's tiles: see begin_step().
    void plan_tiles(std::span<const WaterTrigger> triggers,
                    std::span<const WaterObstacle> given,
                    float step_seconds);

    [[nodiscard]] auto coarsest_active_level() const noexcept -> std::uint32_t
    {
        std::uint32_t coarsest = 0;
        for (const std::uint32_t slot : tree.active())
        {
            coarsest = std::max(coarsest, tree.tile(slot).place.level);
        }
        return coarsest;
    }
    [[nodiscard]] auto values_under(const TilePlace& place,
                                    const GpuWaterPiece& piece) const noexcept -> std::array<std::uint32_t, 4>;
    [[nodiscard]] auto cell_size(std::uint32_t level) const noexcept -> float
    {
        return description.finest_cell_size * static_cast<float>(1U << level);
    }

    [[nodiscard]] auto update_seconds() const noexcept -> float
    {
        return substep_seconds / static_cast<float>(updates);
    }

    /// Throws when the world is gone. `mutex` is held.
    void require_world(std::string_view operation) const
    {
        if (gone)
        {
            throw PhysicsError({.backend = PhysicsBackendKind::GPU_XPBD,
                                .operation = std::string{operation},
                                .problem = std::format("the world of the water '{}' was destroyed", description.debug_name),
                                .suggestion = "destroy waters before their world"});
        }
    }

    /// Every push of a pass names the parameters and the state it reads and writes.
    [[nodiscard]] auto push(std::uint32_t mode) -> WaterPush
    {
        return {.parameters = parameters.index(),
                .source = states[source]->bindless_index().value(),
                .target = states[target]->bindless_index().value(),
                .mode = mode};
    }

    /// The updates a substep needs for the water to cross WATER_PLANNED_CFL of a cell in each at most, when it gets
    /// WATER_CFL_GROWTH times faster than @p fastest_rate.
    [[nodiscard]] auto planned_updates(float fastest_rate) const noexcept -> std::uint32_t
    {
        const float needed = std::ceil(fastest_rate * WATER_CFL_GROWTH * substep_seconds / WATER_PLANNED_CFL);
        return static_cast<std::uint32_t>(std::clamp(needed, 1.0F, static_cast<float>(WATER_MAXIMUM_UPDATES)));
    }

    /// The rectangle the water covers.
    [[nodiscard]] auto domain() const noexcept -> WaterDomain
    {
        return {.minimum_x = description.domain.minimum_x,
                .minimum_z = description.domain.minimum_z,
                .size_x = static_cast<float>(finest_cells[0]) * description.finest_cell_size,
                .size_z = static_cast<float>(finest_cells[1]) * description.finest_cell_size};
    }

    /// The record of @p boundary: its segment clipped to the domain, the edge it lies on.
    /// @throws PhysicsError of @p operation when it cannot be.
    [[nodiscard]] auto boundary_record(std::string_view operation,
                                       const WaterBoundaryDescription& boundary) const -> GpuWaterBoundary;

    /// Takes the regions and boundaries of the application (`mutex` held).
    void take_layout();

    /// Makes the pool: allocated whole, once.
    void make_pool();

    /// The headers of the active tiles, by slot: their places and neighbors.
    void write_headers(std::span<GpuWaterTile> headers) const;

    void write_parameters();

    /// This step's bathymetries join the others (those a new one covers are dropped).
    void lay_bathymetries();

    /// The headers, lists, bathymetries and corners that changed.
    void record_uploads(ComputeRecorder& recorder,
                        std::vector<std::unique_ptr<Buffer>>& retired);

    /// This step's bodies, pieces and lists, where the passes read them.
    void write_bodies(std::vector<std::unique_ptr<Buffer>>& retired);

    /// The tiles by their level and place, where the passes that look one up read them.
    void write_tile_map();

    /// What the views show around the water: the obstacles and the bodies near it.
    void show_surroundings(const WaterSurroundings& around);

    /// The tiles as the views show them, in the order of the active slots.
    [[nodiscard]] auto view_tiles() const -> std::vector<WaterViewTile>;

    /// The state the last update read (the step's start when it was the only one).
    [[nodiscard]] auto last_read() const noexcept -> std::uint32_t
    {
        return recorded_updates <= 1 ? start : 3 - start - source;
    }

    /// The passes starting this step's new tiles, the beds obstacles raise, then the edits, in the order they were made.
    void record_edits(ComputeRecorder& recorder);

    /// A pass of a workgroup per body.
    void record_body_cells(ComputeRecorder& recorder);
    void record_tile_sums(ComputeRecorder& recorder,
                          WaterPush displace,
                          std::uint32_t tiles) const;
    void record_per_body(ComputeRecorder& recorder,
                         const ComputePipeline& pass,
                         WaterPush push) const;

    /// What the water and the bodies do to each other at a substep's start (the step's @p first also clears what bodies
    /// left).
    void record_bodies(ComputeRecorder& recorder,
                       bool first);

    /// The cells obstacles narrow (once the edits are done).
    void record_openings(ComputeRecorder& recorder);

    /// A pass of the obstacles: the commands after the first @p first.
    void record_obstacles(ComputeRecorder& recorder,
                          ObstaclePass mode,
                          std::size_t first,
                          std::size_t count,
                          std::uint32_t bathymetry_count = 0);
};

void
GpuWater::State::make_pool()
{
    const auto buffer = [this](std::string_view what, std::uint64_t size) {
        return device->create_buffer({.size = size,
                                      .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE | BufferUsage::TRANSFER_DESTINATION,
                                      .debug_name = std::format("GPU physics: water '{}' {}", description.debug_name, what)});
    };
    const std::uint64_t pool = description.maximum_tiles;
    for (std::unique_ptr<Buffer>& state : states)
    {
        state = buffer("state", pool * STATE_TILE_BYTES);
    }
    fields = buffer("fields", pool * FIELD_TILE_BYTES);
    marks = buffer("marks", pool * MARK_TILE_BYTES);
    tile_headers = buffer("tiles", pool * sizeof(GpuWaterTile));
    tile_lists = buffer("tile lists", std::max<std::uint64_t>(7 * pool * sizeof(std::uint32_t), 64));
    commands = buffer("split and joined tiles", pool * sizeof(GpuWaterCommand));
    seams = buffer("seams", pool * SEAM_TILE_BYTES);
    summaries = buffer("summaries", pool * sizeof(GpuWaterSummary));
    pushes = buffer("pushes of the bodies", pool * PUSH_TILE_BYTES);
    std::vector<std::unique_ptr<Buffer>> none;
    parameters.reserve(*device, sizeof(GpuWaterParameters), none);
    corners.reserve(*device, 256, none);
    obstacle_records.reserve(*device, sizeof(GpuWaterObstacle), none);
    obstacle_lists.reserve(*device, 256, none);
    body_records.reserve(*device, 256, none);
    piece_records.reserve(*device, 256, none);
    body_lists.reserve(*device, pool * sizeof(std::uint32_t) + 256, none);
    tile_map.reserve(*device, std::bit_ceil(2 * pool) * 4 * sizeof(std::uint32_t), none);
    body_readback.reserve(*device, 256, none);
    pieces_over.resize(pool);
    held.resize(pool);
    over.resize(pool);
    raised_by.resize(pool);
    narrowed.resize(pool);
    disturbed.resize(pool);
    stood.resize(pool);
    readback.reserve(*device, pool * sizeof(GpuWaterSummary), none);
}

void
GpuWater::State::write_headers(std::span<GpuWaterTile> headers) const
{
    for (const std::uint32_t slot : tree.active())
    {
        const TilePlace& place = tree.tile(slot).place;
        const std::array<std::uint32_t, 2> cells = tree.cells(place);
        GpuWaterTile header{.x = place.x, .z = place.z, .level = place.level, .cells_x = cells[0], .cells_z = cells[1]};
        for (std::uint32_t side = 0; side < 4; ++side)
        {
            const WaterQuadtree::Neighbors beyond = tree.neighbors(slot, static_cast<TileSide>(side));
            for (std::uint32_t half = 0; half < 2; ++half)
            {
                header.sides |= std::to_underlying(beyond.kinds[half]) << (8 * side + 4 * half);
                header.neighbors[2 * side + half] = beyond.slots[half];
                const bool apart = beyond.slots[half] != NO_WATER_TILE && tree.tile(beyond.slots[half]).still != tree.tile(slot).still;
                header.still_beyond |= apart ? 1U << (2 * side + half) : 0U;
            }
        }
        header.flags = (reached_by_boundary(place) ? TILE_HAS_BOUNDARY : 0U) | (tree.tile(slot).still ? TILE_STILL : 0U);
        headers[slot] = header;
    }
}

void
GpuWater::State::write_parameters()
{
    const GpuWaterParameters values{
        .minimum_x = description.domain.minimum_x,
        .minimum_z = description.domain.minimum_z,
        .finest_cell_size = description.finest_cell_size,
        .gravity = gravity,
        .update_seconds = update_seconds(),
        .dry_depth = description.dry_depth,
        .maximum_speed = description.maximum_speed,
        .default_bed = description.bed,
        .flux = std::to_underlying(description.flux),
        .finest_cells_x = finest_cells[0],
        .finest_cells_z = finest_cells[1],
        .active_count = active_count(),
        .region_count = static_cast<std::uint32_t>(region_data.size()),
        .boundary_count = static_cast<std::uint32_t>(boundary_data.size()),
        .tiles = tile_headers->bindless_index().value(),
        .active_tiles = tile_lists->bindless_index().value(),
        .fields = fields->bindless_index().value(),
        .marks = marks->bindless_index().value(),
        .summaries = summaries->bindless_index().value(),
        .bathymetries = bathymetries.index(),
        .heights = heights.index(),
        .regions = region_records.index(),
        .points = region_points.index(),
        .boundaries = boundary_records.index(),
        .seams = seams->bindless_index().value(),
        .obstacles = obstacle_records.index(),
        .obstacle_lists = obstacle_lists.index(),
        .shape_tables = shape_tables,
        .obstacle_clearance = description.obstacle_clearance,
        .minimum_open_share = WATER_MINIMUM_OPEN_SHARE,
        .coarsest_level = description.coarsest_level,
        .step_parameters = step_parameters,
        .pushes = pushes->bindless_index().value(),
        .bodies = body_records.index(),
        .pieces = piece_records.index(),
        .piece_states = piece_states.index(),
        .body_results = body_results.index(),
        .body_lists = body_lists.index(),
        .tile_map = tile_map.index(),
        .tile_map_mask = std::bit_ceil(2 * description.maximum_tiles) - 1,
        .density = coupling.density,
        .buoyancy = coupling.buoyancy,
        .slow_drag_speed = WATER_SLOW_DRAG_SPEED,
        .bob_damping = coupling.damping,
        .body_cells = body_cells.index(),
        .body_entries = static_cast<std::uint32_t>(description.maximum_tiles + body_commands.size() * sizeof(GpuTileCommand) / sizeof(std::uint32_t)),
    };
    std::memcpy(parameters.bytes().data(), &values, sizeof(values));
    parameters.buffer().flush_mapped_range();
}

auto
GpuWater::State::boundary_record(std::string_view operation,
                                 const WaterBoundaryDescription& boundary) const -> GpuWaterBoundary
{
    // Its figures.
    std::vector<std::string> problems;
    const auto require = [&problems](bool holds, std::string problem) {
        if (!holds)
        {
            problems.push_back(std::move(problem));
        }
    };
    const bool leveled = boundary.kind != WaterBoundaryKind::INFLOW_DISCHARGE && boundary.kind != WaterBoundaryKind::OUTFLOW_FREE;
    const bool sponged = boundary.kind == WaterBoundaryKind::INFLOW_LEVEL || boundary.kind == WaterBoundaryKind::OUTFLOW_LEVEL;
    const bool placed = std::isfinite(boundary.first.x) && std::isfinite(boundary.first.z) && std::isfinite(boundary.second.x) && std::isfinite(boundary.second.z);
    require(placed, "a segment whose ends are not finite");
    require(boundary.kind != WaterBoundaryKind::INFLOW_DISCHARGE || (std::isfinite(boundary.discharge) && boundary.discharge >= 0.0F),
            std::format("a discharge of {} m³/s", boundary.discharge));
    require(!leveled || std::isfinite(boundary.level), "a level that is not finite");
    require(std::isfinite(boundary.sponge_width) && boundary.sponge_width >= 0.0F && (sponged || boundary.sponge_width == 0.0F),
            std::format("a sponge of {} m on a boundary {}", boundary.sponge_width, sponged ? "with a level" : "without a level outside"));
    require(boundary.kind != WaterBoundaryKind::WEIR || (std::isfinite(boundary.weir_coefficient) && boundary.weir_coefficient > 0.0F),
            std::format("a weir coefficient of {}", boundary.weir_coefficient));
    require(!boundary.velocity || (std::isfinite(boundary.velocity->x) && std::isfinite(boundary.velocity->z)), "a velocity that is not finite");
    constexpr std::string_view SUGGESTION = "give a segment in the domain or on its edge, and finite figures of its kind";
    throw_problems(operation, problems, SUGGESTION);

    // The edge it lies on: both ends within a finest cell of it (of the one described, or of the one the domain is grown to),
    // moved onto it.
    const WaterDomain whole = domain();
    const float cell = description.finest_cell_size;
    const float maximum_x = whole.minimum_x + whole.size_x;
    const float maximum_z = whole.minimum_z + whole.size_z;
    const std::array nearest{whole.minimum_x - cell, whole.minimum_x + description.domain.size_x - cell, whole.minimum_z - cell,
                             whole.minimum_z + description.domain.size_z - cell};
    const std::array farthest{whole.minimum_x + cell, maximum_x + cell, whole.minimum_z + cell, maximum_z + cell};
    GpuWaterBoundary record{.kind = std::to_underlying(boundary.kind),
                            .first = boundary.first,
                            .second = boundary.second,
                            .level = rounded_height(boundary.level),
                            .discharge = boundary.discharge,
                            .velocity = boundary.velocity.value_or(WaterPoint{}),
                            .velocity_given = boundary.velocity ? 1U : 0U,
                            .sponge_width = boundary.sponge_width};
    const bool opens = boundary.kind != WaterBoundaryKind::WEIR && !(boundary.first == boundary.second);
    const float inside = 0.25F * cell; // an inflow's cells are those its segment crosses: just inside the edge
    const std::array edges{whole.minimum_x + inside, maximum_x - inside, whole.minimum_z + inside, maximum_z - inside};
    constexpr std::array<WaterPoint, 4> INTO{{{.x = 1.0F}, {.x = -1.0F}, {.z = 1.0F}, {.z = -1.0F}}};
    for (std::uint32_t side = 0; side < edges.size() && opens && record.edge == 0; ++side)
    {
        const bool across_x = side < 2;
        const float from = across_x ? boundary.first.x : boundary.first.z;
        const float to = across_x ? boundary.second.x : boundary.second.z;
        if (std::min(from, to) >= nearest[side] && std::max(from, to) <= farthest[side])
        {
            record.edge = side + 1;
            (across_x ? record.first.x : record.first.z) = edges[side];
            (across_x ? record.second.x : record.second.z) = edges[side];
            record.velocity = boundary.velocity.value_or(INTO[side]);
        }
    }

    // Its part in the domain (whose maximum is the next ground's).
    const WaterPoint along{.x = record.second.x - record.first.x, .z = record.second.z - record.first.z};
    const auto [enters, leaves] = clipped(record.first, record.second,
                                          {.minimum = {.x = whole.minimum_x, .z = whole.minimum_z},
                                           .maximum = {.x = std::nextafter(maximum_x, whole.minimum_x), .z = std::nextafter(maximum_z, whole.minimum_z)}});
    const bool point = along == WaterPoint{};
    require(leaves > enters || (point && leaves >= enters),
            std::format("a segment from ({}, {}) to ({}, {}) outside the domain", boundary.first.x, boundary.first.z, boundary.second.x, boundary.second.z));
    require(boundary.kind != WaterBoundaryKind::WEIR || !point, "a weir of no length");
    require(record.edge == 0 || !point, "a segment across the domain's edge, within a cell of it");
    throw_problems(operation, problems, SUGGESTION);
    const WaterPoint from = record.first;
    record.first = {.x = from.x + enters * along.x, .z = from.z + enters * along.z};
    record.second = leaves >= 1.0F ? record.second : WaterPoint{.x = from.x + leaves * along.x, .z = from.z + leaves * along.z};
    const float length_x = std::abs(record.second.x - record.first.x);
    const float length_z = std::abs(record.second.z - record.first.z);
    const float length = std::hypot(length_x, length_z);
    record.inverse_length = length > 0.0F ? 1.0F / length : 0.0F;
    record.unit_discharge = length > 0.0F ? boundary.discharge / length : 0.0F;
    if (boundary.kind == WaterBoundaryKind::WEIR)
    {
        // The faces it crosses go around it in steps: longer than it by (|dx| + |dz|) / length.
        record.discharge = boundary.weir_coefficient * length / (length_x + length_z);
    }
    return record;
}

void
GpuWater::State::take_layout()
{
    // The description's parameters first: they hold where no region is.
    region_data.clear();
    point_data.clear();
    region_levels.clear();
    region_floods.clear();
    constexpr float RIPPLE_CELLS = static_cast<float>(WATER_RIPPLE_CELLS);
    constexpr float RIPPLE_SHARE = RIPPLE_CELLS * RIPPLE_CELLS / (2.0F * std::numbers::pi_v<float> * std::numbers::pi_v<float>);
    const auto add = [this](const WaterRegionDescription& region) {
        const WaterParameters& flow = region.parameters;
        GpuWaterRegion record{.mode = std::to_underlying(region.mode),
                              .manning = flow.manning_coefficient,
                              .wind_x = flow.wind_stress.x / WATER_DENSITY,
                              .wind_z = flow.wind_stress.z / WATER_DENSITY,
                              .form_drag = flow.form_drag_coefficient,
                              .relaxation_rate = region.mode == WaterRegionMode::RIVER ? 1.0F / flow.relaxation_time : 0.0F,
                              .first_corner = static_cast<std::uint32_t>(point_data.size()),
                              .corner_count = static_cast<std::uint32_t>(region.area.size()),
                              .flow_minimum_x = region.flow_map.minimum_x,
                              .flow_minimum_z = region.flow_map.minimum_z,
                              .flow_spacing = region.flow_map.spacing,
                              .flow_count_x = region.flow_map.count_x,
                              .flow_count_z = region.flow_map.count_z,
                              .ripple_fade = flow.ripple_reach > 0.0F ? RIPPLE_SHARE / flow.ripple_reach : 0.0F};
        point_data.append_range(region.area);
        record.first_velocity = static_cast<std::uint32_t>(point_data.size());
        point_data.append_range(region.flow_map.velocities);
        region_data.push_back(record);
        region_levels.push_back(region.level.value_or(WATER_MAXIMUM_LEVEL));
        region_floods.push_back(region.flood_level.value_or(-std::numeric_limits<float>::infinity()));
    };
    add({.parameters = description.parameters});
    for (const WaterRegionDescription& region : regions.descriptions())
    {
        add(region);
    }
    boundary_data.clear();
    for (const WaterBoundaryDescription& boundary : boundaries.descriptions())
    {
        boundary_data.push_back(boundary_record("PhysicsWorld::step", boundary));
    }
    layout_edited = false;
    marks_changed = true;
}

void
GpuWater::State::lay_bathymetries()
{
    const std::size_t before = laid.size();
    for (const Edit& edit : step_edits)
    {
        if (const auto* added = std::get_if<Bathymetry>(&edit))
        {
            laid.push_back(*added);
        }
    }

    // Those the newest covers whole are never sampled again: dropped, the others uploaded again — unless a fill comes
    // between this step's edits (it sees the bed as it was then).
    const bool filled = std::ranges::any_of(step_edits, [](const Edit& edit) { return std::holds_alternative<WaterFillDescription>(edit); });
    if (laid.size() > before && !filled)
    {
        const Bathymetry newest = std::move(laid.back());
        laid.pop_back();
        if (std::erase_if(laid, [&newest](const Bathymetry& older) { return covers(newest, older); }) > 0)
        {
            uploaded_bathymetries = 0;
            uploaded_heights = 0;
            first_heights.clear();
        }
        laid.push_back(newest);
    }
}

auto
GpuWater::State::bed_bounds(const TilePlace& place) const noexcept -> std::array<float, 2>
{
    // The newest bathymetry over it first; the older ones matter only where it does not reach.
    const PlaneBox covered = area(place);
    std::array bounds{std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()};
    const auto include = [&bounds](float height) {
        bounds[0] = std::min(bounds[0], height);
        bounds[1] = std::max(bounds[1], height);
    };
    bool whole = false;
    for (const Bathymetry& bathymetry : laid | std::views::reverse)
    {
        const auto place_of = [&bathymetry](float position, float minimum) { return (position - minimum) / bathymetry.spacing; };
        const std::array low{place_of(covered.minimum.x, bathymetry.minimum_x), place_of(covered.minimum.z, bathymetry.minimum_z)};
        const std::array high{place_of(covered.maximum.x, bathymetry.minimum_x), place_of(covered.maximum.z, bathymetry.minimum_z)};
        const std::array counts{static_cast<float>(bathymetry.count_x), static_cast<float>(bathymetry.count_z)};
        if (high[0] < -0.5F || high[1] < -0.5F || low[0] > counts[0] - 0.5F || low[1] > counts[1] - 0.5F)
        {
            continue;
        }

        // Between its samples the bed is bilinear: its extremes over the tile are at the samples in it, where their lines
        // leave it, and at its corners.
        const auto height_at = [&bathymetry](float x, float z) {
            const auto first_x = static_cast<std::size_t>(x);
            const auto first_z = static_cast<std::size_t>(z);
            const std::size_t next_x = std::min<std::size_t>(first_x + 1, bathymetry.count_x - 1);
            const std::size_t next_z = std::min<std::size_t>(first_z + 1, bathymetry.count_z - 1);
            const auto sample = [&bathymetry](std::size_t column, std::size_t row) { return bathymetry.heights[row * bathymetry.count_x + column]; };
            const float along_x = x - static_cast<float>(first_x);
            const float along_z = z - static_cast<float>(first_z);
            return std::lerp(std::lerp(sample(first_x, first_z), sample(next_x, first_z), along_x), std::lerp(sample(first_x, next_z), sample(next_x, next_z), along_x),
                             along_z);
        };
        const std::array from{std::clamp(low[0], 0.0F, counts[0] - 1.0F), std::clamp(low[1], 0.0F, counts[1] - 1.0F)};
        const std::array to{std::clamp(high[0], 0.0F, counts[0] - 1.0F), std::clamp(high[1], 0.0F, counts[1] - 1.0F)};
        const auto next_of = [](float at, float end) { return at < end ? std::min(std::floor(at) + 1.0F, end) : end + 1.0F; };
        for (float z = from[1]; z <= to[1]; z = next_of(z, to[1]))
        {
            for (float x = from[0]; x <= to[0]; x = next_of(x, to[0]))
            {
                include(height_at(x, z));
            }
        }
        if (low[0] >= -0.5F && low[1] >= -0.5F && high[0] <= counts[0] - 0.5F && high[1] <= counts[1] - 0.5F)
        {
            whole = true;
            break;
        }
    }
    if (!whole)
    {
        include(description.bed);
    }
    return {bounds[0] - WATER_BED_QUANTUM, bounds[1] + WATER_BED_QUANTUM};
}

auto
GpuWater::State::runs_through(const GpuWaterBoundary& boundary,
                              const TilePlace& place) const noexcept -> bool
{
    const auto [enters, leaves] = clipped(boundary.first, boundary.second, area(place));
    return leaves >= enters;
}

auto
GpuWater::State::gives_water(const GpuWaterBoundary& boundary,
                             const TilePlace& place,
                             float lowest_bed) const noexcept -> bool
{
    switch (static_cast<WaterBoundaryKind>(boundary.kind))
    {
        case WaterBoundaryKind::INFLOW_DISCHARGE:
            return boundary.discharge > 0.0F && runs_through(boundary, place);
        case WaterBoundaryKind::INFLOW_LEVEL:
            return boundary.level > lowest_bed && runs_through(boundary, place);
        case WaterBoundaryKind::OUTFLOW_LEVEL:
            // (Inside the domain, a drain.)
            return boundary.edge != 0 && boundary.level > lowest_bed && runs_through(boundary, place);
        case WaterBoundaryKind::OUTFLOW_FREE:
        case WaterBoundaryKind::WEIR:
            break;
    }
    return false;
}

void
GpuWater::State::describe_tile(PooledTile& tile) const
{
    tile.kept = std::ranges::any_of(boundary_data, [&](const GpuWaterBoundary& boundary) { return gives_water(boundary, tile.place, tile.bed_minimum); });
    tile.standing_need = WATER_MAXIMUM_LEVEL;
    tile.bounded = std::ranges::any_of(boundary_data, [&](const GpuWaterBoundary& boundary) { return runs_through(boundary, tile.place); });
    const PlaneBox inside = centers(tile.place);
    tile.expected = false;
    for (std::size_t index = 0; index < region_levels.size(); ++index)
    {
        const GpuWaterRegion& region = region_data[index];
        const bool floods = region_floods[index] > tile.bed_minimum;
        if ((region_levels[index] < tile.standing_need || floods) &&
            covered_by(std::span{point_data}.subspan(region.first_corner, region.corner_count), inside) != TileCover::SKIP)
        {
            tile.standing_need = std::min(tile.standing_need, region_levels[index]);
            tile.expected = tile.expected || floods;
        }
    }
}

template<class Visitor>
void
GpuWater::State::visit_tiles(WaterPoint minimum,
                             WaterPoint maximum,
                             Visitor&& visitor) const
{
    // (Counted from the domain's corner, in finest cells.)
    const float cell = description.finest_cell_size;
    const std::array low{(minimum.x - description.domain.minimum_x) / cell, (minimum.z - description.domain.minimum_z) / cell};
    const std::array high{(maximum.x - description.domain.minimum_x) / cell, (maximum.z - description.domain.minimum_z) / cell};
    const std::array size{static_cast<float>(finest_cells[0]), static_cast<float>(finest_cells[1])};
    if (!(high[0] >= 0.0F && high[1] >= 0.0F && low[0] <= size[0] && low[1] <= size[1]))
    {
        return;
    }
    const auto cell_of = [](float place, std::uint32_t count) { return static_cast<std::uint32_t>(std::clamp(place, 0.0F, static_cast<float>(count - 1))); };
    tree.visit({cell_of(low[0], finest_cells[0]), cell_of(low[1], finest_cells[1])}, {cell_of(high[0], finest_cells[0]), cell_of(high[1], finest_cells[1])}, visitor);
}

void
GpuWater::State::take_obstacles(std::span<const WaterObstacle> given)
{
    obstacles.clear();
    obstacle_levels.clear();
    const WaterDomain whole = domain();
    for (const WaterObstacle& obstacle : given)
    {
        const bool met = obstacle.maximum.x >= whole.minimum_x && obstacle.minimum.x <= whole.minimum_x + whole.size_x && obstacle.maximum.z >= whole.minimum_z &&
                         obstacle.minimum.z <= whole.minimum_z + whole.size_z;
        if (!met || (obstacle.layers & description.obstacle_layers) == LayerMask::NONE)
        {
            continue;
        }

        // The water around it. Where it pierces the surface, the cells of a shoreline; below it, cells no wider than it is (what
        // it raises is then the same water whatever the tiles' level) — but for posts that stay thinner than the finest. A
        // kinematic one raises beds a little above it at most (in steps, so
        // that waves do not change them), and above what this step fills.
        const bool fits_a_cell = obstacle.maximum.x - obstacle.minimum.x < description.finest_cell_size && obstacle.maximum.z - obstacle.minimum.z < description.finest_cell_size;
        std::uint32_t widest = fits_a_cell ? ANY_LEVEL : description.shoreline_level;
        while (widest < WATER_MAXIMUM_LEVEL && cell_size(widest + 1) <= obstacle.width)
        {
            ++widest;
        }
        const std::uint32_t as_wide = widest;
        widest = obstacle.kinematic ? std::min(widest, std::max(description.body_level, description.shoreline_level)) : widest;
        float around = -std::numeric_limits<float>::infinity();
        visit_tiles({.x = obstacle.minimum.x, .z = obstacle.minimum.z}, {.x = obstacle.maximum.x, .z = obstacle.maximum.z}, [&](std::uint32_t slot) {
            PooledTile& tile = tree.tile(slot);
            if (tile.water == TileWater::DRY)
            {
                return;
            }
            around = std::max(around, read[slot].open_surface);
            if (!fits_a_cell && obstacle.minimum.y <= tile.surface_maximum)
            {
                const PlaceLevels levels = levels_at(tile.place);
                tile.need = std::min(tile.need, obstacle.maximum.y >= read[slot].minimum_surface ? levels.shoreline
                                                 : obstacle.kinematic                                        ? std::min(as_wide, std::max(levels.bodies, levels.shoreline))
                                                                                                             : as_wide);
            }
        });
        const PlaneBox covered{.minimum = {.x = obstacle.minimum.x, .z = obstacle.minimum.z}, .maximum = {.x = obstacle.maximum.x, .z = obstacle.maximum.z}};
        for (const Edit& edit : step_edits)
        {
            const auto* filled = std::get_if<WaterFillDescription>(&edit);
            if (filled != nullptr && obstacle.kinematic && covered_by(filled->area, covered) != TileCover::SKIP)
            {
                around = std::max(around, rounded_height(filled->level));
            }
        }
        constexpr float LEVEL_STEP = 0.5F * WATER_OBSTACLE_FREEBOARD;
        const float level = obstacle.kinematic && std::isfinite(around) ? std::floor(around / LEVEL_STEP + 0.5F) * LEVEL_STEP : std::numeric_limits<float>::max();
        const Quaternion turn = obstacle.pose.orientation;
        obstacle_levels.push_back(widest);
        obstacles.push_back({.position = obstacle.pose.position,
                             .shape = obstacle.shape,
                             .orientation = {turn.x, turn.y, turn.z, turn.w},
                             .minimum = obstacle.minimum,
                             .width = obstacle.width,
                             .maximum = obstacle.maximum,
                             .ceiling = level + WATER_OBSTACLE_FREEBOARD,
                             .kinematic = obstacle.kinematic ? 1U : 0U,
                             .level = level});
    }
}

auto
GpuWater::State::levels_at(const TilePlace& place) const noexcept -> PlaceLevels
{
    if (viewers.empty())
    {
        return {.shoreline = description.shoreline_level, .bodies = description.body_level};
    }

    // A level more each time the distance to the nearest place of the tile doubles.
    const PlaneBox covered = area(place);
    std::uint32_t level = description.coarsest_level;
    for (const WaterViewer& viewer : viewers)
    {
        const float aside = std::max({covered.minimum.x - viewer.position.x, viewer.position.x - covered.maximum.x, 0.0F});
        const float along = std::max({covered.minimum.z - viewer.position.z, viewer.position.z - covered.maximum.z, 0.0F});
        const float away = aside * aside + along * along;
        std::uint32_t given = viewer.level;
        for (float reach = viewer.radius; given < level && reach * reach < away; reach *= 2.0F)
        {
            ++given;
        }
        level = std::min(level, given);
    }
    const auto within = [level](std::uint32_t near, std::uint32_t far) { return std::clamp(level, near, std::max(near, far)); };
    return {.water = level,
            .shoreline = within(description.shoreline_level, std::min(description.far_shoreline_level, description.coarsest_level)),
            .bodies = within(description.body_level, std::min(description.far_body_level, description.coarsest_level))};
}

auto
GpuWater::State::is_obstructed(const TilePlace& place,
                               float level) const noexcept -> bool
{
    const PlaneBox covered = area(place);
    const std::uint32_t shoreline = levels_at(place).shoreline;
    for (std::size_t index = 0; index < obstacles.size(); ++index)
    {
        const GpuWaterObstacle& obstacle = obstacles[index];
        const std::uint32_t coarsest = obstacle_levels[index] != ANY_LEVEL && obstacle.maximum.y >= level ? shoreline : obstacle_levels[index];
        if (coarsest < place.level && obstacle.minimum.y <= level && obstacle.maximum.x >= covered.minimum.x && obstacle.minimum.x <= covered.maximum.x &&
            obstacle.maximum.z >= covered.minimum.z && obstacle.minimum.z <= covered.maximum.z)
        {
            return true;
        }
    }
    return false;
}

auto
GpuWater::State::reached_by_boundary(const TilePlace& place) const noexcept -> bool
{
    // The box of its segment, grown by its sponge and a cell, meets the tile.
    const PlaneBox covered = area(place);
    return std::ranges::any_of(boundary_data, [&](const GpuWaterBoundary& boundary) {
        const float reach = boundary.sponge_width + cell_size(place.level);
        return std::min(boundary.first.x, boundary.second.x) - reach <= covered.maximum.x && std::max(boundary.first.x, boundary.second.x) + reach >= covered.minimum.x &&
               std::min(boundary.first.z, boundary.second.z) - reach <= covered.maximum.z && std::max(boundary.first.z, boundary.second.z) + reach >= covered.minimum.z;
    });
}

void
GpuWater::State::plan_stillness(float step_seconds)
{
    // A tile is calm while its water is slow and nothing else happens to it; still once it and the tiles around it have been calm for
    // long enough. A wave wakes the tiles around the one it runs in long before it has crossed that one.
    const auto delay = static_cast<std::uint32_t>(std::clamp(std::ceil(WATER_STILL_SECONDS / std::max(step_seconds, 1e-6F)), 1.0F, 1.0e9F));
    const bool changed = description.still_speed <= 0.0F || !step_edits.empty() || marks_changed || gravity != last_gravity;
    last_gravity = gravity;
    for (const std::uint32_t slot : tree.active())
    {
        PooledTile& tile = tree.tile(slot);
        const bool calm = !changed && !tile.fresh && disturbed[slot] == 0 && read[slot].maximum_speed < description.still_speed && read[slot].non_finite_cells == 0 &&
                          !reached_by_boundary(tile.place);
        tile.calm_steps = calm ? std::min(tile.calm_steps + 1, delay) : 0;
        disturbed[slot] = 0;
    }
    moving.clear();
    stilled.clear();
    stillness_changed = tiles_changed;
    for (const std::uint32_t slot : tree.active())
    {
        PooledTile& tile = tree.tile(slot);
        bool still = tile.calm_steps >= delay;
        for (std::uint32_t side = 0; side < 4 && still; ++side)
        {
            const WaterQuadtree::Neighbors beyond = tree.neighbors(slot, static_cast<TileSide>(side));
            still = std::ranges::all_of(beyond.slots, [&](std::uint32_t other) { return other == NO_WATER_TILE || tree.tile(other).calm_steps >= delay; });
        }
        if (still != tile.still)
        {
            stillness_changed = true;
            tile.still = still;
            if (still)
            {
                stilled.push_back(slot);
                tile.rate = read[slot].maximum_rate;
            }
        }
        if (!still)
        {
            moving.push_back(slot);
        }
    }
    // Nor do the obstacles in still water leave more or less of it open.
    std::erase_if(openings, [this](const GpuTileCommand& command) { return tree.tile(command.slot).still; });
}

void
GpuWater::State::plan_obstacles()
{
    PROFILE_SCOPE("GPU XPBD: water: plan the obstacles");
    raises.clear();
    raises_after_beds.clear();
    openings.clear();
    obstacle_entries.clear();
    obstacles_met = 0;
    obstacle_tiles = 0;
    for (const std::uint32_t slot : tree.active())
    {
        over[slot].clear();
        if (tree.tile(slot).fresh)
        {
            raised_by[slot] = 0;
            narrowed[slot] = 0;
        }
    }

    // Those over each tile, its ghost cells included and the cell beside them, in their order: what a tile finds for a ghost
    // cell is then what its neighbor finds for the cell itself. (So is whether an obstacle reaches into the water: it does in
    // all the tiles it is over, or in none.)
    const float most_apart = (static_cast<float>(WATER_HALO_CELLS) + 1.0F) * cell_size(coarsest_active_level());
    reaching.assign(obstacles.size(), 0);
    for (std::uint32_t index = 0; index < obstacles.size(); ++index)
    {
        const GpuWaterObstacle& obstacle = obstacles[index];
        bool met = false;
        visit_tiles({.x = obstacle.minimum.x - most_apart, .z = obstacle.minimum.z - most_apart}, {.x = obstacle.maximum.x + most_apart, .z = obstacle.maximum.z + most_apart},
                    [&](std::uint32_t slot) {
                        const PooledTile& tile = tree.tile(slot);
                        const TilePlace& place = tile.place;
                        const PlaneBox covered = area(place);
                        const float apart = (static_cast<float>(WATER_HALO_CELLS) + 1.0F) * cell_size(place.level);
                        if (obstacle.maximum.x + apart >= covered.minimum.x && obstacle.minimum.x - apart <= covered.maximum.x &&
                            obstacle.maximum.z + apart >= covered.minimum.z && obstacle.minimum.z - apart <= covered.maximum.z)
                        {
                            // (A new tile's water is not known: as if it reached.)
                            const float highest = tile.water == TileWater::DRY ? tile.bed_maximum : std::max(tile.bed_maximum, tile.surface_maximum);
                            over[slot].push_back(index);
                            reaching[index] |= tile.fresh || obstacle.minimum.y <= highest + description.obstacle_clearance ? 1 : 0;
                            met = true;
                        }
                    });
        obstacles_met += met ? 1U : 0U;
    }

    // What they do to it: its bed is raised again when those that raise it are no longer the same, its open shares are found
    // every step that one may reach into its water (and once after that).
    for (const std::uint32_t slot : tree.active())
    {
        std::uint64_t standing = 0;
        for (const std::uint32_t index : over[slot])
        {
            standing = xxhash64(std::as_bytes(std::span{&obstacles[index], 1}), standing + 1);
        }
        disturbed[slot] = disturbed[slot] != 0 || standing != stood[slot] ? 1 : 0;
        stood[slot] = standing;
        if (over[slot].empty() && raised_by[slot] == 0 && narrowed[slot] == 0)
        {
            continue;
        }
        const PooledTile& tile = tree.tile(slot);
        const float size = cell_size(tile.place.level);
        std::uint64_t raising = 0;
        bool narrows = false;
        for (const std::uint32_t index : over[slot])
        {
            const GpuWaterObstacle& obstacle = obstacles[index];
            const bool post = obstacle.maximum.x - obstacle.minimum.x < size && obstacle.maximum.z - obstacle.minimum.z < size;
            if (!post && !(obstacle.width < size && obstacle.kinematic != 0))
            {
                raising = xxhash64(std::as_bytes(std::span{&obstacle, 1}), raising + 1);
            }
            narrows = narrows || reaching[index] != 0;
        }
        const GpuTileCommand command{.slot = slot, .first = static_cast<std::uint32_t>(obstacle_entries.size()), .count = static_cast<std::uint32_t>(over[slot].size())};
        obstacle_tiles += over[slot].empty() ? 0U : 1U;
        obstacle_entries.append_range(over[slot]);
        if (raising != raised_by[slot])
        {
            raises.push_back(command);
        }
        if (raising != 0)
        {
            raises_after_beds.push_back(command);
        }
        if (narrows || narrowed[slot] != 0)
        {
            openings.push_back(command);
        }
        raised_by[slot] = raising;
        narrowed[slot] = narrows ? 1 : 0;
    }
}

void
GpuWater::State::plan_tiles(std::span<const WaterTrigger> triggers,
                            std::span<const WaterObstacle> given,
                            float step_seconds)
{
    PROFILE_SCOPE("GPU XPBD: water: plan the tiles");
    tree.begin_step();
    const auto delay = static_cast<std::uint32_t>(std::clamp(std::ceil(description.coarsen_delay / std::max(step_seconds, 1e-6F)), 1.0F, 1.0e9F));
    const bool bed_changed = std::ranges::any_of(step_edits, [](const Edit& edit) { return std::holds_alternative<Bathymetry>(edit); });
    const bool ground_changed = marks_changed || bed_changed;
    const auto bound_bed = [this](PooledTile& tile) {
        const std::array<float, 2> bed = bed_bounds(tile.place);
        tile.bed_minimum = bed[0];
        tile.bed_maximum = bed[1];
    };

    // What the last step left in each tile, and the coarsest level that allows.
    for (const std::uint32_t slot : tree.active())
    {
        PooledTile& tile = tree.tile(slot);
        if (bed_changed)
        {
            bound_bed(tile);
        }
        if (ground_changed)
        {
            describe_tile(tile);
        }
        const GpuWaterSummary& summary = read[slot];
        const std::array<std::uint32_t, 2> cells = tree.cells(tile.place);
        const TileWater water =
            summary.flowing_cells == 0 ? TileWater::DRY : (summary.flowing_cells == cells[0] * cells[1] ? TileWater::WET : TileWater::PARTLY_WET);
        tile.idle_steps = water == tile.water ? tile.idle_steps : 0;
        tile.water = water;
        tile.fronts = summary.fronts;
        tile.surface_maximum = summary.maximum_surface;
        const PlaceLevels levels = levels_at(tile.place);
        tile.need = water == TileWater::DRY && !tile.kept ? WATER_MAXIMUM_LEVEL
                                                          : std::min({tile.standing_need, tile.bounded ? levels.shoreline : WATER_MAXIMUM_LEVEL, levels.water});
        if (water == TileWater::PARTLY_WET || (water == TileWater::WET && tile.bed_maximum >= summary.minimum_surface))
        {
            // (Ground above the surface that cells this coarse do not show is a shoreline too.)
            tile.need = std::min(tile.need, levels.shoreline);
        }
    }

    // Around the bodies in the water, and where they go; at the obstacles that pierce its surface.
    const float influence = static_cast<float>(description.influence_cells) * description.finest_cell_size;
    for (const WaterTrigger& trigger : triggers)
    {
        visit_tiles({.x = trigger.minimum.x - influence, .z = trigger.minimum.z - influence}, {.x = trigger.maximum.x + influence, .z = trigger.maximum.z + influence},
                    [&](std::uint32_t slot) {
                        PooledTile& tile = tree.tile(slot);
                        if (tile.water != TileWater::DRY && trigger.minimum.y <= tile.surface_maximum && trigger.maximum.y >= tile.bed_minimum)
                        {
                            // (A splash far away lands in fine cells too: larger ones would flatten its waves before they leave.)
                            tile.need = std::min(tile.need, trigger.plunges ? description.body_level : levels_at(tile.place).bodies);
                        }
                    });
    }
    take_obstacles(given);
    for (const std::uint32_t slot : tree.active())
    {
        PooledTile& tile = tree.tile(slot);
        const bool in_use = tile.water == TileWater::DRY ? tile.kept : tile.need <= tile.place.level;
        tile.idle_steps = in_use ? 0 : tile.idle_steps + 1;
    }

    const std::function<std::uint32_t(const TilePlace&)> shoreline = [this](const TilePlace& place) { return levels_at(place).shoreline; };

    // Ground given tiles: where water runs, where boundaries give some or it may rise, where this step's fills do.
    tree.follow_fronts();
    if (ground_changed || sources_refused)
    {
        const std::uint32_t refused = tree.changes().refused;
        for (const GpuWaterBoundary& boundary : boundary_data)
        {
            tree.cover(shoreline, [&](const TilePlace& place) {
                return runs_through(boundary, place) && gives_water(boundary, place, bed_bounds(place)[0]) ? TileCover::PARTLY : TileCover::SKIP;
            });
        }
        for (std::size_t index = 0; index < region_floods.size(); ++index)
        {
            const GpuWaterRegion& region = region_data[index];
            if (!std::isfinite(region_floods[index]))
            {
                continue;
            }
            tree.cover([this](const TilePlace&) { return description.coarsest_level; }, [&](const TilePlace& place) {
                const bool holds = covered_by(std::span{point_data}.subspan(region.first_corner, region.corner_count), centers(place)) != TileCover::SKIP;
                return holds && bed_bounds(place)[0] < region_floods[index] ? TileCover::WHOLE : TileCover::SKIP;
            });
        }
        sources_refused = tree.changes().refused > refused;
    }
    for (const Edit& edit : step_edits)
    {
        const auto* filled = std::get_if<WaterFillDescription>(&edit);
        if (filled == nullptr)
        {
            continue;
        }
        const float level = rounded_height(filled->level);
        tree.cover(shoreline, [&](const TilePlace& place) {
            const TileCover covered = covered_by(filled->area, centers(place));
            const std::array<float, 2> bed = covered != TileCover::SKIP ? bed_bounds(place) : std::array{0.0F, 0.0F};
            if (covered == TileCover::SKIP || bed[0] >= level)
            {
                return TileCover::SKIP;
            }
            return bed[1] + description.dry_depth < level && !is_obstructed(place, level) ? covered : TileCover::PARTLY;
        });
    }

    // Split, joined, dropped.
    tree.split_needed();
    tree.join_idle(delay, shoreline);
    dropped_volume = 0.0;
    tree.drop_dry(delay, [this](std::uint32_t slot) {
        const double cell = cell_size(tree.tile(slot).place.level);
        dropped_volume += static_cast<double>(read[slot].depth_sum) * cell * cell;
    });
    tiles_changed = tree.finish();

    // What the passes need of them.
    started.clear();
    splits.clear();
    joins.clear();
    if (!tiles_changed)
    {
        return;
    }
    seam_edges.clear();
    for (const std::uint32_t slot : tree.active())
    {
        PooledTile& tile = tree.tile(slot);
        for (std::uint32_t side = 0; side < 4; ++side)
        {
            if (tree.neighbors(slot, static_cast<TileSide>(side)).kinds[0] == Beyond::COARSER)
            {
                seam_edges.push_back(4 * slot + side);
            }
        }
        if (!tile.fresh)
        {
            continue;
        }
        bound_bed(tile);
        describe_tile(tile);
        started.push_back(slot);
        if (tile.start == TileStart::SPLIT)
        {
            splits.push_back({.slot = slot, .sources = tile.sources});
            rate = std::max(rate, 2.0F * read[tile.sources[0]].maximum_rate); // (as fast over cells half as large)
        }
        else if (tile.start == TileStart::JOINED)
        {
            joins.push_back({.slot = slot, .sources = tile.sources});
        }
    }
}

void
GpuWater::State::plan_bodies(const WaterSurroundings& around,
                             float step_seconds)
{
    PROFILE_SCOPE("GPU XPBD: water: plan the bodies");
    for (const GpuTileCommand& command : body_commands)
    {
        pieces_over[command.slot].clear();
    }
    body_data.clear();
    piece_data.clear();
    body_handles.clear();
    body_commands.clear();
    body_entries.clear();
    step_parameters = around.step_parameters;
    several_waters = around.several_waters;
    tile_map_current = tile_map_current && !tiles_changed;

    const bool fills = std::ranges::any_of(step_edits, [](const Edit& edit) { return std::holds_alternative<WaterFillDescription>(edit); });
    const float fall = gravity * step_seconds * step_seconds;
    std::vector<bool> awake; // by record
    for (const WaterBody& body : around.bodies)
    {
        // Where its pieces may get in the step; whether there is water (what a fill makes of a tile: whatever it holds now),
        // and up to where.
        const auto first_piece = static_cast<std::uint32_t>(piece_data.size());
        const auto index = static_cast<std::uint32_t>(body_data.size());
        const float speed = length(body.linear_velocity);
        const float spin = length(body.angular_velocity);
        bool wet = false;
        float level = NO_LEVEL;
        for (const WaterPiece& piece : around.pieces.subspan(body.first_piece, body.piece_count))
        {
            if ((piece.layers & coupling.layers) == LayerMask::NONE)
            {
                continue;
            }
            const Vector3 arm = rotate(body.orientation, piece.pose.position);
            const Vector3 center = body.center + arm;
            const float reach = piece.reach + (speed + spin * (length(arm) + piece.reach)) * step_seconds + fall + WATER_BODY_MARGIN;
            const PlaneBox box{.minimum = {.x = center.x - reach, .z = center.z - reach}, .maximum = {.x = center.x + reach, .z = center.z + reach}};
            visit_tiles(box.minimum, box.maximum, [&](std::uint32_t slot) {
                const PooledTile& tile = tree.tile(slot);
                const bool known = !tile.fresh && tile.water != TileWater::DRY;
                wet = wet || fills || tile.fresh || (known && center.y - reach <= tile.surface_maximum + WATER_OBSTACLE_FREEBOARD);
                level = known ? std::max(level, read[slot].open_surface) : level;
            });
            for (const Edit& edit : step_edits)
            {
                const auto* filled = std::get_if<WaterFillDescription>(&edit);
                if (filled != nullptr && covered_by(filled->area, box) != TileCover::SKIP)
                {
                    level = std::max(level, rounded_height(filled->level));
                }
            }
            const ShapeInWater shape = in_water(piece.kind);
            const Quaternion turn = piece.pose.orientation;
            piece_data.push_back({.position = piece.pose.position,
                                  .shape = piece.shape,
                                  .orientation = {turn.x, turn.y, turn.z, turn.w},
                                  .minimum = box.minimum,
                                  .maximum = box.maximum,
                                  .volume = piece.volume,
                                  .drag = shape.drag * coupling.drag,
                                  .added_mass = shape.added_mass * coupling.added_mass,
                                  .body = index});
        }
        if (!wet)
        {
            piece_data.resize(first_piece);
            continue;
        }
        body_data.push_back({.slot = body.slot, .first_piece = first_piece, .piece_count = static_cast<std::uint32_t>(piece_data.size()) - first_piece, .level = level});
        body_handles.push_back(body.body);
        awake.push_back(body.awake);
    }

    // The tiles each piece may reach, ghost cells included (a cell takes it from a cell beyond its box at most: the same in
    // a tile and in its neighbors' ghosts). (Looked for as far as the coarsest tile there is needs.)
    const float widest = static_cast<float>(WATER_HALO_CELLS + 1) * cell_size(coarsest_active_level());
    for (std::uint32_t piece = 0; piece < piece_data.size(); ++piece)
    {
        const WaterPoint minimum = piece_data[piece].minimum;
        const WaterPoint maximum = piece_data[piece].maximum;
        visit_tiles({.x = minimum.x - widest, .z = minimum.z - widest}, {.x = maximum.x + widest, .z = maximum.z + widest}, [&](std::uint32_t slot) {
            const TilePlace& place = tree.tile(slot).place;
            const PlaneBox covered = area(place);
            const float beyond = static_cast<float>(WATER_HALO_CELLS + 1) * cell_size(place.level);
            if (minimum.x - beyond <= covered.maximum.x && maximum.x + beyond >= covered.minimum.x && minimum.z - beyond <= covered.maximum.z &&
                maximum.z + beyond >= covered.minimum.z)
            {
                pieces_over[slot].push_back(piece);
                disturbed[slot] = disturbed[slot] != 0 || awake[piece_data[piece].body] || held[slot] == 0 ? 1 : 0;
            }
        });
    }
    body_entry_records.clear();
    body_shares = 0;
    for (const std::uint32_t slot : tree.active())
    {
        const std::vector<std::uint32_t>& pieces = pieces_over[slot];
        if (!pieces.empty())
        {
            body_commands.push_back({.slot = slot, .first = static_cast<std::uint32_t>(body_entries.size()), .count = static_cast<std::uint32_t>(pieces.size())});
            body_entries.append_range(pieces);
            for (const std::uint32_t piece : pieces)
            {
                const std::array<std::uint32_t, 4> values = values_under(tree.tile(slot).place, piece_data[piece]);
                body_entry_records.push_back({.piece = piece,
                                              .values = values[0] | values[1] << 8U | values[2] << 16U | values[3] << 24U,
                                              .first_share = body_shares,
                                              .slot = slot});
                body_shares += (values[2] - values[0] + 1) * (values[3] - values[1] + 1);
            }
        }
    }
    body_tiles = static_cast<std::uint32_t>(body_commands.size());

    // Tiles bodies left, or made of such ones: cleared once.
    for (const std::uint32_t slot : tree.active())
    {
        const PooledTile& tile = tree.tile(slot);
        const bool from_held = tile.fresh && std::ranges::any_of(tile.sources, [this](std::uint32_t from) { return from != NO_WATER_TILE && held[from] != 0; });
        if (pieces_over[slot].empty() && (held[slot] != 0 || from_held))
        {
            disturbed[slot] = 1;
            body_commands.push_back({.slot = slot});
        }
    }
    std::ranges::fill(held, std::uint8_t{0});
    for (std::uint32_t command = 0; command < body_tiles; ++command)
    {
        held[body_commands[command].slot] = 1;
    }
    find_wakes(around.bodies);
}

auto
GpuWater::State::values_under(const TilePlace& place,
                              const GpuWaterPiece& piece) const noexcept -> std::array<std::uint32_t, 4>
{
    // The cells whose centers may be within a cell of the piece's box (a cell more each way: the GPU decides), then the tile's
    // values that are those cells or mirror them (beyond the domain's edges): the lowest and the highest along each axis.
    const float size = cell_size(place.level);
    constexpr auto ROW = static_cast<std::int64_t>(WATER_TILE_CELLS + 2 * WATER_HALO_CELLS);
    const auto along = [&](float low, float high, float minimum, std::uint32_t finest, std::uint32_t tile) -> std::pair<std::int64_t, std::int64_t> {
        const auto count = static_cast<std::int64_t>(finest >> place.level);
        const std::int64_t from = std::max<std::int64_t>(static_cast<std::int64_t>(std::floor((low - minimum) / size - 1.5F)) - 1, 0);
        const std::int64_t to = std::min<std::int64_t>(static_cast<std::int64_t>(std::ceil((high - minimum) / size + 0.5F)) + 1, count - 1);
        const std::int64_t first_cell = static_cast<std::int64_t>(tile) * WATER_TILE_CELLS - WATER_HALO_CELLS;
        std::int64_t lowest = ROW;
        std::int64_t highest = -1;
        const auto take = [&](std::int64_t first, std::int64_t last) {
            first = std::max(first - first_cell, std::int64_t{0});
            last = std::min(last - first_cell, ROW - 1);
            if (first <= last)
            {
                lowest = std::min(lowest, first);
                highest = std::max(highest, last);
            }
        };
        if (from <= to)
        {
            take(from, to);                                               // the cells themselves,
            take(-1 - to, std::min<std::int64_t>(-1 - from, -1));          // the ghosts beyond the low edge that mirror them,
            take(std::max(2 * count - 1 - to, count), 2 * count - 1 - from); // and beyond the high edge.
        }
        return lowest <= highest ? std::pair{lowest, highest} : std::pair{std::int64_t{0}, std::int64_t{0}};
    };
    const auto [low_x, high_x] = along(piece.minimum.x, piece.maximum.x, description.domain.minimum_x, finest_cells[0], place.x);
    const auto [low_z, high_z] = along(piece.minimum.z, piece.maximum.z, description.domain.minimum_z, finest_cells[1], place.z);
    return {static_cast<std::uint32_t>(low_x), static_cast<std::uint32_t>(low_z), static_cast<std::uint32_t>(high_x), static_cast<std::uint32_t>(high_z)};
}

void
GpuWater::State::find_wakes(std::span<const WaterBody> bodies)
{
    // A body falls asleep under what the water does to it then; while it sleeps the water's force is found all the same, and
    // once it differs enough (a level that changes, a current, the water gone or come) the body wakes.
    wakes.clear();
    for (const WaterBody& body : bodies)
    {
        if (body.awake)
        {
            resting.erase(body.slot);
            continue;
        }
        const auto last = std::ranges::lower_bound(loads, body.slot, {}, &BodyLoad::slot);
        const bool loaded = last != loads.end() && last->slot == body.slot && last->body == body.body;
        const BodyLoad load = loaded ? *last : BodyLoad{.slot = body.slot, .body = body.body};
        const auto rested = resting.find(body.slot);
        if (rested == resting.end() || rested->second.body != body.body)
        {
            if (loaded || std::ranges::binary_search(body_data, body.slot, {}, &GpuWaterBody::slot))
            {
                resting.insert_or_assign(body.slot, load);
            }
            continue;
        }
        if (length(load.force - rested->second.force) * body.inverse_mass > WATER_WAKE_ACCELERATION ||
            length(load.torque - rested->second.torque) * body.inverse_inertia > WATER_WAKE_ANGULAR_ACCELERATION)
        {
            wakes.push_back(body.slot);
            resting.erase(rested);
        }
    }
}

void
GpuWater::State::write_bodies(std::vector<std::unique_ptr<Buffer>>& retired)
{
    // How many pieces are over each slot, the commands, then the entries.
    const std::uint64_t counts = description.maximum_tiles;
    const std::uint64_t command_words = body_commands.size() * sizeof(GpuTileCommand) / sizeof(std::uint32_t);
    body_lists.reserve(*device, (counts + command_words) * sizeof(std::uint32_t) + body_entry_records.size() * sizeof(GpuBodyEntry), retired);
    const std::span<std::byte> lists = body_lists.bytes();
    std::memset(lists.data(), 0, slot_count() * sizeof(std::uint32_t));
    std::uint64_t offset = counts * sizeof(std::uint32_t);
    for (GpuTileCommand command : body_commands)
    {
        std::memcpy(lists.data() + command.slot * sizeof(std::uint32_t), &command.count, sizeof(command.count));
        std::memcpy(lists.data() + offset, &command, sizeof(command));
        offset += sizeof(command);
    }
    if (!body_entry_records.empty())
    {
        std::memcpy(lists.data() + offset, body_entry_records.data(), body_entry_records.size() * sizeof(GpuBodyEntry));
    }
    body_lists.buffer().flush_mapped_range();
    if (body_data.empty())
    {
        return;
    }

    body_records.reserve(*device, body_data.size() * sizeof(GpuWaterBody), retired);
    piece_records.reserve(*device, piece_data.size() * sizeof(GpuWaterPiece), retired);
    body_readback.reserve(*device, body_data.size() * sizeof(GpuWaterBodyResult), retired);
    std::memcpy(body_records.bytes().data(), body_data.data(), body_data.size() * sizeof(GpuWaterBody));
    std::memcpy(piece_records.bytes().data(), piece_data.data(), piece_data.size() * sizeof(GpuWaterPiece));
    body_records.buffer().flush_mapped_range();
    piece_records.buffer().flush_mapped_range();
}

void
GpuWater::State::write_tile_map()
{
    if (tile_map_current)
    {
        return;
    }
    // Open addressing, half empty at least.
    const std::uint32_t mask = std::bit_ceil(2 * description.maximum_tiles) - 1;
    std::vector<std::array<std::uint32_t, 4>>& entries = tile_map_data;
    entries.assign(std::size_t{mask} + 1, {});
    for (const std::uint32_t slot : tree.active())
    {
        const TilePlace& place = tree.tile(slot).place;
        std::uint32_t entry = tile_map_entry(place, mask);
        while (entries[entry][3] != 0)
        {
            entry = (entry + 1) & mask;
        }
        entries[entry] = {place.x, place.z, place.level, slot + 1};
    }
    std::memcpy(tile_map.bytes().data(), entries.data(), entries.size() * sizeof(entries[0]));
    tile_map.buffer().flush_mapped_range();
    tile_map_current = true;
}

void
GpuWater::State::show_surroundings(const WaterSurroundings& around)
{
    const WaterDomain covered = domain();
    const auto near_water = [&covered](const Vector3& minimum, const Vector3& maximum) {
        return minimum.x <= covered.minimum_x + covered.size_x && maximum.x >= covered.minimum_x && minimum.z <= covered.minimum_z + covered.size_z && maximum.z >= covered.minimum_z;
    };
    std::vector<WaterViewBox> boxes;
    for (const WaterObstacle& obstacle : around.obstacles)
    {
        if ((obstacle.layers & description.obstacle_layers) != LayerMask::NONE && near_water(obstacle.minimum, obstacle.maximum))
        {
            boxes.push_back({.minimum = obstacle.minimum, .maximum = obstacle.maximum});
        }
    }
    for (const WaterTrigger& trigger : around.triggers)
    {
        if (near_water(trigger.minimum, trigger.maximum))
        {
            boxes.push_back({.minimum = trigger.minimum, .maximum = trigger.maximum, .moving = true});
        }
    }
    std::vector<WaterViewBody> centers;
    for (const WaterBody& body : around.bodies)
    {
        float room = 0.0F;
        Aabb bounds = Aabb::empty();
        for (const WaterPiece& piece : around.pieces.subspan(body.first_piece, body.piece_count))
        {
            room += piece.volume;
            bounds = bounds.merged(piece.bounds);
        }
        centers.push_back({.body = body.body, .center = body.center, .orientation = body.orientation, .velocity = body.linear_velocity, .bounds = bounds, .volume = room});
    }
    views.note_surroundings(std::move(boxes), std::move(centers));
}

auto
GpuWater::State::view_tiles() const -> std::vector<WaterViewTile>
{
    std::vector<WaterViewTile> shown;
    shown.reserve(tree.active().size());
    for (const std::uint32_t slot : tree.active())
    {
        const PooledTile& tile = tree.tile(slot);
        const GpuWaterSummary& summary = read[slot];
        const PlaneBox covered = area(tile.place);
        const std::array<std::uint32_t, 2> cells = tree.cells(tile.place);
        const bool wet = summary.wet_cells > 0;
        WaterViewTile view{.level = tile.place.level,
                           .minimum = covered.minimum,
                           .maximum = covered.maximum,
                           .height = wet ? 0.5F * (summary.minimum_surface + summary.maximum_surface) : tile.bed_maximum,
                           .surface_minimum = summary.minimum_surface,
                           .surface_maximum = summary.maximum_surface,
                           .wet = wet,
                           .shoreline = wet && summary.wet_cells < cells[0] * cells[1],
                           .expected = tile.expected,
                           .still = tile.still};
        for (std::uint32_t side = 0; side < 4; ++side)
        {
            const WaterQuadtree::Neighbors beyond = tree.neighbors(slot, static_cast<TileSide>(side));
            for (std::uint32_t half = 0; half < 2; ++half)
            {
                view.coarser[side] = static_cast<std::uint8_t>(view.coarser[side] | (beyond.kinds[half] == Beyond::COARSER ? 1U << half : 0U));
            }
        }
        shown.push_back(view);
    }
    return shown;
}

void
GpuWater::State::record_uploads(ComputeRecorder& recorder,
                                std::vector<std::unique_ptr<Buffer>>& retired)
{
    // The bathymetries' arrays hold them all (what is there stays).
    std::uint32_t height_count = uploaded_heights;
    for (std::size_t index = uploaded_bathymetries; index < laid.size(); ++index)
    {
        first_heights.push_back(height_count);
        height_count += static_cast<std::uint32_t>(laid[index].heights.size());
    }
    (void)bathymetries.reserve(*device, recorder, std::max(static_cast<std::uint32_t>(laid.size()), 1U), uploaded_bathymetries, retired);
    (void)heights.reserve(*device, recorder, std::max(height_count, 1U), uploaded_heights, retired);
    const auto reserve = [&](GpuArray& array, std::size_t count) {
        (void)array.reserve(*device, recorder, std::max(static_cast<std::uint32_t>(count), 1U), 0, retired);
    };
    reserve(region_records, region_data.size());
    reserve(region_points, point_data.size());
    reserve(boundary_records, boundary_data.size());
    reserve(piece_states, piece_data.size());
    reserve(body_results, body_data.size());
    reserve(body_cells, body_shares);
    recorder.barrier({.memory_barriers = std::span{&TRANSFER_TO_TRANSFER, 1}});

    // What changed, through one staging buffer: the new bathymetries' records and heights, the regions and the boundaries,
    // then the headers, the lists and the commands (over the last step's: a split tile's ghosts are made before).
    const bool headers_changed = tiles_changed || marks_changed || stillness_changed;
    std::vector<GpuWaterTile> headers(headers_changed ? slot_count() : 0);
    if (headers_changed)
    {
        write_headers(headers);
    }
    const std::uint64_t layout_bytes = marks_changed ? region_data.size() * sizeof(GpuWaterRegion) + point_data.size() * sizeof(WaterPoint) +
                                                           boundary_data.size() * sizeof(GpuWaterBoundary)
                                                     : 0;
    const std::span<const std::uint32_t> active = tree.active();
    const std::uint64_t list_bytes = tiles_changed ? (active.size() + started.size() + seam_edges.size()) * sizeof(std::uint32_t) +
                                                         (splits.size() + joins.size()) * sizeof(GpuWaterCommand)
                                                   : 0;
    const std::uint64_t moving_bytes = stillness_changed ? moving.size() * sizeof(std::uint32_t) : 0;
    const std::uint64_t total = headers.size() * sizeof(GpuWaterTile) + list_bytes + moving_bytes + (laid.size() - uploaded_bathymetries) * sizeof(GpuBathymetry) +
                                std::uint64_t{height_count - uploaded_heights} * sizeof(float) + layout_bytes;
    if (total > 0)
    {
        upload.reserve(*device, total, retired);
        const std::span<std::byte> mapped = upload.bytes();
        std::uint64_t offset = 0;
        const auto copy = [&](std::span<const std::byte> bytes, const Buffer& into, std::uint64_t at) {
            if (bytes.empty())
            {
                return;
            }
            std::memcpy(mapped.data() + offset, bytes.data(), bytes.size());
            const std::array copied{BufferCopyRegion{.source_offset = offset, .destination_offset = at, .size = bytes.size()}};
            recorder.copy_buffer(upload.buffer().handle(), into.handle(), copied);
            offset += bytes.size();
        };
        if (marks_changed)
        {
            copy(std::as_bytes(std::span{region_data}), region_records.buffer(), 0);
            copy(std::as_bytes(std::span{point_data}), region_points.buffer(), 0);
            copy(std::as_bytes(std::span{boundary_data}), boundary_records.buffer(), 0);
        }
        for (std::size_t index = uploaded_bathymetries; index < laid.size(); ++index)
        {
            const Bathymetry& bathymetry = laid[index];
            const GpuBathymetry record{.minimum_x = bathymetry.minimum_x,
                                       .minimum_z = bathymetry.minimum_z,
                                       .spacing = bathymetry.spacing,
                                       .count_x = bathymetry.count_x,
                                       .count_z = bathymetry.count_z,
                                       .first = first_heights[index]};
            copy(std::as_bytes(std::span{&record, 1}), bathymetries.buffer(), index * sizeof(GpuBathymetry));
            copy(std::as_bytes(std::span{bathymetry.heights}), heights.buffer(), std::uint64_t{first_heights[index]} * sizeof(float));
        }
        if (!splits.empty() && uploaded_active > 0)
        {
            // The tiles are split along the slopes of their water: their ghosts as the last step's tiles lie.
            recorder.barrier({.memory_barriers = std::span{&BEFORE_PASSES, 1}});
            PROFILE_GPU_SCOPE("water_ghosts (before a split)", recorder, passes);
            WaterPush last = push(1);
            last.list = tile_lists->bindless_index().value();
            record_pass(recorder, *ghosts_pass, last, uploaded_active);
            recorder.barrier({.memory_barriers = std::span{&BEFORE_PASSES, 1}});
        }
        copy(std::as_bytes(std::span{headers}), *tile_headers, 0);
        if (tiles_changed)
        {
            copy(std::as_bytes(active), *tile_lists, 0);
            copy(std::as_bytes(std::span{started}), *tile_lists, active.size() * sizeof(std::uint32_t));
            copy(std::as_bytes(std::span{seam_edges}), *tile_lists, (active.size() + started.size()) * sizeof(std::uint32_t));
            copy(std::as_bytes(std::span{splits}), *commands, 0);
            copy(std::as_bytes(std::span{joins}), *commands, splits.size() * sizeof(GpuWaterCommand));
            uploaded_active = static_cast<std::uint32_t>(active.size());
            seams_after = static_cast<std::uint32_t>(started.size());
        }
        if (stillness_changed)
        {
            copy(std::as_bytes(std::span{moving}), *tile_lists, std::uint64_t{moving_after()} * sizeof(std::uint32_t));
        }
        upload.buffer().flush_mapped_range();
    }
    if (!stilled.empty())
    {
        // What is still is so in the three states: no update writes it, whichever it reads.
        std::vector<BufferCopyRegion> kept;
        for (const std::uint32_t slot : stilled)
        {
            kept.push_back({.source_offset = slot * STATE_TILE_BYTES, .destination_offset = slot * STATE_TILE_BYTES, .size = STATE_TILE_BYTES});
        }
        recorder.copy_buffer(states[start]->handle(), states[(start + 1) % 3]->handle(), kept);
        recorder.copy_buffer(states[start]->handle(), states[(start + 2) % 3]->handle(), kept);
    }
    uploaded_bathymetries = static_cast<std::uint32_t>(laid.size());
    uploaded_heights = height_count;
    write_bodies(retired);
    if (!body_data.empty() || views.wants_tiles())
    {
        write_tile_map();
    }

    // The fills' corners, read where they are.
    std::vector<WaterPoint> step_corners;
    for (const Edit& edit : step_edits)
    {
        if (const auto* filled = std::get_if<WaterFillDescription>(&edit))
        {
            step_corners.append_range(filled->area);
        }
    }
    if (!step_corners.empty())
    {
        corners.reserve(*device, step_corners.size() * sizeof(WaterPoint), retired);
        std::memcpy(corners.bytes().data(), step_corners.data(), step_corners.size() * sizeof(WaterPoint));
        corners.buffer().flush_mapped_range();
    }

    // The obstacles and the tiles' lists of them, read where they are too: the commands, then the lists.
    const std::size_t command_count = raises.size() + raises_after_beds.size() + openings.size();
    if (command_count > 0)
    {
        const std::uint64_t command_bytes = command_count * sizeof(GpuTileCommand);
        obstacle_records.reserve(*device, std::max<std::uint64_t>(obstacles.size() * sizeof(GpuWaterObstacle), sizeof(GpuWaterObstacle)), retired);
        obstacle_lists.reserve(*device, command_bytes + obstacle_entries.size() * sizeof(std::uint32_t), retired);
        if (!obstacles.empty())
        {
            std::memcpy(obstacle_records.bytes().data(), obstacles.data(), obstacles.size() * sizeof(GpuWaterObstacle));
        }
        std::size_t written = 0;
        for (std::vector<GpuTileCommand>* commanded : {&raises, &raises_after_beds, &openings})
        {
            for (GpuTileCommand& command : *commanded)
            {
                command.first += static_cast<std::uint32_t>(command_bytes / sizeof(std::uint32_t));
                std::memcpy(obstacle_lists.bytes().data() + written, &command, sizeof(command));
                written += sizeof(command);
            }
        }
        if (!obstacle_entries.empty())
        {
            std::memcpy(obstacle_lists.bytes().data() + written, obstacle_entries.data(), obstacle_entries.size() * sizeof(std::uint32_t));
        }
        obstacle_records.buffer().flush_mapped_range();
        obstacle_lists.buffer().flush_mapped_range();
    }
}

void
GpuWater::State::record_obstacles(ComputeRecorder& recorder,
                                  ObstaclePass mode,
                                  std::size_t first,
                                  std::size_t count,
                                  std::uint32_t bathymetry_count)
{
    WaterPush obstacle_push = push(std::to_underlying(mode));
    obstacle_push.list = obstacle_lists.index();
    obstacle_push.count = bathymetry_count;
    constexpr std::size_t COMMANDS = MOST_WORKGROUPS / TILE_PARTS;
    for (std::size_t done = 0; done < count; done += COMMANDS)
    {
        obstacle_push.first = static_cast<std::uint32_t>(first + done);
        record_pass(recorder, *obstacles_pass, obstacle_push, static_cast<std::uint32_t>(std::min(count - done, COMMANDS)) * TILE_PARTS);
    }
}

void
GpuWater::State::record_edits(ComputeRecorder& recorder)
{
    // The bathymetries laid when the step's first edit was made (all of them are on the GPU: a pass names how many it sees).
    const auto laid_now = static_cast<std::uint32_t>(laid.size());
    const auto added = static_cast<std::uint32_t>(std::ranges::count_if(step_edits, [](const Edit& edit) { return std::holds_alternative<Bathymetry>(edit); }));
    std::uint32_t seen = laid_now > added ? laid_now - added : 0;
    if (active_count() == 0)
    {
        // (The marks are made again when tiles are.)
        marks_changed = false;
        step_edits.clear();
        return;
    }
    if (!started.empty())
    {
        PROFILE_GPU_SCOPE("water_tiles (activate)", recorder, passes);
        WaterPush activate = push(std::to_underlying(TilePass::ACTIVATE));
        activate.list = tile_lists->bindless_index().value();
        activate.first = active_count();
        activate.count = seen;
        record_pass(recorder, *tiles_pass, activate, static_cast<std::uint32_t>(started.size()));
    }
    if (!raises.empty())
    {
        PROFILE_GPU_SCOPE("water_obstacles (raise)", recorder, passes);
        record_obstacles(recorder, ObstaclePass::RAISE, 0, raises.size(), seen);
    }
    if (!splits.empty())
    {
        PROFILE_GPU_SCOPE("water_tiles (split)", recorder, passes);
        WaterPush split = push(std::to_underlying(TilePass::SPLIT));
        split.list = commands->bindless_index().value();
        record_pass(recorder, *tiles_pass, split, static_cast<std::uint32_t>(splits.size()));
    }
    if (!joins.empty())
    {
        PROFILE_GPU_SCOPE("water_tiles (join)", recorder, passes);
        WaterPush join = push(std::to_underlying(TilePass::JOIN));
        join.list = commands->bindless_index().value();
        join.first = static_cast<std::uint32_t>(splits.size());
        record_pass(recorder, *tiles_pass, join, static_cast<std::uint32_t>(joins.size()));
    }
    if (marks_changed || !started.empty())
    {
        // What the regions and boundaries make of the cells: everywhere when one changed, else in the new tiles.
        PROFILE_GPU_SCOPE("water_marks", recorder, passes);
        WaterPush mark = push(0);
        mark.list = tile_lists->bindless_index().value();
        mark.first = marks_changed ? 0U : active_count();
        record_pass(recorder, *marks_pass, mark, marks_changed ? active_count() : static_cast<std::uint32_t>(started.size()));
        marks_changed = false;
    }
    std::uint32_t corner = 0;
    for (std::size_t index = 0; index < step_edits.size(); ++index)
    {
        if (std::holds_alternative<Bathymetry>(step_edits[index]))
        {
            // Bathymetries one after another are sampled once.
            seen = std::min(seen + 1, laid_now);
            if (index + 1 < step_edits.size() && std::holds_alternative<Bathymetry>(step_edits[index + 1]))
            {
                continue;
            }
            PROFILE_GPU_SCOPE("water_tiles (bed)", recorder, passes);
            WaterPush sample = push(std::to_underlying(TilePass::SAMPLE_BED));
            sample.list = tile_lists->bindless_index().value();
            sample.count = index + 1 == step_edits.size() ? laid_now : seen;
            record_pass(recorder, *tiles_pass, sample, active_count());
            if (!raises_after_beds.empty())
            {
                PROFILE_GPU_SCOPE("water_obstacles (raise)", recorder, passes);
                record_obstacles(recorder, ObstaclePass::RAISE, raises.size(), raises_after_beds.size(), sample.count);
            }
            continue;
        }
        const auto& filled = std::get<WaterFillDescription>(step_edits[index]);
        const auto filled_corners = static_cast<std::uint32_t>(filled.area.size());
        if (!body_data.empty())
        {
            // The bodies lie in this water from its start: what rests in it moves nothing.
            PROFILE_GPU_SCOPE("water_couple (before a fill)", recorder, passes);
            WaterPush couple = push(std::to_underlying(BodyPass::LEVEL));
            couple.level = rounded_height(filled.level);
            record_per_body(recorder, *couple_pass, couple);
        }
        if (body_tiles > 0)
        {
            PROFILE_GPU_SCOPE("water_bodies (before a fill)", recorder, passes);
            record_body_cells(recorder);
            WaterPush displace = push(std::to_underlying(BodyPass::LEVEL));
            displace.list = corners.index();
            displace.first = corner;
            displace.count = filled_corners;
            record_tile_sums(recorder, displace, body_tiles);
        }
        PROFILE_GPU_SCOPE("water_tiles (fill)", recorder, passes);
        WaterPush area = push(std::to_underlying(TilePass::FILL));
        area.list = corners.index();
        area.first = corner;
        area.count = filled_corners;
        area.level = rounded_height(filled.level);
        area.velocity_x = filled.velocity.x;
        area.velocity_z = filled.velocity.z;
        record_pass(recorder, *tiles_pass, area, active_count());
        corner += filled_corners;
    }
    step_edits.clear();
}

void
GpuWater::State::record_per_body(ComputeRecorder& recorder,
                                 const ComputePipeline& pass,
                                 WaterPush push) const
{
    const auto bodies = static_cast<std::uint32_t>(body_data.size());
    for (push.first = 0; push.first < bodies; push.first += push.count)
    {
        push.count = std::min(bodies - push.first, MOST_WORKGROUPS);
        record_pass(recorder, pass, push, push.count);
    }
}

void
GpuWater::State::record_bodies(ComputeRecorder& recorder,
                               bool first)
{
    if (!body_data.empty())
    {
        PROFILE_GPU_SCOPE("water_couple", recorder, passes);
        WaterPush couple = push(std::to_underlying(BodyPass::SURFACE));
        couple.accumulate = several_waters ? 1U : 0U;
        record_per_body(recorder, *couple_pass, couple);
    }
    const std::uint32_t commanded = first ? static_cast<std::uint32_t>(body_commands.size()) : body_tiles;
    if (commanded > 0)
    {
        {
            PROFILE_GPU_SCOPE("water_body_cells", recorder, passes);
            record_body_cells(recorder);
        }
        PROFILE_GPU_SCOPE("water_bodies", recorder, passes);
        record_tile_sums(recorder, push(std::to_underlying(BodyPass::SURFACE)), commanded);
    }
    if (!body_data.empty())
    {
        PROFILE_GPU_SCOPE("water_pressure", recorder, passes);
        record_per_body(recorder, *pressure_pass, push(std::to_underlying(BodyPass::SURFACE)));
    }
}

void
GpuWater::State::record_tile_sums(ComputeRecorder& recorder,
                                  WaterPush displace,
                                  std::uint32_t tiles) const
{
    // A workgroup per part of each tile commanded (the commands follow the counts by slot in the lists).
    constexpr std::uint32_t COMMANDS = MOST_WORKGROUPS / TILE_PARTS;
    for (std::uint32_t done = 0; done < tiles; done += COMMANDS)
    {
        displace.commands = description.maximum_tiles + done * static_cast<std::uint32_t>(sizeof(GpuTileCommand) / sizeof(std::uint32_t));
        record_pass(recorder, *bodies_pass, displace, std::min(tiles - done, COMMANDS) * TILE_PARTS);
    }
}

void
GpuWater::State::record_body_cells(ComputeRecorder& recorder)
{
    const auto entries = static_cast<std::uint32_t>(body_entry_records.size());
    WaterPush cells = push(std::to_underlying(BodyPass::SURFACE));
    for (cells.first = 0; cells.first < entries; cells.first += cells.count)
    {
        cells.count = std::min(entries - cells.first, MOST_WORKGROUPS);
        record_pass(recorder, *body_cells_pass, cells, cells.count);
    }
}

void
GpuWater::State::record_openings(ComputeRecorder& recorder)
{
    if (!openings.empty())
    {
        // The surface decides what obstacles narrow: the ghost cells hold their neighbors' water first.
        {
            PROFILE_GPU_SCOPE("water_ghosts (before the open shares)", recorder, passes);
            WaterPush ghosts = push(1);
            ghosts.list = tile_lists->bindless_index().value();
            ghosts.first = moving_after();
            record_pass(recorder, *ghosts_pass, ghosts, static_cast<std::uint32_t>(moving.size()));
        }
        PROFILE_GPU_SCOPE("water_obstacles (open shares)", recorder, passes);
        record_obstacles(recorder, ObstaclePass::OPEN, raises.size() + raises_after_beds.size(), openings.size());
    }
}

// ===================================================================================================== GpuWater

GpuWater::GpuWater(Device& device,
                   const GpuXpbdCapabilities& capabilities,
                   const WaterDescription& description,
                   BetweenSteps between_steps)
    : m_state{std::make_unique<State>(device, capabilities, description, std::move(between_steps))}
{
    m_state->make_pool();
}

GpuWater::~GpuWater() = default;

auto
GpuWater::description() const noexcept -> const WaterDescription&
{
    return m_state->description;
}

void
GpuWater::set_bathymetry(const Bathymetry& bathymetry)
{
    std::vector<std::string> problems;
    if (bathymetry.count_x == 0 || bathymetry.count_z == 0 || !(bathymetry.spacing > 0.0F) || !std::isfinite(bathymetry.spacing) ||
        !std::isfinite(bathymetry.minimum_x) || !std::isfinite(bathymetry.minimum_z))
    {
        problems.push_back(std::format("a grid of {} x {} heights {} m apart at ({}, {})", bathymetry.count_x, bathymetry.count_z, bathymetry.spacing,
                                       bathymetry.minimum_x, bathymetry.minimum_z));
    }
    if (bathymetry.heights.size() != std::size_t{bathymetry.count_x} * bathymetry.count_z)
    {
        problems.push_back(std::format("{} heights for a grid of {} x {}", bathymetry.heights.size(), bathymetry.count_x, bathymetry.count_z));
    }
    if (const auto bad = std::ranges::find_if_not(bathymetry.heights, [](float height) { return std::isfinite(height); }); bad != bathymetry.heights.end())
    {
        problems.push_back(std::format("height {} is not finite", std::distance(bathymetry.heights.begin(), bad)));
    }
    throw_problems("Water::set_bathymetry", problems, "give count_x * count_z finite heights, row by row, a positive spacing apart");
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world("Water::set_bathymetry");
    m_state->edits.emplace_back(bathymetry);
}

void
GpuWater::fill(const WaterFillDescription& fill)
{
    std::vector<std::string> problems = area_problems(fill.area);
    if (!std::isfinite(fill.level) || !std::isfinite(fill.velocity.x) || !std::isfinite(fill.velocity.z))
    {
        problems.push_back(std::format("a level of {} m, a velocity of ({}, {}) m/s", fill.level, fill.velocity.x, fill.velocity.z));
    }
    throw_problems("Water::fill", problems, "give three corners at least (or none: the whole domain) and finite values");
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world("Water::fill");
    m_state->edits.emplace_back(fill);
}

auto
GpuWater::domain() const noexcept -> WaterDomain
{
    return m_state->domain();
}

namespace
{

/// Throws the PhysicsError of @p operation on a @p kind a water does not have.
[[noreturn]] void
throw_unknown(std::string_view operation,
              std::string_view kind,
              std::string_view name)
{
    throw PhysicsError({.backend = PhysicsBackendKind::GPU_XPBD,
                        .operation = std::string{operation},
                        .problem = std::format("the water '{}' has no such {}", name, kind),
                        .suggestion = "use the handle the water returned when it was added, until it is removed"});
}

/// Throws the PhysicsError of @p operation when a water already has @p maximum of @p kind.
void
require_room(std::string_view operation,
             std::string_view kind,
             std::size_t count,
             std::uint32_t maximum)
{
    if (count >= maximum)
    {
        throw PhysicsError({.backend = PhysicsBackendKind::GPU_XPBD,
                            .operation = std::string{operation},
                            .problem = std::format("the water already has {} {}", count, kind),
                            .suggestion = std::format("remove one, or use several waters ({} at most each)", maximum)});
    }
}

} // namespace

auto
GpuWater::add_region(const WaterRegionDescription& region) -> WaterRegionHandle
{
    constexpr std::string_view OPERATION = "Water::add_region";
    (void)checked(OPERATION, region);
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world(OPERATION);
    require_room(OPERATION, "regions", m_state->regions.count(), WATER_MAXIMUM_REGIONS);
    m_state->layout_edited = true;
    return m_state->regions.add(region);
}

void
GpuWater::update_region(WaterRegionHandle handle,
                        const WaterRegionDescription& region)
{
    constexpr std::string_view OPERATION = "Water::update_region";
    (void)checked(OPERATION, region);
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world(OPERATION);
    WaterRegionDescription* found = m_state->regions.find(handle);
    if (found == nullptr)
    {
        throw_unknown(OPERATION, "region", m_state->description.debug_name);
    }
    *found = region;
    m_state->layout_edited = true;
}

void
GpuWater::remove_region(WaterRegionHandle handle)
{
    constexpr std::string_view OPERATION = "Water::remove_region";
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world(OPERATION);
    if (m_state->regions.find(handle) == nullptr)
    {
        throw_unknown(OPERATION, "region", m_state->description.debug_name);
    }
    m_state->regions.remove(handle);
    m_state->layout_edited = true;
}

auto
GpuWater::add_boundary(const WaterBoundaryDescription& boundary) -> WaterBoundaryHandle
{
    constexpr std::string_view OPERATION = "Water::add_boundary";
    (void)m_state->boundary_record(OPERATION, boundary);
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world(OPERATION);
    require_room(OPERATION, "boundaries", m_state->boundaries.count(), WATER_MAXIMUM_BOUNDARIES);
    m_state->layout_edited = true;
    return m_state->boundaries.add(boundary);
}

void
GpuWater::update_boundary(WaterBoundaryHandle handle,
                          const WaterBoundaryDescription& boundary)
{
    constexpr std::string_view OPERATION = "Water::update_boundary";
    (void)m_state->boundary_record(OPERATION, boundary);
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world(OPERATION);
    WaterBoundaryDescription* found = m_state->boundaries.find(handle);
    if (found == nullptr)
    {
        throw_unknown(OPERATION, "boundary", m_state->description.debug_name);
    }
    *found = boundary;
    m_state->layout_edited = true;
}

void
GpuWater::remove_boundary(WaterBoundaryHandle handle)
{
    constexpr std::string_view OPERATION = "Water::remove_boundary";
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world(OPERATION);
    if (m_state->boundaries.find(handle) == nullptr)
    {
        throw_unknown(OPERATION, "boundary", m_state->description.debug_name);
    }
    m_state->boundaries.remove(handle);
    m_state->layout_edited = true;
}

void
GpuWater::set_coupling(const WaterCoupling& coupling)
{
    constexpr std::string_view OPERATION = "Water::set_coupling";
    throw_problems(OPERATION, coupling_problems(coupling), "give a positive density, and scales that are finite and not negative");
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world(OPERATION);
    m_state->asked_coupling = coupling;
}

auto
GpuWater::coupling() const -> WaterCoupling
{
    const std::scoped_lock lock{m_state->mutex};
    return m_state->asked_coupling;
}

void
GpuWater::set_viewers(std::span<const WaterViewer> viewers)
{
    constexpr std::string_view OPERATION = "Water::set_viewers";
    std::vector<std::string> problems;
    for (const WaterViewer& viewer : viewers)
    {
        if (!std::isfinite(viewer.position.x) || !std::isfinite(viewer.position.z) || !std::isfinite(viewer.radius) || viewer.radius <= 0.0F)
        {
            problems.push_back(std::format("a viewer at ({}, {}) with the finest cells within {} m", viewer.position.x, viewer.position.z, viewer.radius));
        }
        if (viewer.level > m_state->description.coarsest_level)
        {
            problems.push_back(std::format("a viewer with cells of level {}, the coarsest level being {}", viewer.level, m_state->description.coarsest_level));
        }
    }
    throw_problems(OPERATION, problems, "give finite places, positive radii and levels the water has");
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world(OPERATION);
    m_state->asked_viewers.assign(viewers.begin(), viewers.end());
}

auto
GpuWater::statistics() const -> WaterStatistics
{
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world("Water::statistics");
    return m_state->published;
}

auto
GpuWater::bodies() const -> std::vector<WaterBodyState>
{
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world("Water::bodies");
    return m_state->published_bodies;
}

auto
GpuWater::read_tiles() -> std::vector<WaterTileContents>
{
    State& state = *m_state;
    const std::scoped_lock lock{state.mutex};
    state.require_world("Water::read_tiles");
    std::vector<WaterTileContents> contents;
    if (state.steps == 0)
    {
        return contents;
    }

    // The state and the fields of the slots in use, copied into a buffer of their own.
    const std::uint64_t state_bytes = state.slot_count() * STATE_TILE_BYTES;
    const std::uint64_t field_bytes = state.slot_count() * FIELD_TILE_BYTES;
    std::vector<std::unique_ptr<Buffer>> none;
    HostBuffer copied{"GPU physics: water tiles read back", MemoryLocation::HOST_READBACK, BufferUsage::TRANSFER_DESTINATION};
    copied.reserve(*state.device, state_bytes + field_bytes, none);
    state.between_steps([&](ComputeRecorder& recorder) {
        recorder.barrier({.memory_barriers = std::span{&COMPUTE_TO_TRANSFER, 1}});
        const std::array state_region{BufferCopyRegion{.size = state_bytes}};
        recorder.copy_buffer(state.states[state.start]->handle(), copied.buffer().handle(), state_region);
        const std::array field_region{BufferCopyRegion{.destination_offset = state_bytes, .size = field_bytes}};
        recorder.copy_buffer(state.fields->handle(), copied.buffer().handle(), field_region);
        recorder.barrier({.memory_barriers = std::span{&TRANSFER_TO_HOST, 1}});
    });
    copied.buffer().invalidate_mapped_range();

    // Each active tile's own cells (no ghosts: none of those beyond the domain's edge either), plane by plane.
    const std::span<const std::byte> bytes = copied.bytes();
    const auto plane = [&bytes](std::uint64_t first) {
        std::vector<float> values(std::size_t{WATER_TILE_CELLS} * WATER_TILE_CELLS);
        for (std::uint32_t z = 0; z < WATER_TILE_CELLS; ++z)
        {
            const std::uint64_t row = first + ((z + WATER_HALO_CELLS) * TILE_ROW + WATER_HALO_CELLS) * sizeof(float);
            std::memcpy(values.data() + std::size_t{z} * WATER_TILE_CELLS, bytes.data() + row, WATER_TILE_CELLS * sizeof(float));
        }
        return values;
    };
    const auto open_to = [](const std::vector<float>& shares, std::uint32_t shift) {
        return shares | std::views::transform([shift](float word) { return static_cast<float>((std::bit_cast<std::uint32_t>(word) >> shift) & 0xFFFFU) / 65535.0F; }) |
               std::ranges::to<std::vector>();
    };
    for (const std::uint32_t slot : state.tree.active())
    {
        const TilePlace& place = state.tree.tile(slot).place;
        const std::array<std::uint32_t, 2> cells = state.tree.cells(place);
        const float cell_size = state.cell_size(place.level);
        const std::uint64_t first = slot * STATE_TILE_BYTES;
        const std::uint64_t first_field = state_bytes + slot * FIELD_TILE_BYTES;
        const std::vector<float> shares = plane(first_field + 3 * PLANE_BYTES);
        const auto water_plane = [&plane, &cells](std::uint64_t from) {
            std::vector<float> values = plane(from);
            for (std::uint32_t cell = 0; cell < values.size(); ++cell)
            {
                values[cell] = cell % WATER_TILE_CELLS < cells[0] && cell / WATER_TILE_CELLS < cells[1] ? values[cell] : 0.0F;
            }
            return values;
        };
        contents.push_back({.level = place.level,
                            .minimum_x = state.description.domain.minimum_x + static_cast<float>(place.x * WATER_TILE_CELLS) * cell_size,
                            .minimum_z = state.description.domain.minimum_z + static_cast<float>(place.z * WATER_TILE_CELLS) * cell_size,
                            .cell_size = cell_size,
                            .cells_x = cells[0],
                            .cells_z = cells[1],
                            .still = state.tree.tile(slot).still,
                            .beds = plane(first_field),
                            .floors = plane(first_field + PLANE_BYTES),
                            .displacements = plane(first_field + 2 * PLANE_BYTES),
                            .open_x = open_to(shares, 0),
                            .open_z = open_to(shares, 16),
                            .depths = water_plane(first),
                            .momenta_x = water_plane(first + PLANE_BYTES),
                            .momenta_z = water_plane(first + 2 * PLANE_BYTES)});
    }
    return contents;
}

void
GpuWater::set_rendering(bool enabled)
{
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world("Water::set_rendering");
    m_state->views.set_rendering(enabled);
}

auto
GpuWater::render_data() const -> WaterRenderData
{
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world("Water::render_data");
    return m_state->views.render_data();
}

void
GpuWater::set_debug_enabled(bool enabled)
{
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world("Water::set_debug_enabled");
    m_state->views.set_debug_enabled(enabled);
}

void
GpuWater::set_debug_view(WaterDebugView views,
                         bool shown)
{
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world("Water::set_debug_view");
    m_state->views.set_debug_view(views, shown);
}

auto
GpuWater::debug_views() const -> WaterDebugView
{
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world("Water::debug_views");
    return m_state->views.debug_views();
}

auto
GpuWater::debug_data() const -> WaterDebugData
{
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world("Water::debug_data");
    return m_state->views.debug_data();
}

auto
GpuWater::debug_lines() const -> DebugLines
{
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world("Water::debug_lines");
    return m_state->views.debug_lines();
}

void
GpuWater::set_query_batch(const WaterQueryBatchDescription& batch)
{
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world("Water::set_query_batch");
    m_state->views.set_query_batch(batch);
}

auto
GpuWater::request_samples(std::span<const WaterPoint> points) -> WaterSampleTicket
{
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world("Water::request_samples");
    return m_state->views.request_samples(points);
}

auto
GpuWater::samples(WaterSampleTicket ticket) -> std::optional<std::vector<WaterSample>>
{
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world("Water::samples");
    return m_state->views.take_samples(ticket);
}

void
GpuWater::release() noexcept
{
    m_state->released.store(true, std::memory_order_release);
}

auto
GpuWater::released() const noexcept -> bool
{
    return m_state->released.load(std::memory_order_acquire);
}

void
GpuWater::detach() noexcept
{
    // Everything of the device goes now (the world is being destroyed, its last submission done).
    State& state = *m_state;
    const std::scoped_lock lock{state.mutex};
    state.gone = true;
    state.between_steps = {};
    for (std::unique_ptr<Buffer>* buffer :
         {&state.states[0], &state.states[1], &state.states[2], &state.fields, &state.marks, &state.tile_headers, &state.tile_lists, &state.commands, &state.seams,
          &state.summaries, &state.pushes})
    {
        buffer->reset();
    }
    state.bathymetries = GpuArray{{}, sizeof(GpuBathymetry)};
    state.heights = GpuArray{{}, sizeof(float)};
    state.region_records = GpuArray{{}, sizeof(GpuWaterRegion)};
    state.region_points = GpuArray{{}, sizeof(WaterPoint)};
    state.boundary_records = GpuArray{{}, sizeof(GpuWaterBoundary)};
    state.piece_states = GpuArray{{}, PIECE_STATE_BYTES};
    state.body_results = GpuArray{{}, sizeof(GpuWaterBodyResult)};
    state.body_cells = GpuArray{{}, 4 * sizeof(float)};
    for (HostBuffer* buffer : {&state.parameters, &state.corners, &state.obstacle_records, &state.obstacle_lists, &state.body_records, &state.piece_records,
                               &state.body_lists, &state.tile_map, &state.body_readback, &state.upload, &state.readback})
    {
        *buffer = HostBuffer{{}, MemoryLocation::HOST_UPLOAD, BufferUsage::STORAGE};
    }
    for (std::shared_ptr<ComputePipeline>* pipeline :
         {&state.tiles_pass, &state.marks_pass, &state.obstacles_pass, &state.ghosts_pass, &state.seams_pass, &state.update_pass, &state.summaries_pass,
          &state.couple_pass, &state.body_cells_pass, &state.bodies_pass, &state.pressure_pass})
    {
        pipeline->reset();
    }
    state.modules.clear();
    state.views.release();
    state.device = nullptr;
}

void
GpuWater::set_timer(profiler::GpuTimer* timer) noexcept
{
    m_state->passes.set(timer);
    m_state->views.set_timer(timer);
}

void
GpuWater::begin_step(float substep_seconds,
                     std::uint32_t substeps,
                     float gravity,
                     const WaterSurroundings& around)
{
    State& state = *m_state;
    state.gravity = std::max(gravity, 0.0F);
    {
        const std::scoped_lock lock{state.mutex};
        state.step_edits.append_range(std::move(state.edits) | std::views::as_rvalue);
        state.edits.clear();
        state.coupling = state.asked_coupling;
        state.viewers.assign(state.asked_viewers.begin(), state.asked_viewers.end());
        if (state.layout_edited)
        {
            state.take_layout();
        }
        state.views.begin_step();
    }
    {
        PROFILE_SCOPE("GPU XPBD: water: lay the bathymetries");
        state.lay_bathymetries();
    }
    state.shape_tables = around.shape_tables;
    const float step_seconds = substep_seconds * static_cast<float>(substeps);
    state.plan_tiles(around.triggers, around.obstacles, step_seconds);
    state.plan_obstacles();
    state.plan_bodies(around, step_seconds);
    {
        PROFILE_SCOPE("GPU XPBD: water: plan the still tiles");
        state.plan_stillness(step_seconds);
    }
    if (state.views.wants_surroundings())
    {
        state.show_surroundings(around);
    }
    state.last_step_seconds = step_seconds;
    state.substep_seconds = substep_seconds;
    state.replays = 0;
    state.updates = state.planned_updates(state.rate);
}

auto
GpuWater::wakes() const noexcept -> std::span<const std::uint32_t>
{
    return m_state->wakes;
}

auto
GpuWater::coupled_bodies() const -> std::vector<std::uint32_t>
{
    return m_state->loads | std::views::transform(&BodyLoad::slot) | std::ranges::to<std::vector>();
}

void
GpuWater::record_begin(ComputeRecorder& recorder,
                       bool replay,
                       std::vector<std::unique_ptr<Buffer>>& retired)
{
    State& state = *m_state;
    state.source = state.start;
    state.target = (state.start + 1) % 3;
    state.recorded_updates = 0;
    recorder.barrier({.memory_barriers = std::span{&BEFORE_PASSES, 1}});
    if (!replay)
    {
        PROFILE_GPU_SCOPE("water uploads", recorder, state.passes);
        state.record_uploads(recorder, retired);
    }
    state.write_parameters();
    if (state.slot_count() > 0)
    {
        recorder.fill_buffer(state.summaries->handle(), 0, std::uint64_t{state.slot_count()} * sizeof(GpuWaterSummary), 0);
    }
    recorder.barrier({.memory_barriers = std::span{&BEFORE_PASSES, 1}});
    if (!replay)
    {
        state.record_edits(recorder);
        state.tiles_changed = false;
        state.stillness_changed = false;
    }
    state.record_bodies(recorder, true);
    if (!replay)
    {
        state.record_openings(recorder);
    }
}

void
GpuWater::record_substep(ComputeRecorder& recorder,
                         bool first)
{
    State& state = *m_state;
    const auto tiles = static_cast<std::uint32_t>(state.moving.size());
    if (!first)
    {
        state.record_bodies(recorder, false);
    }
    for (std::uint32_t update = 0; update < state.updates && tiles > 0; ++update)
    {
        {
            PROFILE_GPU_SCOPE("water_ghosts", recorder, state.passes);
            WaterPush ghosts = state.push(0);
            ghosts.list = state.tile_lists->bindless_index().value();
            ghosts.first = state.moving_after();
            record_pass(recorder, *state.ghosts_pass, ghosts, tiles);
        }
        if (!state.seam_edges.empty())
        {
            PROFILE_GPU_SCOPE("water_seams", recorder, state.passes);
            WaterPush edges = state.push(0);
            edges.list = state.tile_lists->bindless_index().value();
            edges.first = state.active_count() + state.seams_after;
            record_pass(recorder, *state.seams_pass, edges, static_cast<std::uint32_t>(state.seam_edges.size()));
        }
        {
            PROFILE_GPU_SCOPE("water_update", recorder, state.passes);
            WaterPush update_push = state.push(state.recorded_updates == 0 ? 0U : 1U);
            update_push.list = state.tile_lists->bindless_index().value();
            update_push.first = state.moving_after();
            record_pass(recorder, *state.update_pass, update_push, 4 * tiles);
        }
        // The next update reads what this one wrote, and writes the third state.
        const std::uint32_t written = state.target;
        state.target = 3 - state.start - written;
        state.source = written;
        ++state.recorded_updates;
    }
}

void
GpuWater::record_end(ComputeRecorder& recorder,
                     std::vector<std::unique_ptr<Buffer>>& retired)
{
    State& state = *m_state;
    const std::uint32_t tiles = state.active_count();
    if (tiles > 0)
    {
        PROFILE_GPU_SCOPE("water_summaries", recorder, state.passes);
        record_pass(recorder, *state.summaries_pass, state.push(0), tiles);
    }
    const WaterViewInputs shown{.parameters = state.parameters.index(),
                                .state = state.states[state.source]->bindless_index().value(),
                                .last_read = state.states[state.last_read()]->bindless_index().value(),
                                .active_tiles = state.tile_lists->bindless_index().value(),
                                .tile_count = tiles,
                                .seam_edges = static_cast<std::uint32_t>(state.seam_edges.size()),
                                .maximum_speed = state.statistics.maximum_speed,
                                .update_seconds = state.update_seconds()};
    const auto check_seams = [&state, &recorder, &shown](const WaterSeamCheck& check) {
        PROFILE_GPU_SCOPE("water_seams (check)", recorder, state.passes);
        WaterPush edges = state.push(1);
        edges.source = shown.last_read;
        edges.target = check.lines;
        edges.list = shown.active_tiles;
        edges.first = shown.tile_count + state.seams_after;
        edges.count = check.first_vertex;
        edges.commands = check.results;
        record_pass(recorder, *state.seams_pass, edges, shown.seam_edges);
    };
    state.views.record(recorder, shown, check_seams, retired);
    recorder.barrier({.memory_barriers = std::span{&COMPUTE_TO_TRANSFER, 1}});
    state.views.record_copies(recorder);
    if (tiles > 0)
    {
        const std::array regions{BufferCopyRegion{.size = std::uint64_t{state.slot_count()} * sizeof(GpuWaterSummary)}};
        recorder.copy_buffer(state.summaries->handle(), state.readback.buffer().handle(), regions);
    }
    if (!state.body_data.empty())
    {
        const std::array results{BufferCopyRegion{.size = state.body_data.size() * sizeof(GpuWaterBodyResult)}};
        recorder.copy_buffer(state.body_results.buffer().handle(), state.body_readback.buffer().handle(), results);
    }
    recorder.barrier({.memory_barriers = std::span{&TRANSFER_TO_HOST, 1}});
}

auto
GpuWater::accept_step() -> bool
{
    State& state = *m_state;
    state.read.resize(state.slot_count());
    state.readback.buffer().invalidate_mapped_range();
    std::memcpy(state.read.data(), state.readback.bytes().data(), state.read.size() * sizeof(GpuWaterSummary));

    state.body_read.resize(state.body_data.size());
    if (!state.body_read.empty())
    {
        state.body_readback.buffer().invalidate_mapped_range();
        std::memcpy(state.body_read.data(), state.body_readback.bytes().data(), state.body_read.size() * sizeof(GpuWaterBodyResult));
    }

    // The tiles' figures together, and the bodies'.
    WaterStatistics figures{.step = state.steps + 1,
                            .active_tiles = state.active_count(),
                            .still_tiles = state.active_count() - static_cast<std::uint32_t>(state.moving.size()),
                            .minimum_surface = std::numeric_limits<float>::infinity(),
                            .maximum_surface = -std::numeric_limits<float>::infinity(),
                            .updates_per_substep = state.updates,
                            .update_seconds = state.update_seconds(),
                            .replays = state.replays,
                            .activated_tiles = state.tree.changes().activated,
                            .split_tiles = state.tree.changes().split,
                            .joined_tiles = state.tree.changes().joined,
                            .dropped_tiles = state.tree.changes().dropped,
                            .dropped_volume = state.dropped_volume,
                            .refused_tiles = state.tree.changes().refused,
                            .obstacles = state.obstacles_met,
                            .obstacle_tiles = state.obstacle_tiles};
    float first_rate = 0.0F;
    float maximum_rate = 0.0F;
    float still_rate = 0.0F;
    bool finite_rates = true;
    for (const std::uint32_t slot : state.tree.active())
    {
        const GpuWaterSummary& summary = state.read[slot];
        const PooledTile& tile = state.tree.tile(slot);
        still_rate = tile.still ? std::max(still_rate, tile.rate) : still_rate;
        const std::uint32_t level = tile.place.level;
        const double cell_size = state.cell_size(level);
        ++figures.level_tiles[level];
        figures.wet_cells += summary.wet_cells;
        figures.volume += static_cast<double>(summary.depth_sum) * cell_size * cell_size;
        for (const float exchanged : summary.exchanged)
        {
            figures.boundary_volume += static_cast<double>(exchanged) * cell_size * cell_size;
        }
        figures.clamped_cells += summary.clamped_cells;
        figures.non_finite_cells += summary.non_finite_cells;
        if (summary.wet_cells > 0)
        {
            figures.minimum_surface = std::min(figures.minimum_surface, summary.minimum_surface);
            figures.maximum_surface = std::max(figures.maximum_surface, summary.maximum_surface);
            figures.maximum_speed = std::max(figures.maximum_speed, summary.maximum_speed);
        }
        first_rate = std::isfinite(summary.first_rate) ? std::max(first_rate, summary.first_rate) : std::numeric_limits<float>::infinity();
        finite_rates = finite_rates && std::isfinite(summary.maximum_rate);
        maximum_rate = std::isfinite(summary.maximum_rate) ? std::max(maximum_rate, summary.maximum_rate) : maximum_rate;
    }
    for (const GpuWaterBodyResult& body : state.body_read)
    {
        figures.bodies += body.volume > 0.0F ? 1U : 0U;
        figures.displaced_volume += static_cast<double>(body.volume);
    }
    if (figures.wet_cells == 0)
    {
        figures.minimum_surface = 0.0F;
        figures.maximum_surface = 0.0F;
    }
    const auto fail = [&state](std::string_view problem, std::string_view suggestion) {
        throw PhysicsError({.backend = PhysicsBackendKind::GPU_XPBD,
                            .operation = "PhysicsWorld::step",
                            .problem = std::format("water '{}': {}", state.description.debug_name, problem),
                            .suggestion = std::string{suggestion}});
    };
    if (!std::isfinite(first_rate))
    {
        fail("its state at the step's start is not finite", "fill it again, or make a new one");
    }

    // Short enough updates: no wave crossed more of a cell than it may. (An attempt that went wrong may have measured
    // anything after its first update: the first one's speeds, doubled, then count.)
    figures.cfl = finite_rates ? maximum_rate * state.update_seconds() : std::numeric_limits<float>::infinity();
    if (figures.cfl <= WATER_MAXIMUM_CFL && figures.non_finite_cells == 0)
    {
        state.rate = std::max(maximum_rate, still_rate); // (what is still may be woken)
        figures.volume_change = figures.volume - state.volume;
        state.statistics = figures;
        return true;
    }
    if (state.updates == WATER_MAXIMUM_UPDATES)
    {
        fail(std::format("{} updates of {} s a substep are too long for it (CFL number {:.2f}, at most {})", state.updates, state.update_seconds(), figures.cfl,
                         WATER_MAXIMUM_CFL),
             "use larger cells, more substeps (SolverDescription::sub_steps) or a lower maximum speed");
    }
    const std::uint32_t needed = state.planned_updates(finite_rates ? maximum_rate : 2.0F * first_rate);
    state.updates = std::min(std::max(needed, 2 * state.updates), WATER_MAXIMUM_UPDATES);
    ++state.replays;
    return false;
}

void
GpuWater::complete_step()
{
    State& state = *m_state;
    state.start = state.source;
    state.volume = state.statistics.volume;

    // What the water does to the bodies: for those that sleep, and for the application.
    state.loads.clear();
    std::vector<WaterBodyState> bodies;
    for (std::size_t index = 0; index < state.body_read.size(); ++index)
    {
        const GpuWaterBodyResult& result = state.body_read[index];
        state.loads.push_back({.slot = state.body_data[index].slot, .body = state.body_handles[index], .force = result.force, .torque = result.torque});
        if (result.volume > 0.0F)
        {
            bodies.push_back({.body = state.body_handles[index],
                              .submerged_volume = result.volume,
                              .submerged_share = result.share,
                              .surface = result.surface,
                              .water_velocity = result.velocity,
                              .force = result.force,
                              .torque = result.torque,
                              .added_mass = result.added_mass});
        }
    }

    // What the views show of it.
    const bool shown = state.views.wants_scene();
    const std::vector<WaterViewTile> tiles = shown ? state.view_tiles() : std::vector<WaterViewTile>{};
    const std::span<const std::uint32_t> active = state.tree.active();
    WaterViewScene scene{.tiles = tiles,
                         .bodies = bodies,
                         .influence = static_cast<float>(state.description.influence_cells) * state.description.finest_cell_size,
                         .step_seconds = state.last_step_seconds,
                         .gravity = state.gravity,
                         .density = state.coupling.density,
                         .tile_at = [&state, active](WaterPoint at) {
                             auto found = static_cast<std::uint32_t>(active.size());
                             state.visit_tiles(at, at, [&](std::uint32_t slot) { found = static_cast<std::uint32_t>(std::ranges::lower_bound(active, slot) - active.begin()); });
                             return found;
                         }};
    const std::scoped_lock lock{state.mutex};
    const std::vector<WaterRegionDescription> regions = shown ? state.regions.descriptions() : std::vector<WaterRegionDescription>{};
    const std::vector<WaterBoundaryDescription> boundaries = shown ? state.boundaries.descriptions() : std::vector<WaterBoundaryDescription>{};
    scene.regions = regions;
    scene.boundaries = boundaries;
    state.views.complete_step(state.statistics, scene);
    state.steps = state.statistics.step;
    state.published = state.statistics;
    state.published_bodies = std::move(bodies);
}

// ===================================================================================================== Water

Water::Water(std::shared_ptr<GpuWater> water) noexcept
    : m_water{std::move(water)}
{
}

Water::~Water()
{
    if (m_water != nullptr)
    {
        m_water->release();
    }
}

auto
Water::description() const noexcept -> const WaterDescription&
{
    return m_water->description();
}

auto
Water::domain() const noexcept -> WaterDomain
{
    return m_water->domain();
}

auto
Water::add_region(const WaterRegionDescription& region) -> WaterRegionHandle
{
    return m_water->add_region(region);
}

void
Water::update_region(WaterRegionHandle handle,
                     const WaterRegionDescription& region)
{
    m_water->update_region(handle, region);
}

void
Water::remove_region(WaterRegionHandle handle)
{
    m_water->remove_region(handle);
}

auto
Water::add_boundary(const WaterBoundaryDescription& boundary) -> WaterBoundaryHandle
{
    return m_water->add_boundary(boundary);
}

void
Water::update_boundary(WaterBoundaryHandle handle,
                       const WaterBoundaryDescription& boundary)
{
    m_water->update_boundary(handle, boundary);
}

void
Water::remove_boundary(WaterBoundaryHandle handle)
{
    m_water->remove_boundary(handle);
}

void
Water::set_coupling(const WaterCoupling& coupling)
{
    m_water->set_coupling(coupling);
}

auto
Water::coupling() const -> WaterCoupling
{
    return m_water->coupling();
}

void
Water::set_viewers(std::span<const WaterViewer> viewers)
{
    m_water->set_viewers(viewers);
}

void
Water::set_bathymetry(const Bathymetry& bathymetry)
{
    m_water->set_bathymetry(bathymetry);
}

void
Water::fill(const WaterFillDescription& fill)
{
    m_water->fill(fill);
}

auto
Water::statistics() const -> WaterStatistics
{
    return m_water->statistics();
}

auto
Water::bodies() const -> std::vector<WaterBodyState>
{
    return m_water->bodies();
}

auto
Water::read_tiles() const -> std::vector<WaterTileContents>
{
    return m_water->read_tiles();
}

void
Water::set_rendering(bool enabled)
{
    m_water->set_rendering(enabled);
}

auto
Water::render_data() const -> WaterRenderData
{
    return m_water->render_data();
}

void
Water::set_debug_enabled(bool enabled)
{
    m_water->set_debug_enabled(enabled);
}

void
Water::set_debug_view(WaterDebugView views,
                      bool shown)
{
    m_water->set_debug_view(views, shown);
}

auto
Water::debug_views() const -> WaterDebugView
{
    return m_water->debug_views();
}

auto
Water::debug_data() const -> WaterDebugData
{
    return m_water->debug_data();
}

auto
Water::debug_lines() const -> DebugLines
{
    return m_water->debug_lines();
}

void
Water::set_query_batch(const WaterQueryBatchDescription& batch)
{
    m_water->set_query_batch(batch);
}

auto
Water::request_samples(std::span<const WaterPoint> points) -> WaterSampleTicket
{
    return m_water->request_samples(points);
}

auto
Water::samples(WaterSampleTicket ticket) -> std::optional<std::vector<WaterSample>>
{
    return m_water->samples(ticket);
}

} // namespace gfx::physics::gpu_xpbd
