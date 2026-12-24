#version 460
// The scene's meshes by vertex pulling: indices and vertices (position, normal: 6 floats) from storage buffers, the instance's
// transforms (this frame's and last frame's) from the frame's constants.
#extension GL_GOOGLE_include_directive : require
#include "examples.glsl"
#include "scene_push.glsl"

layout(location = 0) out vec3 world_position;
layout(location = 1) out vec3 world_normal;
layout(location = 2) out vec4 current_clip;
layout(location = 3) out vec4 previous_clip;
layout(location = 4) out float view_depth;

void main()
{
    const uint instance = instance_word(push.instance);
    const uint first_index = gfx_words[nonuniformEXT(push.constants)].words[instance + 40u];
    const uint index = gfx_words[nonuniformEXT(push.indices)].words[first_index + uint(gl_VertexIndex)];
    const uint vertex = index * 6u;
    const vec3 position = vec3(gfx_floats[nonuniformEXT(push.vertices)].values[vertex], gfx_floats[nonuniformEXT(push.vertices)].values[vertex + 1u],
                               gfx_floats[nonuniformEXT(push.vertices)].values[vertex + 2u]);
    const vec3 normal = vec3(gfx_floats[nonuniformEXT(push.vertices)].values[vertex + 3u], gfx_floats[nonuniformEXT(push.vertices)].values[vertex + 4u],
                             gfx_floats[nonuniformEXT(push.vertices)].values[vertex + 5u]);

    const mat4 model = load_matrix(push.constants, instance);
    const mat4 previous_model = load_matrix(push.constants, instance + 16u);
    const uint view = view_word(push.view);
    const mat4 view_projection = load_matrix(push.constants, view);
    const mat4 previous_view_projection = load_matrix(push.constants, view + 16u);
    const vec3 eye = load_vector(push.constants, view + 32u).xyz;

    const vec4 world = model * vec4(position, 1.0);
    world_position = world.xyz;
    world_normal = normalize(transpose(inverse(mat3(model))) * normal);
    current_clip = view_projection * world;
    previous_clip = previous_view_projection * (previous_model * vec4(position, 1.0));
    view_depth = distance(world.xyz, eye);
    gl_Position = current_clip;
}
