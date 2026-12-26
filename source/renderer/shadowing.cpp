/// @file shadowing.cpp
/// @brief Cascaded shadow maps' geometry (gfx.renderer:shadowing).
module gfx.renderer;

import std;
import gfx.renderer.enums;
import gfx.renderer.records;

namespace gfx::renderer::shadowing
{

namespace
{

using shading::Double3;

[[nodiscard]] auto
cross(Double3 a,
      Double3 b) noexcept -> Double3
{
    return {.x = a.y * b.z - a.z * b.y, .y = a.z * b.x - a.x * b.z, .z = a.x * b.y - a.y * b.x};
}

[[nodiscard]] auto
relative(const WorldPoint& point,
         const WorldPoint& origin) noexcept -> Double3
{
    return {.x = point.x - origin.x, .y = point.y - origin.y, .z = point.z - origin.z};
}

[[nodiscard]] auto
world_dot(const WorldPoint& point,
          Double3 axis) noexcept -> double
{
    return point.x * axis.x + point.y * axis.y + point.z * axis.z;
}

} // namespace

auto
cascade_splits(double near_depth,
               double far_depth,
               std::uint32_t cascades,
               double blend) noexcept -> std::array<double, RENDERER_MAXIMUM_CASCADES + 1>
{
    std::array<double, RENDERER_MAXIMUM_CASCADES + 1> splits{};
    const std::uint32_t count = std::clamp(cascades, 1U, RENDERER_MAXIMUM_CASCADES);
    splits[0] = near_depth;
    for (std::uint32_t index = 1; index < count; ++index)
    {
        const double share = static_cast<double>(index) / static_cast<double>(count);
        const double uniform = near_depth + (far_depth - near_depth) * share;
        const double logarithmic = near_depth * std::pow(far_depth / near_depth, share);
        splits[index] = uniform + (logarithmic - uniform) * blend;
    }
    for (std::uint32_t index = count; index <= RENDERER_MAXIMUM_CASCADES; ++index)
    {
        splits[index] = far_depth;
    }
    return splits;
}

auto
perspective_slice_sphere(double near_depth,
                         double far_depth,
                         double tangent_x,
                         double tangent_y) noexcept -> SliceSphere
{
    // Corners at depth d lie √k d from the axis (k = tan²x + tan²y). A center at depth z on the axis is as far from the near
    // corners as from the far ones where (z − n)² + k n² = (f − z)² + k f², that is z = (n + f)(1 + k) / 2; beyond the far plane
    // the far corners alone decide (center on the far plane).
    const double k = tangent_x * tangent_x + tangent_y * tangent_y;
    const double depth = std::min((near_depth + far_depth) * (1.0 + k) * 0.5, far_depth);
    const double far_side = std::hypot(far_depth - depth, far_depth * std::sqrt(k));
    const double near_side = std::hypot(depth - near_depth, near_depth * std::sqrt(k));
    return {.depth = depth, .radius = std::max(far_side, near_side)};
}

auto
orthographic_slice_sphere(double near_depth,
                          double far_depth,
                          double half_width,
                          double half_height) noexcept -> SliceSphere
{
    const double half_depth = 0.5 * (far_depth - near_depth);
    return {.depth = 0.5 * (near_depth + far_depth), .radius = std::sqrt(half_depth * half_depth + half_width * half_width + half_height * half_height)};
}

auto
light_basis(Double3 toward_light) noexcept -> LightBasis
{
    const Double3 toward = shading::normalized(toward_light);
    const Double3 reference = std::abs(toward.y) < 0.99 ? Double3{.y = 1.0} : Double3{.z = -1.0};
    const Double3 right = shading::normalized(cross(reference, toward));
    const Double3 up = cross(toward, right);
    return {.right = right, .up = up, .toward = toward};
}

auto
fit_cascade(const WorldPoint& center,
            double radius,
            const LightBasis& basis,
            std::uint32_t resolution,
            double margin_texels) noexcept -> CascadeFit
{
    // Grown so that moving the center by up to half a texel along each axis (< one texel) keeps the given sphere inside with the
    // margin to spare: R − (margin + 1) × 2R / size = radius.
    const double size = static_cast<double>(resolution);
    const double grown = radius * size / (size - 2.0 * (margin_texels + 1.0));
    const double texel = 2.0 * grown / size;
    const auto snap = [texel](double value) { return std::round(value / texel) * texel; };
    WorldPoint snapped = center;
    for (const Double3 axis : {basis.right, basis.up, basis.toward})
    {
        const double along = world_dot(center, axis);
        const double moved = snap(along) - along;
        snapped.x += axis.x * moved;
        snapped.y += axis.y * moved;
        snapped.z += axis.z * moved;
    }
    return {.center = snapped, .radius = grown, .texel_size = texel};
}

auto
cascade_record(const CascadeFit& fit,
               const LightBasis& basis,
               const WorldPoint& origin) noexcept -> GpuShadowCascade
{
    const Double3 center = relative(fit.center, origin);
    const double radius = fit.radius;
    const double cx = shading::dot(center, basis.right);
    const double cy = shading::dot(center, basis.up);
    const double cz = shading::dot(center, basis.toward);
    // Rows: x = right / R, y = −up / R (+Y down), depth = 0.5 + toward / 2R (reversed: 1 toward the light); stored by columns.
    const std::array<std::array<double, 4>, 4> rows{{
        {basis.right.x / radius, basis.right.y / radius, basis.right.z / radius, -cx / radius},
        {-basis.up.x / radius, -basis.up.y / radius, -basis.up.z / radius, cy / radius},
        {basis.toward.x * 0.5 / radius, basis.toward.y * 0.5 / radius, basis.toward.z * 0.5 / radius, 0.5 - cz * 0.5 / radius},
        {0.0, 0.0, 0.0, 1.0},
    }};
    GpuShadowCascade record{};
    for (std::size_t column = 0; column < 4; ++column)
    {
        for (std::size_t row = 0; row < 4; ++row)
        {
            record.view_projection[column * 4 + row] = static_cast<float>(rows[row][column]);
        }
    }
    record.center = {static_cast<float>(center.x), static_cast<float>(center.y), static_cast<float>(center.z)};
    record.radius = static_cast<float>(radius);
    record.texel_size = static_cast<float>(fit.texel_size);
    record.depth_scale = static_cast<float>(0.5 / radius);
    return record;
}

auto
cascade_planes(const CascadeFit& fit,
               const LightBasis& basis,
               const WorldPoint& origin) noexcept -> std::array<float, 24>
{
    const Double3 center = relative(fit.center, origin);
    const double radius = fit.radius;
    std::array<float, 24> planes{};
    const auto set = [&planes](std::size_t index, Double3 normal, double w)
    {
        planes[index * 4 + 0] = static_cast<float>(normal.x);
        planes[index * 4 + 1] = static_cast<float>(normal.y);
        planes[index * 4 + 2] = static_cast<float>(normal.z);
        planes[index * 4 + 3] = static_cast<float>(w);
    };
    const auto negated = [](Double3 axis) { return Double3{.x = -axis.x, .y = -axis.y, .z = -axis.z}; };
    const double cx = shading::dot(center, basis.right);
    const double cy = shading::dot(center, basis.up);
    const double cz = shading::dot(center, basis.toward);
    set(0, basis.right, radius - cx);
    set(1, negated(basis.right), radius + cx);
    set(2, basis.up, radius - cy);
    set(3, negated(basis.up), radius + cy);
    set(4, basis.toward, radius - cz);         // the far side (away from the light)
    set(5, Double3{}, 3.0e38);                 // no near side: everything toward the light may cast into the sphere
    return planes;
}

} // namespace gfx::renderer::shadowing
