// gfx/assets/geometry.glsl — traversing the virtualized geometry a gfx::assets::GeometryPageProvider streams: level-of-detail
// decisions, the hierarchy, groups, clusters, the pool's decoded pages, and the feedback its update() turns into loads
// (docs/asset-formats.md "Virtualized geometry" and "Virtualized-geometry page tables"). Include it (GL_GOOGLE_include_directive)
// in shaders using the graphics library's bindless table (set 0, binding 3: storage buffers), with the include directories of
// GFX_ASSETS_SHADER_INCLUDE_DIRECTORIES (gfx/assets/geometry_records.glsl, which it includes, is generated at build time from the
// C++ records by gfx_asset_shader_records). It enables GL_EXT_nonuniform_qualifier.
//
// The decisions are the CPU's (select_geometry_clusters(), select_geometry_groups()) operation for operation (`precise`, no
// square root, error codes decoded through the CPU's own values): a traversal on the GPU selects exactly the clusters the CPU
// selects for the same view and residency.
//
//   GfxGeometry geometry = gfx_geometry(push.page_table, geometry_index);      // VirtualTextureProvider-like: current_page_table()
//   GfxGeometryView view = gfx_geometry_view(geometry, camera, lod_scale, near_distance); // the provider's bias applied
//   // hierarchy: from gfx_geometry_root_node(geometry, mesh), children with gfx_geometry_child(); skip those
//   //   gfx_geometry_child_coarse_enough() says hold nothing to draw; groups of GROUP children:
//   if (gfx_geometry_group_wanted(geometry, group, view))                       // its error too large: its page is wanted
//       gfx_geometry_feedback(push.feedback, push.marks, push.frame, geometry, group.page);
//   // clusters of groups that are not coarse enough, drawn when gfx_geometry_cluster_drawn():
//   GfxGeometryClusterData data = gfx_geometry_cluster_data(geometry, cluster);  // where its vertices and triangles are
//   vec3 position = gfx_geometry_position(geometry, data, vertex);
#ifndef GFX_ASSETS_GEOMETRY_GLSL
#define GFX_ASSETS_GEOMETRY_GLSL

#extension GL_EXT_nonuniform_qualifier : require

// Word buffers: page tables, heads and the pool, read through the bindless storage-buffer array.
layout(set = 0, binding = 3, std430) readonly buffer GfxAssetWords
{
    uint words[];
} gfx_asset_words[];

#define GFX_ASSET_WORD(source, word) gfx_asset_words[nonuniformEXT(source)].words[(word)]

#include "gfx/assets/geometry_records.glsl"

// A feedback buffer: entries appended (also past the capacity), the capacity, two reserved words, then the entries (geometry
// index, page): VirtualTextureFeedbackReadback's layout.
layout(set = 0, binding = 3, std430) buffer GfxGeometryFeedbackBuffer
{
    uint appended;
    uint capacity;
    uint reserved_0;
    uint reserved_1;
    uvec2 entries[];
} gfx_geometry_feedback_buffers[];

// A word per page-table word: the frame a page was last reported in (so each page is reported once a frame).
layout(set = 0, binding = 3, std430) buffer GfxGeometryFeedbackMarks
{
    uint marks[];
} gfx_geometry_feedback_marks[];

// A streamed geometry as a traversal sees it (gfx_geometry()).
struct GfxGeometry
{
    bool live;          // the page table holds it
    uint table;         // the page table
    uint index;         // its index in the page table (feedback)
    uint first_entry;   // the page table's word of its page 0's entry
    uint pages;         // its pages
    uint head;          // its head buffer
    uint pool;          // the pool
    uint slot_words;    // words of a pool slot
    uint width;         // children of a hierarchy node
    uint node_words;    // words of a hierarchy node
    uint meshes;        // word of its MESHES section in the head
    uint nodes;         // word of its NODES section
    uint groups;        // word of its GROUPS section
    uint clusters;      // word of its CLUSTERS section
    uint pages_section; // word of its PAGES section
    uint stride_words;  // words of a decoded vertex
    uint attributes;    // GeometryAttribute bits
    float lod_scale_factor; // the provider's bias: 2^-bias
};

// A view for level-of-detail decisions, in the geometry's coordinates (GeometryLodView with the provider's bias applied).
struct GfxGeometryView
{
    vec3 camera;
    float lod_scale;
    float near_distance;
};

// Word @p word of page table @p table.
uint gfx_geometry_table_word(uint table, uint word)
{
    return GFX_ASSET_WORD(table, word);
}

// The word of section @p kind (GeometrySection) in head @p head (0 when absent).
uint gfx_geometry_section_word(uint head, uint sections, uint kind)
{
    for (uint entry = 0u; entry < sections; ++entry)
    {
        GfxGeometrySection section = gfx_load_geometry_section(head, GFX_GEOMETRY_HEADER_WORDS + entry * GFX_GEOMETRY_SECTION_WORDS);
        if (section.kind == kind)
        {
            return section.offset / 4u;
        }
    }
    return 0u;
}

// Geometry @p index of page table @p table: live false when the table holds none at that index.
GfxGeometry gfx_geometry(uint table, uint index)
{
    GfxGeometry geometry;
    GfxGeometryTableHeader header = gfx_load_geometry_table_header(table, 0u);
    geometry.table = table;
    geometry.index = index;
    geometry.live = false;
    if (index >= header.geometries)
    {
        return geometry;
    }
    GfxGeometryTableRecord record = gfx_load_geometry_table_record(table, header.records + index * GFX_GEOMETRY_TABLE_RECORD_WORDS);
    geometry.live = (record.flags & GFX_GEOMETRY_RECORD_LIVE) != 0u;
    geometry.first_entry = record.first_entry;
    geometry.pages = record.pages;
    geometry.head = record.head;
    geometry.pool = header.pool;
    geometry.slot_words = header.slot_bytes / 4u;
    geometry.lod_scale_factor = header.lod_scale;
    if (!geometry.live)
    {
        return geometry;
    }
    GfxGeometryHeader head = gfx_load_geometry_header(record.head, 0u);
    geometry.width = head.hierarchy_width;
    geometry.node_words = GFX_GEOMETRY_NODE_FRAME_WORDS + head.hierarchy_width * GFX_GEOMETRY_NODE_CHILD_WORDS;
    geometry.meshes = gfx_geometry_section_word(record.head, head.section_count, GFX_GEOMETRY_SECTION_MESHES);
    geometry.nodes = gfx_geometry_section_word(record.head, head.section_count, GFX_GEOMETRY_SECTION_NODES);
    geometry.groups = gfx_geometry_section_word(record.head, head.section_count, GFX_GEOMETRY_SECTION_GROUPS);
    geometry.clusters = gfx_geometry_section_word(record.head, head.section_count, GFX_GEOMETRY_SECTION_CLUSTERS);
    geometry.pages_section = gfx_geometry_section_word(record.head, head.section_count, GFX_GEOMETRY_SECTION_PAGES);
    geometry.attributes = head.attributes;
    geometry.stride_words = 3u + ((head.attributes & GFX_GEOMETRY_ATTRIBUTE_NORMAL) != 0u ? 1u : 0u) + ((head.attributes & GFX_GEOMETRY_ATTRIBUTE_UV0) != 0u ? 1u : 0u);
    return geometry;
}

// The view of @p camera at @p lod_scale (geometry_lod_scale()) and @p near_distance, with the provider's bias applied.
GfxGeometryView gfx_geometry_view(GfxGeometry geometry, vec3 camera, float lod_scale, float near_distance)
{
    GfxGeometryView view;
    precise float scaled = lod_scale * geometry.lod_scale_factor;
    view.camera = camera;
    view.lod_scale = scaled;
    view.near_distance = near_distance;
    return view;
}

// The error a hierarchy error code @p code stands for (geometry_error_value()).
float gfx_geometry_error_value(uint code)
{
    if (code == 0u)
    {
        return 0.0;
    }
    if (code >= GFX_GEOMETRY_ERROR_INFINITE)
    {
        return uintBitsToFloat(0x7F800000u);
    }
    return ldexp(uintBitsToFloat(GFX_GEOMETRY_ERROR_MANTISSAS[code % GFX_GEOMETRY_ERROR_STEPS]), int(code / GFX_GEOMETRY_ERROR_STEPS) - int(GFX_GEOMETRY_ERROR_OFFSET));
}

// Whether error @p error of the sphere (@p center, @p radius) is small enough from @p view: geometry_lod_ok(), the same
// operations: t = error × lod_scale; t ≤ near distance, or |camera − center|² ≥ (t + radius)² (an infinite error never is).
bool gfx_geometry_lod_ok(vec3 center, float radius, float error, GfxGeometryView view)
{
    precise float t = error * view.lod_scale;
    if (!(t < uintBitsToFloat(0x7F800000u)))
    {
        return false;
    }
    if (t <= view.near_distance)
    {
        return true;
    }
    precise float x = center.x - view.camera.x;
    precise float y = center.y - view.camera.y;
    precise float z = center.z - view.camera.z;
    precise float squared = x * x + y * y + z * z;
    precise float reach = t + radius;
    precise float limit = reach * reach;
    return squared >= limit;
}

// Mesh @p mesh's record.
GfxGeometryMesh gfx_geometry_mesh(GfxGeometry geometry, uint mesh)
{
    return gfx_load_geometry_mesh(geometry.head, geometry.meshes + mesh * GFX_GEOMETRY_MESH_WORDS);
}

// The root node of mesh @p mesh's hierarchy.
uint gfx_geometry_root_node(GfxGeometry geometry, uint mesh)
{
    return GFX_ASSET_WORD(geometry.head, geometry.meshes + mesh * GFX_GEOMETRY_MESH_WORDS + GFX_GEOMETRY_MESH_ROOT_NODE_WORD);
}

// A hierarchy node's child, decoded (GeometryView::child()).
struct GfxGeometryChild
{
    uint kind;      // GFX_GEOMETRY_CHILD_EMPTY, _NODE or _GROUP
    vec3 center;    // its sphere: contains every group below it
    float radius;
    float error;    // at least every group's error below it
    uint index;     // the node, or the first group
    uint count;     // groups (GROUP children)
};

// Child @p slot of node @p node.
GfxGeometryChild gfx_geometry_child(GfxGeometry geometry, uint node, uint slot)
{
    uint word = geometry.nodes + node * geometry.node_words;
    GfxGeometryNodeFrame frame = gfx_load_geometry_node_frame(geometry.head, word);
    GfxGeometryNodeChild record = gfx_load_geometry_node_child(geometry.head, word + GFX_GEOMETRY_NODE_FRAME_WORDS + slot * GFX_GEOMETRY_NODE_CHILD_WORDS);
    GfxGeometryChild child;
    child.kind = record.kind;
    precise vec3 scaled = vec3(float(record.x), float(record.y), float(record.z)) * frame.scale;
    precise vec3 center = frame.origin + scaled;
    precise float radius = float(record.radius) * frame.scale;
    child.center = center;
    child.radius = radius;
    child.error = gfx_geometry_error_value(record.error_code);
    child.index = record.index;
    child.count = record.count;
    return child;
}

// Whether a child holds nothing to draw from @p view (every group below it coarse enough by its error).
bool gfx_geometry_child_coarse_enough(GfxGeometryChild child, GfxGeometryView view)
{
    return child.kind == GFX_GEOMETRY_CHILD_EMPTY || gfx_geometry_lod_ok(child.center, child.radius, child.error, view);
}

// Group @p group's record.
GfxGeometryGroup gfx_geometry_group(GfxGeometry geometry, uint group)
{
    return gfx_load_geometry_group(geometry.head, geometry.groups + group * GFX_GEOMETRY_GROUP_WORDS);
}

// Cluster @p cluster's record.
GfxGeometryCluster gfx_geometry_cluster(GfxGeometry geometry, uint cluster)
{
    return gfx_load_geometry_cluster(geometry.head, geometry.clusters + cluster * GFX_GEOMETRY_CLUSTER_WORDS);
}

// Page @p page's record.
GfxGeometryPage gfx_geometry_page(GfxGeometry geometry, uint page)
{
    return gfx_load_geometry_page(geometry.head, geometry.pages_section + page * GFX_GEOMETRY_PAGE_WORDS);
}

// The page-table entry of page @p page: GFX_GEOMETRY_PAGE_VALID | slot when resident, else 0.
uint gfx_geometry_page_entry(GfxGeometry geometry, uint page)
{
    return GFX_ASSET_WORD(geometry.table, geometry.first_entry + page);
}

// Whether page @p page is resident.
bool gfx_geometry_resident(GfxGeometry geometry, uint page)
{
    return (gfx_geometry_page_entry(geometry, page) & GFX_GEOMETRY_PAGE_VALID) != 0u;
}

// Whether group @p group's page is wanted from @p view: its simplified version's error is too large (its clusters, or
// finer ones, are drawn once it is resident) — what feedback reports, whatever is resident (select_geometry_groups()).
bool gfx_geometry_group_wanted(GfxGeometryGroup group, GfxGeometryView view)
{
    return !gfx_geometry_lod_ok(group.center, group.radius, group.error, view);
}

// Whether group @p group is coarse enough from @p view: its error small enough, or its page not resident.
bool gfx_geometry_group_coarse_enough(GfxGeometry geometry, GfxGeometryGroup group, GfxGeometryView view)
{
    return !gfx_geometry_resident(geometry, group.page) || gfx_geometry_lod_ok(group.center, group.radius, group.error, view);
}

// Whether cluster @p cluster of a group that is not coarse enough is drawn: it refines no group, or the group it refines is
// coarse enough.
bool gfx_geometry_cluster_drawn(GfxGeometry geometry, GfxGeometryCluster cluster, GfxGeometryView view)
{
    return cluster.refined == GFX_GEOMETRY_NO_GROUP || gfx_geometry_group_coarse_enough(geometry, gfx_geometry_group(geometry, cluster.refined), view);
}

// Where a resident cluster's data is in the pool.
struct GfxGeometryClusterData
{
    uint vertices_word;  // its first vertex (in the pool)
    uint vertices;       // its vertices
    uint triangles_word; // its first triangle (in the pool)
    uint triangles;      // its triangles
    uint stride_words;   // words of a vertex
};

// Where cluster @p cluster (of a resident page) is in the pool.
GfxGeometryClusterData gfx_geometry_cluster_data(GfxGeometry geometry, uint cluster)
{
    GfxGeometryCluster record = gfx_geometry_cluster(geometry, cluster);
    uint page = gfx_load_geometry_group(geometry.head, geometry.groups + record.group * GFX_GEOMETRY_GROUP_WORDS).page;
    uint first_cluster = GFX_ASSET_WORD(geometry.head, geometry.pages_section + page * GFX_GEOMETRY_PAGE_WORDS + GFX_GEOMETRY_PAGE_FIRST_CLUSTER_WORD);
    uint slot = gfx_geometry_page_entry(geometry, page) & GFX_GEOMETRY_PAGE_SLOT_MASK;
    uint base = slot * geometry.slot_words;
    GfxGeometryDecodedPage header = gfx_load_geometry_decoded_page(geometry.pool, base);
    GfxGeometryDecodedCluster entry = gfx_load_geometry_decoded_cluster(geometry.pool, base + GFX_GEOMETRY_DECODED_PAGE_WORDS + (cluster - first_cluster) * GFX_GEOMETRY_DECODED_CLUSTER_WORDS);
    // geometry_page_layout(): the cluster records after the header, the vertices, then the triangles from the next 16-byte
    // boundary of the page.
    uint vertices_bytes = (GFX_GEOMETRY_DECODED_PAGE_WORDS + header.clusters * GFX_GEOMETRY_DECODED_CLUSTER_WORDS) * 4u;
    uint triangles_bytes = (vertices_bytes + header.vertices * header.stride + 15u) & ~15u;
    uint vertices_word = base + vertices_bytes / 4u;
    uint triangles_word = base + triangles_bytes / 4u;
    GfxGeometryClusterData data;
    data.stride_words = header.stride / 4u;
    data.vertices_word = vertices_word + entry.first_vertex * data.stride_words;
    data.vertices = entry.vertices;
    data.triangles_word = triangles_word + entry.first_triangle;
    data.triangles = entry.triangles;
    return data;
}

// Vertex @p vertex's position (decoded floats: the same on every cluster sharing it).
vec3 gfx_geometry_position(GfxGeometry geometry, GfxGeometryClusterData data, uint vertex)
{
    uint word = data.vertices_word + vertex * data.stride_words;
    return uintBitsToFloat(uvec3(GFX_ASSET_WORD(geometry.pool, word), GFX_ASSET_WORD(geometry.pool, word + 1u), GFX_ASSET_WORD(geometry.pool, word + 2u)));
}

// Vertex @p vertex's normal (octahedral, decoded and normalized; (0, 0, 1) when the geometry has none).
vec3 gfx_geometry_normal(GfxGeometry geometry, GfxGeometryClusterData data, uint vertex)
{
    if ((geometry.attributes & GFX_GEOMETRY_ATTRIBUTE_NORMAL) == 0u)
    {
        return vec3(0.0, 0.0, 1.0);
    }
    vec2 encoded = unpackSnorm2x16(GFX_ASSET_WORD(geometry.pool, data.vertices_word + vertex * data.stride_words + 3u));
    vec3 normal = vec3(encoded, 1.0 - abs(encoded.x) - abs(encoded.y));
    if (normal.z < 0.0)
    {
        normal.xy = (1.0 - abs(normal.yx)) * vec2(normal.x >= 0.0 ? 1.0 : -1.0, normal.y >= 0.0 ? 1.0 : -1.0);
    }
    return normalize(normal);
}

// Vertex @p vertex's first texture coordinate ((0, 0) when the geometry has none).
vec2 gfx_geometry_uv(GfxGeometry geometry, GfxGeometryClusterData data, uint vertex)
{
    if ((geometry.attributes & GFX_GEOMETRY_ATTRIBUTE_UV0) == 0u)
    {
        return vec2(0.0);
    }
    uint word = data.vertices_word + vertex * data.stride_words + 3u + ((geometry.attributes & GFX_GEOMETRY_ATTRIBUTE_NORMAL) != 0u ? 1u : 0u);
    return unpackHalf2x16(GFX_ASSET_WORD(geometry.pool, word));
}

// Triangle @p triangle's three vertices (indices into the cluster's vertices).
uvec3 gfx_geometry_triangle(GfxGeometry geometry, GfxGeometryClusterData data, uint triangle)
{
    uint word = GFX_ASSET_WORD(geometry.pool, data.triangles_word + triangle);
    return uvec3(word & 0xFFu, (word >> 8u) & 0xFFu, (word >> 16u) & 0xFFu);
}

// Reports page @p page of @p geometry as wanted, once per frame @p frame (> 0) thanks to @p marks (a word per page-table word,
// zero at first): appended to feedback buffer @p feedback_buffer (counted always, written below its capacity), the geometry's index
// with @p tag set in it (a buffer shared with other kinds of entries tells them apart; GeometryFeedback wants the index alone).
void gfx_geometry_feedback(uint feedback_buffer, uint marks, uint frame, GfxGeometry geometry, uint page, uint tag)
{
    if (atomicExchange(gfx_geometry_feedback_marks[nonuniformEXT(marks)].marks[geometry.first_entry + page], frame) == frame)
    {
        return;
    }
    uint index = atomicAdd(gfx_geometry_feedback_buffers[nonuniformEXT(feedback_buffer)].appended, 1u);
    if (index < gfx_geometry_feedback_buffers[nonuniformEXT(feedback_buffer)].capacity)
    {
        gfx_geometry_feedback_buffers[nonuniformEXT(feedback_buffer)].entries[index] = uvec2(geometry.index | tag, page);
    }
}

// The same without a tag.
void gfx_geometry_feedback(uint feedback_buffer, uint marks, uint frame, GfxGeometry geometry, uint page)
{
    gfx_geometry_feedback(feedback_buffer, marks, frame, geometry, page, 0u);
}

#endif
