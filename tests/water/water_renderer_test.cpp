// The water's drawing on its own (gfx::water_renderer), offscreen on every GPU with the validation layers: no window, no physics
// world, no renderer of a scene. WaterRenderer draws the surface where the water is and nowhere else, a heatmap over it, the water
// that falls over a drop; NearWater draws the water around a player over a picture, its ripples stirred by what moves in it, the same
// picture twice.
#include "vulkan_test.hpp"

import gfx.camera;
import gfx.core.math;
import gfx.physics.handles;
import gfx.physics.shapes;
import gfx.tests.fake_backend;
import gfx.water;
import gfx.water.renderer;

namespace
{

using namespace gfx::water;
namespace physics = gfx::physics;
namespace camera = gfx::camera;
using gfx::Vector3;
using gfx::Vector4;

constexpr float STEP = 1.0F / 60.0F;
constexpr std::uint32_t WIDTH = 320;
constexpr std::uint32_t HEIGHT = 180;
constexpr std::array<float, 4> BACKGROUND{0.5F, 0.25F, 0.125F, 1.0F};

/// A picture and its depth, on each GPU.
class WaterRendererTest : public gfx::tests::VulkanDeviceTest,
                          public testing::WithParamInterface<std::size_t>
{
protected:
    /// An image that is drawn into, then sampled or read back.
    struct Target
    {
        std::unique_ptr<gfx::Image> image{};
        std::unique_ptr<gfx::ImageView> view{};
    };

    [[nodiscard]] auto physical_device() -> gfx::PhysicalDevice& override
    {
        return m_instance->physical_device(GetParam());
    }

    void SetUp() override
    {
        VulkanDeviceTest::SetUp();
        if (IsSkipped() || HasFatalFailure())
        {
            return;
        }
        m_color = target(gfx::Format::R8G8B8A8_UNORM, gfx::ImageUsage::COLOR_ATTACHMENT | gfx::ImageUsage::TRANSFER_SOURCE);
        m_depth = target(gfx::Format::D32_SFLOAT, gfx::ImageUsage::DEPTH_STENCIL_ATTACHMENT);
        m_behind_color = target(gfx::Format::R8G8B8A8_UNORM, gfx::ImageUsage::COLOR_ATTACHMENT | gfx::ImageUsage::SAMPLED);
        m_behind_depth = target(gfx::Format::R32_SFLOAT, gfx::ImageUsage::COLOR_ATTACHMENT | gfx::ImageUsage::SAMPLED);
        m_camera = camera::create_camera({.projection = camera::PerspectiveProjection{.vertical_field_of_view = 1.0F,
                                                                                      .aspect_ratio = static_cast<float>(WIDTH) / static_cast<float>(HEIGHT),
                                                                                      .near_plane = 0.1F,
                                                                                      .far_plane = camera::INFINITE_FAR_PLANE},
                                          .clip = {.reversed_depth = true, .y_axis = camera::NormalizedDeviceYAxis::DOWN}});
        m_camera->set_position({16.0F, 12.0F, 18.0F});
        m_camera->look_at({16.0F, 0.0F, 3.0F});
    }

    void release_device_objects() override
    {
        for (Target* made : {&m_color, &m_depth, &m_behind_color, &m_behind_depth})
        {
            made->view.reset();
            made->image.reset();
        }
    }

    [[nodiscard]] auto target(gfx::Format format,
                              gfx::ImageUsage usage) -> Target
    {
        Target made;
        made.image = m_device->create_image({.format = format, .extent = {.width = WIDTH, .height = HEIGHT, .depth = 1}, .usage = usage});
        made.view = m_device->create_image_view({.image = made.image->handle()});
        return made;
    }

    /// A basin 32 m long and 8 m wide.
    static auto basin() -> WaterDescription
    {
        return {.domain = {.size_x = 32.0F, .size_z = 8.0F}, .coarsest_level = 0, .debug_name = "basin"};
    }

    static auto rectangle(float low,
                          float high) -> std::vector<WaterPoint>
    {
        return {{.x = low, .z = -1.0F}, {.x = high, .z = -1.0F}, {.x = high, .z = 9.0F}, {.x = low, .z = 9.0F}};
    }

    /// The pixel a place of the world is seen at.
    [[nodiscard]] auto pixel_of(Vector3 place) const -> std::size_t
    {
        const Vector4 clip = m_camera->view_projection() * Vector4{place.x, place.y, place.z, 1.0F};
        const auto x = static_cast<std::size_t>((0.5F * clip.x / clip.w + 0.5F) * static_cast<float>(WIDTH));
        const auto y = static_cast<std::size_t>((0.5F * clip.y / clip.w + 0.5F) * static_cast<float>(HEIGHT));
        EXPECT_LT(x, WIDTH);
        EXPECT_LT(y, HEIGHT);
        return y * WIDTH + x;
    }

    /// The picture @p draw makes over the background, @p prepare having recorded its passes before.
    [[nodiscard]] auto picture(const std::function<void(gfx::RenderingCommands&)>& draw,
                               const std::function<void(gfx::GraphicsRecorder&)>& prepare = {}) -> std::vector<std::uint32_t>
    {
        run([&](gfx::GraphicsRecorder& recorder) {
            if (prepare)
            {
                prepare(recorder);
            }
            const std::array begin{
                gfx::image_barrier(m_color.image->handle(), gfx::ResourceState::UNDEFINED, gfx::ResourceState::COLOR_ATTACHMENT_WRITE),
                gfx::image_barrier(m_depth.image->handle(), gfx::ResourceState::UNDEFINED, gfx::ResourceState::DEPTH_STENCIL_ATTACHMENT_WRITE, {.aspects = gfx::ImageAspect::DEPTH}),
            };
            recorder.barrier({.image_barriers = begin});
            const gfx::Rectangle area{.width = WIDTH, .height = HEIGHT};
            const std::array colors{gfx::ColorAttachment{.view = m_color.view->handle(), .clear_color = BACKGROUND}};
            gfx::RenderingScope scope = recorder.begin_rendering(
                {.area = area, .color_attachments = colors, .depth_stencil_attachment = gfx::DepthStencilAttachment{.view = m_depth.view->handle(), .clear_depth = 0.0F}});
            scope.set_viewport({.width = static_cast<float>(WIDTH), .height = static_cast<float>(HEIGHT)});
            scope.set_scissor(area);
            draw(scope);
        });
        std::vector<std::uint32_t> pixels = read_image(*m_color.image, gfx::ResourceState::COLOR_ATTACHMENT_WRITE);
        keep(pixels);
        return pixels;
    }

    /// Writes a picture as a PPM file into GFX_TEST_PICTURE_DIRECTORY, when it is set, to look at.
    void keep(const std::vector<std::uint32_t>& pixels)
    {
        const char* directory = std::getenv("GFX_TEST_PICTURE_DIRECTORY");
        if (directory == nullptr)
        {
            return;
        }
        std::string name = std::format("{}_{}", testing::UnitTest::GetInstance()->current_test_info()->name(), m_pictures++);
        std::ranges::replace(name, '/', '_');
        std::ofstream file{std::filesystem::path{directory} / (name + ".ppm"), std::ios::binary};
        file << "P6\n" << WIDTH << ' ' << HEIGHT << "\n255\n";
        for (const std::uint32_t pixel : pixels)
        {
            const std::array bytes{static_cast<char>(pixel & 0xFFU), static_cast<char>(pixel >> 8U & 0xFFU), static_cast<char>(pixel >> 16U & 0xFFU)};
            file.write(bytes.data(), bytes.size());
        }
    }

    /// What a near water is drawn over: the background, with nothing in it.
    [[nodiscard]] auto behind() -> NearWaterBehind
    {
        run([&](gfx::GraphicsRecorder& recorder) {
            const std::array begin{gfx::image_barrier(m_behind_color.image->handle(), gfx::ResourceState::UNDEFINED, gfx::ResourceState::COLOR_ATTACHMENT_WRITE),
                                   gfx::image_barrier(m_behind_depth.image->handle(), gfx::ResourceState::UNDEFINED, gfx::ResourceState::COLOR_ATTACHMENT_WRITE)};
            recorder.barrier({.image_barriers = begin});
            {
                const std::array colors{gfx::ColorAttachment{.view = m_behind_color.view->handle(), .clear_color = BACKGROUND},
                                        gfx::ColorAttachment{.view = m_behind_depth.view->handle(), .clear_color = {0.0F, 0.0F, 0.0F, 0.0F}}};
                const gfx::RenderingScope scope = recorder.begin_rendering({.area = {.width = WIDTH, .height = HEIGHT}, .color_attachments = colors});
            }
            const std::array end{gfx::image_barrier(m_behind_color.image->handle(), gfx::ResourceState::COLOR_ATTACHMENT_WRITE, gfx::ResourceState::SHADER_SAMPLED_READ),
                                 gfx::image_barrier(m_behind_depth.image->handle(), gfx::ResourceState::COLOR_ATTACHMENT_WRITE, gfx::ResourceState::SHADER_SAMPLED_READ)};
            recorder.barrier({.image_barriers = end});
        });
        return {.color = m_behind_color.view->sampled_index(), .depth = m_behind_depth.view->sampled_index(), .extent = {.width = WIDTH, .height = HEIGHT, .depth = 1}};
    }

    [[nodiscard]] static auto drawn_pixels(const std::vector<std::uint32_t>& pixels,
                                           std::uint32_t background) -> std::size_t
    {
        return pixels.size() - static_cast<std::size_t>(std::ranges::count(pixels, background));
    }

    Target m_color{};
    Target m_depth{};
    Target m_behind_color{};
    Target m_behind_depth{};
    std::unique_ptr<camera::Camera> m_camera{};
    std::uint32_t m_pictures = 0; ///< Kept so far.
};

TEST_P(WaterRendererTest, TheSurfaceIsDrawnWhereTheWaterIs)
{
    WaterSimulation simulation{*m_device};
    const std::unique_ptr<Water> water = simulation.create_water(basin());
    water->fill({.area = rectangle(-1.0F, 12.0F), .level = 1.0F});
    water->set_rendering(true);
    WaterRenderer renderer{*m_device, {.color_format = gfx::Format::R8G8B8A8_UNORM, .samples = gfx::SampleCount::ONE}};
    const WaterView view{.view_projection = m_camera->view_projection(), .eye = m_camera->position()};
    const auto draw = [&](const WaterView& seen) {
        return picture([&](gfx::RenderingCommands& pass) { renderer.draw(pass, water->render_data(), water->debug_data(), seen); });
    };

    // No step yet: nothing to draw.
    const std::vector<std::uint32_t> empty = draw(view);
    const std::uint32_t background = empty.front();
    EXPECT_EQ(drawn_pixels(empty, background), 0U);

    simulation.step(STEP);
    const std::vector<std::uint32_t> drawn = draw(view);
    EXPECT_NE(drawn[pixel_of({4.0F, 1.0F, 4.0F})], background);
    EXPECT_NE(drawn[pixel_of({10.0F, 1.0F, 4.0F})], background);
    EXPECT_EQ(drawn[pixel_of({24.0F, 0.0F, 4.0F})], background) << "dry ground";
    EXPECT_EQ(drawn[pixel_of({4.0F, 1.0F, -3.0F})], background) << "beyond the domain";
    EXPECT_EQ(draw(view), drawn) << "the same water, the same picture";

    // The surface hidden; a heatmap over it (the ground's cells too).
    WaterView hidden = view;
    hidden.surface = false;
    EXPECT_EQ(drawn_pixels(draw(hidden), background), 0U);
    water->set_debug_enabled(true);
    water->set_debug_view(WaterDebugView::HEIGHT | WaterDebugView::VELOCITY, true);
    simulation.step(STEP);
    const std::vector<std::uint32_t> heated = draw(view);
    EXPECT_NE(heated[pixel_of({4.0F, 1.0F, 4.0F})], drawn[pixel_of({4.0F, 1.0F, 4.0F})]);
    EXPECT_GT(water->debug_data().line_vertices, 0U);
    EXPECT_GT(drawn_pixels(draw(hidden), background), 0U) << "the arrows are drawn without the surface";
}

TEST_P(WaterRendererTest, WaterFallsOverADrop)
{
    // Water running off a ledge two meters high.
    WaterSimulation simulation{*m_device};
    const std::unique_ptr<Water> water = simulation.create_water(basin());
    Bathymetry ledge{.spacing = 0.25F, .count_x = 129, .count_z = 33};
    for (std::uint32_t point = 0; point < ledge.count_x * ledge.count_z; ++point)
    {
        ledge.heights.push_back(point % ledge.count_x < 48 ? 2.0F : 0.0F);
    }
    water->set_bathymetry(ledge);
    water->fill({.area = rectangle(-1.0F, 11.5F), .level = 3.0F, .velocity = {.x = 2.0F}});
    water->set_rendering(true);
    for (int step = 0; step < 30; ++step)
    {
        simulation.step(STEP);
    }
    m_camera->set_position({24.0F, 4.0F, 4.0F});
    m_camera->look_at({11.0F, 1.5F, 4.0F});
    WaterRenderer renderer{*m_device, {.color_format = gfx::Format::R8G8B8A8_UNORM, .samples = gfx::SampleCount::ONE}};
    const auto draw = [&](bool curtains) {
        return picture([&](gfx::RenderingCommands& pass) {
            renderer.draw(pass, water->render_data(), water->debug_data(), {.view_projection = m_camera->view_projection(), .eye = m_camera->position(), .surface = false, .curtains = curtains});
        });
    };
    const std::vector<std::uint32_t> without = draw(false);
    EXPECT_EQ(drawn_pixels(without, without.front()), 0U);
    EXPECT_GT(drawn_pixels(draw(true), without.front()), 100U);
}

TEST_P(WaterRendererTest, TheWaterAroundAPlayerHasRipplesOfWhatMovesInIt)
{
    WaterSimulation simulation{*m_device};
    const std::unique_ptr<Water> water = simulation.create_water(basin());
    water->fill({.level = 1.0F});
    water->set_rendering(true);
    simulation.step(STEP);
    if (!m_device->enabled(gfx::DeviceFeature::TESSELLATION_SHADER))
    {
        GTEST_SKIP() << "no tessellation shaders";
    }
    m_camera->set_position({16.0F, 3.0F, 8.0F});
    m_camera->look_at({16.0F, 1.0F, 3.0F});
    const NearWaterBehind solids = behind();
    const std::shared_ptr<const physics::Shape> ball = physics::make_shape(physics::SphereShape{.radius = 0.4F});
    const std::array shapes{NearWaterShape{.shape = ball.get()}};
    using Names = std::function<NearWaterBodyName(std::uint64_t)>;
    const auto last_of = [&](const Names& name, NearWaterMesh mesh, NearWaterStatistics& statistics) {
        // A ball (when it has a name) drawn through the water, dropped into it first: five frames.
        const bool with_ball = name != nullptr;
        NearWater near_water{*m_device,
                             {.color_format = gfx::Format::R8G8B8A8_UNORM, .samples = gfx::SampleCount::ONE, .domain = water->domain(), .cell_size = water->description().finest_cell_size, .texels = 256}};
        std::vector<std::uint32_t> pixels;
        for (std::uint64_t frame = 0; frame < 5; ++frame)
        {
            const float gone = static_cast<float>(frame) / 30.0F;
            const std::array bodies{NearWaterBody{.name = with_ball ? name(frame) : NearWaterBodyName{}, .pose = {.position = {15.0F + 4.0F * gone, frame == 0 ? 2.0F : 1.0F, 4.0F}}, .shapes = shapes}};
            std::array floating{WaterBodyState{.submerged_share = frame == 0 ? 0.0F : 0.5F, .surface = 1.0F}};
            if (const auto* own = std::get_if<WaterBodyHandle>(&bodies[0].name))
            {
                floating[0].floating = *own;
            }
            const NearWaterView view{.view_projection = m_camera->view_projection(),
                                     .inverse_view_projection = m_camera->inverse_view_projection(),
                                     .eye = m_camera->position(),
                                     .forward = m_camera->forward(),
                                     .pixels_per_meter = 0.5F * static_cast<float>(HEIGHT) / std::tan(0.5F),
                                     .player = {16.0F, 1.0F, 4.0F},
                                     .seconds = gone,
                                     .advanced = frame == 0 ? 0.0 : 1.0 / 30.0,
                                     .around = with_ball ? std::span{bodies} : std::span<const NearWaterBody>{},
                                     .bodies = with_ball ? std::span{floating} : std::span<const WaterBodyState>{}};
            pixels = picture([&](gfx::RenderingCommands& pass) { near_water.draw(pass, solids); },
                             [&](gfx::GraphicsRecorder& recorder) { near_water.prepare(recorder, frame, water->render_data(), view, {.mesh = mesh}); });
        }
        statistics = near_water.statistics();
        return pixels;
    };
    NearWaterStatistics calm{};
    NearWaterStatistics stirred{};
    NearWaterStatistics again{};
    NearWaterStatistics lined{};
    const Names body = [](std::uint64_t) { return physics::RigidBodyHandle{}; };
    const std::vector<std::uint32_t> without = last_of(nullptr, NearWaterMesh::HIDDEN, calm);
    const std::vector<std::uint32_t> with = last_of(body, NearWaterMesh::HIDDEN, stirred);
    EXPECT_EQ(calm.patches, 64U); // (8 m of 1 m patches)
    EXPECT_EQ(calm.bodies, 0U);
    EXPECT_EQ(calm.splashes, 0U);
    EXPECT_EQ(stirred.bodies, 1U);
    EXPECT_EQ(stirred.ripple_steps, 2U);
    EXPECT_EQ(stirred.splashes, 3U) << "two where it falls in, a small one as it runs on";
    EXPECT_NE(without, with);
    EXPECT_EQ(last_of(body, NearWaterMesh::HIDDEN, again), with) << "the same frames, the same picture";
    EXPECT_NE(last_of(body, NearWaterMesh::DRAWN, lined), with) << "its triangles over it";

    // A name tells the body it was last frame, whatever steps it (here the simulation's obstacles): one of another name each frame
    // comes from nowhere, so it does not sweep the water on its way.
    const WaterObstacleDescription far_away{.shape = ball, .pose = {.position = {0.0F, 100.0F, 0.0F}}, .kinematic = true};
    const std::array obstacles{simulation.add_obstacle(far_away), simulation.add_obstacle(far_away)};
    NearWaterStatistics known{};
    NearWaterStatistics unknown{};
    const std::vector<std::uint32_t> same_name = last_of([&](std::uint64_t) { return obstacles[0]; }, NearWaterMesh::HIDDEN, known);
    EXPECT_NE(last_of([&](std::uint64_t frame) { return obstacles[frame % 2]; }, NearWaterMesh::HIDDEN, unknown), same_name);
    EXPECT_EQ(known.bodies, 1U);
    EXPECT_EQ(known.splashes, 0U) << "the water's bodies name another";

    // A body of the simulation, which no physics world knows, splashes as one of a world.
    const WaterBodyHandle afloat = simulation.add_body({.parts = {{.shape = ball}}, .mass = ball->mass_properties(500.0F)});
    NearWaterStatistics own{};
    EXPECT_EQ(last_of([&](std::uint64_t) { return afloat; }, NearWaterMesh::HIDDEN, own), with);
    EXPECT_EQ(own.splashes, 3U);

    // The water is lit and the sky is drawn: nothing of the cleared target is left where they are.
    const std::uint32_t background = gfx::tests::rgba(128, 64, 32, 255);
    EXPECT_NE(without[pixel_of({16.0F, 1.0F, 4.0F})], background);
    EXPECT_NE(without[WIDTH / 2], background) << "the picture's top";
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         WaterRendererTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& parameter) { return std::format("Device{}", parameter.param); });
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(WaterRendererTest);

TEST(WaterRendererCapabilityTest, ANearWaterNeedsTessellationShaders)
{
    gfx::tests::FakePhysicalDevice physical_device{gfx::PhysicalDeviceType::DISCRETE_GPU};
    const std::unique_ptr<gfx::Device> device = physical_device.create_device({});
    if (device->enabled(gfx::DeviceFeature::TESSELLATION_SHADER))
    {
        GTEST_SKIP() << "the fake device has them";
    }
    try
    {
        const NearWater near_water{*device, {}};
        ADD_FAILURE() << "accepted";
    }
    catch (const gfx::BackendCapabilityError& error)
    {
        const std::string_view message = error.what();
        EXPECT_NE(message.find("[gfx::water::DRAWING] NearWater::NearWater"), std::string_view::npos) << message;
        EXPECT_NE(message.find("TESSELLATION_SHADER"), std::string_view::npos) << message;
        EXPECT_NE(message.find("draw the water with WaterRenderer"), std::string_view::npos) << message;
    }
}

} // namespace
