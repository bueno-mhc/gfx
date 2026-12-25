#version 460
#extension GL_GOOGLE_include_directive : require
// The visibility buffer of the masked lists: the material's opacity (factor × base color texture) tested against its cutoff, the
// fragment discarded below it; then the instance plus one and the triangle.
#define GFX_RENDERER_READ_ONLY
#include "gfx/renderer/scene.glsl"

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
    if (slot.image_index != NO_TEXTURE)
    {
        opacity *= texture(sampler2D(gfx_sampled_images[nonuniformEXT(slot.image_index)], gfx_samplers[nonuniformEXT(slot.sampler_index)]), slot_uv(slot, uv_in)).a;
    }
    if (opacity < load_float(push.materials, word + GFX_RENDERER_MATERIAL_ALPHA_CUTOFF_WORD))
    {
        discard;
    }
    visibility = uvec2(instance_in + 1u, uint(gl_PrimitiveID));
}
