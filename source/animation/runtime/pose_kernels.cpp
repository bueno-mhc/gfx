// The SIMD kernels of the animation runtime (pose_kernels.hpp), on SIMDe's portable SSE intrinsics: native SSE on
// x86-64, NEON on 64-bit ARM, WASM SIMD on WebAssembly, scalar code elsewhere. Each operation is the one the constexpr
// reference performs, in the same order (and the build disables contraction into fused multiply-adds), so the results are
// the same bits.
#include <x86/sse.h>

#include "pose_kernels.hpp"

namespace gfx::animation::pose_kernels
{

namespace
{

/// Floats of a SoA group and of a matrix.
constexpr Size GROUP_FLOATS = 40;
constexpr Size MATRIX_FLOATS = 12;
constexpr unsigned short NO_PARENT = 0xFFFF;

/// The rows of four joints' matrices (four lanes each): m[r][c] in rows[r][c].
struct MatrixLanes
{
    simde__m128 elements[3][4];
};

/// The matrices of the four joints of the group at @p group, in lanes (as to_affine() computes each).
auto
compose_group(const float* group) noexcept -> MatrixLanes
{
    const simde__m128 translation_x = simde_mm_load_ps(group);
    const simde__m128 translation_y = simde_mm_load_ps(group + 4);
    const simde__m128 translation_z = simde_mm_load_ps(group + 8);
    const simde__m128 x = simde_mm_load_ps(group + 12);
    const simde__m128 y = simde_mm_load_ps(group + 16);
    const simde__m128 z = simde_mm_load_ps(group + 20);
    const simde__m128 w = simde_mm_load_ps(group + 24);
    const simde__m128 scale_x = simde_mm_load_ps(group + 28);
    const simde__m128 scale_y = simde_mm_load_ps(group + 32);
    const simde__m128 scale_z = simde_mm_load_ps(group + 36);
    const simde__m128 one = simde_mm_set1_ps(1.0F);
    const simde__m128 two = simde_mm_set1_ps(2.0F);

    // The products of the quaternion's components.
    const simde__m128 xx = simde_mm_mul_ps(x, x);
    const simde__m128 yy = simde_mm_mul_ps(y, y);
    const simde__m128 zz = simde_mm_mul_ps(z, z);
    const simde__m128 xy = simde_mm_mul_ps(x, y);
    const simde__m128 xz = simde_mm_mul_ps(x, z);
    const simde__m128 yz = simde_mm_mul_ps(y, z);
    const simde__m128 wx = simde_mm_mul_ps(w, x);
    const simde__m128 wy = simde_mm_mul_ps(w, y);
    const simde__m128 wz = simde_mm_mul_ps(w, z);

    // (1 − 2 (a + b)) · s and 2 (a ± b) · s, as to_affine() writes them.
    const auto diagonal = [&](simde__m128 first, simde__m128 second, simde__m128 scale) noexcept
    {
        return simde_mm_mul_ps(simde_mm_sub_ps(one, simde_mm_mul_ps(two, simde_mm_add_ps(first, second))), scale);
    };
    const auto sum = [&](simde__m128 first, simde__m128 second, simde__m128 scale) noexcept
    {
        return simde_mm_mul_ps(simde_mm_mul_ps(two, simde_mm_add_ps(first, second)), scale);
    };
    const auto difference = [&](simde__m128 first, simde__m128 second, simde__m128 scale) noexcept
    {
        return simde_mm_mul_ps(simde_mm_mul_ps(two, simde_mm_sub_ps(first, second)), scale);
    };
    MatrixLanes lanes{};
    lanes.elements[0][0] = diagonal(yy, zz, scale_x);
    lanes.elements[0][1] = difference(xy, wz, scale_y);
    lanes.elements[0][2] = sum(xz, wy, scale_z);
    lanes.elements[0][3] = translation_x;
    lanes.elements[1][0] = sum(xy, wz, scale_x);
    lanes.elements[1][1] = diagonal(xx, zz, scale_y);
    lanes.elements[1][2] = difference(yz, wx, scale_z);
    lanes.elements[1][3] = translation_y;
    lanes.elements[2][0] = difference(xz, wy, scale_x);
    lanes.elements[2][1] = sum(yz, wx, scale_y);
    lanes.elements[2][2] = diagonal(xx, yy, scale_z);
    lanes.elements[2][3] = translation_z;
    return lanes;
}

/// Writes the lanes' four matrices (12 floats each) to @p matrices: each row of four lanes transposed to four rows.
void
store_group(MatrixLanes lanes,
            float* matrices) noexcept
{
    for (Size row = 0; row < 3; ++row)
    {
        simde__m128 column_0 = lanes.elements[row][0];
        simde__m128 column_1 = lanes.elements[row][1];
        simde__m128 column_2 = lanes.elements[row][2];
        simde__m128 column_3 = lanes.elements[row][3];
        SIMDE_MM_TRANSPOSE4_PS(column_0, column_1, column_2, column_3);
        simde_mm_store_ps(matrices + 0 * MATRIX_FLOATS + row * 4, column_0);
        simde_mm_store_ps(matrices + 1 * MATRIX_FLOATS + row * 4, column_1);
        simde_mm_store_ps(matrices + 2 * MATRIX_FLOATS + row * 4, column_2);
        simde_mm_store_ps(matrices + 3 * MATRIX_FLOATS + row * 4, column_3);
    }
}

} // namespace

void
compose_matrices(const float* groups,
                 Size joint_count,
                 float* matrices) noexcept
{
    // Whole groups straight into the output; the last partial group through a scratch block.
    const Size whole = joint_count / 4;
    for (Size group = 0; group < whole; ++group)
    {
        store_group(compose_group(groups + group * GROUP_FLOATS), matrices + group * 4 * MATRIX_FLOATS);
    }
    const Size remaining = joint_count - whole * 4;
    if (remaining != 0)
    {
        alignas(16) float scratch[4 * MATRIX_FLOATS];
        store_group(compose_group(groups + whole * GROUP_FLOATS), scratch);
        for (Size index = 0; index < remaining * MATRIX_FLOATS; ++index)
        {
            matrices[whole * 4 * MATRIX_FLOATS + index] = scratch[index];
        }
    }
}

void
multiply_hierarchy(const unsigned short* parents,
                   Size joint_count,
                   float* matrices) noexcept
{
    // Each row of the result: Σ parent[r][k] · local row k, then (0, 0, 0, parent[r][3]) added (multiply()'s order).
    for (Size joint = 0; joint < joint_count; ++joint)
    {
        const unsigned short parent = parents[joint];
        if (parent == NO_PARENT)
        {
            continue;
        }
        float* local = matrices + joint * MATRIX_FLOATS;
        const float* model = matrices + Size{parent} * MATRIX_FLOATS;
        const simde__m128 local_0 = simde_mm_load_ps(local);
        const simde__m128 local_1 = simde_mm_load_ps(local + 4);
        const simde__m128 local_2 = simde_mm_load_ps(local + 8);
        for (Size row = 0; row < 3; ++row)
        {
            const float* factors = model + row * 4;
            simde__m128 value = simde_mm_mul_ps(simde_mm_set1_ps(factors[0]), local_0);
            value = simde_mm_add_ps(value, simde_mm_mul_ps(simde_mm_set1_ps(factors[1]), local_1));
            value = simde_mm_add_ps(value, simde_mm_mul_ps(simde_mm_set1_ps(factors[2]), local_2));
            value = simde_mm_add_ps(value, simde_mm_set_ps(factors[3], 0.0F, 0.0F, 0.0F));
            simde_mm_store_ps(local + row * 4, value);
        }
    }
}

} // namespace gfx::animation::pose_kernels
