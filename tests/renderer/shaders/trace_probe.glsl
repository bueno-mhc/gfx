// The tracer tests' probe (render-design.md R10b): each ray of the test's list traced by gfx/renderer/tracing.glsl — the nearest hit
// of every instance, the nearest of those casting shadows, and whether any of those is hit — written as 16 words a ray.
// tracing_gpu_test.cpp casts the same rays on the CPU. trace_probe_software.comp and trace_probe_hardware.comp are its two modules.
#extension GL_GOOGLE_include_directive : require
#include "gfx/renderer/scene.glsl"
#include "gfx/renderer/tracing.glsl"

layout(local_size_x = 64) in;

layout(push_constant) uniform Push
{
    uint scene;     // TraceSources
    uint pool;
    uint vertices;
    uint indices;
    uint structure;
    uint rays;      // 8 floats a ray: origin, t_min, direction, t_max
    uint results;   // 16 words a ray
    uint count;
} push;

void write_hit(uint word, bool found, TraceHit hit)
{
    gfx_renderer_words[nonuniformEXT(push.results)].words[word] = found ? 1u : 0u;
    gfx_renderer_words[nonuniformEXT(push.results)].words[word + 1u] = floatBitsToUint(hit.t);
    gfx_renderer_words[nonuniformEXT(push.results)].words[word + 2u] = hit.instance;
    gfx_renderer_words[nonuniformEXT(push.results)].words[word + 3u] = hit.triangle;
    gfx_renderer_words[nonuniformEXT(push.results)].words[word + 4u] = floatBitsToUint(hit.barycentrics.x);
    gfx_renderer_words[nonuniformEXT(push.results)].words[word + 5u] = floatBitsToUint(hit.barycentrics.y);
}

void main()
{
    const uint ray = gl_GlobalInvocationID.x;
    if (ray >= push.count)
    {
        return;
    }
    g_trace.scene = push.scene;
    g_trace.pool = push.pool;
    g_trace.vertices = push.vertices;
    g_trace.indices = push.indices;
    g_trace.structure = push.structure;
    const vec4 a = load_vector4(push.rays, ray * 8u);
    const vec4 b = load_vector4(push.rays, ray * 8u + 4u);
    TraceHit nearest;
    const bool found = trace_closest(a.xyz, b.xyz, a.w, b.w, RENDERER_TRACE_MASK_ALL, nearest);
    TraceHit shadow;
    const bool shadow_found = trace_closest(a.xyz, b.xyz, a.w, b.w, RENDERER_TRACE_MASK_SHADOW, shadow);
    const bool any_shadow = trace_any(a.xyz, b.xyz, a.w, b.w, RENDERER_TRACE_MASK_SHADOW);
    const uint word = ray * 16u;
    write_hit(word, found, nearest);
    gfx_renderer_words[nonuniformEXT(push.results)].words[word + 6u] = nearest.front ? 1u : 0u;
    gfx_renderer_words[nonuniformEXT(push.results)].words[word + 7u] = nearest.mesh;
    write_hit(word + 8u, shadow_found, shadow);
    gfx_renderer_words[nonuniformEXT(push.results)].words[word + 14u] = any_shadow ? 1u : 0u;
}
