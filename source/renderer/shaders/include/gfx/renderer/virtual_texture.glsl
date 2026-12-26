// gfx/renderer/virtual_texture.glsl — the renderer's sampling of virtual textures (render-design.md R9): a VirtualTextureSource names
// a page table in the layout of docs/asset-formats.md "Virtual-texture page tables" (the RENDERER_VIRTUAL_* constants; the bridge
// gfx::renderer_assets checks them against the asset library's), whose pools are texture arrays of one level filtered by a linear,
// clamped sampler: a tile's border holds what bilinear filtering reads past its core. The operations are the asset library's
// gfx/assets/virtual_texture.glsl's, one for one; anisotropic sampling and the streaming feedback are the renderer's. Include it after
// gfx/renderer/scene.glsl.
#ifndef GFX_RENDERER_VIRTUAL_TEXTURE_GLSL
#define GFX_RENDERER_VIRTUAL_TEXTURE_GLSL

// The pools' texture arrays (bindless sampled images seen as arrays).
layout(set = 0, binding = 0) uniform texture2DArray gfx_renderer_virtual_pools[];

uint virtual_word(uint table, uint word)
{
    return gfx_renderer_words[nonuniformEXT(table)].words[word];
}

// A virtual texture's record.
struct VirtualTextureRecord
{
    uint width;
    uint height;
    uint tile_size;
    uint levels;
    uint pool;
    uint address;
    uint base;
};

VirtualTextureRecord virtual_texture_record(uint table, uint texture)
{
    VirtualTextureRecord record;
    record.base = virtual_word(table, 3u) + texture * RENDERER_VIRTUAL_TEXTURE_RECORD_WORDS;
    record.width = virtual_word(table, record.base + 0u);
    record.height = virtual_word(table, record.base + 1u);
    record.tile_size = virtual_word(table, record.base + 2u);
    record.levels = virtual_word(table, record.base + 3u);
    record.pool = virtual_word(table, record.base + 4u);
    record.address = virtual_word(table, record.base + 5u);
    return record;
}

uint virtual_level_size(uint size, uint level)
{
    return level >= 32u ? 1u : max(1u, size >> level);
}

uint virtual_level_tiles(uint size, uint tile_size, uint level)
{
    return (virtual_level_size(size, level) + tile_size - 1u) / tile_size;
}

uint virtual_tile_ancestor(uint coordinate, uint from, uint to, uint size, uint tile_size)
{
    const uint shift = to - from;
    return min(shift >= 32u ? 0u : coordinate >> shift, virtual_level_tiles(size, tile_size, to) - 1u);
}

// Where a sample is read: the tile wanted (for feedback) and the slot of the tile read (the wanted one or its finest resident
// ancestor).
struct VirtualTile
{
    bool valid;
    uint texture;
    uint level;
    uvec2 tile;
    uint pool;
    uint layer;
    vec2 coordinates; // in the pool's layer, normalized
};

VirtualTile virtual_tile_none(uint texture)
{
    VirtualTile tile;
    tile.valid = false;
    tile.texture = texture;
    tile.level = 0u;
    tile.tile = uvec2(0u);
    tile.pool = 0u;
    tile.layer = 0u;
    tile.coordinates = vec2(0.0);
    return tile;
}

// Where texture `texture` is read at `uv` on level `level` (clamped to its levels).
VirtualTile virtual_texture_locate(uint table, uint texture, vec2 uv, int level)
{
    VirtualTile result = virtual_tile_none(texture);
    if (texture >= virtual_word(table, 0u))
    {
        return result;
    }
    const VirtualTextureRecord record = virtual_texture_record(table, texture);
    if (record.levels == 0u)
    {
        return result;
    }
    const uint wanted = uint(clamp(level, 0, int(record.levels) - 1));
    const vec2 fraction = record.address == RENDERER_VIRTUAL_TEXTURE_ADDRESS_WRAP ? fract(uv) : clamp(uv, vec2(0.0), vec2(1.0));
    const uvec2 tiles = uvec2(virtual_level_tiles(record.width, record.tile_size, wanted), virtual_level_tiles(record.height, record.tile_size, wanted));
    const vec2 texel = fraction * vec2(float(virtual_level_size(record.width, wanted)), float(virtual_level_size(record.height, wanted)));
    result.level = wanted;
    result.tile = min(uvec2(floor(texel / float(record.tile_size))), tiles - 1u);
    const uint entry = virtual_word(table, record.base + RENDERER_VIRTUAL_TEXTURE_LEVELS_WORD + wanted) + result.tile.y * tiles.x + result.tile.x;
    const uint page = virtual_word(table, entry);
    if ((page & RENDERER_VIRTUAL_PAGE_VALID) == 0u)
    {
        return result;
    }

    // The mapped tile (an ancestor while the wanted one is missing) and its slot in the pool.
    const uint mapped = (page >> RENDERER_VIRTUAL_PAGE_LEVEL_SHIFT) & 0x1Fu;
    const uint slot = page & RENDERER_VIRTUAL_PAGE_SLOT_MASK;
    const uvec2 ancestor = uvec2(virtual_tile_ancestor(result.tile.x, wanted, mapped, record.width, record.tile_size),
                                 virtual_tile_ancestor(result.tile.y, wanted, mapped, record.height, record.tile_size));
    const uvec2 mapped_size = uvec2(virtual_level_size(record.width, mapped), virtual_level_size(record.height, mapped));
    const vec2 local = fraction * vec2(mapped_size) - vec2(ancestor * record.tile_size);
    const uint pool_record = RENDERER_VIRTUAL_TEXTURE_TABLE_HEADER_WORDS + record.pool * RENDERER_VIRTUAL_TEXTURE_POOL_WORDS;
    const uint across = virtual_word(table, pool_record + 0u);
    const uint down = virtual_word(table, pool_record + 1u);
    const uint stored = virtual_word(table, pool_record + 3u);
    const uint per_layer = across * down;
    const uint within = slot % per_layer;
    const uvec2 corner = uvec2(within % across, within / across) * stored + uvec2(RENDERER_VIRTUAL_TEXTURE_BORDER);
    const vec2 atlas = vec2(float(virtual_word(table, pool_record + 6u)), float(virtual_word(table, pool_record + 7u)));
    result.valid = true;
    result.pool = record.pool;
    result.layer = slot / per_layer;
    result.coordinates = (vec2(corner) + local) / atlas;
    return result;
}

// Layer `layer` of the texture at `tile`, bilinear (0 when `tile` is not valid).
vec4 virtual_texture_sample_tile(uint table, VirtualTile tile, uint layer, uint sampler_index)
{
    if (!tile.valid)
    {
        return vec4(0.0);
    }
    const uint image = virtual_word(table, RENDERER_VIRTUAL_TEXTURE_TABLE_HEADER_WORDS + tile.pool * RENDERER_VIRTUAL_TEXTURE_POOL_WORDS +
                                               RENDERER_VIRTUAL_TEXTURE_POOL_IMAGES_WORD + layer);
    return textureLod(sampler2DArray(gfx_renderer_virtual_pools[nonuniformEXT(image)], gfx_samplers[nonuniformEXT(sampler_index)]),
                      vec3(tile.coordinates, float(tile.layer)), 0.0);
}

// Trilinear between the levels below and above `lod` (bilinear at a whole level or the last); `wanted`: the finer level's tile.
vec4 virtual_texture_trilinear(uint table, uint texture, uint levels, uint layer, uint sampler_index, vec2 uv, float lod, out VirtualTile wanted)
{
    const float clamped = max(lod, 0.0);
    const int finer = int(floor(clamped));
    const float blend = clamped - float(finer);
    wanted = virtual_texture_locate(table, texture, uv, finer);
    const vec4 first = virtual_texture_sample_tile(table, wanted, layer, sampler_index);
    if (blend == 0.0 || !wanted.valid || uint(finer) + 1u >= levels)
    {
        return first;
    }
    const VirtualTile coarser = virtual_texture_locate(table, texture, uv, finer + 1);
    return mix(first, virtual_texture_sample_tile(table, coarser, layer, sampler_index), blend);
}

// How a pixel's footprint is sampled: up to RENDERER_MAXIMUM_ANISOTROPY trilinear samples spread along its major axis (each located
// in its own tile: a pool slot's border bounds what hardware anisotropy may reach), at the level of the major axis divided among
// them, the mip bias of the page table added.
struct VirtualFootprint
{
    vec2 major;    // the major axis, in texture coordinates
    float samples; // how many
    float lod;     // the level each reads
};

// The footprint of a pixel whose coordinates change by `uv_dx`, `uv_dy` on a texture of `size` texels, with mip bias `bias`.
VirtualFootprint virtual_footprint(vec2 size, vec2 uv_dx, vec2 uv_dy, uint bias)
{
    const vec2 dx = uv_dx * size;
    const vec2 dy = uv_dy * size;
    const float length_x = dot(dx, dx);
    const float length_y = dot(dy, dy);
    VirtualFootprint footprint;
    footprint.major = length_x >= length_y ? uv_dx : uv_dy;
    const float major_length = sqrt(max(length_x, length_y));
    const float minor_length = sqrt(min(length_x, length_y));
    // The ratio of the axes rounded up, a little less first: a whole ratio does not round up past itself through rounding errors.
    footprint.samples = clamp(ceil(major_length / max(minor_length, 1.0e-10) - float(RENDERER_ANISOTROPY_TOLERANCE_256THS) / 256.0), 1.0,
                              float(RENDERER_MAXIMUM_ANISOTROPY));
    footprint.lod = log2(max(major_length / footprint.samples, 1.0e-10)) + float(bias);
    return footprint;
}

// Where sample `index` of `footprint` lies from its center.
vec2 virtual_footprint_offset(VirtualFootprint footprint, uint index)
{
    return footprint.major * ((float(index) + 0.5) / footprint.samples - 0.5);
}

// Layer `layer` of texture `texture` at `uv` whose coordinates change by `uv_dx`, `uv_dy` a pixel (the footprint's samples averaged).
// `wanted`: the tile the footprint's center wants at the finer level (for feedback).
vec4 virtual_texture_sample(uint table, uint texture, uint layer, uint sampler_index, vec2 uv, vec2 uv_dx, vec2 uv_dy, out VirtualTile wanted)
{
    wanted = virtual_tile_none(texture);
    if (texture >= virtual_word(table, 0u))
    {
        return vec4(0.0);
    }
    const VirtualTextureRecord record = virtual_texture_record(table, texture);
    const VirtualFootprint footprint = virtual_footprint(vec2(float(record.width), float(record.height)), uv_dx, uv_dy, virtual_word(table, 5u));
    if (footprint.samples == 1.0)
    {
        return virtual_texture_trilinear(table, texture, record.levels, layer, sampler_index, uv, footprint.lod, wanted);
    }
    vec4 sum = vec4(0.0);
    for (uint index = 0u; index < uint(footprint.samples); ++index)
    {
        VirtualTile tile;
        sum += virtual_texture_trilinear(table, texture, record.levels, layer, sampler_index, uv + virtual_footprint_offset(footprint, index), footprint.lod,
                                         tile);
    }
    wanted = virtual_texture_locate(table, texture, uv, int(floor(max(footprint.lod, 0.0))));
    return sum / footprint.samples;
}

// The texture of the UDIM set whose record starts at word `set_base` of set table `sets` at `uv`: the cell of uv's integer part
// (clamped to the set's grid); `within`: uv in that cell (its texture's address mode handles what lies past the grid).
uint virtual_texture_cell(uint sets, uint set_base, vec2 uv, out vec2 within)
{
    const uint columns = virtual_word(sets, set_base + 1u);
    const uint rows = virtual_word(sets, set_base + 2u);
    const ivec2 cell = clamp(ivec2(floor(uv)), ivec2(0), ivec2(int(columns), int(rows)) - 1);
    within = uv - vec2(cell);
    return virtual_word(sets, virtual_word(sets, set_base) + uint(cell.y) * columns + uint(cell.x));
}

// Layer `layer` of UDIM set `set` (of set table `sets`) at `uv`: the footprint of the center's cell (0 when that cell is missing), each
// sample read from its own cell's texture (a missing cell adds 0). `wanted`: the center's tile at the finer level.
vec4 virtual_texture_sample_set(uint table, uint sets, uint set, uint layer, uint sampler_index, vec2 uv, vec2 uv_dx, vec2 uv_dy, out VirtualTile wanted)
{
    wanted = virtual_tile_none(0xFFFFFFFFu);
    if (sets == NO_TEXTURE || set >= virtual_word(sets, 0u))
    {
        return vec4(0.0);
    }
    const uint set_base = RENDERER_UDIM_TABLE_HEADER_WORDS + set * RENDERER_UDIM_SET_WORDS;
    const uint textures = virtual_word(table, 0u);
    vec2 within;
    const uint center = virtual_texture_cell(sets, set_base, uv, within);
    if (center >= textures)
    {
        return vec4(0.0);
    }
    const VirtualTextureRecord record = virtual_texture_record(table, center);
    const VirtualFootprint footprint = virtual_footprint(vec2(float(record.width), float(record.height)), uv_dx, uv_dy, virtual_word(table, 5u));
    if (footprint.samples == 1.0)
    {
        return virtual_texture_trilinear(table, center, record.levels, layer, sampler_index, within, footprint.lod, wanted);
    }
    vec4 sum = vec4(0.0);
    for (uint index = 0u; index < uint(footprint.samples); ++index)
    {
        vec2 sample_within;
        const uint texture = virtual_texture_cell(sets, set_base, uv + virtual_footprint_offset(footprint, index), sample_within);
        if (texture < textures)
        {
            VirtualTile tile;
            sum += virtual_texture_trilinear(table, texture, virtual_texture_record(table, texture).levels, layer, sampler_index, sample_within,
                                             footprint.lod, tile);
        }
    }
    wanted = virtual_texture_locate(table, center, within, int(floor(max(footprint.lod, 0.0))));
    return sum / footprint.samples;
}

// A material slot's virtual texture: image word `image` (RENDERER_TEXTURE_VIRTUAL, maybe RENDERER_TEXTURE_UDIM, the layer, the texture's
// or set's index) through page table `table` and UDIM set table `sets`; 0 without a page table.
vec4 virtual_texture_sample_slot(uint table, uint sets, uint image, uint sampler_index, vec2 uv, vec2 uv_dx, vec2 uv_dy, out VirtualTile wanted)
{
    const uint index = image & 0xFFFFu;
    const uint layer = (image >> RENDERER_VIRTUAL_TEXTURE_LAYER_SHIFT) & 0xFFu;
    wanted = virtual_tile_none(0xFFFFFFFFu);
    if (table == NO_TEXTURE)
    {
        return vec4(0.0);
    }
    if ((image & RENDERER_TEXTURE_UDIM) != 0u)
    {
        return virtual_texture_sample_set(table, sets, index, layer, sampler_index, uv, uv_dx, uv_dy, wanted);
    }
    return virtual_texture_sample(table, index, layer, sampler_index, uv, uv_dx, uv_dy, wanted);
}

// Whether the invocation at `pixel` writes feedback in frame `frame`: one pixel of each RENDERER_FEEDBACK_PERIOD square, in turn.
bool virtual_feedback_turn(uvec2 pixel, uint frame)
{
    return (pixel.y % RENDERER_FEEDBACK_PERIOD) * RENDERER_FEEDBACK_PERIOD + pixel.x % RENDERER_FEEDBACK_PERIOD ==
           frame % (RENDERER_FEEDBACK_PERIOD * RENDERER_FEEDBACK_PERIOD);
}

#ifndef GFX_RENDERER_READ_ONLY
// Appends `tile` (wanted) to streaming feedback buffer `feedback` (counted always, written below its capacity).
void virtual_texture_feedback(uint feedback, VirtualTile tile)
{
    const uint index = atomicAdd(gfx_renderer_words[nonuniformEXT(feedback)].words[0], 1u);
    if (index < gfx_renderer_words[nonuniformEXT(feedback)].words[1])
    {
        const uint word = RENDERER_FEEDBACK_HEADER_WORDS + 2u * index;
        gfx_renderer_words[nonuniformEXT(feedback)].words[word] = (tile.texture & 0xFFFFu) | ((tile.level & 0xFFu) << 16u);
        gfx_renderer_words[nonuniformEXT(feedback)].words[word + 1u] = (tile.tile.x & 0xFFFFu) | ((tile.tile.y & 0xFFFFu) << 16u);
    }
}
#endif

#endif
