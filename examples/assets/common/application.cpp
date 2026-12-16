// The asset examples' window, device and frame loop (see application.cppm).
module asset_examples.application;

import std;
import gfx.profiler;

namespace asset_examples
{

namespace
{

using namespace gfx::platform::literals;
using namespace std::chrono_literals;
namespace platform = gfx::platform;
namespace camera = gfx::camera;

/// The camera's input, in one context (the examples' own keys are read raw: ExampleDescription::keys).
constexpr auto INPUT = platform::make_input_schema(
    platform::actions(platform::action("turn"),
                      platform::action("pan"),
                      platform::action("look_x", platform::ActionValueType::AXIS_1D),
                      platform::action("look_y", platform::ActionValueType::AXIS_1D),
                      platform::action("wheel", platform::ActionValueType::AXIS_1D),
                      platform::action("toggle_fly"),
                      platform::action("move", platform::ActionValueType::AXIS_2D),
                      platform::action("rise", platform::ActionValueType::AXIS_1D),
                      platform::action("quit")),
    platform::context("camera",
                      platform::bind("turn"_action, platform::MouseButton::RIGHT),
                      platform::bind("pan"_action, platform::MouseButton::MIDDLE),
                      platform::bind("look_x"_action, platform::MouseAxis::MOTION_X),
                      platform::bind("look_y"_action, platform::MouseAxis::MOTION_Y),
                      platform::bind("wheel"_action, platform::MouseAxis::WHEEL_Y),
                      platform::bind("toggle_fly"_action, platform::Key::F),
                      platform::bind("move"_action, platform::composite_2d(platform::Key::W, platform::Key::S, platform::Key::A, platform::Key::D)),
                      platform::bind("rise"_action, platform::composite_axis(platform::Key::Q, platform::Key::E)),
                      platform::bind("quit"_action, platform::Key::ESCAPE)));

constexpr float TURN_RADIANS_PER_PIXEL = 0.006F;

/// The swapchain format: B8G8R8A8_SRGB when the window's surface offers it, else its first sRGB format.
auto
choose_format(const gfx::SurfaceSupport& support) -> gfx::Format
{
    constexpr gfx::SurfaceFormat PREFERRED{.format = gfx::Format::B8G8R8A8_SRGB, .color_space = gfx::ColorSpace::SRGB_NONLINEAR};
    if (std::ranges::contains(support.formats, PREFERRED))
    {
        return PREFERRED.format;
    }
    const auto found = std::ranges::find(support.formats, gfx::ColorSpace::SRGB_NONLINEAR, &gfx::SurfaceFormat::color_space);
    return found != support.formats.end() ? found->format : gfx::Format::B8G8R8A8_SRGB;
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

/// Upper-cases @p text (platform backend names are enumerators).
auto
upper(std::string_view text) -> std::string
{
    std::string result{text};
    std::ranges::transform(result, result.begin(), [](char character) { return static_cast<char>(std::toupper(static_cast<unsigned char>(character))); });
    return result;
}

/// @p text as an unsigned number (nullopt: not one).
auto
parse_number(std::string_view text) -> std::optional<std::uint64_t>
{
    std::uint64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    return error == std::errc{} && end == text.data() + text.size() ? std::optional{value} : std::nullopt;
}

} // namespace

// ================================================================================================= options

auto
parse_example_options(std::span<char* const> arguments,
                      std::filesystem::path default_content) -> std::expected<ExampleOptions, std::string>
{
    ExampleOptions options{.content = std::move(default_content)};
    for (std::size_t index = 1; index < arguments.size(); ++index)
    {
        // The shared options; anything else is the example's (kept in order, values included).
        const std::string_view argument = arguments[index];
        const bool has_value = index + 1 < arguments.size();
        if (argument == "--backend" && has_value)
        {
            options.backend = gfx::from_string<platform::PlatformBackendKind>(upper(arguments[++index]));
            if (!options.backend)
            {
                return std::unexpected(std::format("unknown platform backend '{}'", arguments[index]));
            }
        }
        else if ((argument == "--device" || argument == "--frames" || argument == "--capture-frame" || argument == "--trace-from"
                  || argument == "--trace-frames")
                 && has_value)
        {
            const std::optional<std::uint64_t> value = parse_number(arguments[++index]);
            if (!value)
            {
                return std::unexpected(std::format("{}: '{}' is not a number", argument, arguments[index]));
            }
            if (argument == "--device")
            {
                options.physical_device = static_cast<std::size_t>(*value);
            }
            else if (argument == "--frames")
            {
                options.frames = *value;
            }
            else if (argument == "--trace-from")
            {
                options.trace_from = *value;
            }
            else if (argument == "--trace-frames")
            {
                options.trace_frames = std::max<std::uint64_t>(*value, 1);
            }
            else
            {
                options.capture_frame = *value;
            }
        }
        else if (argument == "--capture" && has_value)
        {
            options.capture = arguments[++index];
        }
        else if (argument == "--trace" && has_value)
        {
            options.trace = arguments[++index];
        }
        else if (argument == "--frame-rate" && has_value)
        {
            const std::string_view text = arguments[++index];
            double rate = 0.0;
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), rate);
            if (error != std::errc{} || end != text.data() + text.size() || rate <= 0.0)
            {
                return std::unexpected(std::format("--frame-rate: '{}' is not a positive number", text));
            }
            options.frame_rate = rate;
        }
        else if (argument == "--content" && has_value)
        {
            const std::string_view text = arguments[++index];
            options.content = std::filesystem::path{std::u8string{text.begin(), text.end()}};
        }
        else if (argument == "--validation")
        {
            options.validation = true;
        }
        else if (argument == "--script")
        {
            options.script = true;
        }
        else if (argument == "--regenerate")
        {
            options.regenerate = true;
        }
        else
        {
            options.extra.emplace_back(argument);
        }
    }
    return options;
}

auto
take_option(std::vector<std::string>& extra,
            std::string_view name) -> std::optional<std::string>
{
    const auto found = std::ranges::find(extra, name);
    if (found == extra.end() || found + 1 == extra.end())
    {
        return std::nullopt;
    }
    std::string value = *(found + 1);
    extra.erase(found, found + 2);
    return value;
}

auto
take_flag(std::vector<std::string>& extra,
          std::string_view name) -> bool
{
    const auto found = std::ranges::find(extra, name);
    if (found == extra.end())
    {
        return false;
    }
    extra.erase(found);
    return true;
}

void
ScriptChecks::check(bool passed,
                    std::string_view what)
{
    ++m_count;
    m_failures += passed ? 0U : 1U;
    std::println("{} {}", passed ? "PASS" : "FAIL", what);
}

void
write_ppm(const std::string& path,
          std::span<const std::uint32_t> pixels,
          gfx::Extent extent,
          bool blue_first)
{
    std::ofstream file{path, std::ios::binary};
    file << "P6\n" << extent.width << ' ' << extent.height << "\n255\n";
    std::vector<char> row(std::size_t{extent.width} * 3);
    for (std::uint32_t y = 0; y < extent.height; ++y)
    {
        for (std::uint32_t x = 0; x < extent.width; ++x)
        {
            const std::uint32_t pixel = pixels[(std::size_t{y} * extent.width) + x];
            const auto first = static_cast<char>(pixel & 0xFFU);
            const auto second = static_cast<char>((pixel >> 8U) & 0xFFU);
            const auto third = static_cast<char>((pixel >> 16U) & 0xFFU);
            row[std::size_t{x} * 3] = blue_first ? third : first;
            row[(std::size_t{x} * 3) + 1] = second;
            row[(std::size_t{x} * 3) + 2] = blue_first ? first : third;
        }
        file.write(row.data(), static_cast<std::streamsize>(row.size()));
    }
}

// ================================================================================================= the application

struct ExampleApplication::State
{
    ExampleDescription description{};
    ExampleOptions options{};
    ValidationErrors validation{};
    std::unique_ptr<platform::Platform> host{};
    std::unique_ptr<platform::Window> window{};
    std::unique_ptr<gfx::Instance> instance{};
    gfx::PhysicalDevice* physical_device = nullptr;
    std::unique_ptr<gfx::Device> device{};
    std::optional<platform::WindowSwapchain> presentation{};
    bool capturing = false;
    std::optional<gfx::FrameTimeline> timeline{};
    std::optional<gfx::FrameCommandPools> command_pools{};
    std::unique_ptr<gfx::Image> depth_image{};
    std::unique_ptr<gfx::ImageView> depth_view{};
    gfx::Extent depth_extent{};
    std::optional<gfx::ui::UiWindowServices> ui_services{};
    std::optional<gfx::ui::UiContext> ui{};
    std::optional<gfx::ui::UiPlatformInput> ui_input{};
    std::optional<gfx::ui::UiRenderer> ui_renderer{};
    std::unique_ptr<camera::Camera> view_camera{};
    std::unique_ptr<camera::CameraController> orbit{};
    std::unique_ptr<camera::CameraController> fly{};
    bool flying = false;
    ScriptChecks checks{};

    /// The depth buffer for @p extent (made again when the size changes).
    void prepare_depth(gfx::Extent extent)
    {
        if (depth_image != nullptr && depth_extent == extent)
        {
            return;
        }
        depth_extent = extent;
        depth_view.reset();
        depth_image = device->create_image({.format = DEPTH_FORMAT,
                                            .extent = extent,
                                            .usage = gfx::ImageUsage::DEPTH_STENCIL_ATTACHMENT | gfx::ImageUsage::TRANSIENT_ATTACHMENT,
                                            .debug_name = "example depth"});
        depth_view = device->create_image_view(
            {.image = depth_image->handle(), .range = {.aspects = gfx::ImageAspect::DEPTH}, .bindless = false, .debug_name = "example depth"});
    }

    /// Turns, pans, zooms or flies the camera from @p frame's input (nothing the UI takes).
    void move_camera(const platform::InputFrame& frame,
                     bool mouse_free,
                     bool keyboard_free,
                     float seconds)
    {
        gfx::Vector2 look{};
        gfx::Vector2 pan{};
        float zoom = 0.0F;
        if (mouse_free)
        {
            const float dx = frame.get_action_value("look_x"_action);
            const float dy = frame.get_action_value("look_y"_action);
            if (frame.is_action_pressed("turn"_action))
            {
                look = {.x = dx * TURN_RADIANS_PER_PIXEL, .y = -dy * TURN_RADIANS_PER_PIXEL};
            }
            if (frame.is_action_pressed("pan"_action))
            {
                const float height = std::max(1.0F, static_cast<float>(window->size().height));
                pan = {.x = -dx / height, .y = dy / height};
            }
            zoom = frame.get_action_value("wheel"_action);
        }
        gfx::Vector3 movement{};
        if (keyboard_free)
        {
            if (frame.was_action_just_pressed("toggle_fly"_action))
            {
                toggle_fly();
            }
            const gfx::Vector2 move = frame.get_action_value_2d("move"_action);
            movement = {.x = move.x, .y = frame.get_action_value("rise"_action), .z = move.y};
        }
        if (flying)
        {
            fly->update(*view_camera, {.movement = movement, .look = look, .seconds = seconds});
        }
        else
        {
            orbit->update(*view_camera, {.movement = {.x = pan.x, .y = pan.y}, .look = look, .zoom = zoom, .seconds = 1.0F});
        }
    }

    /// Flying starts where the camera is; orbiting again turns around the point ahead of it.
    void toggle_fly()
    {
        if (!flying)
        {
            flying = true;
            return;
        }
        auto orbit_description = std::get<camera::OrbitControllerDescription>(orbit->description());
        const gfx::YawPitchRoll angles = view_camera->yaw_pitch_roll();
        orbit_description.yaw = angles.yaw;
        orbit_description.pitch = std::clamp(angles.pitch, orbit_description.minimum_pitch, orbit_description.maximum_pitch);
        orbit_description.target = view_camera->position() + view_camera->forward() * orbit_description.distance;
        orbit->set_description(orbit_description);
        flying = false;
    }
};

ExampleApplication::ExampleApplication(const ExampleDescription& description,
                                       ExampleOptions options)
    : m_state{std::make_unique<State>()}
{
    State& state = *m_state;
    state.description = description;
    state.options = std::move(options);

    // The window: the backend asked for, or the first available; automated runs leave the focus where it is.
    const std::vector<platform::PlatformBackendKind> backends = platform::available_platform_backends();
    if (backends.empty())
    {
        throw std::runtime_error{std::format("no platform backend is available: {}",
                                             platform::platform_backend_availability(platform::PlatformBackendKind::SDL3).reason)};
    }
    state.host = platform::create_platform(state.options.backend.value_or(backends.front()), {.application_name = std::string{description.title}});
    platform::WindowDescription window_description;
    window_description.title = description.title;
    window_description.size = description.size;
    window_description.minimum_size = gfx::Extent{.width = 480, .height = 270, .depth = 1};
    window_description.surface_api = platform::SurfaceApi::VULKAN;
    if (state.options.frames || state.options.script)
    {
        window_description.flags &= ~platform::WindowFlag::FOCUS_ON_SHOW;
    }
    state.window = state.host->create_window(window_description);

    // The GPU: a graphics queue for the frames, a transfer queue for the asset manager's uploads (the graphics family's when
    // the GPU has no other), a compute queue when asked.
    state.instance = gfx::create_instance(
        gfx::BackendKind::VULKAN, {.application_name = std::string{description.title},
                                   .enable_validation = state.options.validation,
                                   .debug_message_severities = gfx::DebugMessageSeverity::WARNING | gfx::DebugMessageSeverity::CRITICAL,
                                   .debug_callback = [&validation = state.validation](const gfx::DebugMessage& message) { validation.report(message); }});
    if (state.options.physical_device && *state.options.physical_device >= state.instance->physical_device_count())
    {
        throw ExampleSkipped{std::format("physical device {} does not exist: this machine has {}", *state.options.physical_device,
                                         state.instance->physical_device_count())};
    }
    state.physical_device =
        state.options.physical_device ? &state.instance->physical_device(*state.options.physical_device) : &state.instance->select_physical_device();
    std::vector<gfx::QueueRequest> queues{gfx::QueueRequest{.type = gfx::QueueType::GRAPHICS, .count = 1, .priority = 1.0F},
                                          gfx::QueueRequest{.type = gfx::QueueType::TRANSFER, .count = 1, .priority = 0.5F}};
    if (description.compute_queue)
    {
        queues.push_back(gfx::QueueRequest{.type = gfx::QueueType::COMPUTE, .count = 1, .priority = 1.0F});
    }
    state.device = state.physical_device->create_device({.queues = queues, .debug_name = "example device"});

    // The swapchain (copyable images when a capture is asked), the frame pacing and the UI.
    const gfx::SurfaceSupport support = state.physical_device->surface_support(state.window->native_handle());
    state.capturing = state.options.capture.has_value() && gfx::has_all(support.supported_usage, gfx::ImageUsage::TRANSFER_SOURCE);
    if (state.options.capture && !state.capturing)
    {
        std::println(std::cerr, "the window's images cannot be copied: no capture");
    }
    state.presentation.emplace(*state.device, *state.window,
                               gfx::SwapchainDescription{.format = choose_format(support),
                                                         .usage = state.capturing ? gfx::ImageUsage::COLOR_ATTACHMENT | gfx::ImageUsage::TRANSFER_SOURCE
                                                                                  : gfx::ImageUsage::COLOR_ATTACHMENT,
                                                         .debug_name = "example swapchain"});
    state.timeline.emplace(*state.device, FRAMES_IN_FLIGHT);
    state.command_pools.emplace(*state.device, gfx::CommandPoolDescription{.queue_type = gfx::QueueType::GRAPHICS, .debug_name = "example commands"},
                                state.timeline->timeline(), FRAMES_IN_FLIGHT);
    state.ui_services.emplace(*state.host, *state.window);
    state.ui.emplace(gfx::ui::UiContextDescription{.services = &*state.ui_services});
    state.ui->load_font(gfx::ui::FontAtlas::load(description.font), description.font_size);
    state.ui_input.emplace(*state.window);
    state.ui_renderer.emplace(*state.device, state.ui->fonts(),
                              gfx::ui::UiRendererDescription{.color_format = state.presentation->format(), .frames_in_flight = FRAMES_IN_FLIGHT});

    // The camera: perspective, reversed depth and no far plane, +Y down in normalized device coordinates (Vulkan).
    state.view_camera = camera::create_camera(
        {.projection = camera::PerspectiveProjection{.vertical_field_of_view = 0.9F, .aspect_ratio = 16.0F / 9.0F, .near_plane = 0.05F,
                                                     .far_plane = camera::INFINITE_FAR_PLANE},
         .clip = {.reversed_depth = true, .y_axis = camera::NormalizedDeviceYAxis::DOWN}});
    state.orbit = camera::create_camera_controller(description.orbit);
    state.fly = camera::create_camera_controller(camera::FirstPersonControllerDescription{.speed = description.fly_speed});
    std::println("{}: {} window on '{}', {}x{} pixels, {}", description.title, state.host->backend(), state.physical_device->properties().name,
                 state.presentation->extent().width, state.presentation->extent().height, state.presentation->format());
}

ExampleApplication::~ExampleApplication()
{
    // The GPU finishes before anything is destroyed.
    if (m_state->device != nullptr)
    {
        m_state->device->wait_idle();
    }
}

auto
ExampleApplication::options() const noexcept -> const ExampleOptions&
{
    return m_state->options;
}

auto
ExampleApplication::platform() noexcept -> gfx::platform::Platform&
{
    return *m_state->host;
}

auto
ExampleApplication::window() noexcept -> gfx::platform::Window&
{
    return *m_state->window;
}

auto
ExampleApplication::physical_device() noexcept -> gfx::PhysicalDevice&
{
    return *m_state->physical_device;
}

auto
ExampleApplication::device() noexcept -> gfx::Device&
{
    return *m_state->device;
}

auto
ExampleApplication::color_format() const noexcept -> gfx::Format
{
    return m_state->presentation->format();
}

auto
ExampleApplication::camera() noexcept -> gfx::camera::Camera&
{
    return *m_state->view_camera;
}

void
ExampleApplication::aim(gfx::Vector3 target,
                        float distance,
                        float yaw,
                        float pitch)
{
    State& state = *m_state;
    auto description = std::get<camera::OrbitControllerDescription>(state.orbit->description());
    description.target = target;
    description.distance = std::clamp(distance, description.minimum_distance, description.maximum_distance);
    description.yaw = yaw;
    description.pitch = std::clamp(pitch, description.minimum_pitch, description.maximum_pitch);
    state.orbit->set_description(description);
    state.flying = false;
}

void
ExampleApplication::place(gfx::Vector3 position,
                          float yaw,
                          float pitch)
{
    State& state = *m_state;
    state.view_camera->set_pose(position, gfx::Quaternion::from_yaw_pitch_roll({.yaw = yaw, .pitch = pitch}));
    state.flying = true;
}

auto
ExampleApplication::checks() noexcept -> ScriptChecks&
{
    return m_state->checks;
}

auto
ExampleApplication::validation_errors() const noexcept -> std::uint32_t
{
    return m_state->validation.count();
}

auto
ExampleApplication::run(const ExampleCallbacks& callbacks) -> int
{
    State& state = *m_state;
    gfx::Device& device = *state.device;
    gfx::Queue& queue = device.queue(gfx::QueueType::GRAPHICS);
    platform::WindowSwapchain& presentation = *state.presentation;
    platform::InputSystem input{INPUT};
    const platform::ContextActivation camera_context = input.activate_context("camera"_context);
    std::vector<bool> was_down(state.description.keys.size(), false);
    std::vector<platform::Key> pressed;
    std::vector<gfx::TimelineSemaphoreWait> timeline_waits;
    std::vector<gfx::TimelineSemaphoreSignal> timeline_signals;
    bool mouse_free = true;
    bool keyboard_free = true;
    bool running = true;
    std::uint64_t presented = 0;
    // Frame times after a warm-up (pipelines made, first loads), summarized at the end; reserved here, so frames allocate nothing.
    constexpr std::uint64_t TIMED_AFTER_FRAMES = 60;
    std::vector<float> frame_times;
    frame_times.reserve(1U << 17U);
    const auto start = std::chrono::steady_clock::now();
    auto previous = start;
    const bool blue_first = presentation.format() == gfx::Format::B8G8R8A8_SRGB || presentation.format() == gfx::Format::B8G8R8A8_UNORM;
    // --trace: a profiler current for the whole run (the libraries' threads record into it), its session's frames the loop's.
    std::unique_ptr<gfx::profiler::Profiler> tracer;
    gfx::profiler::SessionHandle trace_session{};
    if (state.options.trace)
    {
        if constexpr (!gfx::profiler::PROFILER_ENABLED)
        {
            std::println(std::cerr, "--trace needs a build with the profiler (GFX_PROFILER on: the profile preset); nothing is recorded");
        }
        tracer = gfx::profiler::create_profiler({.ring_capacity = 1U << 20U});
        gfx::profiler::set_current_profiler(tracer.get());
        gfx::profiler::set_thread_name("example main");
    }
    const auto traced = [&](std::uint64_t frame) {
        return tracer != nullptr && frame >= state.options.trace_from && frame < state.options.trace_from + state.options.trace_frames;
    };
    while (running && (!state.options.frames || presented < *state.options.frames))
    {
        if (traced(presented) && !trace_session.is_valid())
        {
            trace_session = tracer->create_session({.name = std::string{state.description.title}, .frames = static_cast<std::uint32_t>(state.options.trace_frames)});
        }
        if (traced(presented))
        {
            tracer->begin_frame(trace_session);
        }
        struct FrameEnd
        {
            gfx::profiler::Profiler* tracer = nullptr;
            gfx::profiler::SessionHandle session{};

            ~FrameEnd()
            {
                if (tracer != nullptr)
                {
                    static_cast<void>(tracer->end_frame(session));
                }
            }
        } const frame_end{traced(presented) ? tracer.get() : nullptr, trace_session};
        // --frame-rate: the frame starts when it is due (yields: MinGW's sleeps are 15.6 ms coarse).
        if (state.options.frame_rate)
        {
            const auto due = start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                         std::chrono::duration<double>(static_cast<double>(presented) / *state.options.frame_rate));
            while (std::chrono::steady_clock::now() < due)
            {
                std::this_thread::yield();
            }
        }
        // Events (a minimized window waits for them), then input: the UI's, the camera's, the example's keys.
        const platform::EventSpan events = state.window->is_minimized() ? state.host->wait_events_timeout(50ms) : state.host->poll_events();
        state.ui_input->begin_frame();
        state.ui_input->add_events(events);
        for (const platform::Event& event : events)
        {
            presentation.handle_event(event);
            if (event.window() == state.window->handle() && event.type() == platform::EventType::WINDOW_CLOSE_REQUESTED)
            {
                running = false;
            }
        }
        const platform::InputFrame& frame_input = input.update(events);
        const auto now = std::chrono::steady_clock::now();
        const float seconds = std::chrono::duration<float>(now - previous).count();
        previous = now;
        if (presented > TIMED_AFTER_FRAMES && frame_times.size() < frame_times.capacity())
        {
            frame_times.push_back(seconds);
        }
        pressed.clear();
        for (std::size_t index = 0; index < state.description.keys.size(); ++index)
        {
            const bool down = frame_input.is_key_down(state.description.keys[index]);
            if (down && !was_down[index] && keyboard_free)
            {
                pressed.push_back(state.description.keys[index]);
            }
            was_down[index] = down;
        }
        if (keyboard_free && frame_input.was_action_just_pressed("quit"_action))
        {
            running = false;
        }
        state.move_camera(frame_input, mouse_free, keyboard_free, seconds);
        const gfx::Extent extent = presentation.extent();
        if (extent.width > 0 && extent.height > 0)
        {
            state.view_camera->set_aspect_ratio(static_cast<float>(extent.width) / static_cast<float>(extent.height));
        }

        // The example's frame: its update and UI windows.
        ExampleFrame frame{.index = presented,
                           .seconds = seconds,
                           .time = std::chrono::duration<double>(now - start).count(),
                           .extent = extent,
                           .input = &frame_input,
                           .pointer_in_scene = mouse_free,
                           .pressed_keys = pressed};
        gfx::ui::UiFrame& ui_frame = state.ui->begin_frame(state.ui_input->frame_input(frame.time));
        if (callbacks.update && !callbacks.update(frame, ui_frame))
        {
            running = false;
        }
        static_cast<void>(state.ui->end_frame());
        mouse_free = !state.ui->wants_mouse();
        keyboard_free = !state.ui->wants_keyboard();
        const gfx::ui::UiDrawData& ui_data = state.ui->draw_data();

        // An image to draw into (none while the window is minimized).
        const std::optional<platform::SwapchainFrame> image = presentation.acquire();
        if (!image)
        {
            continue;
        }
        frame.gpu_frame = state.timeline->begin_frame();
        frame.extent = presentation.extent();
        state.command_pools->begin_frame(frame.gpu_frame);
        state.ui_renderer->begin_frame(frame.gpu_frame);
        state.prepare_depth(frame.extent);

        // Record: the example's commands, the scene's pass (color and depth), the UI's pass over it, a capture, the
        // hand-over to presentation, the example's last commands.
        const bool capture_now = state.capturing && (state.options.capture_frame ? presented == *state.options.capture_frame
                                                                                 : state.options.frames && presented + 1 == *state.options.frames);
        std::unique_ptr<gfx::Buffer> readback{};
        gfx::CommandBuffer& command_buffer = state.command_pools->command_buffer();
        {
            gfx::GraphicsRecorder recorder{command_buffer};
            if (callbacks.prepare)
            {
                callbacks.prepare(recorder, frame);
            }
            state.ui_renderer->prepare(recorder, ui_data);
            const std::array to_attachments{
                gfx::image_barrier(image->image.image, gfx::ResourceState::UNDEFINED, gfx::ResourceState::COLOR_ATTACHMENT_WRITE),
                gfx::image_barrier(state.depth_image->handle(), gfx::ResourceState::UNDEFINED, gfx::ResourceState::DEPTH_STENCIL_ATTACHMENT_WRITE,
                                   {.aspects = gfx::ImageAspect::DEPTH})};
            recorder.barrier({.image_barriers = to_attachments});
            const gfx::Rectangle area{.width = frame.extent.width, .height = frame.extent.height};
            {
                const std::array color{gfx::ColorAttachment{.view = image->image.view, .clear_color = state.description.background}};
                gfx::RenderingScope scope = recorder.begin_rendering({
                    .area = area,
                    .color_attachments = color,
                    .depth_stencil_attachment = gfx::DepthStencilAttachment{.view = state.depth_view->handle(),
                                                                            .depth_store = gfx::StoreOperation::DONT_CARE,
                                                                            .clear_depth = 0.0F},
                    .debug_name = "example scene",
                });
                scope.set_viewport({.width = static_cast<float>(frame.extent.width), .height = static_cast<float>(frame.extent.height)});
                scope.set_scissor(area);
                if (callbacks.draw)
                {
                    callbacks.draw(scope, frame);
                }
            }
            const std::array to_interface{
                gfx::image_barrier(image->image.image, gfx::ResourceState::COLOR_ATTACHMENT_WRITE, gfx::ResourceState::COLOR_ATTACHMENT_READ_WRITE)};
            recorder.barrier({.image_barriers = to_interface});
            {
                const std::array color{gfx::ColorAttachment{.view = image->image.view, .load = gfx::LoadOperation::LOAD}};
                gfx::RenderingScope scope = recorder.begin_rendering({.area = area, .color_attachments = color, .debug_name = "example interface"});
                state.ui_renderer->record(scope, ui_data);
            }
            if (capture_now)
            {
                readback = device.create_buffer({.size = std::uint64_t{frame.extent.width} * frame.extent.height * 4,
                                                 .usage = gfx::BufferUsage::TRANSFER_DESTINATION,
                                                 .location = gfx::MemoryLocation::HOST_READBACK,
                                                 .debug_name = "example capture"});
                const std::array to_copy{
                    gfx::image_barrier(image->image.image, gfx::ResourceState::COLOR_ATTACHMENT_READ_WRITE, gfx::ResourceState::TRANSFER_SOURCE)};
                recorder.barrier({.image_barriers = to_copy});
                const std::array regions{gfx::BufferImageCopyRegion{.image_extent = frame.extent}};
                recorder.copy_image_to_buffer(image->image.image, gfx::ImageLayout::TRANSFER_SOURCE, readback->handle(), regions);
                const std::array to_present{gfx::image_barrier(image->image.image, gfx::ResourceState::TRANSFER_SOURCE, gfx::ResourceState::PRESENT)};
                const std::array to_host{gfx::buffer_barrier(readback->handle(), gfx::ResourceState::TRANSFER_DESTINATION, gfx::ResourceState::HOST_READ)};
                recorder.barrier({.buffer_barriers = to_host, .image_barriers = to_present});
            }
            else
            {
                const std::array to_present{
                    gfx::image_barrier(image->image.image, gfx::ResourceState::COLOR_ATTACHMENT_READ_WRITE, gfx::ResourceState::PRESENT)};
                recorder.barrier({.image_barriers = to_present});
            }
            if (callbacks.finish)
            {
                callbacks.finish(recorder, frame);
            }
        }

        // Submit: the image, the example's timeline waits and signals, the frame's signal; then present.
        timeline_waits.clear();
        timeline_signals.clear();
        if (callbacks.synchronize)
        {
            callbacks.synchronize(frame, timeline_waits, timeline_signals);
        }
        timeline_signals.push_back(state.timeline->frame_signal());
        const std::array command_buffers{command_buffer.handle()};
        const std::array waits{gfx::SemaphoreWait{.semaphore = image->acquired}};
        const std::array signals{gfx::SemaphoreSignal{.semaphore = image->rendered}};
        const std::array batches{gfx::SubmitDescription{.command_buffers = command_buffers,
                                                        .waits = waits,
                                                        .timeline_waits = timeline_waits,
                                                        .signals = signals,
                                                        .timeline_signals = timeline_signals}};
        queue.submit(batches);
        static_cast<void>(presentation.present(queue, *image));
        ++presented;
        if (readback != nullptr)
        {
            device.wait_idle();
            readback->invalidate_mapped_range();
            write_ppm(*state.options.capture, readback->mapped_elements<std::uint32_t>(), frame.extent, blue_first);
            std::println("captured frame {} into {}", presented - 1, *state.options.capture);
        }
        if (callbacks.submitted)
        {
            callbacks.submitted(frame);
        }
    }

    // The GPU finishes before the example destroys what it drew.
    device.wait_idle();
    if (tracer != nullptr && trace_session.is_valid())
    {
        const gfx::profiler::Trace trace = tracer->finalize_session(trace_session);
        gfx::profiler::export_trace(trace, gfx::profiler::TraceFormat::CHROME_JSON, *state.options.trace);
        std::println("trace of {} frames written to {}", trace.frames().size(), *state.options.trace);
    }
    if (tracer != nullptr)
    {
        gfx::profiler::set_current_profiler(nullptr);
    }
    if (!frame_times.empty())
    {
        // Each time is from one frame's start to the next's: the frame rate a user sees (presentation pacing included).
        const double mean = std::accumulate(frame_times.begin(), frame_times.end(), 0.0) / static_cast<double>(frame_times.size());
        std::ranges::sort(frame_times);
        const auto at = [&frame_times](double fraction) {
            return 1000.0 * frame_times[std::min(frame_times.size() - 1, static_cast<std::size_t>(fraction * static_cast<double>(frame_times.size())))];
        };
        std::println("frame times over {} frames after the first {}: mean {:.2f} ms ({:.0f} a second), median {:.2f}, 95th percentile {:.2f}, "
                     "slowest {:.2f}",
                     frame_times.size(), TIMED_AFTER_FRAMES, 1000.0 * mean, 1.0 / mean, at(0.5), at(0.95), 1000.0 * frame_times.back());
    }
    if (callbacks.summary)
    {
        callbacks.summary();
    }
    std::println("{} frames presented, {} validation errors, {} of {} checks failed", presented, state.validation.count(), state.checks.failures(),
                 state.checks.count());
    return state.validation.count() == 0 && state.checks.failures() == 0 ? 0 : 1;
}

} // namespace asset_examples
