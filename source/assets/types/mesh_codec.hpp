// meshoptimizer's vertex and index codecs behind a header free of the standard library, for MeshAsset (decoding cooked
// meshes) and its writer. C types only.
#pragma once

/// Decodes @p count vertices of @p stride bytes from @p encoded (@p size bytes) into @p destination. Returns 0, or -1 when
/// the stream is damaged.
int gfx_mesh_decode_vertices(void* destination,
                             unsigned long long count,
                             unsigned long long stride,
                             const unsigned char* encoded,
                             unsigned long long size);

/// Decodes @p count indices of @p index_bytes (2 or 4) bytes from @p encoded into @p destination. Returns 0, or -1.
int gfx_mesh_decode_indices(void* destination,
                            unsigned long long count,
                            unsigned long long index_bytes,
                            const unsigned char* encoded,
                            unsigned long long size);

/// The most bytes encoding @p count vertices of @p stride bytes takes.
unsigned long long gfx_mesh_vertex_bound(unsigned long long count,
                                         unsigned long long stride);

/// The most bytes encoding @p count indices of a mesh of @p vertices vertices takes.
unsigned long long gfx_mesh_index_bound(unsigned long long count,
                                        unsigned long long vertices);

/// Encodes @p count vertices of @p stride bytes into @p output (@p capacity bytes): the bytes written (0: failed).
unsigned long long gfx_mesh_encode_vertices(unsigned char* output,
                                            unsigned long long capacity,
                                            const void* vertices,
                                            unsigned long long count,
                                            unsigned long long stride);

/// Encodes @p count 32-bit indices (a multiple of 3) into @p output: the bytes written (0: failed).
unsigned long long gfx_mesh_encode_indices(unsigned char* output,
                                           unsigned long long capacity,
                                           const unsigned int* indices,
                                           unsigned long long count);
