#version 460
#extension GL_GOOGLE_include_directive : require
#include "includes/common.glsl"

layout(location = 0) in vec2 coordinates;
layout(location = 0) out vec4 color;

void main()
{
    color = glow(coordinates, STRENGTH);
}
