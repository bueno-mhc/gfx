#version 460
// A generation of the Game of Life as a picture: each cell is a square of pixels_per_cell pixels, in the alive color or
// the dead one. The cells are read from a bindless storage buffer (a word per cell, row by row: 1 alive, 0 dead).
#extension GL_EXT_nonuniform_qualifier : require

// The bindless storage buffers as gfx declares them (set 0, binding 3); only read here.
layout(set = 0, binding = 3) readonly buffer GfxStorageBuffer
{
    uint words[];
} gfx_storage_buffers[];

layout(push_constant) uniform Push
{
    uint cells;           // bindless index of the buffer holding the generation drawn
    uint width;           // cells per row
    uint pixels_per_cell; // side of a cell's square, in pixels
    uint alive_color;     // RGBA8, red in the low byte
    uint dead_color;      // RGBA8, red in the low byte
} push;

layout(location = 0) out vec4 color;

void main()
{
    // gl_FragCoord is the pixel's center: (x + 0.5, y + 0.5), y down from the top row.
    const uvec2 cell = uvec2(gl_FragCoord.xy) / push.pixels_per_cell;
    const bool alive = gfx_storage_buffers[push.cells].words[cell.y * push.width + cell.x] != 0u;

    // n / 255 is written back into the R8G8B8A8_UNORM target as n exactly.
    color = unpackUnorm4x8(alive ? push.alive_color : push.dead_color);
}
