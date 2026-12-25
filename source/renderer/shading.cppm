/// @file shading.cppm
/// @brief The CPU reference of the renderer's shading (render-design.md A24), operation by operation as the shaders do it, in
///        double precision: GGX distribution, height-correlated Smith visibility, Schlick Fresnel, the DFG table (directional
///        albedo of the specular lobe split into its F0 and F90 parts, computed by importance sampling with a Hammersley
///        sequence), multiple-scattering energy compensation, the energy-preserving diffuse term, specular anti-aliasing
///        (Tokuyoshi–Kaplanyan), and the punctual lights' falloffs. The tests compare the GPU's table and shading with these.
export module gfx.renderer:shading;

import std;
import gfx.renderer.records;

export namespace gfx::renderer::shading
{

inline constexpr double PI = 3.14159265358979323846;

/// @brief A direction or a color in doubles.
struct Double3
{
    double x{0.0};
    double y{0.0};
    double z{0.0};
};

[[nodiscard]] constexpr auto
dot(Double3 a,
    Double3 b) noexcept -> double
{
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

[[nodiscard]] inline auto
normalized(Double3 a) noexcept -> Double3
{
    const double length = std::sqrt(dot(a, a));
    return {.x = a.x / length, .y = a.y / length, .z = a.z / length};
}

/// @brief The roughness the lobes use (α = perceptual roughness², clamped below by RENDERER_MINIMUM_ROUGHNESS so highlights of
///        point lights stay finite).
[[nodiscard]] constexpr auto
alpha_of(double perceptual_roughness) noexcept -> double
{
    const double clamped = perceptual_roughness < RENDERER_MINIMUM_ROUGHNESS ? RENDERER_MINIMUM_ROUGHNESS : perceptual_roughness;
    return clamped * clamped;
}

/// @brief The GGX normal distribution D(h) for the cosine @p n_dot_h and roughness @p alpha.
[[nodiscard]] constexpr auto
ggx_distribution(double n_dot_h,
                 double alpha) noexcept -> double
{
    const double a2 = alpha * alpha;
    const double denominator = n_dot_h * n_dot_h * (a2 - 1.0) + 1.0;
    return a2 / (PI * denominator * denominator);
}

/// @brief The height-correlated Smith visibility V = G / (4 n·v n·l).
[[nodiscard]] inline auto
smith_visibility(double n_dot_v,
                 double n_dot_l,
                 double alpha) noexcept -> double
{
    const double a2 = alpha * alpha;
    const double view = n_dot_l * std::sqrt(n_dot_v * n_dot_v * (1.0 - a2) + a2);
    const double light = n_dot_v * std::sqrt(n_dot_l * n_dot_l * (1.0 - a2) + a2);
    return 0.5 / (view + light);
}

/// @brief Schlick's weight (1 − cos)^5.
[[nodiscard]] constexpr auto
schlick_weight(double cosine) noexcept -> double
{
    const double complement = 1.0 - cosine;
    const double squared = complement * complement;
    return squared * squared * complement;
}

/// @brief Point @p index of @p count of the Hammersley sequence in [0, 1)² (radical inverse in base 2, 32 bits).
[[nodiscard]] constexpr auto
hammersley(std::uint32_t index,
           std::uint32_t count) noexcept -> std::pair<double, double>
{
    std::uint32_t bits = index;
    bits = (bits << 16U) | (bits >> 16U);
    bits = ((bits & 0x55555555U) << 1U) | ((bits & 0xAAAAAAAAU) >> 1U);
    bits = ((bits & 0x33333333U) << 2U) | ((bits & 0xCCCCCCCCU) >> 2U);
    bits = ((bits & 0x0F0F0F0FU) << 4U) | ((bits & 0xF0F0F0F0U) >> 4U);
    bits = ((bits & 0x00FF00FFU) << 8U) | ((bits & 0xFF00FF00U) >> 8U);
    return {static_cast<double>(index) / count, static_cast<double>(bits) * 2.3283064365386963e-10};
}

/// @brief The DFG table's entry for the view cosine @p n_dot_v and roughness @p alpha: {∫(1 − Fc) V·4(n·l)(v·h)/(n·h) pdf terms,
///        ∫Fc …} — the directional albedo of the specular lobe is F0·first + F90·second; their sum is the albedo of a white lobe
///        (F0 = F90 = 1), which misses the energy multiple scattering would add.
[[nodiscard]] inline auto
dfg(double n_dot_v,
    double alpha,
    std::uint32_t samples = RENDERER_DFG_SAMPLES) noexcept -> std::pair<double, double>
{
    const Double3 view{.x = std::sqrt(1.0 - n_dot_v * n_dot_v), .y = 0.0, .z = n_dot_v};
    double first = 0.0;
    double second = 0.0;
    const double a2 = alpha * alpha;
    for (std::uint32_t sample = 0; sample < samples; ++sample)
    {
        // A half vector distributed as D(h)(n·h).
        const auto [u, v] = hammersley(sample, samples);
        const double phi = 2.0 * PI * u;
        const double cos_theta = std::sqrt((1.0 - v) / (1.0 + (a2 - 1.0) * v));
        const double sin_theta = std::sqrt(std::max(1.0 - cos_theta * cos_theta, 0.0));
        const Double3 half{.x = sin_theta * std::cos(phi), .y = sin_theta * std::sin(phi), .z = cos_theta};
        const double v_dot_h = dot(view, half);
        const Double3 light{.x = 2.0 * v_dot_h * half.x - view.x, .y = 2.0 * v_dot_h * half.y - view.y, .z = 2.0 * v_dot_h * half.z - view.z};
        const double n_dot_l = light.z;
        if (n_dot_l <= 0.0 || v_dot_h <= 0.0)
        {
            continue;
        }
        // BRDF × cos / pdf with pdf = D (n·h) / (4 v·h): 4 V (n·l) (v·h) / (n·h).
        const double weight = 4.0 * smith_visibility(n_dot_v, n_dot_l, alpha) * n_dot_l * v_dot_h / cos_theta;
        const double fresnel = schlick_weight(v_dot_h);
        first += (1.0 - fresnel) * weight;
        second += fresnel * weight;
    }
    return {first / samples, second / samples};
}

/// @brief The factor multiple scattering adds to a lobe whose single-scattering white albedo is @p white_albedo (Fdez-Agüera,
///        Kulla–Conty): 1 + F0 (1 / E − 1), per channel.
[[nodiscard]] constexpr auto
energy_compensation(double f0,
                    double white_albedo) noexcept -> double
{
    return 1.0 + f0 * (1.0 / white_albedo - 1.0);
}

/// @brief The perceptual roughness widened by the normal's variation over the pixel (Tokuyoshi–Kaplanyan): @p variation is
///        |dn/dx|² + |dn/dy|² of the shading normal.
[[nodiscard]] inline auto
antialiased_roughness(double perceptual_roughness,
                      double variation) noexcept -> double
{
    const double alpha = perceptual_roughness * perceptual_roughness;
    const double kernel = std::min(2.0 * RENDERER_SPECULAR_ANTIALIASING_VARIANCE * variation, RENDERER_SPECULAR_ANTIALIASING_THRESHOLD);
    const double widened = std::clamp(alpha * alpha + kernel, 0.0, 1.0);
    return std::sqrt(std::sqrt(widened));
}

/// @brief The DFG table's entry (@p column, @p row) as the GPU's table pass computes it: the view cosine column / (size − 1)
///        (at least RENDERER_MINIMUM_COSINE), the perceptual roughness row / (size − 1).
[[nodiscard]] inline auto
dfg_entry(std::uint32_t column,
          std::uint32_t row,
          std::uint32_t samples = RENDERER_DFG_SAMPLES) noexcept -> std::pair<double, double>
{
    const double n_dot_v = std::max(static_cast<double>(column) / (RENDERER_DFG_SIZE - 1), RENDERER_MINIMUM_COSINE);
    const double perceptual_roughness = static_cast<double>(row) / (RENDERER_DFG_SIZE - 1);
    return dfg(n_dot_v, alpha_of(perceptual_roughness), samples);
}

/// @brief The DFG table's value at a view cosine and a perceptual roughness, interpolated bilinearly between entries as the GPU's
///        sampler does (the coordinates clamped to the table): what the shading reads.
[[nodiscard]] inline auto
dfg_lookup(std::span<const std::pair<double, double>> table,
           double n_dot_v,
           double perceptual_roughness) noexcept -> std::pair<double, double>
{
    const double last = RENDERER_DFG_SIZE - 1;
    const double x = std::clamp(n_dot_v, 0.0, 1.0) * last;
    const double y = std::clamp(perceptual_roughness, 0.0, 1.0) * last;
    const auto column = std::min(static_cast<std::uint32_t>(x), RENDERER_DFG_SIZE - 2);
    const auto row = std::min(static_cast<std::uint32_t>(y), RENDERER_DFG_SIZE - 2);
    const double s = x - column;
    const double t = y - row;
    const auto at = [&table](std::uint32_t c, std::uint32_t r) { return table[std::size_t{r} * RENDERER_DFG_SIZE + c]; };
    const auto mix = [](double a, double b, double weight) { return a + (b - a) * weight; };
    const auto [a00, b00] = at(column, row);
    const auto [a10, b10] = at(column + 1, row);
    const auto [a01, b01] = at(column, row + 1);
    const auto [a11, b11] = at(column + 1, row + 1);
    return {mix(mix(a00, a10, s), mix(a01, a11, s), t), mix(mix(b00, b10, s), mix(b01, b11, s), t)};
}

/// @brief Every entry of the DFG table, row after row (RENDERER_DFG_SIZE² entries).
[[nodiscard]] inline auto
dfg_table(std::uint32_t samples = RENDERER_DFG_SAMPLES) -> std::vector<std::pair<double, double>>
{
    std::vector<std::pair<double, double>> table(std::size_t{RENDERER_DFG_SIZE} * RENDERER_DFG_SIZE);
    for (std::uint32_t row = 0; row < RENDERER_DFG_SIZE; ++row)
    {
        for (std::uint32_t column = 0; column < RENDERER_DFG_SIZE; ++column)
        {
            table[std::size_t{row} * RENDERER_DFG_SIZE + column] = dfg_entry(column, row, samples);
        }
    }
    return table;
}

/// @brief The reflectance at normal incidence of a dielectric of index of refraction @p ior: ((ior − 1) / (ior + 1))².
[[nodiscard]] constexpr auto
dielectric_reflectance(double ior) noexcept -> double
{
    const double ratio = (ior - 1.0) / (ior + 1.0);
    return ratio * ratio;
}

/// @brief A surface's parameters as the shading reads them (the material's values with its textures applied).
struct Surface
{
    Double3 base_color{.x = 1.0, .y = 1.0, .z = 1.0}; ///< Linear base color.
    double metallic = 0.0;                            ///< Metalness.
    double perceptual_roughness = 0.5;                ///< Perceptual roughness (after specular anti-aliasing).
    Double3 dielectric_f0{.x = 0.04, .y = 0.04, .z = 0.04}; ///< F0 of the non-metallic part (KHR_materials_ior, _specular).
    double dielectric_f90 = 1.0;                      ///< F90 of the non-metallic part.
};

/// @brief One channel's lobes: F0, F90, the multiple-scattering compensation, the specular albedo (compensated) and the diffuse
///        color (Lambert's albedo scaled by the specular albedo's complement).
struct ChannelLobes
{
    double f0 = 0.0;
    double f90 = 0.0;
    double compensation = 1.0;
    double specular_albedo = 0.0;
    double diffuse_color = 0.0;
};

/// @brief The lobes of one channel of @p surface for the DFG value @p dfg at the view.
[[nodiscard]] constexpr auto
channel_lobes(double base_color,
              double dielectric_f0,
              const Surface& surface,
              std::pair<double, double> dfg) noexcept -> ChannelLobes
{
    ChannelLobes lobes{};
    lobes.f0 = dielectric_f0 + (base_color - dielectric_f0) * surface.metallic;
    lobes.f90 = surface.dielectric_f90 + (1.0 - surface.dielectric_f90) * surface.metallic;
    lobes.compensation = energy_compensation(lobes.f0, dfg.first + dfg.second);
    lobes.specular_albedo = (lobes.f0 * dfg.first + lobes.f90 * dfg.second) * lobes.compensation;
    const double complement = 1.0 - lobes.specular_albedo;
    lobes.diffuse_color = base_color * (1.0 - surface.metallic) * (complement > 0.0 ? complement : 0.0);
    return lobes;
}

/// @brief The radiance reflected toward @p view from a unit illuminance arriving along @p light (both unit, in the space where the
///        normal is +Z), per channel, times n·l: Lambert scaled by the specular albedo's complement, plus GGX with energy
///        compensation. @p table gives DFG values (n·v, perceptual roughness) → {first, second}.
template<class Table>
[[nodiscard]] auto
reflected(const Surface& surface,
          Double3 view,
          Double3 light,
          Table&& table) -> Double3
{
    const double n_dot_v = std::max(view.z, RENDERER_MINIMUM_COSINE);
    const double n_dot_l = light.z;
    if (n_dot_l <= 0.0)
    {
        return {};
    }
    const Double3 half = normalized({.x = view.x + light.x, .y = view.y + light.y, .z = view.z + light.z});
    const double n_dot_h = std::clamp(half.z, 0.0, 1.0);
    const double v_dot_h = std::clamp(dot(view, half), 0.0, 1.0);
    const double alpha = alpha_of(surface.perceptual_roughness);
    const std::pair<double, double> dfg_value = table(n_dot_v, surface.perceptual_roughness);
    const double specular_lobe = ggx_distribution(n_dot_h, alpha) * smith_visibility(n_dot_v, n_dot_l, alpha);
    const double fresnel_weight = schlick_weight(v_dot_h);
    const auto channel = [&](double base, double dielectric_f0) -> double
    {
        const ChannelLobes lobes = channel_lobes(base, dielectric_f0, surface, dfg_value);
        const double fresnel = lobes.f0 + (lobes.f90 - lobes.f0) * fresnel_weight;
        return (lobes.diffuse_color / PI + specular_lobe * fresnel * lobes.compensation) * n_dot_l;
    };
    return {.x = channel(surface.base_color.x, surface.dielectric_f0.x),
            .y = channel(surface.base_color.y, surface.dielectric_f0.y),
            .z = channel(surface.base_color.z, surface.dielectric_f0.z)};
}

/// @brief The radiance a surface reflects toward a view at cosine @p n_dot_v under a uniform radiance of 1 from every direction:
///        the diffuse color plus the specular albedo (what the shading's ambient term computes from the DFG table).
template<class Table>
[[nodiscard]] auto
ambient_reflected(const Surface& surface,
                  double n_dot_v,
                  Table&& table) -> Double3
{
    const std::pair<double, double> dfg_value = table(std::max(n_dot_v, RENDERER_MINIMUM_COSINE), surface.perceptual_roughness);
    const auto channel = [&](double base, double dielectric_f0)
    {
        const ChannelLobes lobes = channel_lobes(base, dielectric_f0, surface, dfg_value);
        return lobes.diffuse_color + lobes.specular_albedo;
    };
    return {.x = channel(surface.base_color.x, surface.dielectric_f0.x),
            .y = channel(surface.base_color.y, surface.dielectric_f0.y),
            .z = channel(surface.base_color.z, surface.dielectric_f0.z)};
}

/// @brief A punctual light's distance falloff with its range (Karis): 1 / d² windowed by (1 − (d / range)⁴)².
[[nodiscard]] constexpr auto
distance_falloff(double distance_squared,
                 double range) noexcept -> double
{
    const double ratio = distance_squared * distance_squared / (range * range * range * range);
    const double window = std::clamp(1.0 - ratio, 0.0, 1.0);
    return window * window / std::max(distance_squared, RENDERER_MINIMUM_LIGHT_DISTANCE * RENDERER_MINIMUM_LIGHT_DISTANCE);
}

/// @brief A spot light's falloff scale and offset for its inner and outer cone half-angles (glTF's KHR_lights_punctual):
///        falloff = clamp(cos × scale + offset, 0, 1)².
[[nodiscard]] inline auto
spot_scale_offset(double inner_angle,
                  double outer_angle) noexcept -> std::pair<double, double>
{
    const double scale = 1.0 / std::max(std::cos(inner_angle) - std::cos(outer_angle), 1e-4);
    return {scale, -std::cos(outer_angle) * scale};
}

/// @brief A spot light's angular falloff at the cosine @p cosine between its axis and the direction toward the point.
[[nodiscard]] constexpr auto
spot_falloff(double cosine,
             double scale,
             double offset) noexcept -> double
{
    const double t = std::clamp(cosine * scale + offset, 0.0, 1.0);
    return t * t;
}

} // namespace gfx::renderer::shading
