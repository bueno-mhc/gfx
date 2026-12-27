// Depth of field and motion blur (render-design.md R11c) on every GPU of the machine, with the validation layers and synchronization
// validation: the circles of confusion against the thin lens, both gathers against CPU references of the shaders' operations from the
// read-back images, the properties the designs promise (sharp surfaces in focus, blurred foregrounds spilling over, no background over
// a sharper surface, a still picture unchanged to the bit, streaks over the shutter, still foregrounds sharp over moving backgrounds),
// refusals, a picture and the passes' cost.
#include <gtest/gtest.h>

#include "lit_reader.hpp"

import render_graph_examples.image;

namespace
{

using namespace gfx::tests::renderer_gpu;
using namespace gfx::tests::renderer_lit;
using render_graph_examples::RgbaImage;

class BlurGpuTest : public RendererGpuTest
{
protected:
    /// The test renderer's description with room for the scenes' squares.
    [[nodiscard]] static auto blur_description() -> RendererDescription
    {
        RendererDescription description = renderer_description();
        description.scene.maximum_materials = 256;
        description.scene.maximum_instances = std::max(description.scene.maximum_instances, 256U);
        return description;
    }
};

INSTANTIATE_TEST_SUITE_P(Gpu,
                         BlurGpuTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

constexpr Extent EXTENT{.width = 192, .height = 128, .depth = 1};

/// A view from the origin down −z: no light, no ambient light, black where nothing is drawn, no tonemapping.
auto
blur_view(Extent extent = EXTENT) -> ViewDescription
{
    ViewDescription view{.camera = test_camera({}, {.z = -1.0F}, static_cast<float>(extent.width) / static_cast<float>(extent.height)),
                         .extent = extent,
                         .culling = CullingMode::FRUSTUM,
                         .ambient = {},
                         .background = {},
                         .debug_name = "blur test view"};
    view.tonemapper = Tonemapper::NONE;
    return view;
}

/// An emissive rectangle facing the camera (the unit cube flattened) centered at @p center, @p width × @p height meters, emitting
/// @p color; returns its instance.
auto
add_rectangle(Scene& scene,
              MeshHandle cube,
              Vector3 center,
              float width,
              float height,
              Vector3 color) -> InstanceHandle
{
    const MaterialHandle material = scene.add_material({.base_color = {.x = 0.0F, .y = 0.0F, .z = 0.0F, .w = 1.0F}, .emissive = color, .roughness = 1.0F});
    return scene.add_instance({.mesh = cube,
                               .material = material,
                               .transform = {.translation = {.x = center.x, .y = center.y, .z = center.z}, .scale = {.x = width, .y = height, .z = 0.01F}}});
}

/// The linear distance of reversed depths in the renderer's clip conventions for @p projection: (depth × a + b) / (depth × c + e),
/// as views.cpp computes it.
auto
distance_rows(const camera::CameraProjection& projection) -> std::array<float, 4>
{
    const Matrix4 matrix = camera::projection_matrix(camera::CameraDescription{
        .projection = projection,
        .clip = {.depth_range = gfx::physics::DepthRange::ZERO_TO_ONE, .reversed_depth = true, .y_axis = camera::NormalizedDeviceYAxis::DOWN}});
    std::array<float, 4> rows{-matrix.columns[3].w, matrix.columns[3].z, -matrix.columns[2].w, matrix.columns[2].z};
    if (rows[2] * 0.5F + rows[3] < 0.0F)
    {
        for (float& value : rows)
        {
            value = -value;
        }
    }
    return rows;
}

auto
linear_distance(float depth,
                const std::array<float, 4>& rows) -> float
{
    const float denominator = depth * rows[2] + rows[3];
    return denominator > 0.0F ? std::min((depth * rows[0] + rows[1]) / denominator, RENDERER_DEPTH_OF_FIELD_FAR) : RENDERER_DEPTH_OF_FIELD_FAR;
}

/// Floats of a read-back RG32 or R32 image.
auto
floats_of(const ImageReader& reader) -> std::vector<float>
{
    return reader.floats();
}

/// The depth-of-field gather on the CPU (renderer_depth_of_field.comp's modes 1 and 2, operation for operation): RGBA colors and RG
/// circles of a view @p extent wide, shown in their whole extent.
auto
depth_of_field_reference(const std::vector<float>& color,
                         const std::vector<float>& circles,
                         Extent extent) -> std::vector<float>
{
    const std::uint32_t tile = RENDERER_DEPTH_OF_FIELD_TILE;
    const std::uint32_t tiles_wide = (extent.width + tile - 1) / tile;
    const std::uint32_t tiles_high = (extent.height + tile - 1) / tile;
    std::vector<float> tiles(std::size_t{tiles_wide} * tiles_high, 0.0F);
    for (std::uint32_t y = 0; y < extent.height; ++y)
    {
        for (std::uint32_t x = 0; x < extent.width; ++x)
        {
            float& largest = tiles[std::size_t{y / tile} * tiles_wide + x / tile];
            largest = std::max(largest, std::abs(circles[(std::size_t{y} * extent.width + x) * 2]));
        }
    }
    const auto disk = depth_of_field_disk();
    std::vector<float> result(color.size(), 0.0F);
    const auto at = [&](std::int32_t x, std::int32_t y) { return std::size_t{static_cast<std::uint32_t>(y)} * extent.width + static_cast<std::uint32_t>(x); };
    for (std::int32_t y = 0; y < static_cast<std::int32_t>(extent.height); ++y)
    {
        for (std::int32_t x = 0; x < static_cast<std::int32_t>(extent.width); ++x)
        {
            float radius = 0.0F;
            for (std::int32_t dy = -1; dy <= 1; ++dy)
            {
                for (std::int32_t dx = -1; dx <= 1; ++dx)
                {
                    const std::int32_t tx = std::clamp(x / static_cast<std::int32_t>(tile) + dx, 0, static_cast<std::int32_t>(tiles_wide) - 1);
                    const std::int32_t ty = std::clamp(y / static_cast<std::int32_t>(tile) + dy, 0, static_cast<std::int32_t>(tiles_high) - 1);
                    radius = std::max(radius, tiles[static_cast<std::size_t>(ty) * tiles_wide + static_cast<std::size_t>(tx)]);
                }
            }
            const std::size_t own_index = at(x, y);
            const std::array<float, 3> own{color[own_index * 4], color[own_index * 4 + 1], color[own_index * 4 + 2]};
            std::array<float, 3> out = own;
            if (!(radius < 0.5F))
            {
                const float own_size = std::abs(circles[own_index * 2]);
                const float near = circles[own_index * 2 + 1] * (1.0F - RENDERER_DEPTH_OF_FIELD_DEPTH_MARGIN);
                float background_weight = 1.0F / std::max(own_size * own_size, 0.25F);
                std::array<float, 3> background{own[0] * background_weight, own[1] * background_weight, own[2] * background_weight};
                float foreground_weight = 0.0F;
                std::array<float, 3> foreground{};
                float coverage_sum = 0.0F;
                const float share = radius * radius / static_cast<float>(RENDERER_DEPTH_OF_FIELD_SAMPLES);
                for (std::uint32_t index = 0; index < RENDERER_DEPTH_OF_FIELD_SAMPLES; ++index)
                {
                    const float sx = disk[index][0] * radius;
                    const float sy = disk[index][1] * radius;
                    const std::int32_t px = std::clamp(x + static_cast<std::int32_t>(std::floor(sx + 0.5F)), 0, static_cast<std::int32_t>(extent.width) - 1);
                    const std::int32_t py = std::clamp(y + static_cast<std::int32_t>(std::floor(sy + 0.5F)), 0, static_cast<std::int32_t>(extent.height) - 1);
                    const auto fx = static_cast<float>(px - x);
                    const auto fy = static_cast<float>(py - y);
                    const float distance_to = std::sqrt(fx * fx + fy * fy);
                    const std::size_t place = at(px, py);
                    const bool in_front = circles[place * 2 + 1] < near;
                    const float size = in_front ? std::abs(circles[place * 2]) : std::min(std::abs(circles[place * 2]), own_size);
                    const float coverage = std::clamp(size - distance_to + 0.5F, 0.0F, 1.0F);
                    const float weight = coverage / std::max(size * size, 0.25F);
                    for (std::size_t channel = 0; channel < 3; ++channel)
                    {
                        (in_front ? foreground : background)[channel] += color[place * 4 + channel] * weight;
                    }
                    (in_front ? foreground_weight : background_weight) += weight;
                    coverage_sum += in_front ? weight * share : 0.0F;
                }
                const float opacity = std::min(coverage_sum, 1.0F);
                for (std::size_t channel = 0; channel < 3; ++channel)
                {
                    const float behind = background[channel] / background_weight;
                    out[channel] = foreground_weight > 0.0F ? behind * (1.0F - opacity) + (foreground[channel] / foreground_weight) * opacity : behind;
                }
            }
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                result[own_index * 4 + channel] = out[channel];
            }
        }
    }
    return result;
}

/// The render pixel a shown pixel of a picture @p shown wide reads when the view rendered at @p render (the shaders' operation).
auto
render_index(std::int32_t x,
             std::int32_t y,
             Extent shown,
             Extent render) -> std::size_t
{
    const auto rx = std::min(static_cast<std::uint32_t>((static_cast<float>(x) + 0.5F) * static_cast<float>(render.width) / static_cast<float>(shown.width)),
                             render.width - 1);
    const auto ry = std::min(static_cast<std::uint32_t>((static_cast<float>(y) + 0.5F) * static_cast<float>(render.height) / static_cast<float>(shown.height)),
                             render.height - 1);
    return std::size_t{ry} * shown.width + rx;
}

/// The motion-blur gather on the CPU (renderer_motion_blur.comp's modes 0 and 1, operation for operation): RGBA colors of the shown
/// picture @p extent, motions (render pixels) and reversed depths of the view rendered at @p render, all in images @p extent wide.
auto
motion_blur_reference(const std::vector<float>& color,
                      const std::vector<float>& motion,
                      const std::vector<float>& depth,
                      Extent extent,
                      Extent render,
                      const std::array<float, 4>& rows,
                      float velocity_scale,
                      float maximum_radius) -> std::vector<float>
{
    const auto width = static_cast<std::int32_t>(extent.width);
    const auto height = static_cast<std::int32_t>(extent.height);
    const auto index_of = [&](std::int32_t x, std::int32_t y) { return static_cast<std::size_t>(y) * extent.width + static_cast<std::size_t>(x); };
    const auto velocity = [&](std::int32_t x, std::int32_t y)
    {
        const std::size_t index = render_index(x, y, extent, render);
        const std::array<float, 2> scaled{motion[index * 4] * velocity_scale, motion[index * 4 + 1] * velocity_scale};
        const float size = std::sqrt(scaled[0] * scaled[0] + scaled[1] * scaled[1]);
        return size > maximum_radius ? std::array<float, 2>{scaled[0] * (maximum_radius / size), scaled[1] * (maximum_radius / size)} : scaled;
    };
    const std::int32_t tile = RENDERER_MOTION_BLUR_TILE;
    const std::int32_t tiles_wide = (width + tile - 1) / tile;
    const std::int32_t tiles_high = (height + tile - 1) / tile;
    std::vector<std::array<float, 2>> tiles(static_cast<std::size_t>(tiles_wide * tiles_high));
    for (std::int32_t ty = 0; ty < tiles_high; ++ty)
    {
        for (std::int32_t tx = 0; tx < tiles_wide; ++tx)
        {
            std::array<float, 2> longest{};
            float longest_size = 0.0F;
            for (std::int32_t y = ty * tile; y < std::min((ty + 1) * tile, height); ++y)
            {
                for (std::int32_t x = tx * tile; x < std::min((tx + 1) * tile, width); ++x)
                {
                    const std::array<float, 2> v = velocity(x, y);
                    const float size = v[0] * v[0] + v[1] * v[1];
                    if (size > longest_size)
                    {
                        longest = v;
                        longest_size = size;
                    }
                }
            }
            tiles[static_cast<std::size_t>(ty * tiles_wide + tx)] = longest;
        }
    }
    const auto smoothstep = [](float edge0, float edge1, float x)
    {
        const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0F, 1.0F);
        return t * t * (3.0F - 2.0F * t);
    };
    std::vector<float> result(color.size(), 0.0F);
    for (std::int32_t y = 0; y < height; ++y)
    {
        for (std::int32_t x = 0; x < width; ++x)
        {
            std::array<float, 2> dominant{};
            float dominant_size = 0.0F;
            for (std::int32_t dy = -1; dy <= 1; ++dy)
            {
                for (std::int32_t dx = -1; dx <= 1; ++dx)
                {
                    const std::int32_t tx = std::clamp(x / tile + dx, 0, tiles_wide - 1);
                    const std::int32_t ty = std::clamp(y / tile + dy, 0, tiles_high - 1);
                    const std::array<float, 2> v = tiles[static_cast<std::size_t>(ty * tiles_wide + tx)];
                    const float size = v[0] * v[0] + v[1] * v[1];
                    if (size > dominant_size)
                    {
                        dominant = v;
                        dominant_size = size;
                    }
                }
            }
            const std::size_t own_index = index_of(x, y);
            std::array<float, 3> out{color[own_index * 4], color[own_index * 4 + 1], color[own_index * 4 + 2]};
            if (!(dominant_size < 0.25F))
            {
                const std::array<float, 2> own_velocity = velocity(x, y);
                const float own_size = std::max(std::sqrt(own_velocity[0] * own_velocity[0] + own_velocity[1] * own_velocity[1]), 0.5F);
                const float own_distance = linear_distance(depth[render_index(x, y, extent, render)], rows);
                const float extent_z = std::max(RENDERER_MOTION_BLUR_DEPTH_EXTENT * own_distance, 1.0e-4F);
                float weight = 1.0F / own_size;
                std::array<float, 3> sum{out[0] * weight, out[1] * weight, out[2] * weight};
                for (std::uint32_t index = 0; index < RENDERER_MOTION_BLUR_SAMPLES; ++index)
                {
                    if (index == RENDERER_MOTION_BLUR_SAMPLES / 2)
                    {
                        continue;
                    }
                    const float t = -1.0F + 2.0F * (static_cast<float>(index) + 1.0F) / static_cast<float>(RENDERER_MOTION_BLUR_SAMPLES + 1);
                    const std::int32_t px = std::clamp(x + static_cast<std::int32_t>(std::floor(dominant[0] * t + 0.5F)), 0, width - 1);
                    const std::int32_t py = std::clamp(y + static_cast<std::int32_t>(std::floor(dominant[1] * t + 0.5F)), 0, height - 1);
                    const auto fx = static_cast<float>(px - x);
                    const auto fy = static_cast<float>(py - y);
                    const float distance_to = std::sqrt(fx * fx + fy * fy);
                    const std::array<float, 2> sample_velocity = velocity(px, py);
                    const float sample_size = std::max(std::sqrt(sample_velocity[0] * sample_velocity[0] + sample_velocity[1] * sample_velocity[1]), 0.5F);
                    const std::size_t place = index_of(px, py);
                    const float sample_distance = linear_distance(depth[render_index(px, py, extent, render)], rows);
                    const float in_front = std::clamp(1.0F - (sample_distance - own_distance) / extent_z, 0.0F, 1.0F);
                    const float behind = std::clamp(1.0F - (own_distance - sample_distance) / extent_z, 0.0F, 1.0F);
                    const float alpha = in_front * std::clamp(1.0F - distance_to / sample_size, 0.0F, 1.0F) +
                                        behind * std::clamp(1.0F - distance_to / own_size, 0.0F, 1.0F) +
                                        2.0F * (1.0F - smoothstep(0.95F * sample_size, 1.05F * sample_size, distance_to)) *
                                            (1.0F - smoothstep(0.95F * own_size, 1.05F * own_size, distance_to));
                    for (std::size_t channel = 0; channel < 3; ++channel)
                    {
                        sum[channel] += color[place * 4 + channel] * alpha;
                    }
                    weight += alpha;
                }
                for (std::size_t channel = 0; channel < 3; ++channel)
                {
                    out[channel] = sum[channel] / weight;
                }
            }
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                result[own_index * 4 + channel] = out[channel];
            }
        }
    }
    return result;
}

/// The depth-of-field scene: a far wall of colored squares (blue and violet, 30 m), red squares in focus (6 m), a green bar near
/// (1.5 m): the green channel is the bar's light alone, red the in-focus squares' (and the wall's violet), blue the wall's.
void
build_depth_scene(Scene& scene)
{
    const MeshData cube_data = cube_mesh();
    const MeshHandle cube = scene.add_mesh({.vertices = cube_data.vertices, .indices = cube_data.indices});
    for (std::int32_t row = -4; row <= 4; ++row)
    {
        for (std::int32_t column = -6; column <= 6; ++column)
        {
            const bool violet = (row + column) % 2 == 0;
            (void)add_rectangle(scene, cube, {.x = 2.6F * static_cast<float>(column), .y = 2.6F * static_cast<float>(row), .z = -30.0F}, 2.2F, 2.2F,
                                violet ? Vector3{.x = 0.5F, .y = 0.0F, .z = 1.5F} : Vector3{.x = 0.0F, .y = 0.0F, .z = 2.0F});
        }
    }
    for (std::int32_t column = -3; column <= 3; ++column)
    {
        (void)add_rectangle(scene, cube, {.x = 0.8F * static_cast<float>(column), .y = 0.4F, .z = -6.0F}, 0.35F, 0.6F, {.x = 3.0F, .y = 0.0F, .z = 0.0F});
    }
    (void)add_rectangle(scene, cube, {.x = 0.25F, .y = -0.1F, .z = -1.5F}, 0.06F, 2.0F, {.x = 0.0F, .y = 4.0F, .z = 0.0F});
}

/// The depth-of-field view of the scene above: f/1.4, focused at 6 m, a 0.24 m sensor (a long lens: blur of a few to a dozen pixels),
/// circles clamped to 10 pixels (the near bar's 12.3 is clamped).
auto
depth_view() -> ViewDescription
{
    ViewDescription view = blur_view();
    view.depth_of_field = {.f_number = 1.4F, .focus_distance = 6.0F, .sensor_height = 0.24F, .maximum_radius = 10.0F};
    return view;
}

// -------------------------------------------------------------------------------------------------------------------- depth of field

TEST_P(BlurGpuTest, CirclesOfConfusionFollowTheThinLens)
{
    // Each pixel's linear distance is one of the scene's planes (to 1e-4) or the background; its circle of confusion the thin lens's
    // f² / (N (F − f)) × (d − F) / d in pixels (clamped), the in-focus plane's within a hundredth of a pixel of 0.
    Renderer renderer{*m_device, blur_description()};
    build_depth_scene(renderer.scene());
    const ViewDescription view = depth_view();
    const ViewHandle handle = renderer.add_view(view);
    GraphRunner runner{*m_device, EXTENT};
    ImageReader circle_reader{*m_device, EXTENT, 8};
    for (std::uint32_t frame = 0; frame < 2; ++frame)
    {
        (void)runner.run(renderer, [&](RenderGraph& graph) { circle_reader.declare(graph, renderer.outputs(handle).circles_of_confusion); });
    }
    const std::vector<float> circles = floats_of(circle_reader);
    const auto& perspective = std::get<camera::PerspectiveProjection>(view.camera.projection);
    const float focal = focal_length(perspective.vertical_field_of_view, view.depth_of_field.sensor_height);
    const float scale = circle_of_confusion_scale(focal, view.depth_of_field.f_number, view.depth_of_field.focus_distance,
                                                  static_cast<float>(EXTENT.height) / view.depth_of_field.sensor_height);
    std::array<std::uint32_t, 4> counts{};
    double largest = 0.0;
    double in_focus = 0.0;
    std::uint32_t in_focus_pixels = 0;
    for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
    {
        const float circle = circles[pixel * 2];
        const float distance = circles[pixel * 2 + 1];
        const std::array<float, 3> planes{1.5F, 6.0F, 30.0F};
        std::size_t plane = 3;
        for (std::size_t candidate = 0; candidate < planes.size(); ++candidate)
        {
            plane = std::abs(distance - planes[candidate]) < 1.0e-4F * planes[candidate] + 2.0e-3F ? candidate : plane;
        }
        // The cubes are 1 cm deep: a pixel may see a side, within 1 cm of its plane.
        for (std::size_t candidate = 0; plane == 3 && candidate < planes.size(); ++candidate)
        {
            plane = std::abs(distance - planes[candidate]) <= 0.0101F ? candidate : plane;
        }
        plane = distance >= RENDERER_DEPTH_OF_FIELD_FAR ? 3 : plane;
        ASSERT_TRUE(plane < 3 || distance >= RENDERER_DEPTH_OF_FIELD_FAR) << "pixel " << pixel << " at " << distance << " m";
        ++counts[plane];
        const float expected = circle_of_confusion(distance, scale, view.depth_of_field.focus_distance, view.depth_of_field.maximum_radius);
        largest = std::max(largest, static_cast<double>(std::abs(circle - expected)));
        // The squares in focus are cubes 1 cm deep centered at 6 m: their faces 5 mm nearer (a circle of a few thousandths of a pixel).
        if (plane == 1 && std::abs(distance - 6.0F) < 6.0e-3F)
        {
            ++in_focus_pixels;
            in_focus = std::max(in_focus, static_cast<double>(std::abs(circle)));
        }
    }
    std::println("{}: {} near, {} in focus, {} far, {} background pixels; circles within {:.2e} px of the thin lens's (infinity {:.3f} px); "
                 "{} in focus at most {:.4f} px",
                 m_physical_device->properties().name, counts[0], counts[1], counts[2], counts[3], largest, scale, in_focus_pixels, in_focus);
    EXPECT_GT(counts[0], 200U);
    EXPECT_GT(counts[1], 200U);
    EXPECT_GT(counts[2], 1000U);
    EXPECT_LT(largest, 1.0e-4 * scale + 1.0e-5);
    EXPECT_GT(in_focus_pixels, 200U);
    EXPECT_LT(in_focus, 0.01);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(BlurGpuTest, DepthOfFieldGathersAsTheCpuReference)
{
    // The gather is the CPU's (the same disk, the same pixels, the same weights) of the read-back color and circles, to the output's
    // half-float rounding.
    Renderer renderer{*m_device, blur_description()};
    build_depth_scene(renderer.scene());
    const ViewHandle handle = renderer.add_view(depth_view());
    GraphRunner runner{*m_device, EXTENT};
    ImageReader color_reader{*m_device, EXTENT, 8};
    ImageReader circle_reader{*m_device, EXTENT, 8};
    ImageReader blurred_reader{*m_device, EXTENT, 8};
    for (std::uint32_t frame = 0; frame < 2; ++frame)
    {
        (void)runner.run(renderer,
                         [&](RenderGraph& graph)
                         {
                             color_reader.declare(graph, renderer.outputs(handle).color);
                             circle_reader.declare(graph, renderer.outputs(handle).circles_of_confusion);
                             blurred_reader.declare(graph, renderer.outputs(handle).depth_of_field);
                         });
    }
    const std::vector<float> color = color_reader.halves();
    const std::vector<float> blurred = blurred_reader.halves();
    const std::vector<float> expected = depth_of_field_reference(color, floats_of(circle_reader), EXTENT);
    double largest = 0.0;
    std::uint32_t beyond = 0;
    std::uint32_t changed = 0;
    for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
    {
        for (std::size_t channel = 0; channel < 3; ++channel)
        {
            const double want = expected[pixel * 4 + channel];
            const double apart = std::abs(blurred[pixel * 4 + channel] - want);
            largest = std::max(largest, apart / std::max(std::abs(want), 0.05));
            beyond += apart > 2.0e-3 * std::max(std::abs(want), 0.05) ? 1U : 0U;
            changed += std::abs(want - color[pixel * 4 + channel]) > 1.0e-2 ? 1U : 0U;
        }
    }
    std::println("{}: depth of field within {:.2e} (relative) of the CPU's gather; {} channels changed by it", m_physical_device->properties().name,
                 largest, changed);
    EXPECT_EQ(beyond, 0U);
    EXPECT_GT(changed, 5000U);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(BlurGpuTest, DepthOfFieldTilesKeepTheirLargestCircleWhereverItIs)
{
    // A wall in focus (circles of a few thousandths of a pixel: copied) and one small near square (circles clamped to 10 pixels) in the
    // lower half of a single tile (rows 51 to 59 of tile row 1, rows 32 to 63): the gather spreads the square over the wall around it
    // only if its tile keeps the square's circle, whatever part of the tile holds it — the gather is the CPU's.
    Renderer renderer{*m_device, blur_description()};
    const MeshData cube_data = cube_mesh();
    const MeshHandle cube = renderer.scene().add_mesh({.vertices = cube_data.vertices, .indices = cube_data.indices});
    (void)add_rectangle(renderer.scene(), cube, {.x = 0.0F, .y = 0.0F, .z = -6.0F}, 12.0F, 8.0F, {.x = 0.0F, .y = 0.0F, .z = 2.0F});
    // At 1.5 m a pixel is 2 × 1.5 × tan(0.45) / 128 = 0.01132 m: the square's center at row 55, column 45, 8 pixels wide.
    constexpr float PIXEL = 0.011323F;
    (void)add_rectangle(renderer.scene(), cube, {.x = (45.5F - 96.0F) * PIXEL, .y = (64.0F - 55.5F) * PIXEL, .z = -1.5F}, 8.0F * PIXEL, 8.0F * PIXEL,
                        {.x = 3.0F, .y = 0.0F, .z = 0.0F});
    ViewDescription view = blur_view();
    view.depth_of_field = {.f_number = 1.4F, .focus_distance = 6.0F, .sensor_height = 0.24F, .maximum_radius = 10.0F};
    const ViewHandle handle = renderer.add_view(view);
    GraphRunner runner{*m_device, EXTENT};
    ImageReader color_reader{*m_device, EXTENT, 8};
    ImageReader circle_reader{*m_device, EXTENT, 8};
    ImageReader blurred_reader{*m_device, EXTENT, 8};
    for (std::uint32_t frame = 0; frame < 2; ++frame)
    {
        (void)runner.run(renderer,
                         [&](RenderGraph& graph)
                         {
                             color_reader.declare(graph, renderer.outputs(handle).color);
                             circle_reader.declare(graph, renderer.outputs(handle).circles_of_confusion);
                             blurred_reader.declare(graph, renderer.outputs(handle).depth_of_field);
                         });
    }
    const std::vector<float> color = color_reader.halves();
    const std::vector<float> circles = floats_of(circle_reader);
    const std::vector<float> blurred = blurred_reader.halves();
    // Where the square is: every one of its pixels in the lower half of tile row 1.
    std::uint32_t square_pixels = 0;
    std::uint32_t outside = 0;
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            if (std::abs(circles[(std::size_t{y} * EXTENT.width + x) * 2]) > 5.0F)
            {
                ++square_pixels;
                outside += y >= 48 && y < 64 ? 0U : 1U;
            }
        }
    }
    const std::vector<float> expected = depth_of_field_reference(color, circles, EXTENT);
    std::uint32_t beyond = 0;
    std::uint32_t spread = 0;
    for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
    {
        for (std::size_t channel = 0; channel < 3; ++channel)
        {
            const double want = expected[pixel * 4 + channel];
            beyond += std::abs(blurred[pixel * 4 + channel] - want) > 2.0e-3 * std::max(std::abs(want), 0.05) ? 1U : 0U;
        }
        spread += color[pixel * 4] < 0.01F && expected[pixel * 4] > 0.05 ? 1U : 0U; // wall pixels taking the square's red
    }
    std::println("{}: {} square pixels ({} outside the tile's lower half); {} wall pixels take its red; {} channels apart from the CPU's gather",
                 m_physical_device->properties().name, square_pixels, outside, spread, beyond);
    EXPECT_GT(square_pixels, 40U);
    EXPECT_EQ(outside, 0U);
    EXPECT_GT(spread, 100U);
    EXPECT_EQ(beyond, 0U);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(BlurGpuTest, InFocusSurfacesStaySharpAndBlurredForegroundsSpillOver)
{
    // The near green bar (a circle of 12.3 pixels, clamped to 10) spreads its light over what is behind it up to its circle, not beyond; the
    // blurred blue wall never covers the red squares in focus in front of it; the squares themselves stay as sharp as they were.
    Renderer renderer{*m_device, blur_description()};
    build_depth_scene(renderer.scene());
    const ViewHandle handle = renderer.add_view(depth_view());
    GraphRunner runner{*m_device, EXTENT};
    ImageReader color_reader{*m_device, EXTENT, 8};
    ImageReader circle_reader{*m_device, EXTENT, 8};
    ImageReader blurred_reader{*m_device, EXTENT, 8};
    for (std::uint32_t frame = 0; frame < 2; ++frame)
    {
        (void)runner.run(renderer,
                         [&](RenderGraph& graph)
                         {
                             color_reader.declare(graph, renderer.outputs(handle).color);
                             circle_reader.declare(graph, renderer.outputs(handle).circles_of_confusion);
                             blurred_reader.declare(graph, renderer.outputs(handle).depth_of_field);
                         });
    }
    const std::vector<float> color = color_reader.halves();
    const std::vector<float> circles = floats_of(circle_reader);
    const std::vector<float> blurred = blurred_reader.halves();
    // The bar's columns in the middle row, and its circle.
    const std::uint32_t row = EXTENT.height / 2;
    std::int32_t first = -1;
    std::int32_t last = -1;
    float bar_circle = 0.0F;
    for (std::uint32_t x = 0; x < EXTENT.width; ++x)
    {
        const std::size_t pixel = std::size_t{row} * EXTENT.width + x;
        if (color[pixel * 4 + 1] > 1.0F)
        {
            first = first < 0 ? static_cast<std::int32_t>(x) : first;
            last = static_cast<std::int32_t>(x);
            bar_circle = std::abs(circles[pixel * 2]);
        }
    }
    ASSERT_GE(first, 0) << "the bar is in the middle row";
    std::uint32_t spilled = 0;
    std::uint32_t leaked = 0;
    for (std::int32_t x = 0; x < static_cast<std::int32_t>(EXTENT.width); ++x)
    {
        const float away = static_cast<float>(x < first ? first - x : (x > last ? x - last : 0));
        const float green = blurred[(std::size_t{row} * EXTENT.width + static_cast<std::size_t>(x)) * 4 + 1];
        spilled += away >= 1.0F && away <= bar_circle - 2.0F && green > 0.01F ? 1U : 0U;
        leaked += away > bar_circle + 1.0F && green != 0.0F ? 1U : 0U;
    }
    // The red squares in focus: no blue from the wall behind; their red as sharp as it was (away from the bar's spill).
    std::uint32_t square_pixels = 0;
    std::uint32_t blue_over_squares = 0;
    double sharpest = 0.0;
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const std::size_t pixel = std::size_t{y} * EXTENT.width + x;
            if (color[pixel * 4] > 2.0F && color[pixel * 4 + 2] == 0.0F && std::abs(circles[pixel * 2 + 1] - 6.0F) < 6.0e-3F)
            {
                ++square_pixels;
                blue_over_squares += blurred[pixel * 4 + 2] != 0.0F ? 1U : 0U;
                const auto x_int = static_cast<std::int32_t>(x);
                const float away = static_cast<float>(x_int < first ? first - x_int : (x_int > last ? x_int - last : 0));
                if (away > bar_circle + 1.0F)
                {
                    sharpest = std::max(sharpest, static_cast<double>(std::abs(blurred[pixel * 4] - color[pixel * 4]) / color[pixel * 4]));
                }
            }
        }
    }
    std::println("{}: the bar's circle {:.2f} px; {} pixels of its spill beside it, {} beyond its circle; {} in-focus pixels, {} with blue, "
                 "red changed at most {:.2e}",
                 m_physical_device->properties().name, bar_circle, spilled, leaked, square_pixels, blue_over_squares, sharpest);
    EXPECT_GT(bar_circle, 8.0F);
    EXPECT_GE(spilled, static_cast<std::uint32_t>(2.0F * (bar_circle - 3.0F)));
    EXPECT_EQ(leaked, 0U);
    EXPECT_GT(square_pixels, 500U);
    EXPECT_EQ(blue_over_squares, 0U);
    EXPECT_LT(sharpest, 1.0e-3);
    EXPECT_TRUE(take_validation_messages().empty());
}

// ------------------------------------------------------------------------------------------------------------------------ motion blur

/// The motion-blur scene: a striped blue wall at 20 m moving right by @p wall_step meters a frame, a red square still at 5 m and a
/// green bar at 4 m moving right by @p bar_step meters a frame.
struct MotionScene
{
    InstanceHandle bar{};
    std::vector<InstanceHandle> stripes{};

    void build(Scene& scene)
    {
        const MeshData cube_data = cube_mesh();
        const MeshHandle cube = scene.add_mesh({.vertices = cube_data.vertices, .indices = cube_data.indices});
        for (std::int32_t stripe = -16; stripe <= 16; ++stripe)
        {
            stripes.push_back(add_rectangle(scene, cube, {.x = 1.2F * static_cast<float>(stripe), .z = -20.0F}, 0.6F, 30.0F,
                                            {.x = 0.0F, .y = 0.0F, .z = stripe % 2 == 0 ? 2.0F : 0.7F}));
        }
        (void)add_rectangle(scene, cube, {.x = -0.9F, .y = 0.3F, .z = -5.0F}, 0.8F, 0.8F, {.x = 3.0F, .y = 0.0F, .z = 0.0F});
        bar = add_rectangle(scene, cube, {.x = -0.6F, .y = -0.3F, .z = -4.0F}, 0.12F, 1.2F, {.x = 0.0F, .y = 4.0F, .z = 0.0F});
    }

    void move(Scene& scene,
              std::uint32_t frame,
              float wall_step,
              float bar_step) const
    {
        for (std::size_t index = 0; index < stripes.size(); ++index)
        {
            const auto stripe = static_cast<float>(static_cast<std::int32_t>(index) - 16);
            scene.set_transform(stripes[index], {.translation = {.x = 1.2F * stripe + wall_step * static_cast<float>(frame), .z = -20.0F},
                                                 .scale = {.x = 0.6F, .y = 30.0F, .z = 0.01F}});
        }
        scene.set_transform(bar, {.translation = {.x = -0.6F + bar_step * static_cast<float>(frame), .y = -0.3F, .z = -4.0F},
                                  .scale = {.x = 0.12F, .y = 1.2F, .z = 0.01F}});
    }
};

TEST_P(BlurGpuTest, StillPicturesAreUnchangedToTheBit)
{
    // Nothing moves: motion blur's color is the color to the bit, and the output is the output without motion blur.
    Renderer renderer{*m_device, blur_description()};
    MotionScene scene{};
    scene.build(renderer.scene());
    ViewDescription view = blur_view();
    const ViewHandle handle = renderer.add_view(view);
    GraphRunner runner{*m_device, EXTENT};
    ImageReader color_reader{*m_device, EXTENT, 8};
    ImageReader blurred_reader{*m_device, EXTENT, 8};
    ImageReader output_reader{*m_device, EXTENT, 4};
    runner.run_frames(renderer, 3);
    (void)runner.run(renderer, [&](RenderGraph& graph) { output_reader.declare(graph, renderer.outputs(handle).output); });
    const std::vector<std::byte> plain = output_reader.bytes();
    view.motion_blur = {.shutter = 0.5F};
    renderer.update_view(handle, view);
    for (std::uint32_t frame = 0; frame < 2; ++frame)
    {
        (void)runner.run(renderer,
                         [&](RenderGraph& graph)
                         {
                             color_reader.declare(graph, renderer.outputs(handle).color);
                             blurred_reader.declare(graph, renderer.outputs(handle).motion_blur);
                             output_reader.declare(graph, renderer.outputs(handle).output);
                         });
    }
    EXPECT_EQ(blurred_reader.words(), color_reader.words());
    EXPECT_EQ(output_reader.bytes(), plain);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(BlurGpuTest, MotionBlurGathersAsTheCpuReference)
{
    // The wall (about 8 pixels a frame) and the bar (about 16) move: the gather is the CPU's (the same tiles, samples, depth comparisons
    // and weights) of the read-back color, motion vectors and depth, to the output's half-float rounding.
    Renderer renderer{*m_device, blur_description()};
    MotionScene scene{};
    scene.build(renderer.scene());
    ViewDescription view = blur_view();
    view.motion_blur = {.shutter = 0.5F, .maximum_radius = 3.0F}; // the bar's half streak (4.1 px) clamped
    const ViewHandle handle = renderer.add_view(view);
    GraphRunner runner{*m_device, EXTENT};
    ImageReader color_reader{*m_device, EXTENT, 8};
    ImageReader motion_reader{*m_device, EXTENT, 8};
    ImageReader depth_reader{*m_device, EXTENT, 4};
    ImageReader blurred_reader{*m_device, EXTENT, 8};
    for (std::uint32_t frame = 0; frame < 4; ++frame)
    {
        scene.move(renderer.scene(), frame, 1.2F, 0.5F);
        (void)runner.run(renderer,
                         [&](RenderGraph& graph)
                         {
                             color_reader.declare(graph, renderer.outputs(handle).color);
                             motion_reader.declare(graph, renderer.outputs(handle).motion);
                             depth_reader.declare(graph, renderer.outputs(handle).depth);
                             blurred_reader.declare(graph, renderer.outputs(handle).motion_blur);
                         });
    }
    const std::vector<float> color = color_reader.halves();
    const std::vector<float> motion = motion_reader.halves();
    const std::vector<float> blurred = blurred_reader.halves();
    const std::vector<float> expected = motion_blur_reference(color, motion, depth_reader.floats(), EXTENT, EXTENT, distance_rows(view.camera.projection),
                                                              view.motion_blur.shutter * 0.5F, view.motion_blur.maximum_radius);
    double largest = 0.0;
    std::uint32_t beyond = 0;
    std::uint32_t changed = 0;
    float fastest = 0.0F;
    for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
    {
        fastest = std::max(fastest, std::abs(motion[pixel * 4]));
        for (std::size_t channel = 0; channel < 3; ++channel)
        {
            const double want = expected[pixel * 4 + channel];
            const double apart = std::abs(blurred[pixel * 4 + channel] - want);
            largest = std::max(largest, apart / std::max(std::abs(want), 0.05));
            beyond += apart > 2.0e-3 * std::max(std::abs(want), 0.05) ? 1U : 0U;
            changed += std::abs(want - color[pixel * 4 + channel]) > 1.0e-2 ? 1U : 0U;
        }
    }
    std::println("{}: fastest motion {:.2f} px a frame; motion blur within {:.2e} (relative) of the CPU's gather; {} channels changed by it",
                 m_physical_device->properties().name, fastest, largest, changed);
    EXPECT_GT(fastest, 8.0F);
    EXPECT_EQ(beyond, 0U);
    EXPECT_GT(changed, 2000U);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(BlurGpuTest, MovingObjectsSmearOverTheShutterAndStillForegroundsStaySharp)
{
    // The green bar moves about 12 pixels a frame: with a half-open shutter it smears over about 3 pixels on each side (half its motion
    // over the shutter), not more; the still red square in front of the wall moving about 10 pixels a frame (its own streak 2.5 pixels on
    // each side) keeps its pixels, with no blue from the wall: samples behind a pixel spread by the pixel's motion, not their own.
    Renderer renderer{*m_device, blur_description()};
    MotionScene scene{};
    scene.build(renderer.scene());
    ViewDescription view = blur_view();
    view.motion_blur = {.shutter = 0.5F, .maximum_radius = 16.0F};
    const ViewHandle handle = renderer.add_view(view);
    GraphRunner runner{*m_device, EXTENT};
    ImageReader color_reader{*m_device, EXTENT, 8};
    ImageReader motion_reader{*m_device, EXTENT, 8};
    ImageReader blurred_reader{*m_device, EXTENT, 8};
    for (std::uint32_t frame = 0; frame < 4; ++frame)
    {
        scene.move(renderer.scene(), frame, 1.5F, 0.5F);
        (void)runner.run(renderer,
                         [&](RenderGraph& graph)
                         {
                             color_reader.declare(graph, renderer.outputs(handle).color);
                             motion_reader.declare(graph, renderer.outputs(handle).motion);
                             blurred_reader.declare(graph, renderer.outputs(handle).motion_blur);
                         });
    }
    const std::vector<float> color = color_reader.halves();
    const std::vector<float> motion = motion_reader.halves();
    const std::vector<float> blurred = blurred_reader.halves();
    // The bar's row: its columns before and after, and its half streak.
    std::uint32_t row = 0;
    for (std::uint32_t y = 0; y < EXTENT.height && row == 0; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            row = color[(std::size_t{y} * EXTENT.width + x) * 4 + 1] > 1.0F && y > EXTENT.height / 2 ? y : row;
        }
    }
    ASSERT_GT(row, 0U);
    const auto extent_of = [&](const std::vector<float>& image, float threshold)
    {
        std::int32_t first = -1;
        std::int32_t last = -1;
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            if (image[(std::size_t{row} * EXTENT.width + x) * 4 + 1] > threshold)
            {
                first = first < 0 ? static_cast<std::int32_t>(x) : first;
                last = static_cast<std::int32_t>(x);
            }
        }
        return std::pair{first, last};
    };
    const auto [first, last] = extent_of(color, 1.0F);
    const auto [smeared_first, smeared_last] = extent_of(blurred, 0.02F);
    float half_streak = 0.0F;
    for (std::int32_t x = first; x <= last; ++x)
    {
        half_streak = std::max(half_streak, std::abs(motion[(std::size_t{row} * EXTENT.width + static_cast<std::size_t>(x)) * 4]) * 0.25F);
    }
    // The red square's pixels: unchanged, without blue.
    std::uint32_t square_pixels = 0;
    std::uint32_t blue = 0;
    double changed = 0.0;
    for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
    {
        if (color[pixel * 4] > 2.0F && color[pixel * 4 + 1] == 0.0F && color[pixel * 4 + 2] == 0.0F && motion[pixel * 4] == 0.0F)
        {
            ++square_pixels;
            blue += blurred[pixel * 4 + 2] != 0.0F ? 1U : 0U;
            changed = std::max(changed, static_cast<double>(std::abs(blurred[pixel * 4] - color[pixel * 4]) / color[pixel * 4]));
        }
    }
    std::println("{}: the bar spans columns {}–{}, smeared {}–{} (half streak {:.2f} px); {} still red pixels, {} with blue, changed at most "
                 "{:.2e}",
                 m_physical_device->properties().name, first, last, smeared_first, smeared_last, half_streak, square_pixels, blue, changed);
    EXPECT_GT(half_streak, 2.0F);
    EXPECT_GE(static_cast<float>(first - smeared_first), half_streak - 1.5F);
    EXPECT_LE(static_cast<float>(first - smeared_first), half_streak + 1.0F);
    EXPECT_GE(static_cast<float>(smeared_last - last), half_streak - 1.5F);
    EXPECT_LE(static_cast<float>(smeared_last - last), half_streak + 1.0F);
    EXPECT_GT(square_pixels, 200U);
    EXPECT_EQ(blue, 0U);
    EXPECT_LT(changed, 1.0e-3);
    EXPECT_TRUE(take_validation_messages().empty());
}

// --------------------------------------------------------------------------------------------------------------------- upscaled views

TEST_P(BlurGpuTest, UpscaledViewsBlurWithTheRenderPixelsUnderTheShownOnes)
{
    // At render scale 0.5 with temporal upscaling the blurs work on the temporal output (the view's extent): each shown pixel's circle
    // is the thin lens's of the render pixel under it, the gather is the CPU's of the temporal output, and the motion vectors (render
    // pixels) are scaled to shown pixels (× 2) before motion blur gathers the depth of field's color, as the CPU does.
    Renderer renderer{*m_device, blur_description()};
    MotionScene scene{};
    scene.build(renderer.scene());
    ViewDescription view = blur_view();
    view.render_scale = 0.5F;
    view.anti_aliasing = AntiAliasingMethod::TEMPORAL;
    view.depth_of_field = {.f_number = 1.4F, .focus_distance = 5.0F, .sensor_height = 0.24F, .maximum_radius = 10.0F};
    view.motion_blur = {.shutter = 0.5F, .maximum_radius = 8.0F};
    const ViewHandle handle = renderer.add_view(view);
    const Extent render = render_extent(EXTENT, 0.5F);
    GraphRunner runner{*m_device, EXTENT};
    ImageReader temporal_reader{*m_device, EXTENT, 8};
    ImageReader circle_reader{*m_device, EXTENT, 8};
    ImageReader depth_reader{*m_device, EXTENT, 4};
    ImageReader motion_reader{*m_device, EXTENT, 8};
    ImageReader focused_reader{*m_device, EXTENT, 8};
    ImageReader blurred_reader{*m_device, EXTENT, 8};
    for (std::uint32_t frame = 0; frame < 4; ++frame)
    {
        scene.move(renderer.scene(), frame, 0.6F, 0.25F);
        (void)runner.run(renderer,
                         [&](RenderGraph& graph)
                         {
                             temporal_reader.declare(graph, renderer.outputs(handle).temporal);
                             circle_reader.declare(graph, renderer.outputs(handle).circles_of_confusion);
                             depth_reader.declare(graph, renderer.outputs(handle).depth);
                             motion_reader.declare(graph, renderer.outputs(handle).motion);
                             focused_reader.declare(graph, renderer.outputs(handle).depth_of_field);
                             blurred_reader.declare(graph, renderer.outputs(handle).motion_blur);
                         });
    }
    EXPECT_EQ(renderer.outputs(handle).render_extent, render);
    const std::vector<float> temporal = temporal_reader.halves();
    const std::vector<float> circles = floats_of(circle_reader);
    const std::vector<float> depth = depth_reader.floats();
    const std::vector<float> motion = motion_reader.halves();
    const std::vector<float> focused = focused_reader.halves();
    const std::vector<float> blurred = blurred_reader.halves();
    // The circles: the render pixel's distance, the thin lens's circle on the shown picture's height.
    const std::array<float, 4> rows = distance_rows(view.camera.projection);
    const auto& perspective = std::get<camera::PerspectiveProjection>(view.camera.projection);
    const float scale = circle_of_confusion_scale(focal_length(perspective.vertical_field_of_view, view.depth_of_field.sensor_height),
                                                  view.depth_of_field.f_number, view.depth_of_field.focus_distance,
                                                  static_cast<float>(EXTENT.height) / view.depth_of_field.sensor_height);
    double circle_apart = 0.0;
    float largest_circle = 0.0F;
    for (std::int32_t y = 0; y < static_cast<std::int32_t>(EXTENT.height); ++y)
    {
        for (std::int32_t x = 0; x < static_cast<std::int32_t>(EXTENT.width); ++x)
        {
            const std::size_t pixel = static_cast<std::size_t>(y) * EXTENT.width + static_cast<std::size_t>(x);
            const float distance = linear_distance(depth[render_index(x, y, EXTENT, render)], rows);
            const float circle = circle_of_confusion(distance, scale, view.depth_of_field.focus_distance, view.depth_of_field.maximum_radius);
            circle_apart = std::max(circle_apart, static_cast<double>(std::abs(circles[pixel * 2] - circle)));
            largest_circle = std::max(largest_circle, std::abs(circle));
            if (distance < RENDERER_DEPTH_OF_FIELD_FAR)
            {
                EXPECT_NEAR(circles[pixel * 2 + 1], distance, 1.0e-5 * distance) << x << ", " << y;
            }
        }
    }
    // The gathers, to their outputs' half-float rounding.
    const auto compare = [](const std::vector<float>& got, const std::vector<float>& want, const std::vector<float>& before)
    {
        std::array<std::uint32_t, 2> counts{};
        for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
        {
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                const double expected = want[pixel * 4 + channel];
                counts[0] += std::abs(got[pixel * 4 + channel] - expected) > 2.0e-3 * std::max(std::abs(expected), 0.05) ? 1U : 0U;
                counts[1] += std::abs(expected - before[pixel * 4 + channel]) > 1.0e-2 ? 1U : 0U;
            }
        }
        return counts;
    };
    const auto focus = compare(focused, depth_of_field_reference(temporal, circles, EXTENT), temporal);
    const float velocity_scale = view.motion_blur.shutter * 0.5F * static_cast<float>(EXTENT.width) / static_cast<float>(render.width);
    const auto streaks =
        compare(blurred, motion_blur_reference(focused, motion, depth, EXTENT, render, rows, velocity_scale, view.motion_blur.maximum_radius), focused);
    float fastest = 0.0F;
    for (std::uint32_t y = 0; y < render.height; ++y)
    {
        for (std::uint32_t x = 0; x < render.width; ++x)
        {
            fastest = std::max(fastest, std::abs(motion[(std::size_t{y} * EXTENT.width + x) * 4]));
        }
    }
    std::println("{}: render extent {}x{}; circles within {:.2e} px (largest {:.2f}); depth of field: {} channels apart, {} changed; fastest "
                 "motion {:.2f} render px a frame; motion blur: {} channels apart, {} changed",
                 m_physical_device->properties().name, render.width, render.height, circle_apart, largest_circle, focus[0], focus[1], fastest,
                 streaks[0], streaks[1]);
    EXPECT_LT(circle_apart, 1.0e-4);
    EXPECT_GT(largest_circle, 3.0F);
    EXPECT_EQ(focus[0], 0U);
    EXPECT_GT(focus[1], 2000U);
    EXPECT_GT(fastest, 2.0F);
    EXPECT_EQ(streaks[0], 0U);
    EXPECT_GT(streaks[1], 1000U);
    EXPECT_TRUE(take_validation_messages().empty());
}

// ------------------------------------------------------------------------------------------------------------------------- refusals

TEST_P(BlurGpuTest, BlurValuesOutsideTheirRangesAreRefused)
{
    Renderer renderer{*m_device, blur_description()};
    const auto refused = [&](auto change)
    {
        ViewDescription view = blur_view();
        change(view);
        EXPECT_THROW((void)renderer.add_view(view), InvalidUsageError);
    };
    refused([](ViewDescription& view) { view.depth_of_field.f_number = -1.0F; });
    refused([](ViewDescription& view) { view.depth_of_field = {.f_number = 2.0F, .focus_distance = 0.01F}; });
    refused([](ViewDescription& view) { view.depth_of_field = {.f_number = 2.0F, .sensor_height = 0.0F}; });
    refused([](ViewDescription& view) { view.depth_of_field = {.f_number = 2.0F, .maximum_radius = RENDERER_MAXIMUM_DEPTH_OF_FIELD_RADIUS + 1.0F}; });
    refused([](ViewDescription& view) { view.depth_of_field = {.f_number = 2.0F, .maximum_radius = 0.5F}; });
    refused(
        [](ViewDescription& view)
        {
            view.camera.projection = camera::OrthographicProjection{};
            view.depth_of_field.f_number = 2.0F;
        });
    refused([](ViewDescription& view) { view.motion_blur.shutter = 1.5F; });
    refused([](ViewDescription& view) { view.motion_blur = {.shutter = 0.5F, .maximum_radius = RENDERER_MAXIMUM_MOTION_BLUR_RADIUS + 1.0F}; });
    // Orthographic views blur motion (no lens needed).
    ViewDescription orthographic = blur_view();
    orthographic.camera.projection = camera::OrthographicProjection{};
    orthographic.motion_blur.shutter = 0.5F;
    EXPECT_NO_THROW((void)renderer.add_view(orthographic));
    EXPECT_TRUE(take_validation_messages().empty());
}

// ------------------------------------------------------------------------------------------------------------- a picture, the cost

/// The test scene with depth of field focused on the sphere and motion blur of the moving cube, temporally anti-aliased.
auto
lens_blur_view(Extent extent) -> ViewDescription
{
    ViewDescription view{.camera = test_camera({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, static_cast<float>(extent.width) / static_cast<float>(extent.height)),
                         .extent = extent,
                         .culling = CullingMode::FRUSTUM_AND_OCCLUSION,
                         .anti_aliasing = AntiAliasingMethod::TEMPORAL,
                         .debug_name = "lens blur view"};
    view.depth_of_field = {.f_number = 1.4F, .focus_distance = 7.2F, .sensor_height = 0.35F, .maximum_radius = 12.0F};
    view.motion_blur = {.shutter = 0.5F};
    return view;
}

TEST_P(BlurGpuTest, DepthOfFieldAndMotionBlurPictureAgainstItsReference)
{
    constexpr Extent PICTURE{.width = 192, .height = 128, .depth = 1};
    Renderer renderer{*m_device, renderer_description()};
    TestScene world{};
    world.build(renderer.scene());
    const ViewHandle view = renderer.add_view(lens_blur_view(PICTURE));
    GraphRunner runner{*m_device, PICTURE};
    ImageReader reader{*m_device, PICTURE, 4};
    // 23 frames: the last moves the cube about 28 pixels across the picture (the 24th moves it toward the camera: 5 pixels).
    for (std::uint32_t frame = 0; frame < 23; ++frame)
    {
        renderer.scene().set_transform(world.mover, TestScene::mover_transform(frame * 4));
        (void)runner.run(renderer, [&](RenderGraph& graph) { reader.declare(graph, renderer.outputs(view).output); });
    }
    const RgbaImage picture{.extent = PICTURE, .rgba = reader.bytes()};
    if (const char* const pictures = std::getenv("GFX_TEST_PICTURE_DIRECTORY"); pictures != nullptr)
    {
        render_graph_examples::write_file(std::filesystem::path{pictures} / std::format("renderer_lens_blur_device{}.png", GetParam()),
                                          render_graph_examples::encode_png(picture));
    }
    const std::filesystem::path reference_path = std::filesystem::path{GFX_RENDERER_TEST_REFERENCES} / "lens_blur.png";
    ASSERT_TRUE(std::filesystem::exists(reference_path)) << "no reference picture " << reference_path;
    const RgbaImage reference = render_graph_examples::decode_png(render_graph_examples::read_file(reference_path));
    const render_graph_examples::ImageComparison comparison = render_graph_examples::compare_images(picture, reference);
    std::println("lens_blur: against the reference, CIEDE2000 mean {:.3f}, 99th percentile {:.3f}, largest {:.2f}; SSIM {:.4f}", comparison.mean_delta_e,
                 comparison.p99_delta_e, comparison.maximum_delta_e, comparison.mean_ssim);
    constexpr render_graph_examples::ImageTolerance TOLERANCE{.p99_delta_e = 1.5, .mean_ssim = 0.99};
    EXPECT_TRUE(render_graph_examples::within(comparison, TOLERANCE))
        << "CIEDE2000 mean " << comparison.mean_delta_e << ", 99th percentile " << comparison.p99_delta_e << ", SSIM " << comparison.mean_ssim;
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(BlurGpuTest, TheBlurPassesAreMeasured)
{
    // The test scene at 1920 × 1080 with depth of field and motion blur (the cube moving): the GPU time of each of their passes.
    constexpr Extent MEASURED{.width = 1920, .height = 1080, .depth = 1};
    Renderer renderer{*m_device, renderer_description()};
    TestScene world{};
    world.build(renderer.scene());
    ViewDescription description = lens_blur_view(MEASURED);
    description.depth_of_field.maximum_radius = RENDERER_MAXIMUM_DEPTH_OF_FIELD_RADIUS;
    const ViewHandle view = renderer.add_view(description);
    GraphRunner runner{*m_device, MEASURED};
    ImageReader reader{*m_device, MEASURED, 4};
    std::map<std::string, double> totals{};
    std::uint32_t timed = 0;
    for (std::uint32_t frame = 0; frame < 32; ++frame)
    {
        renderer.scene().set_transform(world.mover, TestScene::mover_transform(frame * 4));
        (void)runner.run(renderer, [&](RenderGraph& graph) { reader.declare(graph, renderer.outputs(view).output); });
        const std::span<const PassTiming> timings = runner.graph().pass_timings();
        if (frame >= 12 && !timings.empty())
        {
            ++timed;
            for (const PassTiming& timing : timings)
            {
                totals[std::string{timing.name}] += timing.milliseconds;
            }
        }
    }
    ASSERT_GT(timed, 0U);
    double blur = 0.0;
    std::println("{}: GPU time of the depth-of-field and motion-blur passes", m_physical_device->properties().name);
    for (const auto& [name, milliseconds] : totals)
    {
        if (name.find("circles of confusion") != std::string::npos || name.find("depth of field") != std::string::npos ||
            name.find("motion blur") != std::string::npos)
        {
            std::println("  {:<52} {:8.3f} ms", name, milliseconds / timed);
            blur += milliseconds / timed;
        }
    }
    std::println("  {:<52} {:8.3f} ms", "every blur pass", blur);
    EXPECT_TRUE(take_validation_messages().empty());
}

} // namespace
