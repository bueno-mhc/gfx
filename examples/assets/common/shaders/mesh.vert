#version 460
// Cooked meshes pulled from the asset manager's vertex buffer (bindless storage buffer, interleaved vertices of the cooked
// layout: POSITION float32 x 3, then NORMAL octahedral snorm16 x 2, TANGENT 8 bytes, UV0 float16 x 2 ... — the layout word
// names the stride and where the normal and the first texture coordinates are).
#extension GL_EXT_nonuniform_qualifier : require

layout(set = 0, binding = 3) readonly buffer GfxStorageBuffer
{
    uint words[];
} gfx_storage_buffers[];

layout(push_constant) uniform Push
{
    mat4 model_view_projection; // the mesh's space to clip space (instanced: world space to clip space)
    vec4 orientation;           // the mesh's rotation (unit quaternion x y z w): normals to world space; instanced: x, y the
                                // instance records' bindless buffer and first word (float bits)
    vec4 color;                 // linear RGBA: the material's factor times the tint
    vec4 light;                 // xyz: unit direction toward the light (world space)
    uint vertex_buffer;         // bindless index of the vertex buffer
    uint layout_word;           // bits 0-7: stride in words; 8-15: normal word (255: none); 16-23: first UV word (255: none)
    uint texture;               // base color texture (sampled image index; 0xFFFFFFFF: none)
    uint flags;                 // bits 0-15: sampler index; bit 16: the target is not sRGB (write encoded colors); bit 17:
                                // instanced (MeshRenderer::draw_instances: 16 words per instance, see main())
} push;

layout(location = 0) out vec3 world_normal;
layout(location = 1) out vec2 uv;
layout(location = 2) out vec4 instance_tint;

uint word(uint index)
{
    return gfx_storage_buffers[push.vertex_buffer].words[index];
}

// v turned by the unit quaternion q.
vec3 rotate(vec4 q, vec3 v)
{
    const vec3 t = 2.0 * cross(q.xyz, v);
    return v + q.w * t + cross(q.xyz, t);
}

// An octahedral unit vector (snorm16 x 2) decoded.
vec3 octahedral(vec2 e)
{
    vec3 v = vec3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
    if (v.z < 0.0)
    {
        v.xy = (1.0 - abs(v.yx)) * vec2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);
    }
    return normalize(v);
}

void main()
{
    const uint stride = push.layout_word & 0xFFu;
    const uint normal_word = (push.layout_word >> 8u) & 0xFFu;
    const uint uv_word = (push.layout_word >> 16u) & 0xFFu;
    const uint first = uint(gl_VertexIndex) * stride;
    const vec3 position = vec3(uintBitsToFloat(word(first)), uintBitsToFloat(word(first + 1u)), uintBitsToFloat(word(first + 2u)));
    const vec3 normal = normal_word != 0xFFu ? octahedral(unpackSnorm2x16(word(first + normal_word))) : vec3(0.0, 1.0, 0.0);
    uv = uv_word != 0xFFu ? unpackHalf2x16(word(first + uv_word)) : vec2(0.0);
    if ((push.flags & 0x20000u) != 0u)
    {
        // The instance's record: translation xyz, -, rotation xyzw, scale xyz, -, tint rgba. Normals divided by the scale
        // (then normalized: the inverse transpose of a scaling), then rotated.
        const uint records = floatBitsToUint(push.orientation.x);
        const uint base = floatBitsToUint(push.orientation.y) + uint(gl_InstanceIndex) * 16u;
        vec4 values[4];
        for (uint row = 0u; row < 4u; ++row)
        {
            values[row] = uintBitsToFloat(uvec4(gfx_storage_buffers[records].words[base + row * 4u], gfx_storage_buffers[records].words[base + row * 4u + 1u],
                                                gfx_storage_buffers[records].words[base + row * 4u + 2u], gfx_storage_buffers[records].words[base + row * 4u + 3u]));
        }
        world_normal = rotate(values[1], normalize(normal / values[2].xyz));
        instance_tint = values[3];
        gl_Position = push.model_view_projection * vec4(rotate(values[1], position * values[2].xyz) + values[0].xyz, 1.0);
    }
    else
    {
        world_normal = rotate(push.orientation, normal);
        instance_tint = vec4(1.0);
        gl_Position = push.model_view_projection * vec4(position, 1.0);
    }
}
