// The water example of gfx: a valley whose river and lake are simulated on the GPU (gfx.physics.gpu_xpbd) together with the
// bodies in them. The river runs in from the west, round rocks, under a bridge and through a fence of posts, over a weir into a
// lake; crates, planks, logs, barrels, balls and rafts drift with it, float or sink; a flood reaches a meadow that is dry
// otherwise. A panel shows the water's figures, turns every debug view on and off and changes what moves the water.
//
// Mouse: left drag drags a body by the point grabbed (the wheel pushes it away or pulls it closer), right drag turns the
// camera (orbit: around its target; fly: in place), middle drag pans the orbit's target, the wheel zooms. Keys: Space
// shoots a ball at the pointer, 1-7 spawn a sphere, capsule, cylinder, cone, crate, plinth or dumbbell there, Delete or X
// removes the body under the pointer, F switches between orbiting and flying (W A S D move, E and Q rise and sink), V turns the
// debug views on and off, H hides and shows the panel, L starts and ends the flood, P pauses, N takes a single step while
// paused, Escape quits.
//
// Usage: gfx_water_example [--backend sdl3|glfw] [--device <index>] [--threads <count>] [--frames <count>] [--real-time] [--script]
//                          [--views <list>|all] [--flood] [--camera <name>] [--relief <times>] [--ripple-reach <meters>] [--no-panel]
//                          [--sub-steps <count>] [--validation] [--capture <file.ppm>] [--capture-frame <index>]
//   --frames N     closes after N frames, one physics step per frame (the same frames on any machine)
//   --real-time    with --frames: the frames advance by the real time they take, as interactive runs do
//   --script       settles, shows every debug view in turn and then all of them, floods the meadow, and checks what happened: the
//                  exit code is 1 if a check fails
//   --views L      starts with the debug views of the comma-separated list L on (the names of WaterDebugView: quadtree,
//                  velocity, froude, ...), or all
//   --flood        starts with the flood
//   --camera C     looks at the valley, weir, bridge, fence, meadow or lake, or goes with the boat
//   --relief T     shades the surface T times steeper than it is (small waves stand out; the water stays the same)
//   --ripple-reach M  the meters over which the lake's ripples fade (0: they cross it)
//   --no-panel     starts with the panel hidden
//   --sub-steps N  the world's substeps (the water takes as many updates in each as its waves need)
//   --validation   enables the Vulkan validation layers; the exit code is 1 if they report an error
//   --capture F    writes the last frame (or the one --capture-frame counts from 0) to F (binary PPM)
import std;
import gfx.platform.graphics;   // gfx (graphics), gfx.platform (windows and input), WindowSwapchain
import gfx.ui;                  // the panel
import gfx.ui.platform;         // the UI's input and services from the window
import gfx.camera;              // the camera
import gfx.physics.gpu_xpbd;    // the GPU world and its water
import gfx.water.renderer;       // its drawing
import physics_sandbox.font;    // the UI's font atlas, built by gfx_add_ui_atlas()
import physics_sandbox.renderer;
import physics_sandbox.scene;
import physics_sandbox.interaction;
import physics_sandbox.water_scene;
import physics_sandbox.water_interface;

namespace
{

using namespace physics_sandbox;
using namespace gfx::platform::literals;
using namespace std::chrono_literals;
using gfx::water::WaterDebugView;
using gfx::water::WaterRenderer;
namespace physics = gfx::physics;
namespace gpu = gfx::physics::gpu_xpbd;
namespace camera = gfx::camera;
namespace platform = gfx::platform;

// ------------------------------------------------------------------------------------------------- input

constexpr auto INPUT = platform::make_input_schema(
    platform::actions(platform::action("grab"),
                      platform::action("turn"),
                      platform::action("pan"),
                      platform::action("look_x", platform::ActionValueType::AXIS_1D),
                      platform::action("look_y", platform::ActionValueType::AXIS_1D),
                      platform::action("wheel", platform::ActionValueType::AXIS_1D),
                      platform::action("shoot"),
                      platform::action("remove"),
                      platform::action("toggle_fly"),
                      platform::action("move", platform::ActionValueType::AXIS_2D),
                      platform::action("rise", platform::ActionValueType::AXIS_1D),
                      platform::action("spawn_sphere"),
                      platform::action("spawn_capsule"),
                      platform::action("spawn_cylinder"),
                      platform::action("spawn_cone"),
                      platform::action("spawn_crate"),
                      platform::action("spawn_plinth"),
                      platform::action("spawn_dumbbell"),
                      platform::action("views"),
                      platform::action("panel"),
                      platform::action("flood"),
                      platform::action("pause"),
                      platform::action("step"),
                      platform::action("quit")),
    platform::context("water",
                      platform::bind("grab"_action, platform::MouseButton::LEFT),
                      platform::bind("turn"_action, platform::MouseButton::RIGHT),
                      platform::bind("pan"_action, platform::MouseButton::MIDDLE),
                      platform::bind("look_x"_action, platform::MouseAxis::MOTION_X),
                      platform::bind("look_y"_action, platform::MouseAxis::MOTION_Y),
                      platform::bind("wheel"_action, platform::MouseAxis::WHEEL_Y),
                      platform::bind("shoot"_action, platform::Key::SPACE),
                      platform::bind("remove"_action, platform::Key::DELETE_FORWARD),
                      platform::bind("remove"_action, platform::Key::X),
                      platform::bind("toggle_fly"_action, platform::Key::F),
                      platform::bind("move"_action, platform::composite_2d(platform::Key::W, platform::Key::S, platform::Key::A, platform::Key::D)),
                      platform::bind("rise"_action, platform::composite_axis(platform::Key::Q, platform::Key::E)),
                      platform::bind("spawn_sphere"_action, platform::Key::NUMBER_1),
                      platform::bind("spawn_capsule"_action, platform::Key::NUMBER_2),
                      platform::bind("spawn_cylinder"_action, platform::Key::NUMBER_3),
                      platform::bind("spawn_cone"_action, platform::Key::NUMBER_4),
                      platform::bind("spawn_crate"_action, platform::Key::NUMBER_5),
                      platform::bind("spawn_plinth"_action, platform::Key::NUMBER_6),
                      platform::bind("spawn_dumbbell"_action, platform::Key::NUMBER_7),
                      platform::bind("views"_action, platform::Key::V),
                      platform::bind("panel"_action, platform::Key::H),
                      platform::bind("flood"_action, platform::Key::L),
                      platform::bind("pause"_action, platform::Key::P),
                      platform::bind("step"_action, platform::Key::N),
                      platform::bind("quit"_action, platform::Key::ESCAPE)));

/// The spawn actions, in SpawnKind's order.
constexpr std::array<platform::ActionIdentifier, SPAWN_KIND_COUNT> SPAWN_ACTIONS{
    "spawn_sphere"_action, "spawn_capsule"_action, "spawn_cylinder"_action, "spawn_cone"_action,
    "spawn_crate"_action,  "spawn_plinth"_action,  "spawn_dumbbell"_action};

// ------------------------------------------------------------------------------------------------- settings

constexpr std::string_view TITLE = "gfx water";
constexpr gfx::Extent INITIAL_SIZE{.width = 1600, .height = 900, .depth = 1};
constexpr std::uint32_t FRAMES_IN_FLIGHT = 2;
constexpr float TURN_RADIANS_PER_PIXEL = 0.006F;
constexpr float PUSH_METERS_PER_WHEEL_STEP = 0.5F;
constexpr float INTERFACE_FONT_SIZE = 14.0F; ///< UI units (points) per em.
constexpr float PANEL_OFFSET = 0.22F;        ///< A view turns around a point this fraction of its distance left of its target (the panel is on the left).

/// Places to look from.
struct Place
{
    std::string_view name{};
    gfx::Vector3 target{};
    float distance = 30.0F;
    float yaw = 0.0F;
    float pitch = 0.0F;
};
constexpr std::array PLACES{Place{"valley", {12.0F, 0.0F, 0.0F}, 95.0F, 0.35F, -0.7F},  Place{"weir", {12.0F, 1.0F, 3.0F}, 20.0F, -1.15F, -0.38F},
                            Place{"bridge", {-27.0F, 2.2F, -4.5F}, 19.0F, 0.75F, -0.42F}, Place{"fence", {-14.0F, 2.2F, -4.5F}, 12.0F, 0.5F, -0.5F},
                            Place{"meadow", {-8.0F, 2.6F, -11.0F}, 28.0F, 0.2F, -0.6F},   Place{"lake", {36.0F, 0.0F, 0.0F}, 44.0F, 0.6F, -0.5F},
                            Place{"boat", {0.0F, 0.0F, 0.0F}, 17.0F, 0.9F, -0.34F}};
constexpr std::size_t BOAT_PLACE = PLACES.size() - 1; ///< Its target counts from the boat, and goes with it.

/// What the command line asks for.
struct Options
{
    std::optional<platform::PlatformBackendKind> backend{};
    std::optional<std::size_t> physical_device{};
    std::uint32_t threads = std::max(1U, std::thread::hardware_concurrency());
    std::optional<std::uint64_t> frames{};
    bool real_time = false;
    bool script = false;
    WaterDebugView views = WaterDebugView::NONE;
    bool flood = false;
    std::size_t place = 0;
    float relief = 1.0F;
    float ripple_reach = WaterSettings{}.lake.ripple_reach;
    bool panel = true;
    std::uint32_t sub_steps = 4;
    bool validation = false;
    std::optional<std::string> capture{};
    std::optional<std::uint64_t> capture_frame{};
};

/// The command line, or std::nullopt after printing what is wrong with it.
auto
parse_options(std::span<char* const> arguments) -> std::optional<Options>
{
    Options options;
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
        else if (argument == "--real-time")
        {
            options.real_time = true;
        }
        else if (argument == "--script")
        {
            options.script = true;
        }
        else if (argument == "--flood")
        {
            options.flood = true;
        }
        else if (argument == "--validation")
        {
            options.validation = true;
        }
        else if (argument == "--relief" && has_value)
        {
            options.relief = std::stof(arguments[++index]);
        }
        else if (argument == "--ripple-reach" && has_value)
        {
            options.ripple_reach = std::stof(arguments[++index]);
        }
        else if (argument == "--no-panel")
        {
            options.panel = false;
        }
        else if (argument == "--capture" && has_value)
        {
            options.capture = arguments[++index];
        }
        else if (argument == "--capture-frame" && has_value)
        {
            options.capture_frame = std::stoull(arguments[++index]);
        }
        else if (argument == "--camera" && has_value)
        {
            const auto found = std::ranges::find(PLACES, std::string_view{arguments[++index]}, &Place::name);
            if (found == PLACES.end())
            {
                std::println(std::cerr, "unknown place '{}' (valley, weir, bridge, fence, meadow, lake, boat)", arguments[index]);
                return std::nullopt;
            }
            options.place = static_cast<std::size_t>(found - PLACES.begin());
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
            std::println(std::cerr, "usage: gfx_water_example [--backend sdl3|glfw] [--device <index>] [--threads <count>] [--frames <count>] [--real-time] [--script] "
                                    "[--views <list>|all] [--flood] [--camera <name>] [--relief <times>] [--ripple-reach <meters>] [--no-panel] [--sub-steps <count>] [--validation] [--capture <file.ppm>] [--capture-frame <index>]");
            return std::nullopt;
        }
    }
    return options;
}

// ------------------------------------------------------------------------------------------------- the mouse and keyboard

/// What the mouse and keyboard ask this frame: the pointer in framebuffer pixels (the window's coordinates scaled),
/// nothing the UI has (the mouse over a panel, the keyboard in a text field); the wheel pushes a dragged body, or zooms.
auto
commands_from(const platform::InputFrame& frame,
              const platform::Window& window,
              bool ui_wants_mouse,
              bool ui_wants_keyboard,
              bool dragging) -> FrameCommands
{
    const gfx::Extent size = window.size();
    const gfx::Extent pixels = window.framebuffer_size();
    const float scale_x = size.width > 0 ? static_cast<float>(pixels.width) / static_cast<float>(size.width) : 1.0F;
    const float scale_y = size.height > 0 ? static_cast<float>(pixels.height) / static_cast<float>(size.height) : 1.0F;
    const gfx::Vector2 mouse = frame.mouse_position();
    FrameCommands commands{.pointer = {.x = mouse.x * scale_x, .y = mouse.y * scale_y}, .pointer_in_scene = !ui_wants_mouse};
    if (!ui_wants_mouse)
    {
        const float dx = frame.get_action_value("look_x"_action);
        const float dy = frame.get_action_value("look_y"_action);
        const float wheel = frame.get_action_value("wheel"_action);
        commands.grab_pressed = frame.was_action_just_pressed("grab"_action);
        commands.grab_held = frame.is_action_pressed("grab"_action);
        commands.grab_released = frame.was_action_just_released("grab"_action);
        if (frame.is_action_pressed("turn"_action))
        {
            commands.look = {.x = dx * TURN_RADIANS_PER_PIXEL, .y = -dy * TURN_RADIANS_PER_PIXEL};
        }
        if (frame.is_action_pressed("pan"_action))
        {
            const float height = std::max(1.0F, static_cast<float>(size.height));
            commands.pan = {.x = -dx / height, .y = dy / height};
        }
        commands.push = dragging ? wheel * PUSH_METERS_PER_WHEEL_STEP : 0.0F;
        commands.zoom = dragging ? 0.0F : wheel;
    }
    else
    {
        commands.grab_released = true;
    }
    if (!ui_wants_keyboard)
    {
        commands.shoot = frame.was_action_just_pressed("shoot"_action);
        commands.remove = frame.was_action_just_pressed("remove"_action);
        commands.toggle_fly = frame.was_action_just_pressed("toggle_fly"_action);
        const gfx::Vector2 move = frame.get_action_value_2d("move"_action);
        commands.fly = {.x = move.x, .y = frame.get_action_value("rise"_action), .z = move.y};
        for (std::size_t kind = 0; kind < SPAWN_KIND_COUNT; ++kind)
        {
            if (frame.was_action_just_pressed(SPAWN_ACTIONS[kind]))
            {
                commands.spawn = static_cast<SpawnKind>(kind);
            }
        }
    }
    return commands;
}

// ------------------------------------------------------------------------------------------------- what the example knows of the water

/// The state of the panel and of what drives the water.
struct WaterPanel
{
    WaterSettings settings{};
    bool shows_views = false;                     ///< The master switch of the debug views.
    WaterDebugView views = WaterDebugView::NONE;  ///< Those asked for.
    bool shown = true;
    bool surface = true;
    bool curtains = true;
    float relief = 1.0F;                          ///< How many times steeper the surface is shaded than it is.
    bool paused = false;
    bool step_once = false;
    float time_scale = 1.0F;
    std::optional<std::size_t> place{};           ///< Where to look from next.
};

// ------------------------------------------------------------------------------------------------- the panel

/// The water's figures of the last step, its views and what can be changed of it.
void
water_panel(gfx::ui::UiFrame& frame,
            const Scene& scene,
            const WaterScene& valley,
            const WaterRecord& record,
            double frame_seconds,
            std::string_view device,
            WaterPanel& panel)
{
    frame.set_next_window_position({.x = 12, .y = 12}, gfx::ui::UiCondition::FIRST_USE_EVER);
    if (frame.begin_window("Water", gfx::ui::UiWindowFlag::ALWAYS_AUTO_RESIZE))
    {
        water_figures(frame, scene, valley.water(), record, frame_seconds, device);

        if (frame.collapsing_header("Look", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
        {
            for (std::size_t index = 0; index < PLACES.size(); ++index)
            {
                if (index > 0)
                {
                    frame.same_line();
                }
                if (frame.button(PLACES[index].name))
                {
                    panel.place = index;
                }
            }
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
            frame.item_tooltip("shades the surface steeper than it is, so that small waves stand out; the water stays the same");
        }
        debug_views_section(frame, valley.water(), record, panel.shows_views, panel.views);
        if (frame.collapsing_header("What moves the water"))
        {
            WaterSettings& settings = panel.settings;
            bool flood = settings.discharge >= FLOOD_DISCHARGE;
            if (frame.checkbox("flood (L)", flood))
            {
                settings.discharge = flood ? FLOOD_DISCHARGE : RIVER_DISCHARGE;
            }
            static_cast<void>(frame.slider("discharge", settings.discharge, 0.0F, 60.0F, "{:.1f} m3/s"));
            static_cast<void>(frame.slider("weir's crest", settings.crest, 1.5F, 3.0F, "{:.2f} m"));
            static_cast<void>(frame.slider("river's roughness n", settings.river.manning_coefficient, 0.0F, 0.1F, "{:.3f}"));
            static_cast<void>(frame.slider("drag of the posts", settings.river.form_drag_coefficient, 0.0F, 4.0F, "{:.2f}"));
            static_cast<void>(frame.slider("reach of the lake's ripples", settings.lake.ripple_reach, 0.0F, 40.0F, "{:.1f} m"));
            frame.item_tooltip("a ripple 16 cells long fades to a third of its height over it (0: it crosses the lake)");
            static_cast<void>(frame.slider("wind on the lake, x", settings.lake.wind_stress.x, -2.0F, 2.0F, "{:.2f} N/m2"));
            static_cast<void>(frame.slider("wind on the lake, z", settings.lake.wind_stress.z, -2.0F, 2.0F, "{:.2f} N/m2"));
        }
        coupling_section(frame, panel.settings.coupling, panel.time_scale);
        if (frame.collapsing_header("Controls"))
        {
            frame.text_unformatted("left drag: drag a body (wheel: push, pull)");
            frame.text_unformatted("right drag: turn   middle drag: pan   wheel: zoom");
            frame.text_unformatted("F: orbit / fly (W A S D, E Q)   Space: shoot");
            frame.text_unformatted("1-7: spawn   Delete, X: remove   V: views   L: flood");
            frame.text_unformatted("P: pause   N: single step   Esc: quit");
        }
    }
    frame.end_window();
}

// ------------------------------------------------------------------------------------------------- the scripted run

/// The scripted run (--script), a step a frame: the valley settles; every debug view is shown in turn, then all of them; a flood
/// comes down the river and reaches the meadow. Then it checks what happened.
class WaterScript
{
public:
    static constexpr std::uint64_t SETTLED = 120;                 ///< The views begin,
    static constexpr std::uint64_t VIEW_FRAMES = 6;               ///< so many frames each,
    static constexpr std::uint64_t ALL_VIEWS = SETTLED + std::popcount(std::to_underlying(every_view())) * VIEW_FRAMES; ///< then all of them,
    static constexpr std::uint64_t ACTIVITY = ALL_VIEWS + 40;     ///< then the tiles that come and go (now and then),
    static constexpr std::uint64_t NO_VIEWS = 900;                ///< then none.
    static constexpr std::uint64_t FLOOD = 60;                    ///< The flood begins.
    static constexpr std::uint64_t FRAMES = 1100;

    /// Between steps, before frame @p frame's step begins: what it asks for.
    void control(std::uint64_t frame,
                 const Scene& scene,
                 WaterScene& valley,
                 WaterPanel& panel)
    {
        panel.shows_views = frame >= SETTLED && frame < NO_VIEWS;
        panel.views = frame >= ACTIVITY ? WaterDebugView::TILE_ACTIVITY : (frame >= ALL_VIEWS ? every_view() : WaterDebugView::NONE);
        if (frame >= SETTLED && frame < ALL_VIEWS)
        {
            std::uint64_t shown = (frame - SETTLED) / VIEW_FRAMES;
            for (const ViewGroup& group : VIEW_GROUPS)
            {
                if (shown < group.views.size())
                {
                    panel.views = group.views[shown].first;
                    break;
                }
                shown -= group.views.size();
            }
        }
        panel.settings.discharge = frame >= FLOOD ? FLOOD_DISCHARGE : RIVER_DISCHARGE;
        if (frame == 1)
        {
            m_start = scene.find(valley.drifter())->current.position;
        }
        if (frame % 10 == 0)
        {
            const gfx::water::WaterPoint meadow = WaterScene::meadow();
            m_ticket = valley.water().request_samples(std::array{meadow, gfx::water::WaterPoint{.x = meadow.x, .z = WaterScene::river_center(meadow.x)}});
        }
    }

    /// Where the water is seen from: someone flies down the river and over the lake, and the finest cells go along.
    [[nodiscard]] static auto eye(std::uint64_t frame) -> gfx::Vector3
    {
        const float along = std::lerp(WaterScene::meadow().x - 20.0F, 60.0F, static_cast<float>(frame) / static_cast<float>(FRAMES));
        return {along, LAKE_LEVEL + 25.0F, WaterScene::river_center(along)};
    }

    /// Between steps: what the step completed before frame @p frame shows.
    void observe(std::uint64_t frame,
                 const Scene& scene,
                 WaterScene& valley,
                 const WaterPanel& panel)
    {
        gfx::water::Water& water = valley.water();
        const gfx::water::WaterDebugData debug = water.debug_data();
        const gfx::water::WaterRenderData drawn = water.render_data();
        if (debug.step > 0 && std::popcount(std::to_underlying(debug.views)) == 1)
        {
            // One view alone: a heatmap of it, or lines (some step of its turn), or figures.
            const bool heatmap = std::ranges::contains(HEATMAPS, debug.views);
            if (heatmap ? debug.heatmap == debug.views && debug.heat.buffer.is_valid() : debug.line_vertices > 0 || water.debug_lines().line_count() > 0 || debug.views == WaterDebugView::MASS_CONSERVATION)
            {
                m_shown |= debug.views;
            }
        }
        m_worst_imbalance = std::max(m_worst_imbalance, debug.seam_imbalance);
        m_steps_drawn += drawn.tile_count > 0 ? 1U : 0U;
        if (!panel.shows_views && frame > NO_VIEWS + 2)
        {
            m_shown_when_off |= debug.step != 0;
        }
        if (const std::optional<std::vector<gfx::water::WaterSample>> samples = water.samples(m_ticket))
        {
            const gfx::water::WaterSample& meadow = samples->front();
            m_meadow_covered = m_meadow_covered && meadow.covered;
            m_meadow_wet_before |= meadow.wet && frame < FLOOD;
            m_river_level = std::max(m_river_level, samples->back().surface);
            if (meadow.wet && m_meadow_flooded_at == 0)
            {
                m_meadow_flooded_at = frame;
            }
        }
        if (const SceneBody* crate = scene.find(valley.drifter()); crate != nullptr && valley.returned() == 0)
        {
            m_farthest = std::max(m_farthest, crate->current.position.x - m_start.x);
        }
    }

    [[nodiscard]] auto checks(const Scene& scene,
                              const WaterScene& valley,
                              const WaterRecord& record) const -> std::vector<ScriptCheck>
    {
        const gfx::water::WaterStatistics water = valley.water().statistics();
        const auto in_water = [&valley](physics::RigidBodyHandle body) {
            const std::vector<gfx::water::WaterBodyState> bodies = valley.water().bodies();
            const auto found = std::ranges::find(bodies, body, &gfx::water::WaterBodyState::body);
            return found != bodies.end() ? std::optional{*found} : std::nullopt;
        };
        const std::optional<gfx::water::WaterBodyState> buoy = in_water(valley.buoy());
        const std::optional<gfx::water::WaterBodyState> stone = in_water(valley.stone());
        const SceneBody* sunk = scene.find(valley.stone());
        const float bottom = sunk != nullptr ? WaterScene::ground(sunk->current.position.x, sunk->current.position.z) : 0.0F;
        const double missing = record.unexplained() / water.volume;
        std::vector<ScriptCheck> checks;
        checks.push_back({.description = "tiles of several levels, split and joined as the bodies, the flood and who looks at them go", .passed = record.levels() >= 3 && record.split() > 0 && record.joined() > 0 && water.refused_tiles == 0,
                          .details = std::format("{} levels, {} split, {} joined, {} tiles at most", record.levels(), record.split(), record.joined(), record.most_tiles())});
        checks.push_back({.description = "every cell a number, none drained below nothing", .passed = record.non_finite() == 0 && record.clamped() == 0,
                          .details = std::format("{} and {} cells, {:.1f} m/s at most, {} replays", record.non_finite(), record.clamped(), record.fastest(), record.replays())});
        checks.push_back({.description = "the water kept but for what its boundaries give and take", .passed = std::abs(missing) < 1e-4,
                          .details = std::format("{:+.4f} l of {:.0f} m3 unexplained, {:.4f} l in a step at most", record.unexplained() * 1000.0, water.volume, record.worst_change() * 1000.0)});
        checks.push_back({.description = "a crate carried down the river", .passed = m_farthest > 15.0F, .details = std::format("{:.1f} m", m_farthest)});
        checks.push_back({.description = "a ball half as heavy as water afloat in the lake", .passed = buoy && std::abs(buoy->submerged_share - 0.5F) < 0.12F,
                          .details = buoy ? std::format("{:.0f} % of it under water", buoy->submerged_share * 100.0F) : std::string{"not in the water"}});
        checks.push_back({.description = "a stone on the lake's ground", .passed = stone && sunk != nullptr && stone->submerged_share > 0.99F && sunk->current.position.y < bottom + 0.7F,
                          .details = sunk != nullptr ? std::format("{:.2f} m above it", sunk->current.position.y - bottom) : std::string{"gone"}});
        checks.push_back({.description = "the meadow's tiles wait dry for the flood, which reaches it", .passed = m_meadow_covered && !m_meadow_wet_before && m_meadow_flooded_at > 0,
                          .details = m_meadow_flooded_at > 0 ? std::format("{:.1f} s after it began", static_cast<double>(m_meadow_flooded_at - FLOOD) * STEP) : std::format("dry, the river risen to {:.2f} m beside it, its ground at {:.2f} m", m_river_level, WaterScene::ground(WaterScene::meadow().x, WaterScene::meadow().z))});
        checks.push_back({.description = "every debug view shows something", .passed = m_shown == every_view(),
                          .details = m_shown == every_view() ? std::format("{} views", std::popcount(std::to_underlying(every_view()))) : std::format("not {}", every_view() & ~m_shown)});
        checks.push_back({.description = "the two sides of every seam pass the same water", .passed = m_worst_imbalance == 0.0F, .details = std::format("{} m2/s at most", m_worst_imbalance)});
        checks.push_back({.description = "nothing shown once the views are off", .passed = !m_shown_when_off, .details = {}});
        checks.push_back({.description = "a surface to draw after every step", .passed = m_steps_drawn + 4 >= FRAMES, .details = std::format("{} of {}", m_steps_drawn, FRAMES)});
        return checks;
    }

private:
    gfx::Vector3 m_start{};
    float m_farthest = 0.0F;
    WaterDebugView m_shown = WaterDebugView::NONE;
    bool m_shown_when_off = false;
    float m_worst_imbalance = 0.0F;
    std::uint64_t m_steps_drawn = 0;
    gfx::water::WaterSampleTicket m_ticket{};
    bool m_meadow_covered = true;
    bool m_meadow_wet_before = false;
    std::uint64_t m_meadow_flooded_at = 0;
    float m_river_level = -100.0F;
};

// ------------------------------------------------------------------------------------------------- capture

// ------------------------------------------------------------------------------------------------- the program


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
    if (options.script)
    {
        options.frames = std::max(options.frames.value_or(0), WaterScript::FRAMES);
    }
    const std::unique_ptr<platform::Platform> host = platform::create_platform(options.backend.value_or(backends.front()), {.application_name = TITLE});
    platform::WindowDescription window_description;
    window_description.title = TITLE;
    window_description.size = INITIAL_SIZE;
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
    // A graphics queue for the frames, a compute queue for the world's steps.
    static constexpr std::array QUEUES{gfx::QueueRequest{.type = gfx::QueueType::GRAPHICS, .count = 1, .priority = 1.0F},
                                       gfx::QueueRequest{.type = gfx::QueueType::COMPUTE, .count = 1, .priority = 1.0F}};
    const std::unique_ptr<gfx::Device> device = physical_device.create_device({.queues = QUEUES, .debug_name = "water device"});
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
                                            .debug_name = "water swapchain"}};
    const gfx::DeviceLimits& limits = physical_device.properties().limits;
    const gfx::SampleCount samples = gfx::has_all(limits.color_sample_counts, gfx::SampleCount::FOUR) && gfx::has_all(limits.depth_sample_counts, gfx::SampleCount::FOUR)
                                         ? gfx::SampleCount::FOUR
                                         : gfx::SampleCount::ONE;
    gfx::FrameTimeline timeline{*device, FRAMES_IN_FLIGHT};
    gfx::FrameCommandPools command_pools{*device, {.queue_type = gfx::QueueType::GRAPHICS, .debug_name = "water commands"}, timeline.timeline(), FRAMES_IN_FLIGHT};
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
        {.projection = camera::PerspectiveProjection{.vertical_field_of_view = 0.9F, .aspect_ratio = 16.0F / 9.0F, .near_plane = 0.1F, .far_plane = camera::INFINITE_FAR_PLANE},
         .clip = {.reversed_depth = true, .y_axis = camera::NormalizedDeviceYAxis::DOWN}});
    CameraRig rig{camera::OrbitControllerDescription{.distance = 60.0F, .maximum_distance = 300.0F}};
    std::optional<gfx::Vector3> followed{}; // where the boat was, while the camera goes with it
    const auto look_at = [&](std::size_t index, bool beside_panel, gfx::Vector3 boat) {
        const Place& place = PLACES[index];
        const gfx::Vector3 right{.x = std::cos(place.yaw), .z = -std::sin(place.yaw)};
        const gfx::Vector3 target = index == BOAT_PLACE ? boat + place.target : place.target;
        followed = index == BOAT_PLACE ? std::optional{boat} : std::nullopt;
        rig.aim(target - right * (beside_panel ? PANEL_OFFSET * place.distance : 0.0F), place.distance, place.yaw, place.pitch);
    };

    physics::ThreadTaskScheduler scheduler{options.threads};
    Scene scene{physics::PhysicsBackendKind::GPU_XPBD, scheduler, [&](physics::PhysicsWorldDescription description, physics::PhysicsBackendKind) {
                    description.solver.sub_steps = options.sub_steps;
                    return gpu::create_physics_world(description, *device);
                }};
    gpu::GpuWorldServices& services = *gpu::gpu_world_services(scene.world());
    WaterScene valley{scene};
    valley.water().set_rendering(true);
    Interaction interaction{scene};
    std::println("the valley: {} bodies, water of {:.0f} x {:.0f} m in cells of {} m to {} m", scene.bodies().size(), valley.water().domain().size_x, valley.water().domain().size_z,
                 valley.water().description().finest_cell_size, valley.water().description().finest_cell_size * static_cast<float>(1U << valley.water().description().coarsest_level));

    WaterPanel panel{.shows_views = options.views != WaterDebugView::NONE, .views = options.views, .shown = options.panel, .relief = options.relief, .place = options.place};
    panel.settings.discharge = options.flood ? FLOOD_DISCHARGE : RIVER_DISCHARGE;
    panel.settings.lake.ripple_reach = options.ripple_reach;
    WaterRecord record;
    std::optional<WaterScript> script{};
    if (options.script)
    {
        script.emplace();
    }

    // ---------------------------------------------------------------------------------- the loop

    platform::InputSystem input{INPUT};
    const platform::ContextActivation context = input.activate_context("water"_context);
    std::uint64_t presented = 0;
    std::uint64_t frame_index = 0;
    std::uint64_t last_submitted = 0; ///< The frame whose GPU work may still read the water's copies.
    double frame_seconds = 0.0;
    std::vector<float> frame_milliseconds;
    bool running = true;
    bool ui_wants_mouse = false;
    bool ui_wants_keyboard = false;
    auto previous_time = std::chrono::steady_clock::now();
    double time = 0.0;
    while (running && (!options.frames || presented < *options.frames))
    {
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
        if (presented > MEASURED_AFTER)
        {
            frame_milliseconds.push_back(static_cast<float>(frame_seconds * 1000.0));
        }
        const double advanced = options.frames && !options.real_time ? static_cast<double>(STEP) : frame_seconds;
        time += advanced;
        if (!ui_wants_keyboard && !script)
        {
            panel.shows_views ^= frame.was_action_just_pressed("views"_action);
            panel.shown ^= frame.was_action_just_pressed("panel"_action);
            panel.paused ^= frame.was_action_just_pressed("pause"_action);
            panel.step_once |= panel.paused && frame.was_action_just_pressed("step"_action);
            if (frame.was_action_just_pressed("flood"_action))
            {
                panel.settings.discharge = panel.settings.discharge >= FLOOD_DISCHARGE ? RIVER_DISCHARGE : FLOOD_DISCHARGE;
            }
        }
        const SceneBody* boat = scene.find(valley.boat());
        const gfx::Vector3 boat_at = boat != nullptr ? scene.drawn_pose(*boat).position : gfx::Vector3{};
        if (panel.place)
        {
            look_at(*panel.place, panel.shown, boat_at);
            panel.place.reset();
        }
        else if (followed && boat != nullptr)
        {
            rig.follow(boat_at - *followed);
            followed = boat_at;
        }

        // The camera; then, once the step begun last frame completed: the mouse's and the panel's edits, what that step left
        // of the water to draw, and the next step.
        const gfx::Extent extent = presentation.extent();
        const FrameCommands commands = script ? FrameCommands{.pointer_in_scene = false} : commands_from(frame, *window, ui_wants_mouse, ui_wants_keyboard, interaction.dragged().is_valid());
        rig.update(*view_camera, commands, static_cast<float>(advanced));
        if (extent.width > 0 && extent.height > 0)
        {
            view_camera->set_aspect_ratio(static_cast<float>(extent.width) / static_cast<float>(extent.height));
        }
        scene.finish();
        record.add(valley.water().statistics(), scene.statistics());
        interaction.update(commands, *view_camera, extent);
        if (script)
        {
            script->observe(frame_index, scene, valley, panel);
            script->control(frame_index, scene, valley, panel);
        }
        valley.update(panel.settings);
        if (script)
        {
            valley.seen_from(WaterScript::eye(frame_index), {0.0F, -1.0F, 0.0F});
        }
        else
        {
            valley.seen_from(view_camera->position(), view_camera->forward());
        }
        valley.water().set_debug_enabled(panel.shows_views);
        valley.water().set_debug_view(every_view() & ~panel.views, false);
        valley.water().set_debug_view(panel.views, true);
        const gfx::water::WaterRenderData shown = valley.water().render_data();
        const gfx::water::WaterDebugData debug = valley.water().debug_data();
        const physics::DebugLines debug_lines = valley.water().debug_lines();
        const gfx::TimelineSemaphoreWait step_done = services.step_signal();
        if (last_submitted > 0)
        {
            // (The step after this one writes the copy the last frame read.)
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

        const std::optional<platform::SwapchainFrame> image = presentation.acquire();
        if (!image)
        {
            continue;
        }
        const std::uint64_t frame_number = timeline.begin_frame();
        command_pools.begin_frame(frame_number);
        renderer.begin_frame(frame_number);
        ui_renderer.begin_frame(frame_number);

        // The bodies (between the last two steps; those that stir the water stand out beside its ripples), the debug views'
        // lines, the mouse's.
        const std::vector<physics::RigidBodyHandle> stirring = (debug.views & WaterDebugView::RIPPLES) != WaterDebugView::NONE ? bodies_stirring(scene, valley.water()) : std::vector<physics::RigidBodyHandle>{};
        for (const SceneBody& body : scene.bodies())
        {
            const gfx::Transform pose = scene.drawn_pose(body);
            const physics::RigidBodyHandle handle = body.body->handle();
            const std::uint32_t flags = body.flags | (handle == interaction.hovered() || handle == interaction.dragged() || std::ranges::contains(stirring, handle) ? INSTANCE_HIGHLIGHT : 0U);
            for (const SceneCollider& collider : body.colliders)
            {
                renderer.add(collider.shape, pose * collider.pose, body.color, flags);
            }
        }
        const std::span<const physics::DebugLineVertex> lines = debug_lines.vertices();
        for (std::size_t index = 0; index + 1 < lines.size(); index += 2)
        {
            renderer.lines().add_line(lines[index].position, lines[index + 1].position, lines[index].color);
        }
        interaction.add_lines(renderer.lines());

        gfx::ui::UiFrame& ui_frame = ui.begin_frame(ui_input.frame_input(time));
        if (panel.shown)
        {
            water_panel(ui_frame, scene, valley, record, frame_seconds, physical_device.properties().name, panel);
        }
        static_cast<void>(ui.end_frame());
        ui_wants_mouse = ui.wants_mouse();
        ui_wants_keyboard = ui.wants_keyboard();
        const gfx::ui::UiDrawData& ui_data = ui.draw_data();

        // The scene's pass with the water in it, the UI's over it, the hand-over to presentation.
        const bool capture_now = options.capture_frame ? presented == *options.capture_frame : options.frames && presented + 1 == *options.frames;
        std::unique_ptr<gfx::Buffer> readback{};
        gfx::CommandBuffer& commands_buffer = command_pools.command_buffer();
        {
            gfx::GraphicsRecorder recorder{commands_buffer};
            const std::array to_attachment{gfx::image_barrier(image->image.image, gfx::ResourceState::UNDEFINED, gfx::ResourceState::COLOR_ATTACHMENT_WRITE)};
            recorder.barrier({.image_barriers = to_attachment});
            renderer.prepare(recorder);
            ui_renderer.prepare(recorder, ui_data);
            const camera::Camera& eye = *view_camera;
            const gfx::Matrix4 view_projection = eye.view_projection();
            const SceneView view{.view_projection = view_projection,
                                 .background = {0.30F, 0.42F, 0.55F, 1.0F},
                                 .draw_more = [&](gfx::RenderingCommands& pass) {
                                     water_renderer.draw(pass, shown, debug,
                                                         {.view_projection = view_projection,
                                                          .eye = eye.position(),
                                                          .seconds = static_cast<float>(time),
                                                          .relief = panel.relief,
                                                          .surface = panel.surface,
                                                          .curtains = panel.curtains});
                                 }};
            renderer.render(recorder, image->image.view, extent, view);
            const std::array to_interface{gfx::image_barrier(image->image.image, gfx::ResourceState::COLOR_ATTACHMENT_WRITE, gfx::ResourceState::COLOR_ATTACHMENT_READ_WRITE)};
            recorder.barrier({.image_barriers = to_interface});
            {
                const std::array attachments{gfx::ColorAttachment{.view = image->image.view, .load = gfx::LoadOperation::LOAD}};
                gfx::RenderingScope scope =
                    recorder.begin_rendering({.area = {.width = extent.width, .height = extent.height}, .color_attachments = attachments, .debug_name = "water interface"});
                ui_renderer.record(scope, ui_data);
            }
            gfx::ResourceState left = gfx::ResourceState::COLOR_ATTACHMENT_READ_WRITE;
            if (capture_now && capturing)
            {
                readback = device->create_buffer({.size = std::uint64_t{extent.width} * extent.height * 4,
                                                  .usage = gfx::BufferUsage::TRANSFER_DESTINATION,
                                                  .location = gfx::MemoryLocation::HOST_READBACK,
                                                  .debug_name = "water capture"});
                const std::array to_copy{gfx::image_barrier(image->image.image, left, gfx::ResourceState::TRANSFER_SOURCE)};
                recorder.barrier({.image_barriers = to_copy});
                const std::array regions{gfx::BufferImageCopyRegion{.image_extent = extent}};
                recorder.copy_image_to_buffer(image->image.image, gfx::ImageLayout::TRANSFER_SOURCE, readback->handle(), regions);
                const std::array to_host{gfx::buffer_barrier(readback->handle(), gfx::ResourceState::TRANSFER_DESTINATION, gfx::ResourceState::HOST_READ)};
                recorder.barrier({.buffer_barriers = to_host});
                left = gfx::ResourceState::TRANSFER_SOURCE;
            }
            const std::array to_present{gfx::image_barrier(image->image.image, left, gfx::ResourceState::PRESENT)};
            recorder.barrier({.image_barriers = to_present});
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
        static_cast<void>(presentation.present(queue, *image));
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

    // The step in flight and the GPU finish before anything is destroyed.
    scene.finish();
    device->wait_idle();
    record.add(valley.water().statistics(), scene.statistics());
    const gfx::water::WaterStatistics last = valley.water().statistics();
    const auto [water_middle, water_high] = middle_and_high(record.measured());
    const auto [step_middle, step_high] = middle_and_high(record.steps_measured());
    const auto [frame_middle, frame_high] = middle_and_high(frame_milliseconds);
    std::println("{} frames presented, {} steps, {} bodies returned upstream, {} validation errors", presented, scene.step_count(), valley.returned(), validation_errors.count());
    std::println("water: {:.2f} m3 in {} tiles ({} at most, {} finest now), {} updates a substep at most, {} replays; {:+.3f} l unexplained", last.volume, last.active_tiles,
                 record.most_tiles(), last.level_tiles[0], record.most_updates(), record.replays(), record.unexplained() * 1000.0);
    std::println("GPU: water {:.2f} ms (95 %: {:.2f}), steps {:.2f} ms (95 %: {:.2f}); frames {:.2f} ms (95 %: {:.2f})", water_middle, water_high, step_middle, step_high, frame_middle,
                 frame_high);

    std::uint32_t failed = 0;
    if (script)
    {
        for (const ScriptCheck& check : script->checks(scene, valley, record))
        {
            std::println("  {}  {}{}{}", check.passed ? "ok    " : "FAILED", check.description, check.details.empty() ? "" : ": ", check.details);
            failed += check.passed ? 0U : 1U;
        }
        std::println("{} checks failed", failed);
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
