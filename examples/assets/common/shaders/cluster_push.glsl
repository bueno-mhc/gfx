// cluster.vert's and cluster.frag's push constants (clusters.cpp's ClusterPush): 80 bytes.

layout(push_constant) uniform Push
{
    uint table;         // the geometry page-table copy this frame reads
    uint scratch;       // the frame's scratch words (the cluster list)
    uint instances;     // the instances
    uint view;          // the frame's view
    uint list_capacity;
    uint mode;          // 0 shaded, 1 clusters, 2 levels, 3 pages
    uint flags;         // bit 0: write sRGB-encoded colors; bit 1: the material below is given; bit 2: write texture feedback;
                        // bits 3-4: the texture's view (0 the texture, 1 the level read, 2 fallbacks); bit 5: the edges
                        // (ClusterRenderer::draw_wireframe: a dark line color, nothing else)
    uint texture_table; // the texture provider's page-table copy this frame reads (storage-buffer index)
    uint texture;       // the terrain texture's index in its provider
    uint sampler_index; // bindless sampler index (linear, clamp to edge, no mips)
    uint feedback;      // this frame's texture feedback buffer (storage-buffer index)
    uint frame;         // the frame (whose pixel of each square writes feedback)
    float terrain_size; // meters the texture covers, centered on the origin
    float water_level;  // terrain below it is drawn at it
    uint padding_0;
    uint padding_1;
    vec4 fog;           // rgb: the fog's linear color; a: its density per meter, squared exponential (0: none)
} push;
