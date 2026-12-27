// The shading of one shading model (a specialization constant: one pipeline per model, no divergent branch on it), dispatched
// indirectly over the tiles the resolve classified as using it: each workgroup one tile, each invocation one of its pixels, those of
// other models left alone. STANDARD: the environment (with a sky: the irradiance in spherical harmonics × the diffuse color, and
// the reflection probes' then the sky's prefiltered radiance × the specular albedo, occluded; without: the view's uniform ambient ×
// the directional albedo), every light of the pixel's cluster and every directional light (the sky's sun dimmed by the air above
// the point), and the emission. UNLIT: the base color and the emission. Both then seen through the air (aerial perspective).
// BACKGROUND: the sky (the sky-view table and the sun's disk, or the constant environment), else the view's background. The
// shadowed light's term is multiplied by its visibility: the cascade whose sphere holds the point (fading into the next) — or the
// virtual shadow map's level whose texels match the pixel's footprint, read through its page table (a coarser level where a page
// has no physical page) —, a grid of hardware comparisons over the filter's radius, and a contact shadow marched toward the light
// through the view's depth. Screen-space ambient occlusion multiplies the materials' occlusion; screen-space reflections replace the
// environment's specular radiance (or the ambient light's) by their confidence. The SHADING_MODEL, LIGHT_COUNT, environment, shadow,
// ambient occlusion and reflections debug views are written here too. EXTENDED (renderer_shade_extended.comp, RENDERER_EXTENDED_SHADING;
// render-design.md R12b): STANDARD's terms with the extended lobes — the base under the sheen's albedo scaling and the coat's
// attenuation, the sheen lit by the irradiance, the coat's own reflection of the environment, an anisotropic lobe reflecting along
// its bent normal — from the G-buffer's material extensions.
#include "gfx/renderer/scene.glsl"
#include "gfx/renderer/shading.glsl"
#include "gfx/renderer/atmosphere.glsl"
#include "gfx/renderer/environment.glsl"
#include "gfx/renderer/virtual_shadows.glsl"
#include "gfx/renderer/probes.glsl"

layout(local_size_x = 8, local_size_y = 8) in;
layout(constant_id = 0) const uint SHADING_MODEL = 0u;
layout(constant_id = 1) const uint ATMOSPHERE_WORD = 0u; // the sky's record in the constants
layout(constant_id = 2) const uint PROBE_WORD = 0u;      // the reflection probes' records in the constants
layout(constant_id = 3) const uint SHADOW_WORD = 0u;     // the shadows' record in the constants (its cascades follow it)
layout(constant_id = 4) const uint PROBE_VOLUME_WORD = 0u;  // the probe volumes' records in the constants (render-design.md R10d)
layout(constant_id = 5) const uint PROBE_VOLUME_SLOTS = 1u; // their slots
layout(constant_id = 6) const uint PROBE_SAMPLER = 0u;      // the renderer's linear sampler (the probe atlases)
layout(constant_id = 7) const uint SHADOW_SAMPLER = 0u;     // a comparison sampler (GREATER_OR_EQUAL: 1 where the point is at least as near the light)
layout(constant_id = 8) const uint IES_TABLES = 0u;         // the photometric tables (storage; the renderer's buffer: its index never changes)
layout(constant_id = 9) const uint INSTANCES = 0u;          // the instance records (storage; likewise)

layout(set = 0, binding = 1, rgba16f) uniform image2D gfx_storage_images_rgba16f[];
layout(set = 0, binding = 0) uniform texture3D gfx_sampled_volumes[];

layout(push_constant) uniform Push
{
    uint constants;
    uint view_word;
    uint materials;
    uint lights;
    uint clusters;
    uint tiles;
    uint visibility;  // sampled (unsigned)
    uint depth;       // sampled
    uint normal;      // sampled
    uint base_color;  // sampled
    uint emissive;    // sampled
    uint specular;    // sampled
    uint dfg;         // sampled
    uint color;       // storage rgba16f
    uint tile_count;
    uint transmittance;       // sampled (physical skies)
    uint sky_view;            // sampled (physical skies)
    uint aerial_perspective;  // sampled volume (aerial perspective)
    uint irradiance;          // storage: RENDERER_IRRADIANCE_WORDS words (skies)
    uint environment;         // sampled array: the sky's prefiltered cube (skies)
    uint probes;              // sampled array: the probes' prefiltered cubes
    uint shadow_map;          // sampled array: a depth layer per cascade (cascades); sampled: the physical pool (virtual)
    uint virtual_pages;       // the virtual shadow map's page table (virtual)
    uint candidates;          // the selection's clusters of virtualized geometry (valid when some were drawn)
    uint ambient_occlusion;   // sampled r32f: screen-space ambient occlusion (NO_TEXTURE: none)
    uint reflections;         // sampled rgba16f: screen-space or ray-traced reflections' radiance and confidence (NO_TEXTURE: none)
    uint shadow_rays;         // sampled r32f: the shadowed light's ray-traced visibility (NO_TEXTURE: its maps)
    uint probe_irradiance;    // sampled: the probe volumes' irradiance atlas (NO_TEXTURE: no volumes)
    uint probe_distance;      // sampled: their distance atlas
    uint extension;           // sampled (unsigned): the material extensions (EXTENDED; NO_TEXTURE: none)
    uint transmission;        // sampled: a layer's transmission and thickness at transmissive pixels (NO_TEXTURE: none)
    uint transmission_levels; // sampled: the opaque picture's levels, seen through transmissive surfaces (NO_TEXTURE: none)
} push;

// The screen-space ambient occlusion at `pixel` (1: none).
float screen_occlusion(uvec2 pixel)
{
    return push.ambient_occlusion == NO_TEXTURE ? 1.0 : texelFetch(gfx_sampled_images[nonuniformEXT(push.ambient_occlusion)], ivec2(pixel), 0).r;
}

// The screen-space reflection at `pixel`: radiance and confidence (0: none).
vec4 screen_reflection(uvec2 pixel)
{
    return push.reflections == NO_TEXTURE ? vec4(0.0) : texelFetch(gfx_sampled_images[nonuniformEXT(push.reflections)], ivec2(pixel), 0);
}

#define CLUSTER_COUNT (RENDERER_CLUSTER_COLUMNS * RENDERER_CLUSTER_ROWS * RENDERER_CLUSTER_SLICES)

uint view_uint(uint word)
{
    return load_word(push.constants, push.view_word + word);
}

vec3 view_vector3(uint word)
{
    return load_vector3(push.constants, push.view_word + word);
}

// The material and the instance of the pixel pixel_model() looked at last (their slots).
uint g_material = 0u;
uint g_instance = 0u;

// The shading model of pixel `pixel`: background where the visibility buffer holds nothing, else its material's.
uint pixel_model(uvec2 pixel)
{
    uint instance = texelFetch(gfx_sampled_uimages[nonuniformEXT(push.visibility)], ivec2(pixel), 0).x;
    if (instance == 0u)
    {
        return SHADING_MODEL_BACKGROUND;
    }
    if ((instance & RENDERER_VISIBILITY_GEOMETRY_BIT) != 0u)
    {
        instance = load_word(push.candidates, RENDERER_CANDIDATE_HEADER_WORDS + ((instance & ~RENDERER_VISIBILITY_GEOMETRY_BIT) - 1u) * GFX_RENDERER_GEOMETRY_CLUSTER_WORDS +
                                                  GFX_RENDERER_GEOMETRY_CLUSTER_INSTANCE_WORD) + 1u;
    }
    const uint material = load_word(INSTANCES, (instance - 1u) * GFX_RENDERER_INSTANCE_WORDS + GFX_RENDERER_INSTANCE_MATERIAL_WORD);
    g_material = material;
    g_instance = instance - 1u;
    return material_shading_model(push.materials, material);
}

// The pixel's point, from its depth and the inverse view-projection (relative to the frame's origin).
vec3 pixel_position(uvec2 pixel, uvec2 size)
{
    const float depth = texelFetch(gfx_sampled_images[nonuniformEXT(push.depth)], ivec2(pixel), 0).r;
    const vec2 device = (vec2(pixel) + 0.5) / vec2(size) * 2.0 - 1.0;
    const mat4 inverse_view_projection = load_matrix(push.constants, push.view_word + GFX_RENDERER_VIEW_INVERSE_VIEW_PROJECTION_0_WORD);
    const vec4 point = inverse_view_projection * vec4(device, depth, 1.0);
    return point.xyz / point.w;
}

// The word where the cluster list of the pixel at `position` starts.
uint pixel_cluster(uvec2 pixel, uvec2 size, vec3 position)
{
    const vec3 camera = view_vector3(GFX_RENDERER_VIEW_CAMERA_POSITION_WORD);
    const vec3 forward = view_vector3(GFX_RENDERER_VIEW_CAMERA_FORWARD_WORD);
    const float cluster_near = load_float(push.constants, push.view_word + GFX_RENDERER_VIEW_CLUSTER_NEAR_WORD);
    const float cluster_scale = load_float(push.constants, push.view_word + GFX_RENDERER_VIEW_CLUSTER_SCALE_WORD);
    return cluster_index(pixel, size, view_depth(position - camera, forward), cluster_near, cluster_scale) * RENDERER_CLUSTER_WORDS;
}

bool has_sky()
{
    return (view_uint(GFX_RENDERER_VIEW_FLAGS_WORD) & GPU_VIEW_SKY) != 0u;
}

// The view's camera from the planet's center (km), kept above the ground.
vec3 planet_camera(GfxRendererAtmosphere atmosphere)
{
    const vec3 camera = view_vector3(GFX_RENDERER_VIEW_PLANET_CAMERA_WORD);
    const float radius = length(camera);
    const float lowest = atmosphere.bottom_radius + 0.001;
    return radius < lowest ? camera * (lowest / max(radius, 1.0e-6)) : camera;
}

// No cascade (shadow_visibility's cascade beyond the cascades).
#define NO_CASCADE 0xFFFFFFFFu

// What choosing a cascade needs of its record (the matrix is loaded for the cascade read only).
struct CascadeSphere
{
    vec3 center;
    float radius;
    float texel_size;
};

uint cascade_word(uint cascade)
{
    return SHADOW_WORD + RENDERER_SHADOW_WORDS + cascade * RENDERER_SHADOW_CASCADE_WORDS;
}

CascadeSphere load_cascade_sphere(uint cascade)
{
    const uint word = cascade_word(cascade);
    return CascadeSphere(load_vector3(push.constants, word + GFX_RENDERER_SHADOW_CASCADE_CENTER_WORD),
                         load_float(push.constants, word + GFX_RENDERER_SHADOW_CASCADE_RADIUS_WORD),
                         load_float(push.constants, word + GFX_RENDERER_SHADOW_CASCADE_TEXEL_SIZE_WORD));
}

// The room a cascade has for a point it is read for: its radius less the filter, a bilinear texel and a half for the
// rasterization, and the biases.
float cascade_room(GfxRendererShadow shadow, CascadeSphere sphere)
{
    return sphere.radius - (shadow.filter_radius + 1.5 + shadow.normal_bias + shadow.depth_bias) * sphere.texel_size;
}

// The share of the light reaching `position` (normal `normal`) through cascade `cascade`: the point moved along its normal and toward
// the light by the biases (texels of the cascade), compared with the cascade's depth at a grid of RENDERER_SHADOW_FILTER_TAPS² taps
// spanning the filter's radius, each a hardware bilinear comparison.
float cascade_visibility(GfxRendererShadow shadow, CascadeSphere sphere, uint cascade, vec3 position, vec3 normal)
{
    const vec3 biased = position + normal * (shadow.normal_bias * sphere.texel_size) + shadow.light_direction * (shadow.depth_bias * sphere.texel_size);
    const mat4 view_projection = load_matrix(push.constants, cascade_word(cascade) + GFX_RENDERER_SHADOW_CASCADE_VIEW_PROJECTION_0_WORD);
    const vec4 clip = view_projection * vec4(biased, 1.0);
    const vec2 uv = clip.xy * 0.5 + 0.5;
    const float texel = 1.0 / float(shadow.resolution);
    const uint taps = shadow.filter_radius > 0.0 ? RENDERER_SHADOW_FILTER_TAPS : 1u;
    const float spacing = taps > 1u ? 2.0 * shadow.filter_radius / float(taps - 1u) : 0.0;
    const vec2 first = uv - shadow.filter_radius * float(taps > 1u) * texel;
    float lit = 0.0;
    for (uint y = 0u; y < taps; ++y)
    {
        for (uint x = 0u; x < taps; ++x)
        {
            lit += texture(sampler2DArrayShadow(gfx_sampled_image_arrays[nonuniformEXT(push.shadow_map)], gfx_samplers[nonuniformEXT(SHADOW_SAMPLER)]),
                           vec4(first + vec2(float(x), float(y)) * (spacing * texel), float(cascade), clip.z));
        }
    }
    return lit / float(taps * taps);
}

// The share of the shadowed light reaching `position` from its shadow maps, and the cascade read (NO_CASCADE: none holds the point,
// lit). A point is read from the first cascade whose sphere holds it with room for the filter and the biases; within the outer
// cascade_blend share of that room it fades into the next cascade (into light after the last).
float shadow_visibility(GfxRendererShadow shadow, vec3 position, vec3 normal, out uint cascade_read)
{
    cascade_read = NO_CASCADE;
    for (uint cascade = 0u; cascade < shadow.cascades; ++cascade)
    {
        const CascadeSphere sphere = load_cascade_sphere(cascade);
        const float room = cascade_room(shadow, sphere);
        const float distance_to_center = distance(position, sphere.center);
        if (distance_to_center >= room)
        {
            continue;
        }
        cascade_read = cascade;
        float visibility = cascade_visibility(shadow, sphere, cascade, position, normal);
        const float fade_start = room * (1.0 - shadow.cascade_blend);
        if (shadow.cascade_blend > 0.0 && distance_to_center > fade_start)
        {
            float next = 1.0;
            if (cascade + 1u < shadow.cascades)
            {
                const CascadeSphere following = load_cascade_sphere(cascade + 1u);
                next = distance(position, following.center) < cascade_room(shadow, following) ? cascade_visibility(shadow, following, cascade + 1u, position, normal)
                                                                                                : visibility;
            }
            visibility = mix(visibility, next, (distance_to_center - fade_start) / (room - fade_start));
        }
        return visibility;
    }
    return 1.0;
}

// The virtual shadow map page holding tap `tap` (a virtual texel of level `level`), and the pool coordinates of that tap clamped half
// a texel inside the page (a bilinear comparison stays in it); false when the page has no physical page.
bool virtual_tap(GfxRendererVirtualShadowLevel level, uint level_index, vec2 tap, out vec2 pool_coordinates, out uint flags)
{
    const ivec2 page = ivec2(floor(tap / float(RENDERER_VIRTUAL_PAGE_TEXELS)));
    flags = load_word(push.virtual_pages, virtual_entry(level, level_index, page) * RENDERER_VIRTUAL_PAGE_WORDS);
    if ((flags & GPU_VIRTUAL_PAGE_MAPPED) == 0u)
    {
        pool_coordinates = vec2(0.0);
        return false;
    }
    const uint physical = flags & GPU_VIRTUAL_PAGE_PHYSICAL_MASK;
    const vec2 corner = vec2(float(physical % RENDERER_VIRTUAL_POOL_PAGES_ACROSS), float(physical / RENDERER_VIRTUAL_POOL_PAGES_ACROSS)) *
                        float(RENDERER_VIRTUAL_PAGE_TEXELS);
    const vec2 local = clamp(tap - vec2(page) * float(RENDERER_VIRTUAL_PAGE_TEXELS), vec2(0.5), vec2(float(RENDERER_VIRTUAL_PAGE_TEXELS) - 0.5));
    pool_coordinates = (corner + local) / float(VIRTUAL_POOL_TEXELS);
    return true;
}

// The share of the light reaching `position` (normal `normal`) through virtual shadow map level `level_index`: the point moved by
// the biases (texels of the level), compared at the cascades' grid of taps, each read through the page table; negative when a tap's
// page has no physical page.
float virtual_level_visibility(GfxRendererShadow shadow, GfxRendererVirtualShadow virtual_shadow, uint level_index, vec3 position, vec3 normal)
{
    const GfxRendererVirtualShadowLevel level = load_virtual_level(push.constants, SHADOW_WORD, level_index);
    const vec3 biased = virtual_biased(shadow, level, position, normal);
    const vec2 texel = virtual_texel(virtual_shadow, level, biased);
    const float depth = virtual_depth(shadow.light_direction, level, biased);
    const uint taps = shadow.filter_radius > 0.0 ? RENDERER_SHADOW_FILTER_TAPS : 1u;
    const float spacing = taps > 1u ? 2.0 * shadow.filter_radius / float(taps - 1u) : 0.0;
    const vec2 first = texel - shadow.filter_radius * float(taps > 1u);
    float lit = 0.0;
    for (uint y = 0u; y < taps; ++y)
    {
        for (uint x = 0u; x < taps; ++x)
        {
            vec2 coordinates;
            uint flags;
            if (!virtual_tap(level, level_index, first + vec2(float(x), float(y)) * spacing, coordinates, flags))
            {
                return -1.0;
            }
            lit += texture(sampler2DShadow(gfx_sampled_images[nonuniformEXT(push.shadow_map)], gfx_samplers[nonuniformEXT(SHADOW_SAMPLER)]),
                           vec3(coordinates, depth));
        }
    }
    return lit / float(taps * taps);
}

// The level of the virtual shadow map pixel `pixel` (its point `position`) reads, as renderer_virtual_mark.comp found it.
uint virtual_pixel_level(GfxRendererShadow shadow, GfxRendererVirtualShadow virtual_shadow, uvec2 pixel, uvec2 size, vec3 position)
{
    const float depth = texelFetch(gfx_sampled_images[nonuniformEXT(push.depth)], ivec2(pixel), 0).r;
    const mat4 inverse_view_projection = load_matrix(push.constants, push.view_word + GFX_RENDERER_VIEW_INVERSE_VIEW_PROJECTION_0_WORD);
    const float footprint = virtual_footprint(inverse_view_projection, pixel, size, depth, position);
    return virtual_level(push.constants, SHADOW_WORD, virtual_shadow, position, footprint, virtual_margin(shadow));
}

// The share of the shadowed light reaching pixel `pixel` from the virtual shadow map, and the level read (NO_CASCADE: none, lit):
// the pixel's level, else the first coarser one whose taps all have physical pages.
float virtual_visibility(GfxRendererShadow shadow, uvec2 pixel, uvec2 size, vec3 position, vec3 normal, out uint level_read)
{
    level_read = NO_CASCADE;
    const GfxRendererVirtualShadow virtual_shadow = load_virtual_shadow(push.constants, SHADOW_WORD);
    const uint level = virtual_pixel_level(shadow, virtual_shadow, pixel, size, position);
    if (level == NO_VIRTUAL_LEVEL)
    {
        return 1.0;
    }
    for (uint index = level; index < virtual_shadow.levels; ++index)
    {
        const float visibility = virtual_level_visibility(shadow, virtual_shadow, index, position, normal);
        if (visibility >= 0.0)
        {
            level_read = index;
            return visibility;
        }
    }
    return 1.0;
}

// The view depth of the point a depth buffer texel holds, from its normalized device coordinates (x, y, depth, 1) v: the inverse
// view-projection M folded with the camera's axis once, depth = (a · v) / (b · v) − c (a_j = forward · M_j.xyz, b_j = M_j.w).
struct DepthReconstruction
{
    vec4 numerator;
    vec4 denominator;
    float camera_depth;
};

DepthReconstruction depth_reconstruction(vec3 camera, vec3 forward)
{
    const mat4 inverse_view_projection = load_matrix(push.constants, push.view_word + GFX_RENDERER_VIEW_INVERSE_VIEW_PROJECTION_0_WORD);
    vec4 numerator;
    vec4 denominator;
    for (int column = 0; column < 4; ++column)
    {
        numerator[column] = dot(forward, inverse_view_projection[column].xyz);
        denominator[column] = inverse_view_projection[column].w;
    }
    return DepthReconstruction(numerator, denominator, dot(camera, forward));
}

// The view depth at the visibility buffer's pixel `texel` (the surface nearest the camera there; the background: very far).
float surface_view_depth(DepthReconstruction reconstruction, ivec2 texel, uvec2 size)
{
    const float depth = texelFetch(gfx_sampled_images[nonuniformEXT(push.depth)], texel, 0).r;
    if (depth <= 0.0)
    {
        return 1.0e30;
    }
    const vec4 device = vec4((vec2(texel) + 0.5) / vec2(size) * 2.0 - 1.0, depth, 1.0);
    return dot(reconstruction.numerator, device) / dot(reconstruction.denominator, device) - reconstruction.camera_depth;
}

// The change of the view depth across one pixel at `pixel` (the smaller of the differences with each axis's two neighbors, a depth
// edge on one side left out — on the image's edge, the one neighbor —; the two axes summed): how far behind its pixel's surface a
// point drawn into that pixel may lie.
float pixel_depth_slope(DepthReconstruction reconstruction, uvec2 pixel, uvec2 size, float center)
{
    const ivec2 here = ivec2(pixel);
    const ivec2 last = ivec2(size) - 1;
    const float left = surface_view_depth(reconstruction, ivec2(max(here.x - 1, 0), here.y), size);
    const float right = surface_view_depth(reconstruction, ivec2(min(here.x + 1, last.x), here.y), size);
    const float up = surface_view_depth(reconstruction, ivec2(here.x, max(here.y - 1, 0)), size);
    const float down = surface_view_depth(reconstruction, ivec2(here.x, min(here.y + 1, last.y)), size);
    // A neighbor beyond the image's edge (clamped onto the pixel itself) does not count.
    const float across = min(here.x > 0 ? abs(center - left) : 1.0e30, here.x < last.x ? abs(right - center) : 1.0e30);
    const float along = min(here.y > 0 ? abs(center - up) : 1.0e30, here.y < last.y ? abs(down - center) : 1.0e30);
    return across + along;
}

// The contact shadow at pixel `pixel` (its point `position`): 0 when the ray toward the light, marched over contact_length in
// RENDERER_CONTACT_SHADOW_STEPS steps through the view's depth, passes behind a surface by more than the pixel's depth slope (a
// marched point read at its pixel's center: at grazing angles a pixel spans meters of ground) and less than that plus
// RENDERER_CONTACT_SHADOW_THICKNESS steps; else 1.
float contact_visibility(GfxRendererShadow shadow, uvec2 pixel, uvec2 size, vec3 position)
{
    const mat4 view_projection = load_matrix(push.constants, push.view_word + GFX_RENDERER_VIEW_VIEW_PROJECTION_0_WORD);
    const vec3 camera = view_vector3(GFX_RENDERER_VIEW_CAMERA_POSITION_WORD);
    const vec3 forward = view_vector3(GFX_RENDERER_VIEW_CAMERA_FORWARD_WORD);
    const DepthReconstruction reconstruction = depth_reconstruction(camera, forward);
    const float step_length = shadow.contact_length / float(RENDERER_CONTACT_SHADOW_STEPS);
    const float tolerance = pixel_depth_slope(reconstruction, pixel, size, dot(position - camera, forward));
    // The march in clip space: a point along the ray is a linear combination of the start's and the step's clip coordinates.
    const vec4 start_clip = view_projection * vec4(position, 1.0);
    const vec4 step_clip = view_projection * vec4(shadow.light_direction * step_length, 0.0);
    const float start_depth = dot(position - camera, forward);
    const float step_depth = dot(shadow.light_direction, forward) * step_length;
    for (uint step_index = 1u; step_index <= RENDERER_CONTACT_SHADOW_STEPS; ++step_index)
    {
        const vec4 clip = start_clip + step_clip * float(step_index);
        if (clip.w <= 0.0)
        {
            break;
        }
        const vec2 device = clip.xy / clip.w;
        if (abs(device.x) >= 1.0 || abs(device.y) >= 1.0)
        {
            break;
        }
        const ivec2 texel = ivec2((device * 0.5 + 0.5) * vec2(size));
        const float behind = start_depth + step_depth * float(step_index) - surface_view_depth(reconstruction, texel, size);
        if (behind > tolerance && behind < tolerance + RENDERER_CONTACT_SHADOW_THICKNESS * step_length)
        {
            return 0.0;
        }
    }
    return 1.0;
}

// The share of the shadowed light reaching pixel `pixel` (position, normal): its ray-traced visibility, else its shadow maps'
// visibility times its contact shadow.
float light_visibility(GfxRendererShadow shadow, uvec2 pixel, uvec2 size, vec3 position, vec3 normal, out uint cascade_read)
{
    if (push.shadow_rays != NO_TEXTURE)
    {
        cascade_read = NO_CASCADE;
        return texelFetch(gfx_sampled_images[nonuniformEXT(push.shadow_rays)], ivec2(pixel), 0).r;
    }
    float visibility = (shadow.flags & GPU_SHADOW_VIRTUAL) != 0u ? virtual_visibility(shadow, pixel, size, position, normal, cascade_read)
                                                                 : shadow_visibility(shadow, position, normal, cascade_read);
    if ((shadow.flags & GPU_SHADOW_CONTACT) != 0u && visibility > 0.0 && shadow.contact_length > 0.0)
    {
        visibility *= contact_visibility(shadow, pixel, size, position);
    }
    return visibility;
}

// The transmittance of the air from planet position `position` toward the sun (0 where the planet hides it).
vec3 sun_transmittance(GfxRendererAtmosphere atmosphere, vec3 position)
{
    const float radius = max(length(position), atmosphere.bottom_radius);
    const float mu = dot(position, atmosphere.sun_direction) / length(position);
    return atmosphere_meets_ground(atmosphere, radius, mu) ? vec3(0.0) : atmosphere_transmittance(atmosphere, push.transmittance, radius, mu);
}

// The aerial perspective at pixel `pixel` and view depth `depth` (km): the air's light per unit of sun illuminance (rgb) and the
// mean transmittance (a); bilinear across froxels, linear between slices (none at depth 0).
vec4 aerial_perspective_at(uvec2 pixel, uvec2 size, float depth)
{
    const vec2 position = (vec2(pixel) + 0.5) / vec2(size) * float(RENDERER_AERIAL_PERSPECTIVE_SIZE) - 0.5;
    const vec2 lower = floor(position);
    const vec2 fraction = position - lower;
    const int last = int(RENDERER_AERIAL_PERSPECTIVE_SIZE) - 1;
    const ivec2 first = clamp(ivec2(lower), ivec2(0), ivec2(last));
    const ivec2 second = clamp(ivec2(lower) + 1, ivec2(0), ivec2(last));
    const float slice = sqrt(max(depth, 0.0) / RENDERER_AERIAL_PERSPECTIVE_DEPTH) * float(RENDERER_AERIAL_PERSPECTIVE_SLICES) - 1.0;
    const float clamped = min(slice, float(RENDERER_AERIAL_PERSPECTIVE_SLICES - 1u));
    const int lower_slice = int(floor(clamped));
    const float slice_fraction = clamped - float(lower_slice);
    vec4 values[2];
    for (int index = 0; index < 2; ++index)
    {
        const int entry = lower_slice + index;
        if (entry < 0)
        {
            values[index] = vec4(0.0, 0.0, 0.0, 1.0);
            continue;
        }
        const int at = min(entry, int(RENDERER_AERIAL_PERSPECTIVE_SLICES) - 1);
        const vec4 a00 = texelFetch(gfx_sampled_volumes[nonuniformEXT(push.aerial_perspective)], ivec3(first.x, first.y, at), 0);
        const vec4 a10 = texelFetch(gfx_sampled_volumes[nonuniformEXT(push.aerial_perspective)], ivec3(second.x, first.y, at), 0);
        const vec4 a01 = texelFetch(gfx_sampled_volumes[nonuniformEXT(push.aerial_perspective)], ivec3(first.x, second.y, at), 0);
        const vec4 a11 = texelFetch(gfx_sampled_volumes[nonuniformEXT(push.aerial_perspective)], ivec3(second.x, second.y, at), 0);
        values[index] = mix(mix(a00, a10, fraction.x), mix(a01, a11, fraction.x), fraction.y);
    }
    return mix(values[0], values[1], slice_fraction);
}

// The weight of probe `probe` at `position`: 0 outside its influence box, rising to 1 over its blend distance inside.
float probe_weight(GfxRendererReflectionProbe probe, vec3 position)
{
    const vec3 inside = min(position - probe.influence_minimum, probe.influence_maximum - position);
    const float distance = min(inside.x, min(inside.y, inside.z));
    if (distance < 0.0)
    {
        return 0.0;
    }
    return probe.blend_distance > 0.0 ? min(distance / probe.blend_distance, 1.0) : 1.0;
}

// The direction to read probe `probe`'s cube for a ray from `position` along `ray`: toward where the ray leaves its parallax box
// (from inside it), else the ray itself.
vec3 parallax_direction(GfxRendererReflectionProbe probe, vec3 position, vec3 ray)
{
    if (any(lessThan(position, probe.parallax_minimum)) || any(greaterThan(position, probe.parallax_maximum)))
    {
        return ray;
    }
    const vec3 safe = vec3(abs(ray.x) > 1.0e-6 ? ray.x : 1.0e-6, abs(ray.y) > 1.0e-6 ? ray.y : 1.0e-6, abs(ray.z) > 1.0e-6 ? ray.z : 1.0e-6);
    const vec3 far = max((probe.parallax_maximum - position) / safe, (probe.parallax_minimum - position) / safe);
    const float leave = min(far.x, min(far.y, far.z));
    return normalize(position + ray * leave - probe.position);
}

// A color per probe slot (the REFLECTION_PROBES view).
vec3 probe_color(uint slot)
{
    const vec3 colors[6] = vec3[6](vec3(1.0, 0.2, 0.2), vec3(0.2, 1.0, 0.2), vec3(0.3, 0.4, 1.0), vec3(1.0, 0.9, 0.2), vec3(1.0, 0.3, 1.0),
                                   vec3(0.2, 1.0, 1.0));
    return colors[slot % 6u] * (1.0 - 0.4 * float((slot / 6u) % 2u));
}

// The prefiltered environment a surface at `position` reflects along `ray` at perceptual roughness `roughness`: the probes in slot
// order, each taking its weight of what is left, the sky the rest. `probes_seen` gets the probes' colors by weight.
vec3 reflected_environment(vec3 position, vec3 ray, float roughness, out vec3 probes_seen)
{
    const float level = roughness * float(RENDERER_SPECULAR_LEVELS - 1u);
    float remaining = 1.0;
    vec3 radiance = vec3(0.0);
    probes_seen = vec3(0.0);
    const uint probe_slots = view_uint(GFX_RENDERER_VIEW_REFLECTION_PROBES_WORD);
    for (uint slot = 0u; slot < probe_slots && remaining > 0.0; ++slot)
    {
        const GfxRendererReflectionProbe probe = gfx_load_renderer_reflection_probe(push.constants, PROBE_WORD + slot * RENDERER_REFLECTION_PROBE_WORDS);
        if ((probe.flags & GPU_PROBE_CAPTURED) == 0u)
        {
            continue;
        }
        const float weight = probe_weight(probe, position);
        if (weight <= 0.0)
        {
            continue;
        }
        const vec3 direction = parallax_direction(probe, position, ray);
        radiance += remaining * weight * probe.intensity *
                    cube_sample(push.probes, 6u * probe.layer, RENDERER_REFLECTION_PROBE_SIZE, RENDERER_SPECULAR_LEVELS, direction, level);
        probes_seen += remaining * weight * probe_color(slot);
        remaining *= 1.0 - weight;
    }
    return radiance + remaining * cube_sample(push.environment, 0u, RENDERER_ENVIRONMENT_SIZE, RENDERER_SPECULAR_LEVELS, ray, level);
}

#ifdef RENDERER_EXTENDED_SHADING
// A 12-bit octahedral direction of the material extensions (bits 0–23 of `packed`).
vec3 extension_direction(uint packed)
{
    const vec2 value = vec2(float(bitfieldExtract(int(packed), 0, 12)), float(bitfieldExtract(int(packed), 12, 12))) / 2047.0;
    return unfold_octahedral(max(value, vec2(-1.0)));
}

// The material extensions the resolve wrote at `pixel` (RENDERER_EXTENSION_FORMAT), the film's index of refraction from the
// material's record (g_material).
ExtendedSurface load_extended_surface(uvec2 pixel)
{
    const uvec4 words = texelFetch(gfx_sampled_uimages[nonuniformEXT(push.extension)], ivec2(pixel), 0);
    const vec4 sheen = unpackUnorm4x8(words.x);
    const vec4 factors = unpackUnorm4x8(words.y);
    ExtendedSurface surface;
    surface.sheen_color = sheen.rgb;
    surface.sheen_roughness = sheen.a;
    surface.clearcoat = factors.x;
    surface.clearcoat_roughness = factors.y;
    surface.anisotropy = factors.z;
    surface.iridescence = factors.w;
    surface.clearcoat_normal = extension_direction(words.z);
    surface.anisotropy_tangent = extension_direction(words.w);
    surface.iridescence_thickness = unpackHalf2x16((words.z >> 24u) | ((words.w >> 24u) << 8u)).x;
    surface.iridescence_ior = load_float(push.materials, g_material * GFX_RENDERER_MATERIAL_WORDS + RENDERER_MATERIAL_EXTENSION_WORD +
                                                             GFX_RENDERER_MATERIAL_EXTENSION_IRIDESCENCE_IOR_WORD);
    return surface;
}
#endif

#ifdef RENDERER_EXTENDED_SHADING
// The opaque picture at `uv` (normalized over the levels' image) blurred to level `lod`: the two levels around it, each read bilinearly.
vec3 behind_picture(vec2 uv, float lod)
{
    const float clamped = clamp(lod, 0.0, float(textureQueryLevels(gfx_sampled_images[nonuniformEXT(push.transmission_levels)]) - 1));
    const float lower = floor(clamped);
    const vec3 first = textureLod(sampler2D(gfx_sampled_images[nonuniformEXT(push.transmission_levels)], gfx_samplers[nonuniformEXT(PROBE_SAMPLER)]), uv, lower).rgb;
    const vec3 second = textureLod(sampler2D(gfx_sampled_images[nonuniformEXT(push.transmission_levels)], gfx_samplers[nonuniformEXT(PROBE_SAMPLER)]), uv, lower + 1.0).rgb;
    return mix(first, second, clamped - lower);
}

// Where the ray refracted into the surface at `position` with the index `ior` leaves its volume (thickness `thickness` along it,
// scaled by the instance's scale), seen on the screen: the opaque picture's coordinates there (normalized over the levels' image,
// within the render extent's corner); `exit` the point.
vec2 refracted_coordinates(vec3 position, vec3 normal, vec3 view, float ior, float thickness, vec3 scale, uvec2 size, out vec3 exit)
{
    const vec3 ray = refract(-view, normal, 1.0 / ior);
    exit = position + normalize(ray) * thickness * scale;
    const mat4 view_projection = load_matrix(push.constants, push.view_word + GFX_RENDERER_VIEW_VIEW_PROJECTION_0_WORD);
    const vec4 clip = view_projection * vec4(exit, 1.0);
    const vec2 device = clip.xy / max(clip.w, 1e-6);
    const vec2 image = vec2(textureSize(gfx_sampled_images[nonuniformEXT(push.transmission_levels)], 0));
    const vec2 pixel = (device * 0.5 + 0.5) * vec2(size);
    return clamp(pixel, vec2(0.5), vec2(size) - 0.5) / image;
}

// The light a transmissive surface lets through toward the view (render-design.md R12b2; KHR_materials_transmission, _volume,
// _dispersion as Khronos' sample viewer): the opaque picture behind it at the refracted ray's exit, blurred by the roughness scaled by
// the index (log2(width) × roughness × clamp(2 ior − 2, 0, 1) levels), attenuated over the distance through the volume, tinted by
// the base color, less what the specular lobe reflects, for the dielectric part; per channel with its own index when dispersive.
// `transmission` the factor (0 when the material lets nothing through).
vec3 transmitted_light(uvec2 pixel, uvec2 size, vec3 position, vec3 normal, vec3 view, Surface surface, Lobes lobes, out float transmission)
{
    transmission = 0.0;
    const uint extensions = bitfieldExtract(load_word(push.materials, g_material * GFX_RENDERER_MATERIAL_WORDS + GFX_RENDERER_MATERIAL_EXTENSIONS_WORD),
                                            GFX_RENDERER_MATERIAL_EXTENSIONS_SHIFT, GFX_RENDERER_MATERIAL_EXTENSIONS_BITS);
    if ((extensions & MATERIAL_EXTENSION_TRANSMISSION) == 0u || push.transmission == NO_TEXTURE || push.transmission_levels == NO_TEXTURE)
    {
        return vec3(0.0);
    }
    const vec2 values = texelFetch(gfx_sampled_images[nonuniformEXT(push.transmission)], ivec2(pixel), 0).rg;
    transmission = values.x;
    const uint block = g_material * GFX_RENDERER_MATERIAL_WORDS + RENDERER_MATERIAL_EXTENSION_WORD;
    const float ior = load_float(push.materials, g_material * GFX_RENDERER_MATERIAL_WORDS + GFX_RENDERER_MATERIAL_IOR_WORD);
    // The instance's scale along each axis (its model matrix's columns).
    const uint model_word = g_instance * GFX_RENDERER_INSTANCE_WORDS + GFX_RENDERER_INSTANCE_MODEL_0_WORD;
    const vec4 row_0 = vec4(load_float(INSTANCES, model_word), load_float(INSTANCES, model_word + 1u), load_float(INSTANCES, model_word + 2u), 0.0);
    const vec4 row_1 = vec4(load_float(INSTANCES, model_word + 4u), load_float(INSTANCES, model_word + 5u), load_float(INSTANCES, model_word + 6u), 0.0);
    const vec4 row_2 = vec4(load_float(INSTANCES, model_word + 8u), load_float(INSTANCES, model_word + 9u), load_float(INSTANCES, model_word + 10u), 0.0);
    const vec3 scale = vec3(length(vec3(row_0.x, row_1.x, row_2.x)), length(vec3(row_0.y, row_1.y, row_2.y)), length(vec3(row_0.z, row_1.z, row_2.z)));
    const float lod = log2(float(size.x)) * surface.roughness * clamp(ior * 2.0 - 2.0, 0.0, 1.0);
    vec3 exit;
    vec3 behind;
    if ((extensions & MATERIAL_EXTENSION_DISPERSION) != 0u)
    {
        // KHR_materials_dispersion: the index spread over the colors, (ior − 1) × RENDERER_DISPERSION_SPREAD × dispersion either side
        // of green's.
        const float spread = (ior - 1.0) * RENDERER_DISPERSION_SPREAD * load_float(push.materials, block + GFX_RENDERER_MATERIAL_EXTENSION_DISPERSION_WORD);
        vec3 red_exit;
        vec3 blue_exit;
        behind.r = behind_picture(refracted_coordinates(position, normal, view, ior - spread, values.y, scale, size, red_exit), lod).r;
        behind.g = behind_picture(refracted_coordinates(position, normal, view, ior, values.y, scale, size, exit), lod).g;
        behind.b = behind_picture(refracted_coordinates(position, normal, view, ior + spread, values.y, scale, size, blue_exit), lod).b;
    }
    else
    {
        behind = behind_picture(refracted_coordinates(position, normal, view, ior, values.y, scale, size, exit), lod);
    }
    // KHR_materials_volume: what remains after the distance through the volume (the attenuation color after its distance).
    vec3 attenuation = vec3(1.0);
    const float attenuation_distance = load_float(push.materials, block + GFX_RENDERER_MATERIAL_EXTENSION_ATTENUATION_DISTANCE_WORD);
    if ((extensions & MATERIAL_EXTENSION_VOLUME) != 0u && attenuation_distance > 0.0)
    {
        const vec3 color = vec3(load_float(push.materials, block + GFX_RENDERER_MATERIAL_EXTENSION_ATTENUATION_COLOR_WORD),
                                load_float(push.materials, block + GFX_RENDERER_MATERIAL_EXTENSION_ATTENUATION_COLOR_WORD + 1u),
                                load_float(push.materials, block + GFX_RENDERER_MATERIAL_EXTENSION_ATTENUATION_COLOR_WORD + 2u));
        attenuation = exp(log(max(color, vec3(1e-6))) / attenuation_distance * distance(exit, position));
    }
    return transmission * (1.0 - surface.metallic) * max(1.0 - lobes.specular_albedo, vec3(0.0)) * surface.base_color * attenuation * behind;
}
#endif

// What the environment debug views show of a surface (zero for the shaded view).
vec3 g_environment_view;
float g_shadow_visibility = 1.0;
uint g_shadow_cascade = NO_CASCADE;

// The radiance a metallic-roughness surface reflects and emits toward the camera.
vec3 shade_standard(uvec2 pixel, uvec2 size)
{
    const vec4 normal_roughness = texelFetch(gfx_sampled_images[nonuniformEXT(push.normal)], ivec2(pixel), 0);
    const vec4 base_metallic = texelFetch(gfx_sampled_images[nonuniformEXT(push.base_color)], ivec2(pixel), 0);
    const vec4 emissive_occlusion = texelFetch(gfx_sampled_images[nonuniformEXT(push.emissive)], ivec2(pixel), 0);
    const vec4 specular = texelFetch(gfx_sampled_images[nonuniformEXT(push.specular)], ivec2(pixel), 0);
    const vec3 position = pixel_position(pixel, size);
    const vec3 normal = normalize(normal_roughness.xyz);
    const bool orthographic = (view_uint(GFX_RENDERER_VIEW_FLAGS_WORD) & GPU_VIEW_ORTHOGRAPHIC) != 0u;
    const vec3 view = orthographic ? -view_vector3(GFX_RENDERER_VIEW_CAMERA_FORWARD_WORD)
                                   : normalize(view_vector3(GFX_RENDERER_VIEW_CAMERA_POSITION_WORD) - position);

    Surface surface;
    surface.base_color = base_metallic.rgb;
    surface.metallic = base_metallic.a;
    surface.roughness = normal_roughness.w;
    surface.dielectric_f0 = specular.rgb;
    surface.dielectric_f90 = specular.a;
    const float n_dot_v = max(dot(normal, view), RENDERER_MINIMUM_COSINE);
#ifdef RENDERER_EXTENDED_SHADING
    const ExtendedSurface extended = load_extended_surface(pixel);
    Lobes lobes = extended_lobes(surface, extended, dfg_lookup(push.dfg, n_dot_v, surface.roughness), n_dot_v, normal, view, push.dfg);
    // Transmission (render-design.md R12b2): the light let through replaces that much of the diffuse lobe.
    float transmission;
    const vec3 transmitted = transmitted_light(pixel, size, position, normal, view, surface, lobes, transmission);
    lobes.diffuse_color *= 1.0 - transmission;
    // What the sheen leaves of the layers below at the view; an anisotropic lobe reflects the environment along its bent normal.
    const float view_scaling = 1.0 - lobes.sheen_maximum * lobes.sheen_view_albedo;
    vec3 reflection_normal = normal;
    if (lobes.alpha_t != lobes.alpha_b)
    {
        const vec3 stretched = cross(cross(lobes.bitangent, view), lobes.bitangent);
        const float bend = 1.0 - extended.anisotropy * (1.0 - surface.roughness);
        reflection_normal = normalize(mix(stretched, normal, bend * bend * bend * bend));
    }
    // The coat's environment: its specular albedo (F0 RENDERER_CLEARCOAT_F0) at its own normal and roughness.
    const float coat_albedo = lobes.clearcoat_albedo;
#else
    const Lobes lobes = surface_lobes(surface, dfg_lookup(push.dfg, n_dot_v, surface.roughness), n_dot_v);
    const vec3 reflection_normal = normal;
#endif

    // The probe volumes' irradiance (render-design.md R10d) and how much of the surface they cover (0: none, or no volumes).
    float probe_coverage = 0.0;
    vec3 probe_irradiance = vec3(0.0);
    if (push.probe_irradiance != NO_TEXTURE)
    {
        probe_irradiance = probe_volumes_irradiance(push.constants, PROBE_VOLUME_WORD, PROBE_VOLUME_SLOTS, push.probe_irradiance, push.probe_distance,
                                                    PROBE_SAMPLER, position, normal, view, false, probe_coverage);
    }

    vec3 radiance;
    const bool sky = has_sky();
    GfxRendererAtmosphere atmosphere;
    bool physical = false;
    vec3 planet_position = vec3(0.0);
    if (sky)
    {
        // The environment: diffuse from the irradiance, specular from the probes and the sky; ambient occlusion and Lagarde's
        // specular occlusion.
        atmosphere = gfx_load_renderer_atmosphere(push.constants, ATMOSPHERE_WORD);
        physical = (atmosphere.flags & GPU_SKY_ATMOSPHERE) != 0u;
        const float occlusion = emissive_occlusion.a * screen_occlusion(pixel);
        const vec3 irradiance = max(harmonics_irradiance(push.irradiance, 0u, normal), vec3(0.0)) / RENDERER_PI;
        vec3 probes_seen;
        const vec4 screen = screen_reflection(pixel);
        const vec3 reflected = mix(reflected_environment(position, reflect(-view, reflection_normal), surface.roughness, probes_seen), screen.rgb, screen.a);
        const float specular_occlusion = clamp(pow(n_dot_v + occlusion, exp2(-16.0 * lobes.alpha - 1.0)) - 1.0 + occlusion, 0.0, 1.0);
        // The volumes' irradiance where they cover the surface, the sky's beyond (both 1 and 0 leave the sky's light as it was).
        radiance = (lobes.diffuse_color * irradiance * (1.0 - probe_coverage) * occlusion + lobes.specular_albedo * reflected * specular_occlusion) *
                       atmosphere.environment_intensity +
                   lobes.diffuse_color * probe_irradiance * occlusion;
#ifdef RENDERER_EXTENDED_SHADING
        // The transmitted light; the sheen lit by the irradiance (its albedo times the light around the normal), all of it under the
        // coat, the coat's reflection.
        radiance += transmitted;
        radiance = radiance * view_scaling +
                   lobes.sheen_color * lobes.sheen_view_albedo * (irradiance * (1.0 - probe_coverage) * atmosphere.environment_intensity + probe_irradiance) * occlusion;
        radiance *= lobes.clearcoat_attenuation;
        if (lobes.clearcoat > 0.0)
        {
            vec3 coat_probes;
            const vec3 coat_reflected =
                mix(reflected_environment(position, reflect(-view, lobes.clearcoat_normal), extended.clearcoat_roughness, coat_probes), screen.rgb, screen.a);
            const float coat_occlusion = clamp(pow(lobes.clearcoat_n_dot_v + occlusion, exp2(-16.0 * lobes.clearcoat_alpha - 1.0)) - 1.0 + occlusion, 0.0, 1.0);
            radiance += coat_albedo * coat_reflected * coat_occlusion * atmosphere.environment_intensity;
        }
#endif
        const uint debug_view = view_uint(GFX_RENDERER_VIEW_DEBUG_VIEW_WORD);
        g_environment_view = debug_view == DEBUG_VIEW_IRRADIANCE      ? irradiance
                             : debug_view == DEBUG_VIEW_REFLECTIONS   ? reflected
                             : debug_view == DEBUG_VIEW_PROBE_VOLUMES ? probe_irradiance
                                                                      : probes_seen;
        if (physical)
        {
            planet_position = atmosphere_planet_position(planet_camera(atmosphere), view_vector3(GFX_RENDERER_VIEW_CAMERA_POSITION_WORD), position);
        }
    }
    else
    {
        // Ambient (uniform radiance from every direction: the directional albedo), occluded; its specular part replaced by the
        // screen-space reflection by its confidence.
        const float occlusion = emissive_occlusion.a * screen_occlusion(pixel);
        const vec3 ambient = view_vector3(GFX_RENDERER_VIEW_AMBIENT_WORD) * occlusion;
        const vec4 screen = screen_reflection(pixel);
        radiance = ambient * (1.0 - probe_coverage) * lobes.diffuse_color + lobes.specular_albedo * mix(ambient, screen.rgb, screen.a) +
                   lobes.diffuse_color * probe_irradiance * occlusion;
#ifdef RENDERER_EXTENDED_SHADING
        radiance += transmitted;
        radiance = radiance * view_scaling + lobes.sheen_color * lobes.sheen_view_albedo * (ambient * (1.0 - probe_coverage) + probe_irradiance * occlusion);
        radiance = radiance * lobes.clearcoat_attenuation + coat_albedo * mix(ambient, screen.rgb, screen.a);
#endif
        g_environment_view = view_uint(GFX_RENDERER_VIEW_DEBUG_VIEW_WORD) == DEBUG_VIEW_PROBE_VOLUMES ? probe_irradiance : vec3(0.0);
    }

    // The shadowed light (its shadows' record names it).
    const GfxRendererShadow shadow = gfx_load_renderer_shadow(push.constants, SHADOW_WORD);
    const uint shadowed = (shadow.flags & GPU_SHADOW_ENABLED) != 0u ? shadow.light : NO_LIGHT;

    // Directional lights, then the cluster's lights, in slot order.
    const uint directional = CLUSTER_COUNT * RENDERER_CLUSTER_WORDS;
    const uint cluster = pixel_cluster(pixel, size, position);
    for (uint list_index = 0u; list_index < 2u; ++list_index)
    {
        const uint list = list_index == 0u ? directional : cluster;
        const uint count = load_word(push.clusters, list);
        for (uint entry = 0u; entry < count; ++entry)
        {
            const uint slot = load_word(push.clusters, list + 1u + entry);
            const GfxRendererLight light = load_light(push.lights, slot);
            vec3 light_part = light_radiance(light, position, normal, view, lobes, IES_TABLES);
            if (physical && slot == atmosphere.sun_light)
            {
                light_part *= sun_transmittance(atmosphere, planet_position);
            }
            if (slot == shadowed && (light_part.x > 0.0 || light_part.y > 0.0 || light_part.z > 0.0))
            {
                g_shadow_visibility = light_visibility(shadow, pixel, size, position, normal, g_shadow_cascade);
                light_part *= g_shadow_visibility;
            }
            radiance += light_part;
        }
    }
#ifdef RENDERER_EXTENDED_SHADING
    return radiance + emissive_occlusion.rgb * lobes.clearcoat_attenuation;
#else
    return radiance + emissive_occlusion.rgb;
#endif
}

// The background toward pixel `pixel`: the sky seen from the camera (the sky-view table and the sun's disk, or the constant
// environment), else the view's background.
vec3 background(uvec2 pixel, uvec2 size)
{
    if (!has_sky())
    {
        return view_vector3(GFX_RENDERER_VIEW_BACKGROUND_WORD);
    }
    const GfxRendererAtmosphere atmosphere = gfx_load_renderer_atmosphere(push.constants, ATMOSPHERE_WORD);
    if ((atmosphere.flags & GPU_SKY_ATMOSPHERE) == 0u)
    {
        return atmosphere.constant_environment;
    }
    // The direction through the pixel (orthographic views: the camera's forward axis).
    const bool orthographic = (view_uint(GFX_RENDERER_VIEW_FLAGS_WORD) & GPU_VIEW_ORTHOGRAPHIC) != 0u;
    vec3 direction = view_vector3(GFX_RENDERER_VIEW_CAMERA_FORWARD_WORD);
    if (!orthographic)
    {
        const vec2 device = (vec2(pixel) + 0.5) / vec2(size) * 2.0 - 1.0;
        const mat4 inverse_view_projection = load_matrix(push.constants, push.view_word + GFX_RENDERER_VIEW_INVERSE_VIEW_PROJECTION_0_WORD);
        const vec4 point = inverse_view_projection * vec4(device, 0.5, 1.0);
        direction = normalize(point.xyz / point.w - view_vector3(GFX_RENDERER_VIEW_CAMERA_POSITION_WORD));
    }
    const vec3 camera = planet_camera(atmosphere);
    vec3 radiance = atmosphere_sky_view(atmosphere, push.sky_view, camera, direction, atmosphere.sun_direction) * atmosphere.sun_illuminance;
    // The sun's disk: its illuminance spread over its solid angle, dimmed by the air.
    if ((atmosphere.flags & GPU_SKY_SUN_DISK) != 0u && atmosphere.sun_angular_radius > 0.0)
    {
        const float disk_cosine = cos(atmosphere.sun_angular_radius);
        if (dot(direction, atmosphere.sun_direction) >= disk_cosine)
        {
            const float radius = length(camera);
            const float mu = dot(camera, direction) / radius;
            if (!atmosphere_meets_ground(atmosphere, radius, mu))
            {
                radiance += atmosphere.sun_illuminance * atmosphere_transmittance(atmosphere, push.transmittance, radius, mu) /
                            (2.0 * RENDERER_PI * (1.0 - disk_cosine));
            }
        }
    }
    return radiance;
}

void main()
{
    const uint tile = load_word(push.tiles, RENDERER_TILE_HEADER_WORDS + SHADING_MODEL * push.tile_count + gl_WorkGroupID.x);
    const uvec2 pixel = uvec2(tile & 0xFFFFu, tile >> 16u) * RENDERER_IMAGE_WORKGROUP + gl_LocalInvocationID.xy;
    const uvec2 size = uvec2(view_uint(GFX_RENDERER_VIEW_WIDTH_WORD), view_uint(GFX_RENDERER_VIEW_HEIGHT_WORD));
    if (pixel.x >= size.x || pixel.y >= size.y || pixel_model(pixel) != SHADING_MODEL)
    {
        return;
    }
    const uint debug_view = view_uint(GFX_RENDERER_VIEW_DEBUG_VIEW_WORD);
    vec3 color;
    if (debug_view == DEBUG_VIEW_SHADING_MODEL)
    {
        color = SHADING_MODEL == SHADING_MODEL_BACKGROUND ? vec3(0.05)
                : SHADING_MODEL == SHADING_MODEL_UNLIT      ? vec3(0.9, 0.75, 0.2)
                : SHADING_MODEL == SHADING_MODEL_EXTENDED   ? vec3(0.8, 0.3, 0.75)
                                                            : vec3(0.2, 0.5, 0.9);
    }
    else if (debug_view == DEBUG_VIEW_LIGHT_COUNT)
    {
        color = vec3(0.0);
        if (SHADING_MODEL != SHADING_MODEL_BACKGROUND)
        {
            // Black: none; blue to red: more; pure red: the cluster's limit.
            const uint count = load_word(push.clusters, pixel_cluster(pixel, size, pixel_position(pixel, size)));
            const float share = float(count) / float(RENDERER_CLUSTER_LIGHTS);
            color = count == 0u ? vec3(0.0) : mix(vec3(0.1, 0.2, 1.0), vec3(1.0, 0.1, 0.05), sqrt(share));
        }
    }
    else if (debug_view == DEBUG_VIEW_SHADOW_CASCADES || debug_view == DEBUG_VIEW_SHADOW_FACTOR || debug_view == DEBUG_VIEW_SHADOW_PAGES)
    {
        // The shadowed light's visibility (its shadow maps and contact shadow) and the cascade or virtual level read, wherever a
        // surface is; the pages view: a color per virtual page the pixel's center tap reads (its level and world page: physical pages
        // are given in no fixed order), red where drawn this frame.
        color = vec3(0.0);
        if (SHADING_MODEL != SHADING_MODEL_BACKGROUND)
        {
            const GfxRendererShadow shadow = gfx_load_renderer_shadow(push.constants, SHADOW_WORD);
            uint cascade = NO_CASCADE;
            float visibility = 1.0;
            const vec3 position = pixel_position(pixel, size);
            const vec3 normal = normalize(texelFetch(gfx_sampled_images[nonuniformEXT(push.normal)], ivec2(pixel), 0).xyz);
            if ((shadow.flags & GPU_SHADOW_ENABLED) != 0u)
            {
                visibility = light_visibility(shadow, pixel, size, position, normal, cascade);
            }
            const vec3 cascade_colors[4] = vec3[4](vec3(1.0, 0.25, 0.2), vec3(0.3, 0.9, 0.3), vec3(0.25, 0.45, 1.0), vec3(1.0, 0.85, 0.2));
            // Levels past the cascades' four: saturated hues a golden-ratio turn apart.
            const float hue = fract(float(cascade) * 0.618034);
            const vec3 wheel = clamp(abs(fract(vec3(hue) + vec3(0.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0, 0.0, 1.0);
            const vec3 tint = cascade == NO_CASCADE ? vec3(0.5) : cascade < 4u ? cascade_colors[cascade] : 0.25 + 0.75 * wheel;
            if (debug_view == DEBUG_VIEW_SHADOW_PAGES)
            {
                vec3 page_color = vec3(0.5);
                if ((shadow.flags & GPU_SHADOW_VIRTUAL) != 0u && cascade != NO_CASCADE)
                {
                    const GfxRendererVirtualShadow virtual_shadow = load_virtual_shadow(push.constants, SHADOW_WORD);
                    const GfxRendererVirtualShadowLevel level = load_virtual_level(push.constants, SHADOW_WORD, cascade);
                    vec2 coordinates;
                    uint flags;
                    const vec2 tap = virtual_texel(virtual_shadow, level, virtual_biased(shadow, level, position, normal));
                    if (virtual_tap(level, cascade, tap, coordinates, flags))
                    {
                        const ivec2 world = ivec2(int(level.first_page_x), int(level.first_page_y)) + ivec2(floor(tap / float(RENDERER_VIRTUAL_PAGE_TEXELS)));
                        const uint key = uint(world.x) * 0x9E3779B1u ^ uint(world.y) * 0x85EBCA77u ^ cascade * 0xC2B2AE3Du;
                        page_color = (flags & GPU_VIRTUAL_PAGE_RENDER) != 0u ? vec3(1.0, 0.1, 0.1) : hash_color(key) * 0.8 + 0.2;
                    }
                }
                color = page_color * (0.3 + 0.7 * visibility);
            }
            else
            {
                color = debug_view == DEBUG_VIEW_SHADOW_FACTOR ? vec3(visibility) : tint * (0.3 + 0.7 * visibility);
            }
        }
    }
    else if (debug_view == DEBUG_VIEW_AMBIENT_OCCLUSION || debug_view == DEBUG_VIEW_SCREEN_SPACE_REFLECTIONS)
    {
        // The screen-space ambient occlusion (white: unoccluded or none), or the screen-space reflections' confidence (white: a hit
        // used whole; black: none). Not their radiance: they read last frame's color, which in a debug view is that view's picture.
        color = vec3(0.0);
        if (SHADING_MODEL != SHADING_MODEL_BACKGROUND)
        {
            if (debug_view == DEBUG_VIEW_AMBIENT_OCCLUSION)
            {
                color = vec3(screen_occlusion(pixel));
            }
            else
            {
                color = vec3(screen_reflection(pixel).a);
            }
        }
    }
    else if (debug_view != DEBUG_VIEW_SHADED && debug_view != DEBUG_VIEW_AERIAL_PERSPECTIVE && debug_view != DEBUG_VIEW_IRRADIANCE &&
             debug_view != DEBUG_VIEW_REFLECTIONS && debug_view != DEBUG_VIEW_REFLECTION_PROBES && debug_view != DEBUG_VIEW_PROBE_VOLUMES)
    {
        return; // the resolve wrote this debug view
    }
    else if (SHADING_MODEL == SHADING_MODEL_BACKGROUND)
    {
        color = debug_view == DEBUG_VIEW_SHADED ? background(pixel, size) : vec3(0.0);
    }
    else
    {
        g_environment_view = vec3(0.0);
        color = SHADING_MODEL == SHADING_MODEL_UNLIT ? texelFetch(gfx_sampled_images[nonuniformEXT(push.base_color)], ivec2(pixel), 0).rgb +
                                                           texelFetch(gfx_sampled_images[nonuniformEXT(push.emissive)], ivec2(pixel), 0).rgb
                                                     : shade_standard(pixel, size);
        // Seen through the air between the camera and the surface.
        vec3 air = vec3(0.0);
        const uint flags = view_uint(GFX_RENDERER_VIEW_FLAGS_WORD);
        if ((flags & GPU_VIEW_SKY) != 0u && (flags & GPU_VIEW_CAPTURE) == 0u)
        {
            const GfxRendererAtmosphere atmosphere = gfx_load_renderer_atmosphere(push.constants, ATMOSPHERE_WORD);
            if ((atmosphere.flags & GPU_SKY_AERIAL_PERSPECTIVE) != 0u)
            {
                const vec3 position = pixel_position(pixel, size);
                const float depth = view_depth(position - view_vector3(GFX_RENDERER_VIEW_CAMERA_POSITION_WORD), view_vector3(GFX_RENDERER_VIEW_CAMERA_FORWARD_WORD));
                const vec4 perspective = aerial_perspective_at(pixel, size, depth * 0.001);
                air = perspective.rgb * atmosphere.sun_illuminance;
                color = color * perspective.a + air;
            }
        }
        if (debug_view != DEBUG_VIEW_SHADED)
        {
            const float exposure = load_float(push.constants, push.view_word + GFX_RENDERER_VIEW_EXPOSURE_WORD);
            color = debug_view == DEBUG_VIEW_AERIAL_PERSPECTIVE ? air * exposure
                    : debug_view == DEBUG_VIEW_REFLECTION_PROBES ? g_environment_view
                                                                 : g_environment_view * exposure;
        }
    }
    imageStore(gfx_storage_images_rgba16f[nonuniformEXT(push.color)], ivec2(pixel), vec4(color, 1.0));
}
