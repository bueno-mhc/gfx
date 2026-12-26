// Temporal anti-aliasing, upscaling and dynamic resolution (render-design.md R11a) on every GPU of the machine, with the validation
// layers and synchronization validation: motion vectors against the screen motion the CPU computes from each pixel's depth, the cameras
// and the instances' places; temporal anti-aliasing converging toward a 4 × 4 supersampled picture and holding still once converged;
// moving objects keeping their edges and leaving no trail; upscaling from half the resolution against bilinear upsampling; the output's
// upsampling of a smaller render extent; render scales changing every frame without a compilation, a new image or an allocation of the
// graph; refusals; a picture.
#include <gtest/gtest.h>

#include "lit_reader.hpp"

import render_graph_examples.image;

namespace
{

using namespace gfx::tests::renderer_gpu;
using namespace gfx::tests::renderer_lit;
using render_graph_examples::RgbaImage;

class TemporalGpuTest : public RendererGpuTest
{
};

INSTANTIATE_TEST_SUITE_P(Gpu,
                         TemporalGpuTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

/// Runs frames of a renderer, letting the caller declare its read-backs after the renderer's passes, and waits for each.
class GraphRunner
{
public:
    GraphRunner(Device& device,
                Extent reference)
        : m_graph{device, {.frames_in_flight = 2, .reference_extent = reference, .debug_name = "temporal test graph"}}
    {
    }

    ~GraphRunner()
    {
        m_graph.wait_idle();
    }

    GraphRunner(const GraphRunner&) = delete;
    auto operator=(const GraphRunner&) -> GraphRunner& = delete;

    /// Declares and runs the next frame; @p reads(graph) declares the read-backs. Returns the frame.
    template<class Reads>
    auto run(Renderer& renderer,
             Reads&& reads) -> std::uint64_t
    {
        ++m_frame;
        m_graph.begin_frame(m_frame);
        renderer.declare(m_graph);
        std::forward<Reads>(reads)(m_graph);
        m_graph.execute();
        m_graph.wait_idle();
        return m_frame;
    }

    /// Runs @p frames frames without read-backs.
    void run_frames(Renderer& renderer,
                    std::uint32_t frames)
    {
        for (std::uint32_t frame = 0; frame < frames; ++frame)
        {
            (void)run(renderer, [](RenderGraph&) {});
        }
    }

    [[nodiscard]] auto graph() noexcept -> RenderGraph&
    {
        return m_graph;
    }

private:
    RenderGraph m_graph;
    std::uint64_t m_frame{0};
};

/// A view of the scenes below: looking at the plane z = 0 from (0, 0, 3), no light, no ambient light, a black background.
auto
flat_view(Extent extent,
          AntiAliasingMethod anti_aliasing,
          float render_scale = 1.0F) -> ViewDescription
{
    return {.camera = test_camera({.z = 3.0F}, {}, static_cast<float>(extent.width) / static_cast<float>(extent.height)),
            .extent = extent,
            .culling = CullingMode::FRUSTUM,
            .ambient = {},
            .background = {},
            .anti_aliasing = anti_aliasing,
            .render_scale = render_scale,
            .debug_name = "temporal test view"};
}

/// Adds the unit cube and an unlit white material; returns them.
auto
unlit_white(Scene& scene) -> std::pair<MeshHandle, MaterialHandle>
{
    const MeshData cube = cube_mesh();
    return {scene.add_mesh({.vertices = cube.vertices, .indices = cube.indices}),
            scene.add_material({.shading_model = ShadingModel::UNLIT, .base_color = {.x = 1.0F, .y = 1.0F, .z = 1.0F, .w = 1.0F}})};
}

/// Edges at many angles: three tilted white squares and a thin bar, unlit, on the plane z = 0.
void
add_edges(Scene& scene)
{
    const auto [mesh, white] = unlit_white(scene);
    const std::array<std::array<float, 4>, 3> squares{{{-0.65F, 0.55F, 0.35F, 0.7F}, {0.6F, 0.45F, -0.6F, 0.55F}, {0.0F, -0.6F, 1.1F, 0.8F}}};
    for (const auto& [x, y, angle, size] : squares)
    {
        (void)scene.add_instance({.mesh = mesh,
                                  .material = white,
                                  .transform = {.translation = {.x = x, .y = y},
                                                .rotation = Quaternion::from_axis_angle({.z = 1.0F}, angle),
                                                .scale = {.x = size, .y = size, .z = 0.1F}}});
    }
    (void)scene.add_instance({.mesh = mesh,
                              .material = white,
                              .transform = {.translation = {.y = -0.05F},
                                            .rotation = Quaternion::from_axis_angle({.z = 1.0F}, 0.13F),
                                            .scale = {.x = 2.4F, .y = 0.035F, .z = 0.1F}}});
}

/// Channel 0 of an RGBA image of @p extent (width × height pixels of 4 values, row stride @p stride pixels).
auto
red(const std::vector<float>& rgba,
    Extent extent,
    std::uint32_t stride) -> std::vector<double>
{
    std::vector<double> values(std::size_t{extent.width} * extent.height);
    for (std::uint32_t y = 0; y < extent.height; ++y)
    {
        for (std::uint32_t x = 0; x < extent.width; ++x)
        {
            values[std::size_t{y} * extent.width + x] = rgba[(std::size_t{y} * stride + x) * 4];
        }
    }
    return values;
}

/// @p image's values (gray: their luma) through T(c) = c / (1 + c), the space temporal anti-aliasing averages in (Karis' 1 / (1 + luma)
/// weights): an HDR edge resolves as it looks after a tonemap.
auto
tonemapped(std::vector<double> image) -> std::vector<double>
{
    for (double& value : image)
    {
        value /= 1.0 + value;
    }
    return image;
}

/// The mean of each @p factor × @p factor block of @p image (@p extent is the result's).
auto
box_downsample(const std::vector<double>& image,
               Extent extent,
               std::uint32_t factor) -> std::vector<double>
{
    std::vector<double> result(std::size_t{extent.width} * extent.height);
    const std::size_t stride = std::size_t{extent.width} * factor;
    for (std::uint32_t y = 0; y < extent.height; ++y)
    {
        for (std::uint32_t x = 0; x < extent.width; ++x)
        {
            double sum = 0.0;
            for (std::uint32_t dy = 0; dy < factor; ++dy)
            {
                for (std::uint32_t dx = 0; dx < factor; ++dx)
                {
                    sum += image[(std::size_t{y} * factor + dy) * stride + std::size_t{x} * factor + dx];
                }
            }
            result[std::size_t{y} * extent.width + x] = sum / (factor * factor);
        }
    }
    return result;
}

/// What the output pass shows of a color whose valid part is its corner of @p source texels, at @p extent: bilinear, half a texel in
/// at the edges (the stride of @p rgba is @p stride pixels).
auto
bilinear_upsample(const std::vector<float>& rgba,
                  std::uint32_t stride,
                  Extent source,
                  Extent extent,
                  std::uint32_t channel = 0) -> std::vector<double>
{
    std::vector<double> result(std::size_t{extent.width} * extent.height);
    const auto at = [&](std::uint32_t x, std::uint32_t y) { return static_cast<double>(rgba[(std::size_t{y} * stride + x) * 4 + channel]); };
    for (std::uint32_t y = 0; y < extent.height; ++y)
    {
        for (std::uint32_t x = 0; x < extent.width; ++x)
        {
            const double u = std::clamp((x + 0.5) / extent.width * source.width, 0.5, source.width - 0.5) - 0.5;
            const double v = std::clamp((y + 0.5) / extent.height * source.height, 0.5, source.height - 0.5) - 0.5;
            const auto x0 = static_cast<std::uint32_t>(u);
            const auto y0 = static_cast<std::uint32_t>(v);
            const std::uint32_t x1 = std::min(x0 + 1, source.width - 1);
            const std::uint32_t y1 = std::min(y0 + 1, source.height - 1);
            const double fx = u - x0;
            const double fy = v - y0;
            result[std::size_t{y} * extent.width + x] =
                (at(x0, y0) * (1.0 - fx) + at(x1, y0) * fx) * (1.0 - fy) + (at(x0, y1) * (1.0 - fx) + at(x1, y1) * fx) * fy;
        }
    }
    return result;
}

/// Writes @p images (values in [0, 1], each of @p extent) side by side as gray into GFX_TEST_PICTURE_DIRECTORY (when set), magnified
/// @p zoom times.
void
write_strip(std::string_view name,
            std::span<const std::vector<double>> images,
            Extent extent,
            std::uint32_t zoom = 4)
{
    const char* const pictures = std::getenv("GFX_TEST_PICTURE_DIRECTORY");
    if (pictures == nullptr)
    {
        return;
    }
    const Extent strip{.width = extent.width * zoom * static_cast<std::uint32_t>(images.size()), .height = extent.height * zoom, .depth = 1};
    RgbaImage picture{.extent = strip, .rgba = std::vector<std::byte>(std::size_t{strip.width} * strip.height * 4)};
    for (std::uint32_t y = 0; y < strip.height; ++y)
    {
        for (std::uint32_t x = 0; x < strip.width; ++x)
        {
            const std::uint32_t image = x / (extent.width * zoom);
            const std::uint32_t source_x = (x % (extent.width * zoom)) / zoom;
            const double value = images[image][std::size_t{y / zoom} * extent.width + source_x];
            const auto level = static_cast<std::byte>(std::clamp(value, 0.0, 1.0) * 255.0 + 0.5);
            const std::size_t texel = (std::size_t{y} * strip.width + x) * 4;
            picture.rgba[texel] = level;
            picture.rgba[texel + 1] = level;
            picture.rgba[texel + 2] = level;
            picture.rgba[texel + 3] = std::byte{255};
        }
    }
    render_graph_examples::write_file(std::filesystem::path{pictures} / std::format("renderer_{}.png", name), render_graph_examples::encode_png(picture));
}

/// The mean absolute difference of two images.
auto
mean_difference(const std::vector<double>& first,
                const std::vector<double>& second) -> double
{
    double sum = 0.0;
    for (std::size_t index = 0; index < first.size(); ++index)
    {
        sum += std::abs(first[index] - second[index]);
    }
    return sum / static_cast<double>(first.size());
}

// ----------------------------------------------------------------------------------------------------------------- motion vectors

/// A 4 × 4 matrix in double precision, row-major.
using MatrixD = std::array<std::array<double, 4>, 4>;

auto
to_double(const Matrix4& matrix) -> MatrixD
{
    MatrixD result{};
    for (std::size_t column = 0; column < 4; ++column)
    {
        const Vector4& values = matrix.columns[column];
        result[0][column] = values.x;
        result[1][column] = values.y;
        result[2][column] = values.z;
        result[3][column] = values.w;
    }
    return result;
}

auto
inverse(MatrixD matrix) -> MatrixD
{
    MatrixD result{};
    for (std::size_t index = 0; index < 4; ++index)
    {
        result[index][index] = 1.0;
    }
    for (std::size_t column = 0; column < 4; ++column)
    {
        std::size_t pivot = column;
        for (std::size_t row = column + 1; row < 4; ++row)
        {
            pivot = std::abs(matrix[row][column]) > std::abs(matrix[pivot][column]) ? row : pivot;
        }
        std::swap(matrix[column], matrix[pivot]);
        std::swap(result[column], result[pivot]);
        const double scale = 1.0 / matrix[column][column];
        for (std::size_t index = 0; index < 4; ++index)
        {
            matrix[column][index] *= scale;
            result[column][index] *= scale;
        }
        for (std::size_t row = 0; row < 4; ++row)
        {
            if (row != column)
            {
                const double factor = matrix[row][column];
                for (std::size_t index = 0; index < 4; ++index)
                {
                    matrix[row][index] -= factor * matrix[column][index];
                    result[row][index] -= factor * result[column][index];
                }
            }
        }
    }
    return result;
}

auto
multiply(const MatrixD& matrix,
         const std::array<double, 4>& vector) -> std::array<double, 4>
{
    std::array<double, 4> result{};
    for (std::size_t row = 0; row < 4; ++row)
    {
        result[row] = matrix[row][0] * vector[0] + matrix[row][1] * vector[1] + matrix[row][2] * vector[2] + matrix[row][3] * vector[3];
    }
    return result;
}

/// The renderer's view-projection of @p camera (its clip conventions; the frame's origin at 0), unjittered.
auto
renderer_view_projection(camera::CameraDescription camera) -> MatrixD
{
    camera.clip = {.depth_range = physics::DepthRange::ZERO_TO_ONE, .reversed_depth = true, .y_axis = camera::NormalizedDeviceYAxis::DOWN};
    return to_double(camera::view_projection_matrix(camera));
}

TEST_P(TemporalGpuTest, MotionVectorsAreTheScreenMotionOfWhatEachPixelShows)
{
    // A floor plane and a cube moving across it, seen by a camera that moves and turns every frame; jittered. Each pixel's motion is
    // where it shows a point now (its unjittered place) minus where last frame's camera saw that point at last frame's place of its
    // instance: the CPU finds the point from the pixel's depth (or, for the background, its direction) and moves it back by the cube's
    // step when the pixel shows the cube. Without anti-aliasing and without motion, every vector is zero.
    constexpr Extent EXTENT{.width = 96, .height = 64, .depth = 1};
    Renderer renderer{*m_device, renderer_description()};
    Scene& scene = renderer.scene();
    const MeshData floor = plane_mesh(12.0F, 4);
    const MeshHandle floor_mesh = scene.add_mesh({.vertices = floor.vertices, .indices = floor.indices});
    const MeshData box = cube_mesh();
    const MeshHandle box_mesh = scene.add_mesh({.vertices = box.vertices, .indices = box.indices});
    const MaterialHandle gray = scene.add_material({.base_color = {.x = 0.5F, .y = 0.5F, .z = 0.5F, .w = 1.0F}});
    (void)scene.add_instance({.mesh = floor_mesh, .material = gray}); // slot 0
    InstanceTransform cube_place{.translation = {.x = -0.8, .y = 0.5, .z = -1.0}, .rotation = Quaternion::from_axis_angle({.y = 1.0F}, 0.4F)};
    const InstanceHandle cube = scene.add_instance({.mesh = box_mesh, .material = gray, .transform = cube_place}); // slot 1
    constexpr std::array<double, 3> CUBE_STEP{0.21, 0.06, 0.15};

    const auto camera_at = [](std::uint32_t step)
    {
        const float t = static_cast<float>(step);
        return test_camera({.x = -1.0F + 0.12F * t, .y = 2.0F + 0.03F * t, .z = 4.0F}, {.x = 0.09F * t, .y = 0.3F, .z = -1.0F},
                           static_cast<float>(EXTENT.width) / static_cast<float>(EXTENT.height));
    };
    ViewDescription description = flat_view(EXTENT, AntiAliasingMethod::TEMPORAL);
    description.ambient = ViewDescription{}.ambient;
    description.camera = camera_at(0);
    const ViewHandle view = renderer.add_view(description);
    GraphRunner runner{*m_device, EXTENT};
    runner.run_frames(renderer, 3); // uploads settle

    ImageReader motion_reader{*m_device, EXTENT, 8};
    ImageReader depth_reader{*m_device, EXTENT, 4};
    ImageReader visibility_reader{*m_device, EXTENT, 8};
    const auto reads = [&](RenderGraph& graph)
    {
        const ViewOutputs& outputs = renderer.outputs(view);
        motion_reader.declare(graph, outputs.motion);
        depth_reader.declare(graph, outputs.depth);
        visibility_reader.declare(graph, outputs.visibility);
    };
    std::size_t checked = 0;
    std::size_t on_cube = 0;
    std::size_t background = 0;
    double largest_error = 0.0;
    double largest_motion = 0.0;
    for (std::uint32_t step = 1; step <= 4; ++step)
    {
        // Move the camera and the cube, then render.
        const camera::CameraDescription previous_camera = description.camera;
        description.camera = camera_at(step);
        renderer.update_view(view, description);
        cube_place.translation = {.x = cube_place.translation.x + CUBE_STEP[0],
                                  .y = cube_place.translation.y + CUBE_STEP[1],
                                  .z = cube_place.translation.z + CUBE_STEP[2]};
        scene.set_transform(cube, cube_place);
        const std::uint64_t frame = runner.run(renderer, reads);
        const std::array<float, 2> jitter = temporal_jitter(frame, 1.0F);
        MatrixD jittered = renderer_view_projection(description.camera);
        for (std::size_t column = 0; column < 4; ++column)
        {
            jittered[0][column] += 2.0 * jitter[0] / EXTENT.width * jittered[3][column];
            jittered[1][column] += 2.0 * jitter[1] / EXTENT.height * jittered[3][column];
        }
        const MatrixD unproject = inverse(jittered);
        const MatrixD previous = renderer_view_projection(previous_camera);
        const std::vector<float> motion = motion_reader.halves();
        const std::vector<float> depth = depth_reader.floats();
        const std::vector<std::uint32_t> visibility = visibility_reader.words();
        for (std::uint32_t y = 0; y < EXTENT.height; ++y)
        {
            for (std::uint32_t x = 0; x < EXTENT.width; ++x)
            {
                const std::size_t pixel = std::size_t{y} * EXTENT.width + x;
                const double ndc_x = (x + 0.5) / EXTENT.width * 2.0 - 1.0;
                const double ndc_y = (y + 0.5) / EXTENT.height * 2.0 - 1.0;
                std::array<double, 4> point = multiply(unproject, {ndc_x, ndc_y, depth[pixel], 1.0});
                if (depth[pixel] > 0.0F)
                {
                    point = {point[0] / point[3], point[1] / point[3], point[2] / point[3], 1.0};
                    if (visibility[pixel * 2] == 2)
                    {
                        point = {point[0] - CUBE_STEP[0], point[1] - CUBE_STEP[1], point[2] - CUBE_STEP[2], 1.0};
                        ++on_cube;
                    }
                }
                else
                {
                    ++background;
                }
                const std::array<double, 4> clip = multiply(previous, point);
                const double expected_x = x + 0.5 - jitter[0] - (clip[0] / clip[3] * 0.5 + 0.5) * EXTENT.width;
                const double expected_y = y + 0.5 - jitter[1] - (clip[1] / clip[3] * 0.5 + 0.5) * EXTENT.height;
                const double error = std::hypot(motion[pixel * 4] - expected_x, motion[pixel * 4 + 1] - expected_y);
                largest_motion = std::max(largest_motion, std::hypot(expected_x, expected_y));
                if (error > largest_error)
                {
                    largest_error = error;
                }
                EXPECT_LT(error, 0.02 + 2.0e-3 * std::hypot(expected_x, expected_y))
                    << "frame " << frame << ", pixel (" << x << ", " << y << "): motion (" << motion[pixel * 4] << ", " << motion[pixel * 4 + 1]
                    << "), expected (" << expected_x << ", " << expected_y << ")";
                ++checked;
            }
        }
    }
    std::println("{}: {} motion vectors ({} of the moving cube, {} of the background, up to {:.2f} pixels) within {:.4f} pixels of the CPU's",
                 m_physical_device->properties().name, checked, on_cube, background, largest_motion, largest_error);
    EXPECT_GT(on_cube, 400U);
    EXPECT_GT(background, 400U);
    EXPECT_GT(largest_motion, 2.0);

    // Still, without jitter: no motion anywhere.
    description.anti_aliasing = AntiAliasingMethod::NONE;
    renderer.update_view(view, description);
    runner.run_frames(renderer, 2);
    (void)runner.run(renderer, reads);
    double stillest = 0.0;
    const std::vector<float> still = motion_reader.halves();
    for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
    {
        stillest = std::max({stillest, std::abs(static_cast<double>(still[pixel * 4])), std::abs(static_cast<double>(still[pixel * 4 + 1]))});
    }
    EXPECT_LT(stillest, 2.0e-3);
    EXPECT_TRUE(take_validation_messages().empty());
}

// ----------------------------------------------------------------------------------------------------------------- anti-aliasing

TEST_P(TemporalGpuTest, TemporalAntiAliasingConvergesTowardTheSupersampledPictureAndHoldsStill)
{
    // White edges at many angles on black, three views of one scene: temporal anti-aliasing, no anti-aliasing, and no anti-aliasing at
    // four times the resolution (its 4 × 4 means are the reference), all compared through T (tonemapped()). Converged, the temporal
    // output is much nearer the reference than one sample a pixel; and from a frame to the next it changes far less than the jittered
    // samples it blends.
    constexpr Extent EXTENT{.width = 96, .height = 96, .depth = 1};
    constexpr Extent LARGE{.width = EXTENT.width * 4, .height = EXTENT.height * 4, .depth = 1};
    Renderer renderer{*m_device, renderer_description()};
    add_edges(renderer.scene());
    const ViewHandle temporal = renderer.add_view(flat_view(EXTENT, AntiAliasingMethod::TEMPORAL));
    const ViewHandle plain = renderer.add_view(flat_view(EXTENT, AntiAliasingMethod::NONE));
    const ViewHandle supersampled = renderer.add_view(flat_view(LARGE, AntiAliasingMethod::NONE));
    GraphRunner runner{*m_device, LARGE};
    runner.run_frames(renderer, 64);
    ImageReader temporal_reader{*m_device, EXTENT, 8};
    ImageReader jittered_reader{*m_device, EXTENT, 8};
    ImageReader plain_reader{*m_device, EXTENT, 8};
    ImageReader supersampled_reader{*m_device, LARGE, 8};
    const auto reads = [&](RenderGraph& graph)
    {
        temporal_reader.declare(graph, renderer.outputs(temporal).temporal);
        jittered_reader.declare(graph, renderer.outputs(temporal).color);
        plain_reader.declare(graph, renderer.outputs(plain).color);
        supersampled_reader.declare(graph, renderer.outputs(supersampled).color);
    };
    (void)runner.run(renderer, reads);
    const std::vector<double> first_temporal = tonemapped(red(temporal_reader.halves(), EXTENT, EXTENT.width));
    const std::vector<double> first_jittered = tonemapped(red(jittered_reader.halves(), EXTENT, EXTENT.width));
    (void)runner.run(renderer, reads);
    const std::vector<double> converged = tonemapped(red(temporal_reader.halves(), EXTENT, EXTENT.width));
    const std::vector<double> jittered = tonemapped(red(jittered_reader.halves(), EXTENT, EXTENT.width));
    const std::vector<double> one_sample = tonemapped(red(plain_reader.halves(), EXTENT, EXTENT.width));
    const std::vector<double> reference = box_downsample(tonemapped(red(supersampled_reader.halves(), LARGE, LARGE.width)), EXTENT, 4);
    const double temporal_error = mean_difference(converged, reference);
    const double plain_error = mean_difference(one_sample, reference);
    const double temporal_change = mean_difference(converged, first_temporal);
    const double jittered_change = mean_difference(jittered, first_jittered);
    std::println("{}: against the 4 × 4 supersampled picture, temporal anti-aliasing {:.5f}, one sample a pixel {:.5f}; from a frame to the "
                 "next the output changes {:.5f}, its jittered samples {:.5f}",
                 m_physical_device->properties().name, temporal_error, plain_error, temporal_change, jittered_change);
    EXPECT_LT(temporal_error, 0.5 * plain_error);
    EXPECT_LT(temporal_change, 0.25 * jittered_change);
    EXPECT_GT(jittered_change, 1.0e-3) << "the samples move from a frame to the next";
    EXPECT_TRUE(take_validation_messages().empty());
}

/// What the moving-bars measurement found at one speed.
struct MovingMeasurement
{
    double temporal_error = 0.0; // mean over the measured frames, against the supersampled pictures (through T)
    double plain_error = 0.0;    // one sample a pixel, the same
    double brightest_trail = 0.0;
    std::size_t trail_pixels = 0;
};

TEST_P(TemporalGpuTest, MovingObjectsKeepTheirEdgesAndLeaveNoTrail)
{
    // A comb of white bars moving across black at four speeds (still, half a pixel, one pixel and 1.3 pixels a frame), the same three
    // views, compared through T. Still, the temporal output is far nearer the supersampled pictures than one sample a pixel; moving whole
    // pixels a frame (the history read at its texels' centers) nearly as near; moving by fractions of a pixel, every frame's read of the
    // history between its texels blurs it a little, which the larger share of the current frame there (RENDERER_TEMPORAL_RESAMPLED_BLEND)
    // keeps near one sample a pixel (the softness temporal anti-aliasing trades for stability; half a pixel a frame is the worst case). At every speed, where the
    // bars were is black again (the history clipped to the neighborhood, the motion of the nearest surface).
    constexpr Extent EXTENT{.width = 96, .height = 96, .depth = 1};
    constexpr Extent LARGE{.width = EXTENT.width * 4, .height = EXTENT.height * 4, .depth = 1};
    // Meters a pixel at the bars' front faces (2.95 m from the camera, its vertical field of view 0.9).
    const double PIXEL = 2.0 * 2.95 * std::tan(0.45) / 96.0;
    const auto measure = [&](double step) -> MovingMeasurement
    {
        Renderer renderer{*m_device, renderer_description()};
        Scene& scene = renderer.scene();
        const auto [mesh, white] = unlit_white(scene);
        std::vector<InstanceHandle> bars{};
        const auto place = [](std::uint32_t bar, double offset) -> InstanceTransform
        {
            return {.translation = {.x = -1.4 + 0.25 * bar + offset},
                    .rotation = Quaternion::from_axis_angle({.z = 1.0F}, 0.08F),
                    .scale = {.x = 0.12F, .y = 1.6F, .z = 0.1F}};
        };
        for (std::uint32_t bar = 0; bar < 6; ++bar)
        {
            bars.push_back(scene.add_instance({.mesh = mesh, .material = white, .transform = place(bar, 0.0)}));
        }
        const ViewHandle temporal = renderer.add_view(flat_view(EXTENT, AntiAliasingMethod::TEMPORAL));
        const ViewHandle plain = renderer.add_view(flat_view(EXTENT, AntiAliasingMethod::NONE));
        const ViewHandle supersampled = renderer.add_view(flat_view(LARGE, AntiAliasingMethod::NONE));
        GraphRunner runner{*m_device, LARGE};
        runner.run_frames(renderer, 4);
        ImageReader temporal_reader{*m_device, EXTENT, 8};
        ImageReader plain_reader{*m_device, EXTENT, 8};
        ImageReader supersampled_reader{*m_device, LARGE, 8};
        const auto reads = [&](RenderGraph& graph)
        {
            temporal_reader.declare(graph, renderer.outputs(temporal).temporal);
            plain_reader.declare(graph, renderer.outputs(plain).color);
            supersampled_reader.declare(graph, renderer.outputs(supersampled).color);
        };
        MovingMeasurement measured{};
        constexpr std::uint32_t FRAMES = 32;
        for (std::uint32_t frame = 1; frame <= FRAMES; ++frame)
        {
            for (std::uint32_t bar = 0; bar < bars.size(); ++bar)
            {
                scene.set_transform(bars[bar], place(bar, step * frame));
            }
            (void)runner.run(renderer, reads);
            if (frame <= 16)
            {
                continue; // measured once the history has seen the motion for a while
            }
            const std::vector<double> output = tonemapped(red(temporal_reader.halves(), EXTENT, EXTENT.width));
            const std::vector<double> reference = box_downsample(tonemapped(red(supersampled_reader.halves(), LARGE, LARGE.width)), EXTENT, 4);
            const std::vector<double> one_sample = tonemapped(red(plain_reader.halves(), EXTENT, EXTENT.width));
            measured.temporal_error += mean_difference(output, reference) / 16.0;
            measured.plain_error += mean_difference(one_sample, reference) / 16.0;
            if (frame == FRAMES)
            {
                const std::array strip{output, one_sample, reference};
                write_strip(std::format("temporal_moving_{:.2f}_device{}", step / PIXEL, GetParam()), strip, EXTENT);
            }
            // The trail: pixels whose reference and its neighbors within 2 pixels are black.
            for (std::uint32_t y = 2; y + 2 < EXTENT.height; ++y)
            {
                for (std::uint32_t x = 2; x + 2 < EXTENT.width; ++x)
                {
                    bool black = true;
                    for (std::uint32_t neighbor = 0; neighbor < 25 && black; ++neighbor)
                    {
                        black = reference[(std::size_t{y} + neighbor / 5 - 2) * EXTENT.width + x + neighbor % 5 - 2] == 0.0;
                    }
                    if (black)
                    {
                        measured.brightest_trail = std::max(measured.brightest_trail, output[std::size_t{y} * EXTENT.width + x]);
                        ++measured.trail_pixels;
                    }
                }
            }
        }
        EXPECT_TRUE(take_validation_messages().empty());
        return measured;
    };
    for (const auto [pixels, bound] : std::array<std::pair<double, double>, 4>{{{0.0, 0.5}, {0.5, 1.15}, {1.0, 0.75}, {1.3, 1.1}}})
    {
        const MovingMeasurement measured = measure(pixels * PIXEL);
        std::println("{}: bars moving {:.1f} pixels a frame, against the 4 × 4 supersampled pictures: temporal anti-aliasing {:.5f}, one sample "
                     "a pixel {:.5f} ({:.2f}); the brightest of {} black pixels {:.5f}",
                     m_physical_device->properties().name, pixels, measured.temporal_error, measured.plain_error,
                     measured.temporal_error / measured.plain_error, measured.trail_pixels, measured.brightest_trail);
        EXPECT_LT(measured.temporal_error, bound * measured.plain_error) << pixels << " pixels a frame";
        EXPECT_GT(measured.trail_pixels, 16U * 1000U);
        EXPECT_LT(measured.brightest_trail, 0.02) << pixels << " pixels a frame";
    }
}

// ----------------------------------------------------------------------------------------------------------------- dynamic resolution

TEST_P(TemporalGpuTest, UpscalingFromHalfTheResolutionBeatsBilinearUpsampling)
{
    // The edges at half the resolution: temporal upscaling into the full extent against the supersampled reference, and the same half
    // resolution upsampled bilinearly as the output pass does without temporal anti-aliasing (the CPU's copy of its filter; checked
    // against the output itself in OutputsUpsampleASmallerRenderExtent).
    constexpr Extent EXTENT{.width = 96, .height = 96, .depth = 1};
    constexpr Extent HALF{.width = 48, .height = 48, .depth = 1};
    constexpr Extent LARGE{.width = EXTENT.width * 4, .height = EXTENT.height * 4, .depth = 1};
    Renderer renderer{*m_device, renderer_description()};
    add_edges(renderer.scene());
    const ViewHandle upscaled = renderer.add_view(flat_view(EXTENT, AntiAliasingMethod::TEMPORAL, 0.5F));
    const ViewHandle plain = renderer.add_view(flat_view(EXTENT, AntiAliasingMethod::NONE, 0.5F));
    const ViewHandle supersampled = renderer.add_view(flat_view(LARGE, AntiAliasingMethod::NONE));
    GraphRunner runner{*m_device, LARGE};
    runner.run_frames(renderer, 96);
    ImageReader upscaled_reader{*m_device, EXTENT, 8};
    ImageReader plain_reader{*m_device, EXTENT, 8};
    ImageReader supersampled_reader{*m_device, LARGE, 8};
    (void)runner.run(renderer,
                     [&](RenderGraph& graph)
                     {
                         upscaled_reader.declare(graph, renderer.outputs(upscaled).temporal);
                         plain_reader.declare(graph, renderer.outputs(plain).color);
                         supersampled_reader.declare(graph, renderer.outputs(supersampled).color);
                     });
    EXPECT_EQ(renderer.outputs(upscaled).render_extent, HALF);
    EXPECT_EQ(renderer.outputs(plain).render_extent, HALF);
    const std::vector<double> reference = box_downsample(tonemapped(red(supersampled_reader.halves(), LARGE, LARGE.width)), EXTENT, 4);
    const double upscaled_error = mean_difference(tonemapped(red(upscaled_reader.halves(), EXTENT, EXTENT.width)), reference);
    const double bilinear_error = mean_difference(tonemapped(bilinear_upsample(plain_reader.halves(), EXTENT.width, HALF, EXTENT)), reference);
    std::println("{}: from half the resolution against the 4 × 4 supersampled picture, temporal upscaling {:.5f}, bilinear {:.5f}",
                 m_physical_device->properties().name, upscaled_error, bilinear_error);
    EXPECT_LT(upscaled_error, 0.6 * bilinear_error);
    EXPECT_TRUE(take_validation_messages().empty());
}

/// The output pass's encoding of a linear value (its tonemap first when @p tonemap): the byte it writes.
auto
encoded(double value,
        bool tonemap) -> double
{
    if (tonemap)
    {
        value = std::clamp((value * (2.51 * value + 0.03)) / (value * (2.43 * value + 0.59) + 0.14), 0.0, 1.0);
    }
    value = std::clamp(value, 0.0, 1.0);
    const double srgb = value <= 0.0031308 ? value * 12.92 : 1.055 * std::pow(value, 1.0 / 2.4) - 0.055;
    return srgb * 255.0;
}

TEST_P(TemporalGpuTest, OutputsUpsampleASmallerRenderExtent)
{
    // Views at 0.6 of their extent without temporal anti-aliasing: the shaded picture upsampled bilinearly (the color's valid corner
    // only, half a texel in at its edges), a debug view to the nearest texel (its values are not blended).
    constexpr Extent EXTENT{.width = 80, .height = 50, .depth = 1};
    Renderer renderer{*m_device, renderer_description()};
    TestScene world{};
    world.build(renderer.scene());
    ViewDescription description{.camera = test_camera({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, 1.6F),
                                .extent = EXTENT,
                                .culling = CullingMode::FRUSTUM,
                                .render_scale = 0.6F,
                                .debug_name = "upsampled view"};
    const ViewHandle shaded = renderer.add_view(description);
    description.debug_view = DebugView::NORMALS;
    const ViewHandle normals = renderer.add_view(description);
    GraphRunner runner{*m_device, EXTENT};
    runner.run_frames(renderer, 4);
    std::array<ImageReader, 2> colors{ImageReader{*m_device, EXTENT, 8}, ImageReader{*m_device, EXTENT, 8}};
    std::array<ImageReader, 2> outputs{ImageReader{*m_device, EXTENT, 4}, ImageReader{*m_device, EXTENT, 4}};
    (void)runner.run(renderer,
                     [&](RenderGraph& graph)
                     {
                         colors[0].declare(graph, renderer.outputs(shaded).color);
                         outputs[0].declare(graph, renderer.outputs(shaded).output);
                         colors[1].declare(graph, renderer.outputs(normals).color);
                         outputs[1].declare(graph, renderer.outputs(normals).output);
                     });
    const Extent render = renderer.outputs(shaded).render_extent;
    EXPECT_EQ(render, (Extent{.width = 48, .height = 30, .depth = 1}));
    double largest_bilinear = 0.0;
    double largest_nearest = 0.0;
    for (std::uint32_t channel = 0; channel < 3; ++channel)
    {
        const std::vector<double> expected = bilinear_upsample(colors[0].halves(), EXTENT.width, render, EXTENT, channel);
        const std::vector<float> normal_colors = colors[1].halves();
        const std::vector<std::byte> shaded_bytes = outputs[0].bytes();
        const std::vector<std::byte> normal_bytes = outputs[1].bytes();
        for (std::uint32_t y = 0; y < EXTENT.height; ++y)
        {
            for (std::uint32_t x = 0; x < EXTENT.width; ++x)
            {
                const std::size_t pixel = std::size_t{y} * EXTENT.width + x;
                const double bilinear = encoded(expected[pixel], true);
                largest_bilinear = std::max(largest_bilinear, std::abs(std::to_integer<int>(shaded_bytes[pixel * 4 + channel]) - bilinear));
                const auto source_x = std::min(static_cast<std::uint32_t>((x + 0.5) * render.width / EXTENT.width), render.width - 1);
                const auto source_y = std::min(static_cast<std::uint32_t>((y + 0.5) * render.height / EXTENT.height), render.height - 1);
                const double nearest = encoded(normal_colors[(std::size_t{source_y} * EXTENT.width + source_x) * 4 + channel], false);
                largest_nearest = std::max(largest_nearest, std::abs(std::to_integer<int>(normal_bytes[pixel * 4 + channel]) - nearest));
            }
        }
    }
    std::println("{}: upsampled outputs within {:.3f} (bilinear, shaded) and {:.3f} (nearest, debug view) steps of the CPU's",
                 m_physical_device->properties().name, largest_bilinear, largest_nearest);
    EXPECT_LT(largest_bilinear, 2.0); // the GPU's bilinear weights have 8 bits
    EXPECT_LT(largest_nearest, 0.75);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(TemporalGpuTest, RenderScalesChangeEveryFrameWithoutCompilingOrMakingImages)
{
    // A temporally anti-aliased view of the test scene whose render scale changes every frame (dynamic resolution): the graph's plan is
    // the same whatever the scale (images keep the view's extent; the passes work within the render extent), so nothing compiles, no
    // frame in flight builds transients again and no history is remade; the output stays finite and, held at one scale, converges to
    // the picture a constant scale gives.
    constexpr Extent EXTENT{.width = 96, .height = 54, .depth = 1};
    Renderer renderer{*m_device, renderer_description()};
    TestScene world{};
    world.build(renderer.scene());
    ViewDescription description{.camera = test_camera({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, 96.0F / 54.0F),
                                .extent = EXTENT,
                                .culling = CullingMode::FRUSTUM_AND_OCCLUSION,
                                .ambient_occlusion = AmbientOcclusionMethod::SCREEN_SPACE,
                                .reflections = ReflectionMethod::SCREEN_SPACE,
                                .anti_aliasing = AntiAliasingMethod::TEMPORAL,
                                .debug_name = "dynamic resolution view"};
    const ViewHandle view = renderer.add_view(description);
    GraphRunner runner{*m_device, EXTENT};
    ImageReader output_reader{*m_device, EXTENT, 8};
    // Warmed up with the frames' own read-back (a change of the declarations compiles, and the next frame once more: its histories'
    // final states are the new plan's).
    for (std::uint32_t frame = 0; frame < 6; ++frame)
    {
        (void)runner.run(renderer, [&](RenderGraph& graph) { output_reader.declare(graph, renderer.outputs(view).temporal); });
    }
    const RenderGraphStatistics before = runner.graph().statistics();
    constexpr std::array<float, 5> SCALES{1.0F, 0.75F, 0.5F, 0.62F, 0.9F};
    for (std::uint32_t frame = 0; frame < 40; ++frame)
    {
        description.render_scale = SCALES[frame % SCALES.size()];
        renderer.update_view(view, description);
        (void)runner.run(renderer, [&](RenderGraph& graph) { output_reader.declare(graph, renderer.outputs(view).temporal); });
        for (const float value : output_reader.halves())
        {
            ASSERT_TRUE(std::isfinite(value)) << "frame " << frame;
        }
    }
    const RenderGraphStatistics& after = runner.graph().statistics();
    std::println("{}: 40 frames at changing render scales: {} compilations, {} slot builds, {} history remakes",
                 m_physical_device->properties().name, after.compilations - before.compilations, after.slot_builds - before.slot_builds,
                 after.history_remakes - before.history_remakes);
    EXPECT_EQ(after.compilations, before.compilations);
    EXPECT_EQ(after.slot_builds, before.slot_builds);
    EXPECT_EQ(after.history_remakes, before.history_remakes);

    // Held at 0.62, the picture converges to the one a view at 0.62 from its start gives.
    description.render_scale = 0.62F;
    renderer.update_view(view, description);
    runner.run_frames(renderer, 48);
    (void)runner.run(renderer, [&](RenderGraph& graph) { output_reader.declare(graph, renderer.outputs(view).temporal); });
    const std::vector<float> held = output_reader.halves();
    Renderer steady_renderer{*m_device, renderer_description()};
    TestScene steady_world{};
    steady_world.build(steady_renderer.scene());
    const ViewHandle steady = steady_renderer.add_view(description);
    GraphRunner steady_runner{*m_device, EXTENT};
    steady_runner.run_frames(steady_renderer, 53);
    (void)steady_runner.run(steady_renderer, [&](RenderGraph& graph) { output_reader.declare(graph, steady_renderer.outputs(steady).temporal); });
    const std::vector<float> constant = output_reader.halves();
    double largest = 0.0;
    double sum = 0.0;
    for (std::size_t index = 0; index < held.size(); ++index)
    {
        if (index % 4 != 3)
        {
            const double difference = std::abs(held[index] - constant[index]) / (1.0 + constant[index]);
            largest = std::max(largest, difference);
            sum += difference;
        }
    }
    std::println("{}: held at one scale after changing ones, the picture differs from a constant scale's by {:.5f} on average, {:.4f} at most",
                 m_physical_device->properties().name, sum / static_cast<double>(held.size() * 3 / 4), largest);
    EXPECT_LT(sum / static_cast<double>(held.size() * 3 / 4), 2.0e-3);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(TemporalGpuTest, ARenderScaleRendersInTheCornerWhatASmallerViewRendersWhole)
{
    // A view of 96 × 64 at render scale 0.5 renders the pixel grid a view of 48 × 32 at scale 1 renders (the same projection): its
    // images' corner holds what the smaller view's images hold whole, through every pass that sizes its work by the render extent
    // (culling and the depth pyramid, lights' clusters, the resolve and tiles, ambient occlusion, screen-space reflections reading last
    // frame's color (the camera moves every frame), shadows, the traced effects, path tracing), to the bit.
    constexpr Extent EXTENT{.width = 96, .height = 64, .depth = 1};
    constexpr Extent HALF{.width = 48, .height = 32, .depth = 1};
    struct Configuration
    {
        std::string_view name;
        TraceMethod tracing;
        AmbientOcclusionMethod occlusion;
        ReflectionMethod reflections;
        ShadowSource shadows;
        bool path_tracing;
    };
    constexpr std::array<Configuration, 3> CONFIGURATIONS{
        Configuration{"screen space", TraceMethod::NONE, AmbientOcclusionMethod::SCREEN_SPACE, ReflectionMethod::SCREEN_SPACE, ShadowSource::MAPS, false},
        Configuration{"ray traced", TraceMethod::SOFTWARE, AmbientOcclusionMethod::RAY_TRACED, ReflectionMethod::RAY_TRACED, ShadowSource::RAY_TRACED, false},
        Configuration{"path traced", TraceMethod::SOFTWARE, AmbientOcclusionMethod::NONE, ReflectionMethod::ENVIRONMENT, ShadowSource::MAPS, true}};
    for (const Configuration& configuration : CONFIGURATIONS)
    {
        RendererDescription renderer_settings = renderer_description();
        renderer_settings.scene.maximum_trace_words = 1U << 20U;
        renderer_settings.tracing = configuration.tracing;
        const auto view_at = [&](std::uint32_t frame, Extent extent, float scale)
        {
            const float x = 0.15F * static_cast<float>(frame);
            return ViewDescription{.camera = test_camera({.x = 1.0F + x, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, 1.5F),
                                   .extent = extent,
                                   .culling = CullingMode::FRUSTUM_AND_OCCLUSION,
                                   .ambient_occlusion = configuration.occlusion,
                                   .reflections = configuration.reflections,
                                   .shadows = configuration.shadows,
                                   .render_scale = scale,
                                   .path_tracing = configuration.path_tracing,
                                   .debug_name = "corner view"};
        };
        Renderer scaled_renderer{*m_device, renderer_settings};
        Renderer small_renderer{*m_device, renderer_settings};
        TestScene scaled_world{};
        TestScene small_world{};
        scaled_world.build(scaled_renderer.scene());
        small_world.build(small_renderer.scene());
        const ViewHandle scaled = scaled_renderer.add_view(view_at(0, EXTENT, 0.5F));
        const ViewHandle small = small_renderer.add_view(view_at(0, HALF, 1.0F));
        GraphRunner scaled_runner{*m_device, EXTENT};
        GraphRunner small_runner{*m_device, HALF};
        ImageReader scaled_color{*m_device, EXTENT, 8};
        ImageReader small_color{*m_device, HALF, 8};
        ImageReader scaled_depth{*m_device, EXTENT, 4};
        ImageReader small_depth{*m_device, HALF, 4};
        double largest = 0.0;
        std::size_t compared = 0;
        std::size_t covered = 0;
        for (std::uint32_t frame = 0; frame < 5; ++frame)
        {
            scaled_renderer.update_view(scaled, view_at(frame, EXTENT, 0.5F));
            small_renderer.update_view(small, view_at(frame, HALF, 1.0F));
            (void)scaled_runner.run(scaled_renderer,
                                    [&](RenderGraph& graph)
                                    {
                                        scaled_color.declare(graph, scaled_renderer.outputs(scaled).color);
                                        scaled_depth.declare(graph, scaled_renderer.outputs(scaled).depth);
                                    });
            (void)small_runner.run(small_renderer,
                                   [&](RenderGraph& graph)
                                   {
                                       small_color.declare(graph, small_renderer.outputs(small).color);
                                       small_depth.declare(graph, small_renderer.outputs(small).depth);
                                   });
            if (frame < 2)
            {
                continue; // uploads settle; the reflections have a last frame
            }
            const std::vector<float> scaled_colors = scaled_color.halves();
            const std::vector<float> small_colors = small_color.halves();
            const std::vector<float> scaled_depths = scaled_depth.floats();
            const std::vector<float> small_depths = small_depth.floats();
            for (std::uint32_t y = 0; y < HALF.height; ++y)
            {
                for (std::uint32_t x = 0; x < HALF.width; ++x)
                {
                    const std::size_t corner = std::size_t{y} * EXTENT.width + x;
                    const std::size_t whole = std::size_t{y} * HALF.width + x;
                    ASSERT_EQ(scaled_depths[corner], small_depths[whole]) << configuration.name << ", frame " << frame << ", pixel (" << x << ", " << y << ")";
                    covered += small_depths[whole] != 0.0F ? 1U : 0U;
                    for (std::uint32_t channel = 0; channel < 3; ++channel)
                    {
                        largest = std::max(largest, static_cast<double>(std::abs(scaled_colors[corner * 4 + channel] - small_colors[whole * 4 + channel])));
                    }
                    ++compared;
                }
            }
        }
        std::println("{} ({}): {} pixels of the corner against the smaller view's ({} covered), colors within {}", m_physical_device->properties().name,
                     configuration.name, compared, covered, largest);
        EXPECT_GT(covered, compared / 2) << "the views show the scene";
        EXPECT_EQ(largest, 0.0) << configuration.name;
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(TemporalGpuTest, PathTracedViewsAccumulateInsteadOfJittering)
{
    // A path-traced view asking for temporal anti-aliasing: its paths already sample the whole pixel, and a jitter would change its
    // constants every frame (its accumulation would start again each time): it neither jitters nor runs the temporal pass.
    constexpr Extent EXTENT{.width = 48, .height = 32, .depth = 1};
    RendererDescription settings = renderer_description();
    settings.scene.maximum_trace_words = 1U << 20U;
    settings.tracing = TraceMethod::SOFTWARE;
    Renderer renderer{*m_device, settings};
    TestScene world{};
    world.build(renderer.scene());
    const ViewHandle view = renderer.add_view({.camera = test_camera({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, 1.5F),
                                               .extent = EXTENT,
                                               .culling = CullingMode::FRUSTUM,
                                               .anti_aliasing = AntiAliasingMethod::TEMPORAL,
                                               .path_tracing = true,
                                               .debug_name = "path-traced view"});
    GraphRunner runner{*m_device, EXTENT};
    runner.run_frames(renderer, 4); // the scene uploaded
    std::uint32_t settled = 0;
    (void)runner.run(renderer, [&](RenderGraph&) { settled = renderer.outputs(view).path_samples; });
    runner.run_frames(renderer, 2);
    std::uint32_t samples = 0;
    bool temporal = true;
    (void)runner.run(renderer,
                     [&](RenderGraph&)
                     {
                         samples = renderer.outputs(view).path_samples;
                         temporal = renderer.outputs(view).temporal.is_valid();
                     });
    EXPECT_GE(settled, 1U);
    EXPECT_EQ(samples, settled + 3);
    EXPECT_FALSE(temporal);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(TemporalGpuTest, RenderScalesOutsideTheirRangeAndTheGraphsRenderScaleAreRefused)
{
    constexpr Extent EXTENT{.width = 32, .height = 32, .depth = 1};
    Renderer renderer{*m_device, renderer_description()};
    for (const float scale : {0.0F, -0.5F, 1.5F, std::numeric_limits<float>::quiet_NaN()})
    {
        EXPECT_THROW((void)renderer.add_view(flat_view(EXTENT, AntiAliasingMethod::TEMPORAL, scale)), InvalidUsageError) << scale;
    }
    const ViewHandle view = renderer.add_view(flat_view(EXTENT, AntiAliasingMethod::TEMPORAL, 0.25F));
    EXPECT_EQ(render_extent(EXTENT, 0.25F), (Extent{.width = 8, .height = 8, .depth = 1}));
    EXPECT_EQ(render_extent(EXTENT, 0.001F), (Extent{.width = 1, .height = 1, .depth = 1}));
    ViewDescription changed = flat_view(EXTENT, AntiAliasingMethod::TEMPORAL, 2.0F);
    EXPECT_THROW(renderer.update_view(view, changed), InvalidUsageError);
    RenderGraph graph{*m_device, {.frames_in_flight = 2, .reference_extent = EXTENT, .debug_name = "refusal graph"}};
    graph.begin_frame(1);
    graph.set_render_scale(0.5F);
    EXPECT_THROW(renderer.declare(graph), InvalidUsageError);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(TemporalGpuTest, TheJitterSequenceCoversThePixel)
{
    // Halton (2, 3) from index 1: in (−0.5, 0.5), its phases' mean near the pixel's center, more phases at smaller scales.
    EXPECT_EQ(jitter_phases(1.0F), RENDERER_JITTER_PHASES);
    EXPECT_EQ(jitter_phases(0.5F), 4 * RENDERER_JITTER_PHASES);
    EXPECT_EQ(jitter_phases(0.1F), RENDERER_MAXIMUM_JITTER_PHASES);
    for (const float scale : {1.0F, 0.5F})
    {
        const std::uint32_t phases = jitter_phases(scale);
        double mean_x = 0.0;
        double mean_y = 0.0;
        for (std::uint64_t frame = 0; frame < phases; ++frame)
        {
            const std::array<float, 2> jitter = temporal_jitter(frame, scale);
            EXPECT_GT(jitter[0], -0.5F);
            EXPECT_LT(jitter[0], 0.5F);
            EXPECT_GT(jitter[1], -0.5F);
            EXPECT_LT(jitter[1], 0.5F);
            EXPECT_EQ(jitter, temporal_jitter(frame + phases, scale)) << "the sequence repeats";
            mean_x += jitter[0];
            mean_y += jitter[1];
        }
        EXPECT_LT(std::abs(mean_x / phases), 0.07);
        EXPECT_LT(std::abs(mean_y / phases), 0.07);
    }
    EXPECT_EQ(temporal_jitter(0, 1.0F), (std::array<float, 2>{0.0F, static_cast<float>(1.0 / 3.0 - 0.5)}));
}

// ----------------------------------------------------------------------------------------------------------------- pictures

TEST_P(TemporalGpuTest, UpscaledTemporalPictureAgainstItsReference)
{
    // The test scene through temporal upscaling from two thirds of the resolution, converged.
    constexpr Extent EXTENT{.width = 480, .height = 270, .depth = 1};
    Renderer renderer{*m_device, renderer_description()};
    TestScene world{};
    world.build(renderer.scene());
    const ViewHandle view = renderer.add_view({.camera = test_camera({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, 480.0F / 270.0F),
                                               .extent = EXTENT,
                                               .culling = CullingMode::FRUSTUM,
                                               .anti_aliasing = AntiAliasingMethod::TEMPORAL,
                                               .render_scale = 2.0F / 3.0F,
                                               .debug_name = "upscaled view"});
    GraphRunner runner{*m_device, EXTENT};
    runner.run_frames(renderer, 40);
    ImageReader output_reader{*m_device, EXTENT, 4};
    (void)runner.run(renderer, [&](RenderGraph& graph) { output_reader.declare(graph, renderer.outputs(view).output); });
    const RgbaImage picture{.extent = EXTENT, .rgba = output_reader.bytes()};
    if (const char* const pictures = std::getenv("GFX_TEST_PICTURE_DIRECTORY"); pictures != nullptr)
    {
        render_graph_examples::write_file(std::filesystem::path{pictures} / std::format("renderer_temporal_upscaled_device{}.png", GetParam()),
                                          render_graph_examples::encode_png(picture));
    }
    const std::filesystem::path reference_path = std::filesystem::path{GFX_RENDERER_TEST_REFERENCES} / "temporal_upscaled.png";
    ASSERT_TRUE(std::filesystem::exists(reference_path)) << "no reference picture " << reference_path;
    const RgbaImage reference = render_graph_examples::decode_png(render_graph_examples::read_file(reference_path));
    const render_graph_examples::ImageComparison comparison = render_graph_examples::compare_images(picture, reference);
    std::println("temporal_upscaled: against the reference, CIEDE2000 mean {:.3f}, 99th percentile {:.3f}, largest {:.2f}; SSIM {:.4f}",
                 comparison.mean_delta_e, comparison.p99_delta_e, comparison.maximum_delta_e, comparison.mean_ssim);
    constexpr render_graph_examples::ImageTolerance TOLERANCE{.p99_delta_e = 1.5, .mean_ssim = 0.99};
    EXPECT_TRUE(render_graph_examples::within(comparison, TOLERANCE))
        << "CIEDE2000 mean " << comparison.mean_delta_e << ", 99th percentile " << comparison.p99_delta_e << ", SSIM " << comparison.mean_ssim;
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(TemporalGpuTest, TheTemporalPassesAreMeasured)
{
    // The test scene at 1920 × 1080: one sample a pixel at full resolution, temporal anti-aliasing at full resolution, and temporal
    // upscaling from 2/3 and 1/2 of it: the GPU time of the temporal pass, of the passes that scale with the render extent, and of the
    // whole frame.
    constexpr Extent EXTENT{.width = 1920, .height = 1080, .depth = 1};
    struct Case
    {
        std::string_view name;
        AntiAliasingMethod anti_aliasing;
        float render_scale;
    };
    constexpr std::array<Case, 4> CASES{Case{"one sample a pixel", AntiAliasingMethod::NONE, 1.0F},
                                        Case{"temporal anti-aliasing", AntiAliasingMethod::TEMPORAL, 1.0F},
                                        Case{"temporal upscaling from 2/3", AntiAliasingMethod::TEMPORAL, 2.0F / 3.0F},
                                        Case{"temporal upscaling from 1/2", AntiAliasingMethod::TEMPORAL, 0.5F}};
    for (const Case& measured : CASES)
    {
        Renderer renderer{*m_device, renderer_description()};
        TestScene world{};
        world.build(renderer.scene());
        (void)renderer.add_view({.camera = test_camera({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, 1920.0F / 1080.0F),
                                 .extent = EXTENT,
                                 .culling = CullingMode::FRUSTUM_AND_OCCLUSION,
                                 .ambient_occlusion = AmbientOcclusionMethod::SCREEN_SPACE,
                                 .reflections = ReflectionMethod::SCREEN_SPACE,
                                 .anti_aliasing = measured.anti_aliasing,
                                 .render_scale = measured.render_scale,
                                 .debug_name = "measured view"});
        GraphRunner runner{*m_device, EXTENT};
        std::map<std::string, double> totals{};
        double frame_total = 0.0;
        std::uint32_t timed = 0;
        for (std::uint32_t frame = 0; frame < 20; ++frame)
        {
            (void)runner.run(renderer, [](RenderGraph&) {});
            const std::span<const PassTiming> timings = runner.graph().pass_timings();
            if (frame >= 4 && !timings.empty())
            {
                ++timed;
                for (const PassTiming& timing : timings)
                {
                    totals[std::string{timing.name}] += timing.milliseconds;
                    frame_total += timing.milliseconds;
                }
            }
        }
        ASSERT_GT(timed, 0U);
        std::println("{} ({}): GPU time a frame {:.3f} ms", m_physical_device->properties().name, measured.name, frame_total / timed);
        for (const auto& [name, milliseconds] : totals)
        {
            if (name.find("temporal") != std::string::npos || name.ends_with(": output") || name.ends_with(": shade") ||
                name.ends_with(": resolve") || name.ends_with(": visibility") || name.ends_with(": reflections") ||
                name.ends_with(": ambient occlusion"))
            {
                std::println("  {:<52} {:8.3f} ms", name, milliseconds / timed);
            }
        }
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

} // namespace
