#version 460
// The water beyond the window, in the near water's look: its slopes are the simulation's and the wind's.
#extension GL_GOOGLE_include_directive : require
#include "near_shading.glsl"

layout(location = 0) in vec3 world_position;
layout(location = 1) in vec3 world_normal;
layout(location = 2) in vec2 velocity;
layout(location = 3) in vec4 water;
layout(location = 0) out vec4 result;

void main()
{
    const vec2 at = world_position.xz;
    const vec4 first = texture(sampler2D(near_textures[FRAME.near_images.z], near_samplers[FRAME.samplers.y]), wind_first_uv(at));
    const vec4 second = texture(sampler2D(near_textures[FRAME.near_images.z], near_samplers[FRAME.samplers.y]), wind_second_uv(at));
    if (water.w <= 0.02 || (push.c != 0u && inside_window(at, 0.01) >= 1.0 && all(greaterThan(at, FRAME.window.xy + 0.375)) && all(lessThan(at, FRAME.window.xy + FRAME.window.z - 0.375))))
    {
        discard;
    }
    const Wind wind = wind_from(first, second, wind_scale(water.x));
    const vec3 normal = normalize(world_normal);
    Surface surface;
    surface.position = world_position;
    surface.slope = -normal.xz / max(normal.y, 0.05) + wind.slope;
    surface.variance = wind.variance;
    surface.velocity = velocity;
    const float lapping = water.z * water.z * 0.55 * clamp(length(velocity) * 1.5 - 0.1, 0.0, 1.0);
    surface.foam = max(lapping, clamp((water.y - 0.6) * 1.2, 0.0, 1.0));
    surface.whole = smoothstep(0.0, 0.5, water.w);
    result = to_target(shade(surface), 1.0);
}
