#version 460
// The drops thrown up where something hits the water or runs through it: each splash's drops fly from a ring around it as thrown
// things do, told by its age alone (nothing is stored of a drop). A drop is a quad facing the eye, drawn out along its way.
#extension GL_GOOGLE_include_directive : require
#include "near_frame.glsl"

layout(location = 0) out vec2 corner;
layout(location = 1) out float strength;

struct Splash
{
    vec4 origin; // xyz: where, on the surface; w: when, in seconds
    vec4 thrown; // xy: the velocity all its drops share (x and z), z: the ring's radius, w: how fast they leave
};

layout(set = 0, binding = 3, std430) readonly buffer SplashBuffer
{
    Splash splashes[];
} splash_buffers[];

float hash(uint seed)
{
    uint mixed = seed * 747796405u + 2891336453u;
    mixed = ((mixed >> ((mixed >> 28u) + 4u)) ^ mixed) * 277803737u;
    return float((mixed >> 22u) ^ mixed) / 4294967295.0;
}

void main()
{
    // push: a the splashes' buffer, b the first of them, c the drops of each.
    const Splash splash = splash_buffers[push.a].splashes[push.b + gl_InstanceIndex / push.c];
    const uint seed = uint(gl_InstanceIndex) * 7u + floatBitsToUint(splash.origin.w) * 31u;
    const float age = FRAME.eye.w - splash.origin.w;
    const float turn = 6.28318530718 * hash(seed);
    const float speed = splash.thrown.w * (0.35 + 0.75 * hash(seed + 1u));
    const float steep = 0.75 + 0.65 * hash(seed + 2u); // radians above the surface
    const vec2 around = vec2(cos(turn), sin(turn));
    const vec3 velocity = vec3(around * speed * cos(steep) + splash.thrown.xy, speed * sin(steep)).xzy;
    const vec3 from = splash.origin.xyz + vec3(around.x, 0.0, around.y) * splash.thrown.z * (0.7 + 0.5 * hash(seed + 3u));
    // (The air slows the small ones a little.)
    const float slowed = (1.0 - exp(-0.6 * age)) / 0.6;
    const vec3 place = from + velocity * slowed + vec3(0.0, -4.905 * age * age, 0.0);
    const vec3 moving = velocity * exp(-0.6 * age) + vec3(0.0, -9.81 * age, 0.0);
    const float size = 0.007 + 0.017 * hash(seed + 4u) * hash(seed + 5u);

    corner = vec2((gl_VertexIndex & 1) != 0 ? 1.0 : -1.0, (gl_VertexIndex & 2) != 0 ? 1.0 : -1.0);
    const vec3 toward_eye = normalize(FRAME.eye.xyz - place);
    const vec3 along = normalize(moving + vec3(1.0e-4));
    const vec3 across = normalize(cross(toward_eye, along) + vec3(1.0e-5));
    const float drawn_out = size + min(0.006 * length(moving), 0.05);
    const vec3 at = place + across * corner.x * size + along * corner.y * drawn_out;
    strength = age >= 0.0 && place.y > splash.origin.y - 0.02 ? 1.0 - smoothstep(0.7, 1.3, age) : 0.0;
    gl_Position = strength > 0.0 ? FRAME.view_projection * vec4(at, 1.0) : vec4(0.0, 0.0, -1.0, 1.0);
}
