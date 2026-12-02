// Draco and meshoptimizer for the scene importer and the mesh cooker (see scene_codec.hpp). A plain translation unit.
#include "scene_codec.hpp"

#include <cstddef>
#include <cstring>
#include <memory>
#include <new>

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
#pragma GCC diagnostic ignored "-Woverloaded-virtual"
#endif
#include <draco/compression/decode.h>
#include <draco/core/decoder_buffer.h>
#include <draco/mesh/mesh.h>
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include <meshoptimizer.h>

struct GfxDracoMesh
{
    std::unique_ptr<draco::Mesh> mesh;
};

int
gfx_draco_decode(const unsigned char* bytes,
                 unsigned long long size,
                 GfxDracoMesh** mesh,
                 unsigned* points,
                 unsigned* faces)
{
    *mesh = nullptr;
    try
    {
        draco::DecoderBuffer buffer;
        buffer.Init(reinterpret_cast<const char*>(bytes), static_cast<std::size_t>(size));
        draco::StatusOr<draco::EncodedGeometryType> type = draco::Decoder::GetEncodedGeometryType(&buffer);
        if (!type.ok() || type.value() != draco::TRIANGULAR_MESH)
        {
            return 1;
        }
        draco::Decoder decoder;
        draco::StatusOr<std::unique_ptr<draco::Mesh>> decoded = decoder.DecodeMeshFromBuffer(&buffer);
        if (!decoded.ok() || decoded.value() == nullptr)
        {
            return 1;
        }
        auto* result = new (std::nothrow) GfxDracoMesh{std::move(decoded).value()};
        if (result == nullptr)
        {
            return 1;
        }
        *points = result->mesh->num_points();
        *faces = result->mesh->num_faces();
        *mesh = result;
        return 0;
    }
    catch (...)
    {
        return 1;
    }
}

int
gfx_draco_attribute(const GfxDracoMesh* mesh,
                    int id,
                    unsigned components,
                    float* output)
{
    const draco::PointAttribute* attribute = mesh->mesh->GetAttributeByUniqueId(static_cast<std::uint32_t>(id));
    if (attribute == nullptr || attribute->num_components() == 0)
    {
        return 1;
    }
    float values[16] = {};
    for (draco::PointIndex point(0); point < mesh->mesh->num_points(); ++point)
    {
        if (!attribute->ConvertValue<float>(attribute->mapped_index(point), static_cast<std::int8_t>(attribute->num_components() < 16 ? attribute->num_components() : 16), values))
        {
            return 1;
        }
        std::memcpy(output + static_cast<std::size_t>(point.value()) * components, values, components * sizeof(float));
    }
    return 0;
}

int
gfx_draco_attribute_u16(const GfxDracoMesh* mesh,
                        int id,
                        unsigned short* output)
{
    const draco::PointAttribute* attribute = mesh->mesh->GetAttributeByUniqueId(static_cast<std::uint32_t>(id));
    if (attribute == nullptr)
    {
        return 1;
    }
    std::uint16_t values[4] = {};
    for (draco::PointIndex point(0); point < mesh->mesh->num_points(); ++point)
    {
        if (!attribute->ConvertValue<std::uint16_t>(attribute->mapped_index(point), 4, values))
        {
            return 1;
        }
        std::memcpy(output + static_cast<std::size_t>(point.value()) * 4, values, sizeof(values));
    }
    return 0;
}

void
gfx_draco_indices(const GfxDracoMesh* mesh,
                  unsigned* output)
{
    for (draco::FaceIndex face(0); face < mesh->mesh->num_faces(); ++face)
    {
        const draco::Mesh::Face& corners = mesh->mesh->face(face);
        for (std::size_t corner = 0; corner < 3; ++corner)
        {
            output[static_cast<std::size_t>(face.value()) * 3 + corner] = corners[corner].value();
        }
    }
}

void
gfx_draco_free(GfxDracoMesh* mesh)
{
    delete mesh;
}

int
gfx_meshopt_decode(int mode,
                   int filter,
                   void* destination,
                   unsigned long long count,
                   unsigned long long stride,
                   const unsigned char* source,
                   unsigned long long size)
{
    const auto elements = static_cast<std::size_t>(count);
    const auto bytes = static_cast<std::size_t>(stride);
    // meshoptimizer asserts its preconditions: a damaged document must not reach them. Filters apply to attributes only.
    const bool vertex_stride = bytes > 0 && bytes <= 256 && bytes % 4 == 0;
    const bool index_stride = bytes == 2 || bytes == 4;
    if ((mode == 0 && !vertex_stride) || (mode == 1 && (!index_stride || elements % 3 != 0)) || (mode == 2 && !index_stride)
        || (filter != 0 && mode != 0) || (filter == 1 && bytes != 4 && bytes != 8) || (filter == 2 && bytes != 8))
    {
        return 1;
    }
    int result = -1;
    switch (mode)
    {
        case 0:
            result = meshopt_decodeVertexBuffer(destination, elements, bytes, source, static_cast<std::size_t>(size));
            break;
        case 1:
            result = meshopt_decodeIndexBuffer(destination, elements, bytes, source, static_cast<std::size_t>(size));
            break;
        case 2:
            result = meshopt_decodeIndexSequence(destination, elements, bytes, source, static_cast<std::size_t>(size));
            break;
        default:
            return 1;
    }
    if (result != 0)
    {
        return 1;
    }
    switch (filter)
    {
        case 1:
            meshopt_decodeFilterOct(destination, elements, bytes);
            break;
        case 2:
            meshopt_decodeFilterQuat(destination, elements, bytes);
            break;
        case 3:
            meshopt_decodeFilterExp(destination, elements, bytes);
            break;
        default:
            break;
    }
    return 0;
}

unsigned long long
gfx_mesh_generate_remap(unsigned* remap,
                        const unsigned* indices,
                        unsigned long long index_count,
                        const void* vertices,
                        unsigned long long vertex_count,
                        unsigned long long stride)
{
    return meshopt_generateVertexRemap(remap, indices, static_cast<std::size_t>(index_count), vertices, static_cast<std::size_t>(vertex_count),
                                       static_cast<std::size_t>(stride));
}

void
gfx_mesh_remap_vertices(void* destination,
                        const void* vertices,
                        unsigned long long count,
                        unsigned long long stride,
                        const unsigned* remap)
{
    meshopt_remapVertexBuffer(destination, vertices, static_cast<std::size_t>(count), static_cast<std::size_t>(stride), remap);
}

void
gfx_mesh_remap_indices(unsigned* destination,
                       const unsigned* indices,
                       unsigned long long count,
                       const unsigned* remap)
{
    meshopt_remapIndexBuffer(destination, indices, static_cast<std::size_t>(count), remap);
}

void
gfx_mesh_optimize_triangles(unsigned* indices,
                            unsigned long long index_count,
                            const void* vertices,
                            unsigned long long vertex_count,
                            unsigned long long stride,
                            float threshold)
{
    meshopt_optimizeVertexCache(indices, indices, static_cast<std::size_t>(index_count), static_cast<std::size_t>(vertex_count));
    meshopt_optimizeOverdraw(indices, indices, static_cast<std::size_t>(index_count), static_cast<const float*>(vertices), static_cast<std::size_t>(vertex_count),
                             static_cast<std::size_t>(stride), threshold);
}

unsigned long long
gfx_mesh_fetch_remap(unsigned* remap,
                     const unsigned* indices,
                     unsigned long long index_count,
                     unsigned long long vertex_count)
{
    return meshopt_optimizeVertexFetchRemap(remap, indices, static_cast<std::size_t>(index_count), static_cast<std::size_t>(vertex_count));
}

unsigned short
gfx_quantize_half(float value)
{
    return meshopt_quantizeHalf(value);
}

float
gfx_dequantize_half(unsigned short value)
{
    return meshopt_dequantizeHalf(value);
}
