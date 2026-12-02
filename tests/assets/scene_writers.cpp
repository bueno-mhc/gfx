// Draco's encoder and meshoptimizer's codecs for the scene tests (see scene_writers.hpp).
#include "scene_writers.hpp"

#include <cstddef>
#include <memory>

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
#pragma GCC diagnostic ignored "-Woverloaded-virtual"
#endif
#include <draco/compression/encode.h>
#include <draco/core/encoder_buffer.h>
#include <draco/mesh/triangle_soup_mesh_builder.h>
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include <meshoptimizer.h>

int
gfx_test_draco_encode(const float* positions,
                      const float* uvs,
                      unsigned vertices,
                      const unsigned* indices,
                      unsigned triangles,
                      int* position_id,
                      int* uv_id,
                      void* context,
                      void (*output)(void* context, const char* bytes, unsigned long long count))
{
    (void)vertices;
    draco::TriangleSoupMeshBuilder builder;
    builder.Start(static_cast<int>(triangles));
    const int position = builder.AddAttribute(draco::GeometryAttribute::POSITION, 3, draco::DT_FLOAT32);
    const int uv = uvs != nullptr ? builder.AddAttribute(draco::GeometryAttribute::TEX_COORD, 2, draco::DT_FLOAT32) : -1;
    for (unsigned face = 0; face < triangles; ++face)
    {
        const unsigned a = indices[face * 3];
        const unsigned b = indices[face * 3 + 1];
        const unsigned c = indices[face * 3 + 2];
        builder.SetAttributeValuesForFace(position, draco::FaceIndex(face), positions + a * 3, positions + b * 3, positions + c * 3);
        if (uv >= 0)
        {
            builder.SetAttributeValuesForFace(uv, draco::FaceIndex(face), uvs + a * 2, uvs + b * 2, uvs + c * 2);
        }
    }
    std::unique_ptr<draco::Mesh> mesh = builder.Finalize();
    if (mesh == nullptr)
    {
        return 1;
    }
    draco::Encoder encoder;
    encoder.SetSpeedOptions(5, 5);
    draco::EncoderBuffer buffer;
    if (!encoder.EncodeMeshToBuffer(*mesh, &buffer).ok())
    {
        return 1;
    }
    *position_id = static_cast<int>(mesh->attribute(position)->unique_id());
    *uv_id = uv >= 0 ? static_cast<int>(mesh->attribute(uv)->unique_id()) : -1;
    output(context, buffer.data(), buffer.size());
    return 0;
}

unsigned long long
gfx_test_meshopt_encode_vertices(unsigned char* output,
                                 unsigned long long capacity,
                                 const void* vertices,
                                 unsigned long long count,
                                 unsigned long long stride)
{
    (void)capacity;
    const std::size_t bound = meshopt_encodeVertexBufferBound(static_cast<std::size_t>(count), static_cast<std::size_t>(stride));
    if (output == nullptr)
    {
        return bound;
    }
    return meshopt_encodeVertexBuffer(output, bound, vertices, static_cast<std::size_t>(count), static_cast<std::size_t>(stride));
}

unsigned long long
gfx_test_meshopt_encode_indices(unsigned char* output,
                                unsigned long long capacity,
                                const unsigned* indices,
                                unsigned long long count,
                                unsigned long long vertices)
{
    (void)capacity;
    const std::size_t bound = meshopt_encodeIndexBufferBound(static_cast<std::size_t>(count), static_cast<std::size_t>(vertices));
    if (output == nullptr)
    {
        return bound;
    }
    return meshopt_encodeIndexBuffer(output, bound, indices, static_cast<std::size_t>(count));
}
