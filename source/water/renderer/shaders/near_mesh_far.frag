#version 460
// The simulation's triangles as lines (NearWaterMesh), two a cell, colored by the size of its cells: they grow with the distance to the
// player.
#extension GL_GOOGLE_include_directive : require
#include "near_frame.glsl"
#include "near_mesh_color.glsl"
#include "near_target.glsl"

layout(location = 0) in vec3 world_position;
layout(location = 3) in vec4 water;
layout(location = 4) in float cell_size;
layout(location = 0) out vec4 result;

void main()
{
    // push: a the tiles, b their vertices, c whether the window is drawn over its part of them, d whether the
    // lines are alone.
    const vec2 at = world_position.xz;
    if (water.w <= 0.02 || (push.c != 0u && all(greaterThan(at, FRAME.window.xy + 0.01)) && all(lessThan(at, FRAME.window.xy + FRAME.window.z - 0.01))))
    {
        discard;
    }
    const vec3 color = mesh_color(1.0 / max(cell_size, 1.0e-3));
    // (Fainter where they would run into each other.)
    const vec3 from_eye = world_position - FRAME.eye.xyz;
    const float away = max(length(from_eye), 0.1);
    const float apart = cell_size * FRAME.target.z / away * abs(from_eye.y) / away; // pixels between two rows of cells
    result = to_target(color, (push.d != 0u ? 0.95 : 0.7) * clamp(apart / 5.0, 0.15, 1.0));
}
