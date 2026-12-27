// What the GPU backend's water costs (docs/water-design.md A15), on each GPU of the machine: the scene of its budget (50 finest
// tiles, 50 bodies in the water, 300 static colliders) simulated for a minute, every step checked — a river that never leaves
// its figures — and its time on the GPU printed, alone and with everything it can show.
#include "water_test.hpp"

import gfx.profiler;

namespace
{

using namespace gfx::physics;
using namespace gfx::water;
using namespace gfx::tests::water;
namespace gpu = gfx::physics::gpu_xpbd;
using gfx::Quaternion;
using gfx::Vector3;

class GpuXpbdWaterMeasurementTest : public WaterTest
{
protected:
    /// A river of 80 m x 40 m in cells of 0.25 m (10 x 5 tiles, all of the finest level), running at a meter a second between
    /// its inflow and its outflow, round 300 posts, piers and stones; 50 bodies of every shape float in it or sink.
    struct River
    {
        std::unique_ptr<PhysicsWorld> world{};
        std::unique_ptr<Water> water{};
        std::vector<std::unique_ptr<RigidBody>> bodies{};
        std::vector<std::unique_ptr<Collider>> colliders{};
        std::size_t moving = 0; ///< The first of the bodies that move.
    };

    static constexpr float HALF_LENGTH = 40.0F;
    static constexpr float HALF_WIDTH = 20.0F;
    static constexpr float DEPTH = 2.0F;

    auto river() -> River
    {
        River made;
        made.world = world();
        made.water = gpu::create_water(*made.world, {.domain = {.minimum_x = -HALF_LENGTH, .minimum_z = -HALF_WIDTH, .size_x = 2.0F * HALF_LENGTH, .size_z = 2.0F * HALF_WIDTH},
                                                     .coarsest_level = 0,
                                                     .obstacle_layers = ~LayerMask::LAYER_2,
                                                     .maximum_tiles = 64,
                                                     .bed = -DEPTH,
                                                     .debug_name = "measured river"});
        made.water->fill({.level = 0.0F, .velocity = {.x = 1.0F}});
        (void)made.water->add_boundary({.kind = WaterBoundaryKind::INFLOW_DISCHARGE,
                                        .first = {-HALF_LENGTH, -HALF_WIDTH},
                                        .second = {-HALF_LENGTH, HALF_WIDTH},
                                        .discharge = 2.0F * HALF_WIDTH * DEPTH * 1.0F});
        (void)made.water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = {HALF_LENGTH, -HALF_WIDTH}, .second = {HALF_LENGTH, HALF_WIDTH}, .level = 0.0F});

        const auto put = [&made](const std::shared_ptr<const Shape>& shape, float density, const RigidBodyDescription& body, LayerMask layer = LayerMask::LAYER_1) {
            made.bodies.push_back(made.world->create_rigid_body(body));
            made.colliders.push_back(made.bodies.back()->add_collider({.shape = shape, .density = density, .filter = {.category = layer}}));
        };
        // The ground and the walls bodies stay between (not obstacles: the bed is the water's, its sides the domain's).
        put(make_shape(BoxShape{.half_extents = {HALF_LENGTH + 4.0F, 1.0F, HALF_WIDTH + 4.0F}}), 1000.0F, {.kind = BodyKind::STATIC, .pose = {.position = {.y = -DEPTH - 1.0F}}},
            LayerMask::LAYER_2);
        for (const float side : {-1.0F, 1.0F})
        {
            put(make_shape(BoxShape{.half_extents = {1.0F, 6.0F, HALF_WIDTH + 2.0F}}), 1000.0F, {.kind = BodyKind::STATIC, .pose = {.position = {.x = side * (HALF_LENGTH + 1.0F)}}},
                LayerMask::LAYER_2);
            put(make_shape(BoxShape{.half_extents = {HALF_LENGTH + 2.0F, 6.0F, 1.0F}}), 1000.0F, {.kind = BodyKind::STATIC, .pose = {.position = {.z = side * (HALF_WIDTH + 1.0F)}}},
                LayerMask::LAYER_2);
        }
        // 300 obstacles in 25 rows of 12: posts thinner than a cell, piers out of the water, stones under it.
        const std::array obstacles{make_shape(CylinderShape{.half_height = 1.6F, .radius = 0.05F}), make_shape(CylinderShape{.half_height = 1.6F, .radius = 0.3F}),
                                   make_shape(BoxShape{.half_extents = {0.4F, 0.4F, 0.4F}}), make_shape(SphereShape{.radius = 0.5F})};
        const std::array heights{-0.6F, -0.6F, -1.7F, -1.8F};
        for (std::size_t index = 0; index < 300; ++index)
        {
            const std::size_t kind = index % obstacles.size();
            const float x = -36.0F + 3.0F * static_cast<float>(index / 12) + (index % 2 == 0 ? 0.6F : -0.4F);
            const float z = -18.0F + 3.25F * static_cast<float>(index % 12) + (index / 12 % 2 == 0 ? 0.3F : -0.5F);
            put(obstacles[kind], 1000.0F, {.kind = BodyKind::STATIC, .pose = {.position = {x, heights[kind], z}}});
        }
        made.moving = made.bodies.size();
        std::mt19937 engine{11};
        std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
        const std::array shapes{make_shape(SphereShape{.radius = 0.35F}), make_shape(BoxShape{.half_extents = {0.4F, 0.2F, 0.3F}}), make_shape(CapsuleShape{.half_height = 0.4F, .radius = 0.2F}),
                                make_shape(CylinderShape{.half_height = 0.25F, .radius = 0.3F}), make_shape(ConeShape{.half_height = 0.4F, .radius = 0.35F})};
        for (std::size_t index = 0; index < 50; ++index)
        {
            put(shapes[index % shapes.size()], index % 5 == 4 ? 2000.0F : 250.0F + 10.0F * static_cast<float>(index),
                {.pose = {.position = {-34.5F + 7.0F * static_cast<float>(index % 10), 0.6F, -14.0F + 6.5F * static_cast<float>(index / 10)},
                          .orientation = gfx::normalized(Quaternion{unit(engine), unit(engine), unit(engine), unit(engine)})},
                 .allow_sleep = false});
        }
        return made;
    }

    /// The median and the 95th percentile of milliseconds.
    static auto middle_and_high(std::vector<double> values) -> std::pair<double, double>
    {
        std::ranges::sort(values);
        return {values[values.size() / 2], values[values.size() * 95 / 100]};
    }

    static auto milliseconds(const PhysicsWorld& world,
                             StepPhase phase) -> double
    {
        return 1000.0 * world.statistics().phase_seconds[static_cast<std::size_t>(std::to_underlying(phase))];
    }
};

TEST_P(GpuXpbdWaterMeasurementTest, AMinuteOfARiverFullOfBodiesKeepsItsFigures)
{
    constexpr int STEPS = 3600;
    const River scene = river();
    std::vector<double> water;
    std::vector<double> whole;
    double unexplained = 0.0;
    double largest = 0.0;
    float fastest = 0.0F;
    std::uint32_t updates = 0;
    std::uint32_t most_bodies = 0;
    for (int step = 0; step < STEPS; ++step)
    {
        scene.world->step(STEP);
        const WaterStatistics now = scene.water->statistics();
        ASSERT_EQ(now.non_finite_cells, 0U) << "step " << step;
        ASSERT_EQ(now.active_tiles, 50U) << "step " << step;
        ASSERT_LT(now.maximum_speed, 12.0F) << "step " << step;
        if (step > 0)
        {
            unexplained += now.volume_change - now.boundary_volume + now.dropped_volume;
        }
        largest = std::max(largest, std::abs(unexplained));
        fastest = std::max(fastest, now.maximum_speed);
        updates = std::max(updates, now.updates_per_substep);
        most_bodies = std::max(most_bodies, now.bodies);
        if (step >= 120)
        {
            water.push_back(milliseconds(*scene.world, StepPhase::WATER));
            double total = 0.0;
            for (const double seconds : scene.world->statistics().phase_seconds)
            {
                total += 1000.0 * seconds;
            }
            whole.push_back(total);
        }
        for (std::size_t index = scene.moving; index < scene.bodies.size(); ++index)
        {
            const RigidBodyState state = scene.bodies[index]->state();
            const Vector3 place = state.pose.position;
            ASSERT_TRUE(std::isfinite(place.x) && std::isfinite(place.y) && std::isfinite(place.z)) << "body " << index << ", step " << step;
            ASSERT_GT(place.y, -DEPTH - 0.05F) << "body " << index << " through the bed, step " << step;
            ASSERT_LT(place.y, 4.0F) << "body " << index << " thrown out, step " << step;
        }
    }
    EXPECT_EQ(most_bodies, 50U);
    EXPECT_LT(largest, 1e-4 * scene.water->statistics().volume) << "cubic meters no boundary gave or took";
    const auto [middle, high] = middle_and_high(water);
    const auto [step_middle, step_high] = middle_and_high(whole);
    std::cout << std::format("{} | a minute of 50 finest tiles, 50 bodies, 300 obstacles: water {:.2f} ms a step (95 %: {:.2f}), the whole step {:.2f} ms (95 %: {:.2f}); {} updates a substep, "
                             "{:.1f} m/s at most, {:+.4f} l unexplained of {:.0f} m3\n",
                             m_physical_device->properties().name, middle, high, step_middle, step_high, updates, fastest, 1000.0 * unexplained, scene.water->statistics().volume);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(GpuXpbdWaterMeasurementTest, EachPassIsMeasured)
{
    // The same river traced for a second: what each pass of the water takes of a step, the longest first.
    if (!gfx::profiler::PROFILER_ENABLED)
    {
        GTEST_SKIP() << "the profiler is compiled out in this build (GFX_PROFILER off)";
    }
    const River scene = river();
    run(*scene.world, 60);
    const std::unique_ptr<gfx::profiler::Profiler> recorder = gfx::profiler::create_profiler();
    gfx::profiler::set_current_profiler(recorder.get());
    const gfx::profiler::SessionHandle session = recorder->create_session({.name = "water"});
    for (int step = 0; step < 64; ++step)
    {
        recorder->begin_frame(session);
        scene.world->step(STEP);
        (void)recorder->end_frame(session);
    }
    const gfx::profiler::Report report = gfx::profiler::make_report(recorder->finalize_session(session));
    gfx::profiler::set_current_profiler(nullptr);
    std::string text = std::format("{} | a step's passes (ms, times a step):", m_physical_device->properties().name);
    std::size_t passes = 0;
    for (const gfx::profiler::StageReport& stage : report.gpu_stages)
    {
        if (stage.name.contains("water"))
        {
            ++passes;
            text += std::format("\n    {:<28} {:7.3f}  x {:.1f}", stage.name, stage.total * 1e-6 / static_cast<double>(report.frames), static_cast<double>(stage.calls) / static_cast<double>(report.frames));
        }
    }
    EXPECT_GE(passes, 8U);
    std::cout << text << '\n';
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(GpuXpbdWaterMeasurementTest, WhatItShowsIsMeasured)
{
    // The same river, 60 steps of each: simulated alone, with its surface to draw, with every debug view.
    const River scene = river();
    run(*scene.world, 60);
    std::string text = std::format("{} | 50 finest tiles:", m_physical_device->properties().name);
    for (const std::string_view shown : {"simulated", "with its surface", "with every debug view"})
    {
        scene.water->set_rendering(shown != "simulated");
        if (shown == "with every debug view")
        {
            scene.water->set_debug_enabled(true);
            for (const auto& enumerator : gfx::EnumerationTraits<WaterDebugView>::NAMES)
            {
                scene.water->set_debug_view(enumerator.value, true);
            }
        }
        run(*scene.world, 4);
        std::vector<double> water;
        for (int step = 0; step < 60; ++step)
        {
            scene.world->step(STEP);
            water.push_back(milliseconds(*scene.world, StepPhase::WATER));
        }
        const auto [middle, high] = middle_and_high(water);
        text += std::format(" {} {:.2f} ms (95 %: {:.2f});", shown, middle, high);
    }
    std::cout << text << '\n';
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(GpuXpbdWaterMeasurementTest, AWideLakeCostsWhatMovesInIt)
{
    // 256 x 256 m of water 3 m deep, a million cells of 25 cm were it all as fine; a crate falls into its middle. With tiles as
    // coarse as they may be or all fine, simulated whatever they do or only where something moves.
    std::string text = std::format("{} | a lake of 256 x 256 m, a second after a crate fell in it:", m_physical_device->properties().name);
    for (const std::uint32_t coarsest : {0U, 4U})
    {
        std::array<double, 2> costs{};
        for (const bool rests : {false, true})
        {
            const std::unique_ptr<PhysicsWorld> simulated = world();
            const std::unique_ptr<Water> water = gpu::create_water(*simulated, {.domain = {.minimum_x = -128.0F, .minimum_z = -128.0F, .size_x = 256.0F, .size_z = 256.0F},
                                                                                     .coarsest_level = coarsest,
                                                                                     .maximum_tiles = 1024,
                                                                                     .bed = -3.0F,
                                                                                     .still_speed = rests ? WATER_STILL_SPEED : 0.0F,
                                                                                     .parameters = {.ripple_reach = 4.0F},
                                                                                     .debug_name = "wide lake"});
            water->fill({.level = 0.0F});
            run(*simulated, 60);
            const std::unique_ptr<RigidBody> crate = simulated->create_rigid_body({.pose = {.position = {1.0F, 2.0F, 1.5F}}});
            const std::unique_ptr<Collider> collider = crate->add_collider({.shape = make_shape(BoxShape{.half_extents = {0.5F, 0.5F, 0.5F}}), .density = 500.0F});
            run(*simulated, 60);
            std::vector<double> milliseconds_spent;
            for (int step = 0; step < 60; ++step)
            {
                simulated->step(STEP);
                milliseconds_spent.push_back(milliseconds(*simulated, StepPhase::WATER));
            }
            const WaterStatistics now = water->statistics();
            costs[rests ? 1 : 0] = middle_and_high(milliseconds_spent).first;
            text += std::format("\n    {:<13} {:<18} {:6.2f} ms a step ({} tiles, {} of them still)", coarsest == 0 ? "all fine," : "by levels,", rests ? "still ones rest:" : "all simulated:",
                                costs[rests ? 1 : 0], now.active_tiles, now.still_tiles);
            EXPECT_EQ(now.still_tiles > now.active_tiles / 4, rests);
        }
        EXPECT_LT(costs[1], costs[0]);
    }
    std::cout << text << '\n';
    EXPECT_TRUE(take_validation_messages().empty());
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         GpuXpbdWaterMeasurementTest,
                         testing::ValuesIn(physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(GpuXpbdWaterMeasurementTest);

} // namespace
