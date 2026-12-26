#version 460
#extension GL_GOOGLE_include_directive : require
// Virtual shadow maps: an instance drawn into one page. The draw's first instance names its description (instance slot, level, first
// page, pages across: renderer_virtual_cull.comp), the instance within the draw its page. A page not drawn this frame gets nothing
// (every vertex outside the clip volume); else the vertex goes from the level's virtual texels to the page's place in the physical
// pool, its depth the level's, and four clip distances cut the triangle at the page's edges.
#define GFX_RENDERER_READ_ONLY
#include "gfx/renderer/scene.glsl"
#include "gfx/renderer/virtual_shadows.glsl"

layout(push_constant) uniform Push
{
    uint constants;
    uint view_word;    // unused (the masked lists' fragment shader shares the first five words)
    uint instances;
    uint vertices;
    uint materials;
    uint pages;        // the page table
    uint descriptions; // the draws' descriptions
    uint shadow_word;
} push;

layout(location = 0) flat out uint instance_out;
layout(location = 1) flat out uint material_out;
layout(location = 2) out vec2 uv_out;

out gl_PerVertex
{
    vec4 gl_Position;
    float gl_ClipDistance[4];
};

void main()
{
    const uint draw = uint(gl_InstanceIndex) >> 14u;
    const uint within = uint(gl_InstanceIndex) & 0x3FFFu;
    const uint description = draw * RENDERER_VIRTUAL_DRAW_INFO_WORDS;
    const uint instance = load_word(push.descriptions, description);
    const uint level_index = load_word(push.descriptions, description + 1u);
    const uint across = load_word(push.descriptions, description + 4u);
    const ivec2 page = ivec2(int(load_word(push.descriptions, description + 2u) + within % across), int(load_word(push.descriptions, description + 3u) + within / across));
    const GfxRendererVirtualShadowLevel level = load_virtual_level(push.constants, push.shadow_word, level_index);
    const uint flags = load_word(push.pages, virtual_entry(level, level_index, page) * RENDERER_VIRTUAL_PAGE_WORDS);
    instance_out = instance;
    material_out = load_word(push.instances, instance * GFX_RENDERER_INSTANCE_WORDS + GFX_RENDERER_INSTANCE_MATERIAL_WORD);
    uv_out = load_uv(push.vertices, uint(gl_VertexIndex));
    if ((flags & GPU_VIRTUAL_PAGE_RENDER) == 0u)
    {
        gl_Position = vec4(2.0, 2.0, 0.0, 1.0);
        gl_ClipDistance[0] = -1.0;
        gl_ClipDistance[1] = -1.0;
        gl_ClipDistance[2] = -1.0;
        gl_ClipDistance[3] = -1.0;
        return;
    }
    const GfxRendererVirtualShadow shadow = load_virtual_shadow(push.constants, push.shadow_word);
    const vec3 toward = gfx_load_renderer_shadow(push.constants, push.shadow_word).light_direction;
    const vec3 world = apply_model(load_model(push.instances, instance), load_position(push.vertices, uint(gl_VertexIndex)));
    const vec2 local = virtual_texel(shadow, level, world) - vec2(page) * float(RENDERER_VIRTUAL_PAGE_TEXELS);
    const uint physical = flags & GPU_VIRTUAL_PAGE_PHYSICAL_MASK;
    const vec2 corner = vec2(float(physical % RENDERER_VIRTUAL_POOL_PAGES_ACROSS), float(physical / RENDERER_VIRTUAL_POOL_PAGES_ACROSS)) *
                        float(RENDERER_VIRTUAL_PAGE_TEXELS);
    gl_Position = vec4((corner + local) / float(VIRTUAL_POOL_TEXELS) * 2.0 - 1.0, virtual_depth(toward, level, world), 1.0);
    gl_ClipDistance[0] = local.x;
    gl_ClipDistance[1] = float(RENDERER_VIRTUAL_PAGE_TEXELS) - local.x;
    gl_ClipDistance[2] = local.y;
    gl_ClipDistance[3] = float(RENDERER_VIRTUAL_PAGE_TEXELS) - local.y;
}
