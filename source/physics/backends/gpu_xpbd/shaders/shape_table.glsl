// The shape table of the narrow phase (GpuNarrowPhase in gpu_narrow_phase.cppm) and its frames, shared by the narrow phase's
// passes and those of the water's obstacles and bodies: convex shapes, triangle meshes and height fields with their
// triangles, compounds with their children, the CPU's static hierarchies; poses and their math (gfx.core.math).
#ifndef GPU_XPBD_SHAPE_TABLE_GLSL
#define GPU_XPBD_SHAPE_TABLE_GLSL

#include "common.glsl"

// ===================================================================================================== constants
// ShapeKind (gpu_resources.cppm: SPECIALIZATION_CONSTANTS). Kinds that match no shape make a forgotten one visible.
layout(constant_id = 16) const uint SHAPE_SPHERE = 0xFFFFFFF0U;
layout(constant_id = 17) const uint SHAPE_CAPSULE = 0xFFFFFFF1U;
layout(constant_id = 18) const uint SHAPE_CYLINDER = 0xFFFFFFF2U;
layout(constant_id = 19) const uint SHAPE_CONE = 0xFFFFFFF3U;
layout(constant_id = 20) const uint SHAPE_BOX = 0xFFFFFFF4U;
layout(constant_id = 21) const uint SHAPE_HULL = 0xFFFFFFF5U;
layout(constant_id = 39) const uint SHAPE_TRIANGLE_MESH = 0xFFFFFFF6U;
layout(constant_id = 40) const uint SHAPE_HEIGHT_FIELD = 0xFFFFFFF7U;
layout(constant_id = 41) const uint SHAPE_COMPOUND = 0xFFFFFFF8U;

// ===================================================================================================== tables

// The shape table's arrays (bindless indices, read from the table's own buffer by load_tables()):
//   shape_records    six vectors per shape (ShapeRecord);
//   table_vertices   a vector per hull or mesh vertex;
//   hull_faces       two vectors per hull face (its plane; its first corner in hull_indices and its corners);
//   hull_indices     a word per hull face corner (a vertex of its hull);
//   mesh_triangles   a word vector per mesh triangle (its three vertices, absolute; its active edges' bits);
//   bvh_nodes        two word vectors per static hierarchy node (minimum and its first child or item, absolute; maximum
//                    and its items, 0 for an inner node) — the CPU's StaticBvh as built, so traversals visit its order;
//   bvh_items        a word per hierarchy item (a triangle or child of its shape);
//   bvh_boxes        two vectors per hierarchy item (its box), at the shape's first box + the item;
//   field_heights    a word per height field sample (a float, as given), row by row;
//   field_edges      a word per height field triangle: its active edges' bits;
//   compound_children two vectors per compound child (position and shape index; orientation).
uint shape_records;
uint table_vertices;
uint hull_faces;
uint hull_indices;
uint mesh_triangles;
uint bvh_nodes;
uint bvh_items;
uint bvh_boxes;
uint field_heights;
uint field_edges;
uint compound_children;

void load_tables(uint tables)
{
    const uvec4 first = gpu_word_vectors[tables].values[0];
    const uvec4 second = gpu_word_vectors[tables].values[1];
    const uvec4 third = gpu_word_vectors[tables].values[2];
    shape_records = first.x;
    table_vertices = first.y;
    hull_faces = first.z;
    hull_indices = first.w;
    mesh_triangles = second.x;
    bvh_nodes = second.y;
    bvh_items = second.z;
    bvh_boxes = second.w;
    field_heights = third.x;
    field_edges = third.y;
    compound_children = third.z;
}

// A shape of the table (GpuShapeRecord): kind, flags (bit 0: two-sided mesh); two ranges (hull: vertices, faces; mesh:
// vertices, triangles; height field: first sample and rows, first edge word and columns; compound: children); its static
// hierarchy (first node, first item, first box); sizes (sphere: radius; capsule, cylinder, cone: half height, radius; box:
// half extents; height field: scale) and margin; its box in its own frame.
struct ShapeRecord
{
    uint kind;
    uint flags;
    uint first;
    uint count;
    uint second_first;
    uint second_count;
    uint first_node;
    uint first_item;
    uint first_box;
    vec3 size;
    float margin;
    vec3 bounds_minimum;
    vec3 bounds_maximum;
};

ShapeRecord load_record(uint index)
{
    const uint base = 6U * index;
    const uvec4 head = gpu_word_vectors[shape_records].values[base];
    const uvec4 ranges = gpu_word_vectors[shape_records].values[base + 1U];
    const uvec4 hierarchy = gpu_word_vectors[shape_records].values[base + 2U];
    const vec4 size = gpu_vectors[shape_records].values[base + 3U];
    return ShapeRecord(head.x, head.y, ranges.x, ranges.y, ranges.z, ranges.w, hierarchy.x, hierarchy.y, hierarchy.z, size.xyz, size.w,
                       gpu_vectors[shape_records].values[base + 4U].xyz, gpu_vectors[shape_records].values[base + 5U].xyz);
}

bool is_convex(ShapeRecord record)
{
    return record.kind != SHAPE_TRIANGLE_MESH && record.kind != SHAPE_HEIGHT_FIELD && record.kind != SHAPE_COMPOUND;
}

// A convex piece being collided: a convex shape, or a triangle (kind SHAPE_TRIANGLE_MESH, its corners in its frame). The
// corners are three members, not an array: no array member indexed at run time in a struct the support function takes by
// value in every GJK and EPA iteration.
struct ConvexShape
{
    uint kind;
    uint first_vertex;
    uint vertex_count;
    uint first_face;
    uint face_count;
    vec3 size;    // sphere: radius; capsule, cylinder, cone: half height, radius; box: half extents
    float margin; // the radius around the core
    vec3 corner_a;
    vec3 corner_b;
    vec3 corner_c;
};

ConvexShape convex_shape(ShapeRecord record)
{
    return ConvexShape(record.kind, record.first, record.count, record.second_first, record.second_count, record.size, record.margin, vec3(0.0),
                       vec3(0.0), vec3(0.0));
}

// A triangle's corner index (0, 1 or 2), by selection.
vec3 triangle_corner(ConvexShape shape, uint index)
{
    return index == 0U ? shape.corner_a : index == 1U ? shape.corner_b : shape.corner_c;
}

ConvexShape load_shape(uint index)
{
    return convex_shape(load_record(index));
}

ConvexShape triangle_shape(vec3 first, vec3 second, vec3 third)
{
    return ConvexShape(SHAPE_TRIANGLE_MESH, 0U, 0U, 0U, 0U, vec3(0.0), 0.0, first, second, third);
}

// A frame in the world: a position and a unit quaternion (x, y, z, w).
struct Pose
{
    vec3 position;
    vec4 orientation;
};

// An instance (GpuInstance): its pose, its shape (the first vector's w, as words).
Pose load_instance(uint instances_buffer, uint index, out uint shape)
{
    const uvec4 first = gpu_word_vectors[instances_buffer].values[2U * index];
    shape = first.w;
    return Pose(uintBitsToFloat(first.xyz), gpu_vectors[instances_buffer].values[2U * index + 1U]);
}

Pose identity_pose()
{
    return Pose(vec3(0.0), vec4(0.0, 0.0, 0.0, 1.0));
}

// ===================================================================================================== math (gfx.core.math)

vec3 rotate_vector(vec4 rotation, vec3 vector)
{
    // v + 2w (u × v) + 2u × (u × v), with u the vector part.
    const vec3 axis = rotation.xyz;
    const vec3 twice_cross = cross(axis, vector) * 2.0;
    return vector + twice_cross * rotation.w + cross(axis, twice_cross);
}

vec4 conjugate_rotation(vec4 rotation)
{
    return vec4(-rotation.xyz, rotation.w);
}

vec3 transform_point(Pose pose, vec3 point)
{
    return rotate_vector(pose.orientation, point) + pose.position;
}

// The Hamilton product: second applied first (as gfx::operator*(Quaternion, Quaternion) at compile time).
vec4 multiply_rotations(vec4 first, vec4 second)
{
    return vec4(first.w * second.x + first.x * second.w + first.y * second.z - first.z * second.y,
                first.w * second.y - first.x * second.z + first.y * second.w + first.z * second.x,
                first.w * second.z + first.x * second.y - first.y * second.x + first.z * second.w,
                first.w * second.w - first.x * second.x - first.y * second.y - first.z * second.z);
}

// The composition: second applied first, then first (as gfx::operator*(Transform, Transform)).
Pose compose(Pose first, Pose second)
{
    return Pose(transform_point(first, second.position), multiply_rotations(first.orientation, second.orientation));
}

Pose inverse_pose(Pose pose)
{
    const vec4 rotation = conjugate_rotation(pose.orientation);
    return Pose(-rotate_vector(rotation, pose.position), rotation);
}

float length_squared(vec3 vector)
{
    return dot(vector, vector);
}

float vector_length(vec3 vector)
{
    return sqrt(dot(vector, vector));
}

// The vector at unit length; the zero vector stays zero.
vec3 normalized(vec3 vector)
{
    const float size = vector_length(vector);
    return size > 0.0 ? vector / size : vec3(0.0);
}

// A unit vector perpendicular to vector (crossed with the axis least aligned with it).
vec3 any_perpendicular(vec3 vector)
{
    const vec3 size = abs(vector);
    const vec3 axis = size.x <= size.y && size.x <= size.z ? vec3(1.0, 0.0, 0.0) : size.y <= size.z ? vec3(0.0, 1.0, 0.0) : vec3(0.0, 0.0, 1.0);
    return normalized(cross(vector, axis));
}

#endif
