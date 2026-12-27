// What a frame tells the passes of the near water (NearFrame and NearBody in near_water.cpp), the bindless arrays they read
// and what several of them need.
#ifndef NEAR_FRAME_GLSL
#define NEAR_FRAME_GLSL

#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require

const uint NEAR_WAVES = 48u; // of the wind's tile

struct NearFrame
{
    mat4 view_projection;
    mat4 world_from_clip;
    vec4 eye;       // xyz: the camera; w: seconds
    vec4 light;     // xyz: unit, toward the light; w: its strength
    vec4 refracted; // xyz: the way the light goes on under flat water (unit, down); w: the near plane's distance
    vec4 window;    // xy: the low corner (x and z) of the window around the player, z: its side in m, w: its texels a side
    vec4 base;      // xy: the place of the base's texel (0, 0), z: the simulation's finest cell, w: its texels a side
    vec4 target;    // xy: the image's size, z: the pixels of a meter a meter away, w: the pixels of a triangle's edge
    vec4 waves;     // x: how steep the wind's waves are (their scale), y: the side of their tile in m, z: how much farther apart its second layer repeats, w: foam
    vec4 look;      // x: refraction, y: caustics, z: whether it mirrors the solids, w: relief
    vec4 background; // the sky at the horizon (linear)
    vec4 ripples;    // x: the seconds of a step of theirs, y: how high they are shown (1: as they are), zw: -
    uvec4 base_images;  // sampled: the raw heights and flow, the raw shares; the extended heights and flow, the shares
    uvec4 near_images;  // sampled: the surface's heights, its slopes and foam, the wind's tile, the caustics
    uvec4 behind;       // sampled: the solids' color and depth; whether the target encodes sRGB itself; whether they are there
    uvec4 samplers;     // linear clamped, linear repeated (mips, anisotropic), linear clamped (mips, anisotropic), -
    mat4 cut_projection; // the view the window is cut for: the camera's, or the one held (NearWaterSettings::hold_cutting),
    vec4 cut_eye;        // its eye,
    vec4 player;         // and who the window is around: xy their place, z: the fewest edges a meter anywhere, w: those within a meter
    vec4 wind[NEAR_WAVES]; // x, y: the waves' periods over the tile along x and z, z: height, w: phase
};

layout(set = 0, binding = 0) uniform texture2D near_textures[];
layout(set = 0, binding = 2) uniform sampler near_samplers[];
layout(set = 0, binding = 3, std430) readonly buffer NearFrameBuffer
{
    NearFrame frames[];
} near_frames[];

layout(push_constant) uniform Push
{
    uint frame_buffer; // bindless storage buffer
    uint slot;         // the frame in it
    uint a;            // what each pass says
    uint b;
    uint c;
    uint d;
    float e;
    float f;
} push;

#define FRAME near_frames[push.frame_buffer].frames[push.slot]

const uint LINEAR_CLAMPED = 0u;
const uint WAVES_REPEATED = 1u;
const uint DETAIL_CLAMPED = 2u;

vec4 sample_level(uint image, uint sampler_kind, vec2 uv, float level)
{
    return textureLod(sampler2D(near_textures[nonuniformEXT(image)], near_samplers[nonuniformEXT(FRAME.samplers[sampler_kind])]), uv, level);
}

// Where a place of the world (x and z) is in the window's images, and in the base's.
vec2 window_uv(vec2 at)
{
    return (at - FRAME.window.xy) / FRAME.window.z;
}

vec2 base_uv(vec2 at)
{
    return ((at - FRAME.base.xy) / FRAME.base.z + 0.5) / FRAME.base.w;
}

// 1 inside the window, 0 at its edge, over the last `width` meters.
float inside_window(vec2 at, float width)
{
    const vec2 from_edge = 0.5 * FRAME.window.z - abs(at - FRAME.window.xy - 0.5 * FRAME.window.z);
    return smoothstep(0.0, 1.0, clamp(min(from_edge.x, from_edge.y) / width, 0.0, 1.0));
}

#endif
