#version 460
// The visibility buffer: the instance plus one (0 is nothing) and the triangle within its draw.
layout(location = 0) flat in uint instance_in;
layout(location = 0) out uvec2 visibility;

void main()
{
    visibility = uvec2(instance_in + 1u, uint(gl_PrimitiveID));
}
