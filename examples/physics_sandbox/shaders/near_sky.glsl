// The sky the water mirrors and the scene's background shows: brighter around the sun, deeper above, thin clouds.
#ifndef NEAR_SKY_GLSL
#define NEAR_SKY_GLSL

float sky_hash(vec2 at)
{
    vec3 mixed = fract(vec3(at.xyx) * 0.1031);
    mixed += dot(mixed, mixed.yzx + 33.33);
    return fract((mixed.x + mixed.y) * mixed.z);
}

float sky_noise(vec2 at)
{
    const vec2 cell = floor(at);
    const vec2 part = fract(at);
    const vec2 share = part * part * (3.0 - 2.0 * part);
    return mix(mix(sky_hash(cell), sky_hash(cell + vec2(1.0, 0.0)), share.x), mix(sky_hash(cell + vec2(0.0, 1.0)), sky_hash(cell + vec2(1.0, 1.0)), share.x), share.y);
}

// The sky toward a direction (unit), `roughness` blurring its clouds, without the sun's disc.
vec3 sky_toward(vec3 toward, float roughness)
{
    const vec3 horizon = FRAME.background.rgb;
    const float up = max(toward.y, 0.0);
    vec3 color = mix(horizon * 1.08, vec3(0.075, 0.20, 0.47), pow(up, 0.55));
    const float sunward = max(dot(toward, FRAME.light.xyz), 0.0);
    color += vec3(0.32, 0.27, 0.18) * pow(sunward, 14.0) + vec3(0.5, 0.42, 0.28) * pow(sunward, 220.0);
    if (up > 0.02)
    {
        const vec2 at = toward.xz / (up + 0.12) * 1.15 + vec2(0.004, 0.002) * FRAME.eye.w;
        const float cover = 0.55 * sky_noise(at) + 0.27 * sky_noise(at * 2.3 + 7.1) + (roughness < 0.12 ? 0.18 * sky_noise(at * 5.3 + 3.7) : 0.09);
        const float cloud = smoothstep(0.50, 0.82, cover) * smoothstep(0.02, 0.22, up);
        color = mix(color, vec3(0.80, 0.83, 0.87) + 0.22 * pow(sunward, 6.0), 0.75 * cloud);
    }
    return color;
}

#endif
