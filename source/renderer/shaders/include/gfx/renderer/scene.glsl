// The renderer's GPU scene as the shaders read it: gfx's bindless table (set 0, binding = BindlessResourceKind), the records and
// constants of gfx.renderer.records and gfx.renderer.enums (gfx/renderer/records.glsl, written at build time from their C++
// descriptions), and the decoding of the vertex pool.
//
// Define GFX_RENDERER_READ_ONLY before including it in vertex and fragment shaders (they write no buffer).
#ifndef GFX_RENDERER_SCENE_GLSL
#define GFX_RENDERER_SCENE_GLSL

#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require

layout(set = 0, binding = 0) uniform texture2D gfx_sampled_images[];
layout(set = 0, binding = 0) uniform utexture2D gfx_sampled_uimages[];
layout(set = 0, binding = 2) uniform sampler gfx_samplers[];

#ifdef GFX_RENDERER_READ_ONLY
#define GFX_RENDERER_ACCESS readonly
#else
#define GFX_RENDERER_ACCESS
#endif

layout(set = 0, binding = 3) GFX_RENDERER_ACCESS buffer GfxRendererWords
{
    uint words[];
} gfx_renderer_words[];
layout(set = 0, binding = 3) GFX_RENDERER_ACCESS buffer GfxRendererFloats
{
    float values[];
} gfx_renderer_floats[];

#define GFX_RENDERER_WORD(source, word) gfx_renderer_words[nonuniformEXT(source)].words[word]
#include "gfx/renderer/records.glsl"

uint load_word(uint buffer_index, uint word)
{
    return gfx_renderer_words[nonuniformEXT(buffer_index)].words[word];
}

float load_float(uint buffer_index, uint word)
{
    return gfx_renderer_floats[nonuniformEXT(buffer_index)].values[word];
}

vec2 load_vector2(uint buffer_index, uint word)
{
    return vec2(load_float(buffer_index, word), load_float(buffer_index, word + 1u));
}

vec3 load_vector3(uint buffer_index, uint word)
{
    return vec3(load_float(buffer_index, word), load_float(buffer_index, word + 1u), load_float(buffer_index, word + 2u));
}

vec4 load_vector4(uint buffer_index, uint word)
{
    return vec4(load_vector3(buffer_index, word), load_float(buffer_index, word + 3u));
}

mat4 load_matrix(uint buffer_index, uint word)
{
    return mat4(load_vector4(buffer_index, word), load_vector4(buffer_index, word + 4u), load_vector4(buffer_index, word + 8u),
                load_vector4(buffer_index, word + 12u));
}

// ------------------------------------------------------------------------------------------------------------ records

GfxRendererMesh load_mesh(uint buffer_index, uint mesh)
{
    return gfx_load_renderer_mesh(buffer_index, mesh * GFX_RENDERER_MESH_WORDS);
}

GfxRendererMaterial load_material(uint buffer_index, uint material)
{
    return gfx_load_renderer_material(buffer_index, material * GFX_RENDERER_MATERIAL_WORDS);
}

// Texture slot `slot` (TEXTURE_SLOT_*) of material `material`.
GfxRendererTextureSlot load_texture_slot(uint buffer_index, uint material, uint slot)
{
    return gfx_load_renderer_texture_slot(buffer_index, material * GFX_RENDERER_MATERIAL_WORDS + RENDERER_MATERIAL_TEXTURES_WORD +
                                                            slot * GFX_RENDERER_TEXTURE_SLOT_WORDS);
}

// The slot's texture coordinates: the transform applied to `uv`.
vec2 slot_uv(GfxRendererTextureSlot slot, vec2 uv)
{
    return vec2(dot(slot.transform_u, vec3(uv, 1.0)), dot(slot.transform_v, vec3(uv, 1.0)));
}

// The slot's transform applied to a derivative of the texture coordinates (no translation).
vec2 slot_uv_derivative(GfxRendererTextureSlot slot, vec2 derivative)
{
    return vec2(dot(slot.transform_u.xy, derivative), dot(slot.transform_v.xy, derivative));
}

// The slot's texel at `uv` with the screen derivatives `ddx`, `ddy` (white when the slot is empty).
vec4 sample_slot(GfxRendererTextureSlot slot, vec2 uv, vec2 ddx, vec2 ddy)
{
    if (slot.image_index == NO_TEXTURE)
    {
        return vec4(1.0);
    }
    return textureGrad(sampler2D(gfx_sampled_images[nonuniformEXT(slot.image_index)], gfx_samplers[nonuniformEXT(slot.sampler_index)]), slot_uv(slot, uv),
                       slot_uv_derivative(slot, ddx), slot_uv_derivative(slot, ddy));
}

// An instance's model matrix: three rows of four (rotation × scale, translation last).
struct Model
{
    vec4 row0;
    vec4 row1;
    vec4 row2;
};

vec3 apply_model(Model model, vec3 point)
{
    return vec3(model.row0.x * point.x + model.row0.y * point.y + model.row0.z * point.z + model.row0.w,
                model.row1.x * point.x + model.row1.y * point.y + model.row1.z * point.z + model.row1.w,
                model.row2.x * point.x + model.row2.y * point.y + model.row2.z * point.z + model.row2.w);
}

// A direction transformed by the model's linear part (tangents).
vec3 apply_model_to_vector(Model model, vec3 vector)
{
    return vec3(dot(model.row0.xyz, vector), dot(model.row1.xyz, vector), dot(model.row2.xyz, vector));
}

// Normals transformed by the cofactor matrix of the model's linear part (its inverse transpose times its determinant).
vec3 apply_model_to_normal(Model model, vec3 normal)
{
    const vec3 a = model.row0.xyz;
    const vec3 b = model.row1.xyz;
    const vec3 c = model.row2.xyz;
    const mat3 linear = mat3(vec3(a.x, b.x, c.x), vec3(a.y, b.y, c.y), vec3(a.z, b.z, c.z));
    const mat3 cofactor = mat3(cross(linear[1], linear[2]), cross(linear[2], linear[0]), cross(linear[0], linear[1]));
    return cofactor * normal;
}

// The determinant's sign of the model's linear part (mirrored instances flip their bitangents).
float model_handedness(Model model)
{
    return dot(cross(model.row0.xyz, model.row1.xyz), model.row2.xyz) < 0.0 ? -1.0 : 1.0;
}

Model instance_model(GfxRendererInstance instance)
{
    Model model;
    model.row0 = instance.model_0;
    model.row1 = instance.model_1;
    model.row2 = instance.model_2;
    return model;
}

Model load_model(uint buffer_index, uint instance)
{
    const uint word = instance * GFX_RENDERER_INSTANCE_WORDS;
    Model model;
    model.row0 = load_vector4(buffer_index, word + GFX_RENDERER_INSTANCE_MODEL_0_WORD);
    model.row1 = load_vector4(buffer_index, word + GFX_RENDERER_INSTANCE_MODEL_1_WORD);
    model.row2 = load_vector4(buffer_index, word + GFX_RENDERER_INSTANCE_MODEL_2_WORD);
    return model;
}

GfxRendererInstance load_instance(uint buffer_index, uint instance)
{
    return gfx_load_renderer_instance(buffer_index, instance * GFX_RENDERER_INSTANCE_WORDS);
}

GfxRendererLight load_light(uint buffer_index, uint light)
{
    return gfx_load_renderer_light(buffer_index, light * GFX_RENDERER_LIGHT_WORDS);
}

// ------------------------------------------------------------------------------------------------------------ vertices

vec3 load_position(uint vertices, uint vertex)
{
    return load_vector3(vertices, vertex * GFX_RENDERER_VERTEX_WORDS + GFX_RENDERER_VERTEX_POSITION_WORD);
}

vec3 unfold_octahedral(vec2 value)
{
    const float z = 1.0 - abs(value.x) - abs(value.y);
    if (z < 0.0)
    {
        value = (1.0 - abs(value.yx)) * vec2(value.x >= 0.0 ? 1.0 : -1.0, value.y >= 0.0 ? 1.0 : -1.0);
    }
    return normalize(vec3(value, z));
}

vec3 decode_octahedral(uint packed)
{
    return unfold_octahedral(max(unpackSnorm2x16(packed), vec2(-1.0)));
}

// GpuVertex::tangent: the unit tangent in xyz, the bitangent's sign in w.
vec4 decode_octahedral_tangent(uint packed)
{
    const vec2 value = max(vec2(float(bitfieldExtract(int(packed), 0, 15)), float(bitfieldExtract(int(packed), 15, 15))) / 16383.0, vec2(-1.0));
    return vec4(unfold_octahedral(value), (packed & 0x80000000u) != 0u ? -1.0 : 1.0);
}

vec3 load_normal(uint vertices, uint vertex)
{
    return decode_octahedral(load_word(vertices, vertex * GFX_RENDERER_VERTEX_WORDS + GFX_RENDERER_VERTEX_NORMAL_WORD));
}

vec4 load_tangent(uint vertices, uint vertex)
{
    return decode_octahedral_tangent(load_word(vertices, vertex * GFX_RENDERER_VERTEX_WORDS + GFX_RENDERER_VERTEX_TANGENT_WORD));
}

vec2 load_uv(uint vertices, uint vertex)
{
    return unpackHalf2x16(load_word(vertices, vertex * GFX_RENDERER_VERTEX_WORDS + GFX_RENDERER_VERTEX_UV_WORD));
}

// ------------------------------------------------------------------------------------------------------------ virtualized geometry

// Cluster `cluster` of a candidate list (VirtualGeometrySelection's layout).
GfxRendererGeometryCluster load_geometry_cluster(uint candidates, uint cluster)
{
    return gfx_load_renderer_geometry_cluster(candidates, RENDERER_CANDIDATE_HEADER_WORDS + cluster * GFX_RENDERER_GEOMETRY_CLUSTER_WORDS);
}

// Vertex `vertex` of a cluster: its position (three floats in the mesh's space).
vec3 geometry_position(GfxRendererGeometryCluster cluster, uint vertex)
{
    const uint word = cluster.vertices_word + vertex * cluster.stride;
    return uintBitsToFloat(uvec3(load_word(cluster.vertex_buffer, word), load_word(cluster.vertex_buffer, word + 1u), load_word(cluster.vertex_buffer, word + 2u)));
}

// Vertex `vertex` of a cluster: its unit normal ((0, 0, 1) when the cluster's vertices have none).
vec3 geometry_normal(GfxRendererGeometryCluster cluster, uint vertex)
{
    if (cluster.has_normal == 0u)
    {
        return vec3(0.0, 0.0, 1.0);
    }
    return decode_octahedral(load_word(cluster.vertex_buffer, cluster.vertices_word + vertex * cluster.stride + 3u));
}

// Vertex `vertex` of a cluster: its texture coordinates ((0, 0) when the cluster's vertices have none).
vec2 geometry_uv(GfxRendererGeometryCluster cluster, uint vertex)
{
    if (cluster.has_uv == 0u)
    {
        return vec2(0.0);
    }
    return unpackHalf2x16(load_word(cluster.vertex_buffer, cluster.vertices_word + vertex * cluster.stride + 3u + cluster.has_normal));
}

// Triangle `triangle` of a cluster: its three vertices (indices into the cluster's).
uvec3 geometry_triangle(GfxRendererGeometryCluster cluster, uint triangle)
{
    const uint word = load_word(cluster.vertex_buffer, cluster.triangles_word + triangle);
    return uvec3(word & 0xFFu, (word >> 8u) & 0xFFu, (word >> 16u) & 0xFFu);
}

// ------------------------------------------------------------------------------------------------------------ helpers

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

// A color of moderate brightness from a hash.
vec3 hash_color(uint value)
{
    const uint hashed = hash_uint(value);
    return vec3(float(hashed & 255u), float((hashed >> 8u) & 255u), float((hashed >> 16u) & 255u)) / 255.0 * 0.75 + 0.2;
}

// The shading model of material `material` of the materials buffer.
uint material_shading_model(uint materials, uint material)
{
    const uint flags = load_word(materials, material * GFX_RENDERER_MATERIAL_WORDS + GFX_RENDERER_MATERIAL_SHADING_MODEL_WORD);
    return bitfieldExtract(flags, GFX_RENDERER_MATERIAL_SHADING_MODEL_SHIFT, GFX_RENDERER_MATERIAL_SHADING_MODEL_BITS);
}

#endif
