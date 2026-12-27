#version 460
// The near water's patches: a square each of the window, four corners of them.
#extension GL_GOOGLE_include_directive : require
#include "near_frame.glsl"

layout(location = 0) out vec2 corner_at;

void main()
{
    // push: a the patches of a side.
    const uint patch_index = gl_VertexIndex / 4u;
    const uint corner = gl_VertexIndex % 4u;
    const uvec2 place = uvec2(patch_index % push.a, patch_index / push.a) + uvec2(corner & 1u, corner >> 1u);
    corner_at = FRAME.window.xy + vec2(place) / float(push.a) * FRAME.window.z;
}
