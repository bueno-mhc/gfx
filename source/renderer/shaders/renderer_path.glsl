// The reference path tracer (render-design.md R10d): renderer_path.comp (the software tracer) and renderer_path_rays.comp (ray
// queries) are its two modules. One path a pixel a frame, added into the view's accumulation (the running mean is the view's color):
// the camera's ray through a point of the pixel, then up to RENDERER_PATH_BOUNCES bounces — at each hit its emission, every light by
// next-event estimation behind a shadow ray (a directional light's ray within its angular radius, a sphere light's toward a point of
// its sphere), then a new direction by the BRDF (the diffuse lobe by cosine sampling or the specular lobe by GGX visible normals,
// Heitz 2018, chosen by their albedos), continued by Russian roulette after RENDERER_PATH_ROULETTE_BOUNCES; a ray leaving the scene
// sees the sky's environment or (no sky) the view's background (the camera's own rays) or ambient light. The color is the mean of the
// paths since the accumulation last started again (renderer.cpp: a change of the camera, the scene or the sky).
#include "gfx/renderer/scene.glsl"
#include "gfx/renderer/shading.glsl"
#include "gfx/renderer/atmosphere.glsl"
#include "gfx/renderer/environment.glsl"
#include "gfx/renderer/tracing.glsl"
#include "gfx/renderer/hit_shading.glsl"

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 1, rgba32f) uniform image2D gfx_storage_images_rgba32f[];
layout(set = 0, binding = 1, rgba16f) uniform image2D gfx_storage_images_rgba16f[];

layout(push_constant) uniform Push
{
    uint constants;
    uint view_word;
    uint previous;        // sampled rgba32f: last frame's sums (read when sample_index > 0)
    uint accumulation;    // storage rgba32f: radiance sums, samples (alpha)
    uint color;           // storage rgba16f: the view's color (the running mean)
    uint sample_index;    // this frame's sample (0: the accumulation starts again)
    uint scene;           // TraceSources
    uint pool;
    uint vertices;
    uint indices;
    uint structure;
    uint instances;
    uint materials;
    uint meshes;
    uint lights;
    uint light_count;     // light slots
    uint ies_tables;
    uint dfg;             // sampled: the DFG table (the lobes' directional albedos)
    uint environment;     // sampled array: the sky's environment cube (NO_TEXTURE: no sky)
    uint atmosphere_word; // the sky's record in the constants (NO_TEXTURE: no sky)
    uint transmittance;   // sampled: the transmittance table (physical skies; 0: none)
    float origin_height;  // the frame origin's height (meters): a hit's height in the air
} push;

uint view_uint(uint word)
{
    return load_word(push.constants, push.view_word + word);
}

vec3 view_vector3(uint word)
{
    return load_vector3(push.constants, push.view_word + word);
}

// PCG hash (Jarzynski and Olano 2020): the random stream of a path.
uint g_random_state;

uint random_word()
{
    g_random_state = g_random_state * 747796405u + 2891336453u;
    const uint word = ((g_random_state >> ((g_random_state >> 28u) + 4u)) ^ g_random_state) * 277803737u;
    return (word >> 22u) ^ word;
}

float random_float()
{
    return float(random_word() >> 8u) * (1.0 / 16777216.0);
}

// An orthonormal basis around unit `n` (Duff et al. 2017).
void path_basis(vec3 n, out vec3 tangent, out vec3 bitangent)
{
    const float sign_z = n.z >= 0.0 ? 1.0 : -1.0;
    const float a = -1.0 / (sign_z + n.z);
    const float b = n.x * n.y * a;
    tangent = vec3(1.0 + sign_z * n.x * n.x * a, sign_z * b, -sign_z * n.x);
    bitangent = vec3(b, sign_z + n.y * n.y * a, -n.y);
}

// The environment's radiance along `direction` for a ray of bounce `bounce`.
vec3 path_environment(vec3 direction, uint bounce)
{
    if (push.environment != NO_TEXTURE)
    {
        const GfxRendererAtmosphere atmosphere = gfx_load_renderer_atmosphere(push.constants, push.atmosphere_word);
        return cube_sample(push.environment, 0u, RENDERER_ENVIRONMENT_SIZE, RENDERER_SPECULAR_LEVELS, direction, 0.0) * atmosphere.environment_intensity;
    }
    return bounce == 0u ? view_vector3(GFX_RENDERER_VIEW_BACKGROUND_WORD) : view_vector3(GFX_RENDERER_VIEW_AMBIENT_WORD);
}

// The light reaching `surface` from light `slot` toward `view`, by next-event estimation: its radiance through the BRDF behind a
// shadow ray toward a random point of the light (a directional light's disk, a sphere light's sphere).
vec3 path_light(HitSurface surface, Lobes lobes, vec3 view, uint slot)
{
    const GfxRendererLight light = load_light(push.lights, slot);
    if (light.intensity.x <= 0.0 && light.intensity.y <= 0.0 && light.intensity.z <= 0.0)
    {
        return vec3(0.0);
    }
    vec3 toward;
    float reach;
    GfxRendererLight sampled = light;
    if (light.kind == LIGHT_KIND_DIRECTIONAL)
    {
        toward = -light.direction;
        if (light.radius > 0.0)
        {
            vec3 tangent;
            vec3 bitangent;
            path_basis(toward, tangent, bitangent);
            const float r = sqrt(random_float()) * tan(light.radius);
            const float angle = 2.0 * RENDERER_PI * random_float();
            toward = normalize(toward + (tangent * cos(angle) + bitangent * sin(angle)) * r);
        }
        sampled.direction = -toward;
        sampled.radius = 0.0;
        reach = 1.0e30;
    }
    else
    {
        // A point of the light's sphere (its center for a point light), the light then evaluated as a point there.
        vec3 point = light.position;
        if (light.radius > 0.0 && (light.kind == LIGHT_KIND_POINT || light.kind == LIGHT_KIND_SPOT))
        {
            const float z = 2.0 * random_float() - 1.0;
            const float angle = 2.0 * RENDERER_PI * random_float();
            const float s = sqrt(max(1.0 - z * z, 0.0));
            point += light.radius * vec3(s * cos(angle), s * sin(angle), z);
        }
        const vec3 to_light = point - surface.position;
        reach = length(to_light);
        toward = to_light / max(reach, 1.0e-6);
        sampled.position = point;
        sampled.radius = 0.0;
        reach *= 0.999;
    }
    if (dot(toward, surface.shading_normal) <= 0.0 || dot(toward, surface.normal) <= 0.0)
    {
        return vec3(0.0);
    }
    vec3 radiance = light_radiance(sampled, surface.position, surface.shading_normal, view, lobes, push.ies_tables);
    if (push.atmosphere_word != NO_TEXTURE)
    {
        // A physical sky's sun is dimmed by the air above the surface (its intensity is its light above the atmosphere).
        const GfxRendererAtmosphere atmosphere = gfx_load_renderer_atmosphere(push.constants, push.atmosphere_word);
        if ((atmosphere.flags & GPU_SKY_ATMOSPHERE) != 0u && slot == atmosphere.sun_light)
        {
            radiance *= hit_sun_transmittance(atmosphere, push.transmittance, push.origin_height + surface.position.y);
        }
    }
    if (radiance.x <= 0.0 && radiance.y <= 0.0 && radiance.z <= 0.0)
    {
        return vec3(0.0);
    }
    return trace_any(hit_ray_origin(surface.position, surface.normal, 0.0), toward, 0.0, reach, RENDERER_TRACE_MASK_SHADOW) ? vec3(0.0) : radiance;
}

// GGX's visible normals about +z for view `v` (local, z up) and roughness `alpha` (Heitz 2018).
vec3 sample_visible_normal(vec3 v, float alpha)
{
    const vec3 stretched = normalize(vec3(alpha * v.x, alpha * v.y, v.z));
    const float length_squared = stretched.x * stretched.x + stretched.y * stretched.y;
    const vec3 t1 = length_squared > 0.0 ? vec3(-stretched.y, stretched.x, 0.0) * inversesqrt(length_squared) : vec3(1.0, 0.0, 0.0);
    const vec3 t2 = cross(stretched, t1);
    const float r = sqrt(random_float());
    const float phi = 2.0 * RENDERER_PI * random_float();
    const float p1 = r * cos(phi);
    float p2 = r * sin(phi);
    const float s = 0.5 * (1.0 + stretched.z);
    p2 = (1.0 - s) * sqrt(max(1.0 - p1 * p1, 0.0)) + s * p2;
    const vec3 n = p1 * t1 + p2 * t2 + sqrt(max(1.0 - p1 * p1 - p2 * p2, 0.0)) * stretched;
    return normalize(vec3(alpha * n.x, alpha * n.y, max(n.z, 0.0)));
}

float smith_g1(float n_dot, float alpha)
{
    const float a2 = alpha * alpha;
    return 2.0 * n_dot / (n_dot + sqrt(a2 + (1.0 - a2) * n_dot * n_dot));
}

float luminance(vec3 color)
{
    return dot(color, vec3(0.2126, 0.7152, 0.0722));
}

vec3 trace_path(vec3 origin, vec3 direction)
{
    vec3 radiance = vec3(0.0);
    vec3 throughput = vec3(1.0);
    for (uint bounce = 0u; bounce <= RENDERER_PATH_BOUNCES; ++bounce)
    {
        TraceHit hit;
        if (!trace_closest(origin, direction, 0.0, 1.0e30, RENDERER_TRACE_MASK_ALL, hit))
        {
            radiance += throughput * path_environment(direction, bounce);
            break;
        }
        if (!hit.front && !hit_two_sided(hit, push.instances, push.materials))
        {
            break; // inside a closed object: no light
        }
        const HitSurface surface = hit_surface(hit, origin, direction, push.instances, push.materials, push.meshes, push.vertices, push.indices);
        radiance += throughput * surface.emissive;
        if (surface.unlit)
        {
            radiance += throughput * surface.base_color;
            break;
        }
        if (bounce == RENDERER_PATH_BOUNCES)
        {
            break;
        }
        const vec3 view = -direction;
        Surface material;
        material.base_color = surface.base_color;
        material.metallic = surface.metallic;
        material.roughness = surface.roughness;
        material.dielectric_f0 = surface.dielectric_f0;
        material.dielectric_f90 = surface.dielectric_f90;
        const float n_dot_v = max(dot(surface.shading_normal, view), RENDERER_MINIMUM_COSINE);
        const Lobes lobes = surface_lobes(material, dfg_lookup(push.dfg, n_dot_v, material.roughness), n_dot_v);

        // Next-event estimation of every light.
        for (uint slot = 0u; slot < push.light_count; ++slot)
        {
            radiance += throughput * path_light(surface, lobes, view, slot);
        }

        // The next direction: the diffuse or the specular lobe, by their albedos.
        const float diffuse_weight = luminance(lobes.diffuse_color);
        const float specular_weight = luminance(lobes.specular_albedo);
        const float specular_chance = specular_weight + diffuse_weight > 0.0 ? specular_weight / (specular_weight + diffuse_weight) : 0.0;
        vec3 tangent;
        vec3 bitangent;
        path_basis(surface.shading_normal, tangent, bitangent);
        if (random_float() < specular_chance)
        {
            // GGX visible normals: the weight F · G2 / G1(v) = F · G1(l) (separable masking), times the multiple-scattering
            // compensation the real-time shading applies.
            const float alpha = max(lobes.alpha, 1.0e-3);
            const vec3 local_view = vec3(dot(view, tangent), dot(view, bitangent), dot(view, surface.shading_normal));
            const vec3 m = sample_visible_normal(local_view, alpha);
            const vec3 local_light = reflect(-local_view, m);
            if (local_light.z <= 0.0)
            {
                break;
            }
            direction = normalize(tangent * local_light.x + bitangent * local_light.y + surface.shading_normal * local_light.z);
            const vec3 fresnel = lobes.f0 + (lobes.f90 - lobes.f0) * schlick_weight(clamp(dot(local_view, m), 0.0, 1.0));
            throughput *= fresnel * lobes.compensation * smith_g1(local_light.z, alpha) / specular_chance;
        }
        else
        {
            const float u = random_float();
            const float angle = 2.0 * RENDERER_PI * random_float();
            const float r = sqrt(u);
            direction = normalize(tangent * (r * cos(angle)) + bitangent * (r * sin(angle)) + surface.shading_normal * sqrt(max(1.0 - u, 0.0)));
            throughput *= lobes.diffuse_color / max(1.0 - specular_chance, 1.0e-4);
        }
        if (dot(direction, surface.normal) <= 0.0)
        {
            break; // below the triangle itself (the shading normal leans past it): the path would enter the surface
        }
        origin = hit_ray_origin(surface.position, surface.normal, 0.0);

        // Russian roulette.
        if (bounce + 1u >= RENDERER_PATH_ROULETTE_BOUNCES)
        {
            const float survive = min(max(throughput.x, max(throughput.y, throughput.z)), 0.95);
            if (random_float() >= survive)
            {
                break;
            }
            throughput /= survive;
        }
    }
    return radiance;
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
    g_random_state = (uint(pixel.x) * 1973u + uint(pixel.y) * 9277u + push.sample_index * 26699u) | 1u;
    random_word();

    // The camera's ray through a random point of the pixel.
    const vec2 jitter = vec2(random_float(), random_float());
    const vec2 device = (vec2(pixel) + jitter) / vec2(size) * 2.0 - 1.0;
    const mat4 inverse_view_projection = load_matrix(push.constants, push.view_word + GFX_RENDERER_VIEW_INVERSE_VIEW_PROJECTION_0_WORD);
    const vec4 near_point = inverse_view_projection * vec4(device, 1.0, 1.0);
    const vec4 far_point = inverse_view_projection * vec4(device, 0.5, 1.0);
    const vec3 origin = near_point.xyz / near_point.w;
    const vec3 direction = normalize(far_point.xyz / far_point.w - origin);
    const vec3 sample_radiance = trace_path(origin, direction);

    vec4 sum = push.sample_index == 0u ? vec4(0.0) : texelFetch(gfx_sampled_images[nonuniformEXT(push.previous)], pixel, 0);
    sum += vec4(sample_radiance, 1.0);
    imageStore(gfx_storage_images_rgba32f[nonuniformEXT(push.accumulation)], pixel, sum);
    imageStore(gfx_storage_images_rgba16f[nonuniformEXT(push.color)], pixel, vec4(sum.rgb / sum.a, 1.0));
}
