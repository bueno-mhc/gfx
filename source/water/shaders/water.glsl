// What the water's passes share (docs/water-design.md): the constants of gfx.water.enums, the layouts of solver.cpp,
// the tile pool's arrays, the velocity of shallow water. A tile holds TILE_CELLS x TILE_CELLS cells and HALO_CELLS ghost
// cells around them: TILE_VALUES values per plane, row by row (a row along x, rows along z). A tile at the domain's high
// edges may hold fewer cells of the domain (WaterTile.cells_x, cells_z): its other cells are outside, the two beside the edge
// its ghost cells (which an update leaves dry, but none comes to a tile that is still: whoever counts water asks in_domain()).
#ifndef WATER_GLSL
#define WATER_GLSL

#ifndef GPU_LOCAL_SIZE
#define GPU_LOCAL_SIZE 256
#endif
#include "gpu_common.glsl"

// ===================================================================================================== constants
layout(constant_id = 73) const uint TILE_CELLS = 32U;   // WATER_TILE_CELLS
layout(constant_id = 74) const uint HALO_CELLS = 2U;    // WATER_HALO_CELLS
layout(constant_id = 75) const float BED_QUANTUM = 1.0; // WATER_BED_QUANTUM

const uint ROW_VALUES = TILE_CELLS + 2U * HALO_CELLS; // values of a row of a plane
const uint TILE_VALUES = ROW_VALUES * ROW_VALUES;     // values of a plane
const uint INTERIOR_CELLS = TILE_CELLS * TILE_CELLS;  // a tile's own cells

// Planes of a state buffer (the water: four per tile).
const uint DEPTH = 0U;
const uint MOMENTUM_X = 1U;
const uint MOMENTUM_Z = 2U;
const uint DEPTH_REST = 3U; // what rounding kept from the depth so far (it comes with the next change: no water is lost)
const uint STATE_PLANES = 4U;

// Planes of the fields buffer (what the water flows over: four per tile).
const uint BED = 0U;          // the bathymetry
const uint SOLID_BED = 1U;    // the bed raised by the obstacles standing on it
const uint DISPLACEMENT = 2U; // the submerged thickness of the bodies
const uint OPEN_SHARE = 3U;   // a word: the shares of the width open to water running along x (low half) and along z
const uint FIELD_PLANES = 4U;

// Planes of the pushes buffer (what the bodies in a cell give its water: three per tile): per second and square meter, the
// depth that takes their velocities, times those along x and z, and alone.
const uint TAKEN_X = 0U;
const uint TAKEN_Z = 1U;
const uint TAKING_RATE = 2U;
const uint PUSH_PLANES = 3U;

// A half of OPEN_SHARE: an open cell; what a share this small is (closed).
const uint CELL_OPEN = 0xFFFFU;
const float CLOSED_SHARE = 0.001;

// Planes of the marks buffer (what regions and boundaries make of the cells: four per tile).
const uint MARK = 0U;          // a word: region (bits 0-7), boundary + 1 (8-15), weir + 1 of the face toward +x (16-23), +z (24-31)
const uint TARGET_X = 1U;      // the velocity a river's flow map gives
const uint TARGET_Z = 2U;
const uint BOUNDARY_SHARE = 3U; // what the cell's boundary does there (see BOUNDARY_HELD)
const uint MARK_PLANES = 4U;

// A cell's BOUNDARY_SHARE: an inflow's share of the discharge; BOUNDARY_HELD on the cells a boundary inside the domain
// crosses; else a sponge's strength over the waves' speed (1/m).
const float BOUNDARY_HELD = -1.0;

// Sides of a tile, and what lies beyond each (WaterTile.sides: 4 bits per half of a side, the half at the lower place
// first).
const uint SIDE_LOW_X = 0U;
const uint SIDE_HIGH_X = 1U;
const uint SIDE_LOW_Z = 2U;
const uint SIDE_HIGH_Z = 3U;
const uint BEYOND_WALL = 0U;       // the domain's edge (open where a boundary lies on it)
const uint BEYOND_SAME_LEVEL = 1U;
const uint BEYOND_COARSER = 2U;    // a tile one level coarser
const uint BEYOND_FINER = 3U;      // a tile one level finer
const uint BEYOND_INACTIVE = 4U;   // no tile, or one further than a level: no water passes

// WaterTile.flags.
const uint TILE_HAS_BOUNDARY = 1U; // a boundary (or its sponge) may reach the tile
const uint TILE_STILL = 2U;        // the tile is not simulated

// WaterBoundaryKind.
const uint INFLOW_DISCHARGE = 0U;
const uint INFLOW_LEVEL = 1U;
const uint OUTFLOW_LEVEL = 2U;
const uint OUTFLOW_FREE = 3U;
const uint WEIR = 4U;

// WaterRegionMode.
const uint LAKE = 0U;
const uint RIVER = 1U;

// Words of a tile's summary (GpuWaterSummary).
const uint SUMMARY_WORDS = 16U;
const uint SUMMARY_WET_CELLS = 0U;
const uint SUMMARY_NON_FINITE_CELLS = 1U;
const uint SUMMARY_MINIMUM_SURFACE = 2U;
const uint SUMMARY_MAXIMUM_SURFACE = 3U;
const uint SUMMARY_DEPTH_SUM = 4U;
const uint SUMMARY_MAXIMUM_SPEED = 5U;
const uint SUMMARY_FIRST_RATE = 6U;
const uint SUMMARY_MAXIMUM_RATE = 7U;
const uint SUMMARY_CLAMPED_CELLS = 8U;
const uint SUMMARY_EXCHANGED = 9U; // four words: the depth the boundaries gave each quarter's cells
const uint SUMMARY_FRONTS = 13U;   // bit 2 side + half: water running toward that half of that edge
const uint SUMMARY_FLOWING_CELLS = 14U;
const uint SUMMARY_OPEN_SURFACE = 15U; // the highest surface of the cells nothing raises

// Cells beside an edge in which water counts as running toward it (WATER_FRONT_CELLS).
layout(constant_id = 76) const uint FRONT_CELLS = 4U;

// Words of a tile's seam fluxes (what passes its edges beside coarser tiles, per face of theirs): four sides, half a side
// of faces, four values.
const uint SEAM_FACES = TILE_CELLS / 2U;
const uint SEAM_TILE_WORDS = 4U * SEAM_FACES * 4U;

// ===================================================================================================== layouts
// GpuWaterParameters in solver.cpp.
struct WaterParameters
{
    float minimum_x;        // the domain's minimum x and z
    float minimum_z;
    float finest_cell_size; // of level 0
    float gravity;          // downward, positive
    float update_seconds;   // a water update
    float dry_depth;        // shallower cells are dry
    float maximum_speed;    // faster water is slowed to it
    float default_bed;      // where no bathymetry covers
    uint flux;              // WaterFlux
    uint finest_cells_x;    // the domain in cells of level 0
    uint finest_cells_z;
    uint active_count;      // active tiles
    uint region_count;      // regions (the first: the description's parameters, everywhere)
    uint boundary_count;
    uint tiles;             // bindless indices: the tiles' headers (by slot),
    uint active_tiles;      // the active slots,
    uint fields;            // the fields,
    uint marks;             // the marks,
    uint summaries;         // the summaries,
    uint bathymetries;      // the bathymetries' records,
    uint heights;           // and heights,
    uint regions;           // the regions' records,
    uint points;            // their corners and flow velocities,
    uint boundaries;        // the boundaries' records,
    uint seams;             // the seams' fluxes,
    uint obstacles;         // the obstacles' records,
    uint obstacle_lists;    // those over each tile,
    uint shape_tables;      // the shape table
    float obstacle_clearance;   // an underside no higher than this above the bed stands on it
    float minimum_open_share;   // what posts leave open at least, short of closing a cell
    uint coarsest_level;
    uint pushes;            // what the bodies give the water of the cells,
    uint bodies;            // their records,
    uint pieces;            // their convex pieces',
    uint piece_states;      // what the substep finds of those,
    uint body_results;      // and of the bodies;
    uint body_lists;        // the pieces over each tile: their count by slot, then the commands, then the entries
    uint tile_map;          // the tiles by level and place
    uint tile_map_mask;     // (its entries less one)
    float density;          // kg/m^3
    float buoyancy;         // scales it
    float slow_drag_speed;  // a body's drag falls no more below it
    float bob_damping;      // of a floating body's bobbing, of the critical
    uint body_cells;        // the pieces' shares of the cells (water_body_cells.comp),
    uint body_entries;      // and the first word of the entries in the bodies' lists
    uint body_centers;      // the bodies' arrays (WaterBodyArrays), an element a body:
    uint body_orientations;
    uint body_linear_velocities;
    uint body_angular_velocities;
    uint body_inverse_inertias;
    uint body_forces;       // what acts on them besides the water,
    uint body_torques;
    uint water_forces;      // and what the water does to them
    uint water_torques;
    float substep_seconds;  // of the bodies
    float body_gravity_x;   // their gravity
    float body_gravity_y;
    float body_gravity_z;
};

// GpuWaterTile in solver.cpp.
struct WaterTile
{
    uint x;            // the tile's place among those of its level
    uint z;
    uint level;        // its cells: finest_cell_size * 2^level
    uint sides;        // what lies beyond each half of each side (4 bits each)
    uint neighbors[8]; // their slots
    uint cells_x;      // its cells inside the domain, from its low corner
    uint cells_z;
    uint flags;
    uint still_beyond; // bit 2 side + half: one of the two tiles there is still, the other not
};

// GpuWaterRegion in solver.cpp.
struct WaterRegion
{
    uint mode;             // WaterRegionMode
    float manning;         // the bed's roughness
    float wind_x;          // wind stress over the density
    float wind_z;
    float form_drag;       // the posts' drag coefficient
    float relaxation_rate; // a river's pull toward its target velocity, per second
    uint first_corner;     // its polygon among the points (none: everywhere)
    uint corner_count;
    float flow_minimum_x;  // its flow map: a grid of velocities
    float flow_minimum_z;
    float flow_spacing;
    uint flow_count_x;     // 0: none
    uint flow_count_z;
    uint first_velocity;   // among the points
    float ripple_fade;     // how its ripples fade (0: they do not)
    uint reserved;
};

// GpuWaterBoundary in solver.cpp.
struct WaterBoundary
{
    uint kind;            // WaterBoundaryKind
    uint edge;            // 0: inside the domain; else the side it lies on + 1
    float first_x;        // its segment (moved just inside the domain when on its edge)
    float first_z;
    float second_x;
    float second_z;
    float level;          // the surface's height (a weir's: its crest's)
    float discharge;      // m^3/s (a weir: its coefficient, less what the steps of its faces add to its length)
    float unit_discharge; // m^2/s: per meter of the segment
    float velocity_x;     // the inflow's velocity, when given; else the direction it runs in
    float velocity_z;
    uint velocity_given;
    float sponge_width;   // meters
    float inverse_length; // 1 / the segment's length
    uint reserved[2];
};

layout(set = 0, binding = 3, std430) readonly buffer GpuWaterParameterBuffer
{
    WaterParameters parameters;
} gpu_water_parameters[];

layout(set = 0, binding = 3, std430) readonly buffer GpuWaterTileBuffer
{
    WaterTile tiles[];
} gpu_water_tiles[];

layout(set = 0, binding = 3, std430) readonly buffer GpuWaterRegionBuffer
{
    WaterRegion regions[];
} gpu_water_regions[];

layout(set = 0, binding = 3, std430) readonly buffer GpuWaterBoundaryBuffer
{
    WaterBoundary boundaries[];
} gpu_water_boundaries[];

layout(set = 0, binding = 3, std430) readonly buffer GpuPointBuffer
{
    vec2 points[];
} gpu_points[];

layout(set = 0, binding = 3, std430) buffer GpuFloatBuffer
{
    float values[];
} gpu_floats[];

#ifdef WATER_VIEWS_PUSH // the passes that show the water (water_views.glsl): WaterViewPush in views.cpp
layout(push_constant) uniform Push
{
    uint parameters; // bindless index of the water's parameters
    uint state;      // of its state at the step's end,
    uint other;      // and of another: as the step began, or as its last update read it
    uint mode;
    uint list;       // of the active tiles' slots (the queries': of their requests)
    uint written;    // of what the pass writes,
    uint arguments;  // and of its second buffer
    uint count;
    uint first;
    float scale;
    float seconds;
    uint reserved;
} push;
#else
layout(push_constant) uniform Push
{
    uint parameters; // bindless index of the water's parameters
    uint source;     // of the state read
    uint target;     // of the state written
    uint mode;
    uint list;       // of a list of tiles or points,
    uint first;      // its first entry,
    uint count;      // and how many (points; or the bathymetries laid over the bed)
    float level;     // a fill's surface
    float velocity_x;
    float velocity_z;
    uint commands;   // of the first command in the bodies' lists
    uint accumulate; // whether the bodies' forces are added to another water's
} push;
#endif

#define WATER gpu_water_parameters[push.parameters].parameters

// ===================================================================================================== places

// A value's place in a plane (x and z count from the halo's corner).
uint value_index(uint x, uint z)
{
    return z * ROW_VALUES + x;
}

// The place of a tile's own cell (0 to INTERIOR_CELLS - 1) in a plane.
uint interior_index(uint cell)
{
    return value_index(cell % TILE_CELLS + HALO_CELLS, cell / TILE_CELLS + HALO_CELLS);
}

// Whether the tile beyond half a side is still and this one not, or the other way: nothing passes between them. (What the
// still one does not take must not leave the other: next to nothing.)
bool is_apart(WaterTile tile, uint side, uint side_half)
{
    return ((tile.still_beyond >> (2U * side + side_half)) & 1U) != 0U;
}

// Whether a tile's own cell is inside the domain.
bool in_domain(WaterTile tile, uint cell)
{
    return cell % TILE_CELLS < tile.cells_x && cell / TILE_CELLS < tile.cells_z;
}

uint state_word(uint slot, uint plane, uint value)
{
    return (slot * STATE_PLANES + plane) * TILE_VALUES + value;
}

uint field_word(uint slot, uint plane, uint value)
{
    return (slot * FIELD_PLANES + plane) * TILE_VALUES + value;
}

uint push_word(uint slot, uint plane, uint value)
{
    return (slot * PUSH_PLANES + plane) * TILE_VALUES + value;
}

uint mark_word(uint slot, uint plane, uint value)
{
    return (slot * MARK_PLANES + plane) * TILE_VALUES + value;
}

uint seam_word(uint slot, uint side, uint face)
{
    return slot * SEAM_TILE_WORDS + (side * SEAM_FACES + face) * 4U;
}

// What lies beyond a half of a side of a tile.
uint beyond_of(WaterTile tile, uint side, uint side_half)
{
    return (tile.sides >> (8U * side + 4U * side_half)) & 0xFU;
}

float cell_size_of(uint level)
{
    return WATER.finest_cell_size * float(1U << level);
}

// The center of a cell of a level (its place counted from the domain's corner; ghost cells beyond it).
vec2 center_of(ivec2 cell, float cell_size)
{
    precise const vec2 center = vec2(WATER.minimum_x, WATER.minimum_z) + (vec2(cell) + 0.5) * cell_size;
    return center;
}

// The cell of a level a ghost cell beyond the domain's edge mirrors (others: themselves).
int mirrored(int cell, int count)
{
    return cell < 0 ? -1 - cell : (cell >= count ? 2 * count - 1 - cell : cell);
}

// Whether a point is inside a polygon (count corners from points[first]; none: everywhere): crossings of a ray toward +x.
bool inside_polygon(vec2 point, uint list, uint first, uint count)
{
    if (count == 0U)
    {
        return true;
    }
    bool inside = false;
    for (uint index = 0U; index < count; ++index)
    {
        const vec2 from = gpu_points[list].points[first + index];
        const vec2 to = gpu_points[list].points[first + (index + 1U < count ? index + 1U : 0U)];
        if ((from.y > point.y) != (to.y > point.y) && point.x < from.x + (point.y - from.y) * (to.x - from.x) / (to.y - from.y))
        {
            inside = !inside;
        }
    }
    return inside;
}

// ===================================================================================================== water

// The share of a cell's width open to water running along x or along z (OPEN_SHARE): exactly 1 for an open cell.
float open_share(uint shares, bool along_x)
{
    const uint share = along_x ? shares & 0xFFFFU : shares >> 16U;
    return share == CELL_OPEN ? 1.0 : float(share) / float(CELL_OPEN);
}

// Water up to this depth is a film: its velocity is held back (water_velocity()), it hardly runs.
float film_depth(float dry_depth)
{
    return 2.0 * dry_depth;
}

// The velocity of water of a depth and a momentum (per unit of density and area): zero when dry, bounded where the depth
// nears the dry depth (Kurganov and Petrova 2007), the momentum over the depth elsewhere.
vec2 water_velocity(float depth, vec2 momentum, float dry_depth)
{
    if (depth <= dry_depth)
    {
        return vec2(0.0);
    }
    const float floor_depth = film_depth(dry_depth);
    precise const float scale = 2.0 * depth / (depth * depth + max(depth * depth, floor_depth * floor_depth));
    precise const vec2 velocity = momentum * scale;
    return velocity;
}

#endif
