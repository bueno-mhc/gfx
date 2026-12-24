// What every shader of the render graph examples shares: gfx's bindless table (set 0, binding = BindlessResourceKind), the
// layout of the frame's constants (written by the "frame constants" host pass, render_graph_examples.scene), and small helpers.
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require

layout(set = 0, binding = 0) uniform texture2D gfx_sampled_images[];
layout(set = 0, binding = 1, rgba16f) uniform image2D gfx_storage_images_rgba16f[];
layout(set = 0, binding = 1, rgba8) uniform image2D gfx_storage_images_rgba8[];
layout(set = 0, binding = 2) uniform sampler gfx_samplers[];
layout(set = 0, binding = 3) buffer GfxWords
{
    uint words[];
} gfx_words[];
layout(set = 0, binding = 3) buffer GfxFloats
{
    float values[];
} gfx_floats[];

// The constants buffer: VIEW_WORDS words per view (up to MAXIMUM_VIEWS), then INSTANCE_WORDS words per instance.
const uint VIEW_WORDS = 64u;
const uint MAXIMUM_VIEWS = 4u;
const uint INSTANCE_WORDS = 48u;
const uint INSTANCES_WORD = VIEW_WORDS * MAXIMUM_VIEWS;

// A view's words: 0 view-projection, 16 last frame's view-projection, 32 eye (xyz) and time (w), 36 light direction toward the
// light (xyz) and intensity (w), 40 camera right (xyz), 44 camera up (xyz), 48 sky color (xyz) and ambient (w), 52 the frame
// (uint), the instance count (uint), the view's width and height (floats), 56 the near plane (x).
// An instance's words: 0 model, 16 last frame's model, 32 color (rgb) and emission (a), 36 material: x dissolve threshold (< 0:
// none), y checker (> 0), z shininess; 40 first index and index count (uints).

vec4 load_vector(uint buffer_index, uint word)
{
    return vec4(gfx_floats[nonuniformEXT(buffer_index)].values[word], gfx_floats[nonuniformEXT(buffer_index)].values[word + 1u],
                gfx_floats[nonuniformEXT(buffer_index)].values[word + 2u], gfx_floats[nonuniformEXT(buffer_index)].values[word + 3u]);
}

mat4 load_matrix(uint buffer_index, uint word)
{
    return mat4(load_vector(buffer_index, word), load_vector(buffer_index, word + 4u), load_vector(buffer_index, word + 8u),
                load_vector(buffer_index, word + 12u));
}

uint view_word(uint view)
{
    return view * VIEW_WORDS;
}

uint instance_word(uint instance)
{
    return INSTANCES_WORD + instance * INSTANCE_WORDS;
}

// A 32-bit integer hash (lowbias32): the same bits on every GPU.
uint hash_uint(uint value)
{
    value ^= value >> 16u;
    value *= 0x7feb352du;
    value ^= value >> 15u;
    value *= 0x846ca68bu;
    value ^= value >> 16u;
    return value;
}

// A number in [0, 1) from integers.
float hash_unit(uint a, uint b)
{
    return float(hash_uint(a ^ hash_uint(b)) >> 8u) * (1.0 / 16777216.0);
}

// Value noise in 3D, smooth, in [0, 1].
float value_noise(vec3 position)
{
    const vec3 cell = floor(position);
    const vec3 fraction = position - cell;
    const vec3 blend = fraction * fraction * (3.0 - 2.0 * fraction);
    const ivec3 base = ivec3(cell);
    float corners[8];
    for (int index = 0; index < 8; ++index)
    {
        const ivec3 corner = base + ivec3(index & 1, (index >> 1) & 1, (index >> 2) & 1);
        corners[index] = hash_unit(uint(corner.x) * 73856093u ^ uint(corner.y) * 19349663u, uint(corner.z) * 83492791u);
    }
    const float x0 = mix(mix(corners[0], corners[1], blend.x), mix(corners[2], corners[3], blend.x), blend.y);
    const float x1 = mix(mix(corners[4], corners[5], blend.x), mix(corners[6], corners[7], blend.x), blend.y);
    return mix(x0, x1, blend.z);
}

// Linear to sRGB-encoded, per channel.
vec3 encode_srgb(vec3 linear)
{
    const vec3 clamped = clamp(linear, 0.0, 1.0);
    return mix(clamped * 12.92, 1.055 * pow(clamped, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), clamped));
}

// The ACES filmic curve fitted by Narkowicz (2015).
vec3 aces_fitted(vec3 color)
{
    return clamp((color * (2.51 * color + 0.03)) / (color * (2.43 * color + 0.59) + 0.14), 0.0, 1.0);
}

// Sampled texture with a sampler of the table.
vec4 sample_texture(uint texture_index, uint sampler_index, vec2 uv)
{
    return textureLod(sampler2D(gfx_sampled_images[nonuniformEXT(texture_index)], gfx_samplers[nonuniformEXT(sampler_index)]), uv, 0.0);
}

vec4 sample_level(uint texture_index, uint sampler_index, vec2 uv, float level)
{
    return textureLod(sampler2D(gfx_sampled_images[nonuniformEXT(texture_index)], gfx_samplers[nonuniformEXT(sampler_index)]), uv, level);
}

vec4 fetch_texel(uint texture_index, ivec2 texel)
{
    const ivec2 size = textureSize(gfx_sampled_images[nonuniformEXT(texture_index)], 0);
    return texelFetch(gfx_sampled_images[nonuniformEXT(texture_index)], clamp(texel, ivec2(0), size - 1), 0);
}
