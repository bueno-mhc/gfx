#version 460
#extension GL_GOOGLE_include_directive : require
// Virtual shadow maps: the pages drawn this frame cleared first. Instance i covers the physical page of the render list's entry i
// with two triangles at depth 0 (nothing: the far end of reversed depth), drawn with the depth test always passing.
#define GFX_RENDERER_READ_ONLY
#include "gfx/renderer/scene.glsl"
#include "gfx/renderer/virtual_shadows.glsl"

layout(push_constant) uniform Push
{
    uint pages; // the page table
    uint state; // the render list
} push;

void main()
{
    const uint entry = load_word(push.state, RENDERER_VIRTUAL_STATE_RENDER_LIST + uint(gl_InstanceIndex));
    const uint physical = load_word(push.pages, entry * RENDERER_VIRTUAL_PAGE_WORDS) & GPU_VIRTUAL_PAGE_PHYSICAL_MASK;
    const vec2 corners[6] = vec2[6](vec2(0.0, 0.0), vec2(1.0, 0.0), vec2(0.0, 1.0), vec2(1.0, 0.0), vec2(1.0, 1.0), vec2(0.0, 1.0));
    const vec2 page = vec2(float(physical % RENDERER_VIRTUAL_POOL_PAGES_ACROSS), float(physical / RENDERER_VIRTUAL_POOL_PAGES_ACROSS));
    const vec2 texel = (page + corners[gl_VertexIndex]) * float(RENDERER_VIRTUAL_PAGE_TEXELS);
    gl_Position = vec4(texel / float(VIRTUAL_POOL_TEXELS) * 2.0 - 1.0, 0.0, 1.0);
}
