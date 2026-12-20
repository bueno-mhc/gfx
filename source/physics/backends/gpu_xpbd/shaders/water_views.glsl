// What the passes that show the water share (docs/water-design.md A9 to A11): water_render.comp, water_debug.comp,
// water_query.comp. They read the water's state as the step left it and write buffers of their own only: the simulation is
// the same, to the last bit, whatever they show.
//
// Cells are found by their place in the world, never through a tile's ghost cells (those are a moment old at a step's end), so
// that what two tiles show at a place they share is the same, whatever their levels.
#ifndef GPU_XPBD_WATER_VIEWS_GLSL
#define GPU_XPBD_WATER_VIEWS_GLSL

#define WATER_VIEWS_PUSH
#include "water.glsl"

#include "water_lookup.glsl"

// The tile of this workgroup, whose cells are found without a search.
bool own_tile = false;
uint own_slot;
uint own_level;
uvec2 own_corner; // its low corner among the cells of its level,
vec2 own_minimum; // and in the world
float own_size;
uvec2 own_cells;

void take_tile(uint slot)
{
    const WaterTile tile = gpu_water_tiles[WATER.tiles].tiles[slot];
    own_tile = true;
    own_slot = slot;
    own_level = tile.level;
    own_size = cell_size_of(tile.level);
    own_corner = uvec2(tile.x, tile.z) * TILE_CELLS;
    own_minimum = vec2(WATER.minimum_x, WATER.minimum_z) + vec2(own_corner) * own_size;
    own_cells = uvec2(tile.cells_x, tile.cells_z);
}

// A cell of the water.
struct Cell
{
    bool found;  // (there is a tile there)
    uint slot;
    uint level;
    uint value;  // its place in a plane
    float size;
    vec2 center;
};

// The cell a place of the world is in.
Cell cell_at(vec2 at)
{
    if (own_tile)
    {
        const vec2 place = (at - own_minimum) / own_size;
        if (all(greaterThanEqual(place, vec2(0.0))) && all(lessThan(place, vec2(own_cells))))
        {
            const uvec2 cell = uvec2(place);
            return Cell(true, own_slot, own_level, value_index(cell.x + HALO_CELLS, cell.y + HALO_CELLS), own_size,
                        center_of(ivec2(own_corner + cell), own_size));
        }
    }
    const TilePlace tile = find_tile(at);
    if (!tile.found)
    {
        return Cell(false, 0U, 0U, 0U, WATER.finest_cell_size, at);
    }
    const uvec2 cell = min(uvec2(max(tile.at, vec2(0.0))), tile.cells - 1U);
    const WaterTile header = gpu_water_tiles[WATER.tiles].tiles[tile.slot];
    return Cell(true, tile.slot, tile.level, cell_value(tile), tile.cell_size, center_of(ivec2(uvec2(header.x, header.z) * TILE_CELLS + cell), tile.cell_size));
}

// The water of a cell.
struct CellWater
{
    bool wet;
    float depth;
    float ground;  // the bed, raised by what stands on it
    float surface; // over the bodies' room
    vec2 velocity;
};

CellWater water_in(Cell cell, uint state)
{
    if (!cell.found)
    {
        return CellWater(false, 0.0, WATER.default_bed, WATER.default_bed, vec2(0.0));
    }
    const float depth = gpu_floats[state].values[state_word(cell.slot, DEPTH, cell.value)];
    const vec2 momentum =
        vec2(gpu_floats[state].values[state_word(cell.slot, MOMENTUM_X, cell.value)], gpu_floats[state].values[state_word(cell.slot, MOMENTUM_Z, cell.value)]);
    const float ground = gpu_floats[WATER.fields].values[field_word(cell.slot, SOLID_BED, cell.value)];
    const float displaced = gpu_floats[WATER.fields].values[field_word(cell.slot, DISPLACEMENT, cell.value)];
    return CellWater(depth > film_depth(WATER.dry_depth) || displaced > 0.0, depth, ground, ground + displaced + depth, water_velocity(depth, momentum, WATER.dry_depth));
}

// The water around a corner of cells (a vertex of the surface).
struct CornerWater
{
    float wet;     // the share of the four quarters around it that are wet
    float surface; // their mean (none wet: a little under the ground)
    vec2 slope;
    float depth;
    vec2 velocity;
};

CornerWater water_around(vec2 corner)
{
    const float quarter = 0.25 * WATER.finest_cell_size;
    CellWater waters[4];
    vec2 centers[4];
    float wet = 0.0;
    float surface = 0.0;
    float depth = 0.0;
    float ground = infinity();
    vec2 discharge = vec2(0.0);
    for (uint side = 0U; side < 4U; ++side)
    {
        const Cell cell = cell_at(corner + quarter * vec2((side & 1U) != 0U ? 1.0 : -1.0, (side & 2U) != 0U ? 1.0 : -1.0));
        waters[side] = water_in(cell, push.state);
        centers[side] = cell.center;
        ground = cell.found ? min(ground, waters[side].ground) : ground;
        if (waters[side].wet)
        {
            wet += 1.0;
            surface += waters[side].surface;
            depth += waters[side].depth;
            discharge += waters[side].depth * waters[side].velocity;
        }
    }
    if (wet == 0.0)
    {
        ground = ground == infinity() ? WATER.default_bed : ground;
        return CornerWater(0.0, ground - quarter, vec2(0.0), 0.0, vec2(0.0));
    }
    surface /= wet;
    // The slope between the centers of the quarters' cells (a dry one: as high as the others).
    float heights[4];
    for (uint side = 0U; side < 4U; ++side)
    {
        heights[side] = waters[side].wet ? waters[side].surface : surface;
    }
    const vec2 spans = 0.5 * vec2(centers[1].x + centers[3].x - centers[0].x - centers[2].x, centers[2].y + centers[3].y - centers[0].y - centers[1].y);
    const vec2 rises = 0.5 * vec2(heights[1] + heights[3] - heights[0] - heights[2], heights[2] + heights[3] - heights[0] - heights[1]);
    const vec2 slope = vec2(spans.x > 0.0 ? rises.x / spans.x : 0.0, spans.y > 0.0 ? rises.y / spans.y : 0.0);
    return CornerWater(0.25 * wet, surface, slope, 0.25 * depth, depth > 0.0 ? discharge / depth : vec2(0.0));
}

bool is_finite(float value)
{
    return (floatBitsToUint(value) & 0x7F800000U) != 0x7F800000U;
}

#endif
