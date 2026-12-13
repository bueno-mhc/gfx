#version 460
// Cooked meshes: the material's color times its base color texture (bindless, sampled), a directional light and a sky
// ambient term; linear colors (the target converts them when it is sRGB).
#extension GL_EXT_nonuniform_qualifier : require

layout(set = 0, binding = 0) uniform texture2D gfx_sampled_images[];
layout(set = 0, binding = 2) uniform sampler gfx_samplers[];

layout(push_constant) uniform Push
{
    mat4 model_view_projection;
    vec4 orientation;
    vec4 color;
    vec4 light;
    uint vertex_buffer;
    uint layout_word;
    uint texture;
    uint flags;
} push;

layout(location = 0) in vec3 world_normal;
layout(location = 1) in vec2 uv;
layout(location = 2) in vec4 instance_tint;
layout(location = 0) out vec4 out_color;

// Linear channels to sRGB-encoded ones.
vec3 to_srgb(vec3 linear)
{
    return mix(linear * 12.92, 1.055 * pow(linear, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), linear));
}

void main()
{
    vec4 albedo = push.color * instance_tint;
    if (push.texture != 0xFFFFFFFFu)
    {
        albedo *= texture(sampler2D(gfx_sampled_images[nonuniformEXT(push.texture)], gfx_samplers[push.flags & 0xFFFFu]), uv);
    }
    const vec3 normal = normalize(world_normal);
    const float diffuse = max(dot(normal, push.light.xyz), 0.0);
    const float sky = 0.5 + 0.5 * normal.y;
    vec3 lit = albedo.rgb * (0.85 * diffuse + mix(vec3(0.10, 0.09, 0.08), vec3(0.22, 0.26, 0.32), sky));
    if ((push.flags & 0x10000u) != 0u)
    {
        lit = to_srgb(lit);
    }
    out_color = vec4(lit, albedo.a);
}
