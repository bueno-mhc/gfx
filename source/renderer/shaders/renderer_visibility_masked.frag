#version 460
#extension GL_GOOGLE_include_directive : require
// The visibility buffer of the masked lists: the material's opacity (factor × base color texture) tested against its cutoff, the
// fragment discarded below it; then the instance plus one and the triangle.
#define GFX_RENDERER_READ_ONLY
#include "gfx/renderer/scene.glsl"
#include "gfx/renderer/virtual_texture.glsl"

layout(push_constant) uniform Push
{
    uint constants;
    uint view_word;
    uint instances;
    uint vertices;
    uint materials;
} push;

layout(location = 0) flat in uint instance_in;
layout(location = 1) flat in uint material_in;
layout(location = 2) in vec2 uv_in;
layout(location = 0) out uvec2 visibility;

void main()
{
    const uint word = material_in * GFX_RENDERER_MATERIAL_WORDS;
    float opacity = load_float(push.materials, word + GFX_RENDERER_MATERIAL_BASE_COLOR_WORD + 3u);
    const GfxRendererTextureSlot slot = load_texture_slot(push.materials, material_in, TEXTURE_SLOT_BASE_COLOR);
    const vec2 uv_dx = dFdx(uv_in);
    const vec2 uv_dy = dFdy(uv_in);
    if (slot.image_index != NO_TEXTURE && (slot.image_index & RENDERER_TEXTURE_VIRTUAL) != 0u)
    {
        // A virtual texture (no feedback here: the resolve's asks for what is seen).
        const uint table = load_word(push.constants, push.view_word + GFX_RENDERER_VIEW_VIRTUAL_TEXTURE_TABLE_WORD);
        const uint sets = load_word(push.constants, push.view_word + GFX_RENDERER_VIEW_VIRTUAL_TEXTURE_SETS_WORD);
        VirtualTile wanted;
        opacity *= virtual_texture_sample_slot(table, sets, slot.image_index, slot.sampler_index, slot_uv(slot, uv_in), slot_uv_derivative(slot, uv_dx),
                                               slot_uv_derivative(slot, uv_dy), wanted).a;
    }
    else if (slot.image_index != NO_TEXTURE)
    {
        opacity *= texture(sampler2D(gfx_sampled_images[nonuniformEXT(slot.image_index)], gfx_samplers[nonuniformEXT(slot.sampler_index)]), slot_uv(slot, uv_in)).a;
    }
    if (opacity < load_float(push.materials, word + GFX_RENDERER_MATERIAL_ALPHA_CUTOFF_WORD))
    {
        discard;
    }
    visibility = uvec2(instance_in + 1u, uint(gl_PrimitiveID));
}
