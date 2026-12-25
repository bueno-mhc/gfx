// The renderer's GPU scene as the shaders read it: gfx's bindless table (set 0, binding = BindlessResourceKind), the records of
// gfx.renderer:records word for word, and the decoding of the vertex pool. The #defines are compared with the C++ constants by a
// test (RendererShaderTest.TheIncludeDefinesTheLibrarysConstants).
//
// Define GFX_RENDERER_READ_ONLY before including it in vertex and fragment shaders (they write no buffer).
#ifndef GFX_RENDERER_SCENE_GLSL
#define GFX_RENDERER_SCENE_GLSL

#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require

#define RENDERER_VERTEX_WORDS 5u
#define RENDERER_MESH_WORDS 16u
#define RENDERER_MATERIAL_WORDS 16u
#define RENDERER_INSTANCE_WORDS 32u
#define RENDERER_VIEW_WORDS 96u
#define RENDERER_DRAW_WORDS 5u
#define RENDERER_COUNTER_WORDS 8u
#define RENDERER_CULLING_WORKGROUP 64u
#define RENDERER_IMAGE_WORKGROUP 8u
#define RENDERER_OCCLUSION_TEXELS 2u
#define RENDERER_DEBUG_DEPTH_LEVEL 3u
#define RENDERER_NEAR_W 1.0e-5

#define GPU_INSTANCE_LIVE 1u
#define GPU_INSTANCE_FLAG_SHIFT 8u
#define GPU_VIEW_HISTORY_VALID 1u
#define INSTANCE_FLAG_NO_OCCLUSION_CULLING 2u

// RendererCounter
#define COUNTER_FIRST_PHASE_DRAWS 0u
#define COUNTER_SECOND_PHASE_DRAWS 1u
#define COUNTER_TESTED 2u
#define COUNTER_FRUSTUM_CULLED 3u
#define COUNTER_OCCLUSION_CULLED 4u
#define COUNTER_VISIBLE 5u

// DebugView
#define DEBUG_VIEW_SHADED 0u
#define DEBUG_VIEW_BASE_COLOR 1u
#define DEBUG_VIEW_NORMALS 2u
#define DEBUG_VIEW_DEPTH 3u
#define DEBUG_VIEW_INSTANCES 4u
#define DEBUG_VIEW_TRIANGLES 5u
#define DEBUG_VIEW_BARYCENTRICS 6u
#define DEBUG_VIEW_CULLING_PHASE 7u
#define DEBUG_VIEW_HIERARCHICAL_DEPTH 8u

// CullingMode
#define CULLING_NONE 0u
#define CULLING_FRUSTUM 1u
#define CULLING_FRUSTUM_AND_OCCLUSION 2u

layout(set = 0, binding = 0) uniform texture2D gfx_sampled_images[];
layout(set = 0, binding = 0) uniform utexture2D gfx_sampled_uimages[];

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

uint load_word(uint buffer_index, uint word)
{
    return gfx_renderer_words[nonuniformEXT(buffer_index)].words[word];
}

float load_float(uint buffer_index, uint word)
{
    return gfx_renderer_floats[nonuniformEXT(buffer_index)].values[word];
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

struct Mesh
{
    uint first_index;
    uint index_count;
    uint first_vertex;
    uint vertex_count;
    vec3 center;
    float radius;
    vec3 box_minimum;
    vec3 box_maximum;
};

Mesh load_mesh(uint buffer_index, uint mesh)
{
    const uint word = mesh * RENDERER_MESH_WORDS;
    Mesh record;
    record.first_index = load_word(buffer_index, word);
    record.index_count = load_word(buffer_index, word + 1u);
    record.first_vertex = load_word(buffer_index, word + 2u);
    record.vertex_count = load_word(buffer_index, word + 3u);
    record.center = load_vector3(buffer_index, word + 4u);
    record.radius = load_float(buffer_index, word + 7u);
    record.box_minimum = load_vector3(buffer_index, word + 8u);
    record.box_maximum = load_vector3(buffer_index, word + 12u);
    return record;
}

struct Material
{
    vec4 base_color;
    vec3 emissive;
    float metallic;
    float roughness;
};

Material load_material(uint buffer_index, uint material)
{
    const uint word = material * RENDERER_MATERIAL_WORDS;
    Material record;
    record.base_color = load_vector4(buffer_index, word);
    record.emissive = load_vector3(buffer_index, word + 4u);
    record.metallic = load_float(buffer_index, word + 7u);
    record.roughness = load_float(buffer_index, word + 8u);
    return record;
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

struct Instance
{
    Model model;
    Model previous_model;
    uint mesh;
    uint material;
    uint flags;
    float maximum_scale;
};

Model load_model(uint buffer_index, uint word)
{
    Model model;
    model.row0 = load_vector4(buffer_index, word);
    model.row1 = load_vector4(buffer_index, word + 4u);
    model.row2 = load_vector4(buffer_index, word + 8u);
    return model;
}

Instance load_instance(uint buffer_index, uint instance)
{
    const uint word = instance * RENDERER_INSTANCE_WORDS;
    Instance record;
    record.model = load_model(buffer_index, word);
    record.previous_model = load_model(buffer_index, word + 12u);
    record.mesh = load_word(buffer_index, word + 24u);
    record.material = load_word(buffer_index, word + 25u);
    record.flags = load_word(buffer_index, word + 26u);
    record.maximum_scale = load_float(buffer_index, word + 27u);
    return record;
}

// A view's constants (GpuView): word offsets.
#define VIEW_VIEW_PROJECTION 0u
#define VIEW_PREVIOUS_VIEW_PROJECTION 16u
#define VIEW_PLANES 32u
#define VIEW_CAMERA_POSITION 56u
#define VIEW_NEAR_PLANE 59u
#define VIEW_WIDTH 60u
#define VIEW_HEIGHT 61u
#define VIEW_DEPTH_LEVELS 62u
#define VIEW_DEBUG_VIEW 63u
#define VIEW_LIGHT_DIRECTION 64u
#define VIEW_LIGHT_INTENSITY 67u
#define VIEW_LIGHT_COLOR 68u
#define VIEW_AMBIENT 71u
#define VIEW_BACKGROUND 72u
#define VIEW_EXPOSURE 75u
#define VIEW_FRAME 76u
#define VIEW_FLAGS 77u
#define VIEW_CULLING 78u
#define VIEW_INSTANCE_SLOTS 79u

// ------------------------------------------------------------------------------------------------------------ vertices

vec3 load_position(uint vertices, uint vertex)
{
    return load_vector3(vertices, vertex * RENDERER_VERTEX_WORDS);
}

vec3 decode_octahedral(uint packed)
{
    vec2 value = max(unpackSnorm2x16(packed), vec2(-1.0));
    const float z = 1.0 - abs(value.x) - abs(value.y);
    if (z < 0.0)
    {
        value = (1.0 - abs(value.yx)) * vec2(value.x >= 0.0 ? 1.0 : -1.0, value.y >= 0.0 ? 1.0 : -1.0);
    }
    return normalize(vec3(value, z));
}

vec3 load_normal(uint vertices, uint vertex)
{
    return decode_octahedral(load_word(vertices, vertex * RENDERER_VERTEX_WORDS + 3u));
}

vec2 load_uv(uint vertices, uint vertex)
{
    return unpackHalf2x16(load_word(vertices, vertex * RENDERER_VERTEX_WORDS + 4u));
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

// A color of moderate brightness from a hash.
vec3 hash_color(uint value)
{
    const uint hashed = hash_uint(value);
    return vec3(float(hashed & 255u), float((hashed >> 8u) & 255u), float((hashed >> 16u) & 255u)) / 255.0 * 0.75 + 0.2;
}

#endif
