// meshoptimizer's cluster level-of-detail builder (see cluster_lod.hpp). A plain translation unit.
#include "cluster_lod.hpp"

#include <cstddef>

#include <meshoptimizer.h>

#define CLUSTERLOD_IMPLEMENTATION
#include <clusterlod.h>

namespace
{

/// The context clodBuild() calls back with: the caller's callback and context.
struct Forward
{
    void* context;
    GfxClusterLodOutput output;
};

int
forward_group(void* context,
              clodGroup group,
              const clodCluster* clusters,
              size_t cluster_count)
{
    const Forward& forward = *static_cast<const Forward*>(context);
    const GfxClusterLodGroup converted{.depth = group.depth,
                                       .center = {group.simplified.center[0], group.simplified.center[1], group.simplified.center[2]},
                                       .radius = group.simplified.radius,
                                       .error = group.simplified.error};
    // At most a partition's size (target 16, a third more at most) of clusters: converted in fixed storage.
    constexpr size_t MAXIMUM_CLUSTERS = 256;
    GfxClusterLodCluster converted_clusters[MAXIMUM_CLUSTERS];
    if (cluster_count > MAXIMUM_CLUSTERS)
    {
        return forward.output(forward.context, &converted, nullptr, cluster_count);
    }
    for (size_t index = 0; index < cluster_count; ++index)
    {
        const clodCluster& cluster = clusters[index];
        converted_clusters[index] = GfxClusterLodCluster{.refined = cluster.refined,
                                                         .center = {cluster.bounds.center[0], cluster.bounds.center[1], cluster.bounds.center[2]},
                                                         .radius = cluster.bounds.radius,
                                                         .indices = cluster.indices,
                                                         .index_count = cluster.index_count,
                                                         .vertex_count = cluster.vertex_count};
    }
    return forward.output(forward.context, &converted, converted_clusters, cluster_count);
}

} // namespace

unsigned long long
gfx_cluster_lod_build(const GfxClusterLodSettings* settings,
                      const GfxClusterLodMesh* mesh,
                      void* context,
                      GfxClusterLodOutput output)
{
    // meshoptimizer asserts its preconditions: what reaches it is checked first.
    if (settings->max_triangles < 16 || settings->max_triangles > 256 || mesh->index_count % 3 != 0 || mesh->index_count == 0 || mesh->vertex_count == 0
        || settings->attribute_count > mesh->attribute_stride || mesh->attribute_stride > 16
        || (settings->attribute_count > 0 && (mesh->attributes == nullptr || settings->attribute_weights == nullptr))
        || (mesh->attribute_stride > 0 && settings->attribute_protect_mask >= (1U << mesh->attribute_stride))
        || (mesh->attribute_stride == 0 && settings->attribute_protect_mask != 0))
    {
        return 0;
    }
    for (unsigned long long index = 0; index < mesh->index_count; ++index)
    {
        if (mesh->indices[index] >= mesh->vertex_count)
        {
            return 0;
        }
    }
    clodConfig config = clodDefaultConfig(settings->max_triangles);
    config.optimize_bounds = true;
    if (settings->partition_size > 0)
    {
        config.partition_size = settings->partition_size;
    }
    clodMesh source{};
    source.indices = mesh->indices;
    source.index_count = static_cast<size_t>(mesh->index_count);
    source.vertex_count = static_cast<size_t>(mesh->vertex_count);
    source.vertex_positions = mesh->positions;
    source.vertex_positions_stride = sizeof(float) * 3;
    source.vertex_attributes = mesh->attributes;
    source.vertex_attributes_stride = sizeof(float) * mesh->attribute_stride;
    source.vertex_lock = mesh->vertex_lock;
    source.attribute_weights = settings->attribute_weights;
    source.attribute_count = settings->attribute_count;
    source.attribute_protect_mask = settings->attribute_protect_mask;
    Forward forward{.context = context, .output = output};
    return clodBuild(config, source, &forward, &forward_group);
}

unsigned long long
gfx_cluster_lod_local_indices(unsigned int* vertices,
                              unsigned char* triangles,
                              const unsigned int* indices,
                              unsigned long long index_count)
{
    return clodLocalIndices(vertices, triangles, indices, static_cast<size_t>(index_count));
}

unsigned int
gfx_cluster_lod_cone(const float* positions,
                     unsigned long long vertex_count,
                     const unsigned int* vertices,
                     const unsigned char* triangles,
                     unsigned long long triangle_count)
{
    // The cluster's triangles as indices of the mesh's vertices (a cluster has at most 256 triangles).
    unsigned int indices[3 * 256];
    if (triangle_count == 0 || triangle_count > 256)
    {
        return 0;
    }
    for (unsigned long long index = 0; index < 3 * triangle_count; ++index)
    {
        indices[index] = vertices[triangles[index]];
    }
    const meshopt_Bounds bounds = meshopt_computeClusterBounds(indices, static_cast<size_t>(3 * triangle_count), positions,
                                                               static_cast<size_t>(vertex_count), 3 * sizeof(float));
    return static_cast<unsigned int>(static_cast<unsigned char>(bounds.cone_axis_s8[0]))
           | static_cast<unsigned int>(static_cast<unsigned char>(bounds.cone_axis_s8[1])) << 8U
           | static_cast<unsigned int>(static_cast<unsigned char>(bounds.cone_axis_s8[2])) << 16U
           | static_cast<unsigned int>(static_cast<unsigned char>(bounds.cone_cutoff_s8)) << 24U;
}
