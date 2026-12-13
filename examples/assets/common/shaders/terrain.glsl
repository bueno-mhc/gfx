// The virtual-texture example's terrain (terrain.vert, terrain.frag): push constants and the height field, which
// virtual_texture_example.cpp evaluates with the same constants on the CPU (terrain_height()) to color the texture.

layout(push_constant) uniform Push
{
    mat4 view_projection; // world to clip space
    vec4 camera;          // xyz: the camera's position; w: the terrain's size in meters (centered on the origin)
    vec4 fog;             // rgb: the fog's linear color; a: its density per meter
    uint table;           // bindless storage-buffer index of the page table copy this frame reads
    uint texture;         // the terrain's index in the provider (its feedback entries and texture record)
    uint sampler_index;   // bindless sampler index (linear, clamp to edge, no mips)
    uint feedback;        // bindless storage-buffer index of this frame's feedback buffer
    uint frame;           // the frame's number (whose pixel of each square writes feedback)
    uint flags;           // bit 0: write sRGB-encoded colors; bits 1-2: view (0 texture, 1 levels, 2 fallbacks); bit 3: feedback
    uint grid;            // cells along each side of the terrain's grid
    float water_level;    // meters: the water's surface (the ground below it is drawn at it)
} push;

// Meters above the origin of the ground at (x, z): a sum of rotated waves, as terrain_height() on the CPU.
float terrain_height(vec2 p)
{
    float h = 62.0 * sin(0.0031 * p.x + 0.4) * cos(0.0027 * p.y - 0.3);
    h += 30.0 * sin(0.0071 * (0.8 * p.x + 0.6 * p.y) + 1.1);
    h += 15.0 * sin(0.0173 * (0.31 * p.x - 0.95 * p.y) + 1.3) * cos(0.0127 * p.x);
    h += 6.0 * sin(0.043 * p.x + 2.0) * sin(0.037 * p.y + 0.7);
    h += 2.2 * sin(0.101 * (0.7 * p.x + 0.71 * p.y));
    return h;
}
