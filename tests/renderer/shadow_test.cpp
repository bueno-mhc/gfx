// Cascaded shadows' geometry on the CPU (gfx.renderer:shadowing) against closed forms and brute force: the split scheme, the
// smallest spheres around a frustum's slices, the light's basis, cascades kept on the texel grid as the camera moves (their texels
// land on the same places of the world: no shimmering), the cascade's matrix and culling planes; and the scene's shadow settings.
#include <gtest/gtest.h>

import std;
import gfx;
import gfx.core.math;
import gfx.renderer;

namespace
{

using namespace gfx;
using namespace gfx::renderer;
namespace shading = gfx::renderer::shading;
using shading::Double3;

auto
along(const WorldPoint& point,
      Double3 axis) -> double
{
    return point.x * axis.x + point.y * axis.y + point.z * axis.z;
}

auto
distance_between(const WorldPoint& a,
                 const WorldPoint& b) -> double
{
    return std::hypot(a.x - b.x, a.y - b.y, a.z - b.z);
}

TEST(ShadowTest, CascadeSplitsBlendUniformAndLogarithmicSplits)
{
    const std::array uniform = shadowing::cascade_splits(1.0, 101.0, 4, 0.0);
    const std::array logarithmic = shadowing::cascade_splits(1.0, 101.0, 4, 1.0);
    const std::array blended = shadowing::cascade_splits(1.0, 101.0, 4, 0.75);
    for (std::uint32_t index = 0; index <= 4; ++index)
    {
        EXPECT_NEAR(uniform[index], 1.0 + 25.0 * index, 1.0e-12);
        EXPECT_NEAR(logarithmic[index], std::pow(101.0, index / 4.0), 1.0e-9);
        EXPECT_NEAR(blended[index], 0.25 * uniform[index] + 0.75 * logarithmic[index], 1.0e-9);
        if (index > 0)
        {
            EXPECT_GT(blended[index], blended[index - 1]);
        }
    }
    // Fewer cascades: the unused splits sit on the far depth.
    const std::array two = shadowing::cascade_splits(0.5, 40.0, 2, 0.5);
    EXPECT_EQ(two[0], 0.5);
    EXPECT_EQ(two[2], 40.0);
    EXPECT_EQ(two[3], 40.0);
    EXPECT_EQ(two[4], 40.0);
    const std::array one = shadowing::cascade_splits(0.5, 40.0, 1, 0.5);
    EXPECT_EQ(one[1], 40.0);
}

TEST(ShadowTest, SliceSpheresHoldTheirSlicesAndAreAsSmallAsAnyOnTheAxis)
{
    std::mt19937 generator{20261225};
    std::uniform_real_distribution<double> unit{0.0, 1.0};
    for (std::uint32_t trial = 0; trial < 200; ++trial)
    {
        const double near_depth = 0.05 + 20.0 * unit(generator);
        const double far_depth = near_depth * (1.01 + 30.0 * unit(generator));
        const double tangent_x = 0.05 + 1.5 * unit(generator);
        const double tangent_y = 0.05 + 1.5 * unit(generator);
        const bool perspective = trial % 4 != 3;
        const shadowing::SliceSphere sphere = perspective ? shadowing::perspective_slice_sphere(near_depth, far_depth, tangent_x, tangent_y)
                                                          : shadowing::orthographic_slice_sphere(near_depth, far_depth, tangent_x, tangent_y);
        // The radius of a sphere centered on the axis at depth z holding the slice's 8 corners.
        const auto radius_at = [&](double z)
        {
            double radius = 0.0;
            for (const double depth : {near_depth, far_depth})
            {
                const double half_x = perspective ? depth * tangent_x : tangent_x;
                const double half_y = perspective ? depth * tangent_y : tangent_y;
                radius = std::max(radius, std::sqrt((depth - z) * (depth - z) + half_x * half_x + half_y * half_y));
            }
            return radius;
        };
        EXPECT_LE(radius_at(sphere.depth), sphere.radius * (1.0 + 1.0e-12) + 1.0e-12) << trial;
        // No center on the axis does better (the radius is convex in z: a fine search finds its least value).
        double smallest = std::numeric_limits<double>::max();
        for (std::uint32_t step = 0; step <= 20000; ++step)
        {
            smallest = std::min(smallest, radius_at(2.0 * far_depth * step / 20000.0));
        }
        EXPECT_LE(sphere.radius, smallest * (1.0 + 1.0e-6)) << trial;
    }
}

TEST(ShadowTest, LightBasesAreRightHandedAndOrthonormal)
{
    std::mt19937 generator{7};
    std::normal_distribution<double> normal{};
    std::vector<Double3> directions{{.y = 1.0}, {.y = -1.0}, {.x = 0.01, .y = 0.9999}, {.x = 1.0}, {.z = -1.0}};
    for (std::uint32_t trial = 0; trial < 100; ++trial)
    {
        directions.push_back({.x = normal(generator), .y = normal(generator), .z = normal(generator)});
    }
    for (const Double3 direction : directions)
    {
        const shadowing::LightBasis basis = shadowing::light_basis(direction);
        const Double3 toward = shading::normalized(direction);
        EXPECT_NEAR(shading::dot(basis.toward, toward), 1.0, 1.0e-12);
        for (const Double3 axis : {basis.right, basis.up, basis.toward})
        {
            EXPECT_NEAR(shading::dot(axis, axis), 1.0, 1.0e-12);
        }
        EXPECT_NEAR(shading::dot(basis.right, basis.up), 0.0, 1.0e-12);
        EXPECT_NEAR(shading::dot(basis.right, basis.toward), 0.0, 1.0e-12);
        EXPECT_NEAR(shading::dot(basis.up, basis.toward), 0.0, 1.0e-12);
        // right × up = toward.
        const Double3 cross{.x = basis.right.y * basis.up.z - basis.right.z * basis.up.y,
                            .y = basis.right.z * basis.up.x - basis.right.x * basis.up.z,
                            .z = basis.right.x * basis.up.y - basis.right.y * basis.up.x};
        EXPECT_NEAR(shading::dot(cross, basis.toward), 1.0, 1.0e-12);
    }
}

TEST(ShadowTest, CascadesStayOnTheTexelGridAsTheCameraMoves)
{
    // A slice's sphere drifting by fractions of a texel, far from the world's origin: the fitted cascade holds the sphere with the
    // margin to spare (the shading's filter and biases), its center
    // stays on the light's texel grid, and a fixed point of the world lands on the same place within a texel in every frame (its
    // texel coordinate changes by whole texels only).
    const shadowing::LightBasis basis = shadowing::light_basis({.x = 0.35, .y = 0.8, .z = 0.5});
    constexpr std::uint32_t RESOLUTION = 1024;
    constexpr double RADIUS = 12.5;
    constexpr double MARGIN = 5.5;
    const WorldPoint start{.x = 1.0e6 + 0.123, .y = 3.0, .z = -2.0e6 + 0.456};
    const WorldPoint fixed{.x = 1.0e6 + 4.0, .y = 0.5, .z = -2.0e6 - 3.0};
    std::optional<std::array<double, 2>> first_texel{};
    for (std::uint32_t frame = 0; frame < 64; ++frame)
    {
        const WorldPoint center{.x = start.x + 0.0137 * frame, .y = start.y + 0.0021 * frame, .z = start.z - 0.0093 * frame};
        const shadowing::CascadeFit fit = shadowing::fit_cascade(center, RADIUS, basis, RESOLUTION, MARGIN);
        EXPECT_NEAR(fit.texel_size, 2.0 * fit.radius / RESOLUTION, 1.0e-12);
        EXPECT_LE(distance_between(fit.center, center) + RADIUS, fit.radius - MARGIN * fit.texel_size) << frame;
        EXPECT_GT(distance_between(fit.center, center) + RADIUS, fit.radius - (MARGIN + 1.0) * fit.texel_size) << frame; // no larger than that
        for (const Double3 axis : {basis.right, basis.up, basis.toward})
        {
            const double texels = along(fit.center, axis) / fit.texel_size;
            EXPECT_NEAR(texels, std::round(texels), 1.0e-4) << frame;
        }
        // The fixed point's texel coordinate (from the cascade's corner).
        const std::array<double, 2> texel{(along(fixed, basis.right) - along(fit.center, basis.right) + fit.radius) / fit.texel_size,
                                          (along(fit.center, basis.up) - along(fixed, basis.up) + fit.radius) / fit.texel_size};
        if (!first_texel)
        {
            first_texel = texel;
        }
        for (std::size_t axis = 0; axis < 2; ++axis)
        {
            const double moved = texel[axis] - (*first_texel)[axis];
            EXPECT_NEAR(moved, std::round(moved), 1.0e-4) << frame;
        }

        // The cascade's matrix (relative to an origin near the camera): the sphere's light-space box onto [-1, 1] across and
        // [0, 1] in depth, 1 toward the light; the point's place in it as computed above.
        const WorldPoint origin = center.snapped(16.0);
        const GpuShadowCascade record = shadowing::cascade_record(fit, basis, origin);
        const auto project = [&](const WorldPoint& point) -> std::array<double, 3>
        {
            const std::array<double, 3> relative{point.x - origin.x, point.y - origin.y, point.z - origin.z};
            std::array<double, 4> clip{};
            for (std::size_t row = 0; row < 4; ++row)
            {
                clip[row] = record.view_projection[12 + row];
                for (std::size_t column = 0; column < 3; ++column)
                {
                    clip[row] += record.view_projection[column * 4 + row] * relative[column];
                }
            }
            return {clip[0] / clip[3], clip[1] / clip[3], clip[2] / clip[3]};
        };
        const auto offset = [&](Double3 axis, double distance)
        {
            return WorldPoint{.x = fit.center.x + axis.x * distance, .y = fit.center.y + axis.y * distance, .z = fit.center.z + axis.z * distance};
        };
        EXPECT_NEAR(project(offset(basis.right, fit.radius))[0], 1.0, 1.0e-5);
        EXPECT_NEAR(project(offset(basis.up, fit.radius))[1], -1.0, 1.0e-5); // +Y down
        EXPECT_NEAR(project(offset(basis.toward, fit.radius))[2], 1.0, 1.0e-5);
        EXPECT_NEAR(project(offset(basis.toward, -fit.radius))[2], 0.0, 1.0e-5);
        const std::array<double, 3> projected = project(fixed);
        EXPECT_NEAR((projected[0] * 0.5 + 0.5) * RESOLUTION, texel[0], 2.0e-3);
        EXPECT_NEAR((projected[1] * 0.5 + 0.5) * RESOLUTION, texel[1], 2.0e-3);
        EXPECT_NEAR(record.depth_scale, 0.5 / fit.radius, 1.0e-6);
    }
}

TEST(ShadowTest, CascadePlanesHoldTheSphereAndLeaveTheLightSideOpen)
{
    const shadowing::LightBasis basis = shadowing::light_basis({.x = -0.2, .y = 0.9, .z = 0.3});
    const WorldPoint origin{.x = 2048.0, .z = -1024.0};
    const shadowing::CascadeFit fit = shadowing::fit_cascade({.x = 2050.0, .y = 1.0, .z = -1030.0}, 6.0, basis, 512);
    const std::array<float, 24> planes = shadowing::cascade_planes(fit, basis, origin);
    // The culling's test: a sphere is kept when it is on the inner side of every plane, or crosses it.
    const auto kept = [&](Double3 offset, double radius)
    {
        const double x = fit.center.x - origin.x + offset.x;
        const double y = fit.center.y - origin.y + offset.y;
        const double z = fit.center.z - origin.z + offset.z;
        for (std::size_t plane = 0; plane < 6; ++plane)
        {
            if (planes[plane * 4] * x + planes[plane * 4 + 1] * y + planes[plane * 4 + 2] * z + planes[plane * 4 + 3] + radius < 0.0)
            {
                return false;
            }
        }
        return true;
    };
    const auto scaled = [](Double3 axis, double distance) { return Double3{.x = axis.x * distance, .y = axis.y * distance, .z = axis.z * distance}; };
    EXPECT_TRUE(kept({}, 0.1));
    EXPECT_TRUE(kept(scaled(basis.right, fit.radius * 0.99), 0.0));
    EXPECT_TRUE(kept(scaled(basis.toward, 1000.0), 0.5)); // between the cascade and the light: casts into it
    EXPECT_FALSE(kept(scaled(basis.toward, -fit.radius - 1.0), 0.5)); // beyond the far side
    EXPECT_FALSE(kept(scaled(basis.up, fit.radius + 1.0), 0.5));
    EXPECT_FALSE(kept(scaled(basis.right, -fit.radius - 1.0), 0.5));
    EXPECT_TRUE(kept(scaled(basis.right, -fit.radius - 0.4), 0.5)); // crosses the side
}

TEST(ShadowSceneTest, OneDirectionalLightCastsShadowsWithCheckedSettings)
{
    Scene scene{};
    EXPECT_FALSE(scene.shadowed_light().is_valid());
    const LightDescription sun{.kind = LightKind::DIRECTIONAL, .direction = {.y = -1.0F}, .intensity = 1000.0F, .shadow = {.enabled = true}};
    const LightHandle first = scene.add_light(sun);
    EXPECT_EQ(scene.shadowed_light(), first);
    // A second shadowed light is refused, naming the subsystem; the first keeps its shadows through its own updates.
    try
    {
        (void)scene.add_light(sun);
        ADD_FAILURE() << "a second shadowed light was accepted";
    }
    catch (const InvalidUsageError& error)
    {
        EXPECT_NE(std::string_view{error.what()}.find("SHADOWS"), std::string_view::npos) << error.what();
    }
    LightDescription brighter = sun;
    brighter.intensity = 2000.0F;
    scene.update_light(first, brighter);
    EXPECT_EQ(scene.shadowed_light(), first);
    // Lights without shadows come and go; one takes the shadows once the first gives them up.
    LightDescription plain = sun;
    plain.shadow.enabled = false;
    const LightHandle second = scene.add_light(plain);
    EXPECT_THROW(scene.update_light(second, sun), InvalidUsageError);
    scene.update_light(first, plain);
    EXPECT_FALSE(scene.shadowed_light().is_valid());
    scene.update_light(second, sun);
    EXPECT_EQ(scene.shadowed_light(), second);
    scene.remove_light(second);
    EXPECT_FALSE(scene.shadowed_light().is_valid());

    // Settings out of range are refused.
    const auto refused = [&scene](LightDescription light)
    {
        EXPECT_THROW((void)scene.add_light(light), InvalidUsageError) << to_string(light.kind);
    };
    LightDescription point{.kind = LightKind::POINT, .intensity = 10.0F, .shadow = {.enabled = true}};
    refused(point);
    for (const std::uint32_t cascades : {0U, RENDERER_MAXIMUM_CASCADES + 1})
    {
        LightDescription light = sun;
        light.shadow.cascades = cascades;
        refused(light);
    }
    for (const std::uint32_t resolution : {32U, 16384U})
    {
        LightDescription light = sun;
        light.shadow.resolution = resolution;
        refused(light);
    }
    for (const float distance : {0.0F, std::numeric_limits<float>::infinity()})
    {
        LightDescription light = sun;
        light.shadow.distance = distance;
        refused(light);
    }
    LightDescription light = sun;
    light.shadow.filter_radius = 9.0F;
    refused(light);
    light = sun;
    light.shadow.cascade_blend = 0.6F;
    refused(light);
    light = sun;
    light.shadow.normal_bias = -1.0F;
    refused(light);
    light = sun;
    light.shadow.split_blend = 1.5F;
    refused(light);
    light = sun; // the filter and the biases would take more than half of the cascade
    light.shadow.resolution = 64;
    light.shadow.normal_bias = 9.0F;
    light.shadow.depth_bias = 4.0F;
    refused(light); // 4 × (1.5 + 4 + 9 + 2.5) = 68 > 64
    light.shadow.normal_bias = 1.5F;
    light.shadow.depth_bias = 1.0F;
    scene.remove_light(scene.add_light(light)); // 4 × (1.5 + 1 + 1.5 + 2.5) = 26 of 64: accepted
    EXPECT_FALSE(scene.shadowed_light().is_valid());
}

} // namespace
