#version 460
// Pixel (x, y) = (texel (x, y) of image A + texel (x / 2, y / 2) of image B + offset) mod 256 per byte, checked on the CPU.
#extension GL_GOOGLE_include_directive : require
#include "graph_bindless.glsl"

layout(location = 0) out vec4 target;

layout(push_constant) uniform Push
{
    uint first;
    uint second;
    uint offset;
} push;

void main()
{
    const ivec2 pixel = ivec2(gl_FragCoord.xy);
    const uvec4 a = texel_bytes(texelFetch(gfx_sampled_images[nonuniformEXT(push.first)], pixel, 0));
    const uvec4 b = texel_bytes(texelFetch(gfx_sampled_images[nonuniformEXT(push.second)], pixel / 2, 0));
    target = bytes_texel(a + b + uvec4(push.offset));
}
