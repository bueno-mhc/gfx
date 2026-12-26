/// @file
/// @brief The probe volumes' CPU references (gfx/renderer/probes.glsl, renderer_probes.glsl).
module gfx.renderer;

import std;
import gfx.renderer.enums;

namespace gfx::renderer
{

namespace
{

auto
sign_of(float value) noexcept -> float
{
    return value >= 0.0F ? 1.0F : -1.0F;
}

auto
normalized(std::array<float, 3> value) noexcept -> std::array<float, 3>
{
    const float size = std::sqrt(value[0] * value[0] + value[1] * value[1] + value[2] * value[2]);
    return {value[0] / size, value[1] / size, value[2] / size};
}

} // namespace

auto
probe_ray_rotation(std::uint64_t frame) noexcept -> std::array<float, 4>
{
    // A random unit quaternion (Shoemake 1992) from three numbers of a hash of the frame.
    std::uint64_t state = frame * 0x9E3779B97F4A7C15ULL + 0xD1B54A32D192ED03ULL;
    const auto next = [&state]
    {
        state ^= state >> 30U;
        state *= 0xBF58476D1CE4E5B9ULL;
        state ^= state >> 27U;
        state *= 0x94D049BB133111EBULL;
        state ^= state >> 31U;
        return static_cast<double>(state >> 11U) * 0x1.0p-53;
    };
    const double u1 = next();
    const double u2 = next();
    const double u3 = next();
    const double a = std::sqrt(1.0 - u1);
    const double b = std::sqrt(u1);
    const double tau = 2.0 * std::numbers::pi;
    return {static_cast<float>(a * std::sin(tau * u2)), static_cast<float>(a * std::cos(tau * u2)), static_cast<float>(b * std::sin(tau * u3)),
            static_cast<float>(b * std::cos(tau * u3))};
}

auto
probe_ray_direction(std::uint32_t index,
                    std::uint32_t count,
                    const std::array<float, 4>& rotation) noexcept -> std::array<float, 3>
{
    constexpr float GOLDEN = 0.6180339887498949F;
    constexpr float TAU = 2.0F * std::numbers::pi_v<float>;
    const float turns = static_cast<float>(index) * GOLDEN;
    const float phi = TAU * (turns - std::floor(turns));
    const float cos_theta = 1.0F - (2.0F * static_cast<float>(index) + 1.0F) / static_cast<float>(count);
    const float sin_theta = std::sqrt(std::clamp(1.0F - cos_theta * cos_theta, 0.0F, 1.0F));
    const std::array<float, 3> d{std::cos(phi) * sin_theta, std::sin(phi) * sin_theta, cos_theta};
    // v + w t + q × t, t = 2 q × v.
    const std::array<float, 3> q{rotation[0], rotation[1], rotation[2]};
    const auto cross = [](const std::array<float, 3>& a, const std::array<float, 3>& b) -> std::array<float, 3>
    { return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; };
    std::array<float, 3> t = cross(q, d);
    t = {2.0F * t[0], 2.0F * t[1], 2.0F * t[2]};
    const std::array<float, 3> qt = cross(q, t);
    return {d[0] + rotation[3] * t[0] + qt[0], d[1] + rotation[3] * t[1] + qt[1], d[2] + rotation[3] * t[2] + qt[2]};
}

auto
probe_octahedral(const std::array<float, 3>& direction) noexcept -> std::array<float, 2>
{
    const float sum = std::abs(direction[0]) + std::abs(direction[1]) + std::abs(direction[2]);
    const std::array<float, 3> n{direction[0] / sum, direction[1] / sum, direction[2] / sum};
    if (n[2] < 0.0F)
    {
        return {(1.0F - std::abs(n[1])) * sign_of(n[0]), (1.0F - std::abs(n[0])) * sign_of(n[1])};
    }
    return {n[0], n[1]};
}

auto
probe_direction(const std::array<float, 2>& uv) noexcept -> std::array<float, 3>
{
    std::array<float, 3> n{uv[0], uv[1], 1.0F - std::abs(uv[0]) - std::abs(uv[1])};
    if (n[2] < 0.0F)
    {
        const float x = n[0];
        n[0] = (1.0F - std::abs(n[1])) * sign_of(x);
        n[1] = (1.0F - std::abs(x)) * sign_of(n[1]);
    }
    return normalized(n);
}

auto
probe_border_source(std::uint32_t x,
                    std::uint32_t y,
                    std::uint32_t interior) noexcept -> std::array<std::uint32_t, 2>
{
    const std::uint32_t last = interior + 1;
    const bool left = x == 0;
    const bool right = x == last;
    const bool top = y == 0;
    const bool bottom = y == last;
    if ((left || right) && (top || bottom))
    {
        return {left ? interior : 1U, top ? interior : 1U};
    }
    if (top || bottom)
    {
        return {last - x, top ? 1U : interior};
    }
    if (left || right)
    {
        return {left ? 1U : interior, last - y};
    }
    return {x, y};
}

auto
probe_texel_direction(std::uint32_t x,
                      std::uint32_t y,
                      std::uint32_t interior) noexcept -> std::array<float, 3>
{
    const float size = static_cast<float>(interior);
    return probe_direction({(static_cast<float>(x) - 0.5F) / size * 2.0F - 1.0F, (static_cast<float>(y) - 0.5F) / size * 2.0F - 1.0F});
}

} // namespace gfx::renderer
