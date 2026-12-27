#version 460
// The window's triangles as lines (NearWaterMesh), colored by their size: how many times the GPU cut their patch along a side of a meter;
// the patches' own edges white.
#extension GL_GOOGLE_include_directive : require
#include "near_frame.glsl"
#include "near_mesh_color.glsl"
#include "near_target.glsl"

layout(location = 0) in vec3 world_position;
layout(location = 1) in float cuts_a_side;
layout(location = 0) out vec4 result;

void main()
{
    // push: a the patches of a side, b whether the lines are alone.
    const vec2 at = world_position.xz;
    if (sample_level(FRAME.base_images.w, LINEAR_CLAMPED, base_uv(at), 0.0).w <= 0.02)
    {
        discard;
    }
    const float side = FRAME.window.z / float(push.a);
    const vec2 place = (at - FRAME.window.xy) / side;
    const vec2 from_border = abs(place - round(place)) * side;
    const bool border = min(from_border.x, from_border.y) < 0.002;
    result = to_target(border ? vec3(1.0) : mesh_color(max(cuts_a_side, 1.0) / side), border || push.b != 0u ? 0.95 : 0.65);
}
