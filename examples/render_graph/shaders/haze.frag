#version 460
// The heat haze's volume: how much hot air each pixel looks through, added up over the volume's front faces and soft at its
// silhouette (into a one-channel mask the distortion pass reads).
#extension GL_GOOGLE_include_directive : require
#include "examples.glsl"
#include "scene_push.glsl"

layout(location = 0) in vec3 world_position;
layout(location = 1) in vec3 world_normal;
layout(location = 2) in vec4 current_clip;
layout(location = 3) in vec4 previous_clip;
layout(location = 4) in float view_depth;

layout(location = 0) out vec4 mask;

void main()
{
    const vec3 eye = load_vector(push.constants, view_word(push.view) + 32u).xyz;
    const float facing = abs(dot(normalize(world_normal), normalize(eye - world_position)));
    const float rising = clamp(1.0 - (world_position.y - 1.8) / 3.0, 0.0, 1.0);
    mask = vec4(facing * facing * rising, 0.0, 0.0, 1.0);
}
