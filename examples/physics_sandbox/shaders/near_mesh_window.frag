#version 460
// The window's triangles as lines (NearMesh), colored by how many times the GPU cut their patch along a side of a meter: blue 2 or
// fewer, cyan 4, green 8, yellow 16, red 32; the patches' own edges white.
#extension GL_GOOGLE_include_directive : require
#include "near_frame.glsl"
#include "near_target.glsl"

layout(location = 0) in vec3 world_position;
layout(location = 1) in float cuts_a_side;
layout(location = 0) out vec4 result;

vec3 color_of(float level)
{
    const vec3 colors[5] = vec3[5](vec3(0.10, 0.22, 1.0), vec3(0.0, 0.75, 1.0), vec3(0.10, 0.95, 0.25), vec3(1.0, 0.85, 0.05), vec3(1.0, 0.10, 0.06));
    const float at = clamp(level - 1.0, 0.0, 4.0);
    const int low = min(int(at), 3);
    return mix(colors[low], colors[low + 1], at - float(low));
}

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
    result = to_target(border ? vec3(1.0) : color_of(log2(max(cuts_a_side, 1.0))), border || push.b != 0u ? 0.95 : 0.65);
}
