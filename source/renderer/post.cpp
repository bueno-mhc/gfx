/// @file
/// @brief The CPU references of the renderer's post-processing (post.cppm).
module;

module gfx.renderer;

import std;
import gfx.renderer.enums;
import :post;

namespace gfx::renderer
{

namespace
{

/// @brief @p matrix (rows) times @p color.
auto
multiply(const std::array<std::array<float, 3>, 3>& matrix,
         LinearColor color) noexcept -> LinearColor
{
    LinearColor result{};
    for (std::size_t row = 0; row < 3; ++row)
    {
        result[row] = matrix[row][0] * color[0] + matrix[row][1] * color[1] + matrix[row][2] * color[2];
    }
    return result;
}

/// AgX's inset matrix (rows; Wrensch's GLSL lists its columns).
constexpr std::array<std::array<float, 3>, 3> AGX_INSET{{{0.842479062253094F, 0.0784335999999992F, 0.0792237451477643F},
                                                         {0.0423282422610123F, 0.878468636469772F, 0.0791661274605434F},
                                                         {0.0423756549057051F, 0.0784336F, 0.879142973793104F}}};

/// AgX's outset matrix (rows).
constexpr std::array<std::array<float, 3>, 3> AGX_OUTSET{{{1.19687900512017F, -0.0980208811401368F, -0.0990297440797205F},
                                                          {-0.0528968517574562F, 1.15190312990417F, -0.0989611768448433F},
                                                          {-0.0529716355144438F, -0.0980434501171241F, 1.15107367264116F}}};

/// ITU-R BT.2087: BT.709 to BT.2020 (rows).
constexpr std::array<std::array<float, 3>, 3> BT709_TO_BT2020{{{0.627403895934699F, 0.329283038377884F, 0.043313065687417F},
                                                               {0.069097289358232F, 0.919540395075459F, 0.011362315566309F},
                                                               {0.016391438875150F, 0.088013307877226F, 0.895595253247624F}}};

constexpr float PQ_M1 = 2610.0F / 16384.0F;
constexpr float PQ_M2 = 2523.0F / 4096.0F * 128.0F;
constexpr float PQ_C1 = 3424.0F / 4096.0F;
constexpr float PQ_C2 = 2413.0F / 4096.0F * 32.0F;
constexpr float PQ_C3 = 2392.0F / 4096.0F * 32.0F;

/// AgX's log2 encoding range (stops).
constexpr float AGX_MINIMUM_EV = -12.47393F;
constexpr float AGX_MAXIMUM_EV = 4.026069F;

} // namespace

auto
tonemap_aces_fitted(LinearColor color) noexcept -> LinearColor
{
    for (float& value : color)
    {
        value = std::clamp((value * (2.51F * value + 0.03F)) / (value * (2.43F * value + 0.59F) + 0.14F), 0.0F, 1.0F);
    }
    return color;
}

auto
tonemap_agx(LinearColor color) noexcept -> LinearColor
{
    color = multiply(AGX_INSET, color);
    for (float& value : color)
    {
        // log2 of a value at or below 0 is −∞ (or NaN): clamped to the range's bottom as the GLSL clamp does.
        const float encoded = value > 0.0F ? std::clamp(std::log2(value), AGX_MINIMUM_EV, AGX_MAXIMUM_EV) : AGX_MINIMUM_EV;
        const float x = (encoded - AGX_MINIMUM_EV) / (AGX_MAXIMUM_EV - AGX_MINIMUM_EV);
        const float x2 = x * x;
        const float x4 = x2 * x2;
        value = 15.5F * x4 * x2 - 40.14F * x4 * x + 31.96F * x4 - 6.868F * x2 * x + 0.4298F * x2 + 0.1191F * x - 0.00232F;
    }
    color = multiply(AGX_OUTSET, color);
    for (float& value : color)
    {
        value = std::pow(std::clamp(value, 0.0F, 1.0F), 2.2F);
    }
    return color;
}

auto
tonemap_pbr_neutral(LinearColor color) noexcept -> LinearColor
{
    constexpr float START_COMPRESSION = 0.8F - 0.04F;
    constexpr float DESATURATION = 0.15F;
    const float smallest = std::min({color[0], color[1], color[2]});
    const float offset = smallest < 0.08F ? smallest - 6.25F * smallest * smallest : 0.04F;
    for (float& value : color)
    {
        value -= offset;
    }
    const float peak = std::max({color[0], color[1], color[2]});
    if (peak < START_COMPRESSION)
    {
        return color;
    }
    constexpr float D = 1.0F - START_COMPRESSION;
    const float new_peak = 1.0F - D * D / (peak + D - START_COMPRESSION);
    const float scale = new_peak / peak;
    const float g = 1.0F - 1.0F / (DESATURATION * (peak - new_peak) + 1.0F);
    for (float& value : color)
    {
        value *= scale;
        value = value + (new_peak - value) * g;
    }
    return color;
}

auto
tonemap(Tonemapper tonemapper,
        LinearColor color) noexcept -> LinearColor
{
    switch (tonemapper)
    {
        case Tonemapper::NONE:
            for (float& value : color)
            {
                value = std::clamp(value, 0.0F, 1.0F);
            }
            return color;
        case Tonemapper::ACES_FITTED:
            return tonemap_aces_fitted(color);
        case Tonemapper::AGX:
            return tonemap_agx(color);
        case Tonemapper::PBR_NEUTRAL:
            return tonemap_pbr_neutral(color);
    }
    return color;
}

auto
encode_srgb(float linear) noexcept -> float
{
    return linear <= 0.0031308F ? linear * 12.92F : 1.055F * std::pow(linear, 1.0F / 2.4F) - 0.055F;
}

auto
encode_pq(float nits) noexcept -> float
{
    const float y = std::pow(std::clamp(nits / PQ_MAXIMUM_LUMINANCE, 0.0F, 1.0F), PQ_M1);
    return std::pow((PQ_C1 + PQ_C2 * y) / (1.0F + PQ_C3 * y), PQ_M2);
}

auto
decode_pq(float signal) noexcept -> float
{
    const float e = std::pow(std::clamp(signal, 0.0F, 1.0F), 1.0F / PQ_M2);
    return PQ_MAXIMUM_LUMINANCE * std::pow(std::max(e - PQ_C1, 0.0F) / (PQ_C2 - PQ_C3 * e), 1.0F / PQ_M1);
}

auto
display_mapping(float signal,
                float peak_nits) noexcept -> float
{
    const float maximum = encode_pq(peak_nits);
    const float knee = 1.5F * maximum - 0.5F;
    if (signal < knee)
    {
        return signal;
    }
    const float t = (signal - knee) / (1.0F - knee);
    const float t2 = t * t;
    const float t3 = t2 * t;
    return (2.0F * t3 - 3.0F * t2 + 1.0F) * knee + (t3 - 2.0F * t2 + t) * (1.0F - knee) + (-2.0F * t3 + 3.0F * t2) * maximum;
}

auto
bt709_to_bt2020(LinearColor color) noexcept -> LinearColor
{
    return multiply(BT709_TO_BT2020, color);
}

auto
encode_output(OutputEncoding encoding,
              Tonemapper tonemapper,
              LinearColor exposed,
              float paper_white,
              float peak_luminance) noexcept -> LinearColor
{
    if (encoding == OutputEncoding::SRGB)
    {
        LinearColor mapped = tonemap(tonemapper, exposed);
        for (float& value : mapped)
        {
            value = encode_srgb(value);
        }
        return mapped;
    }
    // Nits, the largest component brought within the display (the others scaled with it: the hue kept).
    LinearColor nits{};
    for (std::size_t channel = 0; channel < 3; ++channel)
    {
        nits[channel] = std::max(exposed[channel], 0.0F) * paper_white;
    }
    const float largest = std::max({nits[0], nits[1], nits[2]});
    if (largest > 0.0F)
    {
        const float mapped = decode_pq(display_mapping(encode_pq(largest), peak_luminance));
        const float scale = mapped / largest;
        for (float& value : nits)
        {
            value *= scale;
        }
    }
    if (encoding == OutputEncoding::SCRGB)
    {
        for (float& value : nits)
        {
            value /= SCRGB_REFERENCE_WHITE;
        }
        return nits;
    }
    LinearColor wide = bt709_to_bt2020(nits);
    for (float& value : wide)
    {
        value = encode_pq(std::max(value, 0.0F));
    }
    return wide;
}

auto
grading_shaper(float linear) noexcept -> float
{
    return linear <= 0.0F ? 0.0F : (std::log2(linear) + 15.0F) / 23.0F;
}

auto
grading_unshaper(float coordinate) noexcept -> float
{
    return std::exp2(coordinate * 23.0F - 15.0F);
}

auto
identity_grading_lut(std::uint32_t size) -> std::vector<float>
{
    std::vector<float> entries(std::size_t{size} * size * size * 3);
    const float last = static_cast<float>(size - 1);
    for (std::uint32_t blue = 0; blue < size; ++blue)
    {
        for (std::uint32_t green = 0; green < size; ++green)
        {
            for (std::uint32_t red = 0; red < size; ++red)
            {
                const std::size_t texel = ((std::size_t{blue} * size + green) * size + red) * 3;
                entries[texel + 0] = static_cast<float>(red) / last;
                entries[texel + 1] = static_cast<float>(green) / last;
                entries[texel + 2] = static_cast<float>(blue) / last;
            }
        }
    }
    return entries;
}

auto
graded(std::span<const float> lut,
       std::uint32_t size,
       LinearColor color) noexcept -> LinearColor
{
    std::array<float, 3> place{};
    std::array<std::uint32_t, 3> low{};
    std::array<float, 3> t{};
    for (std::size_t channel = 0; channel < 3; ++channel)
    {
        place[channel] = std::clamp(grading_shaper(color[channel]), 0.0F, 1.0F) * static_cast<float>(size - 1);
        low[channel] = std::min(static_cast<std::uint32_t>(place[channel]), size - 2);
        t[channel] = place[channel] - static_cast<float>(low[channel]);
    }
    const auto texel = [&](std::uint32_t dx, std::uint32_t dy, std::uint32_t dz)
    {
        const std::size_t index = ((std::size_t{low[2] + dz} * size + (low[1] + dy)) * size + (low[0] + dx)) * 3;
        return LinearColor{lut[index], lut[index + 1], lut[index + 2]};
    };
    const auto lerp = [](LinearColor a, LinearColor b, float weight)
    {
        return LinearColor{a[0] + (b[0] - a[0]) * weight, a[1] + (b[1] - a[1]) * weight, a[2] + (b[2] - a[2]) * weight};
    };
    const LinearColor x00 = lerp(texel(0, 0, 0), texel(1, 0, 0), t[0]);
    const LinearColor x10 = lerp(texel(0, 1, 0), texel(1, 1, 0), t[0]);
    const LinearColor x01 = lerp(texel(0, 0, 1), texel(1, 0, 1), t[0]);
    const LinearColor x11 = lerp(texel(0, 1, 1), texel(1, 1, 1), t[0]);
    const LinearColor encoded = lerp(lerp(x00, x10, t[1]), lerp(x01, x11, t[1]), t[2]);
    return LinearColor{grading_unshaper(encoded[0]), grading_unshaper(encoded[1]), grading_unshaper(encoded[2])};
}

auto
vignette_factor(std::uint32_t x,
                std::uint32_t y,
                std::uint32_t width,
                std::uint32_t height,
                float vignette) noexcept -> float
{
    const float dx = static_cast<float>(x) + 0.5F - static_cast<float>(width) * 0.5F;
    const float dy = static_cast<float>(y) + 0.5F - static_cast<float>(height) * 0.5F;
    const float half_width = static_cast<float>(width) * 0.5F;
    const float half_height = static_cast<float>(height) * 0.5F;
    const float r = std::sqrt(dx * dx + dy * dy) / std::sqrt(half_width * half_width + half_height * half_height);
    const float k2 = 1.0F / std::sqrt(1.0F - vignette) - 1.0F;
    const float falloff = 1.0F + k2 * r * r;
    return 1.0F / (falloff * falloff);
}

auto
grain_noise(std::uint32_t x,
            std::uint32_t y,
            std::uint32_t frame) noexcept -> float
{
    std::uint32_t value = x * 1973U + y * 9277U + frame * 26699U;
    value ^= value >> 16U;
    value *= 0x7feb352dU;
    value ^= value >> 15U;
    value *= 0x846ca68bU;
    value ^= value >> 16U;
    return static_cast<float>(value >> 8U) / 16777216.0F;
}

auto
luminance(LinearColor color) noexcept -> float
{
    return 0.2126F * color[0] + 0.7152F * color[1] + 0.0722F * color[2];
}

auto
exposure_bin(float value,
             float minimum_log2,
             float maximum_log2) noexcept -> std::int32_t
{
    if (!(value > 0.0F) || !std::isfinite(value))
    {
        return -1;
    }
    const float place = (std::log2(value) - minimum_log2) / (maximum_log2 - minimum_log2) * static_cast<float>(RENDERER_EXPOSURE_BINS);
    return static_cast<std::int32_t>(std::clamp(place, 0.0F, static_cast<float>(RENDERER_EXPOSURE_BINS - 1)));
}

auto
metered_log2_luminance(std::span<const std::uint32_t> histogram,
                       float minimum_log2,
                       float maximum_log2,
                       float low,
                       float high) noexcept -> float
{
    float total = 0.0F;
    for (const std::uint32_t count : histogram)
    {
        total += static_cast<float>(count);
    }
    if (total == 0.0F)
    {
        return std::numeric_limits<float>::quiet_NaN();
    }
    // Each bin's pixels counted only where they fall between the two fractions of the sorted pixels.
    const float first = low * total;
    const float last = high * total;
    const float width = (maximum_log2 - minimum_log2) / static_cast<float>(RENDERER_EXPOSURE_BINS);
    float below = 0.0F;
    float weight = 0.0F;
    float sum = 0.0F;
    for (std::size_t bin = 0; bin < histogram.size(); ++bin)
    {
        const float count = static_cast<float>(histogram[bin]);
        const float kept = std::max(std::min(below + count, last) - std::max(below, first), 0.0F);
        sum += kept * (minimum_log2 + (static_cast<float>(bin) + 0.5F) * width);
        weight += kept;
        below += count;
    }
    return weight > 0.0F ? sum / weight : std::numeric_limits<float>::quiet_NaN();
}

auto
target_ev100(float metered_log2,
             float compensation,
             float minimum_ev100,
             float maximum_ev100) noexcept -> float
{
    return std::clamp(metered_log2 + 3.0F - compensation, minimum_ev100, maximum_ev100);
}

auto
adapted_ev100(float current,
              float target,
              float seconds,
              float to_light,
              float to_dark) noexcept -> float
{
    const float rate = target > current ? to_light : to_dark;
    return current + (target - current) * (1.0F - std::exp(-rate * seconds));
}

auto
focal_length(float vertical_field_of_view,
             float sensor_height) noexcept -> float
{
    return sensor_height * 0.5F / std::tan(vertical_field_of_view * 0.5F);
}

auto
circle_of_confusion_scale(float focal_length,
                          float f_number,
                          float focus_distance,
                          float pixels_per_meter) noexcept -> float
{
    return focal_length * focal_length / (f_number * (focus_distance - focal_length)) * pixels_per_meter;
}

auto
circle_of_confusion(float distance,
                    float scale,
                    float focus_distance,
                    float maximum_radius) noexcept -> float
{
    const float circle = distance >= RENDERER_DEPTH_OF_FIELD_FAR ? scale : scale * ((distance - focus_distance) / distance);
    return std::clamp(circle, -maximum_radius, maximum_radius);
}

} // namespace gfx::renderer
