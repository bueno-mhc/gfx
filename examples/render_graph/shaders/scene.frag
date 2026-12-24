#version 460
// The scene's surfaces, into three targets: HDR color, world normal with the distance from the eye (w), and the screen-space
// motion since last frame (in texture coordinates). SHADING_LIT: Lambert + Blinn-Phong under a sky; SHADING_TOON: three light
// bands, a hard highlight and a rim. Instances with a dissolve threshold (FLAG_DISSOLVE) lose what their noise puts below it,
// with a glowing edge.
#extension GL_GOOGLE_include_directive : require
#include "examples.glsl"
#include "scene_push.glsl"

layout(location = 0) in vec3 world_position;
layout(location = 1) in vec3 world_normal;
layout(location = 2) in vec4 current_clip;
layout(location = 3) in vec4 previous_clip;
layout(location = 4) in float view_depth;

layout(location = 0) out vec4 color;
layout(location = 1) out vec4 normal_depth;
layout(location = 2) out vec2 motion;

void main()
{
    const uint instance = instance_word(push.instance);
    const uint view = view_word(push.view);
    const vec4 albedo_emission = load_vector(push.constants, instance + 32u);
    const vec4 material = load_vector(push.constants, instance + 36u);
    const vec3 eye = load_vector(push.constants, view + 32u).xyz;
    const vec4 light = load_vector(push.constants, view + 36u);
    const vec4 sky = load_vector(push.constants, view + 48u);

    // Dissolving: the noise below the threshold is gone, the band just above it glows.
    vec3 glow = vec3(0.0);
    if ((push.flags & FLAG_DISSOLVE) != 0u && material.x >= 0.0)
    {
        const float noise = value_noise(world_position * 3.5) * 0.7 + value_noise(world_position * 9.0) * 0.3;
        if (noise < material.x)
        {
            discard;
        }
        const float edge = 1.0 - smoothstep(0.0, 0.06, noise - material.x);
        glow = vec3(4.0, 1.4, 0.3) * edge * 3.0;
    }

    vec3 n = normalize(world_normal);
    if (!gl_FrontFacing)
    {
        n = -n;
    }
    vec3 albedo = albedo_emission.rgb;
    if (material.y > 0.0)
    {
        const ivec2 cell = ivec2(floor(world_position.xz * material.y));
        albedo *= ((cell.x + cell.y) & 1) == 0 ? 1.0 : 0.55;
    }
    const vec3 to_light = normalize(light.xyz);
    const vec3 to_eye = normalize(eye - world_position);
    const float lambert = max(dot(n, to_light), 0.0);
    const float hemisphere = 0.5 + 0.5 * n.y;
    const vec3 ambient = mix(vec3(0.12, 0.10, 0.09), sky.rgb, hemisphere) * sky.a;

    vec3 shaded;
    if (push.mode == SHADING_TOON)
    {
        const float band = lambert > 0.6 ? 1.0 : lambert > 0.2 ? 0.55 : 0.2;
        const float highlight = step(0.92, max(dot(n, normalize(to_light + to_eye)), 0.0));
        const float rim = smoothstep(0.62, 0.68, 1.0 - max(dot(n, to_eye), 0.0)) * 0.6;
        shaded = albedo * (band * light.w + 0.25) + vec3(highlight * 0.8) + vec3(rim) * sky.rgb;
    }
    else
    {
        const float specular = pow(max(dot(n, normalize(to_light + to_eye)), 0.0), max(material.z, 1.0)) * (material.z > 0.0 ? 1.0 : 0.0);
        shaded = albedo * (lambert * light.w + ambient) + vec3(specular * light.w * 0.5);
    }
    color = vec4(shaded + albedo * albedo_emission.a + glow, 1.0);
    normal_depth = vec4(n, view_depth);

    // Motion in texture coordinates (+Y down, as normalized device coordinates here).
    motion = (current_clip.xy / current_clip.w - previous_clip.xy / previous_clip.w) * 0.5;
}
