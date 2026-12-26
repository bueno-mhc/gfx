#version 460
// The simulation's triangles as lines (NearMesh), two a cell: orange where its cells are the finest there may be without finer ones
// around the player (25 cm), pink where they are finer, darker the larger they are.
#extension GL_GOOGLE_include_directive : require
#include "near_frame.glsl"
#include "near_target.glsl"

layout(location = 0) in vec3 world_position;
layout(location = 3) in vec4 water;
layout(location = 4) in float cell_size;
layout(location = 0) out vec4 result;

const float COMMON_CELL = 0.25; // m

void main()
{
    // push: a the tiles, b their vertices, c whether the window is drawn over its part of them, d whether the
    // lines are alone.
    const vec2 at = world_position.xz;
    if (water.w <= 0.02 || (push.c != 0u && all(greaterThan(at, FRAME.window.xy + 0.01)) && all(lessThan(at, FRAME.window.xy + FRAME.window.z - 0.01))))
    {
        discard;
    }
    const float level = log2(max(cell_size, 1.0e-3) / COMMON_CELL);
    const vec3 color = level < -0.5 ? mix(vec3(1.0, 0.25, 0.65), vec3(1.0, 0.75, 0.95), 0.8 * clamp(-level - 1.0, 0.0, 1.0)) : vec3(1.0, 0.45, 0.04) / (1.0 + 0.6 * max(level, 0.0));
    // (Fainter where they would run into each other.)
    const vec3 from_eye = world_position - FRAME.eye.xyz;
    const float away = max(length(from_eye), 0.1);
    const float apart = cell_size * FRAME.target.z / away * abs(from_eye.y) / away; // pixels between two rows of cells
    result = to_target(color, (push.d != 0u ? 0.95 : 0.7) * clamp(apart / 5.0, 0.15, 1.0));
}
