#version 460
#extension GL_GOOGLE_include_directive : require
#include "near_frame.glsl"
#include "near_sky.glsl"
#include "near_target.glsl"

layout(location = 0) in vec2 place;
layout(location = 0) out vec4 result;

void main()
{
    const vec4 far = FRAME.world_from_clip * vec4(place, 0.5, 1.0);
    const vec3 toward = normalize(far.xyz / far.w - FRAME.eye.xyz);
    vec3 color = sky_toward(toward, 0.0);
    color += vec3(1.0, 0.95, 0.85) * smoothstep(0.99955, 0.99985, dot(toward, FRAME.light.xyz));
    color = mix(color, FRAME.background.rgb * 0.92, smoothstep(0.0, -0.05, toward.y));
    result = to_target(color, 1.0);
}
