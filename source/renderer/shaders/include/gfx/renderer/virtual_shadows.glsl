// Virtual shadow maps (render-design.md R7): the clipmap's levels, their pages and how a point is found in them. Included after
// gfx/renderer/scene.glsl by the passes that mark, draw and read the pages, so that each finds a point where the others put it.
//
// A level is a window of RENDERER_VIRTUAL_LEVEL_PAGES² pages of RENDERER_VIRTUAL_PAGE_TEXELS² texels around the first view's
// camera, on the light's plane: a point p (relative to the frame's origin) is at virtual texel
// ((p · right, p · down) − origin) / texel_size of the window, and at depth 0.5 + (p · toward − depth_center) × depth_scale (toward
// the light: larger, as reversed depth). The window's pages wrap around the page table's slots (slot = world page mod the pages
// across), so a window that moves keeps the pages it still covers.
#ifndef GFX_RENDERER_VIRTUAL_SHADOWS_GLSL
#define GFX_RENDERER_VIRTUAL_SHADOWS_GLSL

// No level holds the point (beyond the clipmap: lit).
#define NO_VIRTUAL_LEVEL 0xFFFFFFFFu

// Virtual texels across a level.
#define VIRTUAL_LEVEL_TEXELS (RENDERER_VIRTUAL_LEVEL_PAGES * RENDERER_VIRTUAL_PAGE_TEXELS)

// Texels across the physical pool.
#define VIRTUAL_POOL_TEXELS (RENDERER_VIRTUAL_POOL_PAGES_ACROSS * RENDERER_VIRTUAL_PAGE_TEXELS)

// The virtual shadow map's record in the frame's constants (after the shadows' record and the cascades').
uint virtual_shadow_word(uint shadow_word)
{
    return shadow_word + RENDERER_SHADOW_WORDS + RENDERER_MAXIMUM_CASCADES * RENDERER_SHADOW_CASCADE_WORDS;
}

// Level `level`'s record.
uint virtual_level_word(uint shadow_word, uint level)
{
    return virtual_shadow_word(shadow_word) + RENDERER_VIRTUAL_SHADOW_WORDS + level * RENDERER_VIRTUAL_LEVEL_WORDS;
}

// The changed instances' bounding spheres (center xyz, radius), after the level records.
uint virtual_invalidation_word(uint shadow_word)
{
    return virtual_level_word(shadow_word, RENDERER_MAXIMUM_VIRTUAL_LEVELS);
}

GfxRendererVirtualShadow load_virtual_shadow(uint constants, uint shadow_word)
{
    return gfx_load_renderer_virtual_shadow(constants, virtual_shadow_word(shadow_word));
}

GfxRendererVirtualShadowLevel load_virtual_level(uint constants, uint shadow_word, uint level)
{
    return gfx_load_renderer_virtual_shadow_level(constants, virtual_level_word(shadow_word, level));
}

// Point `position`'s virtual texel in the level's window (texel i covers [i, i + 1)).
vec2 virtual_texel(GfxRendererVirtualShadow shadow, GfxRendererVirtualShadowLevel level, vec3 position)
{
    precise const vec2 plane = vec2(dot(position, shadow.right), dot(position, shadow.down)) - level.origin;
    precise const vec2 texel = plane * level.inverse_texel_size;
    return texel;
}

// Point `position`'s depth in the level (toward the light: larger).
float virtual_depth(vec3 toward, GfxRendererVirtualShadowLevel level, vec3 position)
{
    precise const float depth = 0.5 + (dot(position, toward) - level.depth_center) * level.depth_scale;
    return depth;
}

// The page table entry of the window's page `page` (0 to RENDERER_VIRTUAL_LEVEL_PAGES − 1 each way) in level `level_index`.
uint virtual_entry(GfxRendererVirtualShadowLevel level, uint level_index, ivec2 page)
{
    const ivec2 world = ivec2(int(level.first_page_x), int(level.first_page_y)) + page;
    const ivec2 slot = world & ivec2(int(RENDERER_VIRTUAL_LEVEL_PAGES) - 1);
    return level_index * RENDERER_VIRTUAL_LEVEL_ENTRIES + uint(slot.y) * RENDERER_VIRTUAL_LEVEL_PAGES + uint(slot.x);
}

// The point moved by the biases (texels of the level): along its normal and toward the light.
vec3 virtual_biased(GfxRendererShadow shadow, GfxRendererVirtualShadowLevel level, vec3 position, vec3 normal)
{
    return position + normal * (shadow.normal_bias * level.texel_size) + shadow.light_direction * (shadow.depth_bias * level.texel_size);
}

// The texels the filter, a bilinear texel and a half for the rasterization and the biases need around a point.
float virtual_margin(GfxRendererShadow shadow)
{
    return shadow.filter_radius + 1.5 + shadow.normal_bias + shadow.depth_bias;
}

// The level a point with a pixel footprint of `footprint` meters reads: the finest whose texels are at least that large (or the
// coarsest), moved to coarser ones until the window holds the point with `margin` texels to spare; NO_VIRTUAL_LEVEL when none does.
uint virtual_level(uint constants, uint shadow_word, GfxRendererVirtualShadow shadow, vec3 position, float footprint, float margin)
{
    uint level = 0u;
    while (level + 1u < shadow.levels && load_virtual_level(constants, shadow_word, level).texel_size < footprint)
    {
        ++level;
    }
    for (; level < shadow.levels; ++level)
    {
        const vec2 texel = virtual_texel(shadow, load_virtual_level(constants, shadow_word, level), position);
        if (texel.x >= margin && texel.y >= margin && texel.x <= float(VIRTUAL_LEVEL_TEXELS) - margin && texel.y <= float(VIRTUAL_LEVEL_TEXELS) - margin)
        {
            return level;
        }
    }
    return NO_VIRTUAL_LEVEL;
}

// The world-space size of pixel `pixel` (of a `size` image) at depth `depth`: the distance to its neighbor's point at that depth.
float virtual_footprint(mat4 inverse_view_projection, uvec2 pixel, uvec2 size, float depth, vec3 position)
{
    const vec2 device = (vec2(pixel) + vec2(1.5, 0.5)) / vec2(size) * 2.0 - 1.0;
    const vec4 point = inverse_view_projection * vec4(device, depth, 1.0);
    return distance(point.xyz / point.w, position);
}

#endif
