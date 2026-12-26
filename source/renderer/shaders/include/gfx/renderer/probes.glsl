// The renderer's probe volumes (render-design.md R10d; DDGI, Majercik et al. 2019): a grid of probes per volume, each an octahedral
// map of the irradiance it receives (RENDERER_PROBE_IRRADIANCE_TEXELS² texels, a one-texel border) and of the mean and mean square
// distance to what its rays met (RENDERER_PROBE_DISTANCE_TEXELS²), in two atlases of RENDERER_PROBE_ATLAS_COLUMNS probes a row.
// The irradiance stored is the cosine-weighted mean radiance (E / π): a diffuse surface's light is its albedo times it.
// gfx.renderer:probes follows the maps' operations on the CPU.
#ifndef GFX_RENDERER_PROBES_GLSL
#define GFX_RENDERER_PROBES_GLSL

// The octahedral coordinates in [-1, 1]² of unit direction `direction`.
vec2 probe_octahedral(vec3 direction)
{
    const vec3 n = direction / (abs(direction.x) + abs(direction.y) + abs(direction.z));
    vec2 uv = n.xy;
    if (n.z < 0.0)
    {
        uv = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    }
    return uv;
}

// The unit direction of octahedral coordinates `uv` in [-1, 1]².
vec3 probe_direction(vec2 uv)
{
    vec3 n = vec3(uv, 1.0 - abs(uv.x) - abs(uv.y));
    if (n.z < 0.0)
    {
        n.xy = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    }
    return normalize(n);
}

// The interior texel (1 to interior) a texel `texel` of a probe's (interior + 2)² block stands for: itself inside, the octahedral
// border's mirrored source on the border (so bilinear filtering across the border wraps around the sphere).
uvec2 probe_border_source(uvec2 texel, uint interior)
{
    const uint last = interior + 1u;
    const bool left = texel.x == 0u;
    const bool right = texel.x == last;
    const bool top = texel.y == 0u;
    const bool bottom = texel.y == last;
    if ((left || right) && (top || bottom))
    {
        return uvec2(left ? interior : 1u, top ? interior : 1u); // corners: the opposite corner
    }
    if (top || bottom)
    {
        return uvec2(last - texel.x, top ? 1u : interior);
    }
    if (left || right)
    {
        return uvec2(left ? 1u : interior, last - texel.y);
    }
    return texel;
}

// The direction of interior texel `texel` (1 to interior) of a probe's block.
vec3 probe_texel_direction(uvec2 texel, uint interior)
{
    const vec2 uv = (vec2(texel) - 0.5) / float(interior) * 2.0 - 1.0;
    return probe_direction(uv);
}

// The first texel of probe `probe`'s block in an atlas of blocks `block` texels wide.
uvec2 probe_block(uint probe, uint block)
{
    return uvec2(probe % RENDERER_PROBE_ATLAS_COLUMNS, probe / RENDERER_PROBE_ATLAS_COLUMNS) * block;
}

// Where direction `direction` reads probe `probe`'s map in an atlas of `size` texels (normalized coordinates, for a bilinear sampler).
vec2 probe_atlas_coordinates(uint probe, vec3 direction, uint interior, vec2 size)
{
    const vec2 uv = probe_octahedral(direction) * 0.5 + 0.5;
    return (vec2(probe_block(probe, interior + 2u)) + 1.0 + uv * float(interior)) / size;
}

// A volume's probes along each axis.
uvec3 probe_counts(GfxRendererProbeVolume volume)
{
    return uvec3(volume.count_x, volume.count_y, volume.count_z);
}

// A volume's probe `coordinates` (grid cell) → its index among every volume's probes.
uint probe_index(GfxRendererProbeVolume volume, uvec3 coordinates)
{
    return volume.first_probe + coordinates.x + volume.count_x * (coordinates.y + volume.count_y * coordinates.z);
}

// A volume's probe `coordinates` → its place (relative to the frame's origin).
vec3 probe_position(GfxRendererProbeVolume volume, uvec3 coordinates)
{
    return volume.origin + vec3(coordinates) * volume.spacing;
}

// How much of volume `volume` lights point `position`: 1 inside its grid of probes, fading to 0 over half a spacing beyond.
float probe_volume_weight(GfxRendererProbeVolume volume, vec3 position)
{
    const vec3 extent = vec3(probe_counts(volume) - 1u) * volume.spacing;
    const vec3 outside = max(max(volume.origin - position, position - (volume.origin + extent)), vec3(0.0)) / (0.5 * volume.spacing);
    return clamp(1.0 - max(outside.x, max(outside.y, outside.z)), 0.0, 1.0);
}

// The irradiance (E / π) volume `volume` gives a surface at `position` with normal `normal` seen along unit `toward_camera` (from the
// surface to the camera): the eight probes around its biased position, weighted by the trilinear weights, by how much each faces the
// normal and by the Chebyshev bound of its distance moments (a probe behind a wall sees the wall nearer than the point); probes inside
// geometry (their irradiance texels' alpha 0: classification) left out. `lit`: whether any probe took part (else the volume gives this
// point nothing).
vec3 probe_volume_irradiance(out bool lit, GfxRendererProbeVolume volume, uint irradiance_atlas, uint distance_atlas, uint linear_sampler, vec3 position,
                             vec3 normal, vec3 toward_camera)
{
    const vec3 biased = position + normal * volume.normal_bias + toward_camera * volume.view_bias;
    const vec3 cell = (biased - volume.origin) / volume.spacing;
    const uvec3 base = uvec3(clamp(floor(cell), vec3(0.0), vec3(probe_counts(volume)) - 2.0));
    const vec3 alpha = clamp(cell - vec3(base), 0.0, 1.0);
    const vec2 irradiance_size = vec2(textureSize(gfx_sampled_images[nonuniformEXT(irradiance_atlas)], 0));
    const vec2 distance_size = vec2(textureSize(gfx_sampled_images[nonuniformEXT(distance_atlas)], 0));
    vec3 sum = vec3(0.0);
    float total = 0.0;
    for (uint corner = 0u; corner < 8u; ++corner)
    {
        const uvec3 offset = uvec3(corner & 1u, (corner >> 1u) & 1u, (corner >> 2u) & 1u);
        const uvec3 coordinates = base + offset;
        const vec3 place = probe_position(volume, coordinates);
        const uint probe = probe_index(volume, coordinates);
        const vec3 trilinear = mix(1.0 - alpha, alpha, vec3(offset));
        const float trilinear_weight = trilinear.x * trilinear.y * trilinear.z;

        // How much the probe faces the surface (a smooth backface weight).
        const vec3 to_probe = normalize(place - position);
        const float facing = (dot(to_probe, normal) + 1.0) * 0.5;
        float weight = facing * facing + 0.2;

        // Visibility: the Chebyshev bound of the probe's distances toward the biased point.
        const vec3 from_probe = biased - place;
        const float distance = length(from_probe);
        const vec2 moments = textureLod(sampler2D(gfx_sampled_images[nonuniformEXT(distance_atlas)], gfx_samplers[nonuniformEXT(linear_sampler)]),
                                        probe_atlas_coordinates(probe, from_probe / max(distance, 1.0e-6), RENDERER_PROBE_DISTANCE_TEXELS - 2u, distance_size), 0.0)
                                  .rg;
        if (distance > moments.x)
        {
            const float variance = abs(moments.y - moments.x * moments.x);
            const float excess = distance - moments.x;
            const float chebyshev = variance / (variance + excess * excess);
            weight *= max(chebyshev * chebyshev * chebyshev, 0.0);
        }
        weight = max(weight, 1.0e-6);
        // Weights below 0.2 crushed (a lighter leak through thin walls).
        if (weight < 0.2)
        {
            weight *= weight * weight / 0.04;
        }
        const vec4 irradiance = textureLod(sampler2D(gfx_sampled_images[nonuniformEXT(irradiance_atlas)], gfx_samplers[nonuniformEXT(linear_sampler)]),
                                           probe_atlas_coordinates(probe, normal, RENDERER_PROBE_IRRADIANCE_TEXELS - 2u, irradiance_size), 0.0);
        // The probe's state is the same in every texel of its block: the bilinear filter reads it unchanged.
        weight *= trilinear_weight * irradiance.a;
        sum += weight * irradiance.rgb;
        total += weight;
    }
    lit = total > 0.0;
    return lit ? sum / total * volume.intensity : vec3(0.0);
}

// The irradiance (E / π) every volume gives a surface, and how much of it they cover (`coverage`, 0 to 1): the volumes in slot
// order, each taking its weight of what the earlier ones left. `skip_fresh`: volumes on their first frame left out (the probes' rays
// read last frame's atlases, which hold nothing of theirs yet).
vec3 probe_volumes_irradiance(uint constants, uint first_word, uint volume_count, uint irradiance_atlas, uint distance_atlas, uint linear_sampler,
                              vec3 position, vec3 normal, vec3 toward_camera, bool skip_fresh, out float coverage)
{
    vec3 irradiance = vec3(0.0);
    float remaining = 1.0;
    for (uint slot = 0u; slot < volume_count && remaining > 0.0; ++slot)
    {
        const GfxRendererProbeVolume volume = gfx_load_renderer_probe_volume(constants, first_word + slot * RENDERER_PROBE_VOLUME_WORDS);
        if ((volume.flags & GPU_PROBE_VOLUME_LIVE) == 0u || (skip_fresh && (volume.flags & GPU_PROBE_VOLUME_FRESH) != 0u))
        {
            continue;
        }
        const float weight = probe_volume_weight(volume, position) * remaining;
        if (weight > 0.0)
        {
            bool lit = false;
            const vec3 volume_irradiance = probe_volume_irradiance(lit, volume, irradiance_atlas, distance_atlas, linear_sampler, position, normal,
                                                                   toward_camera);
            if (lit)
            {
                irradiance += weight * volume_irradiance;
                remaining -= weight;
            }
        }
    }
    coverage = 1.0 - remaining;
    return irradiance;
}

#endif
