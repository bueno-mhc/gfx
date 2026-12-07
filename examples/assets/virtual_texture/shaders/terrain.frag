#version 460
// The terrain's color: its virtual texture sampled trilinearly through the provider's page table (a missing tile reads its
// finest resident ancestor), one pixel of each 8 x 8 square a frame writing the tile it wanted as feedback; views of the level
// each pixel reads and of where it falls back to a coarser one; distance fog.
#extension GL_GOOGLE_include_directive : require

#include "gfx/assets/virtual_texture.glsl"
#include "terrain.glsl"

layout(location = 0) in vec2 uv;
layout(location = 1) in vec3 world;
layout(location = 0) out vec4 out_color;

// Linear channels to sRGB-encoded ones.
vec3 to_srgb(vec3 linear)
{
    return mix(linear * 12.92, 1.055 * pow(linear, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), linear));
}

// A color per level (the finest first).
vec3 level_color(uint level)
{
    const vec3 COLORS[8] = vec3[8](vec3(0.95, 0.20, 0.15), vec3(0.98, 0.55, 0.10), vec3(0.95, 0.90, 0.15), vec3(0.35, 0.85, 0.25),
                                   vec3(0.15, 0.75, 0.80), vec3(0.20, 0.40, 0.95), vec3(0.60, 0.30, 0.90), vec3(0.85, 0.85, 0.85));
    return COLORS[min(level, 7u)];
}

void main()
{
    float lod = gfx_virtual_texture_lod(push.table, push.texture, dFdx(uv), dFdy(uv));
    GfxVirtualTile wanted;
    vec4 albedo = gfx_virtual_texture_sample(push.table, push.texture, 0u, push.sampler_index, uv, lod, wanted);
    if ((push.flags & 8u) != 0u && gfx_virtual_texture_feedback_turn(uvec2(gl_FragCoord.xy), push.frame, 8u))
    {
        gfx_virtual_texture_feedback(push.feedback, wanted);
    }

    vec3 color = albedo.rgb;
    uint view = (push.flags >> 1u) & 3u;
    float brightness = dot(albedo.rgb, vec3(0.2126, 0.7152, 0.0722));
    if (view == 1u)
    {
        // The level each pixel reads, shaded by the texture.
        color = level_color(wanted.mapped_level) * (0.35 + 0.9 * sqrt(brightness));
    }
    else if (view == 2u)
    {
        // Gray where the tile wanted is resident, red where a coarser one stands in (brighter: more levels coarser).
        float coarser = float(wanted.mapped_level - min(wanted.mapped_level, wanted.level));
        color = coarser > 0.0 ? mix(vec3(0.35, 0.05, 0.03), vec3(1.0, 0.15, 0.08), min(coarser / 3.0, 1.0)) : vec3(0.25 + 0.6 * brightness);
    }

    float distance = length(world - push.camera.xyz);
    color = mix(push.fog.rgb, color, exp(-distance * push.fog.a));
    out_color = vec4((push.flags & 1u) != 0u ? to_srgb(color) : color, 1.0);
}
