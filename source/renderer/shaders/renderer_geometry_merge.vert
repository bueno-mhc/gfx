#version 460
#extension GL_GOOGLE_include_directive : require
// The software rasterizer's merge (render-design.md R8c): a quad per tile the software rasterizer drew in (an instance per entry of
// the frame's tile list), clipped to the view; its fragment shader writes the drawn pixels into the visibility buffer and the depth.
#define GFX_RENDERER_READ_ONLY
#include "gfx/renderer/scene.glsl"

layout(push_constant) uniform Push
{
    uint raster;
    uint width;
    uint height;
    uint marks;
    uint tiles;
    uint tiles_across;
} push;

#define TILE_SIZE 8u

void main()
{
    const uint tile = load_word(push.tiles, 4u + uint(gl_InstanceIndex));
    const uvec2 low = uvec2(tile % push.tiles_across, tile / push.tiles_across) * TILE_SIZE;
    const uvec2 high = min(low + TILE_SIZE, uvec2(push.width, push.height));
    const uint corner = uint(gl_VertexIndex);
    const bool right = corner == 1u || corner == 2u || corner == 4u;
    const bool bottom = corner == 2u || corner == 4u || corner == 5u;
    const vec2 pixel = vec2(right ? high.x : low.x, bottom ? high.y : low.y);
    gl_Position = vec4(pixel / vec2(float(push.width), float(push.height)) * 2.0 - 1.0, 0.0, 1.0);
}
