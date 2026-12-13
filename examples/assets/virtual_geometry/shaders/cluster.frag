#version 460
// The clusters' color: the instance's (or the view's: cluster, level, page) lit by a directional light and a sky term.
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require

layout(set = 0, binding = 3, std430) readonly buffer ViewData
{
    mat4 view_projection;
    vec4 camera;
    vec4 lod_camera;
    vec4 planes[6];
    vec4 light;
} view_buffers[];

layout(push_constant) uniform Push
{
    uint table;
    uint scratch;
    uint instances;
    uint view;
    uint list_capacity;
    uint mode;
    uint flags; // bit 0: write sRGB-encoded colors
} push;

layout(location = 0) in vec3 world_normal;
layout(location = 1) flat in vec3 base_color;
layout(location = 0) out vec4 out_color;

// Linear channels to sRGB-encoded ones.
vec3 to_srgb(vec3 linear)
{
    return mix(linear * 12.92, 1.055 * pow(linear, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), linear));
}

void main()
{
    vec3 normal = normalize(world_normal);
    if (!gl_FrontFacing)
    {
        normal = -normal;
    }
    vec3 light = view_buffers[nonuniformEXT(push.view)].light.xyz;
    float diffuse = max(dot(normal, light), 0.0);
    float sky = 0.5 + 0.5 * normal.y;
    vec3 lit = base_color * (0.85 * diffuse + mix(vec3(0.10, 0.09, 0.08), vec3(0.22, 0.26, 0.32), sky));
    out_color = vec4((push.flags & 1u) != 0u ? to_srgb(lit) : lit, 1.0);
}
