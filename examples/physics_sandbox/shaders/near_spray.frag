#version 460
// A drop: the sky through it, bright at its rim's top.
#extension GL_GOOGLE_include_directive : require
#include "near_frame.glsl"
#include "near_target.glsl"

layout(location = 0) in vec2 corner;
layout(location = 1) in float strength;
layout(location = 0) out vec4 result;

void main()
{
    const float away = dot(corner, corner);
    if (away > 1.0)
    {
        discard;
    }
    const vec3 color = mix(FRAME.background.rgb * 0.9, vec3(0.95, 0.98, 1.0), 0.55 + 0.45 * away);
    result = to_target(color, strength * (1.0 - 0.7 * away) * 0.85);
}
