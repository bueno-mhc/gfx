/// @file application.cppm
/// @brief What every asset example shares (module asset_examples.application): the command line, a platform window
///        presenting Vulkan frames, the device (a graphics queue, a transfer queue for the asset manager's uploads, a compute
///        queue on request), a depth buffer, the UI drawn over the scene, a camera orbiting or flying, scripted checks and
///        captures. An example gives callbacks: update (input, the UI, streaming), prepare (commands before the scene's
///        pass), draw (in the pass), finish (after it) and synchronize (its submission's waits and signals).
///
///   <example> [--backend sdl3|glfw] [--device <index>] [--frames <count>] [--validation] [--script]
///             [--capture <file.ppm>] [--capture-frame <index>] [--content <directory>] [--regenerate] [--frame-rate <hz>]
///             [--trace <file.json>] [--trace-from <frame>] [--trace-frames <count>] [example options]
///
/// --frame-rate paces the loop (a frame starts when it is due; presentation still paces it too): the streaming examples print
/// their tiles' and pages' latencies in frames at the end, which then are frames at that rate.
/// --trace records --trace-frames frames (300) from frame --trace-from (0) with the profiler — the libraries' scopes and the
/// example's — into a Chrome trace (chrome://tracing, Perfetto); a build with the profiler is needed (the profile preset).
/// Mouse: right button turns, middle button pans, the wheel zooms; F flies (W A S D, Q E); Escape quits.
export module asset_examples.application;

export import gfx.platform.graphics; // gfx (graphics), gfx.platform (windows and input), WindowSwapchain
export import gfx.ui;
export import gfx.ui.platform;
export import gfx.camera;

import std;

export namespace asset_examples
{

/// Frames the CPU may record ahead of the GPU.
constexpr std::uint32_t FRAMES_IN_FLIGHT = 2;

/// The scene pass's depth: reversed (cleared to 0, GREATER_OR_EQUAL), no far plane.
constexpr gfx::Format DEPTH_FORMAT = gfx::Format::D32_SFLOAT;

/// Thrown when the machine cannot run the example as asked (a GPU index it does not have): the run is skipped (exit 77).
class ExampleSkipped : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

/// What the command line asks for.
struct ExampleOptions
{
    std::optional<gfx::platform::PlatformBackendKind> backend{}; ///< The platform backend (default: the first available).
    std::optional<std::size_t> physical_device{};                ///< The GPU (default: the best one).
    std::optional<std::uint64_t> frames{};                       ///< Closes after so many frames (scripted runs set their own).
    bool validation = false;                                     ///< The Vulkan validation layers; an error fails the run.
    bool script = false;                                         ///< The example's scripted run: checks, exit 1 on a failure.
    std::optional<std::string> capture{};                        ///< Writes a frame to this file (binary PPM).
    std::optional<std::uint64_t> capture_frame{};                ///< The frame captured (default: the last one).
    std::filesystem::path content{};                             ///< Where the generated content and its pack go.
    bool regenerate = false;                                     ///< Writes and cooks the content again.
    std::optional<double> frame_rate{};                          ///< Frames a second the loop is paced to (default: presentation's pace).
    std::optional<std::string> trace{};                          ///< A Chrome trace of some frames is written to this file.
    std::uint64_t trace_from = 0;                                ///< The first frame traced.
    std::uint64_t trace_frames = 300;                            ///< Frames traced.
    std::vector<std::string> extra{};                            ///< Arguments the example reads itself, in order.
};

/// @brief The options every example shares; the others are left in ExampleOptions::extra. @p default_content is the content
///        directory when --content is not given. An error message for a value it cannot read.
[[nodiscard]] auto parse_example_options(std::span<char* const> arguments,
                                         std::filesystem::path default_content) -> std::expected<ExampleOptions, std::string>;

/// @brief The value after @p name in @p extra (nullopt: not given). Removes both.
[[nodiscard]] auto take_option(std::vector<std::string>& extra,
                               std::string_view name) -> std::optional<std::string>;

/// @brief Whether the flag @p name is in @p extra (removed).
[[nodiscard]] auto take_flag(std::vector<std::string>& extra,
                             std::string_view name) -> bool;

/// @brief The scripted run's checks: each printed as it is made, failures counted.
class ScriptChecks
{
public:
    /// @brief Records a check: @p passed, described by @p what.
    void check(bool passed,
               std::string_view what);

    /// @brief Checks made.
    [[nodiscard]] auto count() const noexcept -> std::uint32_t
    {
        return m_count;
    }

    /// @brief Checks that failed.
    [[nodiscard]] auto failures() const noexcept -> std::uint32_t
    {
        return m_failures;
    }

private:
    std::uint32_t m_count = 0;
    std::uint32_t m_failures = 0;
};

/// @brief What an example is.
struct ExampleDescription
{
    std::string_view title{};                                         ///< The window's title.
    gfx::Extent size{.width = 1600, .height = 900, .depth = 1};       ///< The window's size at first.
    std::span<const std::byte> font{};                                ///< The UI's font atlas (gfx_add_ui_atlas's bytes).
    float font_size = 15.0F;                                          ///< UI units (points) per em.
    bool compute_queue = false;                                       ///< Also a compute queue (the GPU physics backend's).
    gfx::camera::OrbitControllerDescription orbit{.distance = 12.0F}; ///< Where the camera orbits at first.
    float fly_speed = 8.0F;                                           ///< Meters a second when flying.
    std::span<const gfx::platform::Key> keys{};                       ///< Keys the example asks ExampleFrame::pressed() about.
    std::array<float, 4> background{0.05F, 0.06F, 0.08F, 1.0F};       ///< The scene's clear color (linear).
};

/// @brief One frame, as the callbacks see it.
struct ExampleFrame
{
    std::uint64_t index = 0;                          ///< Frames presented before this one.
    std::uint64_t gpu_frame = 0;                      ///< The frame timeline's number (0 in update(): not begun yet).
    float seconds = 0.0F;                             ///< Since the previous frame.
    double time = 0.0;                                ///< Since the first frame.
    gfx::Extent extent{};                             ///< The image's size in pixels (0 while minimized).
    const gfx::platform::InputFrame* input = nullptr; ///< This frame's input.
    bool pointer_in_scene = true;                     ///< The pointer is over the scene, not the UI.
    std::span<const gfx::platform::Key> pressed_keys{}; ///< ExampleDescription::keys pressed since the last frame.

    /// @brief Whether @p key (one of ExampleDescription::keys) was pressed since the last frame.
    [[nodiscard]] auto pressed(gfx::platform::Key key) const noexcept -> bool
    {
        return std::ranges::contains(pressed_keys, key);
    }
};

/// @brief What an example does each frame (every callback may be empty).
struct ExampleCallbacks
{
    /// Before the image is acquired: input, the UI's windows, streaming. False ends the run.
    std::function<bool(const ExampleFrame&, gfx::ui::UiFrame&)> update{};
    /// Commands before the scene's pass (uploads, compute, barriers).
    std::function<void(gfx::GraphicsRecorder&, const ExampleFrame&)> prepare{};
    /// In the scene's pass: the image (cleared to the background) and the depth buffer (cleared to 0, reversed).
    std::function<void(gfx::RenderingCommands&, const ExampleFrame&)> draw{};
    /// Commands after the UI's pass (readbacks).
    std::function<void(gfx::GraphicsRecorder&, const ExampleFrame&)> finish{};
    /// The frame's submission's timeline waits (e.g. the asset manager's uploads) and signals, appended to the lists given.
    std::function<void(const ExampleFrame&, std::vector<gfx::TimelineSemaphoreWait>&, std::vector<gfx::TimelineSemaphoreSignal>&)> synchronize{};
    /// After the frame was submitted and presented.
    std::function<void(const ExampleFrame&)> submitted{};
    /// After the last frame, beside the frame times (e.g. the streaming latencies).
    std::function<void()> summary{};
};

/// @brief Prints within how many updates of their first request half, 95 % and 99 % of the @p what (tiles, pages) a provider
///        loaded were resident (VirtualTextureStatistics, GeometryStreamingStatistics), and at @p frame_rate frames a second
///        (0: unpaced) in milliseconds.
template<class Statistics>
void
print_resolve_latency(std::string_view what,
                      const Statistics& statistics,
                      double frame_rate)
{
    const std::uint32_t half = statistics.resolve_percentile(0.5);
    const std::uint32_t most = statistics.resolve_percentile(0.95);
    const std::uint32_t nearly_all = statistics.resolve_percentile(0.99);
    std::uint64_t resolved = 0;
    for (const std::uint64_t count : statistics.frames_to_resolve)
    {
        resolved += count;
    }
    std::print("{} {} resident within, from their first request: half {} updates, 95 % {}, 99 % {}", resolved, what, half, most, nearly_all);
    if (frame_rate > 0.0)
    {
        std::print(" ({:.0f} / {:.0f} / {:.0f} ms at {:.0f} frames a second)", 1000.0 * half / frame_rate, 1000.0 * most / frame_rate,
                   1000.0 * nearly_all / frame_rate, frame_rate);
    }
    std::println("");
}

/// @brief An example's window, device and frame loop (see the file's description).
class ExampleApplication
{
public:
    /// @throws gfx::Error when no platform backend or GPU can do it.
    ExampleApplication(const ExampleDescription& description,
                       ExampleOptions options);

    ~ExampleApplication();

    ExampleApplication(const ExampleApplication&) = delete;
    auto operator=(const ExampleApplication&) -> ExampleApplication& = delete;

    /// @brief The command line.
    [[nodiscard]] auto options() const noexcept -> const ExampleOptions&;

    /// @brief The platform.
    [[nodiscard]] auto platform() noexcept -> gfx::platform::Platform&;

    /// @brief The window.
    [[nodiscard]] auto window() noexcept -> gfx::platform::Window&;

    /// @brief The GPU.
    [[nodiscard]] auto physical_device() noexcept -> gfx::PhysicalDevice&;

    /// @brief The device.
    [[nodiscard]] auto device() noexcept -> gfx::Device&;

    /// @brief The images' format (sRGB when the window offers it).
    [[nodiscard]] auto color_format() const noexcept -> gfx::Format;

    /// @brief The camera (perspective, reversed depth, no far plane, +Y down in normalized device coordinates).
    [[nodiscard]] auto camera() noexcept -> gfx::camera::Camera&;

    /// @brief Orbits around @p target, @p distance away, at @p yaw and @p pitch (radians), from the next frame.
    void aim(gfx::Vector3 target,
             float distance,
             float yaw,
             float pitch);

    /// @brief Moves the camera to @p position looking along @p yaw and @p pitch (flying), from the next frame.
    void place(gfx::Vector3 position,
               float yaw,
               float pitch);

    /// @brief The scripted run's checks.
    [[nodiscard]] auto checks() noexcept -> ScriptChecks&;

    /// @brief Errors the validation layers reported so far.
    [[nodiscard]] auto validation_errors() const noexcept -> std::uint32_t;

    /// @brief Runs frames until the window closes, update() says so or --frames are presented. The GPU is idle when it
    ///        returns. Exit code: 0, or 1 when a check failed or the validation layers reported an error.
    [[nodiscard]] auto run(const ExampleCallbacks& callbacks) -> int;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

/// @brief Writes @p pixels (four bytes each, rows top first) of @p extent to @p path as a binary PPM (@p blue_first: B8G8R8A8).
void write_ppm(const std::string& path,
               std::span<const std::uint32_t> pixels,
               gfx::Extent extent,
               bool blue_first);

} // namespace asset_examples
