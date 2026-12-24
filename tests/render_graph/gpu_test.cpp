// GPU tests of the render graph's execution, on every GPU of the machine with the validation layers and their
// synchronization validation (any message fails the test): a frame of host, asynchronous transfer, asynchronous compute,
// compute, mip chain, raster, culled and transfer passes with a history buffer is executed for several frames in flight and
// read back, then compared byte for byte with the same arithmetic done on the CPU — for every combination of the compiler's
// switches, on the calling thread and on a job scheduler, paced by the application or not. Other tests: undeclared accesses,
// pass timings, reference extents and render scales changing between frames.
#include <gtest/gtest.h>

#include "gpu_test_frame.hpp"

namespace
{

using namespace gfx::tests::render_graph_gpu;

TEST_P(RenderGraphGpuTest, EverySwitchCombinationGivesTheCpusResults)
{
    for (const RenderGraphOptions& options : every_option_combination())
    {
        SCOPED_TRACE(describe(options));
        (void)run_frames(options, nullptr);
        if (HasFailure())
        {
            return;
        }
    }
}

TEST_P(RenderGraphGpuTest, ChunksRecordedByJobsGiveTheCpusResults)
{
    ThreadJobScheduler scheduler{4};
    std::uint32_t joined = 0;
    for (const RenderGraphOptions& options : {RenderGraphOptions{}, RenderGraphOptions{.split_barriers = true, .async_compute = AsyncQueuePolicy::ALWAYS},
                                              RenderGraphOptions{.split_barriers = true, .async_compute = AsyncQueuePolicy::NEVER}})
    {
        SCOPED_TRACE(describe(options));
        const RenderGraphStatistics statistics = run_frames(options, &scheduler);
        if (HasFailure())
        {
            return;
        }
        EXPECT_GT(statistics.command_buffers, statistics.batches) << "chunks were recorded apart";
        joined += statistics.joined_split_barriers;
    }
    EXPECT_GT(joined, 0U) << "some split barriers crossed a chunk boundary (they are then one barrier before their consumer)";
}

TEST_P(RenderGraphGpuTest, FramesInFlightWaitForTheFrameBeforeLastWithoutTheApplicationsPacing)
{
    // Twelve frames one after the other, no frame timeline of the application: each frame in flight reuses its command buffers,
    // transients and events only once the graph saw its previous frame finish.
    for (const RenderGraphOptions& options : {RenderGraphOptions{}, RenderGraphOptions{.split_barriers = true, .async_compute = AsyncQueuePolicy::ALWAYS,
                                                                                       .async_transfer = AsyncQueuePolicy::ALWAYS}})
    {
        SCOPED_TRACE(describe(options));
        (void)run_frames(options, nullptr, false, 12);
        if (HasFailure())
        {
            return;
        }
    }
}

TEST_P(RenderGraphGpuTest, PassesUsingWhatTheyDidNotDeclareAreRefused)
{
    make_readbacks(1);
    RenderGraph graph{*m_device};
    graph.begin_frame(m_timeline->begin_frame());
    const GraphBuffer target = graph.import_buffer({.buffer = m_readbacks[0]->handle(),
                                                    .size = READBACK_BYTES,
                                                    .usage = BufferUsage::TRANSFER_DESTINATION,
                                                    .initial_state = ResourceState::UNDEFINED,
                                                    .final_state = ResourceState::HOST_READ,
                                                    .debug_name = "read back"});
    struct Fill
    {
        GraphBuffer words{};
    };
    const Fill& fill = graph.add_compute_pass<Fill>(
        "fill",
        [](PassBuilder& pass, Fill& data)
        {
            data.words = pass.write(pass.create_buffer({.size = 256, .debug_name = "words"}), ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
        },
        [](const Fill&, PassContext&, ComputeRecorder&) {});
    struct Copy
    {
        GraphBuffer words{};
        GraphBuffer target{};
    };
    graph.add_transfer_pass<Copy>(
        "copy",
        [&fill, target](PassBuilder& pass, Copy& data)
        {
            data = {.words = fill.words, .target = target};
            (void)pass.write(data.target, ResourceState::TRANSFER_DESTINATION);
        },
        [](const Copy& data, PassContext& context, TransferRecorder& recorder)
        {
            // Reads 'words' without declaring the read.
            const std::array regions{BufferCopyRegion{.size = 256}};
            recorder.copy_buffer(context.buffer(data.words), context.buffer(data.target), regions);
        });
    try
    {
        graph.execute({.frame_signal = m_timeline->frame_signal()});
        FAIL() << "the undeclared access was accepted";
    }
    catch (const RenderGraphError& error)
    {
        EXPECT_TRUE(error.has(RenderGraphProblem::UNDECLARED_ACCESS)) << error.what();
        EXPECT_TRUE(std::string_view{error.what()}.find("pass 'copy' uses 'words', which its setup did not declare") != std::string_view::npos)
            << error.what();
    }

    // Nothing was submitted: the frame's signal is the application's to give.
    m_timeline->timeline().signal(m_timeline->current_frame());
}

TEST_P(RenderGraphGpuTest, TimingsNameEveryPassOnceItsFrameIsRead)
{
    make_readbacks(FRAMES);
    RenderGraph graph{*m_device, {.frames_in_flight = 2}};
    for (std::uint32_t index = 0; index < FRAMES; ++index)
    {
        graph.begin_frame(m_timeline->begin_frame());
        declare_frame(graph, *m_readbacks[index]);
        graph.execute({.frame_signal = m_timeline->frame_signal()});
    }
    graph.wait_idle();
    const std::span<const PassTiming> timings = graph.pass_timings();
    ASSERT_FALSE(timings.empty());
    const auto named = [&timings](std::string_view name)
    {
        return std::ranges::any_of(timings, [name](const PassTiming& timing) { return timing.name == name && timing.milliseconds >= 0.0; });
    };
    EXPECT_TRUE(named("combine"));
    EXPECT_TRUE(named("downsample 2"));
    EXPECT_TRUE(named("read back"));
    EXPECT_FALSE(named("unused")) << "culled passes are not timed";
    EXPECT_EQ(graph.statistics().frames_executed, FRAMES);
    EXPECT_EQ(graph.statistics().slot_builds, 3U) << "the first frame reads no history: its plan differs; then one build per frame in flight";
    EXPECT_GT(graph.statistics().transient_memory_bytes, 0U);
    EXPECT_GT(graph.statistics().history_memory_bytes, 0U);
}

TEST_P(RenderGraphGpuTest, ResizesAndRenderScalesKeepTheResultsAndRebuildEachFrameInFlightOnItsTurn)
{
    // Frames 0-2 at 64 x 48, 3-5 at 40 x 30, 6-8 at 64 x 48 again, 9-11 at 64 x 48 rendered at half scale.
    constexpr std::uint32_t RESIZE_FRAMES = 12;
    struct Step
    {
        Extent reference{};
        float scale = 1.0F;
    };
    const auto step_of = [](std::uint32_t index) -> Step
    {
        const Extent large{.width = 64, .height = 48, .depth = 1};
        if (index < 3)
        {
            return {.reference = large, .scale = 1.0F};
        }
        if (index < 6)
        {
            return {.reference = {.width = 40, .height = 30, .depth = 1}, .scale = 1.0F};
        }
        return {.reference = large, .scale = index < 9 ? 1.0F : 0.5F};
    };

    make_readbacks(RESIZE_FRAMES);
    std::vector<Rectangle> areas(RESIZE_FRAMES);
    std::vector<Extent> copied(RESIZE_FRAMES);
    RenderGraph graph{*m_device, {.frames_in_flight = 2}};
    for (std::uint32_t index = 0; index < RESIZE_FRAMES; ++index)
    {
        const Step step = step_of(index);
        graph.begin_frame(m_timeline->begin_frame());
        graph.set_reference_extent(step.reference);
        graph.set_render_scale(step.scale);
        Buffer& readback = *m_readbacks[index];
        const GraphBuffer target = graph.import_buffer({.buffer = readback.handle(),
                                                        .size = readback.size(),
                                                        .usage = readback.usage(),
                                                        .initial_state = ResourceState::UNDEFINED,
                                                        .final_state = ResourceState::HOST_READ,
                                                        .debug_name = "read back"});

        // A texture of the reference extent cleared over the render area (a scale of it).
        struct Fill
        {
            GraphTexture image{};
        };
        const float red = static_cast<float>(index * 20) / 255.0F;
        const Fill& filled = graph.add_raster_pass<Fill>(
            "fill",
            [red](PassBuilder& pass, Fill& data)
            {
                data.image = pass.create_texture({.format = Format::R8G8B8A8_UNORM, .size = TextureSize::relative(1.0F), .debug_name = "scaled"});
                data.image = pass.color_attachment(data.image, 0, Load::clear({red, 64.0F / 255.0F, 191.0F / 255.0F, 1.0F}));
            },
            [&areas, index](const Fill&, PassContext& context, RenderingCommands&) { areas[index] = context.render_area(); });

        // The rendered part read back.
        struct Copy
        {
            GraphTexture image{};
            GraphBuffer target{};
        };
        graph.add_transfer_pass<Copy>(
            "copy",
            [&filled, target](PassBuilder& pass, Copy& data)
            {
                data = {.image = filled.image, .target = target};
                pass.read(data.image, ResourceState::TRANSFER_SOURCE);
                data.target = pass.write(data.target, ResourceState::TRANSFER_DESTINATION);
            },
            [&copied, index](const Copy& data, PassContext& context, TransferRecorder& recorder)
            {
                const Extent extent = context.scaled_extent(data.image);
                copied[index] = extent;
                const std::array region{BufferImageCopyRegion{.image_extent = extent}};
                recorder.copy_image_to_buffer(context.image(data.image), ImageLayout::TRANSFER_SOURCE, context.buffer(data.target), region);
            });
        graph.execute({.frame_signal = m_timeline->frame_signal()});
    }
    graph.wait_idle();

    for (std::uint32_t index = 0; index < RESIZE_FRAMES; ++index)
    {
        SCOPED_TRACE(std::format("frame {}", index));
        const Step step = step_of(index);
        const std::uint32_t width = static_cast<std::uint32_t>(std::ceil(static_cast<float>(step.reference.width) * step.scale));
        const std::uint32_t height = static_cast<std::uint32_t>(std::ceil(static_cast<float>(step.reference.height) * step.scale));
        EXPECT_EQ(areas[index].x, 0);
        EXPECT_EQ(areas[index].y, 0);
        EXPECT_EQ(areas[index].width, width);
        EXPECT_EQ(areas[index].height, height);
        EXPECT_EQ(copied[index].width, width);
        EXPECT_EQ(copied[index].height, height);

        Buffer& readback = *m_readbacks[index];
        readback.invalidate_mapped_range();
        const std::span<const std::byte> memory = readback.mapped_memory();
        const std::array<std::uint8_t, 4> expected{static_cast<std::uint8_t>(index * 20), 64, 191, 255};
        std::optional<std::uint32_t> first_wrong{};
        for (std::uint32_t pixel = 0; pixel < width * height && !first_wrong; ++pixel)
        {
            for (std::uint32_t channel = 0; channel < 4; ++channel)
            {
                if (std::to_integer<std::uint8_t>(memory[std::size_t{pixel} * 4 + channel]) != expected[channel])
                {
                    first_wrong = pixel;
                }
            }
        }
        EXPECT_FALSE(first_wrong.has_value()) << "pixel " << first_wrong.value_or(0) << " of " << width << " x " << height;
    }
    const RenderGraphStatistics statistics = graph.statistics();
    EXPECT_EQ(statistics.compilations, 3U) << "a new reference extent recompiles; a render scale does not";
    EXPECT_EQ(statistics.slot_builds, 6U) << "each frame in flight is rebuilt for a new plan on its own turn: no frame waits for another";
}

INSTANTIATE_TEST_SUITE_P(Gpu, RenderGraphGpuTest, testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

} // namespace
