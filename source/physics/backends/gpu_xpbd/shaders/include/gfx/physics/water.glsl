// gfx/physics/water.glsl - what the water of a GPU physics world gives a renderer (gfx.physics.gpu_xpbd: Water::render_data(),
// Water::debug_data()), for the application's shaders: the surface tile by tile (a grid of GFX_WATER_TILE_VERTICES squared
// vertices each, without cracks between tiles of different levels), the curtains of water falling over weirs and drops, the
// debug heatmap of the cells and the debug lines. The buffers are read through the graphics library's bindless storage
// buffers (set 0, binding 3) at the indices the C++ side gives; the layouts are written by water_views.glsl's passes.
//
// Drawing the surface: an instance per tile (WaterRenderData::tile_count), the indices of water_grid_indices():
//   GfxWaterTile tile = gfx_water_tile(push.tiles, gl_InstanceIndex);
//   GfxWaterVertex vertex = gfx_water_vertex(push.vertices, tile, gl_VertexIndex);
//   gl_Position = push.view_projection * vec4(vertex.position, 1.0);
// Drawing the curtains: draw_indirect() with WaterRenderData::curtain_arguments,
//   GfxWaterCurtain curtain = gfx_water_curtain(push.curtains, gl_InstanceIndex);
//   vec3 position = gfx_water_curtain_vertex(curtain, gl_VertexIndex, uv);
#ifndef GFX_PHYSICS_WATER_GLSL
#define GFX_PHYSICS_WATER_GLSL

#extension GL_EXT_nonuniform_qualifier : require

// The constants of gfx.physics.enums (WATER_...).
#define GFX_WATER_TILE_CELLS 32u
#define GFX_WATER_TILE_VERTICES 33u
#define GFX_WATER_TILE_WORDS 8u
#define GFX_WATER_VERTEX_WORDS 5u
#define GFX_WATER_CURTAIN_WORDS 12u
#define GFX_WATER_CURTAIN_SEGMENTS 8u
#define GFX_WATER_LINE_WORDS 4u

layout(set = 0, binding = 3, std430) readonly buffer GfxWaterWordBuffer
{
    uint words[];
} gfx_water_words[];

// ===================================================================================================== the surface

// A tile of the surface.
struct GfxWaterTile
{
    vec2 minimum;      // its low corner (x and z)
    float cell_size;
    uint level;        // of the quadtree: 0 the finest
    uint first_vertex; // the first word of its vertices
    uvec2 cells;       // of it inside the water's domain
    uint first_cell;   // the first word of its cells in the heatmap
};

GfxWaterTile gfx_water_tile(uint tiles, uint index)
{
    const uint word = index * GFX_WATER_TILE_WORDS;
    GfxWaterTile tile;
    tile.minimum = vec2(uintBitsToFloat(gfx_water_words[tiles].words[word]), uintBitsToFloat(gfx_water_words[tiles].words[word + 1u]));
    tile.cell_size = uintBitsToFloat(gfx_water_words[tiles].words[word + 2u]);
    tile.level = gfx_water_words[tiles].words[word + 3u];
    tile.first_vertex = gfx_water_words[tiles].words[word + 4u];
    const uint cells = gfx_water_words[tiles].words[word + 5u];
    tile.cells = uvec2(cells & 0xFFFFu, cells >> 16u);
    tile.first_cell = gfx_water_words[tiles].words[word + 6u];
    return tile;
}

// A vertex of the surface.
struct GfxWaterVertex
{
    vec3 position;
    vec3 normal;
    vec2 velocity; // of the water, along x and z, in m/s
    float depth;   // in meters
    float froude;  // its speed over that of its waves: above 1 the water shoots
    float shore;   // 1 beside dry ground, a shore or something standing out of the water, 0 two cells away from it
    float wet;     // the share of the cells around it that are wet (0: it lies under the ground)
};

GfxWaterVertex gfx_water_vertex(uint vertices, GfxWaterTile tile, uint index)
{
    const uvec2 place = min(uvec2(index % GFX_WATER_TILE_VERTICES, index / GFX_WATER_TILE_VERTICES), tile.cells);
    const uint word = tile.first_vertex + (place.y * GFX_WATER_TILE_VERTICES + place.x) * GFX_WATER_VERTEX_WORDS;
    GfxWaterVertex vertex;
    const vec2 at = tile.minimum + vec2(place) * tile.cell_size;
    vertex.position = vec3(at.x, uintBitsToFloat(gfx_water_words[vertices].words[word]), at.y);
    const vec2 slope = unpackHalf2x16(gfx_water_words[vertices].words[word + 1u]);
    vertex.normal = normalize(vec3(-slope.x, 1.0, -slope.y));
    vertex.velocity = unpackHalf2x16(gfx_water_words[vertices].words[word + 2u]);
    const vec2 deep = unpackHalf2x16(gfx_water_words[vertices].words[word + 3u]);
    vertex.depth = deep.x;
    vertex.froude = deep.y;
    const vec4 shares = unpackUnorm4x8(gfx_water_words[vertices].words[word + 4u]);
    vertex.shore = shares.x;
    vertex.wet = shares.y;
    return vertex;
}

// ===================================================================================================== curtains

// Water falling over an edge one cell wide.
struct GfxWaterCurtain
{
    vec2 center;   // of the edge (x and z)
    vec2 toward;   // the way it falls (a unit vector)
    float width;   // of the edge
    float top;     // the height it leaves the edge at,
    float bottom;  // and that it falls to
    float speed;   // over the edge, in m/s
    float depth;   // of the water over the edge
    float gravity;
};

GfxWaterCurtain gfx_water_curtain(uint curtains, uint index)
{
    const uint word = index * GFX_WATER_CURTAIN_WORDS;
    GfxWaterCurtain curtain;
    curtain.center = vec2(uintBitsToFloat(gfx_water_words[curtains].words[word]), uintBitsToFloat(gfx_water_words[curtains].words[word + 1u]));
    curtain.toward = vec2(uintBitsToFloat(gfx_water_words[curtains].words[word + 2u]), uintBitsToFloat(gfx_water_words[curtains].words[word + 3u]));
    curtain.width = uintBitsToFloat(gfx_water_words[curtains].words[word + 4u]);
    curtain.top = uintBitsToFloat(gfx_water_words[curtains].words[word + 5u]);
    curtain.bottom = uintBitsToFloat(gfx_water_words[curtains].words[word + 6u]);
    curtain.speed = uintBitsToFloat(gfx_water_words[curtains].words[word + 7u]);
    curtain.depth = uintBitsToFloat(gfx_water_words[curtains].words[word + 8u]);
    curtain.gravity = uintBitsToFloat(gfx_water_words[curtains].words[word + 9u]);
    return curtain;
}

// A vertex of a curtain's sheet (6 * GFX_WATER_CURTAIN_SEGMENTS of them, triangles): along the way thrown water falls. uv: across
// the edge, and down the fall.
vec3 gfx_water_curtain_vertex(GfxWaterCurtain curtain, uint index, out vec2 uv)
{
    const uint corner = index % 6u;
    const uint row = index / 6u + (corner == 2u || corner == 3u || corner == 5u ? 1u : 0u);
    const float side = corner == 1u || corner == 4u || corner == 5u ? 1.0 : 0.0;
    uv = vec2(side, float(row) / float(GFX_WATER_CURTAIN_SEGMENTS));
    const float fall = max(curtain.top - curtain.bottom, 0.0);
    const float seconds = uv.y * sqrt(2.0 * fall / max(curtain.gravity, 1.0e-3));
    const vec2 at = curtain.center + curtain.toward * (curtain.speed * seconds) + vec2(-curtain.toward.y, curtain.toward.x) * ((side - 0.5) * curtain.width);
    return vec3(at.x, curtain.top - 0.5 * curtain.gravity * seconds * seconds, at.y);
}

// ===================================================================================================== debug views

// The heatmap's value in a cell of a tile (WaterDebugData::heat; its range: heat_minimum to heat_maximum).
float gfx_water_heat(uint heat, GfxWaterTile tile, uvec2 cell)
{
    const uvec2 place = min(cell, uvec2(GFX_WATER_TILE_CELLS - 1u));
    return uintBitsToFloat(gfx_water_words[heat].words[tile.first_cell + place.y * GFX_WATER_TILE_CELLS + place.x]);
}

// The cell of a tile a place of the world (x and z) is in.
uvec2 gfx_water_cell(GfxWaterTile tile, vec2 at)
{
    return uvec2(clamp((at - tile.minimum) / tile.cell_size, vec2(0.0), vec2(tile.cells) - 0.5));
}

// A vertex of the debug lines (WaterDebugData::lines, two per line): its place, and its color.
vec3 gfx_water_line_vertex(uint lines, uint index, out vec4 color)
{
    const uint word = index * GFX_WATER_LINE_WORDS;
    color = unpackUnorm4x8(gfx_water_words[lines].words[word + 3u]);
    return vec3(uintBitsToFloat(gfx_water_words[lines].words[word]), uintBitsToFloat(gfx_water_words[lines].words[word + 1u]),
                uintBitsToFloat(gfx_water_words[lines].words[word + 2u]));
}

// A color for a share of a range: dark blue, blue, green, yellow, red.
vec3 gfx_water_palette(float share)
{
    const float place = clamp(share, 0.0, 1.0) * 4.0;
    const vec3 stops[5] = vec3[5](vec3(0.05, 0.05, 0.35), vec3(0.10, 0.45, 0.95), vec3(0.15, 0.80, 0.35), vec3(0.98, 0.85, 0.15), vec3(0.90, 0.12, 0.10));
    const uint low = min(uint(place), 3u);
    return mix(stops[low], stops[low + 1u], place - float(low));
}

#endif
