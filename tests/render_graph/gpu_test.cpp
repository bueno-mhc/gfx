// GPU tests of the render graph's execution, on every GPU of the machine with the validation layers and their
// synchronization validation (any message fails the test): a frame of host, asynchronous transfer, asynchronous compute,
// compute, mip chain, raster, culled and transfer passes with a history buffer is executed for several frames in flight and
// read back, then compared byte for byte with the same arithmetic done on the CPU — for every combination of the compiler's
// switches, on the calling thread and on a job scheduler, paced by the application or not. Other tests: undeclared accesses,
// pass timings, frames alternating between cached plans, reference extents and render scales changing between frames.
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

TEST_P(RenderGraphGpuTest, HostWritesNothingReadsHaveNoMemory)
{
    // A host pass writing an upload no GPU pass reads (a frame where nothing uses what it prepares): the buffer gets no memory and its
    // mapping is empty; one a pass reads is mapped.
    make_readbacks(1);
    RenderGraph graph{*m_device};
    graph.begin_frame(m_timeline->begin_frame());
    const GraphBuffer target = graph.import_buffer({.buffer = m_readbacks[0]->handle(),
                                                    .size = READBACK_BYTES,
                                                    .usage = BufferUsage::TRANSFER_DESTINATION,
                                                    .initial_state = ResourceState::UNDEFINED,
                                                    .final_state = ResourceState::HOST_READ,
                                                    .debug_name = "read back"});
    struct Uploads
    {
        GraphBuffer read{};
        GraphBuffer unread{};
    };
    std::size_t read_bytes = 0;
    std::size_t unread_bytes = 1;
    const Uploads& uploads = graph.add_host_pass<Uploads>(
        "uploads",
        [](PassBuilder& pass, Uploads& data)
        {
            data.read = pass.write(pass.create_buffer({.size = 256, .location = MemoryLocation::HOST_UPLOAD, .debug_name = "read upload"}),
                                   ResourceState::HOST_WRITE);
            data.unread = pass.write(pass.create_buffer({.size = 256, .location = MemoryLocation::HOST_UPLOAD, .debug_name = "unread upload"}),
                                     ResourceState::HOST_WRITE);
        },
        [&read_bytes, &unread_bytes](const Uploads& data, PassContext& context)
        {
            const std::span<std::byte> read = context.mapped_memory(data.read);
            std::ranges::fill(read, std::byte{0x5A});
            read_bytes = read.size();
            unread_bytes = context.mapped_memory(data.unread).size();
        });
    struct Copy
    {
        GraphBuffer source{};
        GraphBuffer target{};
    };
    graph.add_transfer_pass<Copy>(
        "copy",
        [&uploads, target](PassBuilder& pass, Copy& data)
        {
            data.source = uploads.read;
            pass.read(data.source, ResourceState::TRANSFER_SOURCE);
            data.target = pass.write(target, ResourceState::TRANSFER_DESTINATION);
        },
        [](const Copy& data, PassContext& context, TransferRecorder& recorder)
        {
            const std::array regions{BufferCopyRegion{.size = 256}};
            recorder.copy_buffer(context.buffer(data.source), context.buffer(data.target), regions);
        });
    graph.execute({.frame_signal = m_timeline->frame_signal()});
    graph.wait_idle();
    EXPECT_GE(read_bytes, 256U);
    EXPECT_EQ(unread_bytes, 0U);
    m_readbacks[0]->invalidate_mapped_range();
    EXPECT_EQ(m_readbacks[0]->mapped_memory()[255], std::byte{0x5A});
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

TEST_P(RenderGraphGpuTest, TheCompletedFrameFollowsTheGpuAndWaitsReachIt)
{
    // Before any frame nothing is complete; a frame waited for is complete and so are those before it (frames finish in order);
    // waiting for a frame not executed yet waits for the last one executed; after wait_idle() the last frame is complete.
    make_readbacks(FRAMES);
    RenderGraph graph{*m_device, {.frames_in_flight = 2}};
    EXPECT_EQ(graph.completed_frame(), 0U);
    graph.wait_for_frame(3);
    std::uint64_t last = 0;
    for (std::uint32_t index = 0; index < FRAMES; ++index)
    {
        last = m_timeline->begin_frame();
        graph.begin_frame(last);
        declare_frame(graph, *m_readbacks[index]);
        graph.execute({.frame_signal = m_timeline->frame_signal()});
        EXPECT_LE(graph.completed_frame(), last);
        if (index >= 2)
        {
            graph.wait_for_frame(last - 1);
            EXPECT_GE(graph.completed_frame(), last - 1) << "frame " << last - 1 << " was waited for";
        }
    }
    graph.wait_for_frame(last + 10);
    EXPECT_EQ(graph.completed_frame(), last) << "a wait past the frames executed waits for the last";
    graph.wait_idle();
    EXPECT_EQ(graph.completed_frame(), last);
}

TEST_P(RenderGraphGpuTest, FramesAlternatingBetweenTopologiesKeepEachPlanAndItsTransients)
{
    // Three topologies in an irregular order, twice: each compiled once; each frame in flight makes each plan's transients, again
    // when a larger plan remade a heap they were placed in, and no more once the heaps reached the largest plan's (the second
    // round makes none); the plans' transients share the frames in flight's heaps; every frame reads back what it cleared.
    constexpr std::array<std::uint32_t, 18> ORDER{0, 1, 0, 2, 1, 0, 0, 2, 2, 1, 0, 1, 2, 0, 2, 1, 1, 0};
    constexpr std::size_t FRAME_COUNT = 2 * ORDER.size();
    make_readbacks(static_cast<std::uint32_t>(FRAME_COUNT));
    std::vector<std::uint64_t> frames(FRAME_COUNT);
    RenderGraph graph{*m_device, {.frames_in_flight = 2, .debug_name = "alternating graph"}};
    std::uint64_t largest_heaps = 0;
    std::uint64_t first_round_builds = 0;
    for (std::size_t index = 0; index < FRAME_COUNT; ++index)
    {
        first_round_builds = index == ORDER.size() ? graph.statistics().slot_builds : first_round_builds;
        frames[index] = m_timeline->begin_frame();
        graph.begin_frame(frames[index]);
        declare_variant(graph, *m_readbacks[index], ORDER[index % ORDER.size()]);
        graph.execute({.frame_signal = m_timeline->frame_signal()});
        largest_heaps = std::max(largest_heaps, graph.statistics().heap_bytes);
    }
    graph.wait_idle();
    for (std::size_t index = 0; index < FRAME_COUNT; ++index)
    {
        Buffer& readback = *m_readbacks[index];
        readback.invalidate_mapped_range();
        for (std::uint32_t pass = 0; pass <= ORDER[index % ORDER.size()]; ++pass)
        {
            std::uint32_t word = 0;
            std::memcpy(&word, readback.mapped_memory().data() + std::size_t{pass} * 4, 4);
            EXPECT_EQ(word, variant_color(frames[index], pass)) << "frame " << index << " (topology " << ORDER[index % ORDER.size()] << ") pass " << pass;
        }
    }
    const RenderGraphStatistics statistics = graph.statistics();
    EXPECT_EQ(statistics.compilations, 3U);
    EXPECT_EQ(statistics.cache_hits, FRAME_COUNT - 3);
    EXPECT_GT(statistics.plan_switches, 16U);
    EXPECT_GE(first_round_builds, 6U) << "three plans, two frames in flight";
    EXPECT_EQ(statistics.slot_builds, first_round_builds) << "the second round found every plan's transients in every frame in flight";
    EXPECT_EQ(statistics.transient_memory_bytes, 2 * largest_heaps) << "each frame in flight's heaps are as large as the largest plan's, not their sum";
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
    EXPECT_EQ(statistics.compilations, 2U) << "a new reference extent recompiles; a render scale does not; the first extent again takes its cached plan";
    EXPECT_EQ(statistics.plan_switches, 1U);
    EXPECT_EQ(statistics.slot_builds, 4U) << "each frame in flight is built for a new plan on its own turn (no frame waits for another), and keeps "
                                             "the first plan's transients for its return";
}

INSTANTIATE_TEST_SUITE_P(Gpu, RenderGraphGpuTest, testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

} // namespace
