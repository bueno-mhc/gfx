// gfx/assets/virtual_texture.glsl — sampling the virtual textures a gfx::assets::VirtualTextureProvider streams, and writing
// the feedback its update() turns into loads (docs/asset-formats.md "Virtual-texture page tables" and "Virtual-texture
// feedback buffers"). Include it (GL_GOOGLE_include_directive) in shaders using the graphics library's bindless table: set 0,
// binding 0 sampled images, 2 samplers, 3 storage buffers. It enables GL_EXT_nonuniform_qualifier.
//
//   uint table = push.page_table;   // the storage-buffer index of VirtualTextureProvider::current_page_table() this frame
//   float lod = gfx_virtual_texture_lod(table, texture, dFdx(uv), dFdy(uv));         // the provider's mip bias included
//   GfxVirtualTile wanted;
//   vec4 albedo = gfx_virtual_texture_sample(table, texture, 0u, push.sampler, uv, lod, wanted);
//   if (gfx_virtual_texture_feedback_turn(uvec2(gl_FragCoord.xy), push.frame, 8u))
//       gfx_virtual_texture_feedback(push.feedback, wanted);   // VirtualTextureFeedbackReadback::shader_index(frame)
//
// The sampler filters linearly with CLAMP_TO_EDGE addressing and no mip levels (the pools have one level): a tile's border
// holds what bilinear filtering reads past its core (the neighbors' texels, or the texture's edge repeated or wrapped), so
// samples are seamless. While a tile is missing its page-table entry maps its finest resident ancestor, sampled at the same
// coordinates (the mapped level is reported); a texture that is not READY has entries mapping nothing: sampling gives 0.
// Filtering: bilinear within a level, trilinear between two (gfx_virtual_texture_sample); no anisotropy.
#ifndef GFX_ASSETS_VIRTUAL_TEXTURE_GLSL
#define GFX_ASSETS_VIRTUAL_TEXTURE_GLSL

#extension GL_EXT_nonuniform_qualifier : require

// Constants of gfx.assets.enums (the C++ tests compare them with these definitions).
#define GFX_VIRTUAL_TEXTURE_TABLE_HEADER_WORDS 16u
#define GFX_VIRTUAL_TEXTURE_POOL_RECORD_WORDS 16u
#define GFX_VIRTUAL_TEXTURE_POOL_RECORD_IMAGES_WORD 8u
#define GFX_VIRTUAL_TEXTURE_RECORD_WORDS 32u
#define GFX_VIRTUAL_TEXTURE_RECORD_LEVELS_WORD 8u
#define GFX_VIRTUAL_TEXTURE_BORDER 4u
#define GFX_VIRTUAL_PAGE_VALID 0x80000000u
#define GFX_VIRTUAL_PAGE_LEVEL_SHIFT 24u
#define GFX_VIRTUAL_PAGE_SLOT_MASK 0x00FFFFFFu
#define GFX_VIRTUAL_TEXTURE_FEEDBACK_HEADER_WORDS 4u
#define GFX_VIRTUAL_TEXTURE_ADDRESS_WRAP 1u

// The page table: header (word 3: first texture record; word 5: mip bias), pool records, texture records, entries.
layout(set = 0, binding = 3, std430) readonly buffer GfxVirtualPageTable
{
    uint words[];
} gfx_virtual_page_tables[];

// A feedback buffer: entries appended (also past the capacity), the capacity, two reserved words, then the entries.
layout(set = 0, binding = 3, std430) buffer GfxVirtualFeedback
{
    uint appended;
    uint capacity;
    uint reserved_0;
    uint reserved_1;
    uvec2 entries[];
} gfx_virtual_feedback_buffers[];

// The pools' texture arrays (one per layer of each pool) and the samplers.
layout(set = 0, binding = 0) uniform texture2DArray gfx_virtual_texture_pools[];
layout(set = 0, binding = 2) uniform sampler gfx_virtual_texture_samplers[];

// Word @p word of page table @p table.
uint gfx_virtual_word(uint table, uint word)
{
    return gfx_virtual_page_tables[nonuniformEXT(table)].words[word];
}

// The mip bias the provider applies (raised under memory pressure).
uint gfx_virtual_texture_bias(uint table)
{
    return gfx_virtual_word(table, 5u);
}

// A virtual texture's record: its size, tile size, levels, pool, address mode (0 CLAMP, 1 WRAP), layers, and the word it
// begins at (its levels' first entries follow at GFX_VIRTUAL_TEXTURE_RECORD_LEVELS_WORD).
struct GfxVirtualTextureRecord
{
    uint width;
    uint height;
    uint tile_size;
    uint levels;
    uint pool;
    uint address;
    uint layers;
    uint base;
};

GfxVirtualTextureRecord gfx_virtual_texture_record(uint table, uint texture)
{
    GfxVirtualTextureRecord record;
    record.base = gfx_virtual_word(table, 3u) + texture * GFX_VIRTUAL_TEXTURE_RECORD_WORDS;
    record.width = gfx_virtual_word(table, record.base + 0u);
    record.height = gfx_virtual_word(table, record.base + 1u);
    record.tile_size = gfx_virtual_word(table, record.base + 2u);
    record.levels = gfx_virtual_word(table, record.base + 3u);
    record.pool = gfx_virtual_word(table, record.base + 4u);
    record.address = gfx_virtual_word(table, record.base + 5u);
    record.layers = gfx_virtual_word(table, record.base + 6u);
    return record;
}

// Texels across (or down) level @p level of a dimension of @p size texels: halved, rounded down, at least 1.
uint gfx_virtual_level_size(uint size, uint level)
{
    return level >= 32u ? 1u : max(1u, size >> level);
}

// Tiles across (or down) that level: virtual_level_tiles() of the C++ side.
uint gfx_virtual_level_tiles(uint size, uint tile_size, uint level)
{
    return (gfx_virtual_level_size(size, level) + tile_size - 1u) / tile_size;
}

// The column (or row) at level @p to of the tile holding what tile @p coordinate of level @p from shows: virtual_tile_ancestor()
// of the C++ side, the formula the provider's fallbacks follow.
uint gfx_virtual_tile_ancestor(uint coordinate, uint from, uint to, uint size, uint tile_size)
{
    uint shift = to - from;
    return min(shift >= 32u ? 0u : coordinate >> shift, gfx_virtual_level_tiles(size, tile_size, to) - 1u);
}

// Where a sample of a virtual texture is read.
struct GfxVirtualTile
{
    bool valid;         // whether the entry maps a tile (false: no such texture, or not READY)
    uint texture;       // the texture's index
    uint level;         // the level wanted (clamped to the texture's levels): what feedback asks for
    uvec2 tile;         // the tile wanted at that level
    uint mapped_level;  // the level of the tile read: the wanted level, or an ancestor's while the wanted tile is missing
    uint pool;          // the pool holding the tile read
    uint layer;         // the array layer of the pool's textures holding its slot
    uvec2 corner;       // the texel of that layer where the slot's core begins (past the border)
    vec2 local;         // the position read within the mapped tile's core, in its level's texels
    vec2 atlas;         // the size of the pool's textures' layers, in texels
};

GfxVirtualTile gfx_virtual_tile_none(uint texture)
{
    GfxVirtualTile tile;
    tile.valid = false;
    tile.texture = texture;
    tile.level = 0u;
    tile.tile = uvec2(0u);
    tile.mapped_level = 0u;
    tile.pool = 0u;
    tile.layer = 0u;
    tile.corner = uvec2(0u);
    tile.local = vec2(0.0);
    tile.atlas = vec2(1.0);
    return tile;
}

// Follows entry @p page of tile result.tile of level result.level to its pool slot. The position read in the mapped tile:
// @p fraction (0 to 1 across the texture) at the mapped level's size or, with @p texel_centers, texel @p texel of the wanted
// level halved to the mapped level (clamped to it).
void gfx_virtual_tile_resolve(uint table, GfxVirtualTextureRecord record, uint page, vec2 fraction, bool texel_centers, uvec2 texel, inout GfxVirtualTile result)
{
    uint mapped = (page >> GFX_VIRTUAL_PAGE_LEVEL_SHIFT) & 0x1Fu;
    uint slot = page & GFX_VIRTUAL_PAGE_SLOT_MASK;
    uint tile_size = record.tile_size;
    uvec2 ancestor = uvec2(gfx_virtual_tile_ancestor(result.tile.x, result.level, mapped, record.width, tile_size),
                           gfx_virtual_tile_ancestor(result.tile.y, result.level, mapped, record.height, tile_size));
    uvec2 mapped_size = uvec2(gfx_virtual_level_size(record.width, mapped), gfx_virtual_level_size(record.height, mapped));
    if (texel_centers)
    {
        // A texel of the wanted level: the ancestor's texel holding it (halved per level, clamped to the level).
        uint shift = mapped - result.level;
        uvec2 shifted = shift >= 32u ? uvec2(0u) : texel >> shift;
        result.local = vec2(min(shifted, mapped_size - 1u) - ancestor * tile_size);
    }
    else
    {
        result.local = fraction * vec2(mapped_size) - vec2(ancestor * tile_size);
    }
    uint pool_record = GFX_VIRTUAL_TEXTURE_TABLE_HEADER_WORDS + record.pool * GFX_VIRTUAL_TEXTURE_POOL_RECORD_WORDS;
    uint across = gfx_virtual_word(table, pool_record + 0u);
    uint down = gfx_virtual_word(table, pool_record + 1u);
    uint stored = gfx_virtual_word(table, pool_record + 3u);
    uint per_layer = across * down;
    uint within = slot % per_layer;
    result.valid = true;
    result.mapped_level = mapped;
    result.pool = record.pool;
    result.layer = slot / per_layer;
    result.corner = uvec2(within % across, within / across) * stored + uvec2(GFX_VIRTUAL_TEXTURE_BORDER);
    result.atlas = vec2(float(gfx_virtual_word(table, pool_record + 6u)), float(gfx_virtual_word(table, pool_record + 7u)));
}

// Where texture @p texture is read at @p uv (0 to 1 across the texture; wrapped or clamped by its address mode) on level
// @p level (clamped to its levels; the mip bias is not added: gfx_virtual_texture_lod() adds it).
GfxVirtualTile gfx_virtual_texture_locate(uint table, uint texture, vec2 uv, int level)
{
    GfxVirtualTile result = gfx_virtual_tile_none(texture);
    if (texture >= gfx_virtual_word(table, 0u))
    {
        return result;
    }
    GfxVirtualTextureRecord record = gfx_virtual_texture_record(table, texture);
    if (record.levels == 0u)
    {
        return result;
    }
    uint wanted = uint(clamp(level, 0, int(record.levels) - 1));
    vec2 fraction = record.address == GFX_VIRTUAL_TEXTURE_ADDRESS_WRAP ? fract(uv) : clamp(uv, vec2(0.0), vec2(1.0));
    uvec2 tiles = uvec2(gfx_virtual_level_tiles(record.width, record.tile_size, wanted), gfx_virtual_level_tiles(record.height, record.tile_size, wanted));
    vec2 texel = fraction * vec2(float(gfx_virtual_level_size(record.width, wanted)), float(gfx_virtual_level_size(record.height, wanted)));
    result.level = wanted;
    result.tile = min(uvec2(floor(texel / float(record.tile_size))), tiles - 1u);
    uint entry = gfx_virtual_word(table, record.base + GFX_VIRTUAL_TEXTURE_RECORD_LEVELS_WORD + wanted) + result.tile.y * tiles.x + result.tile.x;
    uint page = gfx_virtual_word(table, entry);
    if ((page & GFX_VIRTUAL_PAGE_VALID) == 0u)
    {
        return result;
    }
    gfx_virtual_tile_resolve(table, record, page, fraction, false, uvec2(0u), result);
    return result;
}

// Where texel @p texel of level @p level of texture @p texture is (a texel past the level is clamped to it): for exact reads
// with gfx_virtual_texture_fetch(). A missing tile's texel is its ancestor's texel holding it (coordinates halved per level).
GfxVirtualTile gfx_virtual_texture_locate_texel(uint table, uint texture, uvec2 texel, int level)
{
    GfxVirtualTile result = gfx_virtual_tile_none(texture);
    if (texture >= gfx_virtual_word(table, 0u))
    {
        return result;
    }
    GfxVirtualTextureRecord record = gfx_virtual_texture_record(table, texture);
    if (record.levels == 0u)
    {
        return result;
    }
    uint wanted = uint(clamp(level, 0, int(record.levels) - 1));
    uvec2 size = uvec2(gfx_virtual_level_size(record.width, wanted), gfx_virtual_level_size(record.height, wanted));
    uvec2 clamped = min(texel, size - 1u);
    uvec2 tiles = uvec2(gfx_virtual_level_tiles(record.width, record.tile_size, wanted), gfx_virtual_level_tiles(record.height, record.tile_size, wanted));
    result.level = wanted;
    result.tile = clamped / record.tile_size;
    uint entry = gfx_virtual_word(table, record.base + GFX_VIRTUAL_TEXTURE_RECORD_LEVELS_WORD + wanted) + result.tile.y * tiles.x + result.tile.x;
    uint page = gfx_virtual_word(table, entry);
    if ((page & GFX_VIRTUAL_PAGE_VALID) == 0u)
    {
        return result;
    }
    gfx_virtual_tile_resolve(table, record, page, vec2(0.0), true, clamped, result);
    return result;
}

// The coordinates (normalized, in the pool's layer) @p tile reads at.
vec2 gfx_virtual_tile_coordinates(GfxVirtualTile tile)
{
    return (vec2(tile.corner) + tile.local) / tile.atlas;
}

// Layer @p layer of the texture at @p tile, filtered by sampler @p sampler_index (bilinear; 0 when @p tile is not valid).
vec4 gfx_virtual_texture_sample_tile(uint table, GfxVirtualTile tile, uint layer, uint sampler_index)
{
    if (!tile.valid)
    {
        return vec4(0.0);
    }
    uint image = gfx_virtual_word(table, GFX_VIRTUAL_TEXTURE_TABLE_HEADER_WORDS + tile.pool * GFX_VIRTUAL_TEXTURE_POOL_RECORD_WORDS + GFX_VIRTUAL_TEXTURE_POOL_RECORD_IMAGES_WORD + layer);
    return textureLod(sampler2DArray(gfx_virtual_texture_pools[nonuniformEXT(image)], gfx_virtual_texture_samplers[nonuniformEXT(sampler_index)]),
                      vec3(gfx_virtual_tile_coordinates(tile), float(tile.layer)), 0.0);
}

// Layer @p layer's texel at @p tile (from gfx_virtual_texture_locate_texel(); 0 when @p tile is not valid).
vec4 gfx_virtual_texture_fetch(uint table, GfxVirtualTile tile, uint layer, uint sampler_index)
{
    if (!tile.valid)
    {
        return vec4(0.0);
    }
    uint image = gfx_virtual_word(table, GFX_VIRTUAL_TEXTURE_TABLE_HEADER_WORDS + tile.pool * GFX_VIRTUAL_TEXTURE_POOL_RECORD_WORDS + GFX_VIRTUAL_TEXTURE_POOL_RECORD_IMAGES_WORD + layer);
    ivec2 at = ivec2(tile.corner) + ivec2(floor(tile.local));
    return texelFetch(sampler2DArray(gfx_virtual_texture_pools[nonuniformEXT(image)], gfx_virtual_texture_samplers[nonuniformEXT(sampler_index)]), ivec3(at, int(tile.layer)), 0);
}

// The level of detail of a sample whose coordinates change by @p uv_dx and @p uv_dy a pixel (dFdx(uv), dFdy(uv)): log2 of the
// larger footprint in level 0's texels, plus the provider's mip bias.
float gfx_virtual_texture_lod(uint table, uint texture, vec2 uv_dx, vec2 uv_dy)
{
    GfxVirtualTextureRecord record = gfx_virtual_texture_record(table, texture);
    vec2 size = vec2(float(record.width), float(record.height));
    vec2 dx = uv_dx * size;
    vec2 dy = uv_dy * size;
    float footprint = max(dot(dx, dx), dot(dy, dy));
    return 0.5 * log2(max(footprint, 1.0e-20)) + float(gfx_virtual_texture_bias(table));
}

// Layer @p layer of texture @p texture at @p uv, level of detail @p lod: trilinear between the levels below and above lod
// (bilinear at lod's level when it is a whole number or the last level). @p wanted: the finer level's tile, for feedback.
vec4 gfx_virtual_texture_sample(uint table, uint texture, uint layer, uint sampler_index, vec2 uv, float lod, out GfxVirtualTile wanted)
{
    float clamped = max(lod, 0.0);
    int finer = int(floor(clamped));
    float blend = clamped - float(finer);
    wanted = gfx_virtual_texture_locate(table, texture, uv, finer);
    vec4 first = gfx_virtual_texture_sample_tile(table, wanted, layer, sampler_index);
    if (blend == 0.0 || !wanted.valid || uint(finer) + 1u >= gfx_virtual_word(table, gfx_virtual_word(table, 3u) + texture * GFX_VIRTUAL_TEXTURE_RECORD_WORDS + 3u))
    {
        return first;
    }
    GfxVirtualTile coarser = gfx_virtual_texture_locate(table, texture, uv, finer + 1);
    return mix(first, gfx_virtual_texture_sample_tile(table, coarser, layer, sampler_index), blend);
}

// Appends the tile @p tile wanted to feedback buffer @p feedback_buffer (its storage-buffer index): two words, the texture's index
// (bits 0–15) and the level (bits 16–23), the tile's column (bits 0–15) and row (bits 16–31). Past the capacity the entry is
// counted, not written.
void gfx_virtual_texture_feedback(uint feedback_buffer, GfxVirtualTile tile)
{
    uint index = atomicAdd(gfx_virtual_feedback_buffers[nonuniformEXT(feedback_buffer)].appended, 1u);
    if (index < gfx_virtual_feedback_buffers[nonuniformEXT(feedback_buffer)].capacity)
    {
        gfx_virtual_feedback_buffers[nonuniformEXT(feedback_buffer)].entries[index] =
            uvec2((tile.texture & 0xFFFFu) | ((tile.level & 0xFFu) << 16u), (tile.tile.x & 0xFFFFu) | ((tile.tile.y & 0xFFFFu) << 16u));
    }
}

// Whether the invocation at @p pixel writes feedback in frame @p frame: one pixel of each @p period × @p period square per
// frame, each pixel of the square in turn (period² frames cover every pixel), so feedback stays a few entries per square.
bool gfx_virtual_texture_feedback_turn(uvec2 pixel, uint frame, uint period)
{
    uint cells = period * period;
    return (pixel.y % period) * period + pixel.x % period == frame % cells;
}

#endif
