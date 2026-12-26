// The renderer's screen-space effects (render-design.md R10a) on every GPU of the machine, with the validation layers and
// synchronization validation: ground-truth ambient occlusion against its CPU reference (gfx.renderer:screen_space) on the depth and
// normals read back, an open plane seen head-on unoccluded, the ground beside a box occluded and far from it not; screen-space
// reflections on a mirror floor against the boxes the CPU's mirrored rays meet.
#include <gtest/gtest.h>

#include "lit_reader.hpp"

namespace
{

using namespace gfx::tests::renderer_gpu;
using namespace gfx::tests::renderer_lit;

/// Copies a one-layer texture of the frame's graph (level 0) into a host buffer.
class ImageReader
{
public:
    ImageReader(Device& device,
                Extent extent,
                std::uint32_t texel_bytes)
        : m_extent{extent}
        , m_buffer{device.create_buffer({.size = std::uint64_t{extent.width} * extent.height * texel_bytes,
                                         .usage = BufferUsage::TRANSFER_DESTINATION,
                                         .location = MemoryLocation::HOST_READBACK,
                                         .bindless = false,
                                         .debug_name = "test: image read back"})}
    {
    }

    void declare(RenderGraph& graph,
                 GraphTexture texture)
    {
        ImportedBuffer imported = ImportedBuffer::of(*m_buffer);
        imported.initial_state = ResourceState::UNDEFINED;
        imported.final_state = ResourceState::HOST_READ;
        const GraphBuffer buffer = graph.import_buffer(imported);
        struct Read
        {
            GraphTexture texture{};
            GraphBuffer buffer{};
        };
        graph.add_transfer_pass<Read>(
            "test: image read back",
            [&](PassBuilder& pass, Read& data)
            {
                data.texture = texture;
                pass.read(texture, ResourceState::TRANSFER_SOURCE);
                data.buffer = pass.write(buffer, ResourceState::TRANSFER_DESTINATION);
            },
            [extent = m_extent](const Read& data, PassContext& context, TransferRecorder& recorder)
            {
                const std::array region{BufferImageCopyRegion{.image_extent = extent}};
                recorder.copy_image_to_buffer(context.image(data.texture), ImageLayout::TRANSFER_SOURCE, context.buffer(data.buffer), region);
            });
    }

    [[nodiscard]] auto floats() const -> std::vector<float>
    {
        m_buffer->invalidate_mapped_range();
        const std::span<const std::byte> bytes = m_buffer->mapped_memory();
        std::vector<float> values(bytes.size() / 4);
        std::memcpy(values.data(), bytes.data(), values.size() * 4);
        return values;
    }

    [[nodiscard]] auto halves() const -> std::vector<float>
    {
        m_buffer->invalidate_mapped_range();
        const std::span<const std::byte> bytes = m_buffer->mapped_memory();
        std::vector<float> values(bytes.size() / 2);
        for (std::size_t index = 0; index < values.size(); ++index)
        {
            std::uint16_t bits = 0;
            std::memcpy(&bits, bytes.data() + index * 2, 2);
            values[index] = lit_half_to_float(bits);
        }
        return values;
    }

private:
    Extent m_extent{};
    std::unique_ptr<Buffer> m_buffer{};
};

/// What a frame of the screen-space tests reads back.
struct ScreenSpaceReadback
{
    LitReadback lit{};
    std::vector<float> horizons{};    // one per pixel (ambient occlusion)
    std::vector<float> occlusion{};   // one per pixel (ambient occlusion, blurred)
    std::vector<float> reflections{}; // RGBA per pixel (reflections)
};

/// Runs frames of a renderer's view, reading back the G-buffer and the screen-space effects' images of the last.
class ScreenSpaceRunner
{
public:
    ScreenSpaceRunner(Device& device,
                      Extent extent)
        : m_graph{device, {.frames_in_flight = 2, .reference_extent = extent, .debug_name = "screen-space test graph"}}
        , m_lit{device, extent}
        , m_horizons{device, extent, 4}
        , m_occlusion{device, extent, 4}
        , m_reflections{device, extent, 8}
    {
    }

    ~ScreenSpaceRunner()
    {
        m_graph.wait_idle();
    }

    ScreenSpaceRunner(const ScreenSpaceRunner&) = delete;
    auto operator=(const ScreenSpaceRunner&) -> ScreenSpaceRunner& = delete;

    auto run(Renderer& renderer,
             ViewHandle view,
             std::uint32_t frames) -> ScreenSpaceReadback
    {
        bool occlusion = false;
        bool reflections = false;
        for (std::uint32_t frame = 0; frame < frames; ++frame)
        {
            ++m_frame;
            m_graph.begin_frame(m_frame);
            renderer.declare(m_graph);
            const ViewOutputs& outputs = renderer.outputs(view);
            m_lit.declare(m_graph, outputs);
            occlusion = outputs.ambient_occlusion.is_valid();
            reflections = outputs.reflections.is_valid();
            if (occlusion)
            {
                m_horizons.declare(m_graph, outputs.ambient_occlusion_horizons);
                m_occlusion.declare(m_graph, outputs.ambient_occlusion);
            }
            if (reflections)
            {
                m_reflections.declare(m_graph, outputs.reflections);
            }
            m_graph.execute();
            m_graph.wait_idle();
        }
        ScreenSpaceReadback readback{.lit = m_lit.read()};
        if (occlusion)
        {
            readback.horizons = m_horizons.floats();
            readback.occlusion = m_occlusion.floats();
        }
        if (reflections)
        {
            readback.reflections = m_reflections.halves();
        }
        return readback;
    }

private:
    RenderGraph m_graph;
    LitReader m_lit;
    ImageReader m_horizons;
    ImageReader m_occlusion;
    ImageReader m_reflections;
    std::uint64_t m_frame{0};
};

auto
screen_images(const LitReadback& readback) -> ScreenSpaceImages
{
    return {.width = readback.extent.width, .height = readback.extent.height, .depth = readback.depth, .normal = readback.normal};
}

/// The position (relative to the frame's origin) of pixel @p x, @p y at reversed depth @p depth, in double.
auto
pixel_position(const GpuView& view,
               std::uint32_t x,
               std::uint32_t y,
               float depth) -> std::array<double, 3>
{
    const double device_x = (x + 0.5) / view.width * 2.0 - 1.0;
    const double device_y = (y + 0.5) / view.height * 2.0 - 1.0;
    const std::array<double, 4> input{device_x, device_y, depth, 1.0};
    std::array<double, 4> point{};
    for (std::size_t row = 0; row < 4; ++row)
    {
        for (std::size_t column = 0; column < 4; ++column)
        {
            point[row] += static_cast<double>(view.inverse_view_projection[column * 4 + row]) * input[column];
        }
    }
    return {point[0] / point[3], point[1] / point[3], point[2] / point[3]};
}

class ScreenSpaceTest : public RendererGpuTest
{
protected:
    [[nodiscard]] auto required_features() const -> std::vector<DeviceFeature> override
    {
        return {DeviceFeature::DRAW_INDIRECT_COUNT, DeviceFeature::MULTI_DRAW_INDIRECT, DeviceFeature::DRAW_INDIRECT_FIRST_INSTANCE,
                DeviceFeature::GEOMETRY_SHADER, DeviceFeature::DEPTH_CLAMP, DeviceFeature::SHADER_CLIP_DISTANCE};
    }
};

INSTANTIATE_TEST_SUITE_P(Gpu,
                         ScreenSpaceTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

auto
screen_view(Vector3 eye,
            Vector3 target,
            Extent extent) -> ViewDescription
{
    return {.camera = test_camera(eye, target, static_cast<float>(extent.width) / static_cast<float>(extent.height)),
            .extent = extent,
            .culling = CullingMode::FRUSTUM_AND_OCCLUSION,
            .ambient_occlusion = AmbientOcclusionMethod::SCREEN_SPACE,
            .debug_name = "screen-space test view"};
}

// ------------------------------------------------------------------------------------------------------------ ambient occlusion

TEST_P(ScreenSpaceTest, AmbientOcclusionFollowsItsCpuReference)
{
    constexpr Extent EXTENT{.width = 320, .height = 180, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    TestScene scene{};
    scene.build(renderer.scene());
    const ViewHandle view = renderer.add_view(screen_view({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, EXTENT));
    ScreenSpaceRunner runner{*m_device, EXTENT};
    const ScreenSpaceReadback readback = runner.run(renderer, view, 2);
    const GpuView& constants = renderer.view_constants(view);
    const ScreenSpaceImages images = screen_images(readback.lit);
    ASSERT_EQ(readback.horizons.size(), std::size_t{EXTENT.width} * EXTENT.height);

    // The slices' screen directions in the world (both the shader and the CPU port read them from the view's constants): a step
    // along camera_right moves a point right on the screen, a step along camera_down moves it down (+y), neither the other way.
    {
        const std::array<double, 3> point = pixel_position(constants, EXTENT.width / 2, EXTENT.height / 2, readback.lit.depth[std::size_t{EXTENT.height / 2} * EXTENT.width + EXTENT.width / 2]);
        const auto screen = [&constants](const std::array<double, 3>& at)
        {
            std::array<double, 4> clip{};
            for (std::size_t row = 0; row < 4; ++row)
            {
                clip[row] = constants.view_projection[row] * at[0] + constants.view_projection[4 + row] * at[1] + constants.view_projection[8 + row] * at[2] +
                            constants.view_projection[12 + row];
            }
            return std::array<double, 2>{clip[0] / clip[3], clip[1] / clip[3]};
        };
        const std::array<double, 2> here = screen(point);
        const auto step = [&](const std::array<float, 3>& axis)
        {
            const std::array<double, 2> there = screen({point[0] + 0.01 * axis[0], point[1] + 0.01 * axis[1], point[2] + 0.01 * axis[2]});
            return std::array<double, 2>{there[0] - here[0], there[1] - here[1]};
        };
        const std::array<double, 2> right = step(constants.camera_right);
        const std::array<double, 2> down = step(constants.camera_down);
        EXPECT_GT(right[0], 0.0);
        EXPECT_LT(std::abs(right[1]), 1e-3 * right[0]);
        EXPECT_GT(down[1], 0.0);
        EXPECT_LT(std::abs(down[0]), 1e-3 * down[1]);
    }

    // The horizons: the CPU's operations on the same depth and normals; differences come from the GPUs' transcendental functions
    // and from samples whose floor() lands on the next pixel when the two disagree in the last bit.
    std::vector<float> cpu(readback.horizons.size());
    double total = 0.0;
    double largest = 0.0;
    std::size_t close = 0;
    std::size_t occluded = 0;
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const std::size_t pixel = std::size_t{y} * EXTENT.width + x;
            cpu[pixel] = ambient_occlusion_horizons(constants, images, x, y);
            const double difference = std::abs(static_cast<double>(readback.horizons[pixel]) - cpu[pixel]);
            total += difference;
            largest = std::max(largest, difference);
            close += difference <= 0.02 ? 1U : 0U;
            occluded += readback.horizons[pixel] < 0.7F ? 1U : 0U;
        }
    }
    const double pixels = static_cast<double>(cpu.size());
    std::println("ambient occlusion horizons: mean difference {:.5f}, largest {:.4f}, {:.3f} % within 0.02; {} pixels below 0.7", total / pixels,
                 largest, 100.0 * static_cast<double>(close) / pixels, occluded);
    EXPECT_LT(total / pixels, 0.002);
    EXPECT_GE(static_cast<double>(close) / pixels, 0.995);
    EXPECT_GT(occluded, 200U) << "the wall's base and the objects' contacts are occluded";

    // The blur: the CPU's mean of the GPU's horizons (the same inputs: float order only).
    double blur_largest = 0.0;
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const std::size_t pixel = std::size_t{y} * EXTENT.width + x;
            blur_largest = std::max(blur_largest, std::abs(static_cast<double>(readback.occlusion[pixel]) -
                                                           ambient_occlusion_blur(constants, images, readback.horizons, x, y)));
        }
    }
    std::println("ambient occlusion blur: largest difference {:.2e}", blur_largest);
    EXPECT_LT(blur_largest, 1e-4);
}

TEST_P(ScreenSpaceTest, AnOpenPlaneSeenHeadOnIsUnoccluded)
{
    constexpr Extent EXTENT{.width = 128, .height = 128, .depth = 1};
    Renderer renderer{*m_device, renderer_description(2)};
    Scene& world = renderer.scene();
    const MeshData plane = plane_mesh(60.0F, 6);
    const MeshHandle mesh = world.add_mesh({.vertices = plane.vertices, .indices = plane.indices});
    world.add_instance({.mesh = mesh, .material = world.add_material({.base_color = {.x = 0.6F, .y = 0.6F, .z = 0.6F, .w = 1.0F}})});
    // Straight down (orthographic: the direction to the camera is the normal everywhere), and at an angle (perspective).
    ViewDescription above = screen_view({.y = 10.0F}, {}, EXTENT);
    above.camera.projection = camera::OrthographicProjection{.left = -4.0F, .right = 4.0F, .bottom = -4.0F, .top = 4.0F, .near_plane = 0.1F, .far_plane = 50.0F};
    above.camera.orientation = Quaternion{.x = -0.70710678F, .w = 0.70710678F};
    const ViewHandle head_on = renderer.add_view(above);
    ScreenSpaceRunner runner{*m_device, EXTENT};
    const ScreenSpaceReadback readback = runner.run(renderer, head_on, 2);
    float lowest = 1.0F;
    for (std::size_t pixel = 0; pixel < readback.horizons.size(); ++pixel)
    {
        lowest = std::min({lowest, readback.horizons[pixel], readback.occlusion[pixel]});
    }
    std::println("head on: lowest {:.6f}", lowest);
    EXPECT_GE(lowest, 1.0F - 1e-5F) << "an unoccluded hemisphere around the normal is fully visible";

    // At an angle the slices' normal leans and four slices estimate the hemisphere: the CPU's estimate, and no darker than it.
    renderer.remove_view(head_on);
    const ViewHandle oblique = renderer.add_view(screen_view({.y = 2.0F, .z = 4.0F}, {.z = -3.0F}, EXTENT));
    const ScreenSpaceReadback angled = runner.run(renderer, oblique, 2);
    const ScreenSpaceImages images = screen_images(angled.lit);
    float lowest_angled = 1.0F;
    double largest = 0.0;
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const std::size_t pixel = std::size_t{y} * EXTENT.width + x;
            if (angled.lit.depth[pixel] <= 0.0F)
            {
                continue;
            }
            lowest_angled = std::min(lowest_angled, angled.horizons[pixel]);
            largest = std::max(largest, std::abs(static_cast<double>(angled.horizons[pixel]) -
                                                 ambient_occlusion_horizons(renderer.view_constants(oblique), images, x, y)));
        }
    }
    std::println("at an angle: lowest {:.4f}, largest difference from the CPU {:.4f}", lowest_angled, largest);
    EXPECT_GE(lowest_angled, 0.95F);
    EXPECT_LT(largest, 0.02);
}

TEST_P(ScreenSpaceTest, TheGroundBesideABoxIsOccludedAndFarFromItIsNot)
{
    constexpr Extent EXTENT{.width = 256, .height = 160, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& world = renderer.scene();
    const MeshData plane = plane_mesh(60.0F, 6);
    const MeshData cube = cube_mesh();
    const MaterialHandle gray = world.add_material({.base_color = {.x = 0.6F, .y = 0.6F, .z = 0.6F, .w = 1.0F}});
    world.add_instance({.mesh = world.add_mesh({.vertices = plane.vertices, .indices = plane.indices}), .material = gray});
    // A 2 m box standing on the ground (the cube mesh spans −0.5 to 0.5).
    world.add_instance({.mesh = world.add_mesh({.vertices = cube.vertices, .indices = cube.indices}),
                        .material = gray,
                        .transform = {.translation = WorldPoint{} + Vector3{.y = 1.0F}, .scale = {.x = 2.0F, .y = 2.0F, .z = 2.0F}}});
    const ViewHandle view = renderer.add_view(screen_view({.x = 3.0F, .y = 4.0F, .z = 6.0F}, {.y = 0.5F}, EXTENT));
    ScreenSpaceRunner runner{*m_device, EXTENT};
    const ScreenSpaceReadback readback = runner.run(renderer, view, 2);
    const GpuView& constants = renderer.view_constants(view);
    double near_total = 0.0;
    double far_total = 0.0;
    std::size_t near_count = 0;
    std::size_t far_count = 0;
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const std::size_t pixel = std::size_t{y} * EXTENT.width + x;
            const float depth = readback.lit.depth[pixel];
            if (depth <= 0.0F || readback.lit.normal[pixel * 4 + 1] < 0.99F)
            {
                continue; // nothing, or not the ground
            }
            const std::array<double, 3> position = pixel_position(constants, x, y, depth);
            // Distance from the box's footprint (−1 to 1 in x and z).
            const double outside_x = std::max(std::abs(position[0]) - 1.0, 0.0);
            const double outside_z = std::max(std::abs(position[2]) - 1.0, 0.0);
            const double distance = std::hypot(outside_x, outside_z);
            if (std::abs(position[1]) > 0.01)
            {
                continue; // the box's top
            }
            if (distance < 0.15)
            {
                near_total += readback.occlusion[pixel];
                ++near_count;
            }
            else if (distance > 2.5)
            {
                far_total += readback.occlusion[pixel];
                ++far_count;
            }
        }
    }
    ASSERT_GT(near_count, 50U);
    ASSERT_GT(far_count, 1000U);
    const double near_mean = near_total / static_cast<double>(near_count);
    const double far_mean = far_total / static_cast<double>(far_count);
    std::println("ground within 15 cm of the box: mean {:.3f} ({} pixels); beyond 2.5 m: {:.4f} ({} pixels)", near_mean, near_count, far_mean,
                 far_count);
    EXPECT_LT(near_mean, 0.8);
    EXPECT_GT(far_mean, 0.97);

    // The shading multiplies the ambient light (diffuse and specular: this scene has no other) by it: the same frame without
    // ambient occlusion, times each pixel's occlusion, is this frame (within the colors' half floats).
    ViewDescription plain = screen_view({.x = 3.0F, .y = 4.0F, .z = 6.0F}, {.y = 0.5F}, EXTENT);
    plain.ambient_occlusion = AmbientOcclusionMethod::NONE;
    renderer.update_view(view, plain);
    const ScreenSpaceReadback without = runner.run(renderer, view, 1);
    ASSERT_TRUE(without.occlusion.empty());
    double largest = 0.0;
    std::size_t compared = 0;
    for (std::size_t pixel = 0; pixel < readback.lit.depth.size(); ++pixel)
    {
        if (readback.lit.depth[pixel] <= 0.0F)
        {
            continue;
        }
        for (std::size_t channel = 0; channel < 3; ++channel)
        {
            const double expected = static_cast<double>(without.lit.color[pixel * 4 + channel]) * readback.occlusion[pixel];
            largest = std::max(largest, std::abs(readback.lit.color[pixel * 4 + channel] - expected) / std::max(expected, 1.0e-3));
        }
        ++compared;
    }
    std::println("shaded with ambient occlusion against without it times the occlusion: largest relative difference {:.2e} ({} pixels)", largest,
                 compared);
    ASSERT_GT(compared, 20000U);
    EXPECT_LT(largest, 3.0e-3);
}

// ------------------------------------------------------------------------------------------------------------ reflections

/// An axis-aligned box of one color.
struct ColoredBox
{
    std::array<double, 3> minimum{};
    std::array<double, 3> maximum{};
    std::array<float, 3> color{};
};

/// The ray's nearest hit with @p boxes from @p origin along @p direction: the box and its distance (none: −1).
auto
nearest_box(std::span<const ColoredBox> boxes,
            std::array<double, 3> origin,
            std::array<double, 3> direction) -> std::pair<int, double>
{
    int found = -1;
    double nearest = std::numeric_limits<double>::infinity();
    for (std::size_t index = 0; index < boxes.size(); ++index)
    {
        double enter = 0.0;
        double leave = std::numeric_limits<double>::infinity();
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            const double inverse = 1.0 / direction[axis];
            double a = (boxes[index].minimum[axis] - origin[axis]) * inverse;
            double b = (boxes[index].maximum[axis] - origin[axis]) * inverse;
            if (a > b)
            {
                std::swap(a, b);
            }
            enter = std::max(enter, a);
            leave = std::min(leave, b);
        }
        if (enter <= leave && enter > 1e-6 && enter < nearest)
        {
            nearest = enter;
            found = static_cast<int>(index);
        }
    }
    return {found, found < 0 ? -1.0 : nearest};
}

TEST_P(ScreenSpaceTest, MirrorsReflectTheBoxesTheirRaysMeet)
{
    // At 512 × 320 the lowest points of a box's reflection are 160 texels below what they reflect: more than a trace stepping
    // texel by texel reaches in its iterations (the hierarchy crosses empty stretches whole).
    constexpr Extent EXTENT{.width = 512, .height = 320, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& world = renderer.scene();
    const MeshData cube = cube_mesh();
    const MeshHandle cube_handle = world.add_mesh({.vertices = cube.vertices, .indices = cube.indices});
    // A metal floor, a mirror left of x = 0 and rougher right of it (perceptual roughness 0.375: the screen-space reflections count
    // half), and three unlit boxes standing on it, the first reaching past the screen's left edge (its reflection fades there), and
    // a thin bar floating in front: the rays of the floor beyond it cross its picture far behind it, and meet nothing.
    const MeshData half = plane_mesh(30.0F, 3);
    const MeshHandle half_handle = world.add_mesh({.vertices = half.vertices, .indices = half.indices});
    for (const auto [x, roughness] : std::array<std::pair<double, float>, 2>{{{-15.0, 0.0F}, {15.0, 0.375F}}})
    {
        world.add_instance({.mesh = half_handle,
                            .material = world.add_material({.base_color = {.x = 1.0F, .y = 1.0F, .z = 1.0F, .w = 1.0F}, .metallic = 1.0F, .roughness = roughness}),
                            .transform = {.translation = {.x = x}}});
    }
    const std::array<ColoredBox, 4> boxes{ColoredBox{.minimum = {-9.0, 0.0, -3.0}, .maximum = {-1.0, 1.5, -2.0}, .color = {0.9F, 0.2F, 0.1F}},
                                          ColoredBox{.minimum = {-0.5, 0.0, -4.0}, .maximum = {1.0, 2.0, -3.0}, .color = {0.1F, 0.8F, 0.2F}},
                                          ColoredBox{.minimum = {1.5, 0.0, -2.5}, .maximum = {3.0, 1.0, -1.5}, .color = {0.15F, 0.3F, 0.9F}},
                                          ColoredBox{.minimum = {3.4, 0.9, -1.6}, .maximum = {4.6, 1.0, -1.4}, .color = {0.9F, 0.8F, 0.1F}}};
    for (const ColoredBox& box : boxes)
    {
        const Vector3 center{.x = static_cast<float>((box.minimum[0] + box.maximum[0]) * 0.5),
                             .y = static_cast<float>((box.minimum[1] + box.maximum[1]) * 0.5),
                             .z = static_cast<float>((box.minimum[2] + box.maximum[2]) * 0.5)};
        const Vector3 size{.x = static_cast<float>(box.maximum[0] - box.minimum[0]),
                           .y = static_cast<float>(box.maximum[1] - box.minimum[1]),
                           .z = static_cast<float>(box.maximum[2] - box.minimum[2])};
        world.add_instance({.mesh = cube_handle,
                            .material = world.add_material({.shading_model = ShadingModel::UNLIT,
                                                            .base_color = {.x = box.color[0], .y = box.color[1], .z = box.color[2], .w = 1.0F}}),
                            .transform = {.translation = WorldPoint{} + center, .scale = size}});
    }
    // The camera stands 50 cm to the right for the first frames, then moves: the read frame's reflections come from where the
    // hit points were on the screen the frame before (nearer its left edge).
    const auto mirror_view = [&](float x)
    {
        ViewDescription description = screen_view({.x = x, .y = 1.6F, .z = 4.0F}, {.x = x, .y = 0.4F, .z = -3.0F}, EXTENT);
        description.ambient_occlusion = AmbientOcclusionMethod::NONE;
        description.reflections = ReflectionMethod::SCREEN_SPACE;
        description.ambient = {};
        description.background = {};
        return description;
    };
    const ViewHandle view = renderer.add_view(mirror_view(0.5F));
    ScreenSpaceRunner runner{*m_device, EXTENT};
    const ScreenSpaceReadback first = runner.run(renderer, view, 1);
    ASSERT_FALSE(first.reflections.empty());
    float first_confidence = 0.0F;
    for (std::size_t pixel = 0; pixel < first.reflections.size() / 4; ++pixel)
    {
        first_confidence = std::max(first_confidence, first.reflections[pixel * 4 + 3]);
    }
    EXPECT_EQ(first_confidence, 0.0F) << "the first frame has no picture of a last frame to reflect";
    (void)runner.run(renderer, view, 1);
    const std::array<double, 3> previous_camera{0.5, 1.6, 4.0};
    renderer.update_view(view, mirror_view(0.0F));
    const ScreenSpaceReadback readback = runner.run(renderer, view, 1);
    const GpuView& constants = renderer.view_constants(view);

    // What each floor pixel's mirrored ray meets on the CPU: a box whose face both this frame's and last frame's cameras see, or
    // nothing; with the confidence the pixel's roughness (read from the G-buffer) and the hit's place last frame give. Pixels whose
    // 5 × 5 neighborhood disagrees (edges) are left out.
    const std::array<double, 3> camera{constants.camera_position[0], constants.camera_position[1], constants.camera_position[2]};
    const auto project = [](const std::array<float, 16>& matrix, const std::array<double, 3>& point) -> std::array<double, 3>
    {
        std::array<double, 4> clip{};
        for (std::size_t row = 0; row < 4; ++row)
        {
            clip[row] = matrix[row] * point[0] + matrix[4 + row] * point[1] + matrix[8 + row] * point[2] + matrix[12 + row];
        }
        return {clip[0] / clip[3] * 0.5 + 0.5, clip[1] / clip[3] * 0.5 + 0.5, clip[3]};
    };
    const auto seen_from = [&boxes](const std::array<double, 3>& eye, const std::array<double, 3>& point, int box)
    {
        const auto [seen, distance] = nearest_box(boxes, eye, {point[0] - eye[0], point[1] - eye[1], point[2] - eye[2]});
        return seen == box && std::abs(distance - 1.0) < 1e-3;
    };
    const auto smoothstep = [](double low, double high, double x)
    {
        const double t = std::clamp((x - low) / (high - low), 0.0, 1.0);
        return t * t * (3.0 - 2.0 * t);
    };
    // Each box's picture on the screen (texels): a ray whose screen path crosses another box's picture may pass behind it within the
    // trace's thickness, which the screen alone cannot tell from a hit (the trace takes that box): those pixels are left out.
    std::array<std::array<double, 4>, boxes.size()> pictures{};
    for (std::size_t index = 0; index < boxes.size(); ++index)
    {
        pictures[index] = {1e30, 1e30, -1e30, -1e30};
        for (std::uint32_t corner = 0; corner < 8; ++corner)
        {
            const ColoredBox& box = boxes[index];
            const std::array<double, 3> at = project(constants.view_projection, {(corner & 1U) != 0 ? box.maximum[0] : box.minimum[0],
                                                                                 (corner & 2U) != 0 ? box.maximum[1] : box.minimum[1],
                                                                                 (corner & 4U) != 0 ? box.maximum[2] : box.minimum[2]});
            pictures[index] = {std::min(pictures[index][0], at[0] * EXTENT.width), std::min(pictures[index][1], at[1] * EXTENT.height),
                               std::max(pictures[index][2], at[0] * EXTENT.width), std::max(pictures[index][3], at[1] * EXTENT.height)};
        }
    }
    const auto passes_close_behind = [&](const std::array<double, 3>& start, const std::array<double, 3>& direction, double limit, int target)
    {
        // March the ray (steps of 2.5 % of its direction's length, about 12 cm: a fraction of the band) while it is on the screen; at
        // each point, the camera's ray toward it:
        // another box in front of it by less than 1.25 × the thickness (a band around the trace's own test) makes it ambiguous.
        bool crosses = false;
        const std::array<double, 3> from = project(constants.view_projection, start);
        const double end_t = std::min(limit, 8.0);
        const std::array<double, 3> last = project(constants.view_projection,
                                                   {start[0] + direction[0] * end_t, start[1] + direction[1] * end_t, start[2] + direction[2] * end_t});
        for (std::size_t index = 0; index < boxes.size(); ++index)
        {
            const std::array<double, 4>& picture = pictures[index];
            crosses = crosses || (static_cast<int>(index) != target && std::max(from[0], last[0]) * EXTENT.width >= picture[0] &&
                                  std::min(from[0], last[0]) * EXTENT.width <= picture[2] && std::max(from[1], last[1]) * EXTENT.height >= picture[1] &&
                                  std::min(from[1], last[1]) * EXTENT.height <= picture[3]);
        }
        for (double t = 0.025; crosses && t < end_t; t += 0.025)
        {
            const std::array<double, 3> point{start[0] + direction[0] * t, start[1] + direction[1] * t, start[2] + direction[2] * t};
            const std::array<double, 3> at = project(constants.view_projection, point);
            if (std::min({at[0], at[1], 1.0 - at[0], 1.0 - at[1]}) < 0.0)
            {
                return false; // the trace stops at the screen's edge
            }
            const std::array<double, 3> toward{point[0] - camera[0], point[1] - camera[1], point[2] - camera[2]};
            const auto [box, distance] = nearest_box(boxes, camera, toward);
            if (box >= 0 && box != target && distance < 1.0)
            {
                const double length = std::sqrt(toward[0] * toward[0] + toward[1] * toward[1] + toward[2] * toward[2]);
                if ((1.0 - distance) * length <= 1.25 * (RENDERER_SSR_THICKNESS + RENDERER_SSR_THICKNESS_SLOPE * distance * length))
                {
                    return true;
                }
            }
        }
        return false;
    };
    std::vector<int> expected(std::size_t{EXTENT.width} * EXTENT.height, -2); // −2 not the floor, −1 nothing, else the box
    std::vector<double> confidence(expected.size(), 0.0);
    // The shader fades by its hit texel's center, not the exact hit point: within a pixel of the screen's edge band the confidence
    // may differ by a pixel's share of the band.
    std::vector<double> slack(expected.size(), 0.0);
    const double pixel_share = 1.0 / (static_cast<double>(EXTENT.width) * RENDERER_SSR_EDGE_FADE);
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const std::size_t pixel = std::size_t{y} * EXTENT.width + x;
            const float depth = readback.lit.depth[pixel];
            if (depth <= 0.0F || readback.lit.normal[pixel * 4 + 1] < 0.999F)
            {
                continue;
            }
            const std::array<double, 3> point = pixel_position(constants, x, y, depth);
            if (std::abs(point[1]) > 1e-3 || std::abs(point[0]) < 0.05)
            {
                continue; // not the floor, or at the seam of its halves
            }
            const std::array<double, 3> incoming{point[0] - camera[0], point[1] - camera[1], point[2] - camera[2]};
            const auto [box, distance] = nearest_box(boxes, point, {incoming[0], -incoming[1], incoming[2]});
            if (passes_close_behind(point, {incoming[0], -incoming[1], incoming[2]}, box < 0 ? 1e30 : distance, box))
            {
                expected[pixel] = -3; // the screen cannot tell it from a hit on the box it passes behind
                continue;
            }
            if (box < 0)
            {
                expected[pixel] = -1;
                continue;
            }
            const std::array<double, 3> hit{point[0] + incoming[0] * distance, point[1] - incoming[1] * distance, point[2] + incoming[2] * distance};
            const std::array<double, 3> now = project(constants.view_projection, hit);
            const std::array<double, 3> before = project(constants.previous_view_projection, hit);
            const bool on_screen = std::min({now[0], now[1], 1.0 - now[0], 1.0 - now[1]}) > 0.01 && before[2] > 0.0 &&
                                   std::min({before[0], before[1], 1.0 - before[0], 1.0 - before[1]}) > 0.002;
            if (!on_screen || !seen_from(camera, hit, box) || !seen_from(previous_camera, hit, box))
            {
                expected[pixel] = -3; // a hit the screens cannot show
                continue;
            }
            expected[pixel] = box;
            const double edge = std::min({before[0], before[1], 1.0 - before[0], 1.0 - before[1]});
            slack[pixel] = edge < RENDERER_SSR_EDGE_FADE + 2.0 / EXTENT.height ? pixel_share : 0.0;
            confidence[pixel] = (1.0 - smoothstep(RENDERER_SSR_ROUGHNESS_START, RENDERER_SSR_ROUGHNESS_END, readback.lit.normal[pixel * 4 + 3])) *
                                std::clamp(edge / RENDERER_SSR_EDGE_FADE, 0.0, 1.0);
        }
    }
    std::size_t hits = 0;
    std::size_t hits_right = 0;
    std::size_t misses = 0;
    std::size_t misses_right = 0;
    std::size_t rough_hits = 0;
    std::size_t faded_hits = 0;
    std::size_t misses_behind_bar = 0;
    // The bar's picture on the screen: misses below it in its columns trace up across it.
    std::array<double, 4> bar_rectangle{1e30, 1e30, -1e30, -1e30};
    for (std::uint32_t corner = 0; corner < 8; ++corner)
    {
        const ColoredBox& bar = boxes[3];
        const std::array<double, 3> at = project(constants.view_projection, {(corner & 1U) != 0 ? bar.maximum[0] : bar.minimum[0],
                                                                             (corner & 2U) != 0 ? bar.maximum[1] : bar.minimum[1],
                                                                             (corner & 4U) != 0 ? bar.maximum[2] : bar.minimum[2]});
        bar_rectangle = {std::min(bar_rectangle[0], at[0] * EXTENT.width), std::min(bar_rectangle[1], at[1] * EXTENT.height),
                         std::max(bar_rectangle[2], at[0] * EXTENT.width), std::max(bar_rectangle[3], at[1] * EXTENT.height)};
    }
    double largest = 0.0;
    double shaded_lowest = 2.0;
    double shaded_highest = 0.0;
    for (std::uint32_t y = 2; y + 2 < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 2; x + 2 < EXTENT.width; ++x)
        {
            const std::size_t pixel = std::size_t{y} * EXTENT.width + x;
            const int value = expected[pixel];
            if (value < -1)
            {
                continue;
            }
            bool uniform = true;
            for (std::int32_t dy = -2; dy <= 2 && uniform; ++dy)
            {
                for (std::int32_t dx = -2; dx <= 2 && uniform; ++dx)
                {
                    uniform = expected[static_cast<std::size_t>(static_cast<std::int32_t>(y) + dy) * EXTENT.width
                                       + static_cast<std::size_t>(static_cast<std::int32_t>(x) + dx)] == value;
                }
            }
            if (!uniform)
            {
                continue;
            }
            const float* found = &readback.reflections[pixel * 4];
            if (value < 0)
            {
                ++misses;
                misses_right += found[3] == 0.0F ? 1U : 0U;
                misses_behind_bar += x + 0.5 > bar_rectangle[0] + 2.0 && x + 0.5 < bar_rectangle[2] - 2.0 && y + 0.5 > bar_rectangle[3] + 2.0 ? 1U : 0U;
                continue;
            }
            ++hits;
            rough_hits += readback.lit.normal[pixel * 4 + 3] > 0.3F ? 1U : 0U;
            faded_hits += readback.lit.normal[pixel * 4 + 3] < 0.3F && confidence[pixel] > 0.05 && confidence[pixel] < 0.95 ? 1U : 0U;
            const std::array<float, 3>& color = boxes[static_cast<std::size_t>(value)].color;
            double difference = std::max(std::abs(found[3] - confidence[pixel]) - slack[pixel], 0.0);
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                difference = std::max(difference, static_cast<double>(std::abs(found[channel] - color[channel])));
                if (found[3] > 0.2F)
                {
                    // The floor shows the reflection times its confidence and its specular albedo (F0 = 1: nearly 1).
                    const double ratio = readback.lit.color[pixel * 4 + channel] / (color[channel] * found[3]);
                    shaded_lowest = std::min(shaded_lowest, ratio);
                    shaded_highest = std::max(shaded_highest, ratio);
                }
            }
            largest = std::max(largest, difference);
            hits_right += difference <= 0.01 ? 1U : 0U;
        }
    }
    std::println("reflections: {} of {} hits right ({} on the rough half, {} faded by the screen's edge; largest difference {:.4f}), {} of {} "
                 "misses right ({} crossing the bar's picture); the floor shows {:.3f} to {:.3f} of what it reflects times the confidence",
                 hits_right, hits, rough_hits, faded_hits, largest, misses_right, misses, misses_behind_bar, shaded_lowest, shaded_highest);
    ASSERT_GT(hits, 500U);
    ASSERT_GT(misses, 500U);
    ASSERT_GT(rough_hits, 200U);
    ASSERT_GT(faded_hits, 20U);
    ASSERT_GT(misses_behind_bar, 50U);
    EXPECT_GE(static_cast<double>(hits_right), 0.99 * static_cast<double>(hits));
    EXPECT_GE(static_cast<double>(misses_right), 0.99 * static_cast<double>(misses));
    EXPECT_GT(shaded_lowest, 0.9);
    EXPECT_LT(shaded_highest, 1.05);
}

} // namespace
