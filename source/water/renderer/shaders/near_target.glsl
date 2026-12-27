// The target's encoding, both ways (nothing in the passes works in sRGB).
#ifndef NEAR_TARGET_GLSL
#define NEAR_TARGET_GLSL

vec4 to_target(vec3 linear, float alpha)
{
    const vec3 color = clamp(linear, vec3(0.0), vec3(1.0));
    return vec4(FRAME.behind.z != 0u ? color : mix(color * 12.92, 1.055 * pow(color, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), color)), alpha);
}

vec3 from_target(vec3 stored)
{
    return FRAME.behind.z != 0u ? stored : mix(stored / 12.92, pow((stored + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), stored));
}

#endif
