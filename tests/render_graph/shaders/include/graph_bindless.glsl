// The bindless table as gfx declares it (set 0, binding = BindlessResourceKind), as the render graph's GPU tests use it:
// sampled images read with texelFetch (no sampler), RGBA8 storage images, storage buffers of words.
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require

layout(set = 0, binding = 0) uniform texture2D gfx_sampled_images[];
layout(set = 0, binding = 1, rgba8) uniform image2D gfx_storage_images[];
layout(set = 0, binding = 3) buffer GfxStorageBuffer
{
    uint words[];
} gfx_storage_buffers[];

// The four bytes of a texel read as integers (exact for RGBA8: k / 255 back to k).
uvec4 texel_bytes(vec4 texel)
{
    return uvec4(round(texel * 255.0));
}

// Four bytes written as a texel (exact for RGBA8).
vec4 bytes_texel(uvec4 bytes)
{
    return vec4(bytes & 255u) / 255.0;
}
