#version 460
// Debug lines (LineRenderer): their vertices' color.

layout(location = 0) flat in vec4 color;
layout(location = 0) out vec4 out_color;

void main()
{
    out_color = color;
}
