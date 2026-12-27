#version 460
// The near water's pixels: their slopes from the window's texels, finer than the triangles.
#extension GL_GOOGLE_include_directive : require
#include "near_shading.glsl"

layout(location = 0) in vec3 world_position;
layout(location = 0) out vec4 result;

void main()
{
    const vec2 at = world_position.xz;
    const vec4 base = sample_level(FRAME.base_images.z, LINEAR_CLAMPED, base_uv(at), 0.0);
    vec4 shares = sample_level(FRAME.base_images.w, LINEAR_CLAMPED, base_uv(at), 0.0);
    // (At the window's edge the water ends where the far mesh ends it.)
    shares.w = mix(sample_level(FRAME.base_images.y, LINEAR_CLAMPED, base_uv(at), 0.0).z, shares.w, inside_window(at, 2.0));
    // (Before the discard: their levels come from the neighboring pixels.)
    const vec4 detail = texture(sampler2D(near_textures[FRAME.near_images.y], near_samplers[FRAME.samplers.z]), window_uv(at));
    const vec4 first = texture(sampler2D(near_textures[FRAME.near_images.z], near_samplers[FRAME.samplers.y]), wind_first_uv(at));
    const vec4 second = texture(sampler2D(near_textures[FRAME.near_images.z], near_samplers[FRAME.samplers.y]), wind_second_uv(at));
    if (shares.w <= 0.02)
    {
        discard;
    }
    const Wind wind = wind_from(first, second, wind_scale(base.x - base.y));
    Surface surface;
    surface.position = world_position;
    surface.slope = detail.xy + wind.slope;
    surface.variance = max(detail.w - dot(detail.xy, detail.xy), 0.0) + wind.variance;
    surface.velocity = base.zw;
    const float lapping = shares.y * shares.y * 0.55 * clamp(length(base.zw) * 1.5 - 0.1, 0.0, 1.0);
    surface.foam = max(max(detail.z, lapping), clamp((shares.x - 0.6) * 1.2, 0.0, 1.0));
    surface.whole = smoothstep(0.02, 0.4, shares.w);
    result = to_target(shade(surface), 1.0);
}
