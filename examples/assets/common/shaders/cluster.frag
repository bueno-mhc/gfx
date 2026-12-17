#version 460
// The clusters' color: the instance's (or the view's: cluster, level, page), or for the terrain's material the virtual texture
// sampled over the world's X and Z through the texture provider's page table (one pixel of each 8 x 8 square a frame writing
// the tile it wanted as feedback); lit by a directional light and a sky term; distance fog.
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require

#include "gfx/assets/virtual_texture.glsl"
#include "cluster_push.glsl"

layout(set = 0, binding = 3, std430) readonly buffer ViewData
{
    mat4 view_projection;
    vec4 camera;
    vec4 lod_camera;
    vec4 planes[6];
    vec4 light;
} view_buffers[];

layout(location = 0) in vec3 world_normal;
layout(location = 1) flat in vec3 base_color;
layout(location = 2) in vec3 world_position;
layout(location = 3) flat in uint material;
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

// A hash of a lattice point to [0, 1].
float lattice(vec3 p)
{
    uvec3 q = uvec3(ivec3(p) + ivec3(4096));
    uint h = q.x * 374761393u + q.y * 668265263u + q.z * 2246822519u;
    h = (h ^ (h >> 13u)) * 1274126177u;
    return float((h ^ (h >> 16u)) & 0xFFFFFFu) / 16777215.0;
}

// Value noise of [0, 1] over space (the stones' and needles' grain).
float value_noise(vec3 p)
{
    vec3 cell = floor(p);
    vec3 t = p - cell;
    t = t * t * (3.0 - 2.0 * t);
    float a = mix(lattice(cell), lattice(cell + vec3(1, 0, 0)), t.x);
    float b = mix(lattice(cell + vec3(0, 1, 0)), lattice(cell + vec3(1, 1, 0)), t.x);
    float c = mix(lattice(cell + vec3(0, 0, 1)), lattice(cell + vec3(1, 0, 1)), t.x);
    float d = mix(lattice(cell + vec3(0, 1, 1)), lattice(cell + vec3(1, 1, 1)), t.x);
    return mix(mix(a, b, t.y), mix(c, d, t.y), t.z);
}

void main()
{
    if ((push.flags & 32u) != 0u)
    {
        // The wireframe view: the triangles' edges, dark.
        const vec3 edge = vec3(0.012, 0.014, 0.02);
        out_color = vec4((push.flags & 1u) != 0u ? to_srgb(edge) : edge, 1.0);
        return;
    }
    vec3 normal = normalize(world_normal);
    if (!gl_FrontFacing)
    {
        normal = -normal;
    }
    vec3 light = view_buffers[nonuniformEXT(push.view)].light.xyz;
    float diffuse = max(dot(normal, light), 0.0);
    float sky = 0.5 + 0.5 * normal.y;

    // The texture's coordinates and their derivatives in uniform control flow (the branch below is per instance).
    vec2 uv = world_position.xz / max(push.terrain_size, 1.0) + 0.5;
    vec2 uv_x = dFdx(uv);
    vec2 uv_y = dFdy(uv);

    vec3 color;
    if (push.mode == 0u && (material & 255u) == 1u && (push.flags & 2u) != 0u)
    {
        // The terrain: its texture (shading baked in) with the relief's light on top.
        float lod = gfx_virtual_texture_lod(push.texture_table, push.texture, uv_x, uv_y);
        GfxVirtualTile wanted;
        vec4 albedo = gfx_virtual_texture_sample(push.texture_table, push.texture, 0u, push.sampler_index, uv, lod, wanted);
        if ((push.flags & 4u) != 0u && gfx_virtual_texture_feedback_turn(uvec2(gl_FragCoord.xy), push.frame, 8u))
        {
            gfx_virtual_texture_feedback(push.feedback, wanted);
        }
        color = albedo.rgb * mix(0.72, 1.22, diffuse);
        uint texture_view = (push.flags >> 3u) & 3u;
        float brightness = dot(albedo.rgb, vec3(0.2126, 0.7152, 0.0722));
        if (texture_view == 1u)
        {
            color = level_color(wanted.mapped_level) * (0.35 + 0.9 * sqrt(brightness));
        }
        else if (texture_view == 2u)
        {
            float coarser = float(wanted.mapped_level - min(wanted.mapped_level, wanted.level));
            color = coarser > 0.0 ? mix(vec3(0.35, 0.05, 0.03), vec3(1.0, 0.15, 0.08), min(coarser / 3.0, 1.0)) : vec3(0.25 + 0.6 * brightness);
        }
    }
    else
    {
        vec3 albedo = base_color;
        if (push.mode == 0u && (push.flags & 2u) != 0u)
        {
            // Grain: stones, bark and needles vary over a few centimeters to decimeters.
            albedo *= 0.82 + 0.3 * value_noise(world_position * 2.7) + 0.08 * value_noise(world_position * 13.0);
        }
        color = albedo * (0.85 * diffuse + mix(vec3(0.10, 0.09, 0.08), vec3(0.22, 0.26, 0.32), sky));
    }

    if ((push.flags & 2u) != 0u && push.fog.a > 0.0)
    {
        // Horizontal distance (cells stream within a radius on the ground, whatever the camera's height); squared exponential:
        // clear nearby, thick toward the streaming edge.
        float distance = length(world_position.xz - view_buffers[nonuniformEXT(push.view)].camera.xz);
        float depth = distance * push.fog.a;
        color = mix(push.fog.rgb, color, exp(-depth * depth));
    }
    out_color = vec4((push.flags & 1u) != 0u ? to_srgb(color) : color, 1.0);
}
