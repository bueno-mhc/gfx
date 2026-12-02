// meshoptimizer's codecs for MeshAsset (see mesh_codec.hpp). A plain translation unit.
#include "mesh_codec.hpp"

#include <cstddef>

#include <meshoptimizer.h>

int
gfx_mesh_decode_vertices(void* destination,
                         unsigned long long count,
                         unsigned long long stride,
                         const unsigned char* encoded,
                         unsigned long long size)
{
    // meshoptimizer asserts its preconditions: a damaged mesh must not reach them.
    if (stride == 0 || stride > 256 || stride % 4 != 0)
    {
        return -1;
    }
    return meshopt_decodeVertexBuffer(destination, static_cast<std::size_t>(count), static_cast<std::size_t>(stride), encoded, static_cast<std::size_t>(size)) == 0
               ? 0
               : -1;
}

int
gfx_mesh_decode_indices(void* destination,
                        unsigned long long count,
                        unsigned long long index_bytes,
                        const unsigned char* encoded,
                        unsigned long long size)
{
    if (count % 3 != 0 || (index_bytes != 2 && index_bytes != 4))
    {
        return -1;
    }
    return meshopt_decodeIndexBuffer(destination, static_cast<std::size_t>(count), static_cast<std::size_t>(index_bytes), encoded, static_cast<std::size_t>(size)) == 0
               ? 0
               : -1;
}

unsigned long long
gfx_mesh_vertex_bound(unsigned long long count,
                      unsigned long long stride)
{
    return meshopt_encodeVertexBufferBound(static_cast<std::size_t>(count), static_cast<std::size_t>(stride));
}

unsigned long long
gfx_mesh_index_bound(unsigned long long count,
                     unsigned long long vertices)
{
    return meshopt_encodeIndexBufferBound(static_cast<std::size_t>(count), static_cast<std::size_t>(vertices));
}

unsigned long long
gfx_mesh_encode_vertices(unsigned char* output,
                         unsigned long long capacity,
                         const void* vertices,
                         unsigned long long count,
                         unsigned long long stride)
{
    return meshopt_encodeVertexBuffer(output, static_cast<std::size_t>(capacity), vertices, static_cast<std::size_t>(count), static_cast<std::size_t>(stride));
}

unsigned long long
gfx_mesh_encode_indices(unsigned char* output,
                        unsigned long long capacity,
                        const unsigned int* indices,
                        unsigned long long count)
{
    return meshopt_encodeIndexBuffer(output, static_cast<std::size_t>(capacity), indices, static_cast<std::size_t>(count));
}
