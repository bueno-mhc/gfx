#version 460
// The background, as far as depth goes (reversed: 0).
#extension GL_GOOGLE_include_directive : require
#include "near_frame.glsl"

layout(location = 0) out vec2 place;

void main()
{
    place = vec2(gl_VertexIndex == 1 ? 3.0 : -1.0, gl_VertexIndex == 2 ? 3.0 : -1.0);
    gl_Position = vec4(place, 0.0, 1.0);
}
