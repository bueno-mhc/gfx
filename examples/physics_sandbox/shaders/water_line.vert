#version 460
// The debug lines a water makes on the GPU (arrows of its velocity, the seams between its levels).
#extension GL_GOOGLE_include_directive : require
#include "gfx/physics/water.glsl"
#include "water_push.glsl"

layout(location = 0) flat out vec4 color;

void main()
{
    const vec3 position = gfx_water_line_vertex(push.tiles, gl_VertexIndex, color);
    if ((push.flags & TARGET_SRGB) != 0u)
    {
        color.rgb = mix(color.rgb / 12.92, pow((color.rgb + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), color.rgb));
    }
    gl_Position = push.view_projection * vec4(position, 1.0);
}
