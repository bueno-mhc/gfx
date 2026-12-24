#version 460
// The particles as camera-facing quads (6 vertices each, one instance per particle), from the states the simulation wrote.
#extension GL_GOOGLE_include_directive : require
#include "examples.glsl"

layout(push_constant) uniform Push
{
    uint constants; // the frame's constants
    uint states;    // the particles' states (8 floats each)
    uint view;
    float size;     // quad half-size in meters
} push;

layout(location = 0) out vec2 corner;
layout(location = 1) out float age;

void main()
{
    const uint word = uint(gl_InstanceIndex) * 8u;
    const vec3 position = vec3(gfx_floats[nonuniformEXT(push.states)].values[word], gfx_floats[nonuniformEXT(push.states)].values[word + 1u],
                               gfx_floats[nonuniformEXT(push.states)].values[word + 2u]);
    const float life = gfx_floats[nonuniformEXT(push.states)].values[word + 3u];
    const float lifetime = gfx_floats[nonuniformEXT(push.states)].values[word + 7u];
    const vec2 corners[6] = vec2[](vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(1.0, 1.0), vec2(-1.0, -1.0), vec2(1.0, 1.0), vec2(-1.0, 1.0));
    corner = corners[gl_VertexIndex];
    age = life > 0.0 ? 1.0 - life / lifetime : 2.0;

    const uint view = view_word(push.view);
    const vec3 right = load_vector(push.constants, view + 40u).xyz;
    const vec3 up = load_vector(push.constants, view + 44u).xyz;
    const float size = life > 0.0 ? push.size * (1.0 - 0.5 * age) : 0.0;
    const vec3 world = position + (right * corner.x + up * corner.y) * size;
    gl_Position = load_matrix(push.constants, view) * vec4(world, 1.0);
}
