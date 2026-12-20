// The world's dynamic bodies in the water (docs/water-design.md A8), shared by water_couple.comp, which finds how deep each
// is in it and what it feels, and water_bodies.comp, which gives its place to the cells: the records the CPU writes each
// step, what the first leaves for the second, and the columns of water a body stands in.
//
// A body takes its place by columns that move with it: a grid over its footprint, turned as it is, each column's submerged
// part spread over the cells around it (the share of each, from the distance of its center along x and z: 1 at the column,
// 0 a cell away). So what the cells get is always the body's volume under the surface, and changes smoothly as it moves.
#ifndef GPU_XPBD_WATER_BODIES_GLSL
#define GPU_XPBD_WATER_BODIES_GLSL

#include "water_columns.glsl"

// GpuWaterBody in gpu_water.cpp.
struct WaterBody
{
    uint slot;        // the body's
    uint first_piece; // its convex pieces
    uint piece_count;
    float level;      // the surface of the open water near it (NO_LEVEL: none is known)
};

// GpuWaterPiece in gpu_water.cpp.
struct WaterPiece
{
    vec3 position;    // about the body's center of mass, in its frame
    uint shape;       // a convex shape of the shape table
    vec4 orientation;
    vec2 minimum;     // what it does not leave in this step (x and z)
    vec2 maximum;
    float volume;
    float drag;       // its drag coefficient
    float added_mass; // the share of the water it displaces that moves with it
    uint body;
};

// GpuWaterPieceState in gpu_water.cpp: a piece in the water, at the substep's start.
struct PieceState
{
    vec2 center;    // of its footprint
    vec2 axis;      // along which it lies
    vec2 half_size; // along its axis and across
    float scale;    // of its columns: so that they hold its submerged volume
    float rate;     // how fast the water around takes its velocity, per meter of submerged thickness
    vec2 slope;     // of the surface around the body,
    float surface;  // its height at the center
    float volume;   // submerged
    vec2 velocity;  // the velocity the water takes
    uint reserved[2];
};

// GpuWaterBodyResult in gpu_water.cpp: what a substep finds of a body.
struct BodyResult
{
    vec3 force;     // lift, drag, the pressure of the water it pushes
    float volume;   // submerged
    vec3 torque;
    float surface;  // the surface's height at its center
    vec2 velocity;  // of the water around it
    float share;    // submerged, of its volume
    float added_mass;
};

layout(set = 0, binding = 3, std430) readonly buffer GpuWaterBodyBuffer
{
    WaterBody bodies[];
} gpu_water_bodies[];

layout(set = 0, binding = 3, std430) readonly buffer GpuWaterPieceBuffer
{
    WaterPiece pieces[];
} gpu_water_pieces[];

layout(set = 0, binding = 3, std430) buffer GpuWaterBodyResultBuffer
{
    BodyResult results[];
} gpu_water_body_results[];

layout(set = 0, binding = 3, std430) buffer GpuPieceStateBuffer
{
    PieceState states[];
} gpu_piece_states[];

const float NO_LEVEL = -1.0e30;

// Columns along a side of a footprint: two a cell, four at least.
const uint LEAST_COLUMNS = 4U;
const uint MOST_COLUMNS = 128U;

uint columns_along(float half_size, float cell_size)
{
    return clamp(uint(ceil(4.0 * half_size / cell_size)), LEAST_COLUMNS, MOST_COLUMNS);
}

vec2 across_of(vec2 axis)
{
    return vec2(-axis.y, axis.x);
}

// The place of a column of a footprint (its grid has `columns` of them).
vec2 column_place(PieceState state, uvec2 column, uvec2 columns)
{
    const vec2 from_center = ((vec2(column) + 0.5) / vec2(columns) * 2.0 - 1.0) * state.half_size;
    return state.center + from_center.x * state.axis + from_center.y * across_of(state.axis);
}

// How much of a column of a piece is under the surface and above the ground.
float submerged_part(ConvexShape shape, Pose pose, PieceState state, vec2 at, float ground)
{
    const LinePart column = column_of(shape, pose, at);
    if (is_empty(column))
    {
        return 0.0;
    }
    const float surface = state.surface + dot(state.slope, at - state.center);
    return max(min(column.end, surface) - max(column.begin, ground), 0.0);
}

// A piece in the world, its body's center and orientation given.
Pose piece_pose(WaterPiece piece, vec3 center, vec4 orientation)
{
    return compose(Pose(center, orientation), Pose(piece.position, piece.orientation));
}

#endif
