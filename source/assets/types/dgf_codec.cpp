// AMD's DGF block decoder (DGFLib), a plain translation unit: DGF.h includes <signal.h> and the C++ standard headers, which
// cannot share a unit with `import std`.
#include "dgf_codec.hpp"

#include <DGF.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <mutex>

namespace
{

/// Assertions DGFLib reported on this thread.
thread_local unsigned t_assertions = 0;

/// Whether this thread's assertions throw (the cooker's encoding) rather than return.
thread_local bool t_throw = false;

/// What an assertion throws on a thread that asked for it.
class DgfAssertion final : public std::exception
{
public:
    [[nodiscard]] auto what() const noexcept -> const char* override
    {
        return "DGF assertion";
    }
};

/// DGFLib's assertion delegate: counted, never a break into a debugger (false); thrown on a thread encoding (DGFBaker's
/// packer, given a block it cannot pack, asserts and goes on looping).
bool
count_assertion(const char* /*file*/,
                int /*line*/,
                const char* /*condition*/)
{
    ++t_assertions;
    if (t_throw)
    {
        throw DgfAssertion{};
    }
    return false;
}

/// Bytes a block is copied into: DGFLib reads at bit positions its header computes, and a damaged header must not reach past
/// the copy (the checks below keep reads within 258 bytes).
constexpr std::size_t PADDED_BLOCK_BYTES = 512;

} // namespace

void
gfx_dgf_install_assertion_delegate(void)
{
    static std::once_flag installed;
    std::call_once(installed, [] { DGF::SetAssertDelegate(&count_assertion); });
}

void
gfx_dgf_throw_assertions(int throw_them)
{
    t_throw = throw_them != 0;
}

unsigned
gfx_dgf_take_assertions(void)
{
    const unsigned count = t_assertions;
    t_assertions = 0;
    return count;
}

int
gfx_dgf_decode_block(const unsigned char* block,
                     int* positions,
                     unsigned char* indices,
                     unsigned* vertex_count,
                     unsigned* triangle_count)
{
    gfx_dgf_install_assertion_delegate();
    // The block in a zeroed, larger buffer.
    alignas(16) std::uint8_t padded[PADDED_BLOCK_BYTES] = {};
    std::memcpy(padded, block, DGF::BLOCK_SIZE);

    // The header: what gfx writes, and a front buffer within the block.
    DGF::MetaData meta{};
    DGF::DecodeMetaData(&meta, padded);
    const std::size_t vertex_bits = std::size_t{meta.xBits} + meta.yBits + meta.zBits;
    const std::size_t front_bits = (std::size_t{meta.numVerts} * vertex_bits + 7U) / 8U * 8U;
    if (meta.numOMMDescriptors != 0 || meta.haveUserData != 0 || meta.geomIDMode != DGF::GEOMID_CONSTANT || meta.numVerts == 0
        || meta.numVerts > DGF::MAX_VERTS || meta.numTris == 0 || meta.numTris > DGF::MAX_TRIS || vertex_bits % DGF::VERTEX_BIT_ALIGNMENT != 0
        || front_bits > DGF::MAX_FRONT_BUFFER_BIT_SIZE || meta.reuseBufferIndexSize > DGF::MAX_INDEX_BITS
        || meta.exponent < DGF::EXPONENT_BIAS || meta.exponent > DGF::EXPONENT_BIAS + 24U)
    {
        return -1;
    }
    gfx_dgf_take_assertions();

    // Vertices: anchor + offset, shifted by the block's exponent (gfx encodes integers: exponent 0, raised only over trailing
    // zero bits every coordinate shares).
    DGF::OffsetVert offsets[DGF::MAX_VERTS];
    DGF::DecodeOffsetVerts(meta.numVerts, offsets, padded);
    const unsigned shift = static_cast<unsigned>(meta.exponent) - static_cast<unsigned>(DGF::EXPONENT_BIAS);
    const std::int64_t anchor[3] = {meta.anchorX, meta.anchorY, meta.anchorZ};
    for (std::size_t vertex = 0; vertex < meta.numVerts; ++vertex)
    {
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            const std::int64_t value = (anchor[axis] + offsets[vertex].xyz[axis]) * (std::int64_t{1} << shift);
            if (value < -(std::int64_t{1} << 30) || value >= (std::int64_t{1} << 30))
            {
                return -1;
            }
            positions[3 * vertex + axis] = static_cast<int>(value);
        }
    }

    // Triangles as a list of block-local indices.
    std::uint8_t list[3 * DGF::MAX_TRIS];
    if (DGF::DecodeTriangleList(list, padded) != meta.numVerts)
    {
        return -1;
    }
    for (std::size_t index = 0; index < 3U * meta.numTris; ++index)
    {
        if (list[index] >= meta.numVerts)
        {
            return -1;
        }
        indices[index] = list[index];
    }
    if (gfx_dgf_take_assertions() != 0)
    {
        return -1;
    }
    *vertex_count = meta.numVerts;
    *triangle_count = meta.numTris;
    return 0;
}
