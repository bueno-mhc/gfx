// The push constants of the water example's passes over a water (WaterPush in water_renderer.cpp).
layout(push_constant) uniform Push
{
    mat4 view_projection; // world space to clip space
    vec4 eye;             // xyz: the camera; w: seconds, for the foam that drifts
    vec4 light;           // xyz: unit direction toward the light; w: its strength
    uint tiles;           // bindless indices: the tiles drawn (the curtains, the lines),
    uint vertices;        // their vertices,
    uint heat;            // and the heatmap
    uint flags;           // bit 0: the target is sRGB; bit 1: the heatmap covers the water; bits 8 to 15: how it is colored
    float heat_minimum;
    float heat_maximum;
    float heat_share;     // how much of the water's own look is left under the heatmap
    float relief;         // how many times steeper the surface is shaded than it is
} push;

const uint TARGET_SRGB = 1u;
const uint SHOWS_HEAT = 2u;

// How a heatmap is colored (HeatColors in water_renderer.cpp).
const uint HEAT_SCALE = 0u;   // a palette over its range
const uint HEAT_LEVELS = 1u;  // a color a level
const uint HEAT_CLASSES = 2u; // a color a class of cell
const uint HEAT_WET = 3u;     // dry, a film, wet
const uint HEAT_FAULT = 4u;   // magenta where it is not 0
const uint HEAT_BOTH = 5u;    // dark in the middle of its range, warm above, cold below

// Nothing in the passes works in sRGB: the target encodes, or this does.
vec4 to_target(vec3 linear, float alpha)
{
    const vec3 color = clamp(linear, vec3(0.0), vec3(1.0));
    return vec4((push.flags & TARGET_SRGB) != 0u ? color : mix(color * 12.92, 1.055 * pow(color, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), color)), alpha);
}
