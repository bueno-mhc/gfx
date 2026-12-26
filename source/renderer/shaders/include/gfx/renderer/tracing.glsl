// The renderer's tracer (render-design.md R10b): trace_closest() and trace_any() over the frame's instances (Renderer::trace_inputs()),
// by hardware ray queries over the frame's top-level acceleration structure where the pass is built with RENDERER_HARDWARE_RAYS (a
// module declaring GL_EXT_ray_query is invalid on a device without it: such passes are two SPIR-V modules), else by a software
// traversal of the hierarchies the CPU built — the instances' (the frame's trace scene: RENDERER_TRACE_HEADER_WORDS words, its nodes,
// its order, then a record of RENDERER_TRACE_RECORD_WORDS per instance) and each mesh's (the trace pool: its nodes, then its triangles'
// order). Both give the same hits up to rounding: the instance's slot, the traced mesh's slot (a virtualized mesh's proxy: where the
// triangle's corners are), the triangle within that mesh, the barycentric weights of its
// second and third corners, and whether the ray met the side cross(b − a, c − a) faces in the mesh's space (the side its normals,
// carried by the inverse transpose of its model, face). Masked materials are traced as opaque.
//
// The including shader includes gfx/renderer/scene.glsl first and fills g_trace before tracing.
#ifndef GFX_RENDERER_TRACING_GLSL
#define GFX_RENDERER_TRACING_GLSL

#ifdef RENDERER_HARDWARE_RAYS
#extension GL_EXT_ray_query : require
layout(set = 0, binding = 4) uniform accelerationStructureEXT gfx_acceleration_structures[];
#endif

// Where the tracer reads: buffers' bindless storage indices, and the top level's bindless index.
struct TraceSources
{
    uint scene;     // the frame's trace scene (software)
    uint pool;      // the meshes' hierarchies (software)
    uint vertices;  // the scene's vertex pool (software)
    uint indices;   // the scene's index pool (software)
    uint structure; // the frame's top-level acceleration structure (hardware)
};
TraceSources g_trace;

struct TraceHit
{
    float t;           // ray parameter (the direction's length is the unit)
    uint instance;     // the instance's slot
    uint mesh;         // the traced mesh's slot (a virtualized mesh's proxy)
    uint triangle;     // the triangle within that mesh
    vec2 barycentrics; // weights of the triangle's second and third corners
    bool front;        // the ray met the side cross(b − a, c − a) faces, in the mesh's space
};

TraceHit no_trace_hit(float t_max)
{
    TraceHit hit;
    hit.t = t_max;
    hit.instance = 0xFFFFFFFFu;
    hit.mesh = 0xFFFFFFFFu;
    hit.triangle = 0xFFFFFFFFu;
    hit.barycentrics = vec2(0.0);
    hit.front = true;
    return hit;
}

#ifndef RENDERER_HARDWARE_RAYS

// The parameters where the ray enters and leaves the box at `word` of `source` (a node: its corners at words 0–2 and 4–6), within
// (t_min, t_max), its far side widened by RENDERER_BVH_ROBUST_SCALE: entered when x ≤ y (gfx.renderer:tracing's trace_bvh()
// operation by operation).
vec2 trace_box(uint source, uint word, vec3 origin, vec3 inverse, float t_min, float t_max)
{
    const vec3 a = (load_vector3(source, word) - origin) * inverse;
    const vec3 b = (load_vector3(source, word + 4u) - origin) * inverse;
    const vec3 lower = min(a, b);
    const vec3 upper = max(a, b);
    const vec3 far_side = upper * RENDERER_BVH_ROBUST_SCALE;
    return vec2(max(max(t_min, lower.x), max(lower.y, lower.z)), min(min(t_max, far_side.x), min(far_side.y, far_side.z)));
}

// The nearest (with `first_hit`: any) hit of the mesh the record at `record` names, along `origin` + t `direction` in its space for t in
// (t_min, hit.t); `hit` is updated where found.
bool trace_mesh(uint record, vec3 origin, vec3 direction, float t_min, bool first_hit, inout TraceHit hit)
{
    const uint scene = g_trace.scene;
    const uint first_node = load_word(scene, record + 13u);
    const uint order = load_word(scene, record + 14u);
    const uint first_vertex = load_word(scene, record + 15u);
    const uint first_index = load_word(scene, record + 16u);
    const vec3 inverse = 1.0 / direction;
    bool found = false;
    uint stack[RENDERER_BVH_STACK];
    uint depth = 0u;
    stack[depth++] = 0u;
    while (depth > 0u)
    {
        const uint word = first_node + stack[--depth] * RENDERER_BVH_NODE_WORDS;
        const vec2 span = trace_box(g_trace.pool, word, origin, inverse, t_min, hit.t);
        if (!(span.x <= span.y))
        {
            continue;
        }
        const uint first = load_word(g_trace.pool, word + 3u);
        const uint count = load_word(g_trace.pool, word + 7u);
        if (count == 0u)
        {
            stack[depth++] = first + 1u;
            stack[depth++] = first;
            continue;
        }
        for (uint at = first; at < first + count; ++at)
        {
            // Möller–Trumbore, both faces.
            const uint corner = first_index + load_word(g_trace.pool, order + at) * 3u;
            const vec3 a = load_position(g_trace.vertices, first_vertex + load_word(g_trace.indices, corner));
            const vec3 edge_1 = load_position(g_trace.vertices, first_vertex + load_word(g_trace.indices, corner + 1u)) - a;
            const vec3 edge_2 = load_position(g_trace.vertices, first_vertex + load_word(g_trace.indices, corner + 2u)) - a;
            const vec3 p = cross(direction, edge_2);
            const float determinant = dot(edge_1, p);
            if (determinant == 0.0)
            {
                continue;
            }
            const float inverse_determinant = 1.0 / determinant;
            const vec3 s = origin - a;
            const float u = dot(s, p) * inverse_determinant;
            if (u < 0.0 || u > 1.0)
            {
                continue;
            }
            const vec3 q = cross(s, edge_1);
            const float v = dot(direction, q) * inverse_determinant;
            if (v < 0.0 || u + v > 1.0)
            {
                continue;
            }
            const float t = dot(edge_2, q) * inverse_determinant;
            if (t > t_min && t < hit.t)
            {
                hit.t = t;
                hit.triangle = load_word(g_trace.pool, order + at);
                hit.barycentrics = vec2(u, v);
                hit.front = determinant > 0.0;
                found = true;
                if (first_hit)
                {
                    return true;
                }
            }
        }
    }
    return found;
}

bool trace_rays(vec3 origin, vec3 direction, float t_min, float t_max, uint mask, bool first_hit, out TraceHit hit)
{
    hit = no_trace_hit(t_max);
    const uint scene = g_trace.scene;
    const uint count = load_word(scene, 0u);
    if (count == 0u)
    {
        return false;
    }
    const uint nodes = load_word(scene, 1u);
    const uint order = load_word(scene, 2u);
    const uint records = load_word(scene, 3u);
    const vec3 inverse = 1.0 / direction;
    bool found = false;
    uint stack[RENDERER_BVH_STACK];
    uint depth = 0u;
    stack[depth++] = 0u;
    while (depth > 0u)
    {
        const uint word = nodes + stack[--depth] * RENDERER_BVH_NODE_WORDS;
        const vec2 span = trace_box(scene, word, origin, inverse, t_min, hit.t);
        if (!(span.x <= span.y))
        {
            continue;
        }
        const uint first = load_word(scene, word + 3u);
        const uint leaf_count = load_word(scene, word + 7u);
        if (leaf_count == 0u)
        {
            stack[depth++] = first + 1u;
            stack[depth++] = first;
            continue;
        }
        for (uint at = first; at < first + leaf_count; ++at)
        {
            // The instance's record: rays its mask leaves out pass it; its inverse model rows take the ray into its mesh's space
            // (affine: the parameter t is kept).
            const uint record = records + load_word(scene, order + at) * RENDERER_TRACE_RECORD_WORDS;
            if ((load_word(scene, record + 17u) & mask) == 0u)
            {
                continue;
            }
            const vec4 row_0 = load_vector4(scene, record);
            const vec4 row_1 = load_vector4(scene, record + 4u);
            const vec4 row_2 = load_vector4(scene, record + 8u);
            const vec3 local_origin = vec3(dot(row_0.xyz, origin) + row_0.w, dot(row_1.xyz, origin) + row_1.w, dot(row_2.xyz, origin) + row_2.w);
            const vec3 local_direction = vec3(dot(row_0.xyz, direction), dot(row_1.xyz, direction), dot(row_2.xyz, direction));
            if (trace_mesh(record, local_origin, local_direction, t_min, first_hit, hit))
            {
                hit.instance = load_word(scene, record + 12u);
                hit.mesh = load_word(scene, record + 18u);
                found = true;
                if (first_hit)
                {
                    return true;
                }
            }
        }
    }
    return found;
}

#else

bool trace_rays(vec3 origin, vec3 direction, float t_min, float t_max, uint mask, bool first_hit, out TraceHit hit)
{
    hit = no_trace_hit(t_max);
    rayQueryEXT query;
    const uint flags = gl_RayFlagsOpaqueEXT | (first_hit ? gl_RayFlagsTerminateOnFirstHitEXT : 0u);
    rayQueryInitializeEXT(query, gfx_acceleration_structures[nonuniformEXT(g_trace.structure)], flags, mask & 0xFFu, origin, t_min, direction, t_max);
    while (rayQueryProceedEXT(query))
    {
    }
    if (rayQueryGetIntersectionTypeEXT(query, true) != gl_RayQueryCommittedIntersectionTriangleEXT)
    {
        return false;
    }
    hit.t = rayQueryGetIntersectionTEXT(query, true);
    hit.instance = uint(rayQueryGetIntersectionInstanceCustomIndexEXT(query, true));
    hit.mesh = rayQueryGetIntersectionInstanceShaderBindingTableRecordOffsetEXT(query, true);
    hit.triangle = uint(rayQueryGetIntersectionPrimitiveIndexEXT(query, true));
    hit.barycentrics = rayQueryGetIntersectionBarycentricsEXT(query, true);
    hit.front = rayQueryGetIntersectionFrontFaceEXT(query, true);
    return true;
}

#endif

// The nearest hit along `origin` + t `direction`, t in (t_min, t_max), of the instances `mask` names (RENDERER_TRACE_MASK_*).
bool trace_closest(vec3 origin, vec3 direction, float t_min, float t_max, uint mask, out TraceHit hit)
{
    return trace_rays(origin, direction, t_min, t_max, mask, false, hit);
}

// Whether anything `mask` names is hit along `origin` + t `direction`, t in (t_min, t_max).
bool trace_any(vec3 origin, vec3 direction, float t_min, float t_max, uint mask)
{
    TraceHit hit;
    return trace_rays(origin, direction, t_min, t_max, mask, true, hit);
}

#endif
