#version 460
#extension GL_GOOGLE_include_directive : require
// Transparency's depth peeling (render-design.md R12a): layer k keeps, at each pixel, the nearest transparent fragment nearer than the
// opaque surface (a larger reversed depth) and farther than layer k − 1's (a smaller one); the depth test (GREATER, against the layer's
// own depth, cleared to 0) then keeps the nearest of those. Writes the instance plus one and the triangle, as the visibility buffer.
#define GFX_RENDERER_READ_ONLY
#include "gfx/renderer/scene.glsl"

layout(push_constant) uniform Push
{
    uint constants;
    uint view_word;
    uint instances;
    uint vertices;
    uint materials;
    uint opaque_depth;    // sampled: the opaque surfaces' depth
    uint previous_depth;  // sampled: layer k − 1's depth (NO_TEXTURE: the first layer)
} push;

layout(location = 0) flat in uint instance_in;
layout(location = 0) out uvec2 visibility;

void main()
{
    const ivec2 pixel = ivec2(gl_FragCoord.xy);
    const float depth = gl_FragCoord.z;
    if (!(depth > texelFetch(gfx_sampled_images[nonuniformEXT(push.opaque_depth)], pixel, 0).r))
    {
        discard;
    }
    if (push.previous_depth != NO_TEXTURE && !(depth < texelFetch(gfx_sampled_images[nonuniformEXT(push.previous_depth)], pixel, 0).r))
    {
        discard;
    }
    visibility = uvec2(instance_in + 1u, uint(gl_PrimitiveID));
}
