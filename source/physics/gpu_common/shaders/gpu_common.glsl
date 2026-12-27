// What the compute passes of the GPU libraries of physics share (included before anything but extensions): the size of their
// workgroups, the invalid bindless index, the bindless storage buffers as typed arrays (aliases of the graphics library's
// bindless binding: set 0, binding 3). The specialization constants' values come from the C++ side
// (gfx.physics.gpu_common: SHARED_CONSTANTS, then each library's own).
#ifndef GPU_COMMON_GLSL
#define GPU_COMMON_GLSL

#extension GL_EXT_nonuniform_qualifier : require

// Passes with workgroups of a size of their own define GPU_LOCAL_SIZE before this file is included.
#ifdef GPU_LOCAL_SIZE
layout(local_size_x = GPU_LOCAL_SIZE) in;
#else
layout(local_size_x_id = 0) in;
#endif
layout(constant_id = 6) const uint INVALID_INDEX = 0U;

layout(set = 0, binding = 3, std430) buffer GpuVectorBuffer
{
    vec4 values[];
} gpu_vectors[];

layout(set = 0, binding = 3, std430) buffer GpuWordBuffer
{
    uint words[];
} gpu_words[];

// Vectors of words: what holds floats and indices side by side (BVH nodes: a box's corner and a child), so that the
// indices' bits never pass through a float.
layout(set = 0, binding = 3, std430) buffer GpuWordVectorBuffer
{
    uvec4 values[];
} gpu_word_vectors[];

// Positive infinity (the minimum of an empty box).
float infinity()
{
    return uintBitsToFloat(0x7F800000U);
}

#endif
