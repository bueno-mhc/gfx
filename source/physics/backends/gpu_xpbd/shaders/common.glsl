// What every shader of the GPU backend shares: its extensions (included first), the specialization constants the C++ side
// gives (gpu_resources.cppm: SPECIALIZATION_CONSTANTS, values from gfx.physics.enums), and what it shares with the other GPU
// libraries of physics (gpu_common.glsl: the bindless storage buffers as typed arrays).
// GPU_XPBD_SUBGROUPS, defined before it is included, selects the subgroup variant of the workgroup operations.
#ifndef GPU_XPBD_COMMON_GLSL
#define GPU_XPBD_COMMON_GLSL

#ifdef GPU_XPBD_SUBGROUPS
#extension GL_KHR_shader_subgroup_basic : require
#extension GL_KHR_shader_subgroup_arithmetic : require
#endif

#include "gpu_common.glsl"

// ===================================================================================================== constants
// Their values come from the C++ side; the defaults make a forgotten one visible (nothing is simulated, nothing summed).
layout(constant_id = 1) const uint BODY_SIMULATED = 0U;
layout(constant_id = 2) const uint BODY_DYNAMIC = 0U;
layout(constant_id = 3) const uint BODY_KINEMATIC = 0U;
layout(constant_id = 4) const uint BODY_AWAKE = 0U;
layout(constant_id = 5) const uint BODY_LOCK_SHIFT = 0U;
layout(constant_id = 7) const uint ITEMS_PER_INVOCATION = 0U;
layout(constant_id = 8) const uint RADIX_BITS = 0U;
layout(constant_id = 9) const uint BVH_LEAF = 0U;
layout(constant_id = 10) const uint BVH_STACK_SIZE = 1U;
layout(constant_id = 11) const uint TREELET_LEAVES = 2U; // (the smallest the treelet pass compiles with: arrays it sizes)
layout(constant_id = 12) const float BVH_INTERNAL_COST = 0.0;
layout(constant_id = 13) const float BVH_LEAF_COST = 0.0;
layout(constant_id = 14) const uint MORTON_BITS = 0U;
layout(constant_id = 15) const uint BVH_STACK_OVERFLOW = 0U;

// Elements of a workgroup's tile, and digits of a radix pass.
const uint TILE_SIZE = gl_WorkGroupSize.x * ITEMS_PER_INVOCATION;
const uint RADIX_SIZE = 1U << RADIX_BITS;

#endif
