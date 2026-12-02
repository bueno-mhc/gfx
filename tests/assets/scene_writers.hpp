// Compressed mesh data written for the scene tests (scene_writers.cpp, a plain translation unit over Draco's encoder and
// meshoptimizer's codecs). C types only.
#pragma once

/// Encodes the triangles @p indices (@p triangles × 3) over @p vertices positions (float × 3) and texture coordinates
/// (float × 2; may be null) as a lossless Draco mesh, its bytes through @p output; the attributes' unique ids into
/// @p position_id and @p uv_id. Returns 0 on success.
int gfx_test_draco_encode(const float* positions,
                          const float* uvs,
                          unsigned vertices,
                          const unsigned* indices,
                          unsigned triangles,
                          int* position_id,
                          int* uv_id,
                          void* context,
                          void (*output)(void* context, const char* bytes, unsigned long long count));

/// meshoptimizer's vertex codec: @p count vertices of @p stride bytes into @p output (@p capacity bytes); the bytes written.
unsigned long long gfx_test_meshopt_encode_vertices(unsigned char* output,
                                                    unsigned long long capacity,
                                                    const void* vertices,
                                                    unsigned long long count,
                                                    unsigned long long stride);

/// meshoptimizer's index codec: @p count 32-bit indices of a mesh of @p vertices into @p output; the bytes written.
unsigned long long gfx_test_meshopt_encode_indices(unsigned char* output,
                                                   unsigned long long capacity,
                                                   const unsigned* indices,
                                                   unsigned long long count,
                                                   unsigned long long vertices);
