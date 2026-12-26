// The software rasterizer of small clusters of virtualized geometry (render-design.md R8c), shared by renderer_geometry_raster.comp
// (32-bit atomics: the depth first, then the payload where the depth won) and renderer_geometry_raster_wide.comp (one 64-bit atomic
// maximum of depth and payload). The cull put each small cluster (its box a few pixels across, wholly in front of the camera, a solid
// material) in the software list; a workgroup rasterizes one, an invocation a triangle at a time, by the rules of the hardware: the
// vertices snapped to 1/256 pixel, pixel centers at half texels, the top-left fill rule, one-sided triangles front-facing when
// counter-clockwise as seen (negative area in framebuffer coordinates, y down). The raster buffer (the view's, kept from frame to
// frame: zero where nothing is drawn, the merge clears what it reads) holds two words a pixel — the payload (candidate << 8 |
// triangle), then the depth's bits (reversed depth: larger is nearer; 0 is nothing) — then a word per 8 × 8 tile, set when a pixel of
// the tile is drawn: the tile's first pixel appends it to the frame's tile list (a draw's instances), which the merge draws.
#include "gfx/renderer/scene.glsl"

#ifdef GFX_RENDERER_RASTER_WIDE
// The raster buffer as 64-bit words (the bindless storage buffers' array seen with another element type).
layout(set = 0, binding = 3) buffer GfxRendererWideWords
{
    uint64_t words[];
} gfx_renderer_wide_words[];
#endif

layout(local_size_x = 64) in;

layout(push_constant) uniform Push
{
    uint constants;
    uint view_word;
    uint instances;
    uint candidates;
    uint materials;
    uint lists;  // the view's cluster lists: the software list's dispatch in its header, its entries after the draw lists'
    uint raster; // two words a pixel (a 64-bit word: the depth in the high half)
    uint width;
    uint height;
    uint mode;     // renderer_geometry_raster.comp: 0 the depths (and the tiles), 1 the payloads where the depth won
    uint capacity; // candidates a list holds
    uint marks;    // the raster buffer's first tile word
    uint tiles;    // the frame's tiles: a draw's arguments (its instances: the tiles listed), then the list
    uint tiles_across;
} push;

#define TILE_SIZE 8

// Marks the tile of pixel (x, y) drawn: its first pixel lists it.
void mark_tile(int x,
               int y)
{
    const uint tile = uint(y / TILE_SIZE) * push.tiles_across + uint(x / TILE_SIZE);
    if (atomicOr(gfx_renderer_words[nonuniformEXT(push.raster)].words[push.marks + tile], 1u) == 0u)
    {
        const uint index = atomicAdd(gfx_renderer_words[nonuniformEXT(push.tiles)].words[1], 1u);
        gfx_renderer_words[nonuniformEXT(push.tiles)].words[4u + index] = tile;
    }
}

#define SUBPIXELS 256
#define HALF_PIXEL 128

// Twice the signed area of the triangle (a, b, p), in squared subpixels.
int edge_function(ivec2 a, ivec2 b, ivec2 p)
{
    return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x);
}

// Whether edge a → b of a triangle of positive area (clockwise as seen, y down) is a top or a left edge: pixel centers on it are
// covered.
bool top_left(ivec2 a, ivec2 b)
{
    const ivec2 delta = b - a;
    return delta.y < 0 || (delta.y == 0 && delta.x > 0);
}

void main()
{
    const uint entry = gl_WorkGroupID.x;
    const uint candidate = load_word(push.lists, RENDERER_GEOMETRY_LIST_HEADER_WORDS + RENDERER_DRAW_LISTS * push.capacity + entry);
    const GfxRendererGeometryCluster cluster = load_geometry_cluster(push.candidates, candidate);
    const GfxRendererInstance instance = load_instance(push.instances, cluster.instance);
    const Model model = instance_model(instance);
    const bool double_sided = load_material(push.materials, instance.material).double_sided != 0u;
    const mat4 view_projection = load_matrix(push.constants, push.view_word + GFX_RENDERER_VIEW_VIEW_PROJECTION_0_WORD);
    const vec2 size = vec2(float(push.width), float(push.height));
    for (uint triangle = gl_LocalInvocationID.x; triangle < cluster.triangles; triangle += gl_WorkGroupSize.x)
    {
        // The corners in framebuffer subpixels (snapped as the hardware does), and their depths.
        const uvec3 corners = geometry_triangle(cluster, triangle);
        ivec2 snapped[3];
        float depth[3];
        for (uint corner = 0u; corner < 3u; ++corner)
        {
            const vec3 world = apply_model(model, geometry_position(cluster, corners[corner]));
            precise const vec4 clip = view_projection[0] * world.x + view_projection[1] * world.y + view_projection[2] * world.z + view_projection[3];
            precise const vec2 framebuffer = (clip.xy / clip.w * 0.5 + 0.5) * size;
            snapped[corner] = ivec2(round(framebuffer * float(SUBPIXELS)));
            depth[corner] = clip.z / clip.w;
        }
        // Relative to the triangle's first corner (a small cluster's triangles span a few pixels: the edge functions fit 32 bits).
        const ivec2 origin = snapped[0];
        ivec2 a = ivec2(0);
        ivec2 b = snapped[1] - origin;
        ivec2 c = snapped[2] - origin;
        float depth_b = depth[1];
        float depth_c = depth[2];
        const int area = edge_function(a, b, c);
        if (area == 0 || (area > 0 && !double_sided))
        {
            continue; // degenerate, or facing away (front faces have negative area here)
        }
        if (area < 0)
        {
            // Clockwise as seen from here on (positive area): the edge functions are positive inside.
            const ivec2 swapped = b;
            b = c;
            c = swapped;
            const float swapped_depth = depth_b;
            depth_b = depth_c;
            depth_c = swapped_depth;
        }
        const int positive_area = abs(area);
        const int bias_bc = top_left(b, c) ? 0 : -1;
        const int bias_ca = top_left(c, a) ? 0 : -1;
        const int bias_ab = top_left(a, b) ? 0 : -1;

        // The pixel centers in the triangle's box (clamped to the view).
        const ivec2 low_subpixel = min(a, min(b, c)) + origin;
        const ivec2 high_subpixel = max(a, max(b, c)) + origin;
        const ivec2 low = max((low_subpixel - HALF_PIXEL + SUBPIXELS - 1) / SUBPIXELS, ivec2(0));
        const ivec2 high = min((high_subpixel - HALF_PIXEL) / SUBPIXELS, ivec2(int(push.width) - 1, int(push.height) - 1));
        const float inverse_area = 1.0 / float(positive_area);
        for (int y = low.y; y <= high.y; ++y)
        {
            for (int x = low.x; x <= high.x; ++x)
            {
                const ivec2 p = ivec2(x, y) * SUBPIXELS + HALF_PIXEL - origin;
                const int weight_a = edge_function(b, c, p);
                const int weight_b = edge_function(c, a, p);
                const int weight_c = edge_function(a, b, p);
                if (weight_a + bias_bc < 0 || weight_b + bias_ca < 0 || weight_c + bias_ab < 0)
                {
                    continue;
                }
                precise const float z = (float(weight_a) * depth[0] + float(weight_b) * depth_b + float(weight_c) * depth_c) * inverse_area;
                const uint depth_bits = floatBitsToUint(max(z, 0.0));
                const uint pixel = uint(y) * push.width + uint(x);
                const uint payload = (candidate << 8u) | triangle;
#ifdef GFX_RENDERER_RASTER_WIDE
                atomicMax(gfx_renderer_wide_words[nonuniformEXT(push.raster)].words[pixel], (uint64_t(depth_bits) << 32ul) | uint64_t(payload));
                mark_tile(x, y);
#else
                if (push.mode == 0u)
                {
                    atomicMax(gfx_renderer_words[nonuniformEXT(push.raster)].words[pixel * 2u + 1u], depth_bits);
                    mark_tile(x, y);
                }
                else if (gfx_renderer_words[nonuniformEXT(push.raster)].words[pixel * 2u + 1u] == depth_bits)
                {
                    atomicMax(gfx_renderer_words[nonuniformEXT(push.raster)].words[pixel * 2u], payload);
                }
#endif
            }
        }
    }
}
