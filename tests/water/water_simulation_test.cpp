// WaterSimulation: waters stepped on a device's queue with no physics world - at rest to the last bit, a dam that breaks (its volume
// kept, its steps run again when it gets faster than planned, the same bits every time), what stands in them (added, moved, removed,
// by layers), several at once, what they show read by another queue, a device without a queue of its own for compute, and what is
// refused.
#include "vulkan_test.hpp"

import gfx.physics.enums;
import gfx.physics.shapes;
import gfx.water;

namespace
{

using namespace gfx::water;
namespace physics = gfx::physics;
using gfx::Transform;
using gfx::Vector3;

constexpr float STEP = 1.0F / 60.0F;

/// A box of half extents @p half.
auto
box(Vector3 half) -> std::shared_ptr<const physics::Shape>
{
    return physics::make_shape(physics::BoxShape{half});
}

/// The device of a machine's GPU, with the validation layers, and simulations on it.
class WaterSimulationTest : public gfx::tests::VulkanDeviceTest,
                            public testing::WithParamInterface<std::size_t>
{
protected:
    [[nodiscard]] auto physical_device() -> gfx::PhysicalDevice& override
    {
        return m_instance->physical_device(GetParam());
    }

    /// A basin 32 m long and 8 m wide, on one level, simulated whole though it rests.
    static auto basin() -> WaterDescription
    {
        return {.domain = {.size_x = 32.0F, .size_z = 8.0F}, .coarsest_level = 0, .still_speed = 0.0F, .parameters = {.manning_coefficient = 0.0F}, .debug_name = "basin"};
    }

    /// The part of the basin before @p x.
    static auto before(float x) -> std::vector<WaterPoint>
    {
        return {{.x = -1.0F, .z = -1.0F}, {.x = x, .z = -1.0F}, {.x = x, .z = 9.0F}, {.x = -1.0F, .z = 9.0F}};
    }

    static void run_steps(WaterSimulation& simulation,
                          std::uint32_t count)
    {
        for (std::uint32_t step = 0; step < count; ++step)
        {
            simulation.step(STEP);
        }
    }

    /// The deepest water of the cells whose center is beyond @p x.
    static auto deepest_beyond(const Water& water,
                               float x) -> float
    {
        float deepest = 0.0F;
        for (const WaterTileContents& tile : water.read_tiles())
        {
            for (std::uint32_t cell = 0; cell < tile.depths.size(); ++cell)
            {
                if (tile.minimum_x + (static_cast<float>(cell % WATER_TILE_CELLS) + 0.5F) * tile.cell_size > x)
                {
                    deepest = std::max(deepest, tile.depths[cell]);
                }
            }
        }
        return deepest;
    }
};

TEST_P(WaterSimulationTest, ALakeAtRestStaysAtRestToTheLastBit)
{
    WaterSimulation simulation{*m_device};
    EXPECT_EQ(simulation.gpu_seconds(), 0.0);
    simulation.step(STEP); // (Nothing to step.)
    EXPECT_EQ(simulation.step_signal().value, 0U);

    const std::unique_ptr<Water> water = simulation.create_water(basin());
    EXPECT_TRUE(water->read_tiles().empty()) << "no step yet";
    Bathymetry bottom{.spacing = 2.0F, .count_x = 17, .count_z = 5};
    for (std::uint32_t point = 0; point < bottom.count_x * bottom.count_z; ++point)
    {
        bottom.heights.push_back(0.3F * std::sin(static_cast<float>(point % bottom.count_x)) - 0.2F * static_cast<float>(point / bottom.count_x));
    }
    water->set_bathymetry(bottom);
    water->fill({.level = 1.0F});
    simulation.step(STEP);
    const std::vector<WaterTileContents> first = water->read_tiles();
    run_steps(simulation, 60);
    EXPECT_EQ(water->read_tiles(), first);
    const WaterStatistics now = water->statistics();
    EXPECT_EQ(now.step, 61U);
    EXPECT_EQ(now.maximum_speed, 0.0F);
    EXPECT_EQ(now.active_tiles, 4U);
    EXPECT_EQ(now.updates_per_substep, 1U);
    if (m_physical_device->queue_families()[m_device->queue(gfx::QueueType::COMPUTE).family_index()].timestamp_valid_bits > 0)
    {
        EXPECT_GT(simulation.gpu_seconds(), 0.0);
        EXPECT_LT(simulation.gpu_seconds(), 1.0);
    }
}

TEST_P(WaterSimulationTest, ADamThatBreaksKeepsItsWaterAndItsBits)
{
    // Twice, each on a simulation of its own: the same bits. The water appears at once, too fast for the update its first step planned.
    std::array<std::vector<WaterTileContents>, 2> ends;
    for (std::vector<WaterTileContents>& end : ends)
    {
        WaterSimulation simulation{*m_device, {.substeps = 1}};
        const std::unique_ptr<Water> water = simulation.create_water(basin());
        simulation.step(STEP);
        EXPECT_EQ(water->statistics().updates_per_substep, 1U);
        water->fill({.area = before(8.0F), .level = 8.0F});
        std::uint32_t replays = 0;
        for (int step = 0; step < 45; ++step)
        {
            simulation.step(STEP);
            replays += water->statistics().replays;
            EXPECT_LE(water->statistics().cfl, WATER_MAXIMUM_CFL);
        }
        EXPECT_GT(replays, 0U);
        EXPECT_NEAR(water->statistics().volume, 8.0 * 8.0 * 8.0, 0.01);
        EXPECT_GT(deepest_beyond(*water, 16.0F), 0.5F) << "the wave has passed the middle";
        end = water->read_tiles();
    }
    EXPECT_EQ(ends[0], ends[1]);
}

TEST_P(WaterSimulationTest, WhatStandsInTheWaterIsAddedMovedAndRemoved)
{
    WaterSimulation simulation{*m_device};
    const std::unique_ptr<Water> water = simulation.create_water(basin());
    water->fill({.area = before(12.0F), .level = 1.0F});

    // A gate across the basin holds the water, of two leaves in one compound; one of a layer the water ignores holds nothing.
    const std::shared_ptr<const physics::Shape> leaf = box({0.5F, 2.0F, 2.25F});
    const std::shared_ptr<const physics::Shape> leaves =
        physics::make_shape(physics::CompoundShape{{{.shape = leaf, .pose = {.position = {.z = -2.0F}}}, {.shape = leaf, .pose = {.position = {.z = 2.0F}}}}});
    const WaterObstacleHandle gate = simulation.add_obstacle({.shape = leaves, .pose = {.position = {12.5F, 1.0F, 4.0F}}, .kinematic = true});
    run_steps(simulation, 60);
    EXPECT_EQ(water->statistics().obstacles, 2U);
    EXPECT_EQ(deepest_beyond(*water, 13.5F), 0.0F) << "the gate leaks";

    // Lifted, it lets the water go; back in its place, the water beyond it stays there.
    simulation.move_obstacle(gate, {.position = {12.5F, 6.0F, 4.0F}});
    run_steps(simulation, 60);
    EXPECT_GT(deepest_beyond(*water, 13.5F), 0.2F);
    EXPECT_NEAR(water->statistics().volume, 12.0 * 8.0, 0.01);

    // Removed: nothing stands in the water, and its handle names nothing.
    simulation.remove_obstacle(gate);
    run_steps(simulation, 1);
    EXPECT_EQ(water->statistics().obstacles, 0U);
    EXPECT_THROW(simulation.remove_obstacle(gate), WaterError);
    EXPECT_THROW(simulation.move_obstacle(gate, {}), WaterError);

    // A rock raises the floor under it, for the waters that have its layer only.
    WaterDescription blind = basin();
    blind.obstacle_layers = physics::LayerMask::LAYER_2;
    const std::unique_ptr<Water> unaware = simulation.create_water(blind);
    unaware->fill({.level = 1.0F});
    const WaterObstacleHandle rock = simulation.add_obstacle({.shape = box({2.0F, 1.0F, 2.0F}), .pose = {.position = {20.0F, 0.5F, 4.0F}}});
    EXPECT_NE(rock, gate);
    run_steps(simulation, 2);
    EXPECT_EQ(water->statistics().obstacles, 1U);
    EXPECT_EQ(unaware->statistics().obstacles, 0U);
    const auto highest_floor = [](const Water& of) {
        float highest = 0.0F;
        for (const WaterTileContents& tile : of.read_tiles())
        {
            highest = std::max(highest, std::ranges::max(tile.floors));
        }
        return highest;
    };
    EXPECT_NEAR(highest_floor(*water), 1.5F, 1e-3F);
    EXPECT_EQ(highest_floor(*unaware), 0.0F);
}

TEST_P(WaterSimulationTest, TheWaterIsFinerWhereSomethingIsHeading)
{
    // A wide lake on coarse tiles; a ship told where to go crosses its middle: its tiles are fine, and those it heads for - as far as its
    // moves take it in the look ahead, or as the velocity given says -, not those behind it.
    WaterSimulation simulation{*m_device, {.substeps = 1}};
    const std::unique_ptr<Water> water =
        simulation.create_water({.domain = {.size_x = 256.0F, .size_z = 128.0F}, .coarsest_level = 3, .bed = -3.0F, .debug_name = "lake"});
    water->fill({.level = 0.0F});
    const std::shared_ptr<const physics::Shape> hull = box({2.0F, 1.0F, 1.0F});
    const auto finest_at = [&water](float x) {
        std::uint32_t level = WATER_MAXIMUM_LEVEL;
        for (const WaterTileContents& tile : water->read_tiles())
        {
            const float size = tile.cell_size * static_cast<float>(WATER_TILE_CELLS);
            if (x >= tile.minimum_x && x < tile.minimum_x + size && 60.0F >= tile.minimum_z && 60.0F < tile.minimum_z + size)
            {
                level = tile.level;
            }
        }
        return level;
    };
    run_steps(simulation, 2);
    EXPECT_GT(finest_at(100.0F), 0U);
    const WaterObstacleHandle ship = simulation.add_obstacle({.shape = hull, .pose = {.position = {100.0F, 0.0F, 60.0F}}, .kinematic = true});
    run_steps(simulation, 5);
    EXPECT_EQ(finest_at(100.0F), 0U);
    const std::uint32_t before_it_went = finest_at(150.0F);
    EXPECT_GT(before_it_went, 0U);
    for (int step = 0; step < 4; ++step) // (A step splits a tile once.)
    {
        simulation.move_obstacle(ship, {.position = {100.0F, 0.0F, 60.0F}}, Vector3{.x = 100.0F});
        simulation.step(STEP);
    }
    EXPECT_EQ(finest_at(150.0F), 0U) << "half a second ahead at 100 m/s";
    EXPECT_GT(finest_at(50.0F), 0U);
    for (int step = 1; step <= 4; ++step)
    {
        simulation.move_obstacle(ship, {.position = {100.0F - static_cast<float>(step), 0.0F, 60.0F}});
        simulation.step(STEP);
    }
    EXPECT_EQ(finest_at(70.0F), 0U) << "a meter in a step: 60 m/s";
}

TEST_P(WaterSimulationTest, SeveralWatersStepTogetherAndGoWhenDropped)
{
    // Each has the bits it has alone.
    const auto dam = [this](bool with_another) {
        WaterSimulation simulation{*m_device};
        const std::unique_ptr<Water> water = simulation.create_water(basin());
        water->fill({.area = before(16.0F), .level = 1.0F});
        std::unique_ptr<Water> other;
        if (with_another)
        {
            WaterDescription deeper = basin();
            deeper.debug_name = "deeper";
            other = simulation.create_water(deeper);
            other->fill({.area = before(4.0F), .level = 3.0F});
        }
        run_steps(simulation, 10);
        if (other != nullptr)
        {
            EXPECT_EQ(other->statistics().step, 10U);
            EXPECT_NEAR(other->statistics().volume, 4.0 * 8.0 * 3.0, 0.01);
            other.reset();
        }
        run_steps(simulation, 10);
        return water->read_tiles();
    };
    EXPECT_EQ(dam(false), dam(true));

    // A water that outlives its simulation says so.
    auto simulation = std::make_unique<WaterSimulation>(*m_device);
    const std::unique_ptr<Water> left = simulation->create_water(basin());
    left->fill({.level = 1.0F});
    simulation->step(STEP);
    simulation.reset();
    EXPECT_EQ(left->description().debug_name, "basin");
    try
    {
        left->fill({.level = 2.0F});
        ADD_FAILURE() << "accepted";
    }
    catch (const WaterError& error)
    {
        EXPECT_NE(std::string_view{error.what()}.find("what stepped the water 'basin' (its simulation, its world) was destroyed"), std::string_view::npos) << error.what();
    }
}

TEST_P(WaterSimulationTest, WhatAWaterShowsIsReadByAnotherQueue)
{
    // The surface's vertices, copied by the graphics queue behind the step's signal; the next step waits for the copy.
    WaterSimulation simulation{*m_device};
    const std::unique_ptr<Water> water = simulation.create_water(basin());
    water->fill({.level = 1.5F});
    water->set_rendering(true);
    water->set_debug_enabled(true);
    water->set_debug_view(WaterDebugView::HEIGHT, true);
    const std::array points{WaterPoint{.x = 5.0F, .z = 3.0F}, WaterPoint{.x = 500.0F, .z = 3.0F}};
    const WaterSampleTicket ticket = water->request_samples(points);
    simulation.step(STEP);
    const std::optional<std::vector<WaterSample>> samples = water->samples(ticket);
    ASSERT_TRUE(samples.has_value());
    EXPECT_NEAR(samples->at(0).surface, 1.5F, 1e-6F);
    EXPECT_TRUE(samples->at(0).wet);
    EXPECT_FALSE(samples->at(1).covered);
    const WaterRenderData shown = water->render_data();
    ASSERT_EQ(shown.step, 1U);
    ASSERT_EQ(shown.tile_count, 4U);
    EXPECT_EQ(water->debug_data().heatmap, WaterDebugView::HEIGHT);
    EXPECT_TRUE(water->debug_data().heat.buffer.is_valid());

    const std::uint64_t size = std::uint64_t{(WATER_TILE_CELLS + 1) * (WATER_TILE_CELLS + 1)} * WATER_VERTEX_WORDS * sizeof(float);
    const std::unique_ptr<gfx::Buffer> readback =
        m_device->create_buffer({.size = size, .usage = gfx::BufferUsage::TRANSFER_DESTINATION, .location = gfx::MemoryLocation::HOST_READBACK});
    const std::unique_ptr<gfx::TimelineSemaphore> copied = m_device->create_timeline_semaphore({.debug_name = "copied"});
    const std::unique_ptr<gfx::CommandPool> pool = m_device->create_command_pool({.queue_type = gfx::QueueType::GRAPHICS});
    const std::unique_ptr<gfx::CommandBuffer> commands = pool->allocate(gfx::CommandBufferLevel::PRIMARY, "copy");
    {
        gfx::GraphicsRecorder recorder{*commands};
        const std::array regions{gfx::BufferCopyRegion{.size = size}};
        recorder.copy_buffer(shown.vertices.buffer, readback->handle(), regions);
        const std::array after{gfx::buffer_barrier(readback->handle(), gfx::ResourceState::TRANSFER_DESTINATION, gfx::ResourceState::HOST_READ)};
        recorder.barrier({.buffer_barriers = after});
    }
    const std::array command_buffers{commands->handle()};
    const std::array waits{simulation.step_signal()};
    const std::array signals{gfx::TimelineSemaphoreSignal{.semaphore = copied->handle(), .value = 1}};
    const std::array batches{gfx::SubmitDescription{.command_buffers = command_buffers, .timeline_waits = waits, .timeline_signals = signals}};
    m_device->queue(gfx::QueueType::GRAPHICS).submit(batches);
    simulation.wait_before_next_step(copied->handle(), 1);
    simulation.step(STEP);
    EXPECT_EQ(copied->value(), 1U) << "the step ran before the copy";
    readback->invalidate_mapped_range();
    const std::span<const float> heights = readback->mapped_elements<float>();
    EXPECT_NEAR(heights[0], 1.5F, 1e-6F) << "the first vertex's height";
}

TEST_P(WaterSimulationTest, WhatCannotBeSteppedIsRefused)
{
    const auto refused = [](const std::function<void()>& use, std::string_view problem) {
        try
        {
            use();
            ADD_FAILURE() << "accepted; expected: " << problem;
        }
        catch (const WaterError& error)
        {
            EXPECT_NE(std::string_view{error.what()}.find(problem), std::string_view::npos) << error.what();
        }
    };
    refused([&] { const WaterSimulation none{*m_device, {.substeps = 0}}; }, "0 substeps");
    refused([&] { const WaterSimulation upward{*m_device, {.gravity = -1.0F}}; }, "a gravity of -1 m/s²");
    WaterSimulation simulation{*m_device};
    refused([&] { simulation.step(0.0F); }, "a step of 0 s");
    refused([&] { simulation.step(std::numeric_limits<float>::infinity()); }, "a step of inf s");
    refused([&] { (void)simulation.create_water({}); }, "a domain of 0 m x 0 m");
    refused([&] { (void)simulation.add_obstacle({}); }, "no shape");
    const std::array corners{Vector3{}, Vector3{.x = 1.0F}, Vector3{.z = -1.0F}};
    const std::array<std::array<std::uint32_t, 3>, 1> triangle{{{0, 1, 2}}};
    const std::shared_ptr<const physics::Shape> ground = physics::make_shape(physics::TriangleMeshShape{{.vertices = corners, .triangles = triangle}});
    refused([&] { (void)simulation.add_obstacle({.shape = ground}); }, "a triangle mesh or a height field");
    const std::shared_ptr<const physics::Shape> with_ground =
        physics::make_shape(physics::CompoundShape{{{.shape = box({1.0F, 1.0F, 1.0F})}, {.shape = ground}}});
    refused([&] { (void)simulation.add_obstacle({.shape = with_ground}); }, "a triangle mesh or a height field");
    const std::shared_ptr<const physics::Shape> rock = box({1.0F, 1.0F, 1.0F});
    refused([&] { (void)simulation.add_obstacle({.shape = rock, .pose = {.position = {.y = std::numeric_limits<float>::quiet_NaN()}}}); }, "a pose or a velocity that is not finite");
    const WaterObstacleHandle handle = simulation.add_obstacle({.shape = rock});
    refused([&] { simulation.move_obstacle(handle, {.position = {.x = std::numeric_limits<float>::infinity()}}); }, "a pose or a velocity that is not finite");
    refused([&] { simulation.move_obstacle(handle, {}, Vector3{.x = std::numeric_limits<float>::infinity()}); }, "a pose or a velocity that is not finite");
    refused([&] { simulation.move_obstacle(WaterObstacleHandle{}, {}); }, "the simulation has no such obstacle");

    // Water far too deep for its cells: the step is refused, naming the remedy; the simulation goes on once it is gone.
    const std::unique_ptr<Water> water = simulation.create_water(basin());
    water->fill({.level = 1.0F});
    simulation.step(STEP);
    std::unique_ptr<Water> abyss = simulation.create_water(basin());
    abyss->fill({.level = 1.0e6F});
    refused([&] { simulation.step(STEP); }, "CFL");
    abyss.reset();
    simulation.step(STEP);
    EXPECT_NEAR(water->statistics().volume, 32.0 * 8.0 - 1.0, 0.01) << "(a square meter of the corner is under the rock)";
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         WaterSimulationTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& parameter) { return std::format("Device{}", parameter.param); });
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(WaterSimulationTest);

/// A device with a graphics queue only.
class WaterGraphicsQueueTest : public WaterSimulationTest
{
protected:
    [[nodiscard]] auto device_description() const -> gfx::DeviceDescription override
    {
        static constexpr std::array QUEUES{gfx::QueueRequest{.type = gfx::QueueType::GRAPHICS, .count = 1, .priority = 1.0F}};
        return {.queues = QUEUES, .debug_name = "graphics only"};
    }
};

TEST_P(WaterGraphicsQueueTest, WatersStepOnAGraphicsQueueWithoutAComputeOne)
{
    WaterSimulation simulation{*m_device};
    const std::unique_ptr<Water> water = simulation.create_water(basin());
    water->fill({.area = before(16.0F), .level = 1.0F});
    run_steps(simulation, 10);
    EXPECT_NEAR(water->statistics().volume, 16.0 * 8.0, 0.01);
    EXPECT_GT(water->statistics().maximum_speed, 0.5F);
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         WaterGraphicsQueueTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& parameter) { return std::format("Device{}", parameter.param); });
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(WaterGraphicsQueueTest);

} // namespace
