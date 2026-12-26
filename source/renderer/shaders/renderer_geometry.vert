#version 460
#extension GL_GOOGLE_include_directive : require
// The visibility pass's clusters of virtualized geometry, by vertex pulling: an instance per cluster (gl_InstanceIndex, with the
// draw's first instance, names its entry in the lists, whose value is its candidate), three vertices per triangle of the largest
// cluster (a triangle past the cluster's own is degenerate: its three corners at one point). The candidate goes out marked by
// RENDERER_VISIBILITY_GEOMETRY_BIT in place of the instance (the visibility fragment shaders add one to it); the triangle is the
// fragment's primitive id (a non-indexed draw counts its triangles from 0 for each instance).
#define GFX_RENDERER_READ_ONLY
#include "gfx/renderer/scene.glsl"

layout(push_constant) uniform Push
{
    uint constants;
    uint view_word;
    uint instances;
    uint candidates;
    uint materials;
    uint lists;
} push;

layout(location = 0) flat out uint instance_out;
layout(location = 1) flat out uint material_out;
layout(location = 2) out vec2 uv_out;

void main()
{
    const uint candidate = load_word(push.lists, RENDERER_GEOMETRY_LIST_HEADER_WORDS + uint(gl_InstanceIndex));
    const GfxRendererGeometryCluster cluster = load_geometry_cluster(push.candidates, candidate);
    const uint triangle = uint(gl_VertexIndex) / 3u;
    instance_out = candidate | RENDERER_VISIBILITY_GEOMETRY_BIT;
    material_out = load_word(push.instances, cluster.instance * GFX_RENDERER_INSTANCE_WORDS + GFX_RENDERER_INSTANCE_MATERIAL_WORD);
    if (triangle >= cluster.triangles)
    {
        gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
        uv_out = vec2(0.0);
        return;
    }
    const uint vertex = geometry_triangle(cluster, triangle)[uint(gl_VertexIndex) % 3u];
    const Model model = load_model(push.instances, cluster.instance);
    const vec3 world = apply_model(model, geometry_position(cluster, vertex));
    const mat4 view_projection = load_matrix(push.constants, push.view_word + GFX_RENDERER_VIEW_VIEW_PROJECTION_0_WORD);
    gl_Position = view_projection[0] * world.x + view_projection[1] * world.y + view_projection[2] * world.z + view_projection[3];
    uv_out = geometry_uv(cluster, vertex);
}
