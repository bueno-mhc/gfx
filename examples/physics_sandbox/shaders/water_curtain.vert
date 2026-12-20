#version 460
// Water falling over a weir or a drop of the bed: an instance per face of a cell.
#extension GL_GOOGLE_include_directive : require
#include "gfx/physics/water.glsl"
#include "water_push.glsl"

layout(location = 0) out vec3 world_position;
layout(location = 1) out vec2 uv;
layout(location = 2) flat out vec4 curtain_shape; // speed, height of the fall, depth over the edge, gravity

void main()
{
    const GfxWaterCurtain curtain = gfx_water_curtain(push.tiles, gl_InstanceIndex);
    world_position = gfx_water_curtain_vertex(curtain, gl_VertexIndex, uv);
    curtain_shape = vec4(curtain.speed, max(curtain.top - curtain.bottom, 0.0), curtain.depth, curtain.gravity);
    gl_Position = push.view_projection * vec4(world_position, 1.0);
}
