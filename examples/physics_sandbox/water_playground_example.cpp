// The water playground of gfx: a character seen from behind walks down a beach into a pond, wades, swims and jumps; throws
// things that float or sink as their densities say; opens the gate of a reservoir whose water runs down a spillway into the
// pond; starts a wave machine whose waves run up the beach — the water simulated on the GPU (gfx.physics.gpu_xpbd) together with
// every body in it. A row of blocks of known densities shows how deep each floats, a river carries what falls in it over a weir,
// the panel shows what the water does to the character and to what it threw, turns every debug view on and off and changes what
// moves the water. Its stress layout (--scene stress) adds hundreds of bodies, four wave machines, a field of posts and a rain of
// things, and measures what the water costs, pass by pass (--profile).
//
// Keys: W A S D move (along the camera), Shift runs, Space jumps (swims up while held in the water), C dives, F or the left mouse
// button throws the chosen thing at the cross in the screen's middle (the arc shows where it lands), 1-8 choose it, G opens and
// closes the reservoir's gate, B starts and stops the wave machine, L starts and ends a flood of the river, K puts the character
// back on the beach, V turns the debug views on and off, M shows the water's triangles (over it, alone, or the simulation's
// cells), T holds how the GPU cut them to look at it from elsewhere, H hides and shows the panel, P pauses, N takes a single step while
// paused, Escape quits. Mouse: right drag turns the camera (Q and E too), the wheel brings it closer or farther.
//
// Usage: gfx_water_playground [--scene playground|stress] [--backend sdl3|glfw] [--device <index>] [--threads <count>]
//                             [--frames <count>] [--real-time] [--script] [--views <list>|all] [--no-panel] [--sub-steps <count>]
//                             [--profile] [--trace <file.json>] [--budget <milliseconds>] [--validation] [--capture <file.ppm>]
//                             [--capture-frame <index>] [--capture-every <frames>] [--fast <steps>] [--near off|shading|visual|simulated] [--refined <halvings>]
//                             [--focus <meters>] [--finest-radius <meters>] [--ripples on|off] [--shot wade|swim|splash|shore|river|mesh|overview] [--size <width>x<height>] [--measure-after <frames>]
//                             [--triangles <pixels>] [--sides <count>] [--mesh hidden|drawn|alone|simulated]
//   --scene S      the playground (its stations, a few bodies) or the stress test (hundreds of bodies, four wave machines, posts,
//                  a rain of things, the gate cycling by itself)
//   --frames N     closes after N frames, one physics step per frame (the same frames on any machine)
//   --real-time    with --frames: the frames advance by the real time they take, as interactive runs do
//   --script       walks into the pond, swims, throws every kind of thing, opens the gate, starts the waves, shows the debug views,
//                  and checks what happened: the exit code is 1 if a check fails
//   --views L      starts with the debug views of the comma-separated list L on (the names of WaterDebugView), or all
//   --profile      records 600 frames after the first 120 with the profiler and prints, at the end, what each of the water's
//                  passes takes on the GPU and its planning on the CPU (builds with the profiler: Debug, the profile preset)
//   --trace F      with --profile: also writes those frames to F as a Chrome trace
//   --budget M     the exit code is 1 if the water's GPU time per step, at the median, exceeds M milliseconds
//   --validation   enables the Vulkan validation layers; the exit code is 1 if they report an error
//   --capture F    writes the last frame (or the one --capture-frame counts from 0) to F (binary PPM); with --capture-every N, one
//                  frame of N to F with its number before the extension (the pictures of a film)
//   --near M       how the water is shown around the player: off, the simulation's cells as they are; shading, the same mesh with the
//                  near water's look; visual (the default, but for the stress test: off), a finely tessellated window with ripples of
//                  its own over the same simulation; simulated, that window over a simulation whose cells are finer around the player
//                  (gfx::water::NearWater)
//   --finest-radius R  the simulation's cells of 25 cm reach R meters from the player (default 12), from there to twice as far they are
//                  twice as large, and so on; 0: 25 cm wherever something moves or the water ends, however far
//   --refined N    with simulated: the cells there halved N times (default 2: 6.25 cm), --focus R: within R meters (default 4)
//   --ripples on|off  the window's own ripples (default: on with visual, off with simulated)
//   --shot S       a short scripted scene seen from close by, without panel, for captures and measurements that compare: wade, swim,
//                  splash (things thrown in), shore (the wave machine's waves on the beach), river, mesh (the window's triangles
//                  as the wading camera has them cut, held and looked at from above)
//   --measure-after N  the frames and steps before those whose times are kept (default 120; 40 with --shot)
//   --mesh M       shows the water's triangles as lines (key M): drawn, over the water, colored by how finely the GPU cut them;
//                  alone, without the water; simulated, the simulation's cells over the water
//   --triangles P  the window's triangles have edges of about P pixels (NearWaterSettings::triangle_pixels), --sides N: but at least N a
//                  meter beside the player whatever the camera shows, half as many each time the distance doubles (sides_a_meter)
//   --size WxH     the window's size at first (default 1600x900)
//   --fast N       with --frames or --script: N steps a frame, the frame drawn after the last (a run that does not wait for a
//                  slow presentation)
#include <gfx/profiler.hpp> // the profiler's macros (before the imports)

import std;
import gfx.platform.graphics; // gfx (graphics), gfx.platform (windows and input), WindowSwapchain
import gfx.ui;                // the panel
import gfx.ui.platform;       // the UI's input and services from the window
import gfx.camera;            // the camera
import gfx.physics.gpu_xpbd;  // the GPU world and its water
import gfx.water.renderer;     // its drawing: as it is, or finely around the player
import gfx.profiler;          // --profile, --trace
import physics_sandbox.font;  // the UI's font atlas, built by gfx_add_ui_atlas()
import physics_sandbox.renderer;
import physics_sandbox.scene;
import physics_sandbox.interaction;
import physics_sandbox.water_interface;
import physics_sandbox.water_playground;
import physics_sandbox.water_character;

namespace
{

using namespace physics_sandbox;
using namespace gfx::platform::literals;
using namespace std::chrono_literals;
using gfx::water::NearWater;
using gfx::water::NearWaterMesh;
using gfx::water::NearWaterSettings;
using gfx::water::NearWaterView;
using gfx::water::WaterDebugView;
using gfx::water::WaterRenderer;
namespace physics = gfx::physics;
namespace gpu = gfx::physics::gpu_xpbd;
namespace camera = gfx::camera;
namespace platform = gfx::platform;

// ------------------------------------------------------------------------------------------------- input

constexpr auto INPUT = platform::make_input_schema(
    platform::actions(platform::action("move", platform::ActionValueType::AXIS_2D),
                      platform::action("run"),
                      platform::action("jump"),
                      platform::action("dive"),
                      platform::action("turn"),
                      platform::action("turn_keys", platform::ActionValueType::AXIS_1D),
                      platform::action("look_x", platform::ActionValueType::AXIS_1D),
                      platform::action("look_y", platform::ActionValueType::AXIS_1D),
                      platform::action("wheel", platform::ActionValueType::AXIS_1D),
                      platform::action("throw"),
                      platform::action("throw_click"),
                      platform::action("choose_1"),
                      platform::action("choose_2"),
                      platform::action("choose_3"),
                      platform::action("choose_4"),
                      platform::action("choose_5"),
                      platform::action("choose_6"),
                      platform::action("choose_7"),
                      platform::action("choose_8"),
                      platform::action("gate"),
                      platform::action("waves"),
                      platform::action("flood"),
                      platform::action("respawn"),
                      platform::action("views"),
                      platform::action("mesh"),
                      platform::action("hold_cutting"),
                      platform::action("panel"),
                      platform::action("pause"),
                      platform::action("step"),
                      platform::action("quit")),
    platform::context("playground",
                      platform::bind("move"_action, platform::composite_2d(platform::Key::W, platform::Key::S, platform::Key::A, platform::Key::D)),
                      platform::bind("run"_action, platform::Key::LEFT_SHIFT),
                      platform::bind("jump"_action, platform::Key::SPACE),
                      platform::bind("dive"_action, platform::Key::C),
                      platform::bind("turn"_action, platform::MouseButton::RIGHT),
                      platform::bind("turn_keys"_action, platform::composite_axis(platform::Key::Q, platform::Key::E)),
                      platform::bind("look_x"_action, platform::MouseAxis::MOTION_X),
                      platform::bind("look_y"_action, platform::MouseAxis::MOTION_Y),
                      platform::bind("wheel"_action, platform::MouseAxis::WHEEL_Y),
                      platform::bind("throw"_action, platform::Key::F),
                      platform::bind("throw_click"_action, platform::MouseButton::LEFT),
                      platform::bind("choose_1"_action, platform::Key::NUMBER_1),
                      platform::bind("choose_2"_action, platform::Key::NUMBER_2),
                      platform::bind("choose_3"_action, platform::Key::NUMBER_3),
                      platform::bind("choose_4"_action, platform::Key::NUMBER_4),
                      platform::bind("choose_5"_action, platform::Key::NUMBER_5),
                      platform::bind("choose_6"_action, platform::Key::NUMBER_6),
                      platform::bind("choose_7"_action, platform::Key::NUMBER_7),
                      platform::bind("choose_8"_action, platform::Key::NUMBER_8),
                      platform::bind("gate"_action, platform::Key::G),
                      platform::bind("waves"_action, platform::Key::B),
                      platform::bind("flood"_action, platform::Key::L),
                      platform::bind("respawn"_action, platform::Key::K),
                      platform::bind("views"_action, platform::Key::V),
                      platform::bind("mesh"_action, platform::Key::M),
                      platform::bind("hold_cutting"_action, platform::Key::T),
                      platform::bind("panel"_action, platform::Key::H),
                      platform::bind("pause"_action, platform::Key::P),
                      platform::bind("step"_action, platform::Key::N),
                      platform::bind("quit"_action, platform::Key::ESCAPE)));

/// The choosing actions, in Throwable's order.
constexpr std::array<platform::ActionIdentifier, THROWABLE_COUNT> CHOOSE_ACTIONS{"choose_1"_action, "choose_2"_action, "choose_3"_action, "choose_4"_action,
                                                                                 "choose_5"_action, "choose_6"_action, "choose_7"_action, "choose_8"_action};

// ------------------------------------------------------------------------------------------------- settings

constexpr std::string_view TITLE = "gfx water playground";
constexpr gfx::Extent INITIAL_SIZE{.width = 1600, .height = 900, .depth = 1};
constexpr std::uint32_t FRAMES_IN_FLIGHT = 2;
constexpr float TURN_RADIANS_PER_PIXEL = 0.005F;
constexpr float KEY_TURN_RADIANS = 2.0F;  ///< A second, with Q and E.
constexpr float INTERFACE_FONT_SIZE = 14.0F;
constexpr float FIELD_OF_VIEW = 0.95F;    ///< Vertical, in radians.
constexpr float NEAR_PLANE = 0.1F;        ///< In m.
constexpr float THROW_SPEED = 15.0F;      ///< m/s.
constexpr float HEAD = CHARACTER_HALF_HEIGHT + 0.1F; ///< Above the capsule's middle: where the camera looks and throws come from.
constexpr std::uint64_t PROFILED_AFTER = 120;        ///< --profile: frames before recording,
constexpr std::uint32_t PROFILED_FRAMES = 600;       ///< and frames recorded.

/// How the water is shown around the player (--near).
enum class NearMode : std::uint8_t
{
    OFF,       ///< The simulation's cells as they are (WaterRenderer).
    SHADING,   ///< The simulation's mesh in the near water's look.
    VISUAL,    ///< A finely tessellated window with ripples of its own, the simulation unchanged.
    SIMULATED, ///< That window over a simulation with finer cells around the player.
};

constexpr std::array<std::string_view, 4> NEAR_MODES{"off", "shading", "visual", "simulated"};

/// The bodies of a scene that move, or may, as the near water takes them: where they are drawn, and their shapes.
struct MovingBodies
{
    std::vector<gfx::water::NearWaterShape> shapes{};
    std::vector<gfx::water::NearWaterBody> bodies{};

    explicit MovingBodies(const Scene& scene)
    {
        const auto moves = [](const SceneBody& body) { return body.kind != physics::BodyKind::STATIC; };
        for (const SceneBody& body : scene.bodies() | std::views::filter(moves))
        {
            for (const SceneCollider& collider : body.colliders)
            {
                shapes.push_back({.shape = collider.shape.get(), .pose = collider.pose});
            }
        }
        std::size_t first = 0;
        for (const SceneBody& body : scene.bodies() | std::views::filter(moves))
        {
            bodies.push_back({.name = body.body->handle(), .pose = scene.drawn_pose(body), .shapes = std::span{shapes}.subspan(first, body.colliders.size())});
            first += body.colliders.size();
        }
    }
};

/// The names of NearWaterMesh.
constexpr std::array<std::string_view, 4> NEAR_MESHES{"hidden", "drawn", "alone", "simulated"};

/// A short scripted scene (--shot).
enum class Shot : std::uint8_t
{
    WADE,
    SWIM,
    SPLASH,
    SHORE,
    RIVER,
    MESH,
    OVERVIEW,
};

constexpr std::array<std::string_view, 7> SHOTS{"wade", "swim", "splash", "shore", "river", "mesh", "overview"};

/// What the command line asks for.
struct Options
{
    std::optional<NearMode> near_asked{};   ///< --near,
    NearMode near_mode = NearMode::VISUAL; ///< and what it is for the scene played.
    std::uint32_t refined = 2;
    float focus = 4.0F;
    float finest_radius = 12.0F;
    std::optional<bool> ripples{};
    std::optional<Shot> shot{};
    gfx::Extent size = INITIAL_SIZE;
    std::optional<std::uint64_t> measure_after{};
    std::optional<float> triangle_pixels{};
    std::optional<float> sides_a_meter{};
    NearWaterMesh mesh = NearWaterMesh::HIDDEN;
    PlaygroundLayout layout = PlaygroundLayout::PLAYGROUND;
    std::optional<platform::PlatformBackendKind> backend{};
    std::optional<std::size_t> physical_device{};
    std::uint32_t threads = std::max(1U, std::thread::hardware_concurrency());
    std::optional<std::uint64_t> frames{};
    bool real_time = false;
    bool script = false;
    WaterDebugView views = WaterDebugView::NONE;
    bool panel = true;
    std::uint32_t sub_steps = 4;
    bool profile = false;
    std::optional<std::string> trace{};
    std::optional<float> budget{};
    bool validation = false;
    std::optional<std::string> capture{};
    std::optional<std::uint64_t> capture_frame{};
    std::optional<std::uint64_t> capture_every{};
    std::uint32_t fast = 1;
};

constexpr std::string_view USAGE = "usage: gfx_water_playground [--scene playground|stress] [--backend sdl3|glfw] [--device <index>] [--threads <count>] [--frames <count>] [--real-time] "
                                   "[--script] [--views <list>|all] [--no-panel] [--sub-steps <count>] [--profile] [--trace <file.json>] [--budget <milliseconds>] [--validation] "
                                   "[--capture <file.ppm>] [--capture-frame <index>] [--capture-every <frames>] [--fast <steps>] [--near off|shading|visual|simulated] [--refined <halvings>] [--focus <meters>] [--finest-radius <meters>] "
                                   "[--ripples on|off] [--shot wade|swim|splash|shore|river|mesh|overview] [--size <width>x<height>] [--measure-after <frames>] [--triangles <pixels>] [--sides <count>] [--mesh hidden|drawn|alone|simulated]";

/// The place of a name in a list, or std::nullopt after printing the names.
template<class Enumeration, std::size_t Count>
[[nodiscard]] auto
named(std::string_view what,
      std::string_view name,
      const std::array<std::string_view, Count>& names) -> std::optional<Enumeration>
{
    const auto found = std::ranges::find(names, name);
    if (found == names.end())
    {
        std::println(std::cerr, "unknown {} '{}' ({:n:s})", what, name, names);
        return std::nullopt;
    }
    return static_cast<Enumeration>(found - names.begin());
}

/// The command line, or std::nullopt after printing what is wrong with it.
auto
parse_options(std::span<char* const> arguments) -> std::optional<Options>
{
    Options options;
    for (std::size_t index = 1; index < arguments.size(); ++index)
    {
        const std::string_view argument = arguments[index];
        const bool has_value = index + 1 < arguments.size();
        if (argument == "--scene" && has_value)
        {
            const std::string_view scene = arguments[++index];
            if (scene != "playground" && scene != "stress")
            {
                std::println(std::cerr, "unknown scene '{}' (playground, stress)", scene);
                return std::nullopt;
            }
            options.layout = scene == "stress" ? PlaygroundLayout::STRESS : PlaygroundLayout::PLAYGROUND;
        }
        else if (argument == "--backend" && has_value)
        {
            options.backend = gfx::from_string<platform::PlatformBackendKind>(upper(arguments[++index]));
            if (!options.backend)
            {
                std::println(std::cerr, "unknown platform backend '{}'", arguments[index]);
                return std::nullopt;
            }
        }
        else if (argument == "--device" && has_value)
        {
            options.physical_device = std::stoull(arguments[++index]);
        }
        else if (argument == "--threads" && has_value)
        {
            options.threads = std::max(1U, static_cast<std::uint32_t>(std::stoul(arguments[++index])));
        }
        else if (argument == "--frames" && has_value)
        {
            options.frames = std::stoull(arguments[++index]);
        }
        else if (argument == "--sub-steps" && has_value)
        {
            options.sub_steps = std::max(1U, static_cast<std::uint32_t>(std::stoul(arguments[++index])));
        }
        else if (argument == "--fast" && has_value)
        {
            options.fast = std::max(1U, static_cast<std::uint32_t>(std::stoul(arguments[++index])));
        }
        else if (argument == "--near" && has_value)
        {
            const std::optional<NearMode> mode = named<NearMode>("near mode", arguments[++index], NEAR_MODES);
            if (!mode)
            {
                return std::nullopt;
            }
            options.near_asked = mode;
        }
        else if (argument == "--mesh" && has_value)
        {
            const std::optional<NearWaterMesh> mesh = named<NearWaterMesh>("mesh", arguments[++index], NEAR_MESHES);
            if (!mesh)
            {
                return std::nullopt;
            }
            options.mesh = *mesh;
        }
        else if (argument == "--shot" && has_value)
        {
            options.shot = named<Shot>("shot", arguments[++index], SHOTS);
            if (!options.shot)
            {
                return std::nullopt;
            }
        }
        else if (argument == "--refined" && has_value)
        {
            options.refined = std::clamp(static_cast<std::uint32_t>(std::stoul(arguments[++index])), 1U, 3U);
        }
        else if (argument == "--finest-radius" && has_value)
        {
            options.finest_radius = std::clamp(std::stof(arguments[++index]), 0.0F, 200.0F);
        }
        else if (argument == "--focus" && has_value)
        {
            options.focus = std::clamp(std::stof(arguments[++index]), 0.0F, 20.0F);
        }
        else if (argument == "--triangles" && has_value)
        {
            options.triangle_pixels = std::stof(arguments[++index]);
        }
        else if (argument == "--sides" && has_value)
        {
            options.sides_a_meter = std::clamp(std::stof(arguments[++index]), 0.0F, 32.0F);
        }
        else if (argument == "--measure-after" && has_value)
        {
            options.measure_after = std::stoull(arguments[++index]);
        }
        else if (argument == "--size" && has_value)
        {
            const std::string_view size = arguments[++index];
            const std::size_t cross = size.find('x');
            const auto pixels = [](std::string_view text) {
                std::uint32_t value = 0;
                return std::from_chars(text.data(), text.data() + text.size(), value).ec == std::errc{} ? value : 0U;
            };
            options.size.width = pixels(size.substr(0, cross));
            options.size.height = cross != std::string_view::npos ? pixels(size.substr(cross + 1)) : 0U;
            if (options.size.width < 480 || options.size.height < 270)
            {
                std::println(std::cerr, "a window of '{}' (at least 480x270)", size);
                return std::nullopt;
            }
        }
        else if (argument == "--ripples" && has_value)
        {
            options.ripples = std::string_view{arguments[++index]} == "on";
        }
        else if (argument == "--budget" && has_value)
        {
            options.budget = std::stof(arguments[++index]);
        }
        else if (argument == "--trace" && has_value)
        {
            options.trace = arguments[++index];
            options.profile = true;
        }
        else if (argument == "--real-time")
        {
            options.real_time = true;
        }
        else if (argument == "--script")
        {
            options.script = true;
        }
        else if (argument == "--profile")
        {
            options.profile = true;
        }
        else if (argument == "--validation")
        {
            options.validation = true;
        }
        else if (argument == "--no-panel")
        {
            options.panel = false;
        }
        else if (argument == "--capture" && has_value)
        {
            options.capture = arguments[++index];
        }
        else if (argument == "--capture-every" && has_value)
        {
            options.capture_every = std::max<std::uint64_t>(std::stoull(arguments[++index]), 1);
        }
        else if (argument == "--capture-frame" && has_value)
        {
            options.capture_frame = std::stoull(arguments[++index]);
        }
        else if (argument == "--views" && has_value)
        {
            const std::optional<WaterDebugView> views = parse_views(arguments[++index]);
            if (!views)
            {
                return std::nullopt;
            }
            options.views = *views;
        }
        else
        {
            std::println(std::cerr, "{}", USAGE);
            return std::nullopt;
        }
    }
    return options;
}

// ------------------------------------------------------------------------------------------------- the panel

/// What a frame's time went to, in milliseconds: waiting for the display (an image to draw into, then presenting it: a locked
/// or hidden window waits here), for the physics step it draws, for the GPU to finish the frame before last, and the rest, the
/// frame's own work on the CPU; and its drawing on the GPU (read two frames later).
struct FrameParts
{
    double display = 0.0;
    double step = 0.0;
    double gpu = 0.0;
    double work = 0.0;
    double drawing = 0.0;
};

/// The state of the panel and of what drives the water.
struct PlaygroundPanel
{
    NearMode near_mode = NearMode::VISUAL;
    NearWaterSettings near_settings{};
    std::vector<std::pair<std::string, double>> passes{}; ///< The last frame's passes on the GPU, in milliseconds.
    PlaygroundSettings settings{};
    bool shows_views = false;
    WaterDebugView views = WaterDebugView::NONE;
    bool shown = true;
    bool surface = true;
    bool curtains = true;
    float relief = 1.0F;
    bool paused = false;
    bool step_once = false;
    float time_scale = 1.0F;
    Throwable chosen = Throwable::CRATE;
    bool respawn = false;
};

/// What the water says of a body (empty: it is not in the water).
auto
water_state_of(const gfx::water::Water& water,
               physics::RigidBodyHandle body) -> std::optional<gfx::water::WaterBodyState>
{
    for (const gfx::water::WaterBodyState& state : water.bodies())
    {
        if (state.body == body)
        {
            return state;
        }
    }
    return std::nullopt;
}

/// How deep a thing of @p density floats, as a share of it (1: it sinks).
auto
floating_share(float density) -> float
{
    return std::min(1.0F, density / gfx::water::WaterCoupling{}.density);
}

void
playground_panel(gfx::ui::UiFrame& frame,
                 const Scene& scene,
                 const WaterPlayground& playground,
                 const WaterCharacter& character,
                 const WaterRecord& record,
                 double frame_seconds,
                 const FrameParts& parts,
                 std::string_view device,
                 physics::RigidBodyHandle last_thrown,
                 PlaygroundPanel& panel)
{
    frame.set_next_window_position({.x = 12, .y = 12}, gfx::ui::UiCondition::FIRST_USE_EVER);
    if (!frame.begin_window(playground.layout() == PlaygroundLayout::STRESS ? "Water stress test" : "Water playground", gfx::ui::UiWindowFlag::ALWAYS_AUTO_RESIZE))
    {
        frame.end_window();
        return;
    }
    const gfx::water::Water& water = playground.water();
    water_figures(frame, scene, water, record, frame_seconds, device);
    frame.text("of it: work {:.2f} ms, the display {:.2f}, the step {:.2f}, the GPU {:.2f}; drawn in {:.2f} ms of GPU", parts.work, parts.display, parts.step, parts.gpu,
               parts.drawing);

    if (frame.collapsing_header("You", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
    {
        const gfx::Vector3 velocity = character.velocity();
        frame.text("{}, {:.1f} m/s; {:.0f} kg", motion_name(character.motion()), gfx::length(velocity), character.mass());
        if (const std::optional<gfx::water::WaterBodyState>& in_water = character.in_water(); in_water)
        {
            const float weight = character.mass() * 9.81F;
            frame.progress_bar(in_water->submerged_share, {.x = 260, .y = 0}, std::format("{:.0f} % under water ({:.3f} m3)", in_water->submerged_share * 100.0F, in_water->submerged_volume));
            frame.text("lift {:.0f} N of a weight of {:.0f} N ({:.0f} %)", in_water->force.y, weight, weight > 0.0F ? 100.0F * in_water->force.y / weight : 0.0F);
            frame.text("drag and current {:.0f} N; the water runs at {:.2f} m/s", std::hypot(in_water->force.x, in_water->force.z), std::hypot(in_water->water_velocity.x, in_water->water_velocity.z));
            frame.text("the surface {:+.2f} m from your middle; {:.0f} kg of water moves with you", in_water->surface - character.position().y, in_water->added_mass);
        }
        else
        {
            frame.text_unformatted("dry");
        }
    }
    {
        const ThrowableInformation chosen = throwable_information(panel.chosen);
        const float share = floating_share(chosen.density);
        frame.text("throwing a {} ({} kg/m3: {}); 1-8 to choose", chosen.name, chosen.density, share < 1.0F ? std::format("floats {:.0f} % under water", share * 100.0F) : std::string{"sinks"});
    }
    if (frame.collapsing_header("What you throw (1-8, F or left click)"))
    {
        for (std::size_t index = 0; index < THROWABLE_COUNT; ++index)
        {
            const auto throwable = static_cast<Throwable>(index);
            const ThrowableInformation information = throwable_information(throwable);
            if (index % 2 != 0)
            {
                frame.same_line(150.0F);
            }
            static_cast<void>(frame.radio_button(std::format("{} {}", index + 1, information.name), panel.chosen, throwable));
        }
        const ThrowableInformation chosen = throwable_information(panel.chosen);
        const float share = floating_share(chosen.density);
        frame.text("{} kg/m3: {}", chosen.density, share < 1.0F ? std::format("floats {:.0f} % under water", share * 100.0F) : std::string{"sinks"});
        if (const std::optional<gfx::water::WaterBodyState> state = water_state_of(water, last_thrown); state)
        {
            frame.text("the last thrown: {:.0f} % under water, lifted by {:.0f} N", state->submerged_share * 100.0F, state->force.y);
        }
        frame.text("{} thrown, {} still there", playground.thrown_count(), playground.thrown().size());
    }
    if (frame.collapsing_header("How deep things float"))
    {
        for (const DensityBlock& block : playground.density_blocks())
        {
            const std::optional<gfx::water::WaterBodyState> state = water_state_of(water, block.body);
            const float expected = floating_share(block.density);
            frame.text("{:5.0f} kg/m3: {:3.0f} % under water ({})", block.density, state ? state->submerged_share * 100.0F : 0.0F,
                       expected < 1.0F ? std::format("{:.0f} % expected", expected * 100.0F) : std::string{"it sinks"});
        }
    }
    if (frame.collapsing_header("Stations"))
    {
        PlaygroundSettings& settings = panel.settings;
        static_cast<void>(frame.checkbox("the reservoir's gate (G)", settings.gate_open));
        frame.same_line();
        frame.text("{:.0f} % open", playground.gate_opening() * 100.0F);
        static_cast<void>(frame.checkbox("the wave machine (B)", settings.waves));
        static_cast<void>(frame.slider("its period", settings.wave_period, 0.8F, 5.0F, "{:.1f} s"));
        static_cast<void>(frame.slider("its travel", settings.wave_amplitude, 0.1F, 1.2F, "{:.2f} m"));
        bool flood = settings.discharge >= FLOOD_DISCHARGE;
        if (frame.checkbox("a flood down the river (L)", flood))
        {
            settings.discharge = flood ? FLOOD_DISCHARGE : SPRING_DISCHARGE;
        }
        static_cast<void>(frame.slider("the spring's discharge", settings.discharge, 0.0F, 40.0F, "{:.1f} m3/s"));
        static_cast<void>(frame.slider("the weir's crest", settings.crest, 0.6F, 1.6F, "{:.2f} m"));
        static_cast<void>(frame.slider("reach of the pond's ripples", settings.pond.ripple_reach, 0.0F, 40.0F, "{:.1f} m"));
        frame.item_tooltip("a ripple 16 cells long fades to a third of its height over it (0: it crosses the pond)");
        static_cast<void>(frame.slider("wind on the pond, x", settings.pond.wind_stress.x, -2.0F, 2.0F, "{:.2f} N/m2"));
        static_cast<void>(frame.slider("the river's roughness n", settings.river.manning_coefficient, 0.0F, 0.1F, "{:.3f}"));
        if (frame.button("back to the beach (K)"))
        {
            panel.respawn = true;
        }
    }
    if (frame.collapsing_header("Look"))
    {
        static_cast<void>(frame.checkbox("surface", panel.surface));
        frame.same_line();
        static_cast<void>(frame.checkbox("falling water", panel.curtains));
        frame.same_line();
        static_cast<void>(frame.checkbox("paused (P)", panel.paused));
        frame.same_line();
        if (frame.button("step (N)") && panel.paused)
        {
            panel.step_once = true;
        }
        static_cast<void>(frame.slider("relief of the waves", panel.relief, 1.0F, 12.0F, "{:.1f}x"));
    }
    if (frame.collapsing_header("The water around you", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
    {
        // (The simulation's cells are chosen when the playground is made: --near simulated.)
        static_cast<void>(frame.radio_button("the simulation's cells", panel.near_mode, NearMode::OFF));
        static_cast<void>(frame.radio_button("the same cells, the new look", panel.near_mode, NearMode::SHADING));
        const bool finer = water.description().finest_cell_size < 0.2F;
        static_cast<void>(frame.radio_button(finer ? "a fine mesh over finer cells" : "a fine mesh over the same cells", panel.near_mode, finer ? NearMode::SIMULATED : NearMode::VISUAL));
        // Its triangles, to see what the GPU cuts.
        frame.text_unformatted("mesh (M):");
        for (std::size_t index = 0; index < NEAR_MESHES.size(); ++index)
        {
            frame.same_line();
            static_cast<void>(frame.radio_button(NEAR_MESHES[index], panel.near_settings.mesh, static_cast<NearWaterMesh>(index)));
        }
        if (panel.near_settings.mesh != NearWaterMesh::HIDDEN)
        {
            static_cast<void>(frame.checkbox("hold the cutting (T)", panel.near_settings.hold_cutting));
            frame.item_tooltip("the window stays cut for the view it had: turn the camera, or go back with the wheel, to look at it");
            frame.text_unformatted("triangles of: gray 2 m, violet 1 m, blue 50 cm, cyan 25 cm,");
            frame.text_unformatted("green 12 cm, yellow 6 cm, red 3 cm; white: the window's patches");
        }
        if (panel.near_mode != NearMode::OFF)
        {
            static_cast<void>(frame.checkbox("ripples", panel.near_settings.ripples));
            frame.same_line();
            static_cast<void>(frame.checkbox("spray", panel.near_settings.spray));
            frame.same_line();
            static_cast<void>(frame.checkbox("caustics", panel.near_settings.caustics));
            frame.same_line();
            static_cast<void>(frame.checkbox("mirrored solids", panel.near_settings.mirrors));
            static_cast<void>(frame.slider("the wind's waves", panel.near_settings.wind, 0.0F, 3.0F, "{:.2f}"));
            static_cast<void>(frame.slider("ripples' height", panel.near_settings.ripple_height, 0.0F, 3.0F, "{:.2f}"));
            static_cast<void>(frame.slider("foam", panel.near_settings.foam, 0.0F, 2.0F, "{:.2f}"));
            static_cast<void>(frame.slider("pixels of a triangle", panel.near_settings.triangle_pixels, 2.0F, 40.0F, "{:.0f}"));
            static_cast<void>(frame.slider("triangles a meter beside you", panel.near_settings.sides_a_meter, 0.0F, 32.0F, "{:.0f}"));
        }
        for (const auto& [name, milliseconds] : panel.passes)
        {
            frame.text("{:6.3f} ms  {}", milliseconds, name);
        }
    }
    debug_views_section(frame, water, record, panel.shows_views, panel.views);
    coupling_section(frame, panel.settings.coupling, panel.time_scale);
    if (frame.collapsing_header("Controls"))
    {
        frame.text_unformatted("W A S D: move   Shift: run   Space: jump, swim up   C: dive");
        frame.text_unformatted("right drag, Q E: turn the camera   wheel: closer, farther");
        frame.text_unformatted("F, left click: throw   1-8: what   G: gate   B: waves   L: flood");
        frame.text_unformatted("M: the water's mesh   T: hold how it is cut");
        frame.text_unformatted("K: back to the beach   V: views   H: panel   P: pause   N: step   Esc: quit");
    }
    frame.end_window();
}

// ------------------------------------------------------------------------------------------------- the scripted run

/// The scripted run (--script), a step a frame: the character runs down the beach into the pond and swims, stops in deep water,
/// throws every kind of thing ahead of it; the gate opens; the wave machine starts; every debug view is shown, then none. Then
/// it checks what happened.
class PlaygroundScript
{
public:
    static constexpr std::uint64_t SETTLED = 30;     ///< The character runs north,
    static constexpr std::uint64_t STOP = 420;       ///< and stops,
    static constexpr std::uint64_t THROWS = 480;     ///< then throws a thing every 20 frames,
    static constexpr std::uint64_t THROW_EVERY = 20;
    static constexpr std::uint64_t AFLOAT = 1100;    ///< whose floating is measured (the mean over the frames before: they bob,
    static constexpr std::uint64_t AFLOAT_FRAMES = 100; ///< and what plunged deep comes up slowly);
    static constexpr std::uint64_t GATE = 1120;      ///< the gate opens,
    static constexpr std::uint64_t WAVES = 1200;     ///< the wave machine starts,
    static constexpr std::uint64_t VIEWS = 1560;     ///< the views show,
    static constexpr std::uint64_t NO_VIEWS = 1620;  ///< then none.
    static constexpr std::uint64_t FRAMES = 1700;

    /// Between steps, before frame @p frame's step begins: what it asks for.
    void control(std::uint64_t frame,
                 WaterPlayground& playground,
                 const WaterCharacter& character,
                 PlaygroundPanel& panel,
                 CharacterCommands& commands,
                 ThirdPersonCamera& camera)
    {
        camera.set_angles(0.0F, -0.3F);
        commands = {};
        if (frame >= SETTLED && frame < STOP)
        {
            commands.move = {.x = 0.0F, .y = 1.0F};
            commands.run = true;
        }
        if (frame >= THROWS && frame < THROWS + THROW_EVERY * THROWABLE_COUNT && (frame - THROWS) % THROW_EVERY == 0)
        {
            const auto throwable = static_cast<Throwable>((frame - THROWS) / THROW_EVERY);
            const gfx::Vector3 from = character.position() + gfx::Vector3{0.0F, HEAD + 0.3F, -0.95F};
            const gfx::Vector3 to{from.x + 1.8F * static_cast<float>(std::to_underlying(throwable)), POND_LEVEL, from.z - 9.0F};
            m_thrown[std::to_underlying(throwable)] = playground.throw_object(throwable, from, throwing_velocity(from, to, 10.0F, true));
        }
        panel.settings.gate_open = frame >= GATE;
        panel.settings.waves = frame >= WAVES;
        panel.shows_views = frame >= VIEWS && frame < NO_VIEWS;
        panel.views = frame >= VIEWS && frame < NO_VIEWS ? every_view() : WaterDebugView::NONE;
        if (frame % 10 == 0)
        {
            m_ticket = playground.water().request_samples(std::array{WaterPlayground::spillway_foot(), WaterPlayground::reservoir(), WaterPlayground::waterline()});
        }
    }

    /// Between steps: what the step completed before frame @p frame shows.
    void observe(std::uint64_t frame,
                 const Scene& scene,
                 WaterPlayground& playground,
                 const WaterCharacter& character,
                 const PlaygroundPanel& panel)
    {
        gfx::water::Water& water = playground.water();
        m_motions |= 1U << std::to_underlying(character.motion());
        if (frame > STOP + 40 && frame < THROWS && character.in_water())
        {
            m_share_lowest = std::min(m_share_lowest, character.in_water()->submerged_share);
            m_share_highest = std::max(m_share_highest, character.in_water()->submerged_share);
            m_head_out = std::min(m_head_out, character.position().y + CHARACTER_HALF_HEIGHT + CHARACTER_RADIUS - character.in_water()->surface);
        }
        if (frame > AFLOAT - AFLOAT_FRAMES && frame <= AFLOAT)
        {
            // (Each thing bobs: its mean share over the frames before.)
            for (std::size_t index = 0; index < THROWABLE_COUNT; ++index)
            {
                const std::optional<gfx::water::WaterBodyState> state = water_state_of(water, m_thrown[index]);
                const SceneBody* body = scene.find(m_thrown[index]);
                // (What sank sleeps on the bottom, out of the water's list.)
                const bool on_the_bottom = !state && body != nullptr && !body->awake && body->current.position.y < POND_LEVEL - 0.5F;
                const float share = state ? state->submerged_share : (on_the_bottom ? 1.0F : -1.0F);
                m_afloat[index] = m_afloat[index] < 0.0F || share < 0.0F ? -1.0F : m_afloat[index] + share / static_cast<float>(AFLOAT_FRAMES);
                m_depth[index] = body != nullptr ? body->current.position.y - (state ? state->surface : POND_LEVEL) : 0.0F;
                m_where[index] = body != nullptr ? body->current.position : gfx::Vector3{};
            }
        }
        if (frame == AFLOAT)
        {
            for (const DensityBlock& block : playground.density_blocks())
            {
                const std::optional<gfx::water::WaterBodyState> state = water_state_of(water, block.body);
                m_blocks.push_back({block.density, state ? state->submerged_share : -1.0F});
            }
        }
        const gfx::water::WaterDebugData debug = water.debug_data();
        m_views_shown |= panel.shows_views && debug.views != WaterDebugView::NONE && debug.step > 0;
        m_shown_when_off |= !panel.shows_views && frame > NO_VIEWS + 2 && debug.step != 0;
        m_steps_drawn += water.render_data().tile_count > 0 ? 1U : 0U;
        if (const std::optional<std::vector<gfx::water::WaterSample>> samples = water.samples(m_ticket))
        {
            const gfx::water::WaterSample& foot = (*samples)[0];
            const gfx::water::WaterSample& reservoir = (*samples)[1];
            const gfx::water::WaterSample& waterline = (*samples)[2];
            m_foot_wet_before |= foot.wet && foot.depth > 0.05F && frame < GATE;
            if (foot.wet && foot.depth > 0.05F && frame >= GATE && m_flooded_at == 0)
            {
                m_flooded_at = frame;
            }
            if (frame < GATE)
            {
                m_reservoir_before = reservoir.surface;
            }
            m_reservoir_after = reservoir.surface;
            if (frame >= WAVES + 120)
            {
                m_waterline_low = std::min(m_waterline_low, waterline.surface);
                m_waterline_high = std::max(m_waterline_high, waterline.surface);
            }
        }
    }

    [[nodiscard]] auto checks(const WaterPlayground& playground,
                              const WaterRecord& record) const -> std::vector<ScriptCheck>
    {
        const gfx::water::WaterStatistics water = playground.water().statistics();
        const double missing = record.unexplained() / water.volume;
        const auto seen = [this](CharacterMotion motion) { return (m_motions & (1U << std::to_underlying(motion))) != 0; };
        std::vector<ScriptCheck> checks;
        checks.push_back({.description = "the character walked, waded and swam", .passed = seen(CharacterMotion::WALKING) && seen(CharacterMotion::WADING) && seen(CharacterMotion::SWIMMING),
                          .details = std::format("motions seen: {:05b}", m_motions)});
        checks.push_back({.description = "swimming, it floats with its head out", .passed = m_share_lowest > 0.8F && m_share_highest < 1.0F && m_head_out > 0.0F,
                          .details = std::format("{:.0f} % to {:.0f} % under water, its top {:.2f} m above the surface at the lowest", m_share_lowest * 100.0F, m_share_highest * 100.0F, m_head_out)});
        std::string floating;
        bool floats = true;
        for (std::size_t index = 0; index < THROWABLE_COUNT; ++index)
        {
            const ThrowableInformation information = throwable_information(static_cast<Throwable>(index));
            const float expected = floating_share(information.density);
            const bool right = expected < 1.0F ? std::abs(m_afloat[index] - expected) < 0.12F : m_afloat[index] > 0.99F && m_depth[index] < -0.5F;
            floats = floats && right;
            floating += m_afloat[index] >= 0.0F ? std::format("{}{} {:.0f} %", index == 0 ? "" : ", ", information.name, m_afloat[index] * 100.0F)
                                                : std::format("{}{} out of the water at ({:.1f}, {:.1f}, {:.1f})", index == 0 ? "" : ", ", information.name, m_where[index].x,
                                                              m_where[index].y, m_where[index].z);
        }
        checks.push_back({.description = "what it threw floats as deep as its density says, or sinks", .passed = floats, .details = floating});
        std::string blocks;
        bool blocks_right = m_blocks.size() == playground.density_blocks().size();
        for (const auto& [density, share] : m_blocks)
        {
            const float expected = floating_share(density);
            blocks_right = blocks_right && (expected < 1.0F ? std::abs(share - expected) < 0.1F : share > 0.99F);
            blocks += std::format("{}{:.0f}: {:.0f} %", blocks.empty() ? "" : ", ", density, share * 100.0F);
        }
        checks.push_back({.description = "each block of the row floats as deep as its density says", .passed = blocks_right, .details = blocks});
        checks.push_back({.description = "the gate holds the reservoir back, then lets it go down the spillway",
                          .passed = !m_foot_wet_before && m_flooded_at > 0 && m_reservoir_before - m_reservoir_after > 0.1F,
                          .details = std::format("the spillway's foot wet {:.1f} s after it opened; the reservoir from {:.2f} m to {:.2f} m",
                                                 m_flooded_at > 0 ? static_cast<double>(m_flooded_at - GATE) * STEP : -1.0, m_reservoir_before, m_reservoir_after)});
        checks.push_back({.description = "the wave machine's waves run up the beach", .passed = m_waterline_high - m_waterline_low > 0.03F,
                          .details = std::format("the waterline between {:.3f} m and {:.3f} m", m_waterline_low, m_waterline_high)});
        checks.push_back({.description = "the water kept but for what its boundaries give and take", .passed = std::abs(missing) < 1e-4,
                          .details = std::format("{:+.4f} l of {:.0f} m3 unexplained", record.unexplained() * 1000.0, water.volume)});
        checks.push_back({.description = "every cell a number, none drained below nothing", .passed = record.non_finite() == 0 && record.clamped() == 0,
                          .details = std::format("{} and {} cells, {:.1f} m/s at most, {} replays", record.non_finite(), record.clamped(), record.fastest(), record.replays())});
        checks.push_back({.description = "the debug views show while on, nothing once off", .passed = m_views_shown && !m_shown_when_off, .details = {}});
        checks.push_back({.description = "a surface to draw after every step", .passed = m_steps_drawn + 4 >= FRAMES, .details = std::format("{} of {}", m_steps_drawn, FRAMES)});
        return checks;
    }

private:
    std::array<physics::RigidBodyHandle, THROWABLE_COUNT> m_thrown{};
    std::array<float, THROWABLE_COUNT> m_afloat{};
    std::array<float, THROWABLE_COUNT> m_depth{};
    std::array<gfx::Vector3, THROWABLE_COUNT> m_where{};
    std::vector<std::pair<float, float>> m_blocks{};
    std::uint32_t m_motions = 0;
    float m_share_lowest = 1.0F;
    float m_share_highest = 0.0F;
    float m_head_out = 10.0F;
    bool m_views_shown = false;
    bool m_shown_when_off = false;
    std::uint64_t m_steps_drawn = 0;
    gfx::water::WaterSampleTicket m_ticket{};
    bool m_foot_wet_before = false;
    std::uint64_t m_flooded_at = 0;
    float m_reservoir_before = 0.0F;
    float m_reservoir_after = 0.0F;
    float m_waterline_low = 100.0F;
    float m_waterline_high = -100.0F;
};

// ------------------------------------------------------------------------------------------------- the shots

/// A short scripted scene (--shot), the same in every mode: what the character does, where it is seen from, what is thrown.
class PlaygroundShot
{
public:
    static constexpr std::uint64_t SETTLED = 40; ///< Frames before anything moves.
    static constexpr std::uint64_t HELD_AFTER = 130; ///< MESH: frames before the cutting is held.

    /// The frames a shot takes, unless --frames asks for others: the last shows what it is about.
    [[nodiscard]] static constexpr auto frames(Shot shot) -> std::uint64_t
    {
        switch (shot)
        {
            case Shot::SHORE:
                return 480; // (the machine's waves reach the beach)
            case Shot::SPLASH:
                return 160;
            case Shot::MESH:
                return HELD_AFTER + 160; // (the camera backs away, then stays)
            case Shot::OVERVIEW:
                return 260;
            case Shot::WADE:
            case Shot::SWIM:
            case Shot::RIVER:
                break;
        }
        return 200;
    }

    explicit PlaygroundShot(Shot shot)
        : m_shot{shot}
    {
    }

    /// Where the character stands at first.
    [[nodiscard]] auto start() const -> gfx::Vector3
    {
        const auto on_ground = [](float x, float z) { return gfx::Vector3{x, std::max(WaterPlayground::ground(x, z) + CHARACTER_HALF_HEIGHT + CHARACTER_RADIUS, POND_LEVEL - 0.6F), z}; };
        switch (m_shot)
        {
            case Shot::WADE:
            case Shot::MESH:
            case Shot::OVERVIEW:
                return on_ground(-6.0F, 11.5F);
            case Shot::SWIM:
                return on_ground(-6.0F, 2.0F);
            case Shot::SPLASH:
                return on_ground(-6.0F, 13.5F);
            case Shot::SHORE:
                return on_ground(3.0F, 17.6F);
            case Shot::RIVER:
                break;
        }
        return on_ground(-37.0F, -27.5F);
    }

    /// Before frame @p frame's step begins.
    void control(std::uint64_t frame,
                 WaterPlayground& playground,
                 const WaterCharacter& character,
                 PlaygroundPanel& panel,
                 CharacterCommands& commands,
                 ThirdPersonCamera& camera) const
    {
        commands = {};
        const bool moving = frame >= SETTLED;
        const auto seconds = static_cast<float>(frame - std::min(frame, SETTLED)) * STEP;
        switch (m_shot)
        {
            case Shot::WADE:
                // Along the beach, in water to the knees.
                camera.set_angles(0.55F, -0.33F);
                camera.set_distance(4.2F);
                commands.move = moving ? gfx::Vector2{.x = 0.9F, .y = 0.45F} : gfx::Vector2{};
                break;
            case Shot::SWIM:
                // A wide turn in deep water.
                camera.set_angles(0.35F, -0.42F);
                camera.set_distance(5.0F);
                commands.move = moving ? gfx::Vector2{.x = std::cos(0.45F * seconds), .y = std::sin(0.45F * seconds) + 0.2F} : gfx::Vector2{};
                commands.run = true;
                break;
            case Shot::SPLASH:
                camera.set_angles(0.25F, -0.40F);
                camera.set_distance(4.4F);
                if (moving && (frame - SETTLED) % 35 == 0 && (frame - SETTLED) / 35 < 5)
                {
                    constexpr std::array THROWN{Throwable::CRATE, Throwable::STONE, Throwable::BEACH_BALL, Throwable::LOG, Throwable::CRATE};
                    const std::uint64_t index = (frame - SETTLED) / 35;
                    const gfx::Vector3 from = character.position() + gfx::Vector3{0.0F, HEAD + 0.3F, -0.6F};
                    const gfx::Vector3 to{from.x + 0.9F + 0.6F * static_cast<float>(index % 3), POND_LEVEL, from.z - 1.4F - 0.9F * static_cast<float>(index % 2)};
                    static_cast<void>(playground.throw_object(THROWN[index], from, throwing_velocity(from, to, 6.5F)));
                }
                break;
            case Shot::SHORE:
                camera.set_angles(1.15F, -0.24F);
                camera.set_distance(4.5F);
                panel.settings.waves = true;
                break;
            case Shot::RIVER:
                camera.set_angles(0.5F, -0.35F);
                camera.set_distance(5.0F);
                break;
            case Shot::MESH:
            {
                // The camera comes closer behind the wading character (the window's triangles are cut finer and finer); then the
                // cutting is held, and the camera rises and backs away to look at it.
                const bool held = frame >= HELD_AFTER;
                const float closer = std::clamp(static_cast<float>(frame) / static_cast<float>(HELD_AFTER - 10), 0.0F, 1.0F);
                const float away = std::clamp((static_cast<float>(frame) - static_cast<float>(HELD_AFTER)) / 90.0F, 0.0F, 1.0F);
                const float rise = away * away * (3.0F - 2.0F * away);
                camera.set_angles(0.55F, held ? std::lerp(-0.30F, -0.90F, rise) : std::lerp(-0.42F, -0.30F, closer));
                camera.set_distance(held ? std::lerp(3.2F, 15.0F, rise) : std::lerp(11.0F, 3.2F, closer));
                commands.move = moving && !held ? gfx::Vector2{.x = 0.9F, .y = 0.45F} : gfx::Vector2{};
                panel.near_settings.hold_cutting = held;
                panel.near_settings.mesh = panel.near_settings.mesh == NearWaterMesh::HIDDEN ? NearWaterMesh::DRAWN : panel.near_settings.mesh;
                break;
            }
            case Shot::OVERVIEW:
                // From high above, the character running into the pond: the finest triangles go along with them.
                camera.set_angles(0.35F, -0.72F);
                camera.set_distance(38.0F);
                commands.move = moving ? gfx::Vector2{.x = 0.25F, .y = 1.0F} : gfx::Vector2{};
                commands.run = true;
                panel.near_settings.mesh = panel.near_settings.mesh == NearWaterMesh::HIDDEN ? NearWaterMesh::DRAWN : panel.near_settings.mesh;
                break;
        }
    }

private:
    Shot m_shot;
};

// ------------------------------------------------------------------------------------------------- the profile

/// --profile: what the profiler recorded of the water, pass by pass on the GPU and its planning on the CPU.
void
print_profile(const gfx::profiler::Report& report,
              std::uint32_t steps_per_frame)
{
    const auto frames = static_cast<double>(std::max<std::uint64_t>(report.frames, 1) * steps_per_frame);
    double gpu_total = 0.0;
    std::println("the water's passes on the GPU (ms a step, times a step), {} steps:", report.frames * steps_per_frame);
    for (const gfx::profiler::StageReport& stage : report.gpu_stages)
    {
        if (stage.name.contains("water"))
        {
            gpu_total += stage.total;
            std::println("    {:<36} {:7.3f}  x {:.1f}", stage.name, stage.total * 1e-6 / frames, static_cast<double>(stage.calls) / frames);
        }
    }
    std::println("    {:<36} {:7.3f}", "together", gpu_total * 1e-6 / frames);
    double cpu_total = 0.0;
    std::println("the water's planning on the CPU (ms a step):");
    for (const gfx::profiler::StageReport& stage : report.stages)
    {
        if (stage.name.contains("water"))
        {
            cpu_total += stage.total;
            std::println("    {:<46} {:7.3f}", stage.name, stage.total * 1e-6 / frames);
        }
    }
    std::println("    {:<46} {:7.3f}", "together", cpu_total * 1e-6 / frames);
}

// ------------------------------------------------------------------------------------------------- the program

/// --profile: a profiler frame for the scope of a frame of the program.
class ProfiledFrame
{
public:
    ProfiledFrame(gfx::profiler::Profiler* recorder,
                  gfx::profiler::SessionHandle session)
        : m_recorder{recorder}
        , m_session{session}
    {
        if (m_recorder != nullptr)
        {
            m_recorder->begin_frame(m_session);
        }
    }

    ProfiledFrame(const ProfiledFrame&) = delete;
    auto operator=(const ProfiledFrame&) -> ProfiledFrame& = delete;

    ~ProfiledFrame()
    {
        if (m_recorder != nullptr)
        {
            static_cast<void>(m_recorder->end_frame(m_session));
        }
    }

private:
    gfx::profiler::Profiler* m_recorder = nullptr;
    gfx::profiler::SessionHandle m_session{};
};

auto
run(Options options) -> int
{
    // ---------------------------------------------------------------------------------- the window

    const std::vector<platform::PlatformBackendKind> backends = platform::available_platform_backends();
    if (backends.empty())
    {
        std::println(std::cerr, "no platform backend is available: {}", platform::platform_backend_availability(platform::PlatformBackendKind::SDL3).reason);
        return 1;
    }
    // (The stress test measures the water as it always was, unless asked.)
    options.near_mode = options.near_asked.value_or(options.layout == PlaygroundLayout::STRESS ? NearMode::OFF : NearMode::VISUAL);
    if (options.shot)
    {
        options.frames = options.frames.value_or(PlaygroundShot::frames(*options.shot));
        options.measure_after = options.measure_after.value_or(PlaygroundShot::SETTLED);
        options.panel = false;
    }
    if (options.script)
    {
        options.frames = std::max(options.frames.value_or(0), (PlaygroundScript::FRAMES + options.fast - 1) / options.fast);
    }
    const std::unique_ptr<platform::Platform> host = platform::create_platform(options.backend.value_or(backends.front()), {.application_name = TITLE});
    platform::WindowDescription window_description;
    window_description.title = TITLE;
    window_description.size = options.size;
    window_description.minimum_size = gfx::Extent{.width = 480, .height = 270, .depth = 1};
    window_description.surface_api = platform::SurfaceApi::VULKAN;
    if (options.frames)
    {
        window_description.flags &= ~platform::WindowFlag::FOCUS_ON_SHOW; // automated runs leave the focus where it is
    }
    const std::unique_ptr<platform::Window> window = host->create_window(window_description);

    // ---------------------------------------------------------------------------------- the GPU

    ValidationErrors validation_errors;
    const std::unique_ptr<gfx::Instance> instance = gfx::create_instance(
        gfx::BackendKind::VULKAN, {.application_name = TITLE,
                                   .enable_validation = options.validation,
                                   .debug_message_severities = gfx::DebugMessageSeverity::WARNING | gfx::DebugMessageSeverity::CRITICAL,
                                   .debug_callback = [&validation_errors](const gfx::DebugMessage& message) { validation_errors.report(message); }});
    gfx::PhysicalDevice& physical_device = options.physical_device ? instance->physical_device(*options.physical_device) : instance->select_physical_device();
    static constexpr std::array QUEUES{gfx::QueueRequest{.type = gfx::QueueType::GRAPHICS, .count = 1, .priority = 1.0F},
                                       gfx::QueueRequest{.type = gfx::QueueType::COMPUTE, .count = 1, .priority = 1.0F}};
    const std::unique_ptr<gfx::Device> device = physical_device.create_device({.queues = QUEUES, .debug_name = "playground device"});
    gfx::Queue& queue = device->queue(gfx::QueueType::GRAPHICS);

    const gfx::SurfaceSupport support = physical_device.surface_support(window->native_handle());
    const bool capturing = options.capture.has_value() && gfx::has_all(support.supported_usage, gfx::ImageUsage::TRANSFER_SOURCE);
    if (options.capture && !capturing)
    {
        std::println(std::cerr, "the window's images cannot be copied: no capture");
    }
    platform::WindowSwapchain presentation{*device, *window,
                                           {.format = choose_format(support),
                                            .usage = capturing ? gfx::ImageUsage::COLOR_ATTACHMENT | gfx::ImageUsage::TRANSFER_SOURCE : gfx::ImageUsage::COLOR_ATTACHMENT,
                                            .debug_name = "playground swapchain"}};
    const gfx::DeviceLimits& limits = physical_device.properties().limits;
    const gfx::SampleCount samples = gfx::has_all(limits.color_sample_counts, gfx::SampleCount::FOUR) && gfx::has_all(limits.depth_sample_counts, gfx::SampleCount::FOUR)
                                         ? gfx::SampleCount::FOUR
                                         : gfx::SampleCount::ONE;
    gfx::FrameTimeline timeline{*device, FRAMES_IN_FLIGHT};
    gfx::FrameCommandPools command_pools{*device, {.queue_type = gfx::QueueType::GRAPHICS, .debug_name = "playground commands"}, timeline.timeline(), FRAMES_IN_FLIGHT};
    SceneRenderer renderer{*device, {.color_format = presentation.format(), .samples = samples, .frames_in_flight = FRAMES_IN_FLIGHT, .frame_bytes = 24ULL << 20U}};
    WaterRenderer water_renderer{*device, {.color_format = presentation.format(), .depth_format = renderer.depth_format(), .samples = samples}};

    gfx::ui::UiWindowServices ui_services{*host, *window};
    gfx::ui::UiContext ui{{.services = &ui_services}};
    ui.load_font(gfx::ui::FontAtlas::load(sandbox_font), INTERFACE_FONT_SIZE);
    gfx::ui::UiPlatformInput ui_input{*window};
    gfx::ui::UiRenderer ui_renderer{*device, ui.fonts(), {.color_format = presentation.format(), .frames_in_flight = FRAMES_IN_FLIGHT}};
    std::println("{} window on '{}': {}x{} pixels, {}x MSAA; GPU physics with {} substeps", host->backend(), physical_device.properties().name, presentation.extent().width,
                 presentation.extent().height, std::to_underlying(samples), options.sub_steps);

    // ---------------------------------------------------------------------------------- the scene

    const std::unique_ptr<camera::Camera> view_camera = camera::create_camera(
        {.projection = camera::PerspectiveProjection{.vertical_field_of_view = FIELD_OF_VIEW, .aspect_ratio = 16.0F / 9.0F, .near_plane = NEAR_PLANE, .far_plane = camera::INFINITE_FAR_PLANE},
         .clip = {.reversed_depth = true, .y_axis = camera::NormalizedDeviceYAxis::DOWN}});
    physics::ThreadTaskScheduler scheduler{options.threads};
    Scene scene{physics::PhysicsBackendKind::GPU_XPBD, scheduler, [&](physics::PhysicsWorldDescription description, physics::PhysicsBackendKind) {
                    description.solver.sub_steps = options.sub_steps;
                    return gpu::create_physics_world(description, *device);
                }};
    gpu::GpuWorldServices& services = *gpu::gpu_world_services(scene.world());
    const std::optional<PlaygroundShot> shot = options.shot ? std::optional{PlaygroundShot{*options.shot}} : std::nullopt;
    WaterPlayground playground{scene, options.layout, {.refined = options.near_mode == NearMode::SIMULATED ? options.refined : 0U, .focus_radius = options.focus, .radius = options.finest_radius}};
    playground.water().set_rendering(true);
    WaterCharacter character{scene, shot ? shot->start() : WaterPlayground::start()};
    playground.set_character(character.body());
    ThirdPersonCamera follower;
    if (samples == gfx::SampleCount::ONE || !device->enabled(gfx::DeviceFeature::TESSELLATION_SHADER))
    {
        std::println(std::cerr, "the near water needs multisampling and tessellation shaders, which this device lacks: the simulation's cells are drawn as they are");
        options.near_mode = NearMode::OFF;
    }
    NearWater near_water{*device,
                         {.color_format = presentation.format(),
                          .depth_format = renderer.depth_format(),
                          .samples = samples,
                          .frames_in_flight = FRAMES_IN_FLIGHT,
                          .domain = playground.water().domain(),
                          .cell_size = playground.water().description().finest_cell_size}};
    const auto nose = physics::make_shape(physics::SphereShape{.radius = 0.07F});
    const auto hat = physics::make_shape(physics::CylinderShape{.half_height = 0.05F, .radius = 0.2F});
    std::println("the {}: {} bodies, water of {:.0f} x {:.0f} m in cells of {} m to {} m", options.layout == PlaygroundLayout::STRESS ? "stress test" : "playground",
                 scene.bodies().size(), playground.water().domain().size_x, playground.water().domain().size_z, playground.water().description().finest_cell_size,
                 playground.water().description().finest_cell_size * static_cast<float>(1U << playground.water().description().coarsest_level));

    PlaygroundPanel panel{.near_mode = options.near_mode,
                          .near_settings = {.ripples = options.ripples.value_or(options.near_mode != NearMode::SIMULATED),
                                            .mesh = options.mesh,
                                            .triangle_pixels = options.triangle_pixels.value_or(NearWaterSettings{}.triangle_pixels),
                                            .sides_a_meter = options.sides_a_meter.value_or(NearWaterSettings{}.sides_a_meter)},
                          .shows_views = options.views != WaterDebugView::NONE, .views = options.views, .shown = options.panel};
    if (options.layout == PlaygroundLayout::STRESS)
    {
        panel.settings.discharge = FLOOD_DISCHARGE;
        panel.settings.waves = true;
    }
    const std::uint64_t measured_after = options.measure_after.value_or(MEASURED_AFTER);
    WaterRecord record;
    record.measure_after(measured_after);
    std::optional<PlaygroundScript> script{};
    if (options.script)
    {
        script.emplace();
    }

    // --profile: frames recorded once the scene has settled.
    std::unique_ptr<gfx::profiler::Profiler> recorder;
    gfx::profiler::SessionHandle session{};
    if (options.profile && !gfx::profiler::PROFILER_ENABLED)
    {
        std::println(std::cerr, "--profile needs a build with the profiler (GFX_PROFILER on): nothing is recorded");
        options.profile = false;
    }
    if (options.profile)
    {
        recorder = gfx::profiler::create_profiler({.ring_capacity = 1U << 21U});
        gfx::profiler::set_current_profiler(recorder.get());
        gfx::profiler::set_thread_name("playground main");
    }

    // ---------------------------------------------------------------------------------- the loop

    platform::InputSystem input{INPUT};
    const platform::ContextActivation context = input.activate_context("playground"_context);
    std::uint64_t presented = 0;
    std::uint64_t frame_index = 0;
    std::uint64_t last_submitted = 0;
    double frame_seconds = 0.0;
    std::vector<float> frame_milliseconds;
    std::vector<float> work_milliseconds;
    std::vector<float> display_milliseconds;
    std::vector<float> drawing_milliseconds;
    FrameParts parts{};
    FrameParts waited{};
    gfx::GpuProfiler drawing_timer{*device, FRAMES_IN_FLIGHT, 16};
    std::vector<std::pair<std::string, std::vector<float>>> pass_milliseconds; // (in the order they run)
    const auto since = [](std::chrono::steady_clock::time_point start) {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    };
    bool running = true;
    bool ui_wants_mouse = false;
    bool ui_wants_keyboard = false;
    physics::RigidBodyHandle last_thrown{};
    auto previous_time = std::chrono::steady_clock::now();
    double time = 0.0;
    while (running && (!options.frames || presented < *options.frames))
    {
        if (options.profile && frame_index >= PROFILED_AFTER && !session.is_valid())
        {
            session = recorder->create_session({.name = "water playground", .frames = PROFILED_FRAMES});
        }
        const ProfiledFrame profiled{session.is_valid() ? recorder.get() : nullptr, session};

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
        const gfx::GpuTiming* drawn = drawing_timer.timings().empty() ? nullptr : &drawing_timer.timings().front();
        parts = {.display = waited.display,
                 .step = waited.step,
                 .gpu = waited.gpu,
                 .work = std::max(0.0, frame_seconds * 1000.0 - waited.display - waited.step - waited.gpu),
                 .drawing = drawn != nullptr ? drawn->milliseconds : 0.0};
        waited = {};
        if (presented > measured_after)
        {
            frame_milliseconds.push_back(static_cast<float>(frame_seconds * 1000.0));
            work_milliseconds.push_back(static_cast<float>(parts.work));
            display_milliseconds.push_back(static_cast<float>(parts.display));
            if (drawn != nullptr)
            {
                drawing_milliseconds.push_back(static_cast<float>(parts.drawing));
                for (const gfx::GpuTiming& pass : drawing_timer.timings().subspan(1))
                {
                    auto found = std::ranges::find(pass_milliseconds, pass.name, &std::pair<std::string, std::vector<float>>::first);
                    if (found == pass_milliseconds.end())
                    {
                        found = pass_milliseconds.insert(pass_milliseconds.end(), {std::string{pass.name}, {}});
                    }
                    found->second.push_back(static_cast<float>(pass.milliseconds));
                }
            }
        }
        panel.passes.clear();
        for (const gfx::GpuTiming& pass : drawing_timer.timings())
        {
            panel.passes.emplace_back(pass.name, pass.milliseconds);
        }
        const double advanced = options.frames && !options.real_time ? static_cast<double>(STEP) : frame_seconds;
        time += advanced;

        // What the player asks for (the script asks instead in scripted runs).
        CharacterCommands commands{};
        bool throw_now = false;
        if (!ui_wants_keyboard && !script)
        {
            commands.move = frame.get_action_value_2d("move"_action);
            commands.run = frame.is_action_pressed("run"_action);
            commands.jump = frame.was_action_just_pressed("jump"_action);
            commands.rise = frame.is_action_pressed("jump"_action);
            commands.dive = frame.is_action_pressed("dive"_action);
            follower.turn({.x = static_cast<float>(advanced) * KEY_TURN_RADIANS * frame.get_action_value("turn_keys"_action), .y = 0.0F});
            panel.shows_views ^= frame.was_action_just_pressed("views"_action);
            if (frame.was_action_just_pressed("mesh"_action))
            {
                panel.near_settings.mesh = static_cast<NearWaterMesh>((std::to_underlying(panel.near_settings.mesh) + 1) % NEAR_MESHES.size());
            }
            panel.near_settings.hold_cutting ^= frame.was_action_just_pressed("hold_cutting"_action);
            panel.shown ^= frame.was_action_just_pressed("panel"_action);
            panel.paused ^= frame.was_action_just_pressed("pause"_action);
            panel.step_once |= panel.paused && frame.was_action_just_pressed("step"_action);
            panel.settings.gate_open ^= frame.was_action_just_pressed("gate"_action);
            panel.settings.waves ^= frame.was_action_just_pressed("waves"_action);
            panel.respawn |= frame.was_action_just_pressed("respawn"_action);
            if (frame.was_action_just_pressed("flood"_action))
            {
                panel.settings.discharge = panel.settings.discharge >= FLOOD_DISCHARGE ? SPRING_DISCHARGE : FLOOD_DISCHARGE;
            }
            for (std::size_t index = 0; index < THROWABLE_COUNT; ++index)
            {
                if (frame.was_action_just_pressed(CHOOSE_ACTIONS[index]))
                {
                    panel.chosen = static_cast<Throwable>(index);
                }
            }
            throw_now = frame.was_action_just_pressed("throw"_action);
        }
        if (!ui_wants_mouse && !script)
        {
            if (frame.is_action_pressed("turn"_action))
            {
                follower.turn({.x = frame.get_action_value("look_x"_action) * TURN_RADIANS_PER_PIXEL, .y = -frame.get_action_value("look_y"_action) * TURN_RADIANS_PER_PIXEL});
            }
            follower.zoom(frame.get_action_value("wheel"_action));
            throw_now = throw_now || frame.was_action_just_pressed("throw_click"_action);
        }

        // Once the step begun last frame completed: the camera (its rays), the character's forces, the throws, the playground's
        // edits, the script; what that step left of the water to draw; the next step.
        const gfx::Extent extent = presentation.extent();
        if (extent.width > 0 && extent.height > 0)
        {
            view_camera->set_aspect_ratio(static_cast<float>(extent.width) / static_cast<float>(extent.height));
        }
        // (--fast: a scripted run's frames take several steps each, the frame drawn after the last.)
        gfx::water::Water& water = playground.water();
        gfx::Vector3 head{};
        gfx::Vector3 aimed{};
        gfx::Vector3 hand{};
        gfx::Vector3 throwing{};
        float facing = 0.0F;
        gfx::water::WaterRenderData shown{};
        gfx::water::WaterDebugData debug{};
        physics::DebugLines debug_lines;
        gfx::TimelineSemaphoreWait step_done{};
        const std::uint32_t repeats = options.frames ? options.fast : 1U;
        for (std::uint32_t repeat = 0; repeat < repeats; ++repeat)
        {
            if (repeat > 0)
            {
                commands.jump = false;
                throw_now = false;
            }
            const auto step_wait = std::chrono::steady_clock::now();
            scene.finish();
            waited.step += since(step_wait);
            record.add(water.statistics(), scene.statistics());
            if (script)
            {
                script->observe(frame_index, scene, playground, character, panel);
                script->control(frame_index, playground, character, panel, commands, follower);
            }
            if (shot)
            {
                shot->control(frame_index, playground, character, panel, commands, follower);
            }
            if (panel.respawn)
            {
                character.put(WaterPlayground::start());
                panel.respawn = false;
            }
            const SceneBody* drawn_character = scene.find(character.body());
            head = (drawn_character != nullptr ? scene.drawn_pose(*drawn_character).position : character.position()) + gfx::Vector3{0.0F, HEAD, 0.0F};
            const std::optional<gfx::water::WaterBodyState>& in_water = character.in_water();
            follower.update(*view_camera, scene.world(), head, in_water ? std::optional{in_water->surface} : std::nullopt, static_cast<float>(advanced));
            character.update(commands, follower.yaw(), water);
            aimed = follower.aim(*view_camera, scene.world());
            facing = character.facing();
            hand = head + gfx::Vector3{-std::sin(facing) * 0.55F, 0.25F, -std::cos(facing) * 0.55F};
            throwing = throwing_velocity(hand, aimed, THROW_SPEED);
            if (throw_now)
            {
                last_thrown = playground.throw_object(panel.chosen, hand, throwing + gfx::Vector3{character.velocity().x, 0.0F, character.velocity().z});
            }
            playground.update(panel.settings);
            playground.seen_from(character.position());
            water.set_debug_enabled(panel.shows_views);
            water.set_debug_view(every_view() & ~panel.views, false);
            water.set_debug_view(panel.views, true);
            shown = water.render_data();
            debug = water.debug_data();
            debug_lines = water.debug_lines();
            step_done = services.step_signal();
            if (last_submitted > 0)
            {
                services.wait_before_next_step(timeline.timeline().handle(), last_submitted);
            }
            scene.clear_events();
            if (!panel.paused)
            {
                scene.advance(advanced * static_cast<double>(panel.time_scale));
            }
            else if (panel.step_once)
            {
                scene.step_once();
            }
            else
            {
                scene.hold();
            }
            panel.step_once = false;
            ++frame_index;
        }

        const auto acquiring = std::chrono::steady_clock::now();
        const std::optional<platform::SwapchainFrame> image = presentation.acquire();
        waited.display += since(acquiring);
        if (!image)
        {
            continue;
        }
        const auto gpu_wait = std::chrono::steady_clock::now();
        const std::uint64_t frame_number = timeline.begin_frame();
        command_pools.begin_frame(frame_number);
        waited.gpu += since(gpu_wait);
        renderer.begin_frame(frame_number);
        ui_renderer.begin_frame(frame_number);

        // The bodies; the character's face and hat (it looks where it goes); the throw's arc and where it lands; the views' lines.
        const std::vector<physics::RigidBodyHandle> stirring = (debug.views & WaterDebugView::RIPPLES) != WaterDebugView::NONE ? bodies_stirring(scene, water) : std::vector<physics::RigidBodyHandle>{};
        for (const SceneBody& body : scene.bodies())
        {
            const gfx::Transform pose = scene.drawn_pose(body);
            const std::uint32_t flags = body.flags | (std::ranges::contains(stirring, body.body->handle()) ? INSTANCE_HIGHLIGHT : 0U);
            for (const SceneCollider& collider : body.colliders)
            {
                renderer.add(collider.shape, pose * collider.pose, body.color, flags);
            }
        }
        const gfx::Vector3 face{-std::sin(facing), 0.0F, -std::cos(facing)};
        renderer.add(nose, {.position = head + gfx::Vector3{0.0F, -0.08F, 0.0F} + face * (CHARACTER_RADIUS + 0.02F)}, {.red = 240, .green = 200, .blue = 160});
        renderer.add(hat, {.position = head + gfx::Vector3{0.0F, 0.2F, 0.0F}}, {.red = 40, .green = 60, .blue = 120});
        gfx::physics::DebugLines& lines = renderer.lines();
        gfx::Vector3 point = hand;
        gfx::Vector3 velocity = throwing;
        for (int segment = 0; segment < 60 && point.y > -4.0F && !shot; ++segment)
        {
            const gfx::Vector3 next = point + velocity * 0.04F + gfx::Vector3{0.0F, -0.5F * 9.81F * 0.0016F, 0.0F};
            velocity.y -= 9.81F * 0.04F;
            lines.add_line(point, next, {.red = 255, .green = 220, .blue = 60, .alpha = 255});
            point = next;
            if (gfx::length(point - aimed) < 0.3F)
            {
                break;
            }
        }
        if (!shot)
        {
            lines.add_cross(aimed, 0.3F, {.red = 255, .green = 80, .blue = 60, .alpha = 255});
        }
        const std::span<const physics::DebugLineVertex> water_lines = debug_lines.vertices();
        for (std::size_t index = 0; index + 1 < water_lines.size(); index += 2)
        {
            lines.add_line(water_lines[index].position, water_lines[index + 1].position, water_lines[index].color);
        }

        gfx::ui::UiFrame& ui_frame = ui.begin_frame(ui_input.frame_input(time));
        if (panel.shown)
        {
            playground_panel(ui_frame, scene, playground, character, record, frame_seconds, parts, physical_device.properties().name, last_thrown, panel);
        }
        if (!shot)
        {
            // The cross in the screen's middle the throws aim at.
            const gfx::Vector2 middle{.x = 0.5F * ui_frame.display_size().x, .y = 0.5F * ui_frame.display_size().y};
            gfx::ui::DrawList& overlay = ui_frame.foreground_draw_list();
            constexpr gfx::ui::Color CROSS{.red = 1.0F, .green = 1.0F, .blue = 1.0F, .alpha = 0.8F};
            overlay.add_line({.x = middle.x - 8.0F, .y = middle.y}, {.x = middle.x + 8.0F, .y = middle.y}, CROSS, 1.5F);
            overlay.add_line({.x = middle.x, .y = middle.y - 8.0F}, {.x = middle.x, .y = middle.y + 8.0F}, CROSS, 1.5F);
        }
        static_cast<void>(ui.end_frame());
        ui_wants_mouse = ui.wants_mouse();
        ui_wants_keyboard = ui.wants_keyboard();
        const gfx::ui::UiDrawData& ui_data = ui.draw_data();

        // The scene's pass with the water in it, the UI's over it, the hand-over to presentation.
        const bool capture_now = options.capture_every   ? presented % *options.capture_every == 0
                                 : options.capture_frame ? presented == *options.capture_frame : options.frames && presented + 1 == *options.frames;
        std::unique_ptr<gfx::Buffer> readback{};
        gfx::CommandBuffer& commands_buffer = command_pools.command_buffer();
        {
            gfx::GraphicsRecorder recorder_commands{commands_buffer};
            drawing_timer.begin_frame(frame_number, recorder_commands);
            const gfx::GpuProfilerScope<gfx::QueueType::GRAPHICS> drawing = drawing_timer.scope(recorder_commands, "the frame's drawing");
            const std::array to_attachment{gfx::image_barrier(image->image.image, gfx::ResourceState::UNDEFINED, gfx::ResourceState::COLOR_ATTACHMENT_WRITE)};
            recorder_commands.barrier({.image_barriers = to_attachment});
            renderer.prepare(recorder_commands);
            ui_renderer.prepare(recorder_commands, ui_data);
            const camera::Camera& eye = *view_camera;
            const gfx::Matrix4 view_projection = eye.view_projection();
            const auto draw_simulated = [&](gfx::RenderingCommands& pass, bool surface) {
                water_renderer.draw(pass, shown, debug,
                                    {.view_projection = view_projection,
                                     .eye = eye.position(),
                                     .seconds = static_cast<float>(time),
                                     .relief = panel.relief,
                                     .surface = surface,
                                     .curtains = panel.curtains});
            };
            SceneView view{.view_projection = view_projection, .background = {0.42F, 0.58F, 0.74F, 1.0F}};
            // (A heatmap covers the simulation's cells: they are drawn as they are.)
            const bool near = panel.near_mode != NearMode::OFF && panel.surface && debug.heatmap == WaterDebugView::NONE && shown.tile_count > 0;
            const bool shows_cells = !near && panel.near_settings.mesh != NearWaterMesh::HIDDEN && shown.tile_count > 0;
            const std::vector<gfx::water::WaterBodyState> bodies_in_water = water.bodies();
            const MovingBodies moving{scene};
            const NearWaterView near_view{.view_projection = view_projection,
                                          .inverse_view_projection = eye.inverse_view_projection(),
                                          .eye = eye.position(),
                                          .forward = eye.forward(),
                                          .near_plane = NEAR_PLANE,
                                          .pixels_per_meter = 0.5F * static_cast<float>(extent.height) / std::tan(0.5F * FIELD_OF_VIEW),
                                          .player = character.position(),
                                          .background = {view.background[0], view.background[1], view.background[2]},
                                          .seconds = time,
                                          .advanced = panel.paused ? 0.0 : advanced * static_cast<double>(static_cast<float>(repeats) * panel.time_scale),
                                          .around = moving.bodies,
                                          .bodies = bodies_in_water};
            if (near)
            {
                NearWaterSettings near_settings = panel.near_settings;
                near_settings.window = panel.near_mode != NearMode::SHADING;
                near_settings.relief = panel.relief;
                near_water.prepare(recorder_commands, frame_number, shown, near_view, near_settings, &drawing_timer);
                view.timer = &drawing_timer;
                view.draw_over = [&](gfx::RenderingCommands& pass, const SceneBehind& behind) {
                    near_water.draw(pass, {.color = gfx::SampledImageIndex{behind.color}, .depth = gfx::SampledImageIndex{behind.depth}, .extent = behind.extent});
                    draw_simulated(pass, false);
                };
            }
            else
            {
                if (shows_cells)
                {
                    // (The old look's mesh: the simulation's own.)
                    NearWaterSettings mesh_only = panel.near_settings;
                    mesh_only.window = false;
                    mesh_only.spray = false;
                    near_water.prepare(recorder_commands, frame_number, shown, near_view, mesh_only);
                }
                view.draw_more = [&](gfx::RenderingCommands& pass) {
                    draw_simulated(pass, panel.surface && (!shows_cells || panel.near_settings.mesh != NearWaterMesh::ALONE));
                    if (shows_cells)
                    {
                        near_water.draw_mesh(pass, extent);
                    }
                };
            }
            renderer.render(recorder_commands, image->image.view, extent, view);
            const std::array to_interface{gfx::image_barrier(image->image.image, gfx::ResourceState::COLOR_ATTACHMENT_WRITE, gfx::ResourceState::COLOR_ATTACHMENT_READ_WRITE)};
            recorder_commands.barrier({.image_barriers = to_interface});
            {
                const std::array attachments{gfx::ColorAttachment{.view = image->image.view, .load = gfx::LoadOperation::LOAD}};
                gfx::RenderingScope scope = recorder_commands.begin_rendering(
                    {.area = {.width = extent.width, .height = extent.height}, .color_attachments = attachments, .debug_name = "playground interface"});
                ui_renderer.record(scope, ui_data);
            }
            gfx::ResourceState left = gfx::ResourceState::COLOR_ATTACHMENT_READ_WRITE;
            if (capture_now && capturing)
            {
                readback = device->create_buffer({.size = std::uint64_t{extent.width} * extent.height * 4,
                                                  .usage = gfx::BufferUsage::TRANSFER_DESTINATION,
                                                  .location = gfx::MemoryLocation::HOST_READBACK,
                                                  .debug_name = "playground capture"});
                const std::array to_copy{gfx::image_barrier(image->image.image, left, gfx::ResourceState::TRANSFER_SOURCE)};
                recorder_commands.barrier({.image_barriers = to_copy});
                const std::array regions{gfx::BufferImageCopyRegion{.image_extent = extent}};
                recorder_commands.copy_image_to_buffer(image->image.image, gfx::ImageLayout::TRANSFER_SOURCE, readback->handle(), regions);
                const std::array to_host{gfx::buffer_barrier(readback->handle(), gfx::ResourceState::TRANSFER_DESTINATION, gfx::ResourceState::HOST_READ)};
                recorder_commands.barrier({.buffer_barriers = to_host});
                left = gfx::ResourceState::TRANSFER_SOURCE;
            }
            const std::array to_present{gfx::image_barrier(image->image.image, left, gfx::ResourceState::PRESENT)};
            recorder_commands.barrier({.image_barriers = to_present});
        }

        // Submit: after the step whose water it draws.
        const std::array command_buffers{commands_buffer.handle()};
        const std::array waits{gfx::SemaphoreWait{.semaphore = image->acquired}};
        const std::array signals{gfx::SemaphoreSignal{.semaphore = image->rendered}};
        const std::array timeline_waits{step_done};
        const std::array timeline_signals{timeline.frame_signal()};
        const std::array batches{gfx::SubmitDescription{
            .command_buffers = command_buffers, .waits = waits, .timeline_waits = timeline_waits, .signals = signals, .timeline_signals = timeline_signals}};
        queue.submit(batches);
        last_submitted = frame_number;
        const auto presenting = std::chrono::steady_clock::now();
        static_cast<void>(presentation.present(queue, *image));
        waited.display += since(presenting);
        ++presented;
        if (readback != nullptr)
        {
            device->wait_idle();
            readback->invalidate_mapped_range();
            std::filesystem::path file = *options.capture;
            if (options.capture_every)
            {
                file.replace_filename(std::format("{}_{:05}{}", file.stem().string(), presented - 1, file.extension().string()));
            }
            write_capture(file.string(), readback->mapped_elements<std::uint32_t>(), extent,
                          presentation.format() == gfx::Format::B8G8R8A8_SRGB || presentation.format() == gfx::Format::B8G8R8A8_UNORM);
            std::println("captured frame {} into {}", presented - 1, file.string());
        }
    }

    // The step in flight and the GPU finish before anything is destroyed.
    scene.finish();
    device->wait_idle();
    record.add(playground.water().statistics(), scene.statistics());
    const gfx::water::WaterStatistics last = playground.water().statistics();
    const auto [water_middle, water_high] = middle_and_high(record.measured());
    const auto [step_middle, step_high] = middle_and_high(record.steps_measured());
    const auto [frame_middle, frame_high] = middle_and_high(frame_milliseconds);
    const auto [work_middle, work_high] = middle_and_high(work_milliseconds);
    const auto [display_middle, display_high] = middle_and_high(display_milliseconds);
    const auto [drawing_middle, drawing_high] = middle_and_high(drawing_milliseconds);
    std::println("{} frames presented, {} steps, {} bodies ({} thrown), {} validation errors", presented, scene.step_count(), scene.bodies().size(), playground.thrown_count(),
                 validation_errors.count());
    std::println("water: {:.2f} m3 in {} tiles ({} at most, {} finest now, {} still), {} bodies in it, {} updates a substep at most, {} replays; {:+.3f} l unexplained", last.volume,
                 last.active_tiles, record.most_tiles(), last.level_tiles[0], last.still_tiles, last.bodies, record.most_updates(), record.replays(), record.unexplained() * 1000.0);
    std::println("GPU: water {:.2f} ms a step (95 %: {:.2f}), whole steps {:.2f} ms (95 %: {:.2f}); frames {:.2f} ms (95 %: {:.2f})", water_middle, water_high, step_middle, step_high,
                 frame_middle, frame_high);
    std::println("frames: their own work on the CPU {:.2f} ms (95 %: {:.2f}), waiting for the display {:.2f} ms (95 %: {:.2f}); drawn in {:.2f} ms of GPU (95 %: {:.2f})", work_middle,
                 work_high, display_middle, display_high, drawing_middle, drawing_high);
    std::println("the water around the player: {} ({} m cells at the finest{})", NEAR_MODES[std::to_underlying(options.near_mode)], playground.water().description().finest_cell_size,
                 options.near_mode == NearMode::OFF || options.near_mode == NearMode::SHADING ? "" : panel.near_settings.ripples ? ", ripples of its own" : ", no ripples of its own");
    std::println("    {:.2f} million cells updated a step (at the median); {} patches of the window, {} ripple steps, {} bodies stirring them, in the last frame",
                 static_cast<double>(middle_and_high(record.cell_updates()).first) * options.sub_steps * 1e-6, near_water.statistics().patches, near_water.statistics().ripple_steps,
                 near_water.statistics().bodies);
    for (const auto& [name, milliseconds] : pass_milliseconds)
    {
        const auto [middle, high] = middle_and_high(milliseconds);
        std::println("    {:<28} {:7.3f} ms (95 %: {:.3f})", name, middle, high);
    }
    if (recorder != nullptr && session.is_valid())
    {
        const gfx::profiler::Trace trace = recorder->finalize_session(session);
        gfx::profiler::set_current_profiler(nullptr);
        print_profile(gfx::profiler::make_report(trace), options.frames ? options.fast : 1U);
        if (options.trace)
        {
            gfx::profiler::export_trace(trace, gfx::profiler::TraceFormat::CHROME_JSON, *options.trace);
            std::println("trace written to {}", *options.trace);
        }
    }

    std::uint32_t failed = 0;
    if (script)
    {
        for (const ScriptCheck& check : script->checks(playground, record))
        {
            std::println("  {}  {}{}{}", check.passed ? "ok    " : "FAILED", check.description, check.details.empty() ? "" : ": ", check.details);
            failed += check.passed ? 0U : 1U;
        }
        std::println("{} checks failed", failed);
    }
    if (options.budget)
    {
        const bool within = water_middle <= *options.budget;
        std::println("the water's budget of {:.2f} ms a step: {} ({:.2f} ms)", *options.budget, within ? "kept" : "EXCEEDED", water_middle);
        if (!options.frames || options.fast < 4)
        {
            // (Each step ran beside a frame's drawing, on the other queue: they share the GPU's cores.)
            std::println("  (measured while frames were drawn beside the steps, which stretches the passes' times; the water alone: "
                         "--frames 400 --fast 8)");
        }
        failed += within ? 0U : 1U;
    }
    return validation_errors.count() == 0 && failed == 0 ? 0 : 1;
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
