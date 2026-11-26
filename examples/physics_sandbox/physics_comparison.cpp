// The physics comparison of gfx: one large scene built into two worlds of two physics backends — Box3D on the left and
// the GPU backend (XPBD in compute shaders) on the right by default — stepped and drawn side by side with one camera, each
// step's wall time measured and plotted. By default the worlds step in lockstep, one after the other: each frame, the
// left world takes one step, then the right one, so both show the same simulated time and neither step shares the
// processor with the other (their times compare). With --real-time, each world steps on its own thread, 60 times a
// simulated second, as an application would run it: the slower one falls behind (it drops the steps it cannot catch up),
// and frames only draw the last finished steps (frames follow the display, worlds their own clock).
// With --single, one world alone fills the window: a backend's frame rate on a large scene, as an application would see it.
//
// Mouse: right drag turns the camera, middle drag pans it, the wheel zooms. Keys: Space shoots a ball into both worlds
// along the pointer's ray (from either half), R builds the scene again, P pauses, N takes a single step while paused,
// Escape quits. The panel picks the scene, its size and the stepping.
//
// Usage: gfx_physics_comparison [--backend sdl3|glfw] [--scene pyramid|pile|wrecking|chains|cloth] [--size <factor>]
//                               [--left box3d|reference|gpu_xpbd] [--right box3d|reference|gpu_xpbd]
//                               [--single box3d|reference|gpu_xpbd] [--real-time] [--contacts on|off]
//                               [--no-sleep] [--gpu-solver S/P/V] [--gpu-optimizations "A | B" | NONE] [--device <index>]
//                               [--threads <count>] [--frames <count>] [--shoot-every <frames>] [--validation]
//                               [--trace <file.json>] [--capture <file.ppm>] [--capture-frame <index>]
//   --scene S      the scene (pyramid by default): a square pyramid of boxes, a pile poured into a bin, a brick wall hit
//                  by a wrecking ball, rows of swinging chains, a large cloth
//   --size F       scales every count of the scene (1 by default: about two thousand bodies, 6 400 cloth particles)
//   --left B       the left world's backend (Box3D by default); --right B the right one's (the GPU backend by default,
//                  on the program's own device)
//   --single B     one world of the backend B alone, the whole window (no comparison): its frame rate
//   --contacts off the worlds report no contacts (PhysicsWorldDescription::report_contacts false: nothing here reads
//                  them; --no-contacts too): every backend skips gathering them — Box3D's step is then mostly Box3D's
//                  own (converting its contacts for the interface was two thirds of it). On by default
//   --real-time    each world steps on its own thread in real time, frames only drawing (default: one step each per
//                  frame)
//   --gpu-solver S/P/V  the GPU world's solver: substeps, position iterations, velocity iterations per substep (each
//                  scene's own by default: 4/3/1 — one velocity pass a substep, as XPBD prescribes —, 8/3/1 for the
//                  wrecking scene, whose wall of bricks only 0.4 m thick and up to 90 rows tall buckles within seconds on
//                  four substeps; the library's defaults, 4/3/8, are the sequential-impulse solver's and cost the GPU
//                  backend most; the panel switches it). Box3D has no iterations to set (it makes about two passes a
//                  substep)
//   --gpu-optimizations L  the GPU world's GpuOptimization flags, names joined by ' | ' or NONE (the library's defaults
//                  otherwise): one flag's effect is the difference of two runs
//   --no-sleep     bodies never sleep (the panel switches it): resting bodies keep being simulated, so a scene at rest
//                  still measures each backend's work (with sleep, a world at rest costs almost nothing)
//   --frames N     closes after N frames and prints how the steps compared and the frames' times (frames per second);
//                  the window then does not take the focus
//   --shoot-every N  shoots a ball through the middle of the window every N frames (what Space does): the worlds and
//                  the frames measured while they are hit
//   --validation   enables the Vulkan validation layers; the exit code is 1 if they report an error
//   --capture F    writes the last frame (or the one --capture-frame counts from 0) to F (binary PPM): what the window
//                  showed, both worlds and the panel
//   --trace F      records every frame with the profiler (each world's step, the worlds' own scopes, the GPU backend's
//                  GPU scopes) and writes them to F as a Chrome trace at the end (builds with the profiler)
#include <gfx/profiler.hpp>   // the profiler's macros (before the imports)
import std;
import gfx.profiler;            // --trace: the frames recorded
import gfx.platform.graphics;   // gfx (graphics), gfx.platform (windows and input), WindowSwapchain
import gfx.ui;                  // the panel and the labels
import gfx.ui.platform;         // the UI's input and services from the window
import gfx.camera;              // the camera
import physics_sandbox.font;    // the UI's font atlas, built by gfx_add_ui_atlas()
import physics_sandbox.renderer;
import physics_sandbox.scene;
import physics_sandbox.large_scenes;
import physics_sandbox.interaction;
#if GFX_SANDBOX_GPU_XPBD
import gfx.physics.gpu_xpbd;    // the GPU backend's direct entry: its worlds on the program's own device
#endif

namespace
{

using namespace physics_sandbox;
using namespace gfx::platform::literals;
using namespace std::chrono_literals;
namespace physics = gfx::physics;
namespace camera = gfx::camera;
namespace platform = gfx::platform;

// ------------------------------------------------------------------------------------------------- input

/// The comparison's actions, in one context.
constexpr auto INPUT = platform::make_input_schema(
    platform::actions(platform::action("turn"),
                      platform::action("pan"),
                      platform::action("look_x", platform::ActionValueType::AXIS_1D),
                      platform::action("look_y", platform::ActionValueType::AXIS_1D),
                      platform::action("wheel", platform::ActionValueType::AXIS_1D),
                      platform::action("shoot"),
                      platform::action("reset"),
                      platform::action("pause"),
                      platform::action("step"),
                      platform::action("quit")),
    platform::context("comparison",
                      platform::bind("turn"_action, platform::MouseButton::RIGHT),
                      platform::bind("pan"_action, platform::MouseButton::MIDDLE),
                      platform::bind("look_x"_action, platform::MouseAxis::MOTION_X),
                      platform::bind("look_y"_action, platform::MouseAxis::MOTION_Y),
                      platform::bind("wheel"_action, platform::MouseAxis::WHEEL_Y),
                      platform::bind("shoot"_action, platform::Key::SPACE),
                      platform::bind("reset"_action, platform::Key::R),
                      platform::bind("pause"_action, platform::Key::P),
                      platform::bind("step"_action, platform::Key::N),
                      platform::bind("quit"_action, platform::Key::ESCAPE)));

// ------------------------------------------------------------------------------------------------- settings

constexpr std::string_view TITLE = "gfx physics comparison";
constexpr gfx::Extent INITIAL_SIZE{.width = 1800, .height = 900, .depth = 1};
constexpr std::uint32_t FRAMES_IN_FLIGHT = 2;
constexpr float STEP = 1.0F / 60.0F;           ///< A step's simulated time.
constexpr float TURN_RADIANS_PER_PIXEL = 0.006F;
constexpr float SHOT_SPEED = 60.0F;            ///< Meters per second.
constexpr float INTERFACE_FONT_SIZE = 15.0F;   ///< UI units (points) per em.
constexpr std::size_t PLOTTED_STEPS = 240;     ///< Step times plotted (and averaged).
constexpr std::uint32_t DIVIDER = 2;           ///< Pixels between the halves.
constexpr float PANEL_ROOM = 0.12F;            ///< How far below a scene's center the camera aims, in camera distances.

/// A GPU world's solver settings: substeps, position iterations and velocity iterations per substep.
struct SolverChoice
{
    std::uint32_t sub_steps = physics::SolverDescription{}.sub_steps;
    std::uint32_t position_iterations = physics::SolverDescription{}.position_iterations;
    std::uint32_t velocity_iterations = physics::SolverDescription{}.velocity_iterations;

    [[nodiscard]] constexpr auto operator==(const SolverChoice&) const noexcept -> bool = default;
};

/// The GPU solver settings the panel offers, the comparison's default first: one velocity pass a substep, as XPBD
/// prescribes (Müller et al. 2020). The library's defaults (4/3/8) are the sequential-impulse solver's: eight velocity
/// passes a substep, each a pass over every contact color, are most of the GPU backend's step (the benchmark's Pareto front:
/// 1.8x faster for 27 % more drift of a pyramid's top box). Box3D makes about two passes a substep.
constexpr std::array GPU_SOLVER_CHOICES{SolverChoice{.sub_steps = 4, .position_iterations = 3, .velocity_iterations = 1},
                                        SolverChoice{},
                                        SolverChoice{.sub_steps = 4, .position_iterations = 3, .velocity_iterations = 2},
                                        SolverChoice{.sub_steps = 4, .position_iterations = 2, .velocity_iterations = 1},
                                        SolverChoice{.sub_steps = 8, .position_iterations = 1, .velocity_iterations = 1},
                                        SolverChoice{.sub_steps = 8, .position_iterations = 3, .velocity_iterations = 1}};

/// The GPU solver a scene starts with (unless --gpu-solver names one): the comparison's default, but eight substeps for the
/// wrecking scene — a wall of single bricks 0.4 m thick and up to 90 rows tall (27 m at size 8) needs them on the GPU
/// backend: on four, what its three iterations leave unconverged bends the wall until it buckles before the ball arrives;
/// on eight it stands, takes the ball's hole as Box3D's does, and still buckles some seconds later (docs/gpu-xpbd-design.md
/// §B "Fix after G10: tall walls").
[[nodiscard]] constexpr auto
default_gpu_solver(LargeScene scene) noexcept -> SolverChoice
{
    return scene == LargeScene::WRECKING ? GPU_SOLVER_CHOICES.back() : GPU_SOLVER_CHOICES[0];
}

/// The pipeline cache file of the GPU worlds (in the working directory): later runs make their pipelines from it (a world's
/// first creation compiles every pipeline: up to 40 s when the driver's own cache is cold).
constexpr std::string_view PIPELINE_CACHE = "gfx_physics_comparison.pipelines";

/// How the worlds advance.
enum class Stepping : std::uint8_t
{
    LOCKSTEP,  ///< One step each per frame, one world after the other.
    REAL_TIME, ///< Each by the frame's real time, both at once.
};

/// The command line.
struct Options
{
    std::optional<platform::PlatformBackendKind> backend{};
    LargeScene scene = LargeScene::PYRAMID;
    float size = 1.0F;
    physics::PhysicsBackendKind left = physics::PhysicsBackendKind::BOX3D;
    physics::PhysicsBackendKind right = physics::PhysicsBackendKind::GPU_XPBD;
    std::optional<physics::PhysicsBackendKind> single{}; ///< One world of this backend alone (--single).
    bool report_contacts = true;                         ///< --no-contacts: false.
    Stepping stepping = Stepping::LOCKSTEP;
    bool sleep = true;
    std::optional<SolverChoice> gpu_solver{}; ///< --gpu-solver (else each scene's own: default_gpu_solver()).
    physics::GpuOptimization gpu_optimizations = physics::DEFAULT_GPU_OPTIMIZATIONS;
    std::optional<std::size_t> physical_device{};
    std::uint32_t threads = std::max(1U, std::thread::hardware_concurrency() / 2U);
    std::optional<std::uint64_t> frames{};
    std::optional<std::uint64_t> shoot_every{};
    bool validation = false;
    std::optional<std::string> trace{};
    std::optional<std::string> capture{};
    std::optional<std::uint64_t> capture_frame{};
};

/// @p name in capitals (enumerator names).
auto
upper(std::string_view name) -> std::string
{
    std::string result{name};
    std::ranges::transform(result, result.begin(), [](char character) { return static_cast<char>(std::toupper(static_cast<unsigned char>(character))); });
    return result;
}

/// A physics backend as the program names it.
auto
backend_label(physics::PhysicsBackendKind backend) -> std::string_view
{
    switch (backend)
    {
        case physics::PhysicsBackendKind::BOX3D:
            return "Box3D";
        case physics::PhysicsBackendKind::GPU_XPBD:
            return "GPU XPBD";
        case physics::PhysicsBackendKind::REFERENCE:
            return "reference";
        default:
            return "other";
    }
}

/// The command line, or std::nullopt after printing the usage.
auto
parse_options(std::span<char* const> arguments) -> std::optional<Options>
{
    Options options;
    const auto backend = [](std::string_view name) -> std::optional<physics::PhysicsBackendKind> {
        const std::optional<physics::PhysicsBackendKind> kind = gfx::from_string<physics::PhysicsBackendKind>(upper(name));
        if (!kind)
        {
            std::println(std::cerr, "unknown physics backend '{}'", name);
        }
        return kind;
    };
    for (std::size_t index = 1; index < arguments.size(); ++index)
    {
        const std::string_view argument = arguments[index];
        const bool has_value = index + 1 < arguments.size();
        if (argument == "--backend" && has_value)
        {
            options.backend = gfx::from_string<platform::PlatformBackendKind>(upper(arguments[++index]));
            if (!options.backend)
            {
                std::println(std::cerr, "unknown platform backend '{}'", arguments[index]);
                return std::nullopt;
            }
        }
        else if (argument == "--scene" && has_value)
        {
            const std::optional<LargeScene> scene = find_large_scene(arguments[++index]);
            if (!scene)
            {
                std::println(std::cerr, "unknown scene '{}'", arguments[index]);
                return std::nullopt;
            }
            options.scene = *scene;
        }
        else if (argument == "--size" && has_value)
        {
            const std::string_view text = arguments[++index];
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), options.size);
            if (error != std::errc{} || end != text.data() + text.size() || !(options.size > 0.0F) || options.size > 64.0F)
            {
                std::println(std::cerr, "--size needs a factor in (0, 64]: '{}'", text);
                return std::nullopt;
            }
        }
        else if ((argument == "--left" || argument == "--right") && has_value)
        {
            const std::optional<physics::PhysicsBackendKind> kind = backend(arguments[++index]);
            if (!kind)
            {
                return std::nullopt;
            }
            (argument == "--left" ? options.left : options.right) = *kind;
        }
        else if (argument == "--single" && has_value)
        {
            options.single = backend(arguments[++index]);
            if (!options.single)
            {
                return std::nullopt;
            }
        }
        else if (argument == "--real-time")
        {
            options.stepping = Stepping::REAL_TIME;
        }
        else if (argument == "--no-sleep")
        {
            options.sleep = false;
        }
        else if (argument == "--no-contacts")
        {
            options.report_contacts = false;
        }
        else if (argument == "--contacts" && has_value)
        {
            const std::string_view value = arguments[++index];
            if (value != "on" && value != "off")
            {
                std::println(std::cerr, "--contacts needs on or off: '{}'", value);
                return std::nullopt;
            }
            options.report_contacts = value == "on";
        }
        else if (argument == "--gpu-solver" && has_value)
        {
            // S/P/V: three positive counts (velocity and substeps at least 1).
            const std::string_view text = arguments[++index];
            std::array<std::uint32_t, 3> counts{};
            std::size_t part = 0;
            const char* cursor = text.data();
            const char* const last = text.data() + text.size();
            while (part < counts.size())
            {
                const auto [end, error] = std::from_chars(cursor, last, counts[part]);
                if (error != std::errc{})
                {
                    break;
                }
                ++part;
                cursor = end;
                if (cursor == last || *cursor != '/')
                {
                    break;
                }
                ++cursor;
            }
            if (part != counts.size() || cursor != last || counts[0] == 0 || counts[2] == 0)
            {
                std::println(std::cerr, "--gpu-solver needs substeps/position iterations/velocity iterations, such as 4/3/1: '{}'", text);
                return std::nullopt;
            }
            options.gpu_solver = {.sub_steps = counts[0], .position_iterations = counts[1], .velocity_iterations = counts[2]};
        }
        else if (argument == "--gpu-optimizations" && has_value)
        {
            const std::string_view text = arguments[++index];
            const std::optional<physics::GpuOptimization> parsed = gfx::from_string<physics::GpuOptimization>(text);
            if (!parsed)
            {
                std::println(std::cerr, "unknown GPU optimizations '{}' (GpuOptimization names joined by ' | ', or NONE)", text);
                return std::nullopt;
            }
            options.gpu_optimizations = *parsed;
        }
        else if (argument == "--trace" && has_value)
        {
            options.trace = arguments[++index];
        }
        else if (argument == "--capture" && has_value)
        {
            options.capture = arguments[++index];
        }
        else if (argument == "--capture-frame" && has_value)
        {
            options.capture_frame = std::stoull(arguments[++index]);
        }
        else if (argument == "--device" && has_value)
        {
            options.physical_device = std::stoul(arguments[++index]);
        }
        else if (argument == "--threads" && has_value)
        {
            options.threads = std::max(1U, static_cast<std::uint32_t>(std::stoul(arguments[++index])));
        }
        else if (argument == "--frames" && has_value)
        {
            options.frames = std::stoull(arguments[++index]);
        }
        else if (argument == "--shoot-every" && has_value)
        {
            options.shoot_every = std::max<std::uint64_t>(1, std::stoull(arguments[++index]));
        }
        else if (argument == "--validation")
        {
            options.validation = true;
        }
        else
        {
            std::println(std::cerr, "usage: gfx_physics_comparison [--backend sdl3|glfw] [--scene pyramid|pile|wrecking|chains|cloth] [--size <factor>] "
                                    "[--left <physics backend>] [--right <physics backend>] [--single <physics backend>] [--real-time] [--no-sleep] [--contacts on|off] "
                                    "[--gpu-solver S/P/V] [--device <index>] "
                                    "[--threads <count>] [--frames <count>] [--shoot-every <frames>] [--validation] [--trace <file.json>] [--capture <file.ppm>] "
                                    "[--capture-frame <index>]");
            return std::nullopt;
        }
    }
    return options;
}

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

/// --capture: writes @p pixels (B8G8R8A8 or R8G8B8A8 words of @p extent) to @p path as a binary PPM.
void
write_capture(const std::string& path,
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
            const std::uint32_t pixel = pixels[std::size_t{y} * extent.width + x];
            const auto first = static_cast<char>(pixel & 0xFFU);
            const auto second = static_cast<char>((pixel >> 8U) & 0xFFU);
            const auto third = static_cast<char>((pixel >> 16U) & 0xFFU);
            row[std::size_t{x} * 3] = blue_first ? third : first;
            row[std::size_t{x} * 3 + 1] = second;
            row[std::size_t{x} * 3 + 2] = blue_first ? first : third;
        }
        file.write(row.data(), static_cast<std::streamsize>(row.size()));
    }
}

/// --trace: a profiler frame for the scope of a frame of the program (whatever way the frame ends).
class TracedFrame
{
public:
    TracedFrame(gfx::profiler::Profiler* recorder,
                gfx::profiler::SessionHandle session)
        : m_recorder{recorder}
        , m_session{session}
    {
        if (m_recorder != nullptr)
        {
            m_recorder->begin_frame(m_session);
        }
    }

    TracedFrame(const TracedFrame&) = delete;
    auto operator=(const TracedFrame&) -> TracedFrame& = delete;

    ~TracedFrame()
    {
        if (m_recorder != nullptr)
        {
            (void)m_recorder->end_frame(m_session);
        }
    }

private:
    gfx::profiler::Profiler* m_recorder = nullptr;
    gfx::profiler::SessionHandle m_session{};
};

// ------------------------------------------------------------------------------------------------- a side

/// One world, its renderer and its measurements.
struct Side
{
    physics::PhysicsBackendKind backend = physics::PhysicsBackendKind::BOX3D;
    std::unique_ptr<SceneRenderer> renderer{};
    std::unique_ptr<Scene> scene{};
    LargeSceneResult built{};
    std::vector<float> step_milliseconds = std::vector<float>(PLOTTED_STEPS, 0.0F); ///< The latest steps' wall times (a ring).
    std::uint64_t timed_steps = 0;                                                  ///< Steps measured since the scene was built.
    std::uint64_t counted_steps = 0;                                                ///< The world's step count when last looked at.
    std::vector<double> all_steps{};                                                ///< Every step's wall time (the summary).
    double speed = 1.0;                  ///< Simulated seconds per real second over the latest half second.
    double speed_seconds = 0.0;          ///< Real seconds since the speed was last measured.
    std::uint64_t speed_steps = 0;       ///< The world's step count then.

    /// Counts @p frame_seconds of real time: every half second, the simulated time the world advanced in it over it.
    void track_speed(double frame_seconds)
    {
        speed_seconds += frame_seconds;
        if (speed_seconds >= 0.5)
        {
            speed = static_cast<double>(scene->step_count() - speed_steps) * STEP / speed_seconds;
            speed_steps = scene->step_count();
            speed_seconds = 0.0;
        }
    }

    /// Takes the wall time of the step just completed, if one did.
    void measure()
    {
        if (scene->step_count() == counted_steps)
        {
            return;
        }
        counted_steps = scene->step_count();
        const double milliseconds = scene->statistics().wall_seconds * 1000.0;
        step_milliseconds[timed_steps % PLOTTED_STEPS] = static_cast<float>(milliseconds);
        all_steps.push_back(milliseconds);
        ++timed_steps;
    }

    /// The mean of the plotted steps (the latest PLOTTED_STEPS), in milliseconds.
    [[nodiscard]] auto recent_mean() const -> double
    {
        const std::size_t count = std::min<std::uint64_t>(timed_steps, PLOTTED_STEPS);
        if (count == 0)
        {
            return 0.0;
        }
        double total = 0.0;
        for (std::size_t index = 0; index < count; ++index)
        {
            total += step_milliseconds[index];
        }
        return total / static_cast<double>(count);
    }

    /// The plot's values, oldest first.
    void plot(std::array<float, PLOTTED_STEPS>& values) const
    {
        for (std::size_t index = 0; index < PLOTTED_STEPS; ++index)
        {
            values[index] = step_milliseconds[(timed_steps + index) % PLOTTED_STEPS];
        }
    }

    /// The highest point of the dynamic bodies (a pyramid or a wall standing keeps it), meters.
    [[nodiscard]] auto highest() const -> float
    {
        float top = 0.0F;
        for (const SceneBody& body : scene->bodies())
        {
            if (body.kind == physics::BodyKind::DYNAMIC)
            {
                top = std::max(top, body.current.position.y);
            }
        }
        return top;
    }
};

/// Turns sleeping on or off in @p scene's world (after its step in flight; recorded for the next step when the scene steps
/// itself); turned off, every dynamic body is woken.
void
set_sleeping(Scene& scene,
             bool enabled)
{
    const bool own_thread = scene.steps_itself();
    if (!own_thread)
    {
        scene.finish();
    }
    const std::unique_lock<std::mutex> lock = own_thread ? scene.lock() : std::unique_lock<std::mutex>{};
    physics::SleepDescription sleep = scene.world().description().sleep;
    sleep.enabled = enabled;
    scene.world().set_sleep_description(sleep);
    if (!enabled)
    {
        for (const SceneBody& body : scene.bodies())
        {
            if (body.kind == physics::BodyKind::DYNAMIC)
            {
                body.body->wake_up();
            }
        }
    }
}

/// Gives @p scene's world the solver settings of @p choice (after its step in flight; for the next step when the scene steps
/// itself), the rest of its solver unchanged.
void
set_solver(Scene& scene,
           const SolverChoice& choice)
{
    if (!scene.steps_itself())
    {
        scene.finish();
    }
    physics::SolverDescription solver = scene.world().description().solver;
    solver.sub_steps = choice.sub_steps;
    solver.position_iterations = choice.position_iterations;
    solver.velocity_iterations = choice.velocity_iterations;
    scene.world().set_solver_description(solver);
}

/// "S/P/V" for @p choice.
auto
solver_label(const SolverChoice& choice) -> std::string
{
    return std::format("{}/{}/{}", choice.sub_steps, choice.position_iterations, choice.velocity_iterations);
}

/// Adds @p scene's bodies and soft bodies to @p renderer at their drawn poses; distance joints as lines. @p positions is
/// scratch storage.
void
add_scene(SceneRenderer& renderer,
          const Scene& scene,
          std::vector<gfx::Vector3>& positions)
{
    for (const SceneBody& body : scene.bodies())
    {
        const gfx::Transform pose = scene.drawn_pose(body);
        for (const SceneCollider& collider : body.colliders)
        {
            renderer.add(collider.shape, pose * collider.pose, body.color, body.flags);
        }
    }
    for (const SceneSoftBody& soft_body : scene.soft_bodies())
    {
        scene.drawn_positions(soft_body, positions);
        if (!soft_body.surface.empty())
        {
            renderer.add_surface(&soft_body, soft_body.surface, positions, soft_body.color);
            continue;
        }
        for (const gfx::Vector3& position : positions)
        {
            renderer.add(soft_body.particle, {.position = position}, soft_body.color);
        }
    }
    for (const SceneJoint& joint : scene.joints())
    {
        // Cables only (the wrecking ball's rope), checked before the bodies are searched for (a search per joint over
        // the scene's bodies took 220 ms a frame for the chains' 7 684 joints).
        if (!joint.cable)
        {
            continue;
        }
        const SceneBody* first = scene.find(joint.first);
        const SceneBody* second = joint.second.is_valid() ? scene.find(joint.second) : nullptr;
        if (first == nullptr || (joint.second.is_valid() && second == nullptr))
        {
            continue;
        }
        const gfx::Vector3 from = gfx::transform_point(scene.drawn_pose(*first), joint.anchor_first);
        const gfx::Vector3 to = second != nullptr ? gfx::transform_point(scene.drawn_pose(*second), joint.anchor_second) : joint.anchor_second;
        renderer.lines().add_line(from, to, {.red = 210, .green = 210, .blue = 200});
    }
}

/// The areas of the worlds in an image of @p extent: for @p worlds 2 the left half and the right one, DIVIDER pixels
/// apart; for one world the whole image (twice).
auto
areas_of(gfx::Extent extent,
         std::size_t worlds) -> std::array<gfx::Rectangle, 2>
{
    if (worlds == 1)
    {
        const gfx::Rectangle whole{.width = std::max(extent.width, 1U), .height = std::max(extent.height, 1U)};
        return {whole, whole};
    }
    const std::uint32_t left = (extent.width - std::min(extent.width, DIVIDER)) / 2;
    const std::uint32_t right_x = std::min(extent.width, left + DIVIDER);
    return {gfx::Rectangle{.width = std::max(left, 1U), .height = extent.height},
            gfx::Rectangle{.x = static_cast<std::int32_t>(right_x), .width = std::max(extent.width - right_x, 1U), .height = extent.height}};
}

// ------------------------------------------------------------------------------------------------- the panel

/// What the panel asks for.
struct PanelRequest
{
    std::optional<LargeScene> scene{};
    std::optional<float> size{};
    bool reset = false;
};

/// The panel, in the window's bottom-left corner over the near floor (the scenes stand in the middle of each half): the
/// scene and its size, the stepping, sleeping, pausing, and how each world's steps compare (one world alone: its steps),
/// the frames' mean time and rate. Compact, so that the left world stays in view; collapsible by its title bar.
auto
comparison_panel(gfx::ui::UiFrame& frame,
                 std::span<Side> sides,
                 LargeScene scene,
                 float size,
                 Stepping& stepping,
                 bool& sleeping,
                 SolverChoice& gpu_solver,
                 bool& paused,
                 double frame_seconds,
                 float display_height) -> PanelRequest
{
    constexpr float MARGIN = 10.0F;      ///< UI units from the window's edges.
    constexpr float COMBO_WIDTH = 110.0F;
    constexpr float PLOT_WIDTH = 300.0F;
    constexpr float PLOT_HEIGHT = 26.0F;
    PanelRequest request;
    frame.set_next_window_position({.x = MARGIN, .y = display_height - MARGIN}, gfx::ui::UiCondition::ALWAYS, {.x = 0.0F, .y = 1.0F});
    frame.set_next_window_background_alpha(0.8F);
    if (frame.begin_window("Comparison", gfx::ui::UiWindowFlag::ALWAYS_AUTO_RESIZE | gfx::ui::UiWindowFlag::NO_SAVED_SETTINGS))
    {
        // The scene and its size, on one line.
        std::array<std::string_view, LARGE_SCENE_COUNT> names{};
        for (std::size_t index = 0; index < names.size(); ++index)
        {
            names[index] = large_scene_information(static_cast<LargeScene>(index)).name;
        }
        std::size_t selected = std::to_underlying(scene);
        frame.set_next_item_width(COMBO_WIDTH);
        if (frame.combo("##scene", selected, names))
        {
            request.scene = static_cast<LargeScene>(selected);
        }
        frame.item_tooltip(large_scene_information(scene).description);
        frame.same_line();
        std::array<std::string, LARGE_SCENE_SIZES.size()> size_names{};
        std::size_t size_index = LARGE_SCENE_SIZES.size();
        for (std::size_t index = 0; index < LARGE_SCENE_SIZES.size(); ++index)
        {
            size_names[index] = std::format("size {}", LARGE_SCENE_SIZES[index]);
            size_index = LARGE_SCENE_SIZES[index] == size ? index : size_index;
        }
        if (size_index == LARGE_SCENE_SIZES.size())
        {
            frame.text("size {}", size);
        }
        else
        {
            frame.set_next_item_width(COMBO_WIDTH);
            if (frame.combo("##size", size_index, size_names))
            {
                request.size = LARGE_SCENE_SIZES[size_index];
            }
        }
        frame.same_line();
        request.reset = frame.button("reset (R)");
        const LargeSceneResult& built = sides[0].built;
        frame.text_disabled("{} bodies, {} particles, {} joints{}", built.bodies, built.particles, built.joints, sides.size() > 1 ? " in each world" : "");

        // How the worlds advance.
        if (frame.radio_button("lockstep", stepping == Stepping::LOCKSTEP))
        {
            stepping = Stepping::LOCKSTEP;
        }
        frame.item_tooltip("each frame, one step of the left world, then one of the right world: both show the same time");
        frame.same_line();
        if (frame.radio_button("real time", stepping == Stepping::REAL_TIME))
        {
            stepping = Stepping::REAL_TIME;
        }
        frame.item_tooltip("each world steps on its own thread, 60 times a simulated second, both at once: the slower one falls behind");
        frame.same_line();
        static_cast<void>(frame.checkbox("sleeping", sleeping));
        frame.item_tooltip("off: resting bodies keep being simulated (a world at rest then still measures each backend's work)");
        frame.same_line();
        static_cast<void>(frame.checkbox("paused (P)", paused));

        // The GPU world's solver (substeps / position iterations / velocity iterations).
        if (std::ranges::any_of(sides, [](const Side& side) { return side.backend == physics::PhysicsBackendKind::GPU_XPBD; }))
        {
            std::array<std::string, GPU_SOLVER_CHOICES.size() + 1> solver_names{};
            std::size_t solver_index = GPU_SOLVER_CHOICES.size();
            for (std::size_t index = 0; index < GPU_SOLVER_CHOICES.size(); ++index)
            {
                solver_names[index] = solver_label(GPU_SOLVER_CHOICES[index]) + (GPU_SOLVER_CHOICES[index] == SolverChoice{} ? " (library defaults)" : "");
                solver_index = GPU_SOLVER_CHOICES[index] == gpu_solver ? index : solver_index;
            }
            solver_names.back() = solver_label(gpu_solver) + " (command line)";
            const std::span<const std::string> offered{solver_names.data(),
                                                       solver_index == GPU_SOLVER_CHOICES.size() ? solver_names.size() : GPU_SOLVER_CHOICES.size()};
            frame.set_next_item_width(COMBO_WIDTH + 40.0F);
            if (frame.combo("GPU solver", solver_index, offered) && solver_index < GPU_SOLVER_CHOICES.size())
            {
                gpu_solver = GPU_SOLVER_CHOICES[solver_index];
            }
            frame.item_tooltip("the GPU world's substeps / position iterations / velocity iterations per substep; each velocity iteration is a pass "
                               "over every contact color, the GPU's largest cost (Box3D does about two passes a substep)");
        }
        frame.separator();

        // Each world: its last step, the mean of the latest ones, its state, and a plot of its steps.
        for (Side& side : sides)
        {
            const physics::StepStatistics step = side.scene->statistics();
            if (side.scene->world().description().report_contacts)
            {
                frame.text("{}: {:.2f} ms a step (mean {:.2f}), {} awake, {} contacts", backend_label(side.backend), step.wall_seconds * 1000.0,
                           side.recent_mean(), step.awake_bodies, step.contacts);
            }
            else
            {
                frame.text("{}: {:.2f} ms a step (mean {:.2f}), {} awake, contacts not reported", backend_label(side.backend),
                           step.wall_seconds * 1000.0, side.recent_mean(), step.awake_bodies);
            }
            if (stepping == Stepping::REAL_TIME)
            {
                frame.text("{}: {:.0f} steps a second, {:.0f} % of real time", backend_label(side.backend), side.speed / STEP, side.speed * 100.0);
                frame.item_tooltip("the world steps on its own thread, 60 times a simulated second, each step begun once the last has finished; "
                                   "frames only draw the last finished steps: a world whose steps take longer than the time they simulate "
                                   "steps fewer times a second and moves in slow motion");
            }
            std::array<float, PLOTTED_STEPS> values{};
            side.plot(values);
            const std::string overlay = std::format("slowest {:.2f} ms", std::ranges::max(values));
            frame.plot_lines(std::format("##{}", backend_label(side.backend)), values, {.overlay = overlay, .minimum = 0.0F, .size = {.x = PLOT_WIDTH, .y = PLOT_HEIGHT}});
        }

        // Which is faster, the frames, the controls.
        const double left = sides[0].recent_mean();
        const double right = sides.size() > 1 ? sides[1].recent_mean() : 0.0;
        if (left > 0.0 && right > 0.0)
        {
            const bool right_faster = right < left;
            frame.text("{} steps {:.2f}x faster ({:.1f} s simulated)", backend_label(right_faster ? sides[1].backend : sides[0].backend),
                       right_faster ? left / right : right / left, static_cast<double>(sides[0].scene->step_count()) * STEP);
        }
        frame.text("{:.0f} frames a second ({:.1f} ms a frame)", frame_seconds > 0.0 ? 1.0 / frame_seconds : 0.0, frame_seconds * 1000.0);
        frame.item_tooltip("the mean of the latest frames: the worlds' steps, the drawing and the presentation (paced by the display)");
        frame.same_line();
        frame.text_disabled("(?) controls");
        frame.item_tooltip("right drag: turn   middle drag: pan   wheel: zoom\nSpace: shoot a ball into the worlds\n"
                           "R: build the scene again   P: pause   N: one step while paused   Esc: quit");
    }
    frame.end_window();
    return request;
}

/// A label at the top of each world's area: the backend and its latest steps' mean.
void
side_labels(gfx::ui::UiFrame& frame,
            std::span<const Side> sides,
            float width)
{
    for (std::size_t index = 0; index < sides.size(); ++index)
    {
        const float center = (static_cast<float>(index) + 0.5F) / static_cast<float>(sides.size()) * width;
        frame.set_next_window_position({.x = center, .y = 8.0F}, gfx::ui::UiCondition::ALWAYS, {.x = 0.5F, .y = 0.0F});
        frame.set_next_window_background_alpha(0.55F);
        const std::string name = std::format("##side{}", index);
        if (frame.begin_window(name, gfx::ui::UiWindowFlag::NO_DECORATION | gfx::ui::UiWindowFlag::ALWAYS_AUTO_RESIZE | gfx::ui::UiWindowFlag::NO_INPUTS |
                                         gfx::ui::UiWindowFlag::NO_SAVED_SETTINGS | gfx::ui::UiWindowFlag::NO_FOCUS_ON_APPEARING))
        {
            frame.text("{}   {:.2f} ms a step", backend_label(sides[index].backend), sides[index].recent_mean());
        }
        frame.end_window();
    }
}

// ------------------------------------------------------------------------------------------------- the program

auto
run(const Options& options) -> int
{
    // The window.
    const std::vector<platform::PlatformBackendKind> backends = platform::available_platform_backends();
    if (backends.empty())
    {
        std::println(std::cerr, "no platform backend is available: {}", platform::platform_backend_availability(platform::PlatformBackendKind::SDL3).reason);
        return 1;
    }
    const std::vector<physics::PhysicsBackendKind> world_backends =
        options.single ? std::vector{*options.single} : std::vector{options.left, options.right};
    for (const physics::PhysicsBackendKind backend : world_backends)
    {
        const physics::PhysicsBackendAvailability availability = physics::physics_backend_availability(backend);
        if (!availability.available)
        {
            std::println(std::cerr, "the {} physics backend is unavailable: {}", backend, availability.reason);
            return 1;
        }
    }
    const std::unique_ptr<platform::Platform> host = platform::create_platform(options.backend.value_or(backends.front()), {.application_name = TITLE});
    platform::WindowDescription window_description;
    window_description.title = TITLE;
    window_description.size = INITIAL_SIZE;
    window_description.minimum_size = gfx::Extent{.width = 640, .height = 270, .depth = 1};
    window_description.surface_api = platform::SurfaceApi::VULKAN;
    if (options.frames)
    {
        window_description.flags &= ~platform::WindowFlag::FOCUS_ON_SHOW; // automated runs leave the focus where it is
    }
    const std::unique_ptr<platform::Window> window = host->create_window(window_description);

    // The GPU: a graphics queue for the frames, a compute queue for the GPU backend's steps.
    ValidationErrors validation_errors;
    const std::unique_ptr<gfx::Instance> instance = gfx::create_instance(
        gfx::BackendKind::VULKAN, {.application_name = TITLE,
                                   .enable_validation = options.validation,
                                   .debug_message_severities = gfx::DebugMessageSeverity::WARNING | gfx::DebugMessageSeverity::CRITICAL,
                                   .debug_callback = [&validation_errors](const gfx::DebugMessage& message) { validation_errors.report(message); }});
    gfx::PhysicalDevice& physical_device =
        options.physical_device ? instance->physical_device(*options.physical_device) : instance->select_physical_device();
    static constexpr std::array QUEUES{gfx::QueueRequest{.type = gfx::QueueType::GRAPHICS, .count = 1, .priority = 1.0F},
                                       gfx::QueueRequest{.type = gfx::QueueType::COMPUTE, .count = 1, .priority = 1.0F}};
    const std::unique_ptr<gfx::Device> device = physical_device.create_device({.queues = QUEUES, .debug_name = "comparison device"});
    gfx::Queue& queue = device->queue(gfx::QueueType::GRAPHICS);
    const gfx::SurfaceSupport support = physical_device.surface_support(window->native_handle());
    const bool capturing = options.capture.has_value() && gfx::has_all(support.supported_usage, gfx::ImageUsage::TRANSFER_SOURCE);
    if (options.capture && !capturing)
    {
        std::println(std::cerr, "the window's images cannot be copied: no capture");
    }
    platform::WindowSwapchain presentation{
        *device, *window,
        {.format = choose_format(support),
         .usage = capturing ? gfx::ImageUsage::COLOR_ATTACHMENT | gfx::ImageUsage::TRANSFER_SOURCE : gfx::ImageUsage::COLOR_ATTACHMENT,
         .debug_name = "comparison swapchain"}};
    const gfx::DeviceLimits& limits = physical_device.properties().limits;
    const gfx::SampleCount samples = gfx::has_all(limits.color_sample_counts, gfx::SampleCount::FOUR) && gfx::has_all(limits.depth_sample_counts, gfx::SampleCount::FOUR)
                                         ? gfx::SampleCount::FOUR
                                         : gfx::SampleCount::ONE;
    gfx::FrameTimeline timeline{*device, FRAMES_IN_FLIGHT};
    gfx::FrameCommandPools command_pools{*device, {.queue_type = gfx::QueueType::GRAPHICS, .debug_name = "comparison commands"}, timeline.timeline(),
                                         FRAMES_IN_FLIGHT};

    // The UI.
    gfx::ui::UiWindowServices ui_services{*host, *window};
    gfx::ui::UiContext ui{{.services = &ui_services}};
    ui.load_font(gfx::ui::FontAtlas::load(sandbox_font), INTERFACE_FONT_SIZE);
    gfx::ui::UiPlatformInput ui_input{*window};
    gfx::ui::UiRenderer ui_renderer{*device, ui.fonts(), {.color_format = presentation.format(), .frames_in_flight = FRAMES_IN_FLIGHT}};

    // The camera both halves share, and the worlds: the GPU backend's on this device, the others through the factory.
    const std::unique_ptr<camera::Camera> view_camera = camera::create_camera(
        {.projection = camera::PerspectiveProjection{.vertical_field_of_view = 0.9F, .aspect_ratio = 1.0F, .near_plane = 0.05F,
                                                     .far_plane = camera::INFINITE_FAR_PLANE},
         .clip = {.reversed_depth = true, .y_axis = camera::NormalizedDeviceYAxis::DOWN}});
    CameraRig rig{camera::OrbitControllerDescription{.distance = 30.0F, .maximum_distance = 500.0F}};
    physics::ThreadTaskScheduler scheduler{options.threads};
    const WorldFactory make_world = [&device, &options](const physics::PhysicsWorldDescription& asked, physics::PhysicsBackendKind backend) {
        // The scene's description, reporting contacts or not (--no-contacts).
        physics::PhysicsWorldDescription description = asked;
        description.report_contacts = options.report_contacts;
#if GFX_SANDBOX_GPU_XPBD
        if (backend == physics::PhysicsBackendKind::GPU_XPBD)
        {
            return physics::gpu_xpbd::create_physics_world(
                description, *device, {.optimizations = options.gpu_optimizations, .pipeline_cache_path = std::filesystem::path{PIPELINE_CACHE}});
        }
#else
        static_cast<void>(device);
#endif
        return physics::create_physics_world(description, backend);
    };
    std::vector<Side> sides;
    for (const physics::PhysicsBackendKind backend : world_backends)
    {
        sides.push_back(Side{.backend = backend});
    }
    for (Side& side : sides)
    {
        side.renderer = std::make_unique<SceneRenderer>(*device, SceneRendererDescription{.color_format = presentation.format(),
                                                                                          .samples = samples,
                                                                                          .frames_in_flight = FRAMES_IN_FLIGHT,
                                                                                          .frame_bytes = 16ULL << 20U});
    }
    const std::string placement = options.single ? std::format("{} alone", backend_label(*options.single))
                                                 : std::format("{} on the left, {} on the right", backend_label(options.left), backend_label(options.right));
    std::println("{} window on '{}': {}, {} scheduler threads, sleeping {}, {}, contacts {}, GPU solver {}", host->backend(),
                 physical_device.properties().name, placement, options.threads, options.sleep ? "on" : "off",
                 options.stepping == Stepping::LOCKSTEP ? "lockstep" : "real time", options.report_contacts ? "reported" : "not reported",
                 solver_label(options.gpu_solver.value_or(default_gpu_solver(options.scene))));

    // A scene: built again into both worlds (the old ones finished and their meshes forgotten first).
    LargeScene scene = options.scene;
    float size = options.size;
    bool sleeping = options.sleep;
    SolverChoice gpu_solver = options.gpu_solver.value_or(default_gpu_solver(options.scene));
    const auto build = [&](LargeScene next,
                           float next_size)
    {
        for (Side& side : sides)
        {
            if (side.scene != nullptr)
            {
                side.scene->stop_stepping();
                side.scene->finish();
            }
        }
        device->wait_idle();
        if (!options.gpu_solver)
        {
            // The scene's own GPU solver (the panel may change it until the next scene).
            gpu_solver = default_gpu_solver(next);
        }
        for (Side& side : sides)
        {
            side.scene.reset();
            side.renderer->clear_meshes();
            const auto started = std::chrono::steady_clock::now();
            side.scene = std::make_unique<Scene>(side.backend, scheduler, make_world);
            side.built = build_large_scene(next, *side.scene, next_size);
            if (!sleeping)
            {
                set_sleeping(*side.scene, false);
            }
            if (side.backend == physics::PhysicsBackendKind::GPU_XPBD)
            {
                set_solver(*side.scene, gpu_solver);
            }
            side.step_milliseconds.assign(PLOTTED_STEPS, 0.0F);
            side.timed_steps = 0;
            side.counted_steps = side.scene->step_count();
            side.all_steps.clear();
            side.speed = 1.0;
            side.speed_seconds = 0.0;
            side.speed_steps = side.scene->step_count();
            std::println("{} at size {} on {}: {} bodies, {} particles, {} joints, built in {:.0f} ms", large_scene_information(next).name, next_size,
                         backend_label(side.backend), side.built.bodies, side.built.particles, side.built.joints,
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
        }
        // The camera aimed a little below the scene's center, so that each scene stands above the panel (bottom left).
        const PresetView& view = sides[0].built.view;
        rig.aim(view.target - gfx::Vector3{.y = PANEL_ROOM * view.distance}, view.distance, view.yaw, view.pitch);
        scene = next;
        size = next_size;
    };
    build(scene, size);

    // --trace: every frame recorded from here (the worlds' threads and the GPU backend's GPU scopes too).
    std::unique_ptr<gfx::profiler::Profiler> trace_recorder;
    gfx::profiler::SessionHandle trace_session{};
    if (options.trace)
    {
        if constexpr (!gfx::profiler::PROFILER_ENABLED)
        {
            std::println(std::cerr, "--trace needs a build with the profiler (GFX_PROFILER on): nothing is recorded");
        }
        trace_recorder = gfx::profiler::create_profiler({.ring_capacity = 1U << 20U});
        gfx::profiler::set_current_profiler(trace_recorder.get());
        gfx::profiler::set_thread_name("comparison main");
        trace_session = trace_recorder->create_session({.name = "physics comparison"});
    }

    // The loop.
    bool sleeping_applied = sleeping;
    SolverChoice gpu_solver_applied = gpu_solver;
    platform::InputSystem input{INPUT};
    const platform::ContextActivation context = input.activate_context("comparison"_context);
    std::vector<gfx::Vector3> positions;
    Stepping stepping = options.stepping;
    bool paused = false;
    bool running = true;
    bool ui_wants_mouse = false;
    bool ui_wants_keyboard = false;
    std::uint64_t presented = 0;
    const auto loop_started = std::chrono::steady_clock::now();
    double frame_seconds = 0.0;
    double average_frame_seconds = 0.0;  ///< The panel's: a running mean of the frames' times.
    std::vector<double> frame_times{};    ///< Every frame's time after the first ten (the summary).
    double ui_time = 0.0;
    PanelRequest request;
    auto previous_time = std::chrono::steady_clock::now();
    while (running && (!options.frames || presented < *options.frames))
    {
        const TracedFrame traced{trace_recorder.get(), trace_session};

        // Events, then a frame of actions.
        const platform::EventSpan events = window->is_minimized() ? host->wait_events_timeout(50ms) : host->poll_events();
        ui_input.begin_frame();
        ui_input.add_events(events);
        for (const platform::Event& event : events)
        {
            presentation.handle_event(event);
            if (event.window() == window->handle() && event.type() == platform::EventType::WINDOW_CLOSE_REQUESTED)
            {
                running = false;
            }
        }
        const platform::InputFrame& frame = input.update(events);
        running = running && !frame.was_action_just_pressed("quit"_action);
        const auto now = std::chrono::steady_clock::now();
        frame_seconds = std::chrono::duration<double>(now - previous_time).count();
        previous_time = now;
        ui_time += frame_seconds;
        average_frame_seconds = average_frame_seconds == 0.0 ? frame_seconds : 0.95 * average_frame_seconds + 0.05 * frame_seconds;
        if (presented >= 10)
        {
            frame_times.push_back(frame_seconds);
        }

        // A new scene (the panel or R), pausing, a single step.
        if (!ui_wants_keyboard)
        {
            request.reset = request.reset || frame.was_action_just_pressed("reset"_action);
            paused = paused != frame.was_action_just_pressed("pause"_action);
        }
        const bool single_step = !ui_wants_keyboard && paused && frame.was_action_just_pressed("step"_action);
        if (request.scene || request.size || request.reset)
        {
            build(request.scene.value_or(scene), request.size.value_or(size));
        }
        request = {};
        if (sleeping != sleeping_applied)
        {
            for (Side& side : sides)
            {
                set_sleeping(*side.scene, sleeping);
            }
            sleeping_applied = sleeping;
        }
        if (gpu_solver != gpu_solver_applied)
        {
            for (Side& side : sides)
            {
                if (side.backend == physics::PhysicsBackendKind::GPU_XPBD)
                {
                    set_solver(*side.scene, gpu_solver);
                }
            }
            gpu_solver_applied = gpu_solver;
        }

        // The camera (one for both halves, each half's aspect), turned and moved by the mouse outside the panel.
        const gfx::Extent extent = presentation.extent();
        const std::array<gfx::Rectangle, 2> areas = areas_of(extent, sides.size());
        FrameCommands commands{};
        const gfx::Extent window_size = window->size();
        const gfx::Extent pixels = window->framebuffer_size();
        const float scale = window_size.width > 0 ? static_cast<float>(pixels.width) / static_cast<float>(window_size.width) : 1.0F;
        commands.pointer = {.x = frame.mouse_position().x * scale, .y = frame.mouse_position().y * scale};
        if (!ui_wants_mouse)
        {
            const float dx = frame.get_action_value("look_x"_action);
            const float dy = frame.get_action_value("look_y"_action);
            if (frame.is_action_pressed("turn"_action))
            {
                commands.look = {.x = dx * TURN_RADIANS_PER_PIXEL, .y = -dy * TURN_RADIANS_PER_PIXEL};
            }
            if (frame.is_action_pressed("pan"_action))
            {
                const float height = std::max(1.0F, static_cast<float>(window_size.height));
                commands.pan = {.x = -dx / height, .y = dy / height};
            }
            commands.zoom = frame.get_action_value("wheel"_action);
        }
        rig.update(*view_camera, commands, static_cast<float>(frame_seconds));
        view_camera->set_aspect_ratio(static_cast<float>(areas[0].width) / static_cast<float>(std::max(areas[0].height, 1U)));

        // A shot into both worlds, along the ray through the pointer in whichever half it is (--shoot-every: through the
        // middle of the first area).
        const bool scripted_shot = options.shoot_every && presented > 0 && presented % *options.shoot_every == 0;
        if (scripted_shot || (!ui_wants_keyboard && frame.was_action_just_pressed("shoot"_action)))
        {
            const gfx::Rectangle& area = scripted_shot || commands.pointer.x < static_cast<float>(areas[1].x) ? areas[0] : areas[1];
            const gfx::Vector2 pointer = scripted_shot ? gfx::Vector2{.x = static_cast<float>(area.x) + 0.5F * static_cast<float>(area.width),
                                                                      .y = static_cast<float>(area.y) + 0.45F * static_cast<float>(area.height)}
                                                       : commands.pointer;
            PROFILE_SCOPE("Comparison: shoot");
            const physics::Ray ray = view_camera->screen_to_world_ray(pointer, {.x = static_cast<float>(area.x),
                                                                                          .y = static_cast<float>(area.y),
                                                                                          .width = static_cast<float>(area.width),
                                                                                          .height = static_cast<float>(area.height)});
            for (Side& side : sides)
            {
                // Recorded now, applied when the next step begins: the frame does not wait for a step still running.
                const std::unique_lock<std::mutex> lock = side.scene->steps_itself() ? side.scene->lock() : std::unique_lock<std::mutex>{};
                static_cast<void>(side.scene->shoot(ray.origin + ray.direction * 0.6F, ray.direction * SHOT_SPEED));
            }
        }

        // The worlds: one step each, one after the other (lockstep); in real time each on its own thread (frames only
        // draw: a frame stalled by its presentation does not stall a world, nor a slow world the frames); none while
        // paused but a single step.
        const bool own_threads = stepping == Stepping::REAL_TIME && !paused;
        const auto step = [&](Side& side) {
            if (own_threads)
            {
                side.scene->start_stepping();
            }
            else
            {
                side.scene->stop_stepping();
            }
            if (own_threads)
            {
                const std::unique_lock<std::mutex> lock = side.scene->lock();
                side.scene->clear_events(); // the scene keeps the contact events until cleared (nothing here reads them)
            }
            else if (paused && !single_step)
            {
                side.scene->hold();
            }
            else
            {
                side.scene->step_once();
                side.scene->finish();
            }
            side.measure();
            side.track_speed(frame_seconds);
            if (!own_threads)
            {
                side.scene->clear_events();
            }
        };
        {
            PROFILE_SCOPE("Comparison: the left world");
            step(sides[0]);
        }
        if (sides.size() > 1)
        {
            PROFILE_SCOPE("Comparison: the right world");
            step(sides[1]);
        }

        // An image to draw into (none while the window is minimized).
        PROFILE_NAMED_SCOPE(acquire_scope, "Comparison: acquire an image");
        const std::optional<platform::SwapchainFrame> image = presentation.acquire();
        acquire_scope.end();
        if (!image)
        {
            continue;
        }
        PROFILE_NAMED_SCOPE(draw_scope, "Comparison: UI, drawing and submission");
        const std::uint64_t frame_number = timeline.begin_frame();
        command_pools.begin_frame(frame_number);
        ui_renderer.begin_frame(frame_number);
        for (Side& side : sides)
        {
            side.renderer->begin_frame(frame_number);
            // A scene stepping itself: drawn holding its lock, interpolated for now.
            const std::unique_lock<std::mutex> lock = side.scene->steps_itself() ? side.scene->lock() : std::unique_lock<std::mutex>{};
            if (lock.owns_lock())
            {
                side.scene->update_drawn_time();
            }
            add_scene(*side.renderer, *side.scene, positions);
        }

        // The UI: the panel and the labels.
        gfx::ui::UiFrame& ui_frame = ui.begin_frame(ui_input.frame_input(ui_time));
        const float units_per_pixel = 1.0F / std::max(ui_input.pixels_per_unit(), 0.01F);
        request = comparison_panel(ui_frame, sides, scene, size, stepping, sleeping, gpu_solver, paused, average_frame_seconds,
                                   static_cast<float>(extent.height) * units_per_pixel);
        side_labels(ui_frame, sides, static_cast<float>(extent.width) * units_per_pixel);
        static_cast<void>(ui.end_frame());
        ui_wants_mouse = ui.wants_mouse();
        ui_wants_keyboard = ui.wants_keyboard();
        const gfx::ui::UiDrawData& ui_data = ui.draw_data();

        // Record: the image cleared (the divider), each side's pass into its half, the UI over both, the hand-over.
        const bool capture_now = options.capture_frame ? presented == *options.capture_frame : options.frames && presented + 1 == *options.frames;
        std::unique_ptr<gfx::Buffer> readback{};
        gfx::CommandBuffer& commands_buffer = command_pools.command_buffer();
        {
            gfx::GraphicsRecorder recorder{commands_buffer};
            const std::array to_attachment{gfx::image_barrier(image->image.image, gfx::ResourceState::UNDEFINED, gfx::ResourceState::COLOR_ATTACHMENT_WRITE)};
            recorder.barrier({.image_barriers = to_attachment});
            for (Side& side : sides)
            {
                side.renderer->prepare(recorder);
            }
            ui_renderer.prepare(recorder, ui_data);
            {
                const std::array attachments{gfx::ColorAttachment{.view = image->image.view,
                                                                  .load = gfx::LoadOperation::CLEAR,
                                                                  .clear_color = {0.02F, 0.02F, 0.03F, 1.0F}}};
                gfx::RenderingScope clear = recorder.begin_rendering(
                    {.area = {.width = extent.width, .height = extent.height}, .color_attachments = attachments, .debug_name = "comparison divider"});
            }
            const std::array between{
                gfx::image_barrier(image->image.image, gfx::ResourceState::COLOR_ATTACHMENT_WRITE, gfx::ResourceState::COLOR_ATTACHMENT_WRITE)};
            for (std::size_t index = 0; index < sides.size(); ++index)
            {
                recorder.barrier({.image_barriers = between});
                sides[index].renderer->render(recorder, image->image.view, extent, {.view_projection = view_camera->view_projection()}, areas[index]);
            }
            const std::array to_interface{
                gfx::image_barrier(image->image.image, gfx::ResourceState::COLOR_ATTACHMENT_WRITE, gfx::ResourceState::COLOR_ATTACHMENT_READ_WRITE)};
            recorder.barrier({.image_barriers = to_interface});
            {
                const std::array attachments{gfx::ColorAttachment{.view = image->image.view, .load = gfx::LoadOperation::LOAD}};
                gfx::RenderingScope scope = recorder.begin_rendering(
                    {.area = {.width = extent.width, .height = extent.height}, .color_attachments = attachments, .debug_name = "comparison interface"});
                ui_renderer.record(scope, ui_data);
            }
            if (capture_now && capturing)
            {
                // The frame copied out for the capture (the last one unless --capture-frame names another).
                readback = device->create_buffer({.size = std::uint64_t{extent.width} * extent.height * 4,
                                                  .usage = gfx::BufferUsage::TRANSFER_DESTINATION,
                                                  .location = gfx::MemoryLocation::HOST_READBACK,
                                                  .debug_name = "comparison capture"});
                const std::array to_copy{
                    gfx::image_barrier(image->image.image, gfx::ResourceState::COLOR_ATTACHMENT_READ_WRITE, gfx::ResourceState::TRANSFER_SOURCE)};
                recorder.barrier({.image_barriers = to_copy});
                const std::array regions{gfx::BufferImageCopyRegion{.image_extent = extent}};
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
        }
        const std::array command_buffers{commands_buffer.handle()};
        const std::array waits{gfx::SemaphoreWait{.semaphore = image->acquired}};
        const std::array signals{gfx::SemaphoreSignal{.semaphore = image->rendered}};
        const std::array timeline_signals{timeline.frame_signal()};
        const std::array batches{gfx::SubmitDescription{.command_buffers = command_buffers, .waits = waits, .signals = signals, .timeline_signals = timeline_signals}};
        queue.submit(batches);
        draw_scope.end();
        {
            PROFILE_SCOPE("Comparison: present");
            static_cast<void>(presentation.present(queue, *image));
        }
        ++presented;
        if (readback != nullptr)
        {
            device->wait_idle();
            readback->invalidate_mapped_range();
            write_capture(*options.capture, readback->mapped_elements<std::uint32_t>(), extent,
                          presentation.format() == gfx::Format::B8G8R8A8_SRGB || presentation.format() == gfx::Format::B8G8R8A8_UNORM);
            std::println("captured frame {} into {}", presented - 1, *options.capture);
        }
    }

    // The steps' summary: each side's wall times (after the first ten steps), and how they compare.
    for (Side& side : sides)
    {
        side.scene->stop_stepping();
        side.scene->finish();
    }
    device->wait_idle();
    if (trace_recorder != nullptr)
    {
        const gfx::profiler::Trace trace = trace_recorder->finalize_session(trace_session);
        gfx::profiler::set_current_profiler(nullptr);
        gfx::profiler::export_trace(trace, gfx::profiler::TraceFormat::CHROME_JSON, *options.trace);
        std::println("{} frames traced into {}", trace.frames().size(), *options.trace);
    }
    std::vector<double> medians(sides.size(), 0.0);
    for (std::size_t index = 0; index < sides.size(); ++index)
    {
        std::vector<double> steps{sides[index].all_steps.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(10, sides[index].all_steps.size())),
                                  sides[index].all_steps.end()};
        std::ranges::sort(steps);
        const double mean = steps.empty() ? 0.0 : std::ranges::fold_left(steps, 0.0, std::plus{}) / static_cast<double>(steps.size());
        medians[index] = steps.empty() ? 0.0 : steps[steps.size() / 2];
        const physics::StepStatistics last = sides[index].scene->statistics();
        std::println("{:>10}: {} steps, mean {:.2f} ms, median {:.2f} ms, slowest {:.2f} ms; {} awake, {} contact points, highest body {:.2f} m",
                     backend_label(sides[index].backend), sides[index].scene->step_count(), mean, medians[index], steps.empty() ? 0.0 : steps.back(),
                     last.awake_bodies, last.contacts, sides[index].highest());
        const double real_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - loop_started).count();
        std::println("{:>10}: {:.1f} s simulated in {:.1f} s ({:.0f} % of real time)", backend_label(sides[index].backend),
                     static_cast<double>(sides[index].scene->step_count()) * STEP, real_seconds,
                     real_seconds > 0.0 ? static_cast<double>(sides[index].scene->step_count()) * STEP / real_seconds * 100.0 : 0.0);
    }
    if (medians.size() > 1 && medians[0] > 0.0 && medians[1] > 0.0)
    {
        std::println("median step: {} / {} = {:.2f}", backend_label(sides[0].backend), backend_label(sides[1].backend), medians[0] / medians[1]);
    }
    if (!frame_times.empty())
    {
        // The frames after the first ten: what the window showed per second.
        std::ranges::sort(frame_times);
        const double mean = std::ranges::fold_left(frame_times, 0.0, std::plus{}) / static_cast<double>(frame_times.size());
        std::println("frames: mean {:.2f} ms ({:.1f} a second), median {:.2f} ms ({:.1f} a second), slowest {:.2f} ms", mean * 1000.0, 1.0 / mean,
                     frame_times[frame_times.size() / 2] * 1000.0, 1.0 / frame_times[frame_times.size() / 2], frame_times.back() * 1000.0);
    }
    std::println("{} frames presented, {} validation errors", presented, validation_errors.count());
    return validation_errors.count() == 0 ? 0 : 1;
}

} // namespace

int
main(int argument_count,
     char** arguments)
{
    // Every gfx error says which backend failed, in which operation, why, and what to do instead.
    try
    {
        const std::optional<Options> options = parse_options(std::span{arguments, static_cast<std::size_t>(argument_count)});
        return options ? run(*options) : 2;
    }
    catch (const gfx::Error& error)
    {
        std::println(std::cerr, "{}", error.what());
        return 1;
    }
}
