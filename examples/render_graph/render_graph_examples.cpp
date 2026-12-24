// The render graph examples: seven pipelines declared as passes of one gfx::render_graph::RenderGraph (pixel-art 3D, toon,
// cinematic, retro, heat haze and dissolve, asynchronous compute particles, four views).
//
//   gfx_render_graph_examples [--backend sdl3|glfw] [--pipeline <name>] [--device <index>] [--frames <count>] [--cycle <frames>]
//                             [--validation]
//     A window showing one pipeline at a time: keys 1 to 7 choose it, Left and Right step through them, Escape closes.
//     --cycle steps to the next pipeline every <frames> frames (the CTest run uses it).
//
//   gfx_render_graph_examples --headless [--pipeline <name>|all] [--device <index>] [--frames <count>] [--size <width>x<height>]
//                             [--output <directory>] [--reference <directory>] [--plain | --split-barriers] [--validation]
//     No window: each pipeline runs <frames> frames (48) at <size> (480x270), its last frame is read back, written as
//     <output>/<name>.png and compared with <reference>/<name>.png (render-design.md A32: CIEDE2000 of blurred images, SSIM).
//     --plain turns the graph's optimizations off (no reordering, no aliasing, nothing on the asynchronous queues) and
//     --split-barriers turns split barriers on: the pictures must not change.
//     Exits with 1 when a validation layer reports an error or an image is beyond its tolerance, 77 when the device is missing.
//
// Images are functions of the frame number (the animation advances 1/60 s a frame, not by the clock), so a frame is the same
// picture on every run; the GPUs differ in their last bits (rasterization rules, transcendental functions), which the
// tolerances absorb.
import std;
import gfx;
import gfx.platform;
import gfx.platform.graphics;
import gfx.render_graph;
import render_graph_examples.scene;
import render_graph_examples.image;
import render_graph_examples.pipelines;

namespace
{

using namespace render_graph_examples;
using namespace gfx::render_graph;
using namespace std::chrono_literals;

constexpr std::uint32_t FRAMES_IN_FLIGHT = 2;
constexpr std::uint32_t EXIT_SKIPPED = 77;

/// How far a screenshot may be from its reference: the two GPUs of the machine differ by at most a CIEDE2000 99th percentile of
/// 0.6 and an SSIM of 0.9976 (rasterization rules, transcendental functions; render-design.md §E R3); a pass missing, a wrong
/// barrier or a shader change is far beyond it.
constexpr ImageTolerance SCREENSHOT_TOLERANCE{.p99_delta_e = 1.5, .mean_ssim = 0.99};

struct Options
{
    bool headless = false;
    std::vector<Pipeline> pipelines{};
    std::optional<std::size_t> device{};
    std::optional<std::uint32_t> frames{};
    std::optional<std::uint32_t> cycle{};
    gfx::Extent size{.width = 480, .height = 270, .depth = 1};
    std::optional<std::filesystem::path> output{};
    std::optional<std::filesystem::path> reference{};
    std::optional<gfx::platform::PlatformBackendKind> backend{};
    RenderGraphOptions graph{};
    bool validation = false;
};

auto
parse(std::span<char*> arguments) -> std::optional<Options>
{
    Options options;
    for (std::size_t index = 1; index < arguments.size(); ++index)
    {
        const std::string_view argument = arguments[index];
        const auto value = [&]() -> std::string_view
        {
            if (index + 1 >= arguments.size())
            {
                throw std::invalid_argument{std::format("{} needs a value", argument)};
            }
            return arguments[++index];
        };
        const auto number = [&](std::string_view text) -> std::uint32_t
        {
            std::uint32_t result = 0;
            if (std::from_chars(text.data(), text.data() + text.size(), result).ec != std::errc{})
            {
                throw std::invalid_argument{std::format("{} is not a number", text)};
            }
            return result;
        };
        if (argument == "--headless")
        {
            options.headless = true;
        }
        else if (argument == "--pipeline")
        {
            const std::string_view name = value();
            if (name == "all")
            {
                options.pipelines.assign(PIPELINES.begin(), PIPELINES.end());
            }
            else if (const std::optional<Pipeline> pipeline = find_pipeline(name))
            {
                options.pipelines.push_back(*pipeline);
            }
            else
            {
                throw std::invalid_argument{std::format("no pipeline is named '{}'", name)};
            }
        }
        else if (argument == "--device")
        {
            options.device = number(value());
        }
        else if (argument == "--frames")
        {
            options.frames = number(value());
        }
        else if (argument == "--cycle")
        {
            options.cycle = std::max(1U, number(value()));
        }
        else if (argument == "--size")
        {
            const std::string_view text = value();
            const std::size_t cross = text.find('x');
            if (cross == std::string_view::npos)
            {
                throw std::invalid_argument{"--size takes <width>x<height>"};
            }
            options.size = {.width = std::max(16U, number(text.substr(0, cross))), .height = std::max(16U, number(text.substr(cross + 1))), .depth = 1};
        }
        else if (argument == "--output")
        {
            options.output = std::filesystem::path{value()};
        }
        else if (argument == "--reference")
        {
            options.reference = std::filesystem::path{value()};
        }
        else if (argument == "--backend")
        {
            const std::string_view name = value();
            options.backend = name == "glfw" ? gfx::platform::PlatformBackendKind::GLFW : gfx::platform::PlatformBackendKind::SDL3;
        }
        else if (argument == "--plain")
        {
            options.graph = {.reordering = false, .aliasing = false, .async_compute = AsyncQueuePolicy::NEVER, .async_transfer = AsyncQueuePolicy::NEVER};
        }
        else if (argument == "--split-barriers")
        {
            options.graph.split_barriers = true;
        }
        else if (argument == "--validation")
        {
            options.validation = true;
        }
        else
        {
            std::println(std::cerr, "usage: gfx_render_graph_examples [--headless] [--pipeline <name>|all] [--device <index>] [--frames <count>] "
                                    "[--cycle <frames>] [--size <width>x<height>] [--output <directory>] [--reference <directory>] "
                                    "[--plain | --split-barriers] [--backend sdl3|glfw] [--validation]");
            std::println(std::cerr, "pipelines: pixel_art, toon, cinematic, retro, heat_haze, particles, multi_view");
            return std::nullopt;
        }
    }
    if (options.pipelines.empty())
    {
        if (options.headless)
        {
            options.pipelines.assign(PIPELINES.begin(), PIPELINES.end());
        }
        else
        {
            options.pipelines.push_back(Pipeline::CINEMATIC);
        }
    }
    return options;
}

/// Counts the errors the validation layers report (from any thread).
class ValidationErrors
{
public:
    void report(const gfx::DebugMessage& message)
    {
        std::println(std::cerr, "[{} {}] {}", message.severity, message.type, message.text);
        if (message.severity == gfx::DebugMessageSeverity::CRITICAL)
        {
            m_count.fetch_add(1, std::memory_order_relaxed);
        }
    }

    [[nodiscard]] auto count() const noexcept -> std::uint32_t
    {
        return m_count.load(std::memory_order_relaxed);
    }

private:
    std::atomic<std::uint32_t> m_count{0};
};

/// The instance, with the validation layers and their synchronization validation on request.
auto
make_instance(const Options& options,
              ValidationErrors& errors) -> std::unique_ptr<gfx::Instance>
{
    return gfx::create_instance(gfx::BackendKind::VULKAN,
                                {.application_name = "gfx render graph examples",
                                 .enable_validation = options.validation,
                                 .validation_features = options.validation ? gfx::ValidationFeature::SYNCHRONIZATION : gfx::ValidationFeature::NONE,
                                 .debug_message_severities = gfx::DebugMessageSeverity::WARNING | gfx::DebugMessageSeverity::CRITICAL,
                                 .debug_callback = [&errors](const gfx::DebugMessage& message) { errors.report(message); }});
}

constexpr std::array QUEUES{gfx::QueueRequest{.type = gfx::QueueType::GRAPHICS, .count = 1, .priority = 1.0F},
                            gfx::QueueRequest{.type = gfx::QueueType::COMPUTE, .count = 1, .priority = 1.0F},
                            gfx::QueueRequest{.type = gfx::QueueType::TRANSFER, .count = 1, .priority = 1.0F}};

// ------------------------------------------------------------------------------------------------------------ headless

/// Runs each pipeline without a window, reads its last frame back, writes it and compares it with its reference.
auto
run_headless(const Options& options) -> int
{
    ValidationErrors errors;
    const std::unique_ptr<gfx::Instance> instance = make_instance(options, errors);
    if (options.device && *options.device >= instance->physical_device_count())
    {
        std::println("there is no physical device {}", *options.device);
        return EXIT_SKIPPED;
    }
    gfx::PhysicalDevice& physical_device = options.device ? instance->physical_device(*options.device) : instance->select_physical_device();
    const std::unique_ptr<gfx::Device> device = physical_device.create_device({.queues = QUEUES, .debug_name = "examples device"});
    ExamplePipelines pipelines{*device};
    const std::uint32_t frames = options.frames.value_or(48);
    const gfx::Extent size = options.size;
    const std::unique_ptr<gfx::Buffer> readback = device->create_buffer({.size = std::uint64_t{size.width} * size.height * 4,
                                                                         .usage = gfx::BufferUsage::TRANSFER_DESTINATION,
                                                                         .location = gfx::MemoryLocation::HOST_READBACK,
                                                                         .bindless = false,
                                                                         .debug_name = "examples read back"});
    std::println("render graph examples on '{}', {}x{} pixels, {} frames each", physical_device.properties().name, size.width, size.height, frames);

    bool failed = false;
    for (const Pipeline pipeline : options.pipelines)
    {
        RenderGraph graph{*device, {.frames_in_flight = FRAMES_IN_FLIGHT, .reference_extent = size, .options = options.graph, .debug_name = "examples graph"}};
        for (std::uint32_t frame = 0; frame < frames; ++frame)
        {
            graph.begin_frame(frame + 1);
            const GraphTexture output = pipelines.declare(graph, pipeline, frame);
            if (frame + 1 == frames)
            {
                // The last frame's picture, read back.
                const GraphBuffer target = graph.import_buffer({.buffer = readback->handle(),
                                                                .size = readback->size(),
                                                                .usage = readback->usage(),
                                                                .initial_state = gfx::ResourceState::UNDEFINED,
                                                                .final_state = gfx::ResourceState::HOST_READ,
                                                                .debug_name = "read back"});
                struct Readback
                {
                    GraphTexture output{};
                    GraphBuffer target{};
                };
                graph.add_transfer_pass<Readback>(
                    "read back",
                    [&](PassBuilder& pass, Readback& data)
                    {
                        data.output = output;
                        pass.read(data.output, gfx::ResourceState::TRANSFER_SOURCE);
                        data.target = pass.write(target, gfx::ResourceState::TRANSFER_DESTINATION);
                    },
                    [size](const Readback& data, PassContext& context, gfx::TransferRecorder& recorder)
                    {
                        const std::array region{gfx::BufferImageCopyRegion{.image_extent = size}};
                        recorder.copy_image_to_buffer(context.image(data.output), gfx::ImageLayout::TRANSFER_SOURCE, context.buffer(data.target), region);
                    });
            }
            else
            {
                // Earlier frames: the output is the frame's result all the same (nothing culls the pipeline).
                struct Keep
                {
                    GraphTexture output{};
                };
                graph.add_transfer_pass<Keep>(
                    "keep",
                    [&](PassBuilder& pass, Keep& data)
                    {
                        data.output = output;
                        pass.read(data.output, gfx::ResourceState::TRANSFER_SOURCE);
                        pass.side_effect();
                    },
                    [](const Keep&, PassContext&, gfx::TransferRecorder&) {});
            }
            graph.execute();
        }
        graph.wait_idle();

        // The picture: written, compared.
        readback->invalidate_mapped_range();
        const std::span<const std::byte> memory = readback->mapped_memory();
        RgbaImage image{.extent = size, .rgba = std::vector<std::byte>(memory.begin(), memory.end())};
        const RenderGraphStatistics& statistics = graph.statistics();
        std::println("{}: {} passes ({} culled), {} barriers, {} submissions, transients {:.1f} MiB in {:.1f} MiB of heaps", pipeline_name(pipeline),
                     statistics.declared_passes, statistics.culled_passes, statistics.barriers, statistics.submissions,
                     static_cast<double>(statistics.transient_bytes) / 1048576.0, static_cast<double>(statistics.heap_bytes) / 1048576.0);
        if (options.output)
        {
            write_file(*options.output / std::format("{}.png", pipeline_name(pipeline)), encode_png(image));
        }
        if (options.reference)
        {
            const std::filesystem::path path = *options.reference / std::format("{}.png", pipeline_name(pipeline));
            const RgbaImage reference = decode_png(read_file(path));
            if (reference.extent.width != size.width || reference.extent.height != size.height)
            {
                std::println(std::cerr, "{}: the reference is {}x{} pixels, the picture {}x{}", pipeline_name(pipeline), reference.extent.width,
                             reference.extent.height, size.width, size.height);
                failed = true;
                continue;
            }
            const ImageComparison comparison = compare_images(image, reference);
            const ImageTolerance tolerance = SCREENSHOT_TOLERANCE;
            const bool passed = within(comparison, tolerance);
            std::println("{}: against the reference: CIEDE2000 mean {:.3f}, 99th percentile {:.3f} (at most {:.1f}), largest {:.2f}; SSIM {:.4f} "
                         "(at least {:.2f}) - {}",
                         pipeline_name(pipeline), comparison.mean_delta_e, comparison.p99_delta_e, tolerance.p99_delta_e, comparison.maximum_delta_e,
                         comparison.mean_ssim, tolerance.mean_ssim, passed ? "same" : "DIFFERENT");
            failed = failed || !passed;
        }
    }
    if (errors.count() > 0)
    {
        std::println(std::cerr, "{} validation error(s)", errors.count());
        failed = true;
    }
    return failed ? 1 : 0;
}

// -------------------------------------------------------------------------------------------------------------- window

/// The swapchain format: UNORM (the output holds sRGB-encoded values already), else what the surface offers.
auto
choose_format(const gfx::SurfaceSupport& support) -> gfx::Format
{
    for (const gfx::Format format : {gfx::Format::B8G8R8A8_UNORM, gfx::Format::R8G8B8A8_UNORM})
    {
        if (std::ranges::contains(support.formats, gfx::SurfaceFormat{.format = format, .color_space = gfx::ColorSpace::SRGB_NONLINEAR}))
        {
            return format;
        }
    }
    return support.formats.empty() ? gfx::Format::B8G8R8A8_UNORM : support.formats.front().format;
}

/// Runs the window: one pipeline at a time, chosen with the keys.
auto
run_window(const Options& options) -> int
{
    using namespace gfx::platform;
    const std::vector<PlatformBackendKind> backends = available_platform_backends();
    if (backends.empty())
    {
        std::println(std::cerr, "no platform backend is available");
        return EXIT_SKIPPED;
    }
    const std::unique_ptr<Platform> platform = create_platform(options.backend.value_or(backends.front()), {.application_name = "render graph examples"});
    WindowDescription description;
    description.title = "gfx render graph examples";
    description.size = gfx::Extent{.width = 1280, .height = 720, .depth = 1};
    description.minimum_size = gfx::Extent{.width = 320, .height = 180, .depth = 1};
    description.surface_api = SurfaceApi::VULKAN;
    if (options.frames)
    {
        description.flags &= ~WindowFlag::FOCUS_ON_SHOW;
    }
    const std::unique_ptr<Window> window = platform->create_window(description);

    ValidationErrors errors;
    const std::unique_ptr<gfx::Instance> instance = make_instance(options, errors);
    gfx::PhysicalDevice& physical_device = options.device ? instance->physical_device(*options.device) : instance->select_physical_device();
    const std::unique_ptr<gfx::Device> device = physical_device.create_device({.queues = QUEUES, .debug_name = "examples device"});
    gfx::Queue& queue = device->queue(gfx::QueueType::GRAPHICS);
    const gfx::SurfaceSupport support = physical_device.surface_support(window->native_handle());
    WindowSwapchain presentation{*device, *window,
                                 {.format = choose_format(support),
                                  .usage = gfx::ImageUsage::COLOR_ATTACHMENT | gfx::ImageUsage::TRANSFER_DESTINATION,
                                  .debug_name = "examples swapchain"}};
    gfx::FrameTimeline timeline{*device, FRAMES_IN_FLIGHT};
    ExamplePipelines pipelines{*device};
    RenderGraph graph{*device, {.frames_in_flight = FRAMES_IN_FLIGHT, .debug_name = "examples graph"}};
    std::println("{} on '{}'; keys 1 to 7 choose the pipeline, Left and Right step, Escape closes", platform->backend(), physical_device.properties().name);

    std::size_t chosen = static_cast<std::size_t>(std::ranges::find(PIPELINES, options.pipelines.front()) - PIPELINES.begin());
    std::uint64_t presented = 0;
    std::uint64_t animation_frame = 0;
    bool running = true;
    auto title_time = std::chrono::steady_clock::now();
    std::uint32_t frames_since_title = 0;
    std::size_t titled = PIPELINES.size();
    while (running && (!options.frames || presented < *options.frames))
    {
        // Events: keys choose the pipeline.
        const EventSpan events = window->is_minimized() ? platform->wait_events_timeout(50ms) : platform->poll_events();
        for (const Event& event : events)
        {
            presentation.handle_event(event);
            if (event.type() == EventType::WINDOW_CLOSE_REQUESTED)
            {
                running = false;
            }
            const auto* key = event.get_if<KeyboardEvent>();
            if (key != nullptr && event.type() == EventType::KEY_DOWN && !key->repeat)
            {
                const auto digit = static_cast<std::int32_t>(std::to_underlying(key->key)) - static_cast<std::int32_t>(std::to_underlying(gfx::Key::NUMBER_1));
                if (digit >= 0 && digit < static_cast<std::int32_t>(PIPELINES.size()))
                {
                    chosen = static_cast<std::size_t>(digit);
                }
                else if (key->key == gfx::Key::RIGHT)
                {
                    chosen = (chosen + 1) % PIPELINES.size();
                }
                else if (key->key == gfx::Key::LEFT)
                {
                    chosen = (chosen + PIPELINES.size() - 1) % PIPELINES.size();
                }
                else if (key->key == gfx::Key::ESCAPE)
                {
                    running = false;
                }
            }
        }
        if (options.cycle && presented > 0 && presented % *options.cycle == 0)
        {
            chosen = static_cast<std::size_t>((presented / *options.cycle) % PIPELINES.size());
        }

        // The frame: the pipeline's passes, then its output blitted into the swapchain's image.
        const std::optional<SwapchainFrame> image = presentation.acquire();
        if (!image)
        {
            continue;
        }
        const std::uint64_t frame = timeline.begin_frame();
        graph.begin_frame(frame);
        graph.set_reference_extent(presentation.extent());
        const GraphTexture output = pipelines.declare(graph, PIPELINES[chosen], animation_frame++);
        const GraphTexture swapchain_image = graph.import_texture({.image = image->image.image,
                                                                   .view = image->image.view,
                                                                   .format = presentation.format(),
                                                                   .extent = presentation.extent(),
                                                                   .usage = gfx::ImageUsage::COLOR_ATTACHMENT | gfx::ImageUsage::TRANSFER_DESTINATION,
                                                                   .initial_state = gfx::ResourceState::UNDEFINED,
                                                                   .final_state = gfx::ResourceState::PRESENT,
                                                                   .wait = image->acquired,
                                                                   .signal = image->rendered,
                                                                   .debug_name = "swapchain image"});
        struct Present
        {
            GraphTexture output{};
            GraphTexture target{};
        };
        graph.add_graphics_pass<Present>(
            "to the window",
            [&](PassBuilder& pass, Present& data)
            {
                data.output = output;
                pass.read(data.output, gfx::ResourceState::TRANSFER_SOURCE);
                data.target = pass.write(swapchain_image, gfx::ResourceState::TRANSFER_DESTINATION);
            },
            [](const Present& data, PassContext& context, gfx::GraphicsRecorder& recorder)
            {
                const gfx::Extent extent = context.extent(data.output);
                const gfx::Offset corner{.x = static_cast<std::int32_t>(extent.width), .y = static_cast<std::int32_t>(extent.height), .z = 1};
                const std::array region{gfx::ImageBlitRegion{.source_bounds = {gfx::Offset{}, corner}, .destination_bounds = {gfx::Offset{}, corner}}};
                recorder.blit_image(context.image(data.output), gfx::ImageLayout::TRANSFER_SOURCE, context.image(data.target),
                                    gfx::ImageLayout::TRANSFER_DESTINATION, region, gfx::Filter::NEAREST);
            });
        graph.execute({.frame_signal = timeline.frame_signal()});
        (void)presentation.present(queue, *image);
        ++presented;

        // The title: the pipeline and the frame time, twice a second.
        ++frames_since_title;
        const auto now = std::chrono::steady_clock::now();
        if (titled != chosen || now - title_time > 500ms)
        {
            const double milliseconds = std::chrono::duration<double, std::milli>(now - title_time).count() / std::max(1U, frames_since_title);
            window->set_title(std::format("{} ({}/7) - {:.2f} ms a frame, {} passes", pipeline_title(PIPELINES[chosen]), chosen + 1, milliseconds,
                                          graph.statistics().declared_passes));
            title_time = now;
            frames_since_title = 0;
            titled = chosen;
        }
    }
    graph.wait_idle();
    device->wait_idle();
    std::println("{} frames presented", presented);
    if (errors.count() > 0)
    {
        std::println(std::cerr, "{} validation error(s)", errors.count());
        return 1;
    }
    return 0;
}

} // namespace

int
main(int argc, char** argv)
{
    try
    {
        const std::optional<Options> options = parse(std::span{argv, static_cast<std::size_t>(argc)});
        if (!options)
        {
            return 2;
        }
        if (gfx::available_backends().empty() || !std::ranges::contains(gfx::available_backends(), gfx::BackendKind::VULKAN))
        {
            std::println("Vulkan is not available");
            return EXIT_SKIPPED;
        }
        return options->headless ? run_headless(*options) : run_window(*options);
    }
    catch (const std::exception& error)
    {
        std::println(std::cerr, "error: {}", error.what());
        return 1;
    }
}
