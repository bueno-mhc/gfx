// The virtual-geometry example's shared declarations (traversal.comp, cluster.vert, cluster.frag): the frame's view, the
// instances, the traversal's scratch words and lists.

// The frame's view (a host-written buffer per frame in flight).
layout(set = 0, binding = 3, std430) readonly buffer ViewData
{
    mat4 view_projection; // world to clip space
    vec4 camera;          // xyz: the eye (world); w: the near distance (meters) of level-of-detail decisions
    vec4 lod_camera;      // xyz: the eye level-of-detail decisions and culling use (frozen or the camera's); w: lod_scale
    vec4 planes[6];       // the frustum culling uses: inside where dot(xyz, p) + w >= 0
    vec4 light;           // xyz: unit direction toward the light; w: 1 to cull by the frustum
} view_buffers[];

// An instance: where one geometry is drawn.
struct Instance
{
    vec4 position_scale; // xyz: where its origin is; w: its uniform scale
    vec4 rotation;       // a unit quaternion (x y z w)
    uvec4 geometry;      // x: the geometry's index in the page table; y: its meshes; z: its color (RGBA8); w: 0
};

layout(set = 0, binding = 3, std430) readonly buffer InstanceData
{
    Instance instances[];
} instance_buffers[];

// Scratch words: counts (0 nodes A, 1 nodes B, 2 groups, 3 clusters, 4 triangles drawn, 5 nodes visited, 6 groups visited,
// 8-15 triangles drawn per level, the last one counting coarser levels too), dispatch arguments of each pass from word 16,
// the draw's arguments at word 112, then the four lists of uvec2 entries (instance, node / group / cluster) from word 128,
// list i (= its count's word) after list i - 1.
#define COUNT_NODES_0 0u
#define COUNT_NODES_1 1u
#define COUNT_GROUPS 2u
#define COUNT_CLUSTERS 3u
#define COUNT_TRIANGLES 4u
#define COUNT_NODES_VISITED 5u
#define COUNT_GROUPS_VISITED 6u
#define LEVEL_TRIANGLES 8u
#define DRAW_ARGUMENTS 112u
#define LISTS 128u

layout(set = 0, binding = 3, std430) buffer ScratchWords
{
    uint words[];
} scratch_buffers[];

// Rotates @p v by the unit quaternion @p q.
vec3 rotate(vec4 q, vec3 v)
{
    vec3 t = 2.0 * cross(q.xyz, v);
    return v + q.w * t + cross(q.xyz, t);
}

// Rotates @p v by the inverse of the unit quaternion @p q.
vec3 rotate_back(vec4 q, vec3 v)
{
    return rotate(vec4(-q.xyz, q.w), v);
}
