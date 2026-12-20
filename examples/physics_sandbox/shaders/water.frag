#version 460
// Water: what its depth lets through of the ground, the sky it mirrors (Fresnel), the light's glint, foam that drifts with it
// where it runs fast or meets the shore; or a heatmap of its cells.
#extension GL_GOOGLE_include_directive : require
#include "gfx/physics/water.glsl"
#include "water_push.glsl"

layout(location = 0) in vec3 world_position;
layout(location = 1) in vec3 world_normal;
layout(location = 2) in vec2 velocity;
layout(location = 3) in vec4 water;
layout(location = 4) flat in uint tile_index;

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

float foam_texture(vec2 at)
{
    return 0.55 * noise(3.1 * at) + 0.3 * noise(7.7 * at + 13.0) + 0.15 * noise(19.0 * at + 41.0);
}

// The foam's pattern carried by the water: two copies that start over in turn, each faded while it does.
float drifting_foam()
{
    const float period = 1.6;
    const float first = fract(push.eye.w / period);
    const float second = fract(push.eye.w / period + 0.5);
    const float share = abs(2.0 * first - 1.0);
    return mix(foam_texture(world_position.xz - velocity * first * period), foam_texture(world_position.xz - velocity * second * period + 5.3), share);
}

vec3 sky(vec3 toward)
{
    return mix(vec3(0.50, 0.58, 0.64), vec3(0.18, 0.34, 0.58), clamp(toward.y * 1.4, 0.0, 1.0));
}

vec3 heat_color(float value, uint level)
{
    const uint colors = (push.flags >> 8u) & 0xFFu;
    if (colors == HEAT_LEVELS || colors == HEAT_CLASSES)
    {
        // Levels: finest red to coarsest blue. Classes: dry brown, wet blue, submerged teal, piercing gray, narrowed orange.
        const vec3 levels[6] = vec3[6](vec3(0.85, 0.16, 0.12), vec3(0.95, 0.62, 0.10), vec3(0.35, 0.75, 0.20), vec3(0.10, 0.62, 0.75), vec3(0.15, 0.28, 0.80), vec3(0.45, 0.15, 0.65));
        const vec3 classes[5] = vec3[5](vec3(0.35, 0.24, 0.13), vec3(0.08, 0.30, 0.75), vec3(0.05, 0.65, 0.55), vec3(0.55, 0.55, 0.58), vec3(0.95, 0.45, 0.05));
        const uint index = uint(value + 0.5);
        return colors == HEAT_LEVELS ? levels[min(index, 5u)] : classes[min(index, 4u)];
    }
    if (colors == HEAT_WET)
    {
        return value > 0.75 ? vec3(0.10, 0.40, 0.90) : (value > 0.25 ? vec3(0.95, 0.80, 0.15) : vec3(0.35, 0.24, 0.13));
    }
    if (colors == HEAT_FAULT)
    {
        return value != 0.0 ? vec3(1.0, 0.0, 1.0) : vec3(0.05, 0.12, 0.10);
    }
    if (colors == HEAT_BOTH)
    {
        // (The small values stand out.)
        const float share = clamp((2.0 * value - push.heat_minimum - push.heat_maximum) / max(push.heat_maximum - push.heat_minimum, 1.0e-9), -1.0, 1.0);
        return mix(vec3(0.015, 0.030, 0.060), share > 0.0 ? vec3(1.0, 0.50, 0.06) : vec3(0.05, 0.62, 1.0), pow(abs(share), 0.65));
    }
    return gfx_water_palette((value - push.heat_minimum) / max(push.heat_maximum - push.heat_minimum, 1.0e-9));
}

void main()
{
    const float depth = water.x;
    const float wet = water.w;
    const bool shows_heat = (push.flags & SHOWS_HEAT) != 0u;
    if (wet <= 0.02 && !shows_heat)
    {
        discard;
    }
    const vec3 normal = normalize(vec3(world_normal.x * push.relief, world_normal.y, world_normal.z * push.relief));
    const vec3 view = normalize(push.eye.xyz - world_position);
    const vec3 facing = dot(normal, view) < 0.0 ? -normal : normal;
    const float mirrored = 0.02 + 0.98 * pow(1.0 - max(dot(facing, view), 0.0), 5.0);
    const vec3 reflected = reflect(-view, facing);
    const vec3 through = exp(-depth * vec3(1.10, 0.42, 0.34));
    const vec3 body = mix(vec3(0.006, 0.050, 0.075), vec3(0.06, 0.23, 0.22), through);
    const float diffuse = 0.55 + 0.45 * max(dot(facing, push.light.xyz), 0.0);
    const float glint = pow(max(dot(reflected, push.light.xyz), 0.0), 240.0) * push.light.w;

    const float rough = clamp((water.y - 0.55) * 1.3, 0.0, 1.0);
    const float edge = water.z * water.z * 0.55;
    const float speed = length(velocity);
    const float amount = clamp(max(rough, edge * clamp(0.35 + speed, 0.0, 1.0)), 0.0, 1.0);
    const float foam = smoothstep(1.0 - amount, 1.25 - 0.55 * amount, drifting_foam() + 0.25 * amount) * step(0.02, amount);

    vec3 color = mix(body * diffuse, sky(reflected), mirrored) + glint;
    color = mix(color, vec3(0.80, 0.86, 0.88) * diffuse, foam);
    float alpha = max(max(1.0 - exp(-2.2 * depth), mirrored), foam) * smoothstep(0.0, 0.5, wet);
    if (shows_heat)
    {
        const GfxWaterTile tile = gfx_water_tile(push.tiles, tile_index);
        const uvec2 cell = gfx_water_cell(tile, world_position.xz);
        const vec3 heat = heat_color(gfx_water_heat(push.heat, tile, cell), tile.level);
        color = mix(heat * (0.75 + 0.25 * max(dot(facing, push.light.xyz), 0.0)), color, push.heat_share);
        alpha = max(alpha * push.heat_share, 0.88);
    }
    result = to_target(color, clamp(alpha, 0.0, 1.0));
}
