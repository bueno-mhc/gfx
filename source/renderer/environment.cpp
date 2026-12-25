/// @file environment.cpp
/// @brief The CPU reference of image-based lighting (gfx.renderer:environment), step for step as the shaders compute it.
module gfx.renderer;

import std;
import gfx.renderer.enums;

namespace gfx::renderer::environment
{

namespace
{

using shading::Double3;

[[nodiscard]] constexpr auto
add(Double3 a,
    Double3 b) noexcept -> Double3
{
    return {.x = a.x + b.x, .y = a.y + b.y, .z = a.z + b.z};
}

[[nodiscard]] constexpr auto
scale(Double3 a,
      double factor) noexcept -> Double3
{
    return {.x = a.x * factor, .y = a.y * factor, .z = a.z * factor};
}

[[nodiscard]] constexpr auto
cross(Double3 a,
      Double3 b) noexcept -> Double3
{
    return {.x = a.y * b.z - a.z * b.y, .y = a.z * b.x - a.x * b.z, .z = a.x * b.y - a.y * b.x};
}

/// The area term of a texel's solid angle (the integral of the face's solid angle from its center to (x, y)).
[[nodiscard]] auto
area_term(double x,
          double y) noexcept -> double
{
    return std::atan2(x * y, std::sqrt(x * x + y * y + 1.0));
}

} // namespace

auto
cube_direction(std::uint32_t face,
               double s,
               double t) noexcept -> shading::Double3
{
    const double a = 2.0 * s - 1.0;
    const double b = 2.0 * t - 1.0;
    Double3 direction{};
    switch (face)
    {
        case 0:
            direction = {.x = 1.0, .y = -b, .z = -a};
            break;
        case 1:
            direction = {.x = -1.0, .y = -b, .z = a};
            break;
        case 2:
            direction = {.x = a, .y = 1.0, .z = b};
            break;
        case 3:
            direction = {.x = a, .y = -1.0, .z = -b};
            break;
        case 4:
            direction = {.x = a, .y = -b, .z = 1.0};
            break;
        default:
            direction = {.x = -a, .y = -b, .z = -1.0};
            break;
    }
    return shading::normalized(direction);
}

auto
cube_coordinates(shading::Double3 direction) noexcept -> CubeCoordinates
{
    const double x = std::abs(direction.x);
    const double y = std::abs(direction.y);
    const double z = std::abs(direction.z);
    CubeCoordinates coordinates{};
    double sc = 0.0;
    double tc = 0.0;
    double major = 0.0;
    if (x >= y && x >= z)
    {
        coordinates.face = direction.x >= 0.0 ? 0U : 1U;
        sc = direction.x >= 0.0 ? -direction.z : direction.z;
        tc = -direction.y;
        major = x;
    }
    else if (y >= z)
    {
        coordinates.face = direction.y >= 0.0 ? 2U : 3U;
        sc = direction.x;
        tc = direction.y >= 0.0 ? direction.z : -direction.z;
        major = y;
    }
    else
    {
        coordinates.face = direction.z >= 0.0 ? 4U : 5U;
        sc = direction.z >= 0.0 ? direction.x : -direction.x;
        tc = -direction.y;
        major = z;
    }
    coordinates.s = 0.5 * (sc / major + 1.0);
    coordinates.t = 0.5 * (tc / major + 1.0);
    return coordinates;
}

auto
texel_solid_angle(std::uint32_t x,
                  std::uint32_t y,
                  std::uint32_t size) noexcept -> double
{
    const double inverse = 1.0 / static_cast<double>(size);
    const double x0 = 2.0 * static_cast<double>(x) * inverse - 1.0;
    const double y0 = 2.0 * static_cast<double>(y) * inverse - 1.0;
    const double x1 = x0 + 2.0 * inverse;
    const double y1 = y0 + 2.0 * inverse;
    return area_term(x0, y0) - area_term(x0, y1) - area_term(x1, y0) + area_term(x1, y1);
}

auto
Cube::texel(std::uint32_t level,
            std::uint32_t face,
            std::uint32_t x,
            std::uint32_t y) const noexcept -> shading::Double3
{
    const std::uint32_t width = std::max(size >> level, 1U);
    return levels[level][(static_cast<std::size_t>(face) * width + y) * width + x];
}

auto
Cube::sample(shading::Double3 direction,
             double level) const noexcept -> shading::Double3
{
    const CubeCoordinates coordinates = cube_coordinates(direction);
    const auto bilinear = [&](std::uint32_t at) -> Double3
    {
        const std::uint32_t width = std::max(size >> at, 1U);
        const double x = coordinates.s * static_cast<double>(width) - 0.5;
        const double y = coordinates.t * static_cast<double>(width) - 0.5;
        const double fx = std::floor(x);
        const double fy = std::floor(y);
        const double across = x - fx;
        const double down = y - fy;
        const auto clamped = [width](double value) { return static_cast<std::uint32_t>(std::clamp(value, 0.0, static_cast<double>(width - 1))); };
        const std::uint32_t x0 = clamped(fx);
        const std::uint32_t x1 = clamped(fx + 1.0);
        const std::uint32_t y0 = clamped(fy);
        const std::uint32_t y1 = clamped(fy + 1.0);
        const Double3 top = add(scale(texel(at, coordinates.face, x0, y0), 1.0 - across), scale(texel(at, coordinates.face, x1, y0), across));
        const Double3 bottom = add(scale(texel(at, coordinates.face, x0, y1), 1.0 - across), scale(texel(at, coordinates.face, x1, y1), across));
        return add(scale(top, 1.0 - down), scale(bottom, down));
    };
    const double last = static_cast<double>(levels.size() - 1);
    const double clamped = std::clamp(level, 0.0, last);
    const auto lower = static_cast<std::uint32_t>(std::floor(clamped));
    const std::uint32_t upper = std::min(lower + 1U, static_cast<std::uint32_t>(levels.size() - 1));
    const double fraction = clamped - static_cast<double>(lower);
    return add(scale(bilinear(lower), 1.0 - fraction), scale(bilinear(upper), fraction));
}

auto
downsampled(const Cube& cube,
            std::uint32_t level) -> std::vector<shading::Double3>
{
    const std::uint32_t width = std::max(cube.size >> level, 1U);
    std::vector<Double3> values(static_cast<std::size_t>(width) * width * 6);
    for (std::uint32_t face = 0; face < 6; ++face)
    {
        for (std::uint32_t y = 0; y < width; ++y)
        {
            for (std::uint32_t x = 0; x < width; ++x)
            {
                const Double3 sum = add(add(cube.texel(level - 1, face, 2 * x, 2 * y), cube.texel(level - 1, face, 2 * x + 1, 2 * y)),
                                        add(cube.texel(level - 1, face, 2 * x, 2 * y + 1), cube.texel(level - 1, face, 2 * x + 1, 2 * y + 1)));
                values[(static_cast<std::size_t>(face) * width + y) * width + x] = scale(sum, 0.25);
            }
        }
    }
    return values;
}

auto
prefiltered(const Cube& source,
            shading::Double3 direction,
            double roughness) noexcept -> shading::Double3
{
    // A mirror reflects the source as it is (its 128 samples would all fall within the texel's footprint).
    if (roughness <= 0.0)
    {
        return source.sample(direction, 0.0);
    }
    const double alpha = shading::alpha_of(roughness);
    const double a2 = alpha * alpha;
    const Double3 up = std::abs(direction.z) < 0.999 ? Double3{.z = 1.0} : Double3{.x = 1.0};
    const Double3 tangent = shading::normalized(cross(up, direction));
    const Double3 bitangent = cross(direction, tangent);
    const double texel = 4.0 * shading::PI / (6.0 * static_cast<double>(source.size) * static_cast<double>(source.size));
    const double last = static_cast<double>(source.levels.size() - 1);
    Double3 sum{};
    double weight = 0.0;
    for (std::uint32_t index = 0; index < RENDERER_PREFILTER_SAMPLES; ++index)
    {
        const auto [u, v] = shading::hammersley(index, RENDERER_PREFILTER_SAMPLES);
        const double phi = 2.0 * shading::PI * u;
        const double cos_theta = std::sqrt((1.0 - v) / (1.0 + (a2 - 1.0) * v));
        const double sin_theta = std::sqrt(std::max(1.0 - cos_theta * cos_theta, 0.0));
        const Double3 half_vector = add(add(scale(tangent, sin_theta * std::cos(phi)), scale(bitangent, sin_theta * std::sin(phi))), scale(direction, cos_theta));
        const double n_dot_h = shading::dot(direction, half_vector);
        const Double3 light = add(scale(half_vector, 2.0 * n_dot_h), scale(direction, -1.0));
        const double n_dot_l = shading::dot(direction, light);
        if (n_dot_l <= 0.0)
        {
            continue;
        }
        // n = v: the half vector's density over light directions is D / 4.
        const double density = shading::ggx_distribution(cos_theta, alpha) / 4.0;
        const double solid_angle = 1.0 / (static_cast<double>(RENDERER_PREFILTER_SAMPLES) * density);
        const double level = std::clamp(0.5 * std::log2(solid_angle / texel) + 1.0, 0.0, last);
        sum = add(sum, scale(source.sample(light, level), n_dot_l));
        weight += n_dot_l;
    }
    return scale(sum, 1.0 / weight);
}

auto
harmonics(shading::Double3 direction) noexcept -> std::array<double, RENDERER_SH_COEFFICIENTS>
{
    const double x = direction.x;
    const double y = direction.y;
    const double z = direction.z;
    return {0.282095, 0.488603 * y, 0.488603 * z, 0.488603 * x, 1.092548 * x * y, 1.092548 * y * z, 0.315392 * (3.0 * z * z - 1.0),
            1.092548 * x * z, 0.546274 * (x * x - y * y)};
}

auto
irradiance_coefficients(const Cube& cube,
                        std::uint32_t level) -> std::array<shading::Double3, RENDERER_SH_COEFFICIENTS>
{
    std::array<Double3, RENDERER_SH_COEFFICIENTS> coefficients{};
    const std::uint32_t width = std::max(cube.size >> level, 1U);
    for (std::uint32_t face = 0; face < 6; ++face)
    {
        for (std::uint32_t y = 0; y < width; ++y)
        {
            for (std::uint32_t x = 0; x < width; ++x)
            {
                const Double3 direction = cube_direction(face, (static_cast<double>(x) + 0.5) / static_cast<double>(width),
                                                         (static_cast<double>(y) + 0.5) / static_cast<double>(width));
                const Double3 radiance = scale(cube.texel(level, face, x, y), texel_solid_angle(x, y, width));
                const std::array<double, RENDERER_SH_COEFFICIENTS> basis = harmonics(direction);
                for (std::size_t index = 0; index < coefficients.size(); ++index)
                {
                    coefficients[index] = add(coefficients[index], scale(radiance, basis[index]));
                }
            }
        }
    }
    // The clamped cosine's coefficients per order: π, 2π/3, π/4.
    constexpr std::array<double, RENDERER_SH_COEFFICIENTS> COSINE{shading::PI,
                                                                  2.0 * shading::PI / 3.0,
                                                                  2.0 * shading::PI / 3.0,
                                                                  2.0 * shading::PI / 3.0,
                                                                  shading::PI / 4.0,
                                                                  shading::PI / 4.0,
                                                                  shading::PI / 4.0,
                                                                  shading::PI / 4.0,
                                                                  shading::PI / 4.0};
    for (std::size_t index = 0; index < coefficients.size(); ++index)
    {
        coefficients[index] = scale(coefficients[index], COSINE[index]);
    }
    return coefficients;
}

auto
irradiance(const std::array<shading::Double3, RENDERER_SH_COEFFICIENTS>& coefficients,
           shading::Double3 normal) noexcept -> shading::Double3
{
    const std::array<double, RENDERER_SH_COEFFICIENTS> basis = harmonics(normal);
    Double3 sum{};
    for (std::size_t index = 0; index < coefficients.size(); ++index)
    {
        sum = add(sum, scale(coefficients[index], basis[index]));
    }
    return sum;
}

} // namespace gfx::renderer::environment
