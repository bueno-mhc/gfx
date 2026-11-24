// gfx/animation/bone_texture.glsl — texture-based animation: palettes, vertices and morph deltas baked into textures
// (gfx::animation::BoneTexture, VertexAnimationTexture, MorphTargetTexture) and read by the
// application's shaders with texelFetch, two frames blended in the CPU reference's order (each component a + (b − a) × t).
//
// Bone matrix texture: RGBA32F, width 3 × joints, one row per frame: texel (3j + r, f) is row r of joint j's skinning matrix
// at frame f. Vertex animation texture: RGBA32F, one texel per vertex per frame — position xyz, the encoded normal's bits in
// w —, vertices wrapped over rows of `width` texels, `rows_per_frame` rows per frame. Morph-target texture: RGBA32F array,
// layer = target, one texel per vertex (wrapped as above): the position delta in xyz.
#ifndef GFX_ANIMATION_BONE_TEXTURE_GLSL
#define GFX_ANIMATION_BONE_TEXTURE_GLSL

#extension GL_EXT_nonuniform_qualifier : require

// The graphics library's bindless sampled images and samplers (set 0, bindings 0 and 2).
layout(set = 0, binding = 0) uniform texture2D gfx_animation_textures[];
layout(set = 0, binding = 0) uniform texture2DArray gfx_animation_texture_arrays[];
layout(set = 0, binding = 2) uniform sampler gfx_animation_samplers[];

vec4 gfx_bone_texel(uint image, uint sampler_index, int column, int row)
{
    return texelFetch(sampler2D(gfx_animation_textures[nonuniformEXT(image)], gfx_animation_samplers[nonuniformEXT(sampler_index)]), ivec2(column, row), 0);
}

// a + (b − a) × t, component by component, unfused.
vec4 gfx_bone_blend(vec4 first, vec4 second, float fraction)
{
    precise vec4 difference = second - first;
    precise vec4 scaled = difference * fraction;
    precise vec4 blended = first + scaled;
    return blended;
}

// Row @p row of joint @p joint's matrix at the fractional frame @p frame (clamped to [0, frame_count − 1]).
vec4 gfx_bone_texture_row(uint image, uint sampler_index, uint frame_count, float frame, uint joint, uint row)
{
    float clamped = clamp(frame, 0.0, float(frame_count - 1U));
    int first = int(floor(clamped));
    int second = min(first + 1, int(frame_count) - 1);
    precise float fraction = clamped - float(first);
    int column = int(joint * 3U + row);
    return gfx_bone_blend(gfx_bone_texel(image, sampler_index, column, first), gfx_bone_texel(image, sampler_index, column, second), fraction);
}

// The frame of a playback: (now − start) × rate × sample rate, wrapped into [0, frames) for looping clips (the turns from a
// division, corrected by one turn either way), clamped otherwise (frame_count − 1 is the clip's end). BoneTexture::frame_at()
// repeats these operations on the CPU (the division is the only one the GPU may round differently: then the frame lands at
// an exact multiple of the clip on one side, which the correction maps to the same place).
float gfx_bone_texture_frame(float now, float start, float rate, float sample_rate, uint frame_count, bool looping)
{
    float frames = float(frame_count - 1U);
    precise float elapsed = now - start;
    precise float played = elapsed * rate;
    precise float frame = played * sample_rate;
    if (!looping)
    {
        return clamp(frame, 0.0, frames);
    }
    float turns = floor(frame / frames);
    precise float turned = turns * frames;
    precise float wrapped = frame - turned;
    if (wrapped < 0.0)
    {
        wrapped = wrapped + frames;
    }
    if (wrapped >= frames)
    {
        wrapped = wrapped - frames;
    }
    return wrapped;
}

// @p point moved by joint @p joint's matrix at @p frame (x·p.x + y·p.y + z·p.z + w per row, in that order).
vec3 gfx_bone_texture_point(uint image, uint sampler_index, uint frame_count, float frame, uint joint, vec3 point)
{
    vec4 r0 = gfx_bone_texture_row(image, sampler_index, frame_count, frame, joint, 0U);
    vec4 r1 = gfx_bone_texture_row(image, sampler_index, frame_count, frame, joint, 1U);
    vec4 r2 = gfx_bone_texture_row(image, sampler_index, frame_count, frame, joint, 2U);
    precise float x = r0.x * point.x + r0.y * point.y + r0.z * point.z + r0.w;
    precise float y = r1.x * point.x + r1.y * point.y + r1.z * point.z + r1.w;
    precise float z = r2.x * point.x + r2.y * point.y + r2.z * point.z + r2.w;
    return vec3(x, y, z);
}

// Vertex @p vertex of a vertex animation texture at @p frame: (position, the normal's encoded bits as a float in w).
vec4 gfx_vertex_animation_texel(uint image, uint sampler_index, uint width, uint rows_per_frame, uint frame, uint vertex)
{
    return gfx_bone_texel(image, sampler_index, int(vertex % width), int(frame * rows_per_frame + vertex / width));
}

// Vertex @p vertex's position at the fractional @p frame (two frames blended).
vec3 gfx_vertex_animation_position(uint image, uint sampler_index, uint width, uint rows_per_frame, uint frame_count, float frame, uint vertex)
{
    float clamped = clamp(frame, 0.0, float(frame_count - 1U));
    uint first = uint(floor(clamped));
    uint second = min(first + 1U, frame_count - 1U);
    precise float fraction = clamped - float(first);
    return gfx_bone_blend(gfx_vertex_animation_texel(image, sampler_index, width, rows_per_frame, first, vertex),
                          gfx_vertex_animation_texel(image, sampler_index, width, rows_per_frame, second, vertex), fraction).xyz;
}

// Morph target @p target's position delta of vertex @p vertex.
vec3 gfx_morph_target_delta(uint image, uint sampler_index, uint width, uint target, uint vertex)
{
    return texelFetch(sampler2DArray(gfx_animation_texture_arrays[nonuniformEXT(image)], gfx_animation_samplers[nonuniformEXT(sampler_index)]),
                      ivec3(int(vertex % width), int(vertex / width), int(target)), 0).xyz;
}

#endif
