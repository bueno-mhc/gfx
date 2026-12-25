// Image-based lighting (render-design.md R6), operation by operation as gfx.renderer:environment computes it on the CPU: cube map
// directions and texel solid angles (Vulkan's face conventions), cubes read by hand through a two-dimensional array view of their
// six faces (bilinear within a face, clamped at its edges, linear between levels), the GGX prefilter and the irradiance's nine
// spherical-harmonic coefficients. Include gfx/renderer/scene.glsl and gfx/renderer/shading.glsl first.
#ifndef GFX_RENDERER_ENVIRONMENT_GLSL
#define GFX_RENDERER_ENVIRONMENT_GLSL

layout(set = 0, binding = 0) uniform texture2DArray gfx_sampled_image_arrays[];

// The unit direction through (s, t) ∈ [0, 1]² of cube face `face` (+X, −X, +Y, −Y, +Z, −Z).
vec3 cube_direction(uint face, vec2 st)
{
    const float a = 2.0 * st.x - 1.0;
    const float b = 2.0 * st.y - 1.0;
    vec3 direction;
    switch (face)
    {
        case 0u:
            direction = vec3(1.0, -b, -a);
            break;
        case 1u:
            direction = vec3(-1.0, -b, a);
            break;
        case 2u:
            direction = vec3(a, 1.0, b);
            break;
        case 3u:
            direction = vec3(a, -1.0, -b);
            break;
        case 4u:
            direction = vec3(a, -b, 1.0);
            break;
        default:
            direction = vec3(-a, -b, -1.0);
            break;
    }
    return normalize(direction);
}

// The face of `direction` (largest component; ties to x, then y) in z, its (s, t) in xy.
vec3 cube_coordinates(vec3 direction)
{
    const vec3 magnitude = abs(direction);
    float face;
    float sc;
    float tc;
    float major;
    if (magnitude.x >= magnitude.y && magnitude.x >= magnitude.z)
    {
        face = direction.x >= 0.0 ? 0.0 : 1.0;
        sc = direction.x >= 0.0 ? -direction.z : direction.z;
        tc = -direction.y;
        major = magnitude.x;
    }
    else if (magnitude.y >= magnitude.z)
    {
        face = direction.y >= 0.0 ? 2.0 : 3.0;
        sc = direction.x;
        tc = direction.y >= 0.0 ? direction.z : -direction.z;
        major = magnitude.y;
    }
    else
    {
        face = direction.z >= 0.0 ? 4.0 : 5.0;
        sc = direction.z >= 0.0 ? direction.x : -direction.x;
        tc = -direction.y;
        major = magnitude.z;
    }
    return vec3(0.5 * (sc / major + 1.0), 0.5 * (tc / major + 1.0), face);
}

float cube_area_term(float x, float y)
{
    return atan(x * y, sqrt(x * x + y * y + 1.0));
}

// The solid angle of texel `texel` of a face `size` texels across.
float texel_solid_angle(uvec2 texel, uint size)
{
    const float inverse = 1.0 / float(size);
    const vec2 first = 2.0 * vec2(texel) * inverse - 1.0;
    const vec2 last = first + 2.0 * inverse;
    return cube_area_term(first.x, first.y) - cube_area_term(first.x, last.y) - cube_area_term(last.x, first.y) + cube_area_term(last.x, last.y);
}

// Level `level` of the cube `cube` (a two-dimensional array view, its six faces from layer `first_layer`, every level; `size`
// texels across at level 0) toward `coordinates` (cube_coordinates()), bilinear within the face.
vec3 cube_bilinear(uint cube, uint first_layer, uint size, vec3 coordinates, uint level)
{
    const int width = int(max(size >> level, 1u));
    const vec2 position = coordinates.xy * float(width) - 0.5;
    const vec2 lower = floor(position);
    const vec2 fraction = position - lower;
    const ivec2 first = clamp(ivec2(lower), ivec2(0), ivec2(width - 1));
    const ivec2 second = clamp(ivec2(lower) + 1, ivec2(0), ivec2(width - 1));
    const int face = int(first_layer) + int(coordinates.z);
    const vec3 a00 = texelFetch(gfx_sampled_image_arrays[nonuniformEXT(cube)], ivec3(first.x, first.y, face), int(level)).rgb;
    const vec3 a10 = texelFetch(gfx_sampled_image_arrays[nonuniformEXT(cube)], ivec3(second.x, first.y, face), int(level)).rgb;
    const vec3 a01 = texelFetch(gfx_sampled_image_arrays[nonuniformEXT(cube)], ivec3(first.x, second.y, face), int(level)).rgb;
    const vec3 a11 = texelFetch(gfx_sampled_image_arrays[nonuniformEXT(cube)], ivec3(second.x, second.y, face), int(level)).rgb;
    return mix(mix(a00, a10, fraction.x), mix(a01, a11, fraction.x), fraction.y);
}

// The cube toward `direction` at fractional level `level` (clamped to its `levels` levels), linear between levels.
vec3 cube_sample(uint cube, uint first_layer, uint size, uint levels, vec3 direction, float level)
{
    const vec3 coordinates = cube_coordinates(direction);
    const float clamped = clamp(level, 0.0, float(levels - 1u));
    const uint lower = uint(floor(clamped));
    const uint upper = min(lower + 1u, levels - 1u);
    const float fraction = clamped - float(lower);
    return mix(cube_bilinear(cube, first_layer, size, coordinates, lower), cube_bilinear(cube, first_layer, size, coordinates, upper), fraction);
}

// The prefiltered radiance toward `direction` for perceptual roughness `roughness` (n = v = r) from the source cube.
vec3 prefiltered_radiance(uint cube, uint first_layer, uint size, uint levels, vec3 direction, float roughness)
{
    // A mirror reflects the source as it is (its samples would all fall within the texel's footprint).
    if (roughness <= 0.0)
    {
        return cube_sample(cube, first_layer, size, levels, direction, 0.0);
    }
    const float alpha = alpha_of(roughness);
    const float a2 = alpha * alpha;
    const vec3 up = abs(direction.z) < 0.999 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
    const vec3 tangent = normalize(cross(up, direction));
    const vec3 bitangent = cross(direction, tangent);
    const float texel = 4.0 * RENDERER_PI / (6.0 * float(size) * float(size));
    vec3 sum = vec3(0.0);
    float weight = 0.0;
    for (uint index = 0u; index < RENDERER_PREFILTER_SAMPLES; ++index)
    {
        const vec2 point = hammersley(index, RENDERER_PREFILTER_SAMPLES);
        const float phi = 2.0 * RENDERER_PI * point.x;
        const float cos_theta = sqrt((1.0 - point.y) / (1.0 + (a2 - 1.0) * point.y));
        const float sin_theta = sqrt(max(1.0 - cos_theta * cos_theta, 0.0));
        const vec3 half_vector = tangent * (sin_theta * cos(phi)) + bitangent * (sin_theta * sin(phi)) + direction * cos_theta;
        const float n_dot_h = dot(direction, half_vector);
        const vec3 light = half_vector * (2.0 * n_dot_h) - direction;
        const float n_dot_l = dot(direction, light);
        if (n_dot_l <= 0.0)
        {
            continue;
        }
        const float density = ggx_distribution(cos_theta, alpha) / 4.0;
        const float solid_angle = 1.0 / (float(RENDERER_PREFILTER_SAMPLES) * density);
        const float level = clamp(0.5 * log2(solid_angle / texel) + 1.0, 0.0, float(levels - 1u));
        sum += cube_sample(cube, first_layer, size, levels, light, level) * n_dot_l;
        weight += n_dot_l;
    }
    return sum / weight;
}

// The nine real spherical harmonics at `direction`.
void spherical_harmonics(vec3 direction, out float basis[RENDERER_SH_COEFFICIENTS])
{
    basis[0] = 0.282095;
    basis[1] = 0.488603 * direction.y;
    basis[2] = 0.488603 * direction.z;
    basis[3] = 0.488603 * direction.x;
    basis[4] = 1.092548 * direction.x * direction.y;
    basis[5] = 1.092548 * direction.y * direction.z;
    basis[6] = 0.315392 * (3.0 * direction.z * direction.z - 1.0);
    basis[7] = 1.092548 * direction.x * direction.z;
    basis[8] = 0.546274 * (direction.x * direction.x - direction.y * direction.y);
}

// The irradiance toward `normal` from the coefficients in `buffer_index` (RENDERER_SH_COEFFICIENTS vec4s from word `word`).
vec3 harmonics_irradiance(uint buffer_index, uint word, vec3 normal)
{
    float basis[RENDERER_SH_COEFFICIENTS];
    spherical_harmonics(normal, basis);
    vec3 sum = vec3(0.0);
    for (uint index = 0u; index < RENDERER_SH_COEFFICIENTS; ++index)
    {
        sum += load_vector3(buffer_index, word + 4u * index) * basis[index];
    }
    return sum;
}

#endif
