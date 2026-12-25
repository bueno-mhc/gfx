#version 460
#extension GL_GOOGLE_include_directive : require
// The visibility pass's vertices: pulled from the geometry pool (the draw's vertex offset is the mesh's first vertex), placed by
// the instance named by the draw's first instance; the material and the texture coordinates for the masked lists' alpha test.
#define GFX_RENDERER_READ_ONLY
#include "gfx/renderer/scene.glsl"

layout(push_constant) uniform Push
{
    uint constants;
    uint view_word;
    uint instances;
    uint vertices;
    uint materials;
} push;

layout(location = 0) flat out uint instance_out;
layout(location = 1) flat out uint material_out;
layout(location = 2) out vec2 uv_out;

void main()
{
    const uint instance = uint(gl_InstanceIndex);
    const Model model = load_model(push.instances, instance);
    const vec3 world = apply_model(model, load_position(push.vertices, uint(gl_VertexIndex)));
    const mat4 view_projection = load_matrix(push.constants, push.view_word + GFX_RENDERER_VIEW_VIEW_PROJECTION_0_WORD);
    gl_Position = view_projection[0] * world.x + view_projection[1] * world.y + view_projection[2] * world.z + view_projection[3];
    instance_out = instance;
    material_out = load_word(push.instances, instance * GFX_RENDERER_INSTANCE_WORDS + GFX_RENDERER_INSTANCE_MATERIAL_WORD);
    uv_out = load_uv(push.vertices, uint(gl_VertexIndex));
}
