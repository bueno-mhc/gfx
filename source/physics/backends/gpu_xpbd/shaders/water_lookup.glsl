// Which tile of the water holds a place, and the water there (docs/water-design.md A8): the tiles by their level and place
// in a table of open addressing the CPU writes when they change (four words an entry: x, z, level, slot + 1; 0: free).
#ifndef GPU_XPBD_WATER_LOOKUP_GLSL
#define GPU_XPBD_WATER_LOOKUP_GLSL

// A place in a tile: in cells from its low corner.
struct TilePlace
{
    bool found;
    uint slot;
    uint level;
    float cell_size;
    uvec2 cells; // the tile's own, inside the domain
    vec2 at;
};

// (tile_map_entry() in gpu_water.cpp.)
uint tile_map_entry(uvec2 tile, uint level)
{
    uint hash = tile.x * 0x9E3779B1U ^ tile.y * 0x85EBCA77U ^ level * 0xC2B2AE3DU;
    hash ^= hash >> 15U;
    return hash & WATER.tile_map_mask;
}

TilePlace find_tile(vec2 at)
{
    const TilePlace none = TilePlace(false, 0U, 0U, WATER.finest_cell_size, uvec2(0U), vec2(0.0));
    const vec2 finest = (at - vec2(WATER.minimum_x, WATER.minimum_z)) / WATER.finest_cell_size;
    if (!(finest.x >= 0.0 && finest.y >= 0.0 && finest.x < float(WATER.finest_cells_x) && finest.y < float(WATER.finest_cells_z)))
    {
        return none;
    }
    const uvec2 cell = uvec2(finest);
    for (uint level = 0U; level <= WATER.coarsest_level; ++level)
    {
        const uvec2 tile = (cell >> level) / TILE_CELLS;
        uint entry = tile_map_entry(tile, level);
        for (uint probe = 0U; probe <= WATER.tile_map_mask; ++probe)
        {
            const uvec4 found = gpu_word_vectors[WATER.tile_map].values[entry];
            if (found.w == 0U)
            {
                break;
            }
            if (found.x == tile.x && found.y == tile.y && found.z == level)
            {
                const uint slot = found.w - 1U;
                const WaterTile header = gpu_water_tiles[WATER.tiles].tiles[slot];
                const vec2 place = finest / float(1U << level) - vec2(tile * TILE_CELLS);
                return TilePlace(true, slot, level, cell_size_of(level), uvec2(header.cells_x, header.cells_z), place);
            }
            entry = (entry + 1U) & WATER.tile_map_mask;
        }
    }
    return none;
}

// The place, among a plane's values, of the cell holding a place of a tile.
uint cell_value(TilePlace place)
{
    const uvec2 cell = min(uvec2(max(place.at, vec2(0.0))), place.cells - 1U);
    return value_index(cell.x + HALO_CELLS, cell.y + HALO_CELLS);
}

#endif
