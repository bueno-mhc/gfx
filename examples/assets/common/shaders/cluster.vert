#version 460
// The clusters the traversal kept, one instance each (the draw's indirect arguments): vertex v is corner v % 3 of triangle
// v / 3 of the cluster, pulled from the pool's decoded page; triangles past the cluster's count collapse to a point. Instances
// of the terrain's material are drawn no lower than the water's surface (flat water).
#extension GL_GOOGLE_include_directive : require

#include "gfx/assets/geometry.glsl"
#include "clusters.glsl"
#include "cluster_push.glsl"

layout(location = 0) out vec3 world_normal;
layout(location = 1) flat out vec3 base_color;
layout(location = 2) out vec3 world_position;
layout(location = 3) flat out uint material;

// A color of @p value (a hash).
vec3 hashed_color(uint value)
{
    value = (value ^ 61u) ^ (value >> 16u);
    value *= 9u;
    value ^= value >> 4u;
    value *= 0x27d4eb2du;
    value ^= value >> 15u;
    return vec3(float(value & 255u), float((value >> 8u) & 255u), float((value >> 16u) & 255u)) / 255.0 * 0.8 + 0.15;
}

// A color per level (the finest first).
vec3 level_color(uint level)
{
    const vec3 COLORS[8] = vec3[8](vec3(0.95, 0.20, 0.15), vec3(0.98, 0.55, 0.10), vec3(0.95, 0.90, 0.15), vec3(0.35, 0.85, 0.25),
                                   vec3(0.15, 0.75, 0.80), vec3(0.20, 0.40, 0.95), vec3(0.60, 0.30, 0.90), vec3(0.85, 0.85, 0.85));
    return COLORS[min(level, 7u)];
}

void main()
{
    uint word = LISTS + COUNT_CLUSTERS * push.list_capacity * 2u + uint(gl_InstanceIndex) * 2u;
    uint instance_index = scratch_buffers[nonuniformEXT(push.scratch)].words[word];
    uint cluster = scratch_buffers[nonuniformEXT(push.scratch)].words[word + 1u];
    Instance instance = instance_buffers[nonuniformEXT(push.instances)].instances[instance_index];
    GfxGeometry geometry = gfx_geometry(push.table, instance.geometry.x);
    GfxGeometryClusterData data = gfx_geometry_cluster_data(geometry, cluster);
    uint triangle = uint(gl_VertexIndex) / 3u;
    world_normal = vec3(0.0, 1.0, 0.0);
    base_color = vec3(0.0);
    world_position = vec3(0.0);
    material = instance.geometry.w;
    if (triangle >= data.triangles)
    {
        gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    uint vertex = gfx_geometry_triangle(geometry, data, triangle)[uint(gl_VertexIndex) % 3u];
    vec3 local = gfx_geometry_position(geometry, data, vertex);
    vec3 world = instance.position_scale.xyz + instance.position_scale.w * rotate(instance.rotation, local);
    world_normal = rotate(instance.rotation, gfx_geometry_normal(geometry, data, vertex));
    if ((instance.geometry.w & 255u) == 1u && (push.flags & 2u) != 0u && world.y < push.water_level)
    {
        world.y = push.water_level;
        world_normal = vec3(0.0, 1.0, 0.0);
    }
    world_position = world;
    gl_Position = view_buffers[nonuniformEXT(push.view)].view_projection * vec4(world, 1.0);

    GfxGeometryCluster record = gfx_geometry_cluster(geometry, cluster);
    if (push.mode == 0u)
    {
        // The instance's color, varied a little by its seed (none: as given).
        uint seed = instance.geometry.w >> 8u;
        float shade = seed == 0u ? 1.0 : 0.85 + 0.3 * float(seed & 255u) / 255.0;
        base_color = unpackUnorm4x8(instance.geometry.z).rgb * shade;
    }
    else if (push.mode == 1u)
    {
        base_color = hashed_color(cluster * 7919u + instance_index * 104729u);
    }
    else if (push.mode == 2u)
    {
        base_color = level_color(gfx_geometry_group(geometry, record.group).level);
    }
    else
    {
        base_color = hashed_color(gfx_geometry_group(geometry, record.group).page * 31u + instance.geometry.x * 977u);
    }
}
