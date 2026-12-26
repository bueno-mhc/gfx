// The probe volumes' passes (render-design.md R10d; DDGI, Majercik et al. 2019): renderer_probes.comp (the software tracer) and
// renderer_probes_rays.comp (ray queries) are its two modules. Mode 0, the rays: one invocation per ray of every probe, its direction
// the probe's ray of a spherical Fibonacci set turned by the volume's rotation of the frame; a hit's radiance toward the probe is its
// surface's diffuse light (every directional light behind a shadow ray — each workgroup lists them first, in slot order —, the
// volumes' irradiance of the last frame: light bounces once more each frame) plus its emission; a miss sees the sky's environment (else the volume's environment radiance). Written: radiance and
// distance (negative, shortened, for a back face; RENDERER_PROBE_MISS for a miss). Mode 1, the update: a workgroup per probe, its
// rays in shared memory; every texel of its irradiance and distance blocks (border texels as the interior texel they mirror) blends
// the cosine-weighted mean radiance or the distance moments into its last value by the volume's hysteresis (none on a volume's first
// frame: its probes start again); the irradiance texels' alpha is the probe's state, not blended: 1 while at most
// RENDERER_PROBE_BACKFACE_FRACTION of this frame's rays met back faces, else 0 (the probe is inside geometry: the interpolation leaves it
// out). Mode 2, the clear: both atlases zeroed (their first frame: every texel the shading or a ray can read is then finite).
#include "gfx/renderer/scene.glsl"
#include "gfx/renderer/shading.glsl"
#include "gfx/renderer/atmosphere.glsl"
#include "gfx/renderer/environment.glsl"
#include "gfx/renderer/tracing.glsl"
#include "gfx/renderer/probes.glsl"
#include "gfx/renderer/hit_shading.glsl"

layout(local_size_x = 64) in;

layout(set = 0, binding = 1, rgba16f) uniform image2D gfx_storage_images_rgba16f[];

#define PROBE_RAYS_MODE 0u
#define PROBE_UPDATE_MODE 1u
#define PROBE_CLEAR_MODE 2u

layout(push_constant) uniform Push
{
    uint constants;
    uint volume_word;      // the volumes' records in the constants
    uint volume_count;     // their slots
    uint probe_count;      // probes in every volume
    uint rays;             // rays a probe traces
    uint ray_buffer;       // storage: four floats a ray (radiance, distance)
    uint mode;
    uint scene;            // TraceSources
    uint pool;
    uint vertices;
    uint indices;
    uint structure;
    uint instances;
    uint materials;
    uint meshes;
    uint lights;
    uint ies_tables;
    uint irradiance;       // sampled: the irradiance atlas (the rays: last frame's); storage: written by the update
    uint distance;         // sampled / storage: the distance atlas
    uint linear_sampler;
    uint environment;      // sampled array: the sky's environment cube (NO_TEXTURE: none)
    uint transmittance;    // sampled (physical skies; 0: none)
    uint light_count;      // the scene's light slots
    uint atmosphere_word;  // the sky's record in the constants (NO_TEXTURE: no sky)
    uint first_probe;      // the update: the first probe of this dispatch
    uint sky_irradiance;   // storage: the sky's irradiance in spherical harmonics (NO_TEXTURE: no sky)
    float origin_height;   // the frame origin's height (meters): a hit's height in the air
} push;

layout(std430, set = 0, binding = 3) buffer RayWords
{
    vec4 values[];
} gfx_probe_rays[];

shared vec4 g_ray_directions[RENDERER_MAXIMUM_PROBE_RAYS];
shared vec4 g_ray_values[RENDERER_MAXIMUM_PROBE_RAYS];
// The rays: the directional lights that shine, in slot order (at most RENDERER_CLUSTER_WORDS − 1, as a cluster's list).
shared uint g_directional[RENDERER_CLUSTER_WORDS];
shared uint g_directional_count;
shared uint g_directional_flags[64];

// Lists the directional lights that shine into g_directional (every invocation of the workgroup calls it).
void list_directional_lights()
{
    const uint lane = gl_LocalInvocationIndex;
    if (lane == 0u)
    {
        g_directional_count = 0u;
    }
    for (uint first = 0u; first < push.light_count; first += 64u)
    {
        const uint slot = first + lane;
        bool take = false;
        if (slot < push.light_count)
        {
            const GfxRendererLight light = load_light(push.lights, slot);
            take = light.kind == LIGHT_KIND_DIRECTIONAL && max(max(light.intensity.x, light.intensity.y), light.intensity.z) > 0.0;
        }
        g_directional_flags[lane] = take ? 1u : 0u;
        barrier();
        if (lane == 0u)
        {
            for (uint other = 0u; other < 64u && g_directional_count < RENDERER_CLUSTER_WORDS - 1u; ++other)
            {
                if (g_directional_flags[other] != 0u)
                {
                    g_directional[g_directional_count] = first + other;
                    ++g_directional_count;
                }
            }
        }
        barrier();
    }
}

// The volume holding probe `probe` (its slot), and the probe's grid coordinates.
uint probe_volume(uint probe, out GfxRendererProbeVolume volume, out uvec3 coordinates)
{
    for (uint slot = 0u; slot < push.volume_count; ++slot)
    {
        volume = gfx_load_renderer_probe_volume(push.constants, push.volume_word + slot * RENDERER_PROBE_VOLUME_WORDS);
        const uint count = volume.count_x * volume.count_y * volume.count_z;
        if ((volume.flags & GPU_PROBE_VOLUME_LIVE) != 0u && probe >= volume.first_probe && probe < volume.first_probe + count)
        {
            const uint local = probe - volume.first_probe;
            coordinates = uvec3(local % volume.count_x, (local / volume.count_x) % volume.count_y, local / (volume.count_x * volume.count_y));
            return slot;
        }
    }
    return 0xFFFFFFFFu;
}

// Ray `index` of `count` of a probe: the spherical Fibonacci set, turned by unit quaternion `rotation` (x, y, z, w).
vec3 probe_ray_direction(uint index, uint count, vec4 rotation)
{
    const float golden = 0.6180339887498949; // the golden ratio − 1
    const float phi = 2.0 * RENDERER_PI * fract(float(index) * golden);
    const float cos_theta = 1.0 - (2.0 * float(index) + 1.0) / float(count);
    const float sin_theta = sqrt(clamp(1.0 - cos_theta * cos_theta, 0.0, 1.0));
    const vec3 direction = vec3(cos(phi) * sin_theta, sin(phi) * sin_theta, cos_theta);
    const vec3 t = 2.0 * cross(rotation.xyz, direction);
    return direction + rotation.w * t + cross(rotation.xyz, t);
}

// The scale of the sky's environment lighting surfaces (1 without a sky).
float environment_intensity()
{
    return push.atmosphere_word != NO_TEXTURE ? gfx_load_renderer_atmosphere(push.constants, push.atmosphere_word).environment_intensity : 1.0;
}

// The radiance a ray missing every instance sees along `direction`.
vec3 probe_miss(GfxRendererProbeVolume volume, vec3 direction)
{
    if (push.environment != NO_TEXTURE)
    {
        return cube_sample(push.environment, 0u, RENDERER_ENVIRONMENT_SIZE, RENDERER_SPECULAR_LEVELS, direction, 0.0) * environment_intensity();
    }
    return volume.environment;
}

// The environment's irradiance (E / π) on a surface of normal `normal` where no volume covers it.
vec3 probe_miss_irradiance(GfxRendererProbeVolume volume, vec3 normal)
{
    if (push.sky_irradiance != NO_TEXTURE)
    {
        return max(harmonics_irradiance(push.sky_irradiance, 0u, normal), vec3(0.0)) / RENDERER_PI * environment_intensity();
    }
    return volume.environment;
}

void trace_probe_ray(uint ray_index)
{
    const uint probe = ray_index / push.rays;
    const uint ray = ray_index % push.rays;
    if (probe >= push.probe_count)
    {
        return;
    }
    GfxRendererProbeVolume volume;
    uvec3 coordinates;
    if (probe_volume(probe, volume, coordinates) == 0xFFFFFFFFu)
    {
        gfx_probe_rays[nonuniformEXT(push.ray_buffer)].values[ray_index] = vec4(0.0, 0.0, 0.0, RENDERER_PROBE_MISS);
        return;
    }
    const vec3 origin = probe_position(volume, coordinates);
    const vec3 direction = probe_ray_direction(ray, push.rays, volume.rotation);
    TraceHit hit;
    vec4 value;
    if (!trace_closest(origin, direction, 0.0, RENDERER_PROBE_MISS, RENDERER_TRACE_MASK_ALL, hit))
    {
        value = vec4(probe_miss(volume, direction), RENDERER_PROBE_MISS);
    }
    else if (!hit.front && !hit_two_sided(hit, push.instances, push.materials))
    {
        value = vec4(0.0, 0.0, 0.0, -0.2 * hit.t); // a back face: the probe sees the inside of a closed object
    }
    else
    {
        const HitSurface surface = hit_surface(hit, origin, direction, push.instances, push.materials, push.meshes, push.vertices, push.indices);
        vec3 radiance = surface.emissive;
        if (!surface.unlit)
        {
            // Diffuse only: the directional lights, and last frame's irradiance of the volumes at the hit (the environment's where
            // they do not cover it, or on their first frame).
            const vec3 albedo = surface.base_color * (1.0 - surface.metallic);
            float coverage = 0.0;
            const vec3 indirect = probe_volumes_irradiance(push.constants, push.volume_word, push.volume_count, push.irradiance, push.distance,
                                                           push.linear_sampler, surface.position, surface.normal, -direction, true, coverage);
            vec3 direct = vec3(0.0);
            for (uint light = 0u; light < g_directional_count; ++light)
            {
                direct += hit_directional_irradiance(surface, g_directional[light], push.constants, push.atmosphere_word, push.lights, push.transmittance,
                                                     push.origin_height);
            }
            radiance += albedo * (direct + indirect + (1.0 - coverage) * probe_miss_irradiance(volume, surface.normal));
        }
        else
        {
            radiance += surface.base_color; // unlit: its color and its emission, as the shading draws it
        }
        value = vec4(radiance, hit.t);
    }
    gfx_probe_rays[nonuniformEXT(push.ray_buffer)].values[ray_index] = value;
}

void update_probe()
{
    const uint probe = push.first_probe + gl_WorkGroupID.x;
    GfxRendererProbeVolume volume;
    uvec3 coordinates;
    if (probe_volume(probe, volume, coordinates) == 0xFFFFFFFFu)
    {
        return;
    }
    // The probe's rays, shared.
    for (uint ray = gl_LocalInvocationID.x; ray < push.rays; ray += 64u)
    {
        g_ray_directions[ray] = vec4(probe_ray_direction(ray, push.rays, volume.rotation), 0.0);
        g_ray_values[ray] = gfx_probe_rays[nonuniformEXT(push.ray_buffer)].values[probe * push.rays + ray];
    }
    barrier();
    // Classification: a probe whose rays meet back faces too often is inside geometry.
    uint backfaces = 0u;
    for (uint ray = 0u; ray < push.rays; ++ray)
    {
        backfaces += g_ray_values[ray].w < 0.0 ? 1u : 0u;
    }
    const float state = float(backfaces) > RENDERER_PROBE_BACKFACE_FRACTION * float(push.rays) ? 0.0 : 1.0;
    const float maximum_distance = volume.maximum_distance;
    const uint irradiance_interior = RENDERER_PROBE_IRRADIANCE_TEXELS - 2u;
    const uint distance_interior = RENDERER_PROBE_DISTANCE_TEXELS - 2u;
    const uint irradiance_texels = RENDERER_PROBE_IRRADIANCE_TEXELS * RENDERER_PROBE_IRRADIANCE_TEXELS;
    const uint texels = irradiance_texels + RENDERER_PROBE_DISTANCE_TEXELS * RENDERER_PROBE_DISTANCE_TEXELS;
    for (uint index = gl_LocalInvocationID.x; index < texels; index += 64u)
    {
        const bool irradiance = index < irradiance_texels;
        const uint block = irradiance ? RENDERER_PROBE_IRRADIANCE_TEXELS : RENDERER_PROBE_DISTANCE_TEXELS;
        const uint local = irradiance ? index : index - irradiance_texels;
        const uvec2 texel = uvec2(local % block, local / block);
        const uint interior = irradiance ? irradiance_interior : distance_interior;
        const vec3 direction = probe_texel_direction(probe_border_source(texel, interior), interior);
        const ivec2 place = ivec2(probe_block(probe, block) + texel);
        vec4 sum = vec4(0.0);
        float total = 0.0;
        for (uint ray = 0u; ray < push.rays; ++ray)
        {
            const float cosine = max(dot(direction, g_ray_directions[ray].xyz), 0.0);
            const vec4 value = g_ray_values[ray];
            if (irradiance)
            {
                if (value.w < 0.0)
                {
                    continue; // a back face: no light
                }
                sum.rgb += cosine * value.rgb;
                total += cosine;
            }
            else
            {
                const float weight = pow(cosine, RENDERER_PROBE_DISTANCE_EXPONENT);
                const float distance = min(abs(value.w), maximum_distance);
                sum.xy += weight * vec2(distance, distance * distance);
                total += weight;
            }
        }
        // A volume's first frame takes the fresh value alone (its texels' last values may be another volume's).
        const bool keeps = volume.hysteresis > 0.0;
        if (irradiance)
        {
            const vec3 last = keeps ? imageLoad(gfx_storage_images_rgba16f[nonuniformEXT(push.irradiance)], place).rgb : vec3(0.0);
            const vec3 fresh = total > 0.0 ? sum.rgb / total : last;
            imageStore(gfx_storage_images_rgba16f[nonuniformEXT(push.irradiance)], place, vec4(keeps ? mix(fresh, last, volume.hysteresis) : fresh, state));
        }
        else
        {
            const vec2 last = keeps ? imageLoad(gfx_storage_images_rgba16f[nonuniformEXT(push.distance)], place).rg : vec2(0.0);
            const vec2 fresh = total > 0.0 ? sum.xy / total : last;
            imageStore(gfx_storage_images_rgba16f[nonuniformEXT(push.distance)], place, vec4(keeps ? mix(fresh, last, volume.hysteresis) : fresh, 0.0, 0.0));
        }
    }
}

void main()
{
    g_trace.scene = push.scene;
    g_trace.pool = push.pool;
    g_trace.vertices = push.vertices;
    g_trace.indices = push.indices;
    g_trace.structure = push.structure;
    // The rays and the clear number their invocations row after row (rows of at most 65 535 workgroups).
    const uint linear = gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * gl_WorkGroupSize.x;
    const uint mode = push.mode;
    if (mode == PROBE_RAYS_MODE)
    {
        list_directional_lights();
        trace_probe_ray(linear);
    }
    else if (mode == PROBE_UPDATE_MODE)
    {
        update_probe();
    }
    else
    {
        // The clear: a texel of the distance atlas per invocation (the irradiance atlas is a quarter of it).
        const ivec2 distance_size = imageSize(gfx_storage_images_rgba16f[nonuniformEXT(push.distance)]);
        const uint index = linear;
        const ivec2 texel = ivec2(int(index % uint(distance_size.x)), int(index / uint(distance_size.x)));
        if (texel.y < distance_size.y)
        {
            imageStore(gfx_storage_images_rgba16f[nonuniformEXT(push.distance)], texel, vec4(0.0));
        }
        const ivec2 irradiance_size = imageSize(gfx_storage_images_rgba16f[nonuniformEXT(push.irradiance)]);
        if (texel.x < irradiance_size.x && texel.y < irradiance_size.y)
        {
            imageStore(gfx_storage_images_rgba16f[nonuniformEXT(push.irradiance)], texel, vec4(0.0));
        }
    }
}
