// Draco and meshoptimizer behind a header free of the standard library, for the scene importer (KHR_draco_mesh_compression,
// EXT_meshopt_compression) and the mesh cooker (deduplication, vertex cache, overdraw and fetch optimization, half floats).
// C types only.
#pragma once

/// A decoded Draco mesh.
struct GfxDracoMesh;

/// Decodes the Draco mesh in @p bytes: its points and faces into @p points and @p faces. Returns 0, or 1 when damaged or not a
/// triangle mesh. On success *mesh must be freed.
int gfx_draco_decode(const unsigned char* bytes,
                     unsigned long long size,
                     GfxDracoMesh** mesh,
                     unsigned* points,
                     unsigned* faces);

/// Reads the attribute of unique id @p id as @p components floats a point (normalized integers converted) into @p output
/// (points × components floats). Returns 0, or 1 when the mesh has no such attribute.
int gfx_draco_attribute(const GfxDracoMesh* mesh,
                        int id,
                        unsigned components,
                        float* output);

/// Reads the attribute of unique id @p id as 4 unsigned 16-bit integers a point (joints). Returns 0, or 1.
int gfx_draco_attribute_u16(const GfxDracoMesh* mesh,
                            int id,
                            unsigned short* output);

/// Reads the faces' point indices (faces × 3) into @p output.
void gfx_draco_indices(const GfxDracoMesh* mesh,
                       unsigned* output);

/// Frees @p mesh (null: nothing).
void gfx_draco_free(GfxDracoMesh* mesh);

/// Decodes an EXT_meshopt_compression stream: @p mode 0 ATTRIBUTES, 1 TRIANGLES, 2 INDICES; @p filter 0 NONE, 1 OCTAHEDRAL,
/// 2 QUATERNION, 3 EXPONENTIAL; @p count elements of @p stride bytes into @p destination. Returns 0, or 1 when damaged.
int gfx_meshopt_decode(int mode,
                       int filter,
                       void* destination,
                       unsigned long long count,
                       unsigned long long stride,
                       const unsigned char* source,
                       unsigned long long size);

/// Deduplicates @p vertex_count vertices of @p stride bytes referenced by @p indices: the remap table (old → new) in @p remap,
/// returns the vertices left.
unsigned long long gfx_mesh_generate_remap(unsigned* remap,
                                           const unsigned* indices,
                                           unsigned long long index_count,
                                           const void* vertices,
                                           unsigned long long vertex_count,
                                           unsigned long long stride);

/// Writes @p vertices remapped by @p remap into @p destination (@p count: the vertices before remapping).
void gfx_mesh_remap_vertices(void* destination,
                             const void* vertices,
                             unsigned long long count,
                             unsigned long long stride,
                             const unsigned* remap);

/// Writes @p indices remapped by @p remap into @p destination.
void gfx_mesh_remap_indices(unsigned* destination,
                            const unsigned* indices,
                            unsigned long long count,
                            const unsigned* remap);

/// Reorders the triangles of @p indices (in place) for the vertex cache, then against overdraw (positions: float × 3 at the
/// start of each vertex of @p stride bytes; @p threshold: 1.05 lets the vertex cache lose 5 %).
void gfx_mesh_optimize_triangles(unsigned* indices,
                                 unsigned long long index_count,
                                 const void* vertices,
                                 unsigned long long vertex_count,
                                 unsigned long long stride,
                                 float threshold);

/// The remap table ordering vertices by first use in @p indices (vertex fetch): returns the vertices used.
unsigned long long gfx_mesh_fetch_remap(unsigned* remap,
                                        const unsigned* indices,
                                        unsigned long long index_count,
                                        unsigned long long vertex_count);

/// @p value as a half float (round to nearest even).
unsigned short gfx_quantize_half(float value);

/// A half float as a float.
float gfx_dequantize_half(unsigned short value);
