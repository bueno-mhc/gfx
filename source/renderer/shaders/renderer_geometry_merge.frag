#version 460
#extension GL_GOOGLE_include_directive : require
// The software rasterizer's merge (render-design.md R8c): a pixel of a drawn tile that the software rasterizer covered becomes a
// fragment at its depth, written into the visibility buffer (the candidate marked as a cluster, plus one; the triangle) where it is
// nearer than what the hardware drew (the depth test); a pixel it did not cover is discarded. Every pixel read is cleared, and each
// tile's mark by its first pixel: the raster buffer is zero again for the next frame.
#include "gfx/renderer/scene.glsl"

layout(push_constant) uniform Push
{
    uint raster; // two words a pixel: the payload (candidate << 8 | triangle), then the depth's bits (0: nothing); then the tiles' marks
    uint width;
    uint height;
    uint marks;
    uint tiles;
    uint tiles_across;
} push;

#define TILE_SIZE 8u

layout(location = 0) out uvec2 visibility;

void main()
{
    const uvec2 coordinate = uvec2(gl_FragCoord.xy);
    const uint pixel = coordinate.y * push.width + coordinate.x;
    if (coordinate.x % TILE_SIZE == 0u && coordinate.y % TILE_SIZE == 0u)
    {
        gfx_renderer_words[nonuniformEXT(push.raster)].words[push.marks + (coordinate.y / TILE_SIZE) * push.tiles_across + coordinate.x / TILE_SIZE] = 0u;
    }
    const uint depth = gfx_renderer_words[nonuniformEXT(push.raster)].words[pixel * 2u + 1u];
    if (depth == 0u)
    {
        discard;
    }
    const uint payload = gfx_renderer_words[nonuniformEXT(push.raster)].words[pixel * 2u];
    gfx_renderer_words[nonuniformEXT(push.raster)].words[pixel * 2u] = 0u;
    gfx_renderer_words[nonuniformEXT(push.raster)].words[pixel * 2u + 1u] = 0u;
    visibility = uvec2(((payload >> 8u) | RENDERER_VISIBILITY_GEOMETRY_BIT) + 1u, payload & 0xFFu);
    gl_FragDepth = uintBitsToFloat(depth);
}
