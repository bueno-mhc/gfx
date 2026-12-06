// AMD's DGF baker (DGFBaker), a plain translation unit: its headers include the C++ standard library and <signal.h>, which
// cannot share a unit with `import std`.
#include "dgf_encode.hpp"

#include "../types/dgf_codec.hpp"

#include <DGF.h>
#include <DGFBaker.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <vector>

int
gfx_dgf_encode_cluster(const int* positions,
                       unsigned vertex_count,
                       const unsigned char* indices,
                       unsigned triangle_count,
                       unsigned char* blocks,
                       unsigned block_capacity,
                       unsigned* block_count,
                       unsigned char* table,
                       unsigned table_capacity,
                       unsigned* table_count)
{
    if (vertex_count == 0 || vertex_count > DGFBaker::MAX_CLUSTER_VERTICES || triangle_count == 0
        || triangle_count > DGFBaker::MAX_CLUSTER_FACES)
    {
        return -1;
    }
    gfx_dgf_install_assertion_delegate();
    gfx_dgf_take_assertions();
    // An assertion of the baker's ends the encoding (its packer would otherwise loop on a block it cannot pack).
    struct ThrowingAssertions
    {
        ThrowingAssertions()
        {
            gfx_dgf_throw_assertions(1);
        }
        ~ThrowingAssertions()
        {
            gfx_dgf_throw_assertions(0);
        }
        ThrowingAssertions(const ThrowingAssertions&) = delete;
        ThrowingAssertions& operator=(const ThrowingAssertions&) = delete;
    } throwing;
    try
    {
        // The cluster as DGFBaker reads a clustered mesh: integer coordinates as floats (exact: below 2^24 in magnitude).
        std::vector<float> floats(3U * std::size_t{vertex_count});
        for (std::size_t index = 0; index < floats.size(); ++index)
        {
            floats[index] = static_cast<float>(positions[index]);
        }
        const DGFBaker::ClusteredMesh mesh(
            1,
            [&](std::size_t, float* output, std::size_t maximum) -> std::size_t
            {
                const std::size_t count = vertex_count < maximum ? vertex_count : maximum;
                std::memcpy(output, floats.data(), 3U * count * sizeof(float));
                return count;
            },
            [&](std::size_t, std::uint8_t* output, std::size_t maximum) -> std::size_t
            {
                const std::size_t count = triangle_count < maximum ? triangle_count : maximum;
                std::memcpy(output, indices, 3U * count);
                return count;
            },
            [&](std::size_t, DGFBaker::TriangleAttributes* output, std::size_t maximum) -> std::size_t
            {
                const std::size_t count = triangle_count < maximum ? triangle_count : maximum;
                for (std::size_t index = 0; index < count; ++index)
                {
                    output[index] = DGFBaker::TriangleAttributes{};
                }
                return count;
            });
        DGFBaker::Config config{};
        config.quantizationMode = DGFBaker::QuantizationMode::EXPLICIT_EXPONENT;
        config.quantizationExponent = 0;
        config.enableExponentAdjust = true;
        config.generateVertexTable = true;
        config.weldVertices = false;
        config.postQuantizationWelding = false;
        config.allowInternalThreading = false;
        config.packer = DGFBaker::PackerMode::SAH;
        DGFBaker::Baker baker(config);
        const DGFBaker::BakerOutputPreclustered output = baker.BakeDGFPreclustered(mesh);
        if (gfx_dgf_take_assertions() != 0 || output.clusters.size() != 1)
        {
            return -1;
        }
        const auto& cluster = output.clusters.front();
        const std::size_t count = cluster.dgfBlocks.size() / DGF::BLOCK_SIZE;
        if (cluster.dgfBlocks.size() % DGF::BLOCK_SIZE != 0 || count == 0 || count > block_capacity
            || cluster.vertexTable.size() > table_capacity)
        {
            return -1;
        }
        // Every triangle in a block (DGF drops degenerate ones, which the cooker never makes).
        std::size_t triangles = 0;
        for (std::size_t block = 0; block < count; ++block)
        {
            triangles += DGF::DecodeTriangleCount(cluster.dgfBlocks.data() + block * DGF::BLOCK_SIZE);
        }
        if (triangles != triangle_count)
        {
            return -1;
        }
        std::memcpy(blocks, cluster.dgfBlocks.data(), cluster.dgfBlocks.size());
        std::memcpy(table, cluster.vertexTable.data(), cluster.vertexTable.size());
        *block_count = static_cast<unsigned>(count);
        *table_count = static_cast<unsigned>(cluster.vertexTable.size());
        return 0;
    }
    catch (const std::exception&)
    {
        return -1;
    }
}
