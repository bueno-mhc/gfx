// meshoptimizer's cluster level-of-detail builder (demo/clusterlod.h, MIT, same author and release as meshoptimizer) behind a
// header free of the standard library, for the virtualized-geometry cooker. C types only.
#pragma once

/// How clusters are built (clusterlod.h's default configuration otherwise).
struct GfxClusterLodSettings
{
    unsigned int max_triangles;         ///< Triangles (and vertices) of a cluster at most: 16 to 256.
    const float* attribute_weights;     ///< A weight per attribute float (may be null when attribute_count is 0).
    unsigned int attribute_count;       ///< Attribute floats per vertex used by the simplifier.
    unsigned int attribute_protect_mask; ///< Attribute floats whose discontinuities are kept (bit k: float k).
    unsigned int partition_size;        ///< Clusters a group aims for (a third more at most); 0: clusterlod.h's 16.
};

/// The mesh: positions (3 floats a vertex) and attributes (attribute_stride floats a vertex), triangles.
struct GfxClusterLodMesh
{
    const float* positions;
    unsigned long long vertex_count;
    const float* attributes;            ///< May be null when the settings use no attribute.
    unsigned int attribute_stride;      ///< Floats a vertex in attributes.
    const unsigned int* indices;
    unsigned long long index_count;     ///< A multiple of 3.
    const unsigned char* vertex_lock;   ///< May be null: a byte per vertex, 1 for vertices simplification must keep.
};

/// A group of clusters as clusterlod.h emits it: the level it was made at and its simplified version's sphere and error
/// (error 3.4e38 for terminal groups).
struct GfxClusterLodGroup
{
    int depth;
    float center[3];
    float radius;
    float error;
};

/// A cluster of a group: the group it refines (-1: the original geometry), its culling sphere, its triangles (indices into
/// the mesh's vertices) and its unique vertices.
struct GfxClusterLodCluster
{
    int refined;
    float center[3];
    float radius;
    const unsigned int* indices;
    unsigned long long index_count;
    unsigned long long vertex_count;
};

/// Called for each group in sequence; returns the id clusters made by simplifying this group refer to (their refined).
typedef int (*GfxClusterLodOutput)(void* context,
                                   const GfxClusterLodGroup* group,
                                   const GfxClusterLodCluster* clusters,
                                   unsigned long long cluster_count);

/// Builds the cluster graph of @p mesh with @p settings, calling @p output for each group: the clusters made, or 0 when the
/// settings or the mesh are out of range (meshoptimizer asserts them; they are checked first).
unsigned long long gfx_cluster_lod_build(const GfxClusterLodSettings* settings,
                                         const GfxClusterLodMesh* mesh,
                                         void* context,
                                         GfxClusterLodOutput output);

/// A cluster's triangles as local indices: fills @p vertices (unique mesh vertices, in first use order) and @p triangles
/// (8-bit indices into them, three per triangle) so that vertices[triangles[i]] == indices[i]; returns the unique vertices.
unsigned long long gfx_cluster_lod_local_indices(unsigned int* vertices,
                                                 unsigned char* triangles,
                                                 const unsigned int* indices,
                                                 unsigned long long index_count);

/// A cluster's backface cone (meshoptimizer's meshopt_computeClusterBounds(), its conservative 8-bit form) packed in a word: the
/// axis's x, y, z snorm8 in bits 0-7, 8-15, 16-23 and the cutoff's snorm8 in bits 24-31 (docs/asset-formats.md "Virtualized
/// geometry"). @p positions holds three floats per mesh vertex (@p vertex_count of them); the cluster's triangles are
/// @p vertices[@p triangles[i]] (three local indices a triangle, @p triangle_count triangles).
unsigned int gfx_cluster_lod_cone(const float* positions,
                                  unsigned long long vertex_count,
                                  const unsigned int* vertices,
                                  const unsigned char* triangles,
                                  unsigned long long triangle_count);
