/// @file
/// @brief The CPU references of the screen-space effects (renderer_ambient_occlusion.comp operation by operation, in float).
module;

module gfx.renderer;

import std;

namespace gfx::renderer
{

namespace
{

using Float3 = std::array<float, 3>;

constexpr std::array<std::uint32_t, 16> SLICE_PATTERN{0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
constexpr std::array<std::uint32_t, 16> STEP_PATTERN{5, 12, 3, 10, 0, 9, 14, 7, 11, 2, 6, 13, 8, 15, 4, 1};

auto add(Float3 a, Float3 b) -> Float3
{
    return {a[0] + b[0], a[1] + b[1], a[2] + b[2]};
}

auto subtract(Float3 a, Float3 b) -> Float3
{
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}

auto scale(Float3 a, float s) -> Float3
{
    return {a[0] * s, a[1] * s, a[2] * s};
}

auto dot(Float3 a, Float3 b) -> float
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

auto cross(Float3 a, Float3 b) -> Float3
{
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

auto length(Float3 a) -> float
{
    return std::sqrt(dot(a, a));
}

auto normalize(Float3 a) -> Float3
{
    return scale(a, 1.0F / length(a));
}

/// Column-major matrix (four floats a column) times (point, 1).
auto transform(const std::array<float, 16>& matrix,
               Float3 point) -> std::array<float, 4>
{
    std::array<float, 4> result{};
    for (std::size_t row = 0; row < 4; ++row)
    {
        result[row] = matrix[row] * point[0] + matrix[4 + row] * point[1] + matrix[8 + row] * point[2] + matrix[12 + row];
    }
    return result;
}

auto depth_position(const GpuView& view,
                    std::int32_t x,
                    std::int32_t y,
                    float depth) -> Float3
{
    const float device_x = (static_cast<float>(x) + 0.5F) / static_cast<float>(view.width) * 2.0F - 1.0F;
    const float device_y = (static_cast<float>(y) + 0.5F) / static_cast<float>(view.height) * 2.0F - 1.0F;
    std::array<float, 4> point{};
    const std::array<float, 4> input{device_x, device_y, depth, 1.0F};
    for (std::size_t row = 0; row < 4; ++row)
    {
        point[row] = view.inverse_view_projection[row] * input[0] + view.inverse_view_projection[4 + row] * input[1] +
                     view.inverse_view_projection[8 + row] * input[2] + view.inverse_view_projection[12 + row] * input[3];
    }
    return {point[0] / point[3], point[1] / point[3], point[2] / point[3]};
}

auto pixel_depth(const ScreenSpaceImages& images,
                 std::int32_t x,
                 std::int32_t y) -> float
{
    return images.depth[static_cast<std::size_t>(y) * images.width + static_cast<std::size_t>(x)];
}

auto pixel_normal(const ScreenSpaceImages& images,
                  std::int32_t x,
                  std::int32_t y) -> Float3
{
    const std::size_t at = (static_cast<std::size_t>(y) * images.width + static_cast<std::size_t>(x)) * 4;
    return normalize({images.normal[at], images.normal[at + 1], images.normal[at + 2]});
}

auto inside(const ScreenSpaceImages& images,
            std::int32_t x,
            std::int32_t y) -> bool
{
    return x >= 0 && y >= 0 && x < static_cast<std::int32_t>(images.width) && y < static_cast<std::int32_t>(images.height);
}

} // namespace

auto
ambient_occlusion_horizons(const GpuView& view,
                           const ScreenSpaceImages& images,
                           std::uint32_t x,
                           std::uint32_t y) -> float
{
    // The pixel's position, the direction to the camera, its normal and the slices' screen axes.
    const auto px = static_cast<std::int32_t>(x);
    const auto py = static_cast<std::int32_t>(y);
    const float depth = pixel_depth(images, px, py);
    if (depth <= 0.0F)
    {
        return 1.0F;
    }
    const Float3 position = depth_position(view, px, py, depth);
    const bool orthographic = (view.flags & GPU_VIEW_ORTHOGRAPHIC) != 0;
    const Float3 camera = view.camera_position;
    const Float3 direction_to_camera = orthographic ? scale(view.camera_forward, -1.0F) : normalize(subtract(camera, position));
    const Float3 normal = pixel_normal(images, px, py);
    const Float3 right = view.camera_right;
    const Float3 down = view.camera_down;
    const float radius = view.ambient_occlusion_radius;

    // The radius's length on the screen.
    const std::array<float, 4> center = transform(view.view_projection, position);
    const std::array<float, 4> aside = transform(view.view_projection, add(position, scale(right, radius)));
    const float radius_pixels = std::abs(aside[0] / aside[3] - center[0] / center[3]) * 0.5F * static_cast<float>(view.width);
    if (!(radius_pixels >= 1.0F))
    {
        return 1.0F;
    }

    const std::uint32_t pattern = (x & 3U) + 4U * (y & 3U);
    const float slice_turn = static_cast<float>(SLICE_PATTERN[pattern]) / 16.0F;
    const float step_turn = static_cast<float>(STEP_PATTERN[pattern]) / 16.0F;
    const float center_x = static_cast<float>(x) + 0.5F;
    const float center_y = static_cast<float>(y) + 0.5F;
    float visibility = 0.0F;
    for (std::uint32_t slice = 0; slice < RENDERER_AO_SLICES; ++slice)
    {
        // The slice: its direction on the screen and in the world, the normal projected onto its plane.
        const float angle = std::numbers::pi_v<float> * (static_cast<float>(slice) + slice_turn) / static_cast<float>(RENDERER_AO_SLICES);
        const float direction_x = std::cos(angle);
        const float direction_y = std::sin(angle);
        const Float3 along = add(scale(right, direction_x), scale(down, direction_y));
        const Float3 ortho = subtract(along, scale(direction_to_camera, dot(along, direction_to_camera)));
        const Float3 axis = normalize(cross(ortho, direction_to_camera));
        const Float3 projected = subtract(normal, scale(axis, dot(normal, axis)));
        const float projected_length = length(projected);
        if (!(projected_length > 1.0e-6F))
        {
            continue;
        }
        const float cosine_normal = std::clamp(dot(projected, direction_to_camera) / projected_length, -1.0F, 1.0F);
        const float normal_angle = (dot(projected, ortho) < 0.0F ? -1.0F : 1.0F) * std::acos(cosine_normal);

        // The highest horizon on each side.
        const std::array<float, 2> lowest{-std::sin(normal_angle), std::sin(normal_angle)};
        std::array<float, 2> highest = lowest;
        for (std::uint32_t side = 0; side < 2; ++side)
        {
            const float side_sign = side == 0 ? 1.0F : -1.0F;
            for (std::uint32_t step = 0; step < RENDERER_AO_STEPS; ++step)
            {
                const float t = (static_cast<float>(step) + step_turn) / static_cast<float>(RENDERER_AO_STEPS);
                const float distance_pixels = 1.0F + (radius_pixels - 1.0F) * (t * t);
                const auto sample_x = static_cast<std::int32_t>(std::floor(center_x + side_sign * direction_x * distance_pixels));
                const auto sample_y = static_cast<std::int32_t>(std::floor(center_y + side_sign * direction_y * distance_pixels));
                if (!inside(images, sample_x, sample_y))
                {
                    break;
                }
                const float sample_depth = pixel_depth(images, sample_x, sample_y);
                if (sample_depth <= 0.0F)
                {
                    continue;
                }
                const Float3 delta = subtract(depth_position(view, sample_x, sample_y, sample_depth), position);
                const float sample_distance = length(delta);
                if (!(sample_distance > 1.0e-6F) || dot(delta, normal) <= RENDERER_TANGENT_PLANE_TOLERANCE * sample_distance)
                {
                    continue; // in or below the tangent plane: occludes nothing
                }
                const float weight = std::clamp((radius - sample_distance) / (0.4F * radius), 0.0F, 1.0F);
                const float cosine = lowest[side] + (dot(delta, direction_to_camera) / sample_distance - lowest[side]) * weight;
                highest[side] = std::max(highest[side], cosine);
            }
        }

        // The cosine-weighted visibility between the horizons, clamped to the hemisphere around the projected normal.
        const float h_plus = std::acos(std::clamp(highest[0], -1.0F, 1.0F));
        const float h_minus = std::acos(std::clamp(highest[1], -1.0F, 1.0F));
        const float half_pi = 0.5F * std::numbers::pi_v<float>;
        const float h1 = normal_angle + std::max(-h_minus - normal_angle, -half_pi);
        const float h2 = normal_angle + std::min(h_plus - normal_angle, half_pi);
        const float sine_n = std::sin(normal_angle);
        const float cosine_n = std::cos(normal_angle);
        const float part = 0.25F * (-std::cos(2.0F * h1 - normal_angle) + cosine_n + 2.0F * h1 * sine_n) +
                           0.25F * (-std::cos(2.0F * h2 - normal_angle) + cosine_n + 2.0F * h2 * sine_n);
        visibility += projected_length * part;
    }
    return std::clamp(visibility / static_cast<float>(RENDERER_AO_SLICES), 0.0F, 1.0F);
}

auto
ambient_occlusion_blur(const GpuView& view,
                       const ScreenSpaceImages& images,
                       std::span<const float> horizons,
                       std::uint32_t x,
                       std::uint32_t y) -> float
{
    // The pixels of the 4 × 4 block on the pixel's plane (within 2 % of its distance), averaged.
    const auto px = static_cast<std::int32_t>(x);
    const auto py = static_cast<std::int32_t>(y);
    const float depth = pixel_depth(images, px, py);
    if (depth <= 0.0F)
    {
        return 1.0F;
    }
    const Float3 position = depth_position(view, px, py, depth);
    const Float3 normal = pixel_normal(images, px, py);
    const float tolerance = 0.02F * length(subtract(view.camera_position, position));
    float total = 0.0F;
    float weights = 0.0F;
    for (std::int32_t dy = -2; dy <= 1; ++dy)
    {
        for (std::int32_t dx = -2; dx <= 1; ++dx)
        {
            const std::int32_t nx = px + dx;
            const std::int32_t ny = py + dy;
            if (!inside(images, nx, ny))
            {
                continue;
            }
            const float neighbor_depth = pixel_depth(images, nx, ny);
            if (neighbor_depth <= 0.0F)
            {
                continue;
            }
            const Float3 offset = subtract(depth_position(view, nx, ny, neighbor_depth), position);
            if (std::abs(dot(offset, normal)) <= tolerance)
            {
                total += horizons[static_cast<std::size_t>(ny) * images.width + static_cast<std::size_t>(nx)];
                weights += 1.0F;
            }
        }
    }
    return weights > 0.0F ? total / weights : 1.0F;
}

} // namespace gfx::renderer
