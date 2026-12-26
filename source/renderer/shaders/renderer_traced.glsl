// Ray-traced effects of one view (render-design.md R10c), through the renderer's tracer (gfx/renderer/tracing.glsl): renderer_traced.comp
// (the software tracer) and renderer_traced_rays.comp (ray queries) are its two modules. Each pixel's surface is read from the view's
// depth and G-buffer, its rays start RENDERER_RAY_OFFSET + RENDERER_RAY_OFFSET_SLOPE × its distance from the camera along its normal,
// and their samples follow the pixel's place in a 4 × 4 pattern (the blur after them averages each 4 × 4 block's).
// tests/renderer/traced_gpu_test.cpp follows the same rays on the CPU.
//
// Mode 0, shadows: one ray toward the shadowed light within its angular radius (the pattern's 16 strata of the disk it subtends) →
// 1 unblocked, 0 blocked (0 where the surface faces away from it). Mode 1, ambient occlusion: RENDERER_TRACED_OCCLUSION_RAYS
// cosine-weighted rays about the normal, ray k of pixel p in stratum k × 16 + p of an 8 × 8 grid → the share unblocked within the view's
// radius. Mode 2, reflections: the mirror direction → the hit's radiance (its material's base color, emission, the shadowed sun with a
// shadow ray, the environment's irradiance or the view's ambient light) and the confidence 1 − smoothstep(RENDERER_SSR_ROUGHNESS_START,
// RENDERER_SSR_ROUGHNESS_END, roughness) — 0 for a miss (the environment's reflection stays).
#include "gfx/renderer/scene.glsl"
#include "gfx/renderer/shading.glsl"
#include "gfx/renderer/atmosphere.glsl"
#include "gfx/renderer/environment.glsl"
#include "gfx/renderer/tracing.glsl"
#include "gfx/renderer/hit_shading.glsl"

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 1, r32f) uniform image2D gfx_storage_images_r32f[];
layout(set = 0, binding = 1, rgba16f) uniform image2D gfx_storage_images_rgba16f[];

#define TRACED_SHADOWS 0u
#define TRACED_OCCLUSION 1u
#define TRACED_REFLECTIONS 2u

layout(push_constant) uniform Push
{
    uint constants;
    uint view_word;
    uint depth;           // sampled
    uint normal;          // sampled (the G-buffer's normal and roughness)
    uint target;          // storage: r32f (shadows, occlusion), rgba16f (reflections)
    uint mode;
    uint scene;           // TraceSources
    uint pool;
    uint vertices;
    uint indices;
    uint structure;
    uint instances;       // the reflections' hits: records
    uint materials;
    uint meshes;
    uint lights;
    uint ies_tables;
    uint dfg;             // sampled
    uint irradiance;      // the environment's irradiance (spherical harmonics; NO_TEXTURE: none)
    uint transmittance;   // sampled (physical skies)
    uint shadow_word;     // the shadows' record in the constants
    uint atmosphere_word; // the sky's record in the constants
} push;

uint view_uint(uint word)
{
    return load_word(push.constants, push.view_word + word);
}

vec3 view_vector3(uint word)
{
    return load_vector3(push.constants, push.view_word + word);
}

// The position (relative to the frame's origin) of pixel `pixel` at depth `depth`.
vec3 depth_position(ivec2 pixel, float depth, vec2 size)
{
    const vec2 device = (vec2(pixel) + 0.5) / size * 2.0 - 1.0;
    const mat4 inverse_view_projection = load_matrix(push.constants, push.view_word + GFX_RENDERER_VIEW_INVERSE_VIEW_PROJECTION_0_WORD);
    const vec4 point = inverse_view_projection * vec4(device, depth, 1.0);
    return point.xyz / point.w;
}

// An orthonormal basis around unit `n` (Duff et al. 2017).
void basis(vec3 n, out vec3 tangent, out vec3 bitangent)
{
    const float sign_z = n.z >= 0.0 ? 1.0 : -1.0;
    const float a = -1.0 / (sign_z + n.z);
    const float b = n.x * n.y * a;
    tangent = vec3(1.0 + sign_z * n.x * n.x * a, sign_z * b, -sign_z * n.x);
    bitangent = vec3(b, sign_z + n.y * n.y * a, -n.y);
}

// Where a surface's rays start: along its normal by the offset its distance from the camera calls for.
vec3 ray_origin(vec3 position, vec3 normal)
{
    const float distance = length(position - view_vector3(GFX_RENDERER_VIEW_CAMERA_POSITION_WORD));
    return position + normal * (RENDERER_RAY_OFFSET + RENDERER_RAY_OFFSET_SLOPE * distance);
}

// The ray toward unit `toward` (the light) within the cone of half-angle `radius`, at the disk's stratum `stratum` (of 16).
vec3 cone_direction(vec3 toward, float radius, uint stratum)
{
    if (!(radius > 0.0))
    {
        return toward;
    }
    const float u = (float(stratum & 3u) + 0.5) / 4.0;
    const float v = (float(stratum >> 2u) + 0.5) / 4.0;
    vec3 tangent;
    vec3 bitangent;
    basis(toward, tangent, bitangent);
    const float r = sqrt(u) * tan(radius);
    const float angle = 2.0 * RENDERER_PI * v;
    return normalize(toward + (tangent * cos(angle) + bitangent * sin(angle)) * r);
}

// The cosine-weighted ray about unit `normal` at stratum `stratum` of an 8 × 8 grid.
vec3 cosine_direction(vec3 normal, uint stratum)
{
    const float u = (float(stratum & 7u) + 0.5) / 8.0;
    const float v = (float(stratum >> 3u) + 0.5) / 8.0;
    vec3 tangent;
    vec3 bitangent;
    basis(normal, tangent, bitangent);
    const float r = sqrt(u);
    const float angle = 2.0 * RENDERER_PI * v;
    return tangent * (r * cos(angle)) + bitangent * (r * sin(angle)) + normal * sqrt(max(1.0 - u, 0.0));
}

// The radiance a reflected ray brings back from its hit `hit` (along `direction` from `origin`).
vec3 hit_radiance(TraceHit hit, vec3 origin, vec3 direction)
{
    // The hit's surface: its base color (an ordinary texture at its finest level; a virtual texture's slot: the factor alone), its
    // geometric normal facing the ray, its place.
    const HitSurface hit_point = hit_surface(hit, origin, direction, push.instances, push.materials, push.meshes, push.vertices, push.indices);
    if (hit_point.unlit)
    {
        return hit_point.base_color;
    }
    const vec3 normal = hit_point.normal;
    const vec3 position = hit_point.position;
    const vec3 view = -direction;

    Surface surface;
    surface.base_color = hit_point.base_color;
    surface.metallic = hit_point.metallic;
    surface.roughness = hit_point.roughness;
    surface.dielectric_f0 = hit_point.dielectric_f0;
    surface.dielectric_f90 = hit_point.dielectric_f90;
    const float n_dot_v = max(dot(normal, view), RENDERER_MINIMUM_COSINE);
    const Lobes lobes = surface_lobes(surface, dfg_lookup(push.dfg, n_dot_v, surface.roughness), n_dot_v);

    // The environment (the sky's irradiance, or the view's ambient light).
    const bool sky = (view_uint(GFX_RENDERER_VIEW_FLAGS_WORD) & GPU_VIEW_SKY) != 0u;
    vec3 radiance;
    GfxRendererAtmosphere atmosphere;
    bool physical = false;
    if (sky)
    {
        atmosphere = gfx_load_renderer_atmosphere(push.constants, push.atmosphere_word);
        physical = (atmosphere.flags & GPU_SKY_ATMOSPHERE) != 0u;
        const vec3 irradiance = max(harmonics_irradiance(push.irradiance, 0u, normal), vec3(0.0)) / RENDERER_PI;
        radiance = (lobes.diffuse_color + lobes.specular_albedo) * irradiance * atmosphere.environment_intensity;
    }
    else
    {
        radiance = view_vector3(GFX_RENDERER_VIEW_AMBIENT_WORD) * (lobes.diffuse_color + lobes.specular_albedo);
    }

    // The shadowed light, behind a shadow ray (the other lights are left out).
    const GfxRendererShadow shadow = gfx_load_renderer_shadow(push.constants, push.shadow_word);
    if ((shadow.flags & GPU_SHADOW_ENABLED) != 0u)
    {
        const GfxRendererLight light = load_light(push.lights, shadow.light);
        vec3 light_part = light_radiance(light, position, normal, view, lobes, push.ies_tables);
        if (physical && shadow.light == atmosphere.sun_light)
        {
            vec3 planet_camera = view_vector3(GFX_RENDERER_VIEW_PLANET_CAMERA_WORD);
            planet_camera *= max(length(planet_camera), atmosphere.bottom_radius + 0.001) / max(length(planet_camera), 1.0e-6);
            const vec3 planet = atmosphere_planet_position(planet_camera, view_vector3(GFX_RENDERER_VIEW_CAMERA_POSITION_WORD), position);
            const float radius = max(length(planet), atmosphere.bottom_radius);
            const float mu = dot(planet, atmosphere.sun_direction) / length(planet);
            light_part *= atmosphere_meets_ground(atmosphere, radius, mu) ? vec3(0.0) : atmosphere_transmittance(atmosphere, push.transmittance, radius, mu);
        }
        if ((light_part.x > 0.0 || light_part.y > 0.0 || light_part.z > 0.0) &&
            trace_any(ray_origin(position, normal), -light.direction, 0.0, 1.0e30, RENDERER_TRACE_MASK_SHADOW))
        {
            light_part = vec3(0.0);
        }
        radiance += light_part;
    }
    return radiance + hit_point.emissive;
}

void main()
{
    const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    // The render extent (the images may be larger: render-design.md A13).
    const ivec2 size = ivec2(load_word(push.constants, push.view_word + GFX_RENDERER_VIEW_WIDTH_WORD),
                             load_word(push.constants, push.view_word + GFX_RENDERER_VIEW_HEIGHT_WORD));
    if (pixel.x >= size.x || pixel.y >= size.y)
    {
        return;
    }
    g_trace.scene = push.scene;
    g_trace.pool = push.pool;
    g_trace.vertices = push.vertices;
    g_trace.indices = push.indices;
    g_trace.structure = push.structure;
    const float depth = texelFetch(gfx_sampled_images[nonuniformEXT(push.depth)], pixel, 0).r;
    const uint pattern = uint(pixel.x & 3) + 4u * uint(pixel.y & 3);
    if (push.mode == TRACED_REFLECTIONS)
    {
        vec4 found = vec4(0.0);
        if (depth > 0.0)
        {
            const vec4 normal_roughness = texelFetch(gfx_sampled_images[nonuniformEXT(push.normal)], pixel, 0);
            const float confidence = 1.0 - smoothstep(RENDERER_SSR_ROUGHNESS_START, RENDERER_SSR_ROUGHNESS_END, normal_roughness.w);
            if (confidence > 0.0)
            {
                const vec3 position = depth_position(pixel, depth, vec2(size));
                const vec3 normal = normalize(normal_roughness.xyz);
                const bool orthographic = (view_uint(GFX_RENDERER_VIEW_FLAGS_WORD) & GPU_VIEW_ORTHOGRAPHIC) != 0u;
                const vec3 view = orthographic ? -view_vector3(GFX_RENDERER_VIEW_CAMERA_FORWARD_WORD)
                                               : normalize(view_vector3(GFX_RENDERER_VIEW_CAMERA_POSITION_WORD) - position);
                const vec3 direction = reflect(-view, normal);
                const vec3 origin = ray_origin(position, normal);
                TraceHit hit;
                if (trace_closest(origin, direction, 0.0, RENDERER_SSR_MAXIMUM_DISTANCE, RENDERER_TRACE_MASK_ALL, hit))
                {
                    found = vec4(hit_radiance(hit, origin, direction), confidence);
                }
            }
        }
        imageStore(gfx_storage_images_rgba16f[nonuniformEXT(push.target)], pixel, found);
        return;
    }

    float visibility = 1.0;
    if (depth > 0.0)
    {
        const vec3 position = depth_position(pixel, depth, vec2(size));
        const vec3 normal = normalize(texelFetch(gfx_sampled_images[nonuniformEXT(push.normal)], pixel, 0).xyz);
        const vec3 origin = ray_origin(position, normal);
        if (push.mode == TRACED_SHADOWS)
        {
            const GfxRendererShadow shadow = gfx_load_renderer_shadow(push.constants, push.shadow_word);
            const GfxRendererLight light = load_light(push.lights, shadow.light);
            const vec3 toward = -light.direction;
            visibility = dot(normal, toward) <= 0.0 ? 0.0
                         : trace_any(origin, cone_direction(toward, light.radius, pattern), 0.0, 1.0e30, RENDERER_TRACE_MASK_SHADOW) ? 0.0
                                                                                                                                       : 1.0;
        }
        else
        {
            const float radius = load_float(push.constants, push.view_word + GFX_RENDERER_VIEW_AMBIENT_OCCLUSION_RADIUS_WORD);
            uint unblocked = 0u;
            for (uint ray = 0u; ray < RENDERER_TRACED_OCCLUSION_RAYS; ++ray)
            {
                unblocked += trace_any(origin, cosine_direction(normal, ray * 16u + pattern), 0.0, radius, RENDERER_TRACE_MASK_ALL) ? 0u : 1u;
            }
            visibility = float(unblocked) / float(RENDERER_TRACED_OCCLUSION_RAYS);
        }
    }
    imageStore(gfx_storage_images_r32f[nonuniformEXT(push.target)], pixel, vec4(visibility));
}
