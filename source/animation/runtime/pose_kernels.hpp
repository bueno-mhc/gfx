/// @file pose_kernels.hpp
/// @brief A std-free interface to the SIMD kernels of the animation runtime (pose_kernels.cpp, a plain translation unit:
///        SIMDe's headers include C++ standard headers, which cannot share a unit with `import std`). The runtime passes
///        its arrays as floats: a SoaJointTransform is 40 floats (ten lanes of four: translation x, y, z, rotation x, y, z,
///        w, scale x, y, z), an AffineMatrix 12 floats (three rows of four), both 16-byte aligned (checked by
///        static_asserts in the module).
#pragma once

namespace gfx::animation::pose_kernels
{

/// Element counts.
using Size = decltype(sizeof(0));

/// Writes the affine matrix of each of the first @p joint_count joints of the SoA groups @p groups into @p matrices
/// (12 floats per joint), four joints per iteration, computing exactly as gfx::animation::to_affine().
void compose_matrices(const float* groups,
                      Size joint_count,
                      float* matrices) noexcept;

/// For each joint in order whose parent (@p parents, NO_PARENT_JOINT = 0xFFFF for roots) is a joint, replaces its matrix
/// by its parent's (already in model space) times it, computing exactly as gfx::animation::multiply().
void multiply_hierarchy(const unsigned short* parents,
                        Size joint_count,
                        float* matrices) noexcept;

} // namespace gfx::animation::pose_kernels
