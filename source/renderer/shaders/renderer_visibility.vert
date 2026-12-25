#version 460
#extension GL_GOOGLE_include_directive : require
// The visibility pass's vertices: pulled from the geometry pool (the draw's vertex offset is the mesh's first vertex), placed by
// the instance named by the draw's first instance.
#define GFX_RENDERER_READ_ONLY
#include "gfx/renderer/scene.glsl"

layout(push_constant) uniform Push
{
    uint constants;
    uint view_word;
    uint instances;
    uint vertices;
} push;

layout(location = 0) flat out uint instance_out;

void main()
{
    const uint instance = uint(gl_InstanceIndex);
    const Model model = load_model(push.instances, instance * RENDERER_INSTANCE_WORDS);
    const vec3 world = apply_model(model, load_position(push.vertices, uint(gl_VertexIndex)));
    const mat4 view_projection = load_matrix(push.constants, push.view_word + VIEW_VIEW_PROJECTION);
    gl_Position = view_projection[0] * world.x + view_projection[1] * world.y + view_projection[2] * world.z + view_projection[3];
    instance_out = instance;
}
