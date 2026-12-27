#version 460
// The simulation's surface seen from above, a texel of the base images per finest cell's corner: the tiles as the renderer
// draws them (coarser ones interpolated), so that the near water starts from the very surface the simulation shows.
#extension GL_GOOGLE_include_directive : require
#include "gfx/physics/water.glsl"
#include "near_frame.glsl"

layout(location = 0) out vec4 height_flow;
layout(location = 1) out vec4 shares;

void main()
{
    const GfxWaterTile tile = gfx_water_tile(push.a, gl_InstanceIndex);
    const GfxWaterVertex vertex = gfx_water_vertex(push.b, tile, gl_VertexIndex);
    height_flow = vec4(vertex.position.y, vertex.depth, vertex.velocity);
    shares = vec4(vertex.froude, vertex.shore, vertex.wet, 1.0);
    // (A hundredth of a texel aside: the corners of the domain's low edges are covered.)
    const vec2 texel = (vertex.position.xz - FRAME.base.xy) / FRAME.base.z + 0.49;
    gl_Position = vec4(texel / FRAME.base.w * 2.0 - 1.0, 0.5, 1.0);
}
