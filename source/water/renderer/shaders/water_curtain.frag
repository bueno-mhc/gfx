#version 460
// The falling sheet: clear where it leaves the edge, white where it has fallen, streaks going down at the speed it falls.
#extension GL_GOOGLE_include_directive : require
#include "water_push.glsl"

layout(location = 0) in vec3 world_position;
layout(location = 1) in vec2 uv;
layout(location = 2) flat in vec4 curtain_shape;

layout(location = 0) out vec4 result;

float hash(vec2 at)
{
    return fract(sin(dot(at, vec2(127.1, 311.7))) * 43758.5453);
}

float noise(vec2 at)
{
    const vec2 cell = floor(at);
    const vec2 part = fract(at);
    const vec2 share = part * part * (3.0 - 2.0 * part);
    return mix(mix(hash(cell), hash(cell + vec2(1.0, 0.0)), share.x), mix(hash(cell + vec2(0.0, 1.0)), hash(cell + vec2(1.0, 1.0)), share.x), share.y);
}

void main()
{
    // What is here left the edge so many seconds ago: the streaks are those of the water over the edge then.
    const float fallen = uv.y * sqrt(2.0 * curtain_shape.y / max(curtain_shape.w, 1.0e-3));
    const float across = dot(world_position.xz, vec2(0.83, 0.56));
    const float streaks = 0.6 * noise(vec2(9.0 * across, 5.0 * (push.eye.w - fallen))) + 0.4 * noise(vec2(23.0 * across, 11.0 * (push.eye.w - fallen)));
    const float white = clamp(0.15 + 0.85 * uv.y, 0.0, 1.0) * (0.45 + 0.75 * streaks);
    const vec3 color = mix(vec3(0.07, 0.25, 0.27), vec3(0.82, 0.88, 0.90), clamp(white, 0.0, 1.0));
    result = to_target(color, clamp(0.45 + 0.5 * white, 0.0, 0.92) * clamp(curtain_shape.z / 0.03, 0.0, 1.0));
}
