// The renderer's shading (render-design.md A24, A26), operation by operation as gfx.renderer:shading computes it on the CPU (in
// double precision there): GGX, height-correlated Smith visibility, Schlick's Fresnel, the DFG table (looked up bilinearly by
// hand), multiple-scattering compensation, Lambert scaled by the specular albedo's complement, specular anti-aliasing, the lights
// (punctual exactly; spheres, tubes, rectangles and disks approximated) with IES profiles, and the clusters lights are listed in.
// The extended materials' lobes (render-design.md R12b: clearcoat, sheen, anisotropy, iridescence) are always declared; a shader
// defining RENDERER_EXTENDED_SHADING before including this file shades with them (Lobes carries them, shade_lobes() adds them).
// Include gfx/renderer/scene.glsl first.
#ifndef GFX_RENDERER_SHADING_GLSL
#define GFX_RENDERER_SHADING_GLSL

#define RENDERER_PI 3.14159265358979323846

float alpha_of(float perceptual_roughness)
{
    const float clamped = max(perceptual_roughness, RENDERER_MINIMUM_ROUGHNESS);
    return clamped * clamped;
}

float ggx_distribution(float n_dot_h, float alpha)
{
    const float a2 = alpha * alpha;
    const float denominator = n_dot_h * n_dot_h * (a2 - 1.0) + 1.0;
    return a2 / (RENDERER_PI * denominator * denominator);
}

float smith_visibility(float n_dot_v, float n_dot_l, float alpha)
{
    const float a2 = alpha * alpha;
    const float view = n_dot_l * sqrt(n_dot_v * n_dot_v * (1.0 - a2) + a2);
    const float light = n_dot_v * sqrt(n_dot_l * n_dot_l * (1.0 - a2) + a2);
    return 0.5 / (view + light);
}

float schlick_weight(float cosine)
{
    const float complement = 1.0 - cosine;
    const float squared = complement * complement;
    return squared * squared * complement;
}

// Point `index` of `count` of the Hammersley sequence in [0, 1)².
vec2 hammersley(uint index, uint count)
{
    return vec2(float(index) / float(count), float(bitfieldReverse(index)) * 2.3283064365386963e-10);
}

// The DFG table's entry for a view cosine and a roughness α, by importance sampling (gfx.renderer:shading's dfg()).
vec2 dfg_integrate(float n_dot_v, float alpha, uint samples)
{
    const vec3 view = vec3(sqrt(1.0 - n_dot_v * n_dot_v), 0.0, n_dot_v);
    const float a2 = alpha * alpha;
    vec2 sum = vec2(0.0);
    for (uint sample_index = 0u; sample_index < samples; ++sample_index)
    {
        const vec2 point = hammersley(sample_index, samples);
        const float phi = 2.0 * RENDERER_PI * point.x;
        const float cos_theta = sqrt((1.0 - point.y) / (1.0 + (a2 - 1.0) * point.y));
        const float sin_theta = sqrt(max(1.0 - cos_theta * cos_theta, 0.0)); // above 1 by rounding: no NaN
        const vec3 half_vector = vec3(sin_theta * cos(phi), sin_theta * sin(phi), cos_theta);
        const float v_dot_h = dot(view, half_vector);
        const vec3 light = 2.0 * v_dot_h * half_vector - view;
        if (light.z <= 0.0 || v_dot_h <= 0.0)
        {
            continue;
        }
        const float weight = 4.0 * smith_visibility(n_dot_v, light.z, alpha) * light.z * v_dot_h / cos_theta;
        const float fresnel = schlick_weight(v_dot_h);
        sum += vec2((1.0 - fresnel) * weight, fresnel * weight);
    }
    return sum / float(samples);
}

// The DFG table's value at a view cosine and a perceptual roughness, interpolated bilinearly between entries (`table`: the
// sampled index of the table image, its red and green channels).
vec2 dfg_lookup(uint table, float n_dot_v, float perceptual_roughness)
{
    const float last = float(RENDERER_DFG_SIZE - 1u);
    const float x = clamp(n_dot_v, 0.0, 1.0) * last;
    const float y = clamp(perceptual_roughness, 0.0, 1.0) * last;
    const uint column = min(uint(x), RENDERER_DFG_SIZE - 2u);
    const uint row = min(uint(y), RENDERER_DFG_SIZE - 2u);
    const float s = x - float(column);
    const float t = y - float(row);
    const vec2 a00 = texelFetch(gfx_sampled_images[nonuniformEXT(table)], ivec2(column, row), 0).xy;
    const vec2 a10 = texelFetch(gfx_sampled_images[nonuniformEXT(table)], ivec2(column + 1u, row), 0).xy;
    const vec2 a01 = texelFetch(gfx_sampled_images[nonuniformEXT(table)], ivec2(column, row + 1u), 0).xy;
    const vec2 a11 = texelFetch(gfx_sampled_images[nonuniformEXT(table)], ivec2(column + 1u, row + 1u), 0).xy;
    return mix(mix(a00, a10, s), mix(a01, a11, s), t);
}

// The perceptual roughness widened by the normal's variation over the pixel (Tokuyoshi–Kaplanyan): `variation` is
// |dn/dx|² + |dn/dy|².
float antialiased_roughness(float perceptual_roughness, float variation)
{
    const float alpha = perceptual_roughness * perceptual_roughness;
    const float kernel = min(2.0 * RENDERER_SPECULAR_ANTIALIASING_VARIANCE * variation, RENDERER_SPECULAR_ANTIALIASING_THRESHOLD);
    return sqrt(sqrt(clamp(alpha * alpha + kernel, 0.0, 1.0)));
}

// ------------------------------------------------------------------------------- extended materials (render-design.md R12b)
// Clearcoat, sheen, anisotropy and iridescence (glTF's KHR_materials_* extensions), operation by operation as gfx.renderer:shading
// computes them on the CPU. Always compiled; the shade pass uses them in its EXTENDED pipeline only (RENDERER_EXTENDED_SHADING).

// Charlie's sheen distribution for the cosine n_dot_h and the sheen's α.
float sheen_distribution(float n_dot_h, float alpha)
{
    const float inverse = 1.0 / alpha;
    const float sine_squared = max(1.0 - n_dot_h * n_dot_h, 0.0);
    return (2.0 + inverse) * pow(sine_squared, 0.5 * inverse) / (2.0 * RENDERER_PI);
}

// Neubelt and Pettineo's sheen visibility.
float sheen_visibility(float n_dot_v, float n_dot_l)
{
    return 1.0 / (4.0 * (n_dot_l + n_dot_v - n_dot_l * n_dot_v));
}

// The sheen lobe's directional albedo (white sheen color) on a midpoint grid of RENDERER_SHEEN_ALBEDO_STEPS² cells in (n·l, φ)
// (gfx.renderer:shading's sheen_albedo()).
float sheen_albedo_integrate(float n_dot_v, float perceptual_roughness)
{
    const float clamped = max(perceptual_roughness, RENDERER_MINIMUM_ROUGHNESS);
    const float alpha = clamped * clamped;
    const vec3 view = vec3(sqrt(max(1.0 - n_dot_v * n_dot_v, 0.0)), 0.0, n_dot_v);
    float sum = 0.0;
    for (uint row = 0u; row < RENDERER_SHEEN_ALBEDO_STEPS; ++row)
    {
        const float n_dot_l = (float(row) + 0.5) / float(RENDERER_SHEEN_ALBEDO_STEPS);
        const float sine = sqrt(max(1.0 - n_dot_l * n_dot_l, 0.0));
        float row_sum = 0.0;
        for (uint column = 0u; column < RENDERER_SHEEN_ALBEDO_STEPS; ++column)
        {
            const float phi = 2.0 * RENDERER_PI * (float(column) + 0.5) / float(RENDERER_SHEEN_ALBEDO_STEPS);
            const vec3 half_vector = normalize(view + vec3(sine * cos(phi), sine * sin(phi), n_dot_l));
            row_sum += sheen_distribution(half_vector.z, alpha) * sheen_visibility(n_dot_v, n_dot_l) * n_dot_l;
        }
        sum += row_sum;
    }
    return min(sum * (2.0 * RENDERER_PI) / float(RENDERER_SHEEN_ALBEDO_STEPS * RENDERER_SHEEN_ALBEDO_STEPS), 1.0);
}

// The sheen albedo at a view cosine and a sheen roughness: the DFG table's blue channel, interpolated bilinearly.
float sheen_albedo_lookup(uint table, float n_dot_v, float perceptual_roughness)
{
    const float last = float(RENDERER_DFG_SIZE - 1u);
    const float x = clamp(n_dot_v, 0.0, 1.0) * last;
    const float y = clamp(perceptual_roughness, 0.0, 1.0) * last;
    const uint column = min(uint(x), RENDERER_DFG_SIZE - 2u);
    const uint row = min(uint(y), RENDERER_DFG_SIZE - 2u);
    const float s = x - float(column);
    const float t = y - float(row);
    const float a00 = texelFetch(gfx_sampled_images[nonuniformEXT(table)], ivec2(column, row), 0).z;
    const float a10 = texelFetch(gfx_sampled_images[nonuniformEXT(table)], ivec2(column + 1u, row), 0).z;
    const float a01 = texelFetch(gfx_sampled_images[nonuniformEXT(table)], ivec2(column, row + 1u), 0).z;
    const float a11 = texelFetch(gfx_sampled_images[nonuniformEXT(table)], ivec2(column + 1u, row + 1u), 0).z;
    return mix(mix(a00, a10, s), mix(a01, a11, s), t);
}

// The anisotropic GGX distribution (components of the half vector along the tangent, the bitangent and the normal).
float anisotropic_distribution(float t_dot_h, float b_dot_h, float n_dot_h, float alpha_t, float alpha_b)
{
    const float a2 = alpha_t * alpha_b;
    const vec3 f = vec3(alpha_b * t_dot_h, alpha_t * b_dot_h, a2 * n_dot_h);
    const float w2 = a2 / dot(f, f);
    return a2 * w2 * w2 / RENDERER_PI;
}

// The anisotropic height-correlated Smith visibility (the view's and the light's components along tangent, bitangent, normal).
float anisotropic_visibility(vec3 view, vec3 light, float alpha_t, float alpha_b)
{
    const float toward_view = light.z * length(vec3(alpha_t * view.x, alpha_b * view.y, view.z));
    const float toward_light = view.z * length(vec3(alpha_t * light.x, alpha_b * light.y, light.z));
    return 0.5 / (toward_view + toward_light);
}

float clearcoat_fresnel(float cosine)
{
    return RENDERER_CLEARCOAT_F0 + (1.0 - RENDERER_CLEARCOAT_F0) * schlick_weight(cosine);
}

// The eye's three CIE XYZ curves' response to a path difference (nanometers) with a phase shift per curve, in linear BT.709.
vec3 film_sensitivity(float path_difference, vec3 shift)
{
    const float phase = 2.0 * RENDERER_PI * path_difference * 1.0e-9;
    const vec3 value = vec3(5.4856e-13, 4.4201e-13, 5.2481e-13);
    const vec3 position = vec3(1.6810e+06, 1.7953e+06, 2.2084e+06);
    const vec3 variance = vec3(4.3278e+09, 9.3046e+09, 6.6121e+09);
    vec3 xyz = value * sqrt(2.0 * RENDERER_PI * variance) * cos(position * phase + shift) * exp(-phase * phase * variance);
    xyz.x += 9.7470e-14 * sqrt(2.0 * RENDERER_PI * 4.5282e+09) * cos(2.2399e+06 * phase + shift.x) * exp(-4.5282e+09 * phase * phase);
    xyz /= 1.0685e-7;
    return vec3(3.2404542 * xyz.x - 1.5371385 * xyz.y - 0.4985314 * xyz.z, -0.9692660 * xyz.x + 1.8760108 * xyz.y + 0.0415560 * xyz.z,
                0.0556434 * xyz.x - 0.2040259 * xyz.y + 1.0572252 * xyz.z);
}

// A thin film's reflectance (Belcour and Barla 2017; gfx.renderer:shading's thin_film_fresnel()).
vec3 thin_film_fresnel(float film_ior, float thickness, float cosine, vec3 base_f0)
{
    const float ior = 1.0 + (film_ior - 1.0) * smoothstep(0.0, 0.03, thickness / 1000.0);
    const float sine_squared = (1.0 / ior) * (1.0 / ior) * (1.0 - cosine * cosine);
    const float cosine_squared = 1.0 - sine_squared;
    if (cosine_squared < 0.0)
    {
        return vec3(1.0);
    }
    const float film_cosine = sqrt(cosine_squared);
    const float r0 = ((ior - 1.0) / (ior + 1.0)) * ((ior - 1.0) / (ior + 1.0));
    const float r12 = r0 + (1.0 - r0) * schlick_weight(cosine);
    const float t121 = 1.0 - r12;
    const float phi21 = RENDERER_PI - (ior < 1.0 ? RENDERER_PI : 0.0);
    const vec3 root = sqrt(clamp(base_f0, 0.0, 0.9999));
    const vec3 base_ior = (1.0 + root) / (1.0 - root);
    const vec3 r1 = ((base_ior - ior) / (base_ior + ior)) * ((base_ior - ior) / (base_ior + ior));
    const vec3 r23 = r1 + (1.0 - r1) * schlick_weight(film_cosine);
    const vec3 phi = vec3(phi21) + vec3(base_ior.x < ior ? RENDERER_PI : 0.0, base_ior.y < ior ? RENDERER_PI : 0.0, base_ior.z < ior ? RENDERER_PI : 0.0);
    const vec3 r123 = clamp(r12 * r23, 0.0, 0.9999);
    const vec3 rs = t121 * t121 * r23 / (1.0 - r123);
    const float path_difference = 2.0 * ior * thickness * film_cosine;
    vec3 reflectance = r12 + rs;
    vec3 amplitude = rs - t121;
    for (uint order = 1u; order <= 2u; ++order)
    {
        amplitude *= sqrt(r123);
        reflectance += amplitude * 2.0 * film_sensitivity(float(order) * path_difference, float(order) * phi);
    }
    return max(reflectance, vec3(0.0));
}

// A surface's parameters (the material's values with its textures applied).
struct Surface
{
    vec3 base_color;
    float metallic;
    float roughness;        // perceptual, after specular anti-aliasing
    vec3 dielectric_f0;
    float dielectric_f90;
};

// The lobes of a surface at a view: F0, F90, the compensation, the specular albedo (compensated), the diffuse color, α.
struct Lobes
{
    vec3 f0;
    vec3 f90;
    vec3 compensation;
    vec3 specular_albedo;
    vec3 diffuse_color;
    float alpha;
    float n_dot_v;
#ifdef RENDERER_EXTENDED_SHADING
    float alpha_t;               // along the anisotropy's tangent (alpha when isotropic)
    float alpha_b;               // along its bitangent (alpha)
    vec3 tangent;
    vec3 bitangent;
    vec3 iridescent_fresnel;     // the film's reflectance at the view
    float iridescence;
    float clearcoat;
    float clearcoat_alpha;
    vec3 clearcoat_normal;
    float clearcoat_n_dot_v;
    float clearcoat_albedo;      // the coat's directional albedo at the view × its factor (F0 RENDERER_CLEARCOAT_F0)
    float clearcoat_attenuation; // what the coat lets through: 1 − its albedo (OpenPBR's albedo scaling)
    vec3 sheen_color;
    float sheen_roughness;       // perceptual
    float sheen_alpha;
    float sheen_maximum;         // the sheen color's largest channel (0: no sheen)
    float sheen_view_albedo;     // the sheen's albedo at the view
    uint table;                  // the DFG table (its sheen channel, looked up at each light)
#endif
};

Lobes surface_lobes(Surface surface, vec2 dfg, float n_dot_v)
{
    Lobes lobes;
    lobes.f0 = surface.dielectric_f0 + (surface.base_color - surface.dielectric_f0) * surface.metallic;
    lobes.f90 = vec3(surface.dielectric_f90 + (1.0 - surface.dielectric_f90) * surface.metallic);
    lobes.compensation = 1.0 + lobes.f0 * (1.0 / (dfg.x + dfg.y) - 1.0);
    lobes.specular_albedo = (lobes.f0 * dfg.x + lobes.f90 * dfg.y) * lobes.compensation;
    lobes.diffuse_color = surface.base_color * (1.0 - surface.metallic) * max(1.0 - lobes.specular_albedo, vec3(0.0));
    lobes.alpha = alpha_of(surface.roughness);
    lobes.n_dot_v = n_dot_v;
    return lobes;
}

#ifdef RENDERER_EXTENDED_SHADING
// An extended surface's parameters (the material's extension values with their textures applied; render-design.md R12b).
struct ExtendedSurface
{
    float clearcoat;             // the coat's factor (0: none)
    float clearcoat_roughness;   // perceptual
    vec3 clearcoat_normal;
    vec3 sheen_color;            // linear (0: no sheen)
    float sheen_roughness;       // perceptual
    float anisotropy;            // strength in [0, 1] (0: isotropic)
    vec3 anisotropy_tangent;     // the lobe's stretch, perpendicular to the normal
    float iridescence;           // the film's factor (0: none)
    float iridescence_ior;
    float iridescence_thickness; // nanometers
};

// The lobes of an extended surface: the base's (its specular albedo mixed toward the film's reflectance by the iridescence), the
// anisotropic roughness and frame, the coat's and the sheen's (gfx.renderer:shading's functions; `table` the DFG table).
Lobes extended_lobes(Surface surface, ExtendedSurface extended, vec2 dfg, float n_dot_v, vec3 normal, vec3 view, uint table)
{
    Lobes lobes;
    lobes.f0 = surface.dielectric_f0 + (surface.base_color - surface.dielectric_f0) * surface.metallic;
    lobes.f90 = vec3(surface.dielectric_f90 + (1.0 - surface.dielectric_f90) * surface.metallic);
    lobes.compensation = 1.0 + lobes.f0 * (1.0 / (dfg.x + dfg.y) - 1.0);
    lobes.iridescence = extended.iridescence;
    lobes.iridescent_fresnel = extended.iridescence > 0.0 ? thin_film_fresnel(extended.iridescence_ior, extended.iridescence_thickness, n_dot_v, lobes.f0)
                                                          : vec3(0.0);
    lobes.specular_albedo = mix(lobes.f0 * dfg.x + lobes.f90 * dfg.y, lobes.iridescent_fresnel * (dfg.x + dfg.y), lobes.iridescence) * lobes.compensation;
    lobes.diffuse_color = surface.base_color * (1.0 - surface.metallic) * max(1.0 - lobes.specular_albedo, vec3(0.0));
    lobes.alpha = alpha_of(surface.roughness);
    lobes.n_dot_v = n_dot_v;
    lobes.alpha_t = lobes.alpha + (1.0 - lobes.alpha) * extended.anisotropy * extended.anisotropy;
    lobes.alpha_b = lobes.alpha;
    lobes.tangent = extended.anisotropy_tangent;
    lobes.bitangent = cross(normal, extended.anisotropy_tangent);
    lobes.clearcoat = extended.clearcoat;
    lobes.clearcoat_alpha = alpha_of(extended.clearcoat_roughness);
    lobes.clearcoat_normal = extended.clearcoat_normal;
    lobes.clearcoat_n_dot_v = max(dot(extended.clearcoat_normal, view), RENDERER_MINIMUM_COSINE);
    const vec2 coat_dfg = dfg_lookup(table, lobes.clearcoat_n_dot_v, extended.clearcoat_roughness);
    lobes.clearcoat_albedo = extended.clearcoat * (RENDERER_CLEARCOAT_F0 * coat_dfg.x + coat_dfg.y);
    lobes.clearcoat_attenuation = 1.0 - lobes.clearcoat_albedo;
    lobes.sheen_color = extended.sheen_color;
    lobes.sheen_roughness = extended.sheen_roughness;
    const float sheen_clamped = max(extended.sheen_roughness, RENDERER_MINIMUM_ROUGHNESS);
    lobes.sheen_alpha = sheen_clamped * sheen_clamped;
    lobes.sheen_maximum = max(max(extended.sheen_color.r, extended.sheen_color.g), extended.sheen_color.b);
    lobes.sheen_view_albedo = lobes.sheen_maximum > 0.0 ? sheen_albedo_lookup(table, n_dot_v, extended.sheen_roughness) : 0.0;
    lobes.table = table;
    return lobes;
}

// What the sheen leaves of the layers below it for a light at the cosine `n_dot_l`: 1 − max(sheen color) × max(E(n·v), E(n·l))
// (KHR_materials_sheen's albedo scaling).
float sheen_scaling(Lobes lobes, float n_dot_l)
{
    if (lobes.sheen_maximum <= 0.0)
    {
        return 1.0;
    }
    return 1.0 - lobes.sheen_maximum * max(lobes.sheen_view_albedo, sheen_albedo_lookup(lobes.table, n_dot_l, lobes.sheen_roughness));
}

// The radiance an extended surface reflects toward `view` (the arguments as for the standard surface's shade_lobes below): the
// diffuse lobe and the sheen from the diffuse direction, the base's specular lobe (anisotropic, its Fresnel mixed toward the film's)
// from the specular direction, both scaled by what the sheen leaves; all of it under the coat, whose lobe (its own normal and
// roughness, widened as the base's) is added from the specular direction.
vec3 shade_lobes(Lobes lobes, vec3 normal, vec3 view, vec3 diffuse_direction, vec3 diffuse_illuminance, vec3 specular_direction,
                 vec3 specular_illuminance, float specular_alpha, float normalization)
{
    vec3 radiance = vec3(0.0);
    const float diffuse_cosine = dot(normal, diffuse_direction);
    if (diffuse_cosine > 0.0)
    {
        radiance = lobes.diffuse_color / RENDERER_PI * diffuse_cosine * diffuse_illuminance * sheen_scaling(lobes, diffuse_cosine);
        if (lobes.sheen_maximum > 0.0)
        {
            const vec3 sheen_half = normalize(view + diffuse_direction);
            radiance += lobes.sheen_color * (sheen_distribution(clamp(dot(normal, sheen_half), 0.0, 1.0), lobes.sheen_alpha) *
                                             sheen_visibility(lobes.n_dot_v, diffuse_cosine) * diffuse_cosine) *
                        diffuse_illuminance;
        }
    }
    const float n_dot_l = dot(normal, specular_direction);
    const vec3 half_vector = normalize(view + specular_direction);
    const float v_dot_h = clamp(dot(view, half_vector), 0.0, 1.0);
    const float widening = specular_alpha - lobes.alpha;
    if (n_dot_l > 0.0)
    {
        const float n_dot_h = clamp(dot(normal, half_vector), 0.0, 1.0);
        float lobe;
        if (lobes.alpha_t != lobes.alpha_b)
        {
            const float alpha_t = min(lobes.alpha_t + widening, 1.0);
            const float alpha_b = min(lobes.alpha_b + widening, 1.0);
            const vec3 view_frame = vec3(dot(lobes.tangent, view), dot(lobes.bitangent, view), lobes.n_dot_v);
            const vec3 light_frame = vec3(dot(lobes.tangent, specular_direction), dot(lobes.bitangent, specular_direction), n_dot_l);
            lobe = anisotropic_distribution(dot(lobes.tangent, half_vector), dot(lobes.bitangent, half_vector), n_dot_h, alpha_t, alpha_b) *
                   anisotropic_visibility(view_frame, light_frame, alpha_t, alpha_b) * (lobes.alpha_t * lobes.alpha_b / (alpha_t * alpha_b));
        }
        else
        {
            lobe = ggx_distribution(n_dot_h, specular_alpha) * smith_visibility(lobes.n_dot_v, n_dot_l, specular_alpha) * normalization;
        }
        const vec3 fresnel = mix(lobes.f0 + (lobes.f90 - lobes.f0) * schlick_weight(v_dot_h), lobes.iridescent_fresnel, lobes.iridescence);
        radiance += lobe * fresnel * lobes.compensation * n_dot_l * specular_illuminance * sheen_scaling(lobes, n_dot_l);
    }
    radiance *= lobes.clearcoat_attenuation;
    if (lobes.clearcoat > 0.0)
    {
        const float coat_n_dot_l = dot(lobes.clearcoat_normal, specular_direction);
        if (coat_n_dot_l > 0.0)
        {
            const float coat_alpha = clamp(lobes.clearcoat_alpha + widening, 0.0, 1.0);
            const float ratio = lobes.clearcoat_alpha / coat_alpha;
            const float coat_n_dot_h = clamp(dot(lobes.clearcoat_normal, half_vector), 0.0, 1.0);
            radiance += lobes.clearcoat * ggx_distribution(coat_n_dot_h, coat_alpha) * smith_visibility(lobes.clearcoat_n_dot_v, coat_n_dot_l, coat_alpha) *
                        clearcoat_fresnel(v_dot_h) * coat_n_dot_l * ratio * ratio * specular_illuminance;
        }
    }
    return radiance;
}
#else
// The radiance reflected toward `view`: the diffuse lobe lit by `diffuse_illuminance` (perpendicular to `diffuse_direction`),
// the specular lobe by `specular_illuminance` along `specular_direction` with roughness `specular_alpha` and an energy
// normalization (area lights' representative points; both the same for punctual lights).
vec3 shade_lobes(Lobes lobes, vec3 normal, vec3 view, vec3 diffuse_direction, vec3 diffuse_illuminance, vec3 specular_direction,
                 vec3 specular_illuminance, float specular_alpha, float normalization)
{
    const float diffuse_cosine = dot(normal, diffuse_direction);
    vec3 radiance = diffuse_cosine > 0.0 ? lobes.diffuse_color / RENDERER_PI * diffuse_cosine * diffuse_illuminance : vec3(0.0);
    const float n_dot_l = dot(normal, specular_direction);
    if (n_dot_l > 0.0)
    {
        const vec3 half_vector = normalize(view + specular_direction);
        const float n_dot_h = clamp(dot(normal, half_vector), 0.0, 1.0);
        const float v_dot_h = clamp(dot(view, half_vector), 0.0, 1.0);
        const float lobe = ggx_distribution(n_dot_h, specular_alpha) * smith_visibility(lobes.n_dot_v, n_dot_l, specular_alpha);
        const vec3 fresnel = lobes.f0 + (lobes.f90 - lobes.f0) * schlick_weight(v_dot_h);
        radiance += lobe * fresnel * lobes.compensation * n_dot_l * specular_illuminance * normalization;
    }
    return radiance;
}
#endif

// A punctual light's distance falloff with its range: 1 / d² windowed by (1 − (d / range)⁴)².
float distance_falloff(float distance_squared, float range)
{
    const float ratio = distance_squared * distance_squared / (range * range * range * range);
    const float window = clamp(1.0 - ratio, 0.0, 1.0);
    return window * window / max(distance_squared, RENDERER_MINIMUM_LIGHT_DISTANCE * RENDERER_MINIMUM_LIGHT_DISTANCE);
}

// The range window alone (area lights' samples carry their own 1 / d²).
float range_window(float distance_squared, float range)
{
    const float ratio = distance_squared * distance_squared / (range * range * range * range);
    const float window = clamp(1.0 - ratio, 0.0, 1.0);
    return window * window;
}

float spot_falloff(float cosine, float scale, float offset)
{
    const float t = clamp(cosine * scale + offset, 0.0, 1.0);
    return t * t;
}

// The photometric profile `profile`'s relative intensity toward `outward` (unit, from the light): the vertical angle from the
// light's direction (0°, the nadir), the horizontal angle around it from `axis` (0°) toward cross(direction, axis) (90°),
// interpolated bilinearly in the IES_TABLE_VERTICAL × IES_TABLE_HORIZONTAL table (gfx.renderer:ies's ies_table_lookup()).
float ies_intensity(uint tables, uint profile, vec3 outward, vec3 direction, vec3 axis)
{
    const float vertical = degrees(acos(clamp(dot(outward, direction), -1.0, 1.0)));
    const vec3 side = cross(direction, axis);
    float horizontal = degrees(atan(dot(outward, side), dot(outward, axis)));
    horizontal = horizontal < 0.0 ? horizontal + 360.0 : horizontal;
    const float x = vertical / 180.0 * float(IES_TABLE_VERTICAL - 1u);
    const float y = horizontal / 360.0 * float(IES_TABLE_HORIZONTAL);
    const uint column = min(uint(x), IES_TABLE_VERTICAL - 2u);
    const uint row = min(uint(y), IES_TABLE_HORIZONTAL - 1u);
    const uint next_row = row + 1u == IES_TABLE_HORIZONTAL ? 0u : row + 1u;
    const float s = clamp(x - float(column), 0.0, 1.0);
    const float t = clamp(y - float(row), 0.0, 1.0);
    const uint base = profile * IES_TABLE_VERTICAL * IES_TABLE_HORIZONTAL;
    const float a00 = load_float(tables, base + row * IES_TABLE_VERTICAL + column);
    const float a10 = load_float(tables, base + row * IES_TABLE_VERTICAL + column + 1u);
    const float a01 = load_float(tables, base + next_row * IES_TABLE_VERTICAL + column);
    const float a11 = load_float(tables, base + next_row * IES_TABLE_VERTICAL + column + 1u);
    return mix(mix(a00, a10, s), mix(a01, a11, s), t);
}

// The specular lobe widened by a source of size `size` at `distance` (Karis): the widened α and the energy normalization.
vec2 widened_specular(float alpha, float size, float distance)
{
    const float widened = clamp(alpha + size / (2.0 * max(distance, RENDERER_MINIMUM_LIGHT_DISTANCE)), 0.0, 1.0);
    const float ratio = alpha / widened;
    return vec2(widened, ratio * ratio);
}

// The point of a sphere (center `to_center` from the shaded point, `radius`) nearest the reflection ray `reflection`.
vec3 sphere_representative(vec3 to_center, float radius, vec3 reflection)
{
    const vec3 center_to_ray = dot(to_center, reflection) * reflection - to_center;
    return to_center + center_to_ray * clamp(radius / max(length(center_to_ray), 1e-6), 0.0, 1.0);
}

// The radiance light `light` reflects toward `view` from the point `position` (normal `normal`).
vec3 light_radiance(GfxRendererLight light, vec3 position, vec3 normal, vec3 view, Lobes lobes, uint ies_tables)
{
    const vec3 reflection = reflect(-view, normal);
    if (light.kind == LIGHT_KIND_DIRECTIONAL)
    {
        const vec3 direction = -light.direction;
        if (light.radius <= 0.0)
        {
            return shade_lobes(lobes, normal, view, direction, light.intensity, direction, light.intensity, lobes.alpha, 1.0);
        }
        // The sun's disk: its point nearest the reflection, the lobe widened by its angular radius.
        const vec3 representative = normalize(sphere_representative(direction, tan(light.radius), reflection));
        const vec2 widened = widened_specular(lobes.alpha, tan(light.radius), 1.0);
        return shade_lobes(lobes, normal, view, direction, light.intensity, representative, light.intensity, widened.x, widened.y);
    }
    const vec3 to_center = light.position - position;
    const float center_squared = dot(to_center, to_center);
    if (light.kind == LIGHT_KIND_POINT || light.kind == LIGHT_KIND_SPOT)
    {
        const vec3 direction = to_center * inversesqrt(max(center_squared, 1e-12));
        float attenuation = distance_falloff(center_squared, light.range) * spot_falloff(dot(-direction, light.direction), light.spot_scale, light.spot_offset);
        if (light.ies_profile != NO_IES_PROFILE)
        {
            attenuation *= ies_intensity(ies_tables, light.ies_profile, -direction, light.direction, light.axis);
        }
        const vec3 illuminance = light.intensity * attenuation;
        if (light.radius <= 0.0)
        {
            return shade_lobes(lobes, normal, view, direction, illuminance, direction, illuminance, lobes.alpha, 1.0);
        }
        // A sphere: the center for the diffuse lobe (exact above the horizon), its point nearest the reflection for the specular.
        const vec3 representative = normalize(sphere_representative(to_center, light.radius, reflection));
        const vec2 widened = widened_specular(lobes.alpha, light.radius, sqrt(center_squared));
        return shade_lobes(lobes, normal, view, direction, illuminance, representative, illuminance, widened.x, widened.y);
    }

    // Area lights: the diffuse lobe from sample points (each a small emitter of its share of the area), the specular lobe from the
    // light's point nearest the reflection, lit by the whole light as seen from there, widened by its size.
    const float window = range_window(center_squared, light.range);
    if (window <= 0.0)
    {
        return vec3(0.0);
    }
    vec3 radiance = vec3(0.0);
    const vec3 side = cross(light.direction, light.axis);
    float area = 0.0;
    vec3 representative = to_center;
    if (light.kind == LIGHT_KIND_TUBE)
    {
        const float segment = 2.0 * light.half_length / 8.0;
        area = 2.0 * light.radius * 2.0 * light.half_length;
        for (uint index = 0u; index < 8u; ++index)
        {
            const vec3 to_sample = to_center + light.axis * ((float(index) + 0.5) * segment - light.half_length);
            const float squared = max(dot(to_sample, to_sample), RENDERER_MINIMUM_LIGHT_DISTANCE * RENDERER_MINIMUM_LIGHT_DISTANCE);
            const vec3 direction = to_sample * inversesqrt(squared);
            const float across = sqrt(max(1.0 - dot(direction, light.axis) * dot(direction, light.axis), 0.0));
            const vec3 illuminance = light.intensity * (2.0 * light.radius * segment * across / squared);
            radiance += shade_lobes(lobes, normal, view, direction, illuminance, direction, vec3(0.0), lobes.alpha, 0.0);
        }
        // The segment's point nearest the reflection ray (Karis), then the tube's surface.
        const vec3 start = to_center - light.axis * light.half_length;
        const vec3 along = light.axis * (2.0 * light.half_length);
        const float r_dot_along = dot(reflection, along);
        const float t = clamp((dot(reflection, start) * r_dot_along - dot(start, along)) / max(dot(along, along) - r_dot_along * r_dot_along, 1e-6), 0.0, 1.0);
        representative = sphere_representative(start + along * t, light.radius, reflection);
    }
    else
    {
        // Rectangles: a 4 × 4 grid; disks: the same grid mapped onto the disk (Shirley–Chiu, equal areas).
        const bool disk = light.kind == LIGHT_KIND_DISK;
        area = disk ? RENDERER_PI * light.radius * light.radius : 4.0 * light.half_length * light.half_height;
        for (uint index = 0u; index < 16u; ++index)
        {
            const vec2 cell = (vec2(float(index & 3u), float(index >> 2u)) + 0.5) / 4.0 * 2.0 - 1.0;
            vec2 local;
            if (disk)
            {
                const bool wide = abs(cell.x) > abs(cell.y);
                const float radius = wide ? cell.x : cell.y;
                const float angle = wide ? RENDERER_PI / 4.0 * (cell.y / cell.x) : RENDERER_PI / 2.0 - RENDERER_PI / 4.0 * (cell.x / cell.y);
                local = radius * vec2(cos(angle), sin(angle)) * light.radius;
            }
            else
            {
                local = cell * vec2(light.half_length, light.half_height);
            }
            const vec3 to_sample = to_center + light.axis * local.x + side * local.y;
            const float squared = max(dot(to_sample, to_sample), RENDERER_MINIMUM_LIGHT_DISTANCE * RENDERER_MINIMUM_LIGHT_DISTANCE);
            const vec3 direction = to_sample * inversesqrt(squared);
            const float emitted = dot(light.direction, -direction);
            if (emitted > 0.0)
            {
                const vec3 illuminance = light.intensity * (area / 16.0 * emitted / squared);
                radiance += shade_lobes(lobes, normal, view, direction, illuminance, direction, vec3(0.0), lobes.alpha, 0.0);
            }
        }
        // The reflection ray's hit on the light's plane, kept within the shape.
        const float facing = dot(reflection, light.direction);
        if (facing < 0.0)
        {
            const float t = dot(to_center, light.direction) / facing;
            const vec3 offset = reflection * max(t, 0.0) - to_center;
            vec2 local = vec2(dot(offset, light.axis), dot(offset, side));
            if (disk)
            {
                local *= min(1.0, light.radius / max(length(local), 1e-6));
            }
            else
            {
                local = clamp(local, -vec2(light.half_length, light.half_height), vec2(light.half_length, light.half_height));
            }
            representative = to_center + light.axis * local.x + side * local.y;
        }
    }
    // The specular lobe: the whole light from its representative point (its emitted cosine there; the tube emits to every side).
    const float squared = max(dot(representative, representative), RENDERER_MINIMUM_LIGHT_DISTANCE * RENDERER_MINIMUM_LIGHT_DISTANCE);
    const vec3 direction = representative * inversesqrt(squared);
    const float emitted = light.kind == LIGHT_KIND_TUBE ? sqrt(max(1.0 - dot(direction, light.axis) * dot(direction, light.axis), 0.0))
                                                        : max(dot(light.direction, -direction), 0.0);
    const vec3 illuminance = light.intensity * (area * emitted / squared);
    const vec2 widened = widened_specular(lobes.alpha, sqrt(area / RENDERER_PI), sqrt(squared));
    radiance += shade_lobes(lobes, normal, view, direction, vec3(0.0), direction, illuminance, widened.x, widened.y);
    return radiance * window;
}

// ------------------------------------------------------------------------------------------------------------ clusters

// The view depth (distance along the camera's forward direction) of a point relative to the camera.
float view_depth(vec3 relative, vec3 forward)
{
    return dot(relative, forward);
}

// The cluster slice of a view depth: logarithmic from cluster_near, clamped to the slices.
uint cluster_slice(float depth, float cluster_near, float cluster_scale)
{
    const float slice = log(max(depth, cluster_near) / cluster_near) * cluster_scale;
    return min(uint(max(slice, 0.0)), RENDERER_CLUSTER_SLICES - 1u);
}

// The cluster of the pixel `pixel` of a view of `size` whose point is at view depth `depth`.
uint cluster_index(uvec2 pixel, uvec2 size, float depth, float cluster_near, float cluster_scale)
{
    const uint column = min(pixel.x * RENDERER_CLUSTER_COLUMNS / size.x, RENDERER_CLUSTER_COLUMNS - 1u);
    const uint row = min(pixel.y * RENDERER_CLUSTER_ROWS / size.y, RENDERER_CLUSTER_ROWS - 1u);
    return (cluster_slice(depth, cluster_near, cluster_scale) * RENDERER_CLUSTER_ROWS + row) * RENDERER_CLUSTER_COLUMNS + column;
}

#endif
