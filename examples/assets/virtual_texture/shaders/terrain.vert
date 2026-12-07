#version 460
// The terrain's grid, made from the vertex index (no vertex buffer): push.grid² cells of two triangles across the terrain,
// each vertex raised to the height field (and to the water's surface where the ground is below it).
#extension GL_GOOGLE_include_directive : require

#include "terrain.glsl"

layout(location = 0) out vec2 uv;
layout(location = 1) out vec3 world;

// Corners of a cell's two triangles (x, z), counterclockwise seen from above.
const uvec2 CORNERS[6] = uvec2[6](uvec2(0u, 0u), uvec2(0u, 1u), uvec2(1u, 0u), uvec2(1u, 0u), uvec2(0u, 1u), uvec2(1u, 1u));

void main()
{
    uint cell = uint(gl_VertexIndex) / 6u;
    uvec2 point = uvec2(cell % push.grid, cell / push.grid) + CORNERS[uint(gl_VertexIndex) % 6u];
    uv = vec2(point) / float(push.grid);
    vec2 ground = (uv - 0.5) * push.camera.w;
    world = vec3(ground.x, max(terrain_height(ground), push.water_level), ground.y);
    gl_Position = push.view_projection * vec4(world, 1.0);
}
