#version 460
// The water's surface: an instance per tile, the grid of water_grid_indices() (gfx/physics/water.glsl).
#extension GL_GOOGLE_include_directive : require
#include "gfx/physics/water.glsl"
#include "water_push.glsl"

layout(location = 0) out vec3 world_position;
layout(location = 1) out vec3 world_normal;
layout(location = 2) out vec2 velocity;
layout(location = 3) out vec4 water; // depth, Froude number, shore, wet share
layout(location = 4) flat out uint tile_index;

void main()
{
    const GfxWaterTile tile = gfx_water_tile(push.tiles, gl_InstanceIndex);
    GfxWaterVertex vertex = gfx_water_vertex(push.vertices, tile, gl_VertexIndex);
    if ((push.flags & SHOWS_HEAT) != 0u && vertex.wet < 1.0)
    {
        vertex.position.y += 0.1; // (dry ground is shown too: its vertices lie just under it)
    }
    world_position = vertex.position;
    world_normal = vertex.normal;
    velocity = vertex.velocity;
    water = vec4(vertex.depth, vertex.froude, vertex.shore, vertex.wet);
    tile_index = gl_InstanceIndex;
    gl_Position = push.view_projection * vec4(vertex.position, 1.0);
}
