#pragma once
// The render graph GPU tests' frame (gpu_test.cpp, allocation_test.cpp): host, asynchronous transfer, asynchronous compute,
// compute, mip chain, culled, raster and transfer passes with a history buffer, read back into a buffer per frame, and the
// same arithmetic on the CPU; a fixture with a device on each GPU (validation layers with synchronization validation) and the
// test pipelines. Include after gtest.
#include "vulkan_test.hpp"

import gfx.core.jobs;
import gfx.render_graph;
import gfx.tests.render_graph_shaders;

namespace gfx::tests::render_graph_gpu
{

using namespace gfx;
using namespace gfx::render_graph;
namespace shaders = gfx::tests::render_graph_shaders;

constexpr std::uint32_t WIDTH = 64;
constexpr std::uint32_t HEIGHT = 48;
constexpr std::uint32_t WORDS = WIDTH * HEIGHT;
constexpr std::uint32_t LEVELS = 3;
constexpr std::uint32_t FRAMES = 4;

/// Where the read-back pass copies each result.
constexpr std::uint64_t COMBINED_OFFSET = 0;
constexpr std::uint64_t COMBINED_BYTES = std::uint64_t{WORDS} * 4;
constexpr std::uint64_t LEVEL_TWO_OFFSET = COMBINED_OFFSET + COMBINED_BYTES;
constexpr std::uint64_t LEVEL_TWO_BYTES = std::uint64_t{WIDTH >> 2} * (HEIGHT >> 2) * 4;
constexpr std::uint64_t HISTORY_OFFSET = LEVEL_TWO_OFFSET + LEVEL_TWO_BYTES;
constexpr std::uint64_t DERIVED_OFFSET = HISTORY_OFFSET + std::uint64_t{WORDS} * 4;
constexpr std::uint64_t READBACK_BYTES = DERIVED_OFFSET + std::uint64_t{WORDS} * 4;

/// Push constants of words.comp.
struct WordsPush
{
    std::uint32_t mode{0};
    std::uint32_t source{0};
    std::uint32_t destination{0};
    std::uint32_t count{0};
    std::uint32_t parameter{0};
    std::uint32_t previous{0};
};

/// Push constants of image.comp.
struct ImagePush
{
    std::uint32_t mode{0};
    std::uint32_t source{0};
    std::uint32_t destination{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
};

/// Push constants of combine.frag.
struct CombinePush
{
    std::uint32_t first{0};
    std::uint32_t second{0};
    std::uint32_t offset{0};
};

/// The seed word @p index of frame @p frame (written by the host pass).
constexpr auto
seed(std::uint32_t index,
     std::uint64_t frame) noexcept -> std::uint32_t
{
    return ((index * 2654435761U) ^ (static_cast<std::uint32_t>(frame) * 40503U)) + index;
}

/// What a frame's read back must hold: the same arithmetic as the shaders.
struct Expected
{
    std::vector<std::uint8_t> combined;  // WIDTH x HEIGHT RGBA
    std::vector<std::uint8_t> level_two; // (WIDTH / 4) x (HEIGHT / 4) RGBA
    std::vector<std::uint32_t> history;
    std::vector<std::uint32_t> derived;
};

/// The CPU's results of frame @p frame given last frame's history (empty: not valid).
inline auto
expected_frame(std::uint64_t frame,
               const std::vector<std::uint32_t>& previous_history) -> Expected
{
    Expected expected{};
    expected.derived.resize(WORDS);
    expected.history.resize(WORDS);
    for (std::uint32_t index = 0; index < WORDS; ++index)
    {
        expected.derived[index] = seed(index, frame) * 3U + static_cast<std::uint32_t>(frame);
        const std::uint32_t previous = previous_history.empty() ? 0U : previous_history[index];
        expected.history[index] = previous * 5U + expected.derived[index] + 1U;
    }

    // The mip chain of the image made from the derived words.
    std::array<std::vector<std::uint8_t>, LEVELS> levels{};
    levels[0].resize(std::size_t{WORDS} * 4);
    for (std::uint32_t index = 0; index < WORDS; ++index)
    {
        for (std::uint32_t byte = 0; byte < 4; ++byte)
        {
            levels[0][std::size_t{index} * 4 + byte] = static_cast<std::uint8_t>(expected.derived[index] >> (8 * byte));
        }
    }
    for (std::uint32_t level = 1; level < LEVELS; ++level)
    {
        const std::uint32_t width = WIDTH >> level;
        const std::uint32_t height = HEIGHT >> level;
        const std::uint32_t above = WIDTH >> (level - 1);
        levels[level].resize(std::size_t{width} * height * 4);
        for (std::uint32_t y = 0; y < height; ++y)
        {
            for (std::uint32_t x = 0; x < width; ++x)
            {
                for (std::uint32_t byte = 0; byte < 4; ++byte)
                {
                    std::uint32_t sum = 0;
                    for (std::uint32_t dy = 0; dy < 2; ++dy)
                    {
                        for (std::uint32_t dx = 0; dx < 2; ++dx)
                        {
                            sum += levels[level - 1][((std::size_t{2 * y + dy} * above) + 2 * x + dx) * 4 + byte];
                        }
                    }
                    levels[level][((std::size_t{y} * width) + x) * 4 + byte] = static_cast<std::uint8_t>(sum / 4);
                }
            }
        }
    }
    expected.level_two = levels[2];

    // The raster pass: level 0 + level 1 at half the coordinates + the frame, per byte.
    expected.combined.resize(std::size_t{WORDS} * 4);
    for (std::uint32_t y = 0; y < HEIGHT; ++y)
    {
        for (std::uint32_t x = 0; x < WIDTH; ++x)
        {
            for (std::uint32_t byte = 0; byte < 4; ++byte)
            {
                const std::uint32_t a = levels[0][((std::size_t{y} * WIDTH) + x) * 4 + byte];
                const std::uint32_t b = levels[1][((std::size_t{y / 2} * (WIDTH / 2)) + x / 2) * 4 + byte];
                expected.combined[((std::size_t{y} * WIDTH) + x) * 4 + byte] = static_cast<std::uint8_t>(a + b + static_cast<std::uint32_t>(frame));
            }
        }
    }
    return expected;
}

/// A description of the switches for messages.
inline auto
describe(const RenderGraphOptions& options) -> std::string
{
    return std::format("culling {}, reordering {}, aliasing {}, split barriers {}, concurrent sharing {}, async compute {}, "
                       "async transfer {}",
                       options.culling, options.reordering, options.aliasing, options.split_barriers, options.concurrent_sharing,
                       options.async_compute, options.async_transfer);
}

/// Every combination of the switches.
inline auto
every_option_combination() -> std::vector<RenderGraphOptions>
{
    std::vector<RenderGraphOptions> combinations;
    for (std::uint32_t bits = 0; bits < 32; ++bits)
    {
        for (const AsyncQueuePolicy compute : {AsyncQueuePolicy::NEVER, AsyncQueuePolicy::ALWAYS})
        {
            for (const AsyncQueuePolicy transfer : {AsyncQueuePolicy::NEVER, AsyncQueuePolicy::ALWAYS})
            {
                combinations.push_back({.culling = (bits & 1U) != 0,
                                        .reordering = (bits & 2U) != 0,
                                        .aliasing = (bits & 4U) != 0,
                                        .split_barriers = (bits & 8U) != 0,
                                        .concurrent_sharing = (bits & 16U) != 0,
                                        .async_compute = compute,
                                        .async_transfer = transfer});
            }
        }
    }
    combinations.push_back(RenderGraphOptions{}); // the defaults (AUTOMATIC queues)
    return combinations;
}

/// A device on each GPU of the machine, the test pipelines and read-back buffers.
class RenderGraphGpuTest : public VulkanDeviceTest,
                           public testing::WithParamInterface<std::size_t>
{
protected:
    [[nodiscard]] auto physical_device() -> PhysicalDevice& override
    {
        return m_instance->physical_device(GetParam());
    }

    [[nodiscard]] auto validation_features() const -> ValidationFeature override
    {
        return ValidationFeature::SYNCHRONIZATION;
    }

    void SetUp() override
    {
        VulkanDeviceTest::SetUp();
        if (IsSkipped() || HasFatalFailure())
        {
            return;
        }
        m_words_shader = m_device->create_shader_module(shaders::words_comp);
        m_image_shader = m_device->create_shader_module(shaders::image_comp);
        m_vertex_shader = m_device->create_shader_module(shaders::combine_vert);
        m_fragment_shader = m_device->create_shader_module(shaders::combine_frag);
        m_words = m_device->create_compute_pipeline({.shader = m_words_shader->handle(), .debug_name = "words"});
        m_image = m_device->create_compute_pipeline({.shader = m_image_shader->handle(), .debug_name = "image"});
        const std::array formats{Format::R8G8B8A8_UNORM};
        m_combine = m_device->create_graphics_pipeline({.vertex_shader = m_vertex_shader->handle(),
                                                        .fragment_shader = m_fragment_shader->handle(),
                                                        .color_formats = formats,
                                                        .state = {.rasterization = {.cull_mode = CullMode::NONE}}});
        m_timeline = std::make_unique<FrameTimeline>(*m_device, 2);
    }

    void release_device_objects() override
    {
        m_readbacks.clear();
        m_timeline.reset();
        m_combine.reset();
        m_image.reset();
        m_words.reset();
        m_fragment_shader.reset();
        m_vertex_shader.reset();
        m_image_shader.reset();
        m_words_shader.reset();
    }

    /// A read-back buffer for each of @p frames frames.
    void make_readbacks(std::uint32_t frames)
    {
        m_readbacks.clear();
        for (std::uint32_t frame = 0; frame < frames; ++frame)
        {
            m_readbacks.push_back(m_device->create_buffer({.size = READBACK_BYTES,
                                                           .usage = BufferUsage::TRANSFER_DESTINATION,
                                                           .location = MemoryLocation::HOST_READBACK,
                                                           .bindless = false,
                                                           .debug_name = "read back"}));
        }
    }

    /// Declares the test frame on @p graph, its read back going to @p readback.
    void declare_frame(RenderGraph& graph,
                       Buffer& readback)
    {
        const std::uint64_t frame = graph.frame();
        const GraphBuffer target = graph.import_buffer({.buffer = readback.handle(),
                                                        .size = readback.size(),
                                                        .usage = readback.usage(),
                                                        .initial_state = ResourceState::UNDEFINED,
                                                        .final_state = ResourceState::HOST_READ,
                                                        .debug_name = "read back"});
        const History<GraphBuffer> history = graph.history_buffer("history", {.size = std::uint64_t{WORDS} * 4, .debug_name = "history"});

        // Host: the seed words into a host-visible transient.
        struct Seed
        {
            GraphBuffer upload{};
        };
        const Seed& seeded = graph.add_host_pass<Seed>(
            "seed",
            [](PassBuilder& pass, Seed& data)
            {
                data.upload = pass.create_buffer({.size = std::uint64_t{WORDS} * 4, .location = MemoryLocation::HOST_UPLOAD, .debug_name = "upload"});
                data.upload = pass.write(data.upload, ResourceState::HOST_WRITE);
            },
            [frame](const Seed& data, PassContext& context)
            {
                const std::span<std::byte> memory = context.mapped_memory(data.upload);
                for (std::uint32_t index = 0; index < WORDS; ++index)
                {
                    const std::uint32_t word = seed(index, frame);
                    std::memcpy(memory.data() + std::size_t{index} * 4, &word, 4);
                }
            });

        // Asynchronous transfer: to device memory.
        struct Copy
        {
            GraphBuffer source{};
            GraphBuffer destination{};
        };
        const Copy& uploaded = graph.add_async_transfer_pass<Copy>(
            "upload",
            [&seeded](PassBuilder& pass, Copy& data)
            {
                data.source = seeded.upload;
                pass.read(data.source, ResourceState::TRANSFER_SOURCE);
                data.destination = pass.write(pass.create_buffer({.size = std::uint64_t{WORDS} * 4, .debug_name = "words"}),
                                              ResourceState::TRANSFER_DESTINATION);
            },
            [](const Copy& data, PassContext& context, TransferRecorder& recorder)
            {
                const std::array regions{BufferCopyRegion{.size = std::uint64_t{WORDS} * 4}};
                recorder.copy_buffer(context.buffer(data.source), context.buffer(data.destination), regions);
            });

        // Asynchronous compute: the derived words.
        struct Words
        {
            GraphBuffer source{};
            GraphBuffer previous{};
            GraphBuffer destination{};
        };
        const Words& derived = graph.add_async_compute_pass<Words>(
            "derive",
            [&uploaded](PassBuilder& pass, Words& data)
            {
                data.source = uploaded.destination;
                pass.read(data.source, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                data.destination = pass.write(pass.create_buffer({.size = std::uint64_t{WORDS} * 4,
                                                                  // Longer than a string's inline buffer: declarations must not copy names.
                                                                  .debug_name = "derived words, named longer than a string's inline buffer"}),
                                              ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
            },
            [this, frame](const Words& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(m_words->handle());
                recorder.push_constants(WordsPush{.mode = 0,
                                                  .source = context.storage_index(data.source).value(),
                                                  .destination = context.storage_index(data.destination).value(),
                                                  .count = WORDS,
                                                  .parameter = static_cast<std::uint32_t>(frame)});
                recorder.dispatch((WORDS + 63) / 64);
            });

        // Compute: the history (last frame's, when valid).
        const Words& histories = graph.add_compute_pass<Words>(
            "history",
            [&derived, &history](PassBuilder& pass, Words& data)
            {
                data.source = derived.destination;
                pass.read(data.source, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                if (history.previous_valid)
                {
                    data.previous = history.previous;
                    pass.read(data.previous, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                data.destination = pass.write(history.current, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
            },
            [this](const Words& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(m_words->handle());
                recorder.push_constants(WordsPush{.mode = 1,
                                                  .source = context.storage_index(data.source).value(),
                                                  .destination = context.storage_index(data.destination).value(),
                                                  .count = WORDS,
                                                  .parameter = data.previous.is_valid() ? 1U : 0U,
                                                  .previous = data.previous.is_valid() ? context.storage_index(data.previous).value() : 0U});
                recorder.dispatch((WORDS + 63) / 64);
            });

        // Compute: the image and its mip chain.
        struct Image
        {
            GraphBuffer source{};
            GraphTexture image{};
            std::uint32_t level{0};
        };
        const Image& made = graph.add_compute_pass<Image>(
            "image",
            [&derived](PassBuilder& pass, Image& data)
            {
                data.source = derived.destination;
                pass.read(data.source, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                data.image = pass.create_texture({.format = Format::R8G8B8A8_UNORM,
                                                  .size = TextureSize::absolute({.width = WIDTH, .height = HEIGHT, .depth = 1}),
                                                  .mip_level_count = LEVELS,
                                                  .debug_name = "image"});
                data.image = pass.write(data.image, ResourceState::COMPUTE_SHADER_STORAGE_WRITE, TextureRange::mip(0));
            },
            [this](const Image& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(m_image->handle());
                recorder.push_constants(ImagePush{.mode = 0,
                                                  .source = context.storage_index(data.source).value(),
                                                  .destination = context.storage_index(data.image, 0).value(),
                                                  .width = WIDTH,
                                                  .height = HEIGHT});
                recorder.dispatch((WIDTH + 7) / 8, (HEIGHT + 7) / 8);
            });
        GraphTexture chain = made.image;
        for (std::uint32_t level = 1; level < LEVELS; ++level)
        {
            const Image& downsampled = graph.add_compute_pass<Image>(
                level == 1 ? "downsample 1" : "downsample 2",
                [chain, level](PassBuilder& pass, Image& data)
                {
                    data.level = level;
                    pass.read(chain, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::mip(level - 1));
                    data.image = pass.write(chain, ResourceState::COMPUTE_SHADER_STORAGE_WRITE, TextureRange::mip(level));
                },
                [this](const Image& data, PassContext& context, ComputeRecorder& recorder)
                {
                    const std::uint32_t width = WIDTH >> data.level;
                    const std::uint32_t height = HEIGHT >> data.level;
                    recorder.bind_pipeline(m_image->handle());
                    recorder.push_constants(ImagePush{.mode = 1,
                                                      .source = context.sampled_index(data.image, TextureRange::mip(data.level - 1)).value(),
                                                      .destination = context.storage_index(data.image, data.level).value(),
                                                      .width = width,
                                                      .height = height});
                    recorder.dispatch((width + 7) / 8, (height + 7) / 8);
                });
            chain = downsampled.image;
        }

        // A pass nobody reads: culled when culling is on (the results are the same either way).
        graph.add_compute_pass<Words>(
            "unused",
            [](PassBuilder& pass, Words& data)
            {
                data.destination = pass.write(pass.create_buffer({.size = 4096, .debug_name = "unused"}), ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
            },
            [this](const Words& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(m_words->handle());
                recorder.push_constants(WordsPush{.mode = 2, .destination = context.storage_index(data.destination).value(), .count = 1024, .parameter = 7});
                recorder.dispatch(16);
            });

        // Raster: level 0 + level 1 + the frame.
        struct Combine
        {
            GraphTexture chain{};
            GraphTexture combined{};
        };
        const Combine& combined = graph.add_raster_pass<Combine>(
            "combine",
            [chain](PassBuilder& pass, Combine& data)
            {
                data.chain = chain;
                pass.read(data.chain, ResourceState::FRAGMENT_SHADER_SAMPLED_READ, TextureRange::mips(0, 2));
                data.combined = pass.create_texture({.format = Format::R8G8B8A8_UNORM,
                                                     .size = TextureSize::absolute({.width = WIDTH, .height = HEIGHT, .depth = 1}),
                                                     .debug_name = "combined"});
                data.combined = pass.color_attachment(data.combined, 0, Load::clear({0.0F, 0.0F, 0.0F, 0.0F}));
            },
            [this, frame](const Combine& data, PassContext& context, RenderingCommands& commands)
            {
                commands.bind_pipeline(m_combine->handle());
                commands.push_constants(CombinePush{.first = context.sampled_index(data.chain, TextureRange::mip(0)).value(),
                                                    .second = context.sampled_index(data.chain, TextureRange::mip(1)).value(),
                                                    .offset = static_cast<std::uint32_t>(frame) & 255U});
                commands.draw({.vertex_count = 3});
            });

        // Transfer: everything into the read-back buffer.
        struct Readback
        {
            GraphTexture combined{};
            GraphTexture chain{};
            GraphBuffer history{};
            GraphBuffer derived{};
            GraphBuffer target{};
        };
        graph.add_transfer_pass<Readback>(
            "read back",
            [&](PassBuilder& pass, Readback& data)
            {
                data = {.combined = combined.combined, .chain = chain, .history = histories.destination, .derived = derived.destination, .target = target};
                pass.read(data.combined, ResourceState::TRANSFER_SOURCE);
                pass.read(data.chain, ResourceState::TRANSFER_SOURCE, TextureRange::mip(2));
                pass.read(data.history, ResourceState::TRANSFER_SOURCE);
                pass.read(data.derived, ResourceState::TRANSFER_SOURCE);
                (void)pass.write(data.target, ResourceState::TRANSFER_DESTINATION);
            },
            [](const Readback& data, PassContext& context, TransferRecorder& recorder)
            {
                const std::array combined_region{BufferImageCopyRegion{.buffer_offset = COMBINED_OFFSET,
                                                                       .image_subresource = {.mip_level = 0},
                                                                       .image_extent = {.width = WIDTH, .height = HEIGHT, .depth = 1}}};
                recorder.copy_image_to_buffer(context.image(data.combined), ImageLayout::TRANSFER_SOURCE, context.buffer(data.target),
                                              combined_region);
                const std::array level_region{BufferImageCopyRegion{.buffer_offset = LEVEL_TWO_OFFSET,
                                                                    .image_subresource = {.mip_level = 2},
                                                                    .image_extent = {.width = WIDTH >> 2, .height = HEIGHT >> 2, .depth = 1}}};
                recorder.copy_image_to_buffer(context.image(data.chain), ImageLayout::TRANSFER_SOURCE, context.buffer(data.target), level_region);
                const std::array history_region{BufferCopyRegion{.destination_offset = HISTORY_OFFSET, .size = std::uint64_t{WORDS} * 4}};
                recorder.copy_buffer(context.buffer(data.history), context.buffer(data.target), history_region);
                const std::array derived_region{BufferCopyRegion{.destination_offset = DERIVED_OFFSET, .size = std::uint64_t{WORDS} * 4}};
                recorder.copy_buffer(context.buffer(data.derived), context.buffer(data.target), derived_region);
            });
    }

    /// Runs @p frames frames with @p options (and @p scheduler) and checks every read back against the CPU. Paced, each
    /// frame first waits for the application's frame timeline (as applications do); not paced, frames follow each other at
    /// once and only the graph keeps a frame in flight from reusing what a running frame uses.
    /// @return The graph's statistics after the frames.
    auto run_frames(const RenderGraphOptions& options,
                    JobScheduler* scheduler,
                    bool paced = true,
                    std::uint32_t frames = FRAMES) -> RenderGraphStatistics
    {
        make_readbacks(frames);
        RenderGraph graph{*m_device, {.frames_in_flight = 2, .scheduler = scheduler, .options = options, .debug_name = "test graph"}};
        for (std::uint32_t index = 0; index < frames; ++index)
        {
            const std::uint64_t frame = paced ? m_timeline->begin_frame() : m_first_frame + index;
            graph.begin_frame(frame);
            declare_frame(graph, *m_readbacks[index]);
            graph.execute(paced ? GraphExecution{.frame_signal = m_timeline->frame_signal()} : GraphExecution{});
        }
        graph.wait_idle();
        const RenderGraphStatistics statistics = graph.statistics();

        // Every frame's results, against the CPU's.
        std::vector<std::uint32_t> history{};
        for (std::uint32_t index = 0; index < frames; ++index)
        {
            const std::uint64_t frame = m_first_frame + index;
            const Expected expected = expected_frame(frame, history);
            history = expected.history;
            Buffer& readback = *m_readbacks[index];
            readback.invalidate_mapped_range();
            const std::span<const std::byte> memory = readback.mapped_memory();
            const auto bytes = [&memory](std::uint64_t offset, std::uint64_t size)
            {
                return std::span{reinterpret_cast<const std::uint8_t*>(memory.data()) + offset, static_cast<std::size_t>(size)};
            };
            const auto words = [&memory](std::uint64_t offset)
            {
                std::vector<std::uint32_t> values(WORDS);
                std::memcpy(values.data(), memory.data() + offset, std::size_t{WORDS} * 4);
                return values;
            };
            const bool derived_equal = std::ranges::equal(words(DERIVED_OFFSET), expected.derived);
            const bool history_equal = std::ranges::equal(words(HISTORY_OFFSET), expected.history);
            const bool level_equal = std::ranges::equal(bytes(LEVEL_TWO_OFFSET, LEVEL_TWO_BYTES), expected.level_two);
            const bool combined_equal = std::ranges::equal(bytes(COMBINED_OFFSET, COMBINED_BYTES), expected.combined);
            EXPECT_TRUE(derived_equal) << "derived words, frame " << frame << ", " << describe(options);
            EXPECT_TRUE(history_equal) << "history, frame " << frame << ", " << describe(options);
            EXPECT_TRUE(level_equal) << "mip level 2, frame " << frame << ", " << describe(options);
            EXPECT_TRUE(combined_equal) << "raster pass, frame " << frame << ", " << describe(options);
            if (!derived_equal || !history_equal || !level_equal || !combined_equal)
            {
                break;
            }
        }
        m_first_frame += frames;
        return statistics;
    }

    /// The color pass @p pass of a frame of another topology clears its texture to in frame @p frame (RGBA8, packed).
    [[nodiscard]] static constexpr auto variant_color(std::uint64_t frame,
                                                      std::uint32_t pass) noexcept -> std::uint32_t
    {
        const auto channel = [](std::uint64_t value) { return static_cast<std::uint32_t>(value % 256U); };
        return channel(frame * 7U + pass * 31U) | channel(frame * 3U + 101U) << 8U | channel(pass * 57U + 13U) << 16U | 255U << 24U;
    }

    /// Declares a frame of topology @p variant (0, 1 or 2): variant + 1 transients, each of its own size (the size depends on the
    /// variant too), each cleared by its own pass to variant_color(frame, pass), then a texel of each read back into
    /// @p readback (word `pass`). Frames of different variants use different plans and transients.
    void declare_variant(RenderGraph& graph,
                         Buffer& readback,
                         std::uint32_t variant)
    {
        const std::uint64_t frame = graph.frame();
        const GraphBuffer target = graph.import_buffer({.buffer = readback.handle(),
                                                        .size = readback.size(),
                                                        .usage = readback.usage(),
                                                        .initial_state = ResourceState::UNDEFINED,
                                                        .final_state = ResourceState::HOST_READ,
                                                        .debug_name = "read back"});
        struct Clear
        {
            GraphTexture texture{};
        };
        std::array<GraphTexture, 3> textures{};
        for (std::uint32_t pass = 0; pass <= variant; ++pass)
        {
            const std::uint32_t side = 8U * (pass + 1U) + 4U * variant;
            const std::uint32_t color = variant_color(frame, pass);
            textures[pass] = graph.add_raster_pass<Clear>(
                                      "clear",
                                      [side, color](PassBuilder& builder, Clear& data)
                                      {
                                          const auto unit = [color](std::uint32_t shift) { return static_cast<float>((color >> shift) & 255U) / 255.0F; };
                                          data.texture = builder.create_texture(
                                              {.format = Format::R8G8B8A8_UNORM, .size = TextureSize::absolute(side, side), .debug_name = "cleared"});
                                          data.texture = builder.color_attachment(data.texture, 0, Load::clear({unit(0), unit(8), unit(16), unit(24)}));
                                      },
                                      [](const Clear&, PassContext&, RenderingCommands&) {})
                                 .texture;
        }
        struct Read
        {
            std::array<GraphTexture, 3> textures{};
            std::uint32_t count{0};
            GraphBuffer target{};
        };
        graph.add_transfer_pass<Read>(
            "read back",
            [&textures, variant, target](PassBuilder& builder, Read& data)
            {
                data.textures = textures;
                data.count = variant + 1;
                for (std::uint32_t pass = 0; pass < data.count; ++pass)
                {
                    builder.read(data.textures[pass], ResourceState::TRANSFER_SOURCE);
                }
                data.target = builder.write(target, ResourceState::TRANSFER_DESTINATION);
            },
            [](const Read& data, PassContext& context, TransferRecorder& recorder)
            {
                for (std::uint32_t pass = 0; pass < data.count; ++pass)
                {
                    const Extent extent = context.scaled_extent(data.textures[pass]);
                    // The texel at the texture's far corner: a texture of another size would not have it there.
                    const std::array region{BufferImageCopyRegion{.buffer_offset = std::uint64_t{pass} * 4,
                                                                  .image_offset = {.x = static_cast<std::int32_t>(extent.width - 1),
                                                                                   .y = static_cast<std::int32_t>(extent.height - 1)},
                                                                  .image_extent = {.width = 1, .height = 1, .depth = 1}}};
                    recorder.copy_image_to_buffer(context.image(data.textures[pass]), ImageLayout::TRANSFER_SOURCE, context.buffer(data.target),
                                                  region);
                }
            });
    }

    std::unique_ptr<ShaderModule> m_words_shader;
    std::unique_ptr<ShaderModule> m_image_shader;
    std::unique_ptr<ShaderModule> m_vertex_shader;
    std::unique_ptr<ShaderModule> m_fragment_shader;
    std::unique_ptr<ComputePipeline> m_words;
    std::unique_ptr<ComputePipeline> m_image;
    std::unique_ptr<GraphicsPipeline> m_combine;
    std::unique_ptr<FrameTimeline> m_timeline;
    std::vector<std::unique_ptr<Buffer>> m_readbacks;

    std::uint64_t m_first_frame{1};
};

} // namespace gfx::tests::render_graph_gpu
