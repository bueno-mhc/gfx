// gfx/animation/skinning.glsl — skinning on the GPU in the CPU reference's order (gfx::animation::skin_vertices()): morph
// deltas in list order, then linear blend skinning in influence order with weight = word × (1 / 65535), every product and sum
// `precise` (no fused multiply-add), so positions are those of the CPU bit for bit; normals and tangents are normalized and
// encoded as the CPU encodes them (octahedral, 16 bits per coordinate; GPU square roots and divisions may differ from the
// CPU's in their last bits, which the 16-bit encoding absorbs almost always). Usable from compute shaders (the resolver's
// pass) and from the application's vertex shaders (gfx_skin_position() with a palette in a bindless storage buffer).
//
// Palettes: 12 floats per joint, the three rows of the 3×4 skinning matrix (AffineMatrix), read through gfx_animation_floats[].
#ifndef GFX_ANIMATION_SKINNING_GLSL
#define GFX_ANIMATION_SKINNING_GLSL

#extension GL_EXT_nonuniform_qualifier : require

// The graphics library's bindless storage buffers (set 0, binding 3), as floats and as words.
layout(set = 0, binding = 3, std430) readonly buffer GfxAnimationFloatBuffer
{
    float values[];
} gfx_animation_floats[];

layout(set = 0, binding = 3, std430) buffer GfxAnimationWordBuffer
{
    uint words[];
} gfx_animation_words[];

// ===================================================================================================== octahedral vectors

// A value of [-1, 1] as a signed 16-bit integer in the low bits (rounded to nearest, as to_signed_normalized()).
uint gfx_to_signed_normalized(float value)
{
    precise float scaled = clamp(value, -1.0, 1.0) * 32767.0;
    precise float rounded = scaled >= 0.0 ? scaled + 0.5 : scaled - 0.5;
    return uint(int(rounded)) & 0xFFFFU;
}

// The octahedral projection of @p direction (any length but 0).
vec2 gfx_octahedral(vec3 direction)
{
    precise float sum = abs(direction.x) + abs(direction.y) + abs(direction.z);
    if (sum <= 0.0)
    {
        return vec2(0.0);
    }
    precise float x = direction.x / sum;
    precise float y = direction.y / sum;
    if (direction.z < 0.0)
    {
        precise float folded_x = (1.0 - abs(y)) * (x >= 0.0 ? 1.0 : -1.0);
        precise float folded_y = (1.0 - abs(x)) * (y >= 0.0 ? 1.0 : -1.0);
        x = folded_x;
        y = folded_y;
    }
    return vec2(x, y);
}

// @p vector at unit length (the zero vector stays zero), as normalized() of core math.
vec3 gfx_normalized(vec3 vector)
{
    precise float size = sqrt(vector.x * vector.x + vector.y * vector.y + vector.z * vector.z);
    return size > 0.0 ? vector / size : vec3(0.0);
}

// The direction of an octahedral projection (unit length).
vec3 gfx_from_octahedral(float x, float y)
{
    precise float z = 1.0 - abs(x) - abs(y);
    if (z < 0.0)
    {
        precise float unfolded_x = (1.0 - abs(y)) * (x >= 0.0 ? 1.0 : -1.0);
        precise float unfolded_y = (1.0 - abs(x)) * (y >= 0.0 ? 1.0 : -1.0);
        x = unfolded_x;
        y = unfolded_y;
    }
    return gfx_normalized(vec3(x, y, z));
}

// encode_direction(): the octahedral projection as two signed 16-bit components (x low).
uint gfx_encode_direction(vec3 direction)
{
    vec2 projected = gfx_octahedral(direction);
    return gfx_to_signed_normalized(projected.x) | (gfx_to_signed_normalized(projected.y) << 16U);
}

// decode_direction().
vec3 gfx_decode_direction(uint bits)
{
    int x = int(bits << 16U) >> 16;
    int y = int(bits) >> 16;
    return gfx_from_octahedral(max(-1.0, float(x) / 32767.0), max(-1.0, float(y) / 32767.0));
}

// encode_tangent(): x in 16 bits, y in 15, the handedness's sign in the top bit.
uint gfx_encode_tangent(vec3 tangent, float handedness)
{
    vec2 projected = gfx_octahedral(tangent);
    precise float y = (clamp(projected.y, -1.0, 1.0) + 1.0) * 0.5 * 32767.0 + 0.5;
    return gfx_to_signed_normalized(projected.x) | (uint(y) << 16U) | (handedness < 0.0 ? 0x80000000U : 0U);
}

// decode_tangent(): (x, y, z, handedness).
vec4 gfx_decode_tangent(uint bits)
{
    int x = int(bits << 16U) >> 16;
    precise float y = float((bits >> 16U) & 0x7FFFU) * uintBitsToFloat(0x38800100U) - 1.0; // 2 / 32767 as the CPU rounds it
    vec3 direction = gfx_from_octahedral(max(-1.0, float(x) / 32767.0), y);
    return vec4(direction, (bits & 0x80000000U) != 0U ? -1.0 : 1.0);
}

// ===================================================================================================== palettes

// Row @p row of palette entry @p joint of the palette at float @p first of bindless buffer @p palette_buffer.
vec4 gfx_palette_row(uint palette_buffer, uint first, uint joint, uint row)
{
    uint at = first + joint * 12U + row * 4U;
    return vec4(gfx_animation_floats[nonuniformEXT(palette_buffer)].values[at], gfx_animation_floats[nonuniformEXT(palette_buffer)].values[at + 1U],
                gfx_animation_floats[nonuniformEXT(palette_buffer)].values[at + 2U], gfx_animation_floats[nonuniformEXT(palette_buffer)].values[at + 3U]);
}

// transform_point() of the palette entry: each row's x·p.x + y·p.y + z·p.z + w, in that order.
vec3 gfx_palette_point(uint palette_buffer, uint first, uint joint, vec3 point)
{
    vec4 r0 = gfx_palette_row(palette_buffer, first, joint, 0U);
    vec4 r1 = gfx_palette_row(palette_buffer, first, joint, 1U);
    vec4 r2 = gfx_palette_row(palette_buffer, first, joint, 2U);
    precise float x = r0.x * point.x + r0.y * point.y + r0.z * point.z + r0.w;
    precise float y = r1.x * point.x + r1.y * point.y + r1.z * point.z + r1.w;
    precise float z = r2.x * point.x + r2.y * point.y + r2.z * point.z + r2.w;
    return vec3(x, y, z);
}

// transform_vector() of the palette entry.
vec3 gfx_palette_vector(uint palette_buffer, uint first, uint joint, vec3 vector)
{
    vec4 r0 = gfx_palette_row(palette_buffer, first, joint, 0U);
    vec4 r1 = gfx_palette_row(palette_buffer, first, joint, 1U);
    vec4 r2 = gfx_palette_row(palette_buffer, first, joint, 2U);
    precise float x = r0.x * vector.x + r0.y * vector.y + r0.z * vector.z;
    precise float y = r1.x * vector.x + r1.y * vector.y + r1.z * vector.z;
    precise float z = r2.x * vector.x + r2.y * vector.y + r2.z * vector.z;
    return vec3(x, y, z);
}

// A position skinned by up to four influences (joints and weights as floats of [0, 1]), for vertex shaders: Σ wᵢ Mᵢ p in
// influence order.
vec3 gfx_skin_position(uint palette_buffer, uint palette_first, uvec4 joints, vec4 weights, vec3 position)
{
    precise vec3 skinned = vec3(0.0);
    for (uint influence = 0U; influence < 4U; ++influence)
    {
        precise vec3 moved = gfx_palette_point(palette_buffer, palette_first, joints[influence], position);
        skinned = vec3(skinned.x + weights[influence] * moved.x, skinned.y + weights[influence] * moved.y, skinned.z + weights[influence] * moved.z);
    }
    return skinned;
}

#endif
