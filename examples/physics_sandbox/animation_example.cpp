// gfx_animation_example: a crowd walking over stairs and a slope, every library of the animation system at work in one window.
// Each character plays a state machine (an idle and a walk blended by speed) on the AnimationSystem, its feet placed on the
// physics world's ground by the adaptive layers (probes through PhysicsGroundProbe, run between steps), its update path chosen
// by the execution policy from its distance to the camera (colored: evaluated every frame blue, every 2nd green, every 4th
// yellow, skipped grey). Each character carries a ragdoll (kinematic, following its animated pose, so projectiles hit it): a
// ball shot with Space knocks it over — passive: limp until it rests, then it gets up where it lies; active: its muscles
// (stable PD toward the animation, a root assist) stagger and recover —, its pose blended from the animation to the bodies and
// back (RagdollBlendController). The panel shows the frame's report and switches the ragdoll mode, the adaptive layers and the
// level of detail.
//
// --scene street: a street between two walls, a ramp, a platform and stairs across it, walkers on lanes along it pushing
// crates and barrels aside with their (kinematic) ragdolls, a hand on the wall when they walk beside one (two-bone IK toward
// the wall a ray finds), a wrecking ball swinging across the street knocking them over (passive ragdolls: limp, at rest,
// standing up), light hits — a thrown ball, a crate flying — staggering them (active ragdolls: muscles and the root assist,
// GTA style), their feet on the ramp, the platform and the stairs (the adaptive layers).
//
// --animation gpu (the default on the GPU physics backend): the animation on the GPU — every character's graph evaluated by
// the GPU resolver's pass (the CPU keeps the graphs' control: states, weights, events), its adaptive layers there too (its
// probes answered by the GPU world's query batch), its hands on the walls as two-bone chains of the system, its ragdoll
// following its pose, simulated and blended back through the world's body feed, active ragdolls' muscles in the pass; the
// bones drawn from the palettes by a compute pass. No CPU pose exists then: the script's ankle and finite-pose checks are the
// CPU path's (--animation cpu).
//
//   gfx_animation_example [--backend sdl3|glfw] [--scene park|street] [--physics gpu_xpbd|box3d|reference] [--animation gpu|cpu]
//                         [--characters <count>] [--mode passive|active] [--step-rate <Hz>] [--device <index>] [--threads <count>]
//                         [--frames <count>] [--script] [--validation] [--capture <file.ppm>] [--capture-frame <index>]
//                         [--trace <file.json>] [--unlocked]
//
//   Right mouse   turn the camera        Space   shoot a ball where the pointer is
//   Middle mouse  pan                    M       passive / active ragdolls
//   Wheel         zoom                   Escape  quit
//
//   --physics gpu_xpbd  the GPU backend's world on the example's own device (a compute queue beside the graphics one); the
//                ground probes then ask the physics framework's query engine on the CPU (a query answered by the GPU waits for
//                a submission)
//   --unlocked   presents without waiting for the display (MAILBOX, else IMMEDIATE): the frame rate the work allows
//   --trace F    records every frame with the profiler (the libraries' scopes, the GPU backend's GPU scopes) into F as a
//                Chrome trace (builds with the profiler: Debug, or the profile preset)
//
// The physics step begins at the end of a frame and runs while the frame is drawn; the next frame waits for it before its hits,
// the animation, the probes and the ragdolls (which need the step's results and no step running).
//
// Each frame takes one step of the world and of the animation: 1/60 s in the park, 1/240 s on the street (--step-rate), so
// the street runs in real time at 240 frames a second (its world steps with one substep and one velocity pass: the same
// substeps as 60 steps of four). Both scenes default to the GPU backend (when built: Box3D otherwise) and the animation on
// the GPU with it; the street to active ragdolls, the park to passive ones. The summary
// prints the frames' times (mean, median, 95th and 99th percentiles, after the first second).
//
//   --script     shoots at a character every 60 frames (the camera fixed) and checks at the end: characters knocked over and
//                back on their feet, every pose finite, every ankle above the ground it stands on (the street: also the
//                wrecking ball's knocks, active staggers, props pushed, hands on the walls); exit code 1 otherwise
#include <gfx/profiler.hpp>
import std;
import gfx.profiler;            // --trace
import gfx.platform.graphics;   // gfx (graphics), gfx.platform (windows and input), WindowSwapchain
import gfx.ui;
import gfx.ui.platform;
import gfx.camera;
import gfx.core.jobs;
import gfx.animation;
import gfx.animation.physics;
import physics_sandbox.font;
import physics_sandbox.renderer;
import physics_sandbox.interaction; // CameraRig
#if GFX_SANDBOX_GPU_XPBD
import gfx.physics.gpu_xpbd;        // the GPU backend's direct entry: its world on the example's own device
#endif
#if GFX_SANDBOX_GPU_ANIMATION
import gfx.animation.gpu;           // --animation gpu: the GPU resolver
import gfx.animation.gpu_physics;   // its probes and ragdolls through the GPU world
import physics_sandbox.shaders;     // bones.comp
#endif

namespace
{

using namespace physics_sandbox;
using namespace gfx::platform::literals;
using namespace gfx::animation::literals;
using namespace std::chrono_literals;
namespace physics = gfx::physics;
namespace camera = gfx::camera;
namespace platform = gfx::platform;
namespace animation = gfx::animation;

constexpr auto INPUT = platform::make_input_schema(
    platform::actions(platform::action("turn"),
                      platform::action("pan"),
                      platform::action("look_x", platform::ActionValueType::AXIS_1D),
                      platform::action("look_y", platform::ActionValueType::AXIS_1D),
                      platform::action("wheel", platform::ActionValueType::AXIS_1D),
                      platform::action("shoot"),
                      platform::action("mode"),
                      platform::action("quit")),
    platform::context("example",
                      platform::bind("turn"_action, platform::MouseButton::RIGHT),
                      platform::bind("pan"_action, platform::MouseButton::MIDDLE),
                      platform::bind("look_x"_action, platform::MouseAxis::MOTION_X),
                      platform::bind("look_y"_action, platform::MouseAxis::MOTION_Y),
                      platform::bind("wheel"_action, platform::MouseAxis::WHEEL_Y),
                      platform::bind("shoot"_action, platform::Key::SPACE),
                      platform::bind("mode"_action, platform::Key::M),
                      platform::bind("quit"_action, platform::Key::ESCAPE)));

constexpr std::string_view TITLE = "gfx animation example";
constexpr gfx::Extent INITIAL_SIZE{.width = 1600, .height = 900, .depth = 1};
constexpr std::uint32_t FRAMES_IN_FLIGHT = 2;
constexpr std::uint32_t PARK_STEP_RATE = 60;    ///< The park's steps a second (one a frame: 60 frames a simulated second).
constexpr std::uint32_t STREET_STEP_RATE = 240; ///< The street's: one step a frame in real time on a 240 Hz display.
constexpr float TURN_RADIANS_PER_PIXEL = 0.006F;
constexpr float SHOT_SPEED = 40.0F;
constexpr float INTERFACE_FONT_SIZE = 15.0F;
constexpr std::size_t MAXIMUM_BALLS = 24;
constexpr float REST_SECONDS = 3.0F;          ///< A passive ragdoll gets up after resting this long (or at most 6 s).
constexpr float ACTIVE_SECONDS = 1.6F;        ///< An active ragdoll's stagger before the animation takes over again.
constexpr float STEP_LIMIT = 0.32F;           ///< A walker turns back from ground ahead rising or dropping more than this.
constexpr float LOOK_AHEAD = 0.6F;            ///< How far ahead it looks for that.
constexpr float FOOT_SPACING = 0.15F;         ///< How far beside its path it looks too (its feet's side).
constexpr std::uint64_t STEERING_INTERVAL = 8; ///< Frames between a walker's looks ahead.
/// The ragdolls' layer, left out of the ground probes (a ray down through an ankle would hit the character's own leg).
constexpr physics::LayerMask RAGDOLL_LAYER = physics::LayerMask::LAYER_1;
/// The balls' layer: the feet may step on them, the walkers' bases and the script's check see the static ground only.
constexpr physics::LayerMask PROP_LAYER = physics::LayerMask::LAYER_2;
/// The script's bounds on ankles under the ground they stand over: a swing foot reads its probe a frame late and a foot on
/// an edge is measured by one ray at its ankle, so a few ankle-frames dip at step edges.
constexpr double BELOW_GROUND_RATE = 0.001;
constexpr float BELOW_GROUND_DEPTH = 0.15F;
/// The street's pushable props (crates, barrels): out of every ground probe (feet do not climb a crate a walker pushes).
constexpr physics::LayerMask PUSHABLE_LAYER = physics::LayerMask::LAYER_3;
constexpr float STREET_HALF_LENGTH = 17.0F; ///< Walkers on the street turn back at this |x|.
constexpr float STREET_WALL_Z = 5.6F;       ///< The street's walls' inner faces (z = ±).
constexpr float STREET_LANES = 4.9F;        ///< Walkers' lanes within |z| ≤ this.
constexpr float HAND_REACH = 0.75F;         ///< A wall within this of a walker's shoulder takes its hand.
constexpr float LIGHT_HIT_SPEED = 2.5F;     ///< A prop meeting a walker this fast (approach speed) staggers it.
constexpr float WRECKING_PIVOT_HEIGHT = 10.0F;
constexpr float WRECKING_ROPE = 8.4F;       ///< The ball's center 1.6 m up at the bottom of its swing (a walker's chest).
constexpr float WRECKING_RADIUS = 0.55F;
constexpr float WRECKING_SPEED = 4.6F;      ///< The speed a crane keeps it at the bottom of its swing (released 30° out).
/// The street's hands on the walls: two-bone IK of each arm (shoulder, elbow, hand), the elbow bending back and down — the CPU
/// path's solvers, the GPU path's chains of the system.
constexpr std::array<animation::TwoBoneDescription, 2> HAND_DESCRIPTIONS{
    animation::TwoBoneDescription{.root = 7, .middle = 8, .end = 9, .pole = gfx::Vector3{.x = 0.5F, .y = 1.0F, .z = -0.6F}, .softness = 0.04F},
    animation::TwoBoneDescription{.root = 11, .middle = 12, .end = 13, .pole = gfx::Vector3{.x = -0.5F, .y = 1.0F, .z = -0.6F}, .softness = 0.04F}};
constexpr std::array<animation::InverseKinematicsChain, 2> HAND_CHAINS{HAND_DESCRIPTIONS[0], HAND_DESCRIPTIONS[1]};
/// The humanoid ragdolls' parts (humanoid_ragdoll_parts()): the GPU feed's entries per walker.
constexpr std::uint32_t HUMANOID_RAGDOLL_PARTS = 12;

// ------------------------------------------------------------------------------------------------- the character

/// The humanoid's joints (the tests' humanoid: pelvis at 1 m, legs 87 cm to the ankles).
auto
humanoid_joints() -> std::vector<animation::JointDescription>
{
    using animation::JointDescription;
    using animation::NO_PARENT_JOINT;
    const auto at = [](float x, float y, float z) { return animation::JointTransform{.translation = {.x = x, .y = y, .z = z}}; };
    return {
        JointDescription{.name = "pelvis", .parent = NO_PARENT_JOINT, .rest = at(0.0F, 1.0F, 0.0F)},
        JointDescription{.name = "spine_01", .parent = 0, .rest = at(0.0F, 0.1F, 0.0F)},
        JointDescription{.name = "spine_02", .parent = 1, .rest = at(0.0F, 0.15F, 0.0F)},
        JointDescription{.name = "spine_03", .parent = 2, .rest = at(0.0F, 0.15F, 0.0F)},
        JointDescription{.name = "neck", .parent = 3, .rest = at(0.0F, 0.15F, 0.0F)},
        JointDescription{.name = "head", .parent = 4, .rest = at(0.0F, 0.1F, 0.0F)},
        JointDescription{.name = "clavicle_l", .parent = 3, .rest = at(0.05F, 0.1F, 0.0F)},
        JointDescription{.name = "upper_arm_l", .parent = 6, .rest = at(0.15F, 0.0F, 0.0F)},
        JointDescription{.name = "lower_arm_l", .parent = 7, .rest = at(0.28F, 0.0F, 0.0F)},
        JointDescription{.name = "hand_l", .parent = 8, .rest = at(0.25F, 0.0F, 0.0F)},
        JointDescription{.name = "clavicle_r", .parent = 3, .rest = at(-0.05F, 0.1F, 0.0F)},
        JointDescription{.name = "upper_arm_r", .parent = 10, .rest = at(-0.15F, 0.0F, 0.0F)},
        JointDescription{.name = "lower_arm_r", .parent = 11, .rest = at(-0.28F, 0.0F, 0.0F)},
        JointDescription{.name = "hand_r", .parent = 12, .rest = at(-0.25F, 0.0F, 0.0F)},
        JointDescription{.name = "thigh_l", .parent = 0, .rest = at(0.1F, -0.05F, 0.0F)},
        JointDescription{.name = "calf_l", .parent = 14, .rest = at(0.0F, -0.45F, 0.0F)},
        JointDescription{.name = "foot_l", .parent = 15, .rest = at(0.0F, -0.42F, 0.0F)},
        JointDescription{.name = "ball_l", .parent = 16, .rest = at(0.0F, -0.05F, 0.12F)},
        JointDescription{.name = "thigh_r", .parent = 0, .rest = at(-0.1F, -0.05F, 0.0F)},
        JointDescription{.name = "calf_r", .parent = 18, .rest = at(0.0F, -0.45F, 0.0F)},
        JointDescription{.name = "foot_r", .parent = 19, .rest = at(0.0F, -0.42F, 0.0F)},
        JointDescription{.name = "ball_r", .parent = 20, .rest = at(0.0F, -0.05F, 0.12F)},
    };
}

/// A rotation track of @p joint: @p amplitude radians about @p axis, a sine of one cycle over @p duration, phase @p phase.
auto
swing_track(animation::JointIndex joint,
            gfx::Vector3 axis,
            float amplitude,
            float phase,
            float offset,
            float duration,
            std::deque<std::vector<float>>& storage) -> animation::ClipTrackDescription
{
    std::vector<float>& times = storage.emplace_back();
    std::vector<float>& values = storage.emplace_back();
    for (int key = 0; key <= 16; ++key)
    {
        const float fraction = static_cast<float>(key) / 16.0F;
        times.push_back(fraction * duration);
        const gfx::Quaternion rotation = gfx::Quaternion::from_axis_angle(axis, offset + amplitude * std::sin(fraction * 6.2831853F + phase));
        values.insert(values.end(), {rotation.x, rotation.y, rotation.z, rotation.w});
    }
    return {.target = animation::TrackTarget::ROTATION, .target_index = joint, .times = times, .values = values};
}

/// A walk cycle (legs and arms swinging, knees bending) of @p duration seconds, or an idle (a slow sway) when @p walking is false.
auto
make_clip(const animation::SkeletonView& skeleton,
          bool walking) -> animation::AnimationClip
{
    std::deque<std::vector<float>> storage; // A deque: the tracks refer to the vectors it holds.
    std::vector<animation::ClipTrackDescription> tracks;
    const float duration = walking ? 1.0F : 3.0F;
    const gfx::Vector3 across{.x = 1.0F};
    if (walking)
    {
        tracks.push_back(swing_track(14, across, 0.45F, 0.0F, 0.0F, duration, storage));
        tracks.push_back(swing_track(18, across, 0.45F, 3.1415927F, 0.0F, duration, storage));
        tracks.push_back(swing_track(15, across, 0.35F, 1.2F, -0.4F, duration, storage));
        tracks.push_back(swing_track(19, across, 0.35F, 1.2F + 3.1415927F, -0.4F, duration, storage));
        tracks.push_back(swing_track(7, {.z = 1.0F}, 0.1F, 0.0F, -1.2F, duration, storage));
        tracks.push_back(swing_track(11, {.z = 1.0F}, 0.1F, 0.0F, 1.2F, duration, storage));
    }
    else
    {
        tracks.push_back(swing_track(2, {.z = 1.0F}, 0.04F, 0.0F, 0.0F, duration, storage));
        tracks.push_back(swing_track(7, {.z = 1.0F}, 0.05F, 0.0F, -1.3F, duration, storage));
        tracks.push_back(swing_track(11, {.z = 1.0F}, 0.05F, 0.0F, 1.3F, duration, storage));
    }
    return animation::AnimationClip{skeleton, {.name = walking ? "walk" : "idle", .duration = duration, .tracks = tracks}};
}

/// The locomotion graph: idle and walk blended by "speed" (0 to 1), in sync.
constexpr animation::AnimationGraphDefinition LOCOMOTION = animation::make_animation_graph([](animation::GraphBuilder& graph) {
    return graph.blend(graph.clip("idle"), graph.clip("walk"), graph.float_parameter("speed"));
});

/// The legs, pelvis and spine the adaptive layers move.
auto
humanoid_rig() -> animation::ProceduralRig
{
    animation::ProceduralRig rig{.pelvis = 0, .foot_count = 2, .lean = 2};
    rig.feet[0] = {.thigh = 14, .calf = 15, .foot = 16, .ankle_height = 0.08F};
    rig.feet[1] = {.thigh = 18, .calf = 19, .foot = 20, .ankle_height = 0.08F};
    return rig;
}

/// Where a character is in its life.
enum class Phase : std::uint8_t
{
    WALKING,
    KNOCKED,   ///< Its ragdoll simulated.
    GETTING_UP ///< Blending back to the animation.
};

/// One walker.
struct Walker
{
    animation::Character character;
    std::unique_ptr<animation::RagdollInstance> ragdoll{};
    std::unique_ptr<animation::ActiveRagdollController> controller{};
#if GFX_SANDBOX_GPU_ANIMATION
    std::unique_ptr<animation::GpuActiveRagdoll> gpu_active{}; ///< --animation gpu: its muscles in the evaluation pass.
#endif
    animation::RagdollBlendController blend{0.12F, 0.6F};
    std::vector<animation::SoaJointTransform> previous_pose{};
    std::vector<animation::SoaJointTransform> ragdoll_pose{};
    std::vector<animation::SoaJointTransform> shown_pose{};
    gfx::Transform world{};
    gfx::Transform previous_world{};
    float radius = 5.0F;   ///< The circle it walks.
    float angle = 0.0F;
    float speed = 1.3F;    ///< m/s.
    float direction = 1.0F; ///< +1: around the circle counterclockwise seen from above (angle growing), -1: back.
    float lane = 0.0F;      ///< The street: its lane (z); it walks along x.
    float x = 0.0F;         ///< The street: where along its lane.
    animation::WeightSpring hand_weight{0.06F}; ///< The street: its hand on the wall (0 to 1).
    Phase phase = Phase::WALKING;
    animation::RagdollMode knocked_mode = animation::RagdollMode::PASSIVE;
    float phase_time = 0.0F;
    std::uint32_t knocked = 0;
    std::uint32_t got_up = 0;
};

// ------------------------------------------------------------------------------------------------- options

/// The world the walkers walk.
enum class Layout : std::uint8_t
{
    PARK,   ///< Circles over a floor, stairs and a ridge; balls shot at them.
    STREET, ///< Lanes between two walls, a ramp, a platform and stairs; props, a wrecking ball, hands on the walls.
};

struct Options
{
    std::optional<platform::PlatformBackendKind> backend{};
    Layout layout = Layout::PARK;
    std::optional<physics::PhysicsBackendKind> physics{}; ///< The GPU backend (when built; Box3D otherwise).
    std::optional<bool> gpu_animation{};                  ///< The animation on the GPU (by default with the GPU backend).
    std::optional<std::uint32_t> characters{};             ///< 48 in the park, 40 on the street.
    std::optional<animation::RagdollMode> mode{};          ///< Passive in the park, active on the street.
    std::optional<std::uint32_t> step_rate{};              ///< Steps (and frames) a simulated second: 60 in the park, 240 on the street.
    std::optional<std::size_t> physical_device{};
    std::uint32_t threads = std::max(1U, std::thread::hardware_concurrency() / 2U);
    std::optional<std::uint64_t> frames{};
    bool script = false;
    bool validation = false;
    std::optional<std::string> capture{};
    std::optional<std::uint64_t> capture_frame{};
    std::optional<std::string> trace{};
    bool unlocked = false;
};

/// --trace: a profiler frame for the scope of an example frame (whatever way the frame ends).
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

auto
parse_options(std::span<char* const> arguments) -> std::optional<Options>
{
    Options options;
    for (std::size_t index = 1; index < arguments.size(); ++index)
    {
        const std::string_view argument = arguments[index];
        const bool has_value = index + 1 < arguments.size();
        const auto number = [&](auto& target) {
            const std::string_view text = arguments[++index];
            return std::from_chars(text.data(), text.data() + text.size(), target).ec == std::errc{};
        };
        if (argument == "--backend" && has_value)
        {
            const std::string_view name = arguments[++index];
            options.backend = name == "glfw" ? platform::PlatformBackendKind::GLFW : platform::PlatformBackendKind::SDL3;
        }
        else if (argument == "--physics" && has_value)
        {
            const std::string_view name = arguments[++index];
            options.physics = name == "reference"  ? physics::PhysicsBackendKind::REFERENCE
                              : name == "gpu_xpbd" ? physics::PhysicsBackendKind::GPU_XPBD
                                                   : physics::PhysicsBackendKind::BOX3D;
        }
        else if (argument == "--animation" && has_value)
        {
            options.gpu_animation = std::string_view{arguments[++index]} == "gpu";
        }
        else if (argument == "--unlocked")
        {
            options.unlocked = true;
        }
        else if (argument == "--step-rate" && has_value)
        {
            std::uint32_t rate = 0;
            if (!number(rate) || rate < 30 || rate > 1000)
            {
                std::println(std::cerr, "--step-rate needs 30 to 1000 steps a second");
                return std::nullopt;
            }
            options.step_rate = rate;
        }
        else if (argument == "--scene" && has_value)
        {
            options.layout = std::string_view{arguments[++index]} == "street" ? Layout::STREET : Layout::PARK;
        }
        else if (argument == "--trace" && has_value)
        {
            options.trace = arguments[++index];
        }
        else if (argument == "--characters" && has_value)
        {
            std::uint32_t characters = 0;
            if (!number(characters) || characters == 0 || characters > 512)
            {
                std::println(std::cerr, "--characters needs 1 to 512");
                return std::nullopt;
            }
            options.characters = characters;
        }
        else if (argument == "--mode" && has_value)
        {
            options.mode = std::string_view{arguments[++index]} == "active" ? animation::RagdollMode::ACTIVE : animation::RagdollMode::PASSIVE;
        }
        else if (argument == "--device" && has_value)
        {
            std::size_t device = 0;
            if (!number(device))
            {
                return std::nullopt;
            }
            options.physical_device = device;
        }
        else if (argument == "--threads" && has_value)
        {
            if (!number(options.threads) || options.threads == 0)
            {
                return std::nullopt;
            }
        }
        else if (argument == "--frames" && has_value)
        {
            std::uint64_t frames = 0;
            if (!number(frames))
            {
                return std::nullopt;
            }
            options.frames = frames;
        }
        else if (argument == "--capture" && has_value)
        {
            options.capture = arguments[++index];
        }
        else if (argument == "--capture-frame" && has_value)
        {
            std::uint64_t frame = 0;
            if (!number(frame))
            {
                return std::nullopt;
            }
            options.capture_frame = frame;
        }
        else if (argument == "--script")
        {
            options.script = true;
        }
        else if (argument == "--validation")
        {
            options.validation = true;
        }
        else
        {
            std::println(std::cerr, "usage: gfx_animation_example [--backend sdl3|glfw] [--scene park|street] [--physics box3d|reference|gpu_xpbd] "
                                    "[--characters <count>] [--mode passive|active] [--device <index>] [--threads <count>] [--frames <count>] [--script] "
                                    "[--validation] [--capture <file.ppm>] [--capture-frame <index>] [--trace <file.json>] [--unlocked]");
            return std::nullopt;
        }
    }
    if (options.script && !options.frames)
    {
        // Ten simulated seconds.
        options.frames = 10 * std::uint64_t{options.step_rate.value_or(options.layout == Layout::STREET ? STREET_STEP_RATE : PARK_STEP_RATE)};
    }
    if (!options.physics)
    {
        options.physics = GFX_SANDBOX_GPU_XPBD ? physics::PhysicsBackendKind::GPU_XPBD : physics::PhysicsBackendKind::BOX3D;
    }
    if (!options.gpu_animation)
    {
        options.gpu_animation = GFX_SANDBOX_GPU_ANIMATION && options.physics == physics::PhysicsBackendKind::GPU_XPBD;
    }
    if (!options.mode)
    {
        options.mode = options.layout == Layout::STREET ? animation::RagdollMode::ACTIVE : animation::RagdollMode::PASSIVE;
    }
    return options;
}

// ------------------------------------------------------------------------------------------------- helpers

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

#if GFX_SANDBOX_GPU_ANIMATION
/// --animation gpu: the mesh the GPU resolver evaluates characters for — one vertex at each joint's rest place, weighted to it
/// alone (never skinned: GPU_VERTEX characters' palettes are read by the bones' pass).
auto
joint_mesh(const animation::SkeletonView& skeleton) -> animation::SkinnedMesh
{
    std::vector<gfx::Vector3> positions;
    std::vector<gfx::Vector3> normals;
    std::vector<gfx::Vector4> tangents;
    std::vector<std::uint8_t> joints;
    std::vector<float> weights;
    for (std::uint32_t joint = 0; joint < skeleton.joint_count(); ++joint)
    {
        positions.push_back(animation::model_transform(skeleton, skeleton.rest_pose(), static_cast<animation::JointIndex>(joint)).translation);
        normals.push_back({.y = 1.0F});
        tangents.push_back({.x = 1.0F, .w = 1.0F});
        joints.insert(joints.end(), {static_cast<std::uint8_t>(joint), 0, 0, 0});
        weights.insert(weights.end(), {1.0F, 0.0F, 0.0F, 0.0F});
    }
    return animation::SkinnedMesh{{.name = "joints", .influences = 4, .palette_size = skeleton.joint_count(), .positions = positions, .normals = normals,
                                   .tangents = tangents, .joints = joints, .weights = weights}};
}
#endif

/// The rotation turning +y onto the unit @p direction.
auto
from_up(gfx::Vector3 direction) -> gfx::Quaternion
{
    const float cosine = gfx::dot(gfx::Vector3{.y = 1.0F}, direction);
    if (cosine > 0.99999F)
    {
        return {};
    }
    if (cosine < -0.99999F)
    {
        return gfx::Quaternion::from_axis_angle({.x = 1.0F}, 3.1415927F);
    }
    return gfx::Quaternion::from_axis_angle(gfx::normalized(gfx::cross({.y = 1.0F}, direction)), std::acos(std::clamp(cosine, -1.0F, 1.0F)));
}

/// The color of an update path.
auto
path_color(const animation::ExecutionChoice& choice,
           Phase phase) -> physics::DebugColor
{
    if (phase != Phase::WALKING)
    {
        return {.red = 230, .green = 110, .blue = 60};
    }
    if (choice.joints == animation::JointSource::SKIPPED)
    {
        return {.red = 120, .green = 120, .blue = 120};
    }
    switch (choice.update_interval)
    {
        case 1: return {.red = 80, .green = 140, .blue = 235};
        case 2: return {.red = 90, .green = 200, .blue = 110};
        default: return {.red = 225, .green = 205, .blue = 80};
    }
}

/// The ground's height under (x, z) from a ray straight down from @p top (0 when nothing is there).
auto
ground_height(const animation::GroundProbe& probe,
              float x,
              float z,
              float top) -> float
{
    const std::array requests{animation::ProbeRequest{.origin = {.x = x, .y = top, .z = z}, .direction = {.y = -1.0F}, .length = top + 4.0F}};
    std::array<animation::ProbeResult, 1> results{};
    probe.cast(requests, results);
    return results[0].hit ? results[0].point.y : 0.0F;
}

// ------------------------------------------------------------------------------------------------- the program

auto
run(const Options& options) -> int
{
    // The step (and the frame's simulated time): 1/60 s in the park, 1/240 s on the street (one substep each, its solver).
    const std::uint32_t steps_per_second = options.step_rate.value_or(options.layout == Layout::STREET ? STREET_STEP_RATE : PARK_STEP_RATE);
    const float step_seconds = 1.0F / static_cast<float>(steps_per_second);
    // The window, the GPU, the UI (as the physics sandbox).
    const std::vector<platform::PlatformBackendKind> backends = platform::available_platform_backends();
    if (backends.empty())
    {
        std::println(std::cerr, "no platform backend is available");
        return 1;
    }
    const physics::PhysicsBackendKind physics_backend = *options.physics;
    const bool gpu_physics = physics_backend == physics::PhysicsBackendKind::GPU_XPBD;
    if (gpu_physics && !GFX_SANDBOX_GPU_XPBD)
    {
        std::println(std::cerr, "this build has no GPU physics backend (GFX_PHYSICS_BACKEND_GPU_XPBD off)");
        return 1;
    }
    if (!gpu_physics && !physics::physics_backend_availability(physics_backend).available)
    {
        std::println(std::cerr, "the {} physics backend is unavailable: {}", physics_backend, physics::physics_backend_availability(physics_backend).reason);
        return 1;
    }
    const std::unique_ptr<platform::Platform> host = platform::create_platform(options.backend.value_or(backends.front()), {.application_name = TITLE});
    platform::WindowDescription window_description;
    window_description.title = TITLE;
    window_description.size = INITIAL_SIZE;
    window_description.surface_api = platform::SurfaceApi::VULKAN;
    if (options.frames)
    {
        window_description.flags &= ~platform::WindowFlag::FOCUS_ON_SHOW;
    }
    const std::unique_ptr<platform::Window> window = host->create_window(window_description);
    ValidationErrors validation_errors;
    const std::unique_ptr<gfx::Instance> instance = gfx::create_instance(
        gfx::BackendKind::VULKAN, {.application_name = TITLE,
                                   .enable_validation = options.validation,
                                   .debug_message_severities = gfx::DebugMessageSeverity::WARNING | gfx::DebugMessageSeverity::CRITICAL,
                                   .debug_callback = [&validation_errors](const gfx::DebugMessage& message) { validation_errors.report(message); }});
    gfx::PhysicalDevice& physical_device =
        options.physical_device ? instance->physical_device(*options.physical_device) : instance->select_physical_device();
    // A compute queue beside the graphics one for the GPU backend's steps (it falls back to the graphics queue without).
    static constexpr std::array QUEUES{gfx::QueueRequest{.type = gfx::QueueType::GRAPHICS, .count = 1, .priority = 1.0F}};
    static constexpr std::array GPU_PHYSICS_QUEUES{gfx::QueueRequest{.type = gfx::QueueType::GRAPHICS, .count = 1, .priority = 1.0F},
                                                   gfx::QueueRequest{.type = gfx::QueueType::COMPUTE, .count = 1, .priority = 1.0F}};
    const std::unique_ptr<gfx::Device> device = physical_device.create_device(
        {.queues = gpu_physics ? std::span<const gfx::QueueRequest>{GPU_PHYSICS_QUEUES} : std::span<const gfx::QueueRequest>{QUEUES},
         .debug_name = "animation example device"});
    gfx::Queue& queue = device->queue(gfx::QueueType::GRAPHICS);
    const gfx::SurfaceSupport support = physical_device.surface_support(window->native_handle());
    const bool capturing = options.capture.has_value() && gfx::has_all(support.supported_usage, gfx::ImageUsage::TRANSFER_SOURCE);
    platform::WindowSwapchain presentation{
        *device, *window,
        {.format = choose_format(support),
         .present_mode = !options.unlocked                                               ? gfx::PresentMode::FIFO
                         : std::ranges::contains(support.present_modes, gfx::PresentMode::MAILBOX) ? gfx::PresentMode::MAILBOX
                         : std::ranges::contains(support.present_modes, gfx::PresentMode::IMMEDIATE) ? gfx::PresentMode::IMMEDIATE
                                                                                                     : gfx::PresentMode::FIFO,
         .usage = capturing ? gfx::ImageUsage::COLOR_ATTACHMENT | gfx::ImageUsage::TRANSFER_SOURCE : gfx::ImageUsage::COLOR_ATTACHMENT,
         .debug_name = "animation example swapchain"}};
    const gfx::DeviceLimits& limits = physical_device.properties().limits;
    const gfx::SampleCount samples = gfx::has_all(limits.color_sample_counts, gfx::SampleCount::FOUR) && gfx::has_all(limits.depth_sample_counts, gfx::SampleCount::FOUR)
                                         ? gfx::SampleCount::FOUR
                                         : gfx::SampleCount::ONE;
    gfx::FrameTimeline timeline{*device, FRAMES_IN_FLIGHT};
    gfx::FrameCommandPools command_pools{*device, {.queue_type = gfx::QueueType::GRAPHICS, .debug_name = "animation example commands"}, timeline.timeline(),
                                         FRAMES_IN_FLIGHT};
    gfx::ui::UiWindowServices ui_services{*host, *window};
    gfx::ui::UiContext ui{{.services = &ui_services}};
    ui.load_font(gfx::ui::FontAtlas::load(sandbox_font), INTERFACE_FONT_SIZE);
    gfx::ui::UiPlatformInput ui_input{*window};
    gfx::ui::UiRenderer ui_renderer{*device, ui.fonts(), {.color_format = presentation.format(), .frames_in_flight = FRAMES_IN_FLIGHT}};
    SceneRenderer renderer{*device, {.color_format = presentation.format(), .samples = samples, .frames_in_flight = FRAMES_IN_FLIGHT, .frame_bytes = 16ULL << 20U}};
    const std::unique_ptr<camera::Camera> view_camera = camera::create_camera(
        {.projection = camera::PerspectiveProjection{.vertical_field_of_view = 0.9F, .aspect_ratio = 1.6F, .near_plane = 0.05F,
                                                     .far_plane = camera::INFINITE_FAR_PLANE},
         .clip = {.reversed_depth = true, .y_axis = camera::NormalizedDeviceYAxis::DOWN}});
    CameraRig rig{camera::OrbitControllerDescription{.distance = 22.0F, .maximum_distance = 200.0F}};
    const bool street = options.layout == Layout::STREET;
    if (street)
    {
        rig.aim({.x = -1.5F, .y = 0.8F}, 21.0F, 0.3F, -0.6F);
    }
    else
    {
        rig.aim({.y = 0.5F}, 22.0F, 0.6F, -0.55F);
    }

    // The world: a floor, stairs on one side, a slope on the other; balls shot into it.
    physics::ThreadTaskScheduler scheduler{options.threads};
    // Steps run on the world's own thread (begin_step() at a frame's end, wait_step() at the next frame's start).
    physics::PhysicsWorldDescription world_description{.asynchronous_stepping = true, .task_scheduler = &scheduler, .debug_name = "animation example world"};
    if (street)
    {
        // 240 steps a second of one substep each: the substeps of 60 steps of four, one velocity pass a substep (XPBD's).
        world_description.solver.sub_steps = std::max(1U, 240U / steps_per_second);
        world_description.solver.velocity_iterations = 1;
    }
    std::unique_ptr<physics::PhysicsWorld> world;
#if GFX_SANDBOX_GPU_XPBD
    if (gpu_physics)
    {
        world = physics::gpu_xpbd::create_physics_world(world_description, *device);
    }
#endif
    if (world == nullptr)
    {
        world = physics::create_physics_world(world_description, physics_backend);
    }
    struct Static
    {
        std::unique_ptr<physics::RigidBody> body;
        std::unique_ptr<physics::Collider> collider;
        std::shared_ptr<const physics::Shape> shape;
        gfx::Transform pose;
        physics::DebugColor color;
    };
    std::vector<Static> statics;
    const auto add_static = [&](gfx::Vector3 half_extents, const gfx::Transform& pose, physics::DebugColor color, std::uint32_t flags = 0) {
        Static made{.body = {}, .collider = {}, .shape = physics::make_shape(physics::BoxShape{.half_extents = half_extents}), .pose = pose, .color = color};
        made.body = world->create_rigid_body({.kind = physics::BodyKind::STATIC, .pose = pose});
        made.collider = made.body->add_collider({.shape = made.shape});
        statics.push_back(std::move(made));
        static_cast<void>(flags);
    };
    add_static({.x = 30.0F, .y = 0.5F, .z = 30.0F}, {.position = {.y = -0.5F}}, {.red = 70, .green = 74, .blue = 82});
    const physics::DebugColor stone{.red = 150, .green = 130, .blue = 100};
    if (street)
    {
        // Two walls along the street (3 m high, their inner faces at z = ±STREET_WALL_Z), its ends closed; across it a ramp
        // rising 0.6 m over 4 m (x 3 to 7), a platform (x 7 to 11) and three steps down (x 11 to 12.5).
        const physics::DebugColor brick{.red = 160, .green = 92, .blue = 72};
        for (const float side : {-1.0F, 1.0F})
        {
            add_static({.x = 20.0F, .y = 1.5F, .z = 0.2F}, {.position = {.y = 1.5F, .z = side * (STREET_WALL_Z + 0.2F)}}, brick);
            add_static({.x = 0.2F, .y = 1.5F, .z = STREET_WALL_Z}, {.position = {.x = side * 19.8F, .y = 1.5F}}, brick);
        }
        const float ramp_angle = std::atan(0.6F / 4.0F);
        add_static({.x = 0.5F * std::hypot(4.0F, 0.6F), .y = 0.05F, .z = STREET_WALL_Z},
                   {.position = {.x = 5.0F, .y = 0.3F - 0.05F / std::cos(ramp_angle)}, .orientation = gfx::Quaternion::from_axis_angle({.z = 1.0F}, ramp_angle)},
                   stone);
        add_static({.x = 2.0F, .y = 0.3F, .z = STREET_WALL_Z}, {.position = {.x = 9.0F, .y = 0.3F}}, stone);
        for (int step = 0; step < 3; ++step)
        {
            const float top = 0.15F * static_cast<float>(3 - step);
            add_static({.x = 0.25F, .y = 0.5F * top, .z = STREET_WALL_Z}, {.position = {.x = 11.25F + 0.5F * static_cast<float>(step), .y = 0.5F * top}}, stone);
        }
    }
    // Stairs across the walkers' circles at x = 8, where they walk along z: six steps of 15 cm and 40 cm up toward +z, a
    // landing, five steps down. Walkers meeting them from a side turn back (the steering below).
    for (int step = 0; step < (street ? 0 : 6); ++step)
    {
        const float top = 0.15F * static_cast<float>(step + 1);
        add_static({.x = 1.2F, .y = top * 0.5F, .z = 0.2F}, {.position = {.x = 8.0F, .y = top * 0.5F, .z = -2.4F + 0.4F * static_cast<float>(step)}}, stone);
    }
    if (!street)
    {
        add_static({.x = 1.2F, .y = 0.45F, .z = 0.4F}, {.position = {.x = 8.0F, .y = 0.45F, .z = 0.2F}}, stone);
    }
    for (int step = 0; step < (street ? 0 : 5); ++step)
    {
        const float top = 0.15F * static_cast<float>(5 - step);
        add_static({.x = 1.2F, .y = top * 0.5F, .z = 0.2F}, {.position = {.x = 8.0F, .y = top * 0.5F, .z = 0.8F + 0.4F * static_cast<float>(step)}}, stone);
    }
    // A ridge across the circles at x = -8: two plates rising 0.5 m over 3 m toward z = 0, their low edges in the floor.
    const float ridge_angle = std::atan(0.5F / 3.0F);
    const physics::DebugColor grass{.red = 110, .green = 150, .blue = 110};
    if (!street)
    {
        add_static({.x = 1.3F, .y = 0.05F, .z = 1.53F}, {.position = {.x = -8.0F, .y = 0.2F, .z = -1.5F}, .orientation = gfx::Quaternion::from_axis_angle({.x = 1.0F}, -ridge_angle)}, grass);
        add_static({.x = 1.3F, .y = 0.05F, .z = 1.53F}, {.position = {.x = -8.0F, .y = 0.2F, .z = 1.5F}, .orientation = gfx::Quaternion::from_axis_angle({.x = 1.0F}, ridge_angle)}, grass);
    }

    // The street's props: crates and barrels the walkers' ragdolls push aside, and a wrecking ball on a rope swinging across
    // the street at x = -6 (a crane keeps it swinging: its speed at the bottom restored to WRECKING_SPEED).
    struct Prop
    {
        std::unique_ptr<physics::RigidBody> body;
        std::unique_ptr<physics::Collider> collider;
        std::shared_ptr<const physics::Shape> shape;
        gfx::Vector3 start{};
        physics::DebugColor color{};
    };
    std::vector<Prop> props;
    std::unordered_set<physics::ColliderHandle> prop_colliders;
    std::unique_ptr<physics::RigidBody> wrecking_ball;
    std::unique_ptr<physics::Collider> wrecking_collider;
    std::unique_ptr<physics::Joint> wrecking_rope;
    const std::shared_ptr<const physics::Shape> wrecking_shape = physics::make_shape(physics::SphereShape{.radius = WRECKING_RADIUS});
    const gfx::Vector3 wrecking_pivot{.x = -6.0F, .y = WRECKING_PIVOT_HEIGHT};
    if (street)
    {
        const float release = 30.0F * 3.1415927F / 180.0F;
        wrecking_ball = world->create_rigid_body(
            {.pose = {.position = wrecking_pivot + gfx::Vector3{.y = -WRECKING_ROPE * std::cos(release), .z = -WRECKING_ROPE * std::sin(release)}},
             .motion_quality = physics::MotionQuality::CONTINUOUS});
        wrecking_collider = wrecking_ball->add_collider({.shape = wrecking_shape, .density = 2500.0F, .filter = {.category = PROP_LAYER}});
        wrecking_rope = world->create_joint(physics::distance_joint({.first = wrecking_ball->handle(), .second = {}, .anchor_first = {}, .anchor_second = wrecking_pivot,
                                                                     .length = WRECKING_ROPE}));
    }
    world->step(step_seconds);
    // With the GPU backend the probes ask the framework's query engine (its BVH on the CPU): a query the GPU answers waits for a
    // submission (about 0.14 ms each).
    const physics::QueryEngine probe_engine = gpu_physics ? physics::QueryEngine::ABSTRACTION : physics::QueryEngine::BACKEND;
    const animation::PhysicsGroundProbe ground{
        *world, {.engine = probe_engine, .layers = ~(std::to_underlying(RAGDOLL_LAYER) | std::to_underlying(PROP_LAYER) | std::to_underlying(PUSHABLE_LAYER))}};
    const animation::PhysicsGroundProbe feet_ground{*world, {.engine = probe_engine, .layers = ~(std::to_underlying(RAGDOLL_LAYER) | std::to_underlying(PUSHABLE_LAYER))}};

    // The animation: a library, the system with its policy, one rig for every walker.
    animation::AnimationLibrary library;
    animation::Skeleton humanoid{"humanoid", humanoid_joints()};
    const animation::SkeletonView skeleton = humanoid.view();
    const animation::ClipHandle idle = library.add_clip(make_clip(skeleton, false));
    const animation::ClipHandle walk = library.add_clip(make_clip(skeleton, true));
    const animation::SkeletonHandle skeleton_handle = library.add_skeleton(std::move(humanoid));
    const animation::SkeletonView shared_skeleton = library.skeleton(skeleton_handle);
    const animation::AnimationGraphHandle graph = library.add_graph(animation::AnimationGraph{LOCOMOTION});
    const std::array clips{animation::ClipSlotBinding{.slot = "idle"_clip_slot, .clip = idle}, animation::ClipSlotBinding{.slot = "walk"_clip_slot, .clip = walk}};
    const std::uint32_t character_count = options.characters.value_or(street ? 40U : 48U);
    // --animation gpu: the resolver (before the system: the characters it evaluates are released into it), its mesh of the
    // joints and their skin (identity inverse binds: a palette entry is its joint's model transform), its probes and ragdolls
    // through the GPU world.
    const bool gpu_animation = *options.gpu_animation;
#if GFX_SANDBOX_GPU_ANIMATION
    std::unique_ptr<animation::GpuAnimationResolver> resolver;
    animation::SkinnedMeshHandle joints_mesh{};
    if (gpu_animation)
    {
        std::vector<animation::SkinJoint> skin_joints;
        for (std::uint32_t joint = 0; joint < shared_skeleton.joint_count(); ++joint)
        {
            skin_joints.push_back({.joint = static_cast<animation::JointIndex>(joint), .inverse_bind = animation::AffineMatrix{}});
        }
        const animation::SkinHandle skin = library.add_skin(animation::Skin{shared_skeleton, "joints", skin_joints});
        joints_mesh = library.add_mesh(joint_mesh(shared_skeleton), skin);
        resolver = std::make_unique<animation::GpuAnimationResolver>(
            *device, library,
            animation::GpuAnimationResolverDescription{.frames_in_flight = FRAMES_IN_FLIGHT,
                                                       .maximum_characters = character_count,
                                                       .maximum_palette_entries = character_count * shared_skeleton.joint_count(),
                                                       .adaptive_characters = character_count,
                                                       .ragdoll_parts = character_count * HUMANOID_RAGDOLL_PARTS,
                                                       .debug_name = "animation example"});
    }
#else
    if (gpu_animation)
    {
        std::println(std::cerr, "this build has no GPU animation (gfx::animation_gpu_physics: the GPU resolver and the GPU physics backend)");
        return 1;
    }
#endif
    gfx::ThreadJobScheduler jobs{options.threads};
    animation::AnimationSystem system{library, {.scheduler = &jobs}};
#if GFX_SANDBOX_GPU_ANIMATION
    std::unique_ptr<animation::GpuGroundProbes> gpu_probes;
    std::unique_ptr<animation::GpuRagdollFeed> feed;
    if (gpu_animation)
    {
        system.attach_gpu_resolver(resolver.get());
        gpu_probes = std::make_unique<animation::GpuGroundProbes>(
            *resolver, *world, animation::GpuGroundProbeDescription{.layers = ~(std::to_underlying(RAGDOLL_LAYER) | std::to_underlying(PUSHABLE_LAYER))});
        feed = std::make_unique<animation::GpuRagdollFeed>(*resolver, *world);
    }
#endif
    animation::DefaultExecutionPolicy policy{{}};
    system.set_policy(&policy);
    animation::ProceduralPosePipeline adaptive{humanoid_rig()};
    const std::vector<animation::RagdollPartDescription> parts =
        animation::humanoid_ragdoll_parts(0, 1, 3, 5, {7, 8, 9}, {11, 12, 13}, {14, 15, 16}, {18, 19, 20});
    animation::RagdollSystem ragdolls{&jobs};
    const animation::ActiveRagdollDescription active{.root_assist_force = 3000.0F, .root_assist_torque = 1200.0F};
    // The street's hands on the walls: two-bone IK of each arm (shoulder, elbow, hand), the elbow bending back and down.
    const std::array hand_solvers{animation::TwoBoneSolver{HAND_DESCRIPTIONS[0]}, animation::TwoBoneSolver{HAND_DESCRIPTIONS[1]}};

    std::deque<Walker> walkers;
    std::unordered_map<physics::ColliderHandle, std::size_t> owners; ///< A ragdoll collider → its walker.
    std::mt19937 generator{7};
    std::uniform_real_distribution<float> unit{0.0F, 1.0F};
    for (std::uint32_t index = 0; index < character_count; ++index)
    {
        animation::CharacterDescription description{.graph = graph, .skeleton = skeleton_handle, .clips = clips, .bounding_radius = 1.0F, .procedural = &adaptive};
#if GFX_SANDBOX_GPU_ANIMATION
        if (gpu_animation)
        {
            description.mesh = joints_mesh;
            description.inverse_kinematics = HAND_CHAINS;
        }
#endif
        Walker& walker = walkers.emplace_back(Walker{.character = system.create_character(description)});
        walker.radius = 3.0F + 8.0F * unit(generator);
        walker.angle = 6.2831853F * unit(generator);
        walker.speed = 0.8F + 0.8F * unit(generator);
        walker.character.set_parameter("speed"_parameter, std::min(1.0F, walker.speed / 1.4F));
        walker.previous_pose.assign(shared_skeleton.rest_pose().begin(), shared_skeleton.rest_pose().end());
        walker.ragdoll_pose = walker.previous_pose;
        walker.shown_pose = walker.previous_pose;
        walker.direction = unit(generator) < 0.5F ? -1.0F : 1.0F;
        float start_x = walker.radius * std::cos(walker.angle);
        float start_z = walker.radius * std::sin(walker.angle);
        gfx::Quaternion facing = gfx::Quaternion::from_axis_angle({.y = 1.0F}, -walker.angle + (walker.direction < 0.0F ? 3.1415927F : 0.0F));
        if (street)
        {
            // A lane along the street (some beside the walls: their hands), walking along x (the model faces +z).
            // A third of them beside a wall (their hands on it), the others anywhere between.
            const float lane_unit = unit(generator);
            const float wall_side = unit(generator) < 0.5F ? -1.0F : 1.0F;
            walker.lane = index % 3 == 0 ? wall_side * (STREET_LANES - 0.3F * lane_unit) : (2.0F * lane_unit - 1.0F) * (STREET_LANES - 0.6F);
            walker.x = (2.0F * unit(generator) - 1.0F) * STREET_HALF_LENGTH;
            start_x = walker.x;
            start_z = walker.lane;
            facing = gfx::Quaternion::from_axis_angle({.y = 1.0F}, walker.direction * 1.5707964F);
        }
        walker.world = {.position = {.x = start_x, .y = ground_height(ground, start_x, start_z, 2.0F), .z = start_z}, .orientation = facing};
        walker.previous_world = walker.world;
        walker.ragdoll = std::make_unique<animation::RagdollInstance>(
            animation::RagdollBuilder::build(*world, shared_skeleton, {.parts = parts, .filter = {.category = RAGDOLL_LAYER}}, walker.previous_pose, walker.world));
        walker.controller = std::make_unique<animation::ActiveRagdollController>(*walker.ragdoll, shared_skeleton, active);
#if GFX_SANDBOX_GPU_ANIMATION
        if (gpu_animation)
        {
            walker.character.set_world_transform(walker.world);
            if (!feed->add(walker.character.handle(), *walker.ragdoll))
            {
                std::println(std::cerr, "the GPU resolver has no room for walker {}'s ragdoll", index);
                return 1;
            }
            walker.gpu_active = std::make_unique<animation::GpuActiveRagdoll>(*feed, walker.character.handle(), *walker.ragdoll, shared_skeleton, active);
        }
#endif
        for (std::uint32_t part = 0; part < walker.ragdoll->part_count(); ++part)
        {
            owners.emplace(walker.ragdoll->collider(part).handle(), walkers.size() - 1);
        }
    }

    if (street)
    {
        // Crates and barrels clear of the walkers' starts (a ragdoll part starting inside a crate would launch it).
        const auto crate = physics::make_shape(physics::BoxShape{.half_extents = {.x = 0.25F, .y = 0.25F, .z = 0.25F}});
        const auto barrel = physics::make_shape(physics::CylinderShape{.half_height = 0.42F, .radius = 0.28F});
        std::mt19937 placement{11};
        std::uniform_real_distribution<float> along{-15.5F, 15.5F};
        std::uniform_real_distribution<float> across{-4.6F, 4.6F};
        for (int index = 0; index < 48; ++index)
        {
            const bool is_barrel = index % 4 == 3;
            gfx::Vector3 position{.x = along(placement), .z = across(placement)};
            if (position.x > 2.5F && position.x < 13.0F)
            {
                position.x -= 16.0F; // off the ramp, the platform and the stairs
            }
            position.y = is_barrel ? 0.42F : 0.25F;
            const bool clear = std::ranges::none_of(walkers, [&](const Walker& walker) {
                return std::hypot(walker.world.position.x - position.x, walker.world.position.z - position.z) < 1.2F;
            });
            if (!clear)
            {
                continue;
            }
            Prop prop{.body = world->create_rigid_body({.pose = {.position = position}}), .collider = {}, .shape = is_barrel ? barrel : crate, .start = position,
                      .color = is_barrel ? physics::DebugColor{.red = 70, .green = 110, .blue = 150} : physics::DebugColor{.red = 175, .green = 140, .blue = 90}};
            prop.collider = prop.body->add_collider({.shape = prop.shape, .material = {.friction = {.static_coefficient = 0.55F, .dynamic_coefficient = 0.55F}},
                                                     .density = is_barrel ? 160.0F : 120.0F, .filter = {.category = PUSHABLE_LAYER}});
            prop_colliders.insert(prop.collider->handle());
            props.push_back(std::move(prop));
        }
    }

    // The bones' capsules (one shape per bone), the balls.
    std::vector<std::shared_ptr<const physics::Shape>> bone_shapes(shared_skeleton.joint_count());
    for (std::uint32_t joint = 1; joint < shared_skeleton.joint_count(); ++joint)
    {
        const float length = gfx::length(shared_skeleton.rest_transform(static_cast<animation::JointIndex>(joint)).translation);
        bone_shapes[joint] = physics::make_shape(physics::CapsuleShape{.half_height = std::max(length * 0.5F - 0.035F, 0.005F), .radius = 0.035F});
    }
    const std::shared_ptr<const physics::Shape> ball_shape = physics::make_shape(physics::SphereShape{.radius = 0.12F});
#if GFX_SANDBOX_GPU_ANIMATION
    // --animation gpu: the bones' pass (bones.comp) writing the renderer's instances from the palettes, its inputs per frame.
    std::unique_ptr<gfx::ShaderModule> bones_module;
    std::shared_ptr<gfx::ComputePipeline> bones_pipeline;
    std::unique_ptr<gfx::Buffer> bone_instances;
    std::optional<gfx::TransientBufferAllocator> bone_inputs;
    std::unique_ptr<gfx::TimelineSemaphore> animation_timeline; ///< The animation's own submissions (the step waits for them).
    std::uint64_t animation_value = 0;
    if (gpu_animation)
    {
        animation_timeline = device->create_timeline_semaphore({.debug_name = "animation example animation"});
        bones_module = device->create_shader_module(physics_sandbox::shaders::bones_comp);
        bones_pipeline = device->create_compute_pipeline({.shader = bones_module->handle(), .debug_name = "animation example bones"});
        bone_instances = device->create_buffer({.size = std::uint64_t{character_count} * shared_skeleton.joint_count() * 9 * 4,
                                                .usage = gfx::BufferUsage::STORAGE,
                                                .debug_name = "animation example bone instances"});
        bone_inputs.emplace(*device, (std::uint64_t{character_count} * 12 + shared_skeleton.joint_count() + 16) * 4, FRAMES_IN_FLIGHT, gfx::BufferUsage::STORAGE,
                            gfx::MemoryLocation::HOST_UPLOAD, "animation example bone inputs");
    }
#endif
    struct Ball
    {
        std::unique_ptr<physics::RigidBody> body;
        std::unique_ptr<physics::Collider> collider;
    };
    std::deque<Ball> balls;
    std::unordered_set<physics::ColliderHandle> ball_colliders;
    const auto shoot = [&](gfx::Vector3 origin, gfx::Vector3 direction) {
        if (balls.size() >= MAXIMUM_BALLS)
        {
            ball_colliders.erase(balls.front().collider->handle());
            balls.pop_front();
        }
        Ball& ball = balls.emplace_back();
        ball.body = world->create_rigid_body({.pose = {.position = origin}, .linear_velocity = direction * SHOT_SPEED,
                                              .motion_quality = physics::MotionQuality::CONTINUOUS});
        ball.collider = ball.body->add_collider({.shape = ball_shape, .density = 3000.0F, .filter = {.category = PROP_LAYER}});
        ball_colliders.insert(ball.collider->handle());
    };

    // The loop.
    platform::InputSystem input{INPUT};
    const platform::ContextActivation context = input.activate_context("example"_context);
    animation::RagdollMode mode = *options.mode;
    std::vector<float> frame_times; ///< Each frame's seconds after the first second (the summary's percentiles).
    frame_times.reserve(options.frames.value_or(36000));
    bool adapt = true;
    bool level_of_detail = true;
    bool running = true;
    bool ui_wants_mouse = false;
    bool ui_wants_keyboard = false;
    std::uint64_t presented = 0;
    double ui_time = 0.0;
    double average_frame = 0.0;
    double average_animation = 0.0;
    double average_physics = 0.0;
    std::uint32_t non_finite = 0;
    std::uint64_t hand_frames = 0;       ///< The street: walker-frames with a hand on a wall.
    std::uint32_t wrecking_knocks = 0;   ///< The street: walkers the wrecking ball knocked over.
    std::uint32_t staggers = 0;          ///< Walkers knocked in the active mode.
    std::uint32_t below_ground = 0;
    std::uint64_t ankles_checked = 0;
    float deepest = 0.0F;
    std::vector<animation::RagdollEntry> entries;
    entries.reserve(walkers.size());
    // --trace: every frame recorded from here.
    std::unique_ptr<gfx::profiler::Profiler> trace_recorder;
    gfx::profiler::SessionHandle trace_session{};
    if (options.trace)
    {
        if constexpr (!gfx::profiler::PROFILER_ENABLED)
        {
            std::println(std::cerr, "--trace needs a build with the profiler (GFX_PROFILER on)");
        }
        trace_recorder = gfx::profiler::create_profiler({.ring_capacity = 1U << 20U});
        gfx::profiler::set_current_profiler(trace_recorder.get());
        gfx::profiler::set_thread_name("animation example main");
        trace_session = trace_recorder->create_session({.name = "animation example"});
    }
    auto previous_time = std::chrono::steady_clock::now();
    while (running && (!options.frames || presented < *options.frames))
    {
        const TracedFrame traced{trace_recorder.get(), trace_session};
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
        const double frame_seconds = std::chrono::duration<double>(now - previous_time).count();
        previous_time = now;
        ui_time += frame_seconds;
        average_frame = average_frame == 0.0 ? frame_seconds : 0.95 * average_frame + 0.05 * frame_seconds;
        if (presented > steps_per_second && frame_times.size() < frame_times.capacity())
        {
            frame_times.push_back(static_cast<float>(frame_seconds));
        }
        if (!ui_wants_keyboard && frame.was_action_just_pressed("mode"_action))
        {
            mode = mode == animation::RagdollMode::PASSIVE ? animation::RagdollMode::ACTIVE : animation::RagdollMode::PASSIVE;
        }

        // The camera (fixed while scripted).
        const gfx::Extent extent = presentation.extent();
        FrameCommands commands{};
        const gfx::Extent window_size = window->size();
        const gfx::Extent pixels = window->framebuffer_size();
        const float scale = window_size.width > 0 ? static_cast<float>(pixels.width) / static_cast<float>(window_size.width) : 1.0F;
        commands.pointer = {.x = frame.mouse_position().x * scale, .y = frame.mouse_position().y * scale};
        if (!ui_wants_mouse && !options.script)
        {
            const float dx = frame.get_action_value("look_x"_action);
            const float dy = frame.get_action_value("look_y"_action);
            if (frame.is_action_pressed("turn"_action))
            {
                commands.look = {.x = dx * TURN_RADIANS_PER_PIXEL, .y = -dy * TURN_RADIANS_PER_PIXEL};
            }
            if (frame.is_action_pressed("pan"_action))
            {
                commands.pan = {.x = -dx / std::max(1.0F, static_cast<float>(window_size.height)), .y = dy / std::max(1.0F, static_cast<float>(window_size.height))};
            }
            commands.zoom = frame.get_action_value("wheel"_action);
        }
        rig.update(*view_camera, commands, static_cast<float>(frame_seconds));
        view_camera->set_aspect_ratio(static_cast<float>(extent.width) / static_cast<float>(std::max(extent.height, 1U)));

        // Shots: Space at the pointer; scripted, at a walker every 60 frames.
        if (!ui_wants_keyboard && frame.was_action_just_pressed("shoot"_action))
        {
            const physics::Ray ray = view_camera->screen_to_world_ray(commands.pointer, {.width = static_cast<float>(extent.width), .height = static_cast<float>(extent.height)});
            shoot(ray.origin + ray.direction * 0.5F, ray.direction);
        }
        if (options.script && presented % steps_per_second == steps_per_second / 2)
        {
            Walker& target = walkers[(presented / steps_per_second) * 7 % walkers.size()];
            const gfx::Vector3 chest = target.world.position + gfx::Vector3{.y = 1.35F};
            const gfx::Vector3 origin = chest + gfx::Vector3{.x = 3.0F, .y = 0.6F, .z = 3.0F};
            shoot(origin, gfx::normalized(chest - origin));
            // In the park every other shot is passive; on the street shots stagger (the wrecking ball knocks over).
            mode = !street && (presented / steps_per_second) % 2 == 0 ? animation::RagdollMode::PASSIVE : animation::RagdollMode::ACTIVE;
        }

        // The step begun at the end of the last frame (it ran while that frame was drawn) finished, then its hits: a ball
        // touching a walking character's ragdoll knocks it over.
        {
            PROFILE_SCOPE("Animation example: wait for the step");
            world->wait_step();
        }
        average_physics = 0.95 * average_physics + 0.05 * world->statistics().wall_seconds * 1000.0;
        for (const physics::ContactEvent& contact : world->events().contacts)
        {
            // A ball, the wrecking ball (BEGIN) or a prop meeting a walker fast (HIT) touching a walking character's ragdoll:
            // the wrecking ball knocks it over (passive), the others stagger it (the mode: active on the street).
            const bool begins = contact.kind == physics::ContactEventKind::BEGIN;
            const bool hits = contact.kind == physics::ContactEventKind::HIT && contact.approach_speed >= LIGHT_HIT_SPEED;
            if (!begins && !hits)
            {
                continue;
            }
            const physics::ColliderHandle first = contact.first;
            const physics::ColliderHandle second = contact.second;
            const auto striker = [&](physics::ColliderHandle collider) noexcept -> int {
                if (wrecking_collider != nullptr && collider == wrecking_collider->handle())
                {
                    return begins ? 2 : 0;
                }
                return (begins && ball_colliders.contains(collider)) || (hits && prop_colliders.contains(collider)) ? 1 : 0;
            };
            const int first_striker = striker(first);
            const int second_striker = striker(second);
            const auto owner = owners.find(first_striker > 0 ? second : first);
            if ((first_striker == 0 && second_striker == 0) || owner == owners.end())
            {
                continue;
            }
            Walker& walker = walkers[owner->second];
            if (walker.phase != Phase::WALKING)
            {
                continue;
            }
            const bool wrecked = std::max(first_striker, second_striker) == 2;
            walker.phase = Phase::KNOCKED;
            walker.phase_time = 0.0F;
            walker.knocked_mode = wrecked ? animation::RagdollMode::PASSIVE : mode;
            wrecking_knocks += wrecked ? 1U : 0U;
            staggers += walker.knocked_mode == animation::RagdollMode::ACTIVE ? 1U : 0U;
            ++walker.knocked;
#if GFX_SANDBOX_GPU_ANIMATION
            if (gpu_animation)
            {
                // Dynamic where the feed moved its bodies (following the GPU's pose), its muscles in the evaluation pass.
                feed->activate(walker.character.handle(), *walker.ragdoll);
                walker.blend.activate();
                walker.gpu_active->recover();
                walker.gpu_active->set_mode(walker.knocked_mode);
                continue;
            }
#endif
            walker.ragdoll->activate(shared_skeleton, walker.previous_pose, walker.previous_world, walker.character.local_pose(), walker.world, step_seconds);
            walker.blend.activate();
            walker.controller->recover();
            walker.controller->set_mode(walker.knocked_mode);
        }

        // The crane keeps the wrecking ball swinging: crossing the street's middle slower than WRECKING_SPEED, it is pushed
        // back up to it along its motion.
        if (wrecking_ball != nullptr)
        {
            const physics::RigidBodyState state = wrecking_ball->state();
            const float speed = gfx::length(state.linear_velocity);
            if (std::abs(state.pose.position.z) < 0.4F && speed < WRECKING_SPEED && speed > 0.05F)
            {
                const float mass = 2500.0F * 4.0F / 3.0F * 3.1415927F * WRECKING_RADIUS * WRECKING_RADIUS * WRECKING_RADIUS;
                wrecking_ball->apply_linear_impulse(state.linear_velocity * (mass * (WRECKING_SPEED - speed) / speed));
            }
            else if (speed <= 0.05F && std::abs(state.pose.position.z) < 0.4F)
            {
                wrecking_ball->apply_linear_impulse({.z = 2500.0F * 4.0F / 3.0F * 3.1415927F * WRECKING_RADIUS * WRECKING_RADIUS * WRECKING_RADIUS * WRECKING_SPEED});
            }
        }

        // The walkers move along their circles (while walking), their roots on the ground below.
        {
            PROFILE_SCOPE("Animation example: walkers and their ground");
            std::uint64_t walker_number = 0;
            for (Walker& walker : walkers)
            {
                ++walker_number;
                walker.previous_world = walker.world;
                walker.phase_time += step_seconds;
                if (walker.phase == Phase::WALKING && street)
                {
                    // Along its lane, turning back at the street's ends or when the ground ahead (under its middle and each
                    // foot) rises or drops more than a step.
                    const bool looks = (presented + walker_number) % STEERING_INTERVAL == 0;
                    bool blocked = std::abs(walker.x + walker.direction * LOOK_AHEAD) > STREET_HALF_LENGTH;
                    for (const float side : {0.0F, -FOOT_SPACING, FOOT_SPACING})
                    {
                        const float ahead_x = walker.x + walker.direction * LOOK_AHEAD;
                        blocked = blocked || (looks && std::abs(ground_height(ground, ahead_x, walker.lane + side, walker.world.position.y + 1.0F) - walker.world.position.y) > STEP_LIMIT);
                    }
                    if (blocked)
                    {
                        walker.direction = -walker.direction;
                    }
                    walker.x += walker.direction * walker.speed * step_seconds;
                    const float height = ground_height(ground, walker.x, walker.lane, walker.world.position.y + 1.0F);
                    walker.world = {.position = {.x = walker.x, .y = height, .z = walker.lane},
                                    .orientation = gfx::Quaternion::from_axis_angle({.y = 1.0F}, walker.direction * 1.5707964F)};
                    walker.character.set_motion({.velocity = (walker.world.position - walker.previous_world.position) * (1.0F / step_seconds)});
                }
                else if (walker.phase == Phase::WALKING)
                {
                    // Along its circle, turning back when the ground ahead rises or drops more than a step (a wall, a ledge).
                    const auto place = [&](float angle) noexcept -> gfx::Vector3 {
                        return {.x = walker.radius * std::cos(angle), .z = walker.radius * std::sin(angle)};
                    };
                    // Ahead under its middle and under each foot (a circle passing beside a wall puts a foot over it), every
                    // STEERING_INTERVAL frames, the walkers in turn (0.6 m ahead, a walker moves at most 0.2 m between looks).
                    const float ahead_angle = walker.angle + walker.direction * LOOK_AHEAD / walker.radius;
                    bool blocked = false;
                    const bool looks = (presented + walker_number) % STEERING_INTERVAL == 0;
                    for (const float side : {0.0F, -FOOT_SPACING, FOOT_SPACING})
                    {
                        const float ahead_radius = walker.radius + side;
                        const gfx::Vector3 ahead{.x = ahead_radius * std::cos(ahead_angle), .z = ahead_radius * std::sin(ahead_angle)};
                        blocked = blocked || (looks && std::abs(ground_height(ground, ahead.x, ahead.z, walker.world.position.y + 1.0F) - walker.world.position.y) > STEP_LIMIT);
                    }
                    if (blocked)
                    {
                        walker.direction = -walker.direction;
                    }
                    walker.angle += walker.direction * walker.speed / walker.radius * step_seconds;
                    const gfx::Vector3 next = place(walker.angle);
                    const float height = ground_height(ground, next.x, next.z, walker.world.position.y + 1.0F);
                    walker.world = {.position = {.x = next.x, .y = height, .z = next.z},
                                    .orientation = gfx::Quaternion::from_axis_angle({.y = 1.0F}, -walker.angle + (walker.direction < 0.0F ? 3.1415927F : 0.0F))};
                    const gfx::Vector3 velocity = (walker.world.position - walker.previous_world.position) * (1.0F / step_seconds);
                    walker.character.set_motion({.velocity = velocity});
                }
                walker.character.set_world_transform(walker.world);
                if (gpu_animation)
                {
                    // Every frame on the GPU (the palette drawn by the bones' pass).
                    walker.character.set_override(
                        animation::ExecutionChoice{.joints = animation::JointSource::GPU_EVALUATION, .skinning = animation::SkinningPath::GPU_VERTEX});
                }
                else
                {
                    walker.character.set_override(level_of_detail ? std::nullopt : std::optional{animation::ExecutionChoice{.skinning = animation::SkinningPath::NONE}});
                }
            }
        }

        // The animation: probes between steps, then the update; the adaptive layers off by the panel use no probe.
        const auto animation_started = std::chrono::steady_clock::now();
#if GFX_SANDBOX_GPU_ANIMATION
        if (gpu_animation)
        {
            // The GPU path's ragdolls before the update writes their blocks: the blend weights, the active muscles' settings.
            PROFILE_SCOPE("Animation example: GPU ragdolls' settings");
            for (Walker& walker : walkers)
            {
                walker.blend.update(step_seconds);
                feed->set_blend(walker.character.handle(), *walker.ragdoll, walker.blend);
                walker.gpu_active->update(step_seconds);
            }
        }
#endif
        system.run_probes(adapt ? &feet_ground : nullptr);
        const gfx::Vector3 eye = view_camera->position();
        const animation::AnimationFrameReport report =
            system.update({.time = static_cast<double>(presented) * step_seconds, .delta_seconds = step_seconds, .frame = presented, .camera_position = eye,
                           .projection_scale = static_cast<float>(extent.height) / (2.0F * std::tan(0.45F))});

        // The ragdolls: kinematic ones follow their animation; knocked ones simulated, active ones driven by muscles (the GPU
        // path: all of it in the evaluation pass and the world's body feed).
        if (!gpu_animation)
        {
            PROFILE_SCOPE("Animation example: ragdolls follow, active controllers");
            entries.clear();
            for (Walker& walker : walkers)
            {
                const std::span<const animation::SoaJointTransform> pose = walker.character.local_pose();
                if (walker.phase == Phase::WALKING)
                {
                    walker.ragdoll->follow(shared_skeleton, pose, walker.world, step_seconds);
                }
                else if (walker.phase == Phase::KNOCKED && walker.knocked_mode == animation::RagdollMode::ACTIVE)
                {
                    entries.push_back({.controller = walker.controller.get(), .previous_local = walker.previous_pose, .local = pose, .world = walker.world});
                }
            }
        }
        ragdolls.before_step(entries, step_seconds);
        average_animation = 0.95 * average_animation + 0.05 * std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - animation_started).count();

        // Knocked characters: their shown pose blended toward the bodies'; at rest (passive) or after the stagger (active),
        // they get up — where the passive ragdoll lies, turned toward its head — and blend back to the animation.
        {
            PROFILE_SCOPE("Animation example: knocked characters");
            for (Walker& walker : walkers)
            {
                const std::span<const animation::SoaJointTransform> pose = walker.character.local_pose();
                if (!gpu_animation)
                {
                    walker.blend.update(step_seconds);
                }
                if (walker.phase == Phase::KNOCKED)
                {
                    if (!gpu_animation)
                    {
                        std::ranges::copy(pose, walker.ragdoll_pose.begin());
                        walker.ragdoll->read_pose(shared_skeleton, walker.ragdoll_pose, walker.world);
                    }
                    const bool passive_done = walker.knocked_mode == animation::RagdollMode::PASSIVE
                                              && ((walker.phase_time > 1.0F && walker.ragdoll->at_rest(0.15F, 0.3F)) || walker.phase_time > 2.0F * REST_SECONDS);
                    const bool active_done = walker.knocked_mode == animation::RagdollMode::ACTIVE && walker.phase_time > ACTIVE_SECONDS;
                    if (passive_done || active_done)
                    {
                        if (walker.knocked_mode == animation::RagdollMode::PASSIVE)
                        {
                            const gfx::Transform stand = walker.ragdoll->get_up_transform(0.0F);
                            walker.radius = std::max(2.0F, std::sqrt(stand.position.x * stand.position.x + stand.position.z * stand.position.z));
                            walker.angle = std::atan2(stand.position.z, stand.position.x);
                            walker.x = std::clamp(stand.position.x, -STREET_HALF_LENGTH, STREET_HALF_LENGTH);
                            walker.lane = std::clamp(stand.position.z, -STREET_LANES, STREET_LANES);
                        }
#if GFX_SANDBOX_GPU_ANIMATION
                        if (gpu_animation)
                        {
                            feed->deactivate(walker.character.handle(), *walker.ragdoll);
                        }
                        else
#endif
                        {
                            walker.ragdoll->deactivate();
                        }
                        walker.blend.deactivate();
                        walker.phase = Phase::GETTING_UP;
                        walker.phase_time = 0.0F;
                    }
                }
                else if (walker.phase == Phase::GETTING_UP && walker.blend.state() == animation::RagdollState::ANIMATION)
                {
                    walker.phase = Phase::WALKING;
                    ++walker.got_up;
                }
                if (!gpu_animation)
                {
                    walker.blend.blend(shared_skeleton, pose, walker.ragdoll_pose, walker.shown_pose);
                    std::ranges::copy(pose, walker.previous_pose.begin());
                }
            }
        }

        // The street: a walking character beside a wall puts its wall-side hand on it — a ray from its shoulder toward the
        // wall finds the surface, the hand's target a little ahead and below the shoulder on it, two-bone IK of that arm,
        // the weight eased in and out (WeightSpring).
        if (street)
        {
            PROFILE_SCOPE("Animation example: hands on the walls");
            for (Walker& walker : walkers)
            {
                const float side = walker.lane < 0.0F ? -1.0F : 1.0F;
                float goal = 0.0F;
                gfx::Vector3 target{};
                std::size_t arm = 0;
                if (walker.phase == Phase::WALKING && STREET_WALL_Z - std::abs(walker.lane) < HAND_REACH + 0.3F)
                {
                    // The wall-side arm: the model's +x is its left; the wall's direction in the model's frame says which.
                    const gfx::Vector3 toward_wall{.z = side};
                    const gfx::Vector3 in_model = gfx::rotate(gfx::conjugate(walker.world.orientation), toward_wall);
                    arm = in_model.x > 0.0F ? 0 : 1;
                    const animation::JointIndex shoulder_joint = arm == 0 ? 7 : 11;
                    // The GPU path has no CPU pose: the shoulder's rest place (it moves little while walking).
                    const std::span<const animation::SoaJointTransform> hand_pose = gpu_animation ? shared_skeleton.rest_pose() : std::span{walker.shown_pose};
                    const gfx::Vector3 shoulder = gfx::transform_point(walker.world, animation::model_transform(shared_skeleton, hand_pose, shoulder_joint).translation);
                    const physics::QueryResult<physics::RayHit> hit = world->ray_cast(
                        {.origin = shoulder, .direction = toward_wall}, HAND_REACH,
                        {.filter = {.category = physics::ALL_LAYERS, .mask = ~(RAGDOLL_LAYER | PROP_LAYER | PUSHABLE_LAYER)}, .engine = probe_engine});
                    if (hit)
                    {
                        goal = 1.0F;
                        const gfx::Vector3 forward = gfx::rotate(walker.world.orientation, gfx::Vector3{.z = 1.0F});
                        target = hit->point - toward_wall * 0.04F + forward * 0.25F + gfx::Vector3{.y = -0.15F};
                    }
                }
                const float weight = walker.hand_weight.update(goal, step_seconds);
                if (gpu_animation)
                {
                    // The system's chains, solved by the evaluation pass from the next update (the other arm's let go).
                    const animation::EffectorTarget hand{.position = gfx::transform_point(gfx::inverse(walker.world), target)};
                    walker.character.set_ik_target(static_cast<std::uint32_t>(arm), hand, goal > 0.0F ? weight : 0.0F);
                    walker.character.set_ik_target(static_cast<std::uint32_t>(1 - arm), hand, 0.0F);
                    hand_frames += weight > 0.5F && goal > 0.0F ? 1U : 0U;
                }
                else if (weight > 0.01F && goal > 0.0F)
                {
                    const std::array targets{animation::EffectorTarget{.position = gfx::transform_point(gfx::inverse(walker.world), target)}};
                    static_cast<void>(hand_solvers[arm].solve(shared_skeleton, walker.shown_pose, targets, weight));
                    hand_frames += weight > 0.5F ? 1U : 0U;
                }
            }
        }

        // The checks of every frame: finite poses, ankles not under the ground they walk on (the CPU path's poses).
        if (!gpu_animation)
        {
            PROFILE_SCOPE("Animation example: checks");
            for (const Walker& walker : walkers)
            {
                const gfx::Vector3 pelvis = animation::model_transform(shared_skeleton, walker.shown_pose, 0).translation;
                non_finite += std::isfinite(pelvis.x) && std::isfinite(pelvis.y) ? 0U : 1U;
                // The ankles (rays: the script's runs only).
                if (options.script && walker.phase == Phase::WALKING && adapt && presented > steps_per_second / 2)
                {
                    for (const animation::JointIndex ankle : {animation::JointIndex{16}, animation::JointIndex{20}})
                    {
                        const gfx::Vector3 position = gfx::transform_point(walker.world, animation::model_transform(shared_skeleton, walker.shown_pose, ankle).translation);
                        const float depth = ground_height(ground, position.x, position.z, position.y + 0.6F) + 0.02F - position.y;
                        below_ground += depth > 0.0F ? 1U : 0U;
                        deepest = std::max(deepest, depth);
                        ++ankles_checked;
                    }
                }
            }
        }

        // The next step runs while this frame is drawn (queries and probes wait for it to finish: the next frame's start). The
        // GPU path's step begins after the animation's submission instead (below): its GPU work waits for the evaluation pass
        // that wrote the probes and the ragdolls' feed.
        if (!gpu_animation)
        {
            world->begin_step(step_seconds);
        }

        // The image.
        PROFILE_SCOPE("Animation example: draw");
        const std::optional<platform::SwapchainFrame> image = presentation.acquire();
        if (!image)
        {
            if (gpu_animation)
            {
                world->begin_step(step_seconds);
            }
            continue;
        }
        const std::uint64_t frame_number = timeline.begin_frame();
        command_pools.begin_frame(frame_number);
#if GFX_SANDBOX_GPU_ANIMATION
        if (gpu_animation)
        {
            // The animation's passes (pose evaluation with the adaptive layers, the chains, the ragdolls' feed and muscles) in a
            // submission of their own, after the world's last step (its probes' results, its bodies' states); the next step
            // waits for it and runs while this frame is drawn (the bones' pass reads the palettes later on the same queue).
            PROFILE_SCOPE("Animation example: the GPU animation's submission");
            gfx::CommandBuffer& animation_commands = command_pools.command_buffer();
            {
                gfx::GraphicsRecorder recorder{animation_commands};
                resolver->prepare(recorder);
                resolver->record(recorder);
            }
            const std::array animation_buffers{animation_commands.handle()};
            const gfx::TimelineSemaphoreWait last_step = feed->results_ready();
            const std::array animation_waits{last_step};
            ++animation_value;
            const std::array animation_signals{gfx::TimelineSemaphoreSignal{.semaphore = animation_timeline->handle(), .value = animation_value}};
            const std::array animation_batches{gfx::SubmitDescription{.command_buffers = animation_buffers,
                                                                      .timeline_waits = std::span{animation_waits}.first(last_step.value > 0 ? 1U : 0U),
                                                                      .timeline_signals = animation_signals}};
            queue.submit(animation_batches);
            feed->before_step(animation_timeline->handle(), animation_value);
            world->begin_step(step_seconds);
        }
#endif
        ui_renderer.begin_frame(frame_number);
        renderer.begin_frame(frame_number);
        for (const Static& piece : statics)
        {
            renderer.add(piece.shape, piece.pose, piece.color, piece.pose.position.y < -0.4F ? 1U : 0U);
        }
        for (const Ball& ball : balls)
        {
            renderer.add(ball_shape, ball.body->state().pose, {.red = 235, .green = 235, .blue = 235});
        }
        for (const Prop& prop : props)
        {
            renderer.add(prop.shape, prop.body->state().pose, prop.color);
        }
        if (wrecking_ball != nullptr)
        {
            const gfx::Transform pose = wrecking_ball->state().pose;
            renderer.add(wrecking_shape, pose, {.red = 60, .green = 62, .blue = 70});
            renderer.lines().add_line(wrecking_pivot, pose.position, {.red = 40, .green = 40, .blue = 40});
        }
#if GFX_SANDBOX_GPU_ANIMATION
        gfx::TransientAllocation bone_input{};
        if (gpu_animation)
        {
            // The bones from the palettes (the pass recorded below): per character its palette, color and place, then the
            // skeleton's parents; each bone's instances one instanced draw.
            bone_inputs->begin_frame(frame_number);
            bone_input = bone_inputs->allocate((std::uint64_t{character_count} * 12 + shared_skeleton.joint_count()) * 4, 16);
            std::uint32_t character_index = 0;
            for (const Walker& walker : walkers)
            {
                const animation::PaletteLocation palette = resolver->palette_of(walker.character.handle());
                const std::array<std::uint32_t, 12> words{palette.joint_count > 0 ? palette.buffer_index.value() : 0xFFFFFFFFU,
                                                          palette.first_float,
                                                          path_color(walker.character.last_choice(), walker.phase).packed(),
                                                          0U,
                                                          std::bit_cast<std::uint32_t>(walker.world.position.x),
                                                          std::bit_cast<std::uint32_t>(walker.world.position.y),
                                                          std::bit_cast<std::uint32_t>(walker.world.position.z),
                                                          0U,
                                                          std::bit_cast<std::uint32_t>(walker.world.orientation.x),
                                                          std::bit_cast<std::uint32_t>(walker.world.orientation.y),
                                                          std::bit_cast<std::uint32_t>(walker.world.orientation.z),
                                                          std::bit_cast<std::uint32_t>(walker.world.orientation.w)};
                std::memcpy(bone_input.memory.data() + std::size_t{character_index} * sizeof(words), words.data(), sizeof(words));
                ++character_index;
            }
            for (std::uint32_t joint = 0; joint < shared_skeleton.joint_count(); ++joint)
            {
                const std::uint32_t parent = shared_skeleton.parents()[joint] == animation::NO_PARENT_JOINT ? 0xFFFFFFFFU : shared_skeleton.parents()[joint];
                std::memcpy(bone_input.memory.data() + (std::size_t{character_count} * 12 + joint) * 4, &parent, 4);
            }
            for (std::uint32_t joint = 1; joint < shared_skeleton.joint_count(); ++joint)
            {
                if (joint != 6 && joint != 10)
                {
                    renderer.add_instances(bone_shapes[joint], {.buffer = bone_instances->bindless_index().value(),
                                                                .first_word = joint * character_count * 9,
                                                                .count = static_cast<std::uint32_t>(walkers.size())});
                }
            }
        }
#endif
        for (const Walker& walker : walkers)
        {
            if (gpu_animation)
            {
                break;
            }
            // Each bone a capsule from its parent joint to it, colored by the character's update path.
            const physics::DebugColor color = path_color(walker.character.last_choice(), walker.phase);
            std::array<gfx::Vector3, animation::MAXIMUM_JOINTS> positions{};
            for (std::uint32_t joint = 0; joint < shared_skeleton.joint_count(); ++joint)
            {
                positions[joint] = gfx::transform_point(walker.world, animation::model_transform(shared_skeleton, walker.shown_pose, static_cast<animation::JointIndex>(joint)).translation);
            }
            for (std::uint32_t joint = 1; joint < shared_skeleton.joint_count(); ++joint)
            {
                const animation::JointIndex parent = shared_skeleton.parents()[joint];
                const gfx::Vector3 from = positions[parent];
                const gfx::Vector3 to = positions[joint];
                const gfx::Vector3 bone = to - from;
                if (gfx::length(bone) < 1.0e-4F || joint == 6 || joint == 10)
                {
                    continue;
                }
                renderer.add(bone_shapes[joint], {.position = (from + to) * 0.5F, .orientation = from_up(gfx::normalized(bone))}, color);
            }
        }

        // The panel.
        gfx::ui::UiFrame& ui_frame = ui.begin_frame(ui_input.frame_input(ui_time));
        ui_frame.set_next_window_position({.x = 12.0F, .y = 12.0F}, gfx::ui::UiCondition::FIRST_USE_EVER);
        if (ui_frame.begin_window("Animation", gfx::ui::UiWindowFlag::ALWAYS_AUTO_RESIZE))
        {
            std::uint32_t knocked = 0;
            std::uint32_t got_up = 0;
            for (const Walker& walker : walkers)
            {
                knocked += walker.phase == Phase::KNOCKED ? 1U : 0U;
                got_up += walker.got_up;
            }
            ui_frame.text("{} characters on {}: frame {:.1f} ms ({:.0f} a second)", walkers.size(), to_string(physics_backend), average_frame * 1000.0,
                                      average_frame > 0.0 ? 1.0 / average_frame : 0.0);
            ui_frame.text("animation {:.2f} ms on the CPU (probes + update + ragdolls), physics {:.2f} ms; the animation on the {}", average_animation,
                          average_physics, gpu_animation ? "GPU" : "CPU");
            ui_frame.text("every frame {} (on the GPU {}), every 2nd/4th {}, skipped {}", report.evaluated + report.gpu_evaluated, report.gpu_evaluated,
                          report.previous_pose, report.skipped);
            ui_frame.text("adapted {}, probes cast {}, knocked over now {}, got up {}", report.adapted, report.probes_cast, knocked, got_up);
            if (street)
            {
                std::uint32_t moved = 0;
                for (const Prop& prop : props)
                {
                    moved += gfx::length(prop.body->state().pose.position - prop.start) > 0.3F ? 1U : 0U;
                }
                std::uint32_t hands = 0;
                for (const Walker& walker : walkers)
                {
                    hands += walker.hand_weight.value() > 0.5F ? 1U : 0U;
                }
                ui_frame.text("wrecking ball knocked {}, staggered {}, props pushed {}, hands on walls {}", wrecking_knocks, staggers, moved, hands);
            }
            bool active_mode = mode == animation::RagdollMode::ACTIVE;
            if (ui_frame.checkbox("active ragdolls (M)", active_mode))
            {
                mode = active_mode ? animation::RagdollMode::ACTIVE : animation::RagdollMode::PASSIVE;
            }
            ui_frame.checkbox("feet on the ground", adapt);
            ui_frame.checkbox("level of detail", level_of_detail);
            ui_frame.text("Space: shoot  ·  right mouse: turn  ·  wheel: zoom");
        }
        ui_frame.end_window();
        static_cast<void>(ui.end_frame());
        ui_wants_mouse = ui.wants_mouse();
        ui_wants_keyboard = ui.wants_keyboard();
        const gfx::ui::UiDrawData& ui_data = ui.draw_data();

        const bool capture_now = options.capture_frame ? presented == *options.capture_frame : options.frames && presented + 1 == *options.frames;
        std::unique_ptr<gfx::Buffer> readback{};
        gfx::CommandBuffer& commands_buffer = command_pools.command_buffer();
        {
            gfx::GraphicsRecorder recorder{commands_buffer};
            const std::array to_attachment{gfx::image_barrier(image->image.image, gfx::ResourceState::UNDEFINED, gfx::ResourceState::COLOR_ATTACHMENT_WRITE)};
            recorder.barrier({.image_barriers = to_attachment});
#if GFX_SANDBOX_GPU_ANIMATION
            if (gpu_animation)
            {
                // The bones from the palettes the animation's submission wrote, visible to the scene's vertex shaders.
                PROFILE_SCOPE("Animation example: record the bones");
                struct BonesPush
                {
                    std::uint32_t input_buffer = 0;
                    std::uint32_t input_first = 0;
                    std::uint32_t character_count = 0;
                    std::uint32_t joint_count = 0;
                    std::uint32_t instance_buffer = 0;
                    std::uint32_t instance_first = 0;
                };
                static constexpr gfx::GlobalMemoryBarrier DRAWN_TO_BONES{.source_stages = gfx::PipelineStage::VERTEX_SHADER,
                                                                         .source_access = gfx::MemoryAccess::NONE,
                                                                         .destination_stages = gfx::PipelineStage::COMPUTE_SHADER,
                                                                         .destination_access = gfx::MemoryAccess::SHADER_STORAGE_WRITE};
                static constexpr gfx::GlobalMemoryBarrier BONES_TO_DRAWN{.source_stages = gfx::PipelineStage::COMPUTE_SHADER,
                                                                         .source_access = gfx::MemoryAccess::SHADER_STORAGE_WRITE,
                                                                         .destination_stages = gfx::PipelineStage::VERTEX_SHADER,
                                                                         .destination_access = gfx::MemoryAccess::SHADER_STORAGE_READ};
                recorder.barrier({.memory_barriers = std::span{&DRAWN_TO_BONES, 1}});
                recorder.bind_pipeline(bones_pipeline->handle());
                recorder.push_constants(BonesPush{.input_buffer = bone_input.buffer_index.value(),
                                                  .input_first = static_cast<std::uint32_t>(bone_input.offset / 4),
                                                  .character_count = character_count,
                                                  .joint_count = shared_skeleton.joint_count(),
                                                  .instance_buffer = bone_instances->bindless_index().value(),
                                                  .instance_first = 0});
                recorder.dispatch((character_count * shared_skeleton.joint_count() + 63U) / 64U);
                recorder.barrier({.memory_barriers = std::span{&BONES_TO_DRAWN, 1}});
            }
#endif
            renderer.prepare(recorder);
            ui_renderer.prepare(recorder, ui_data);
            renderer.render(recorder, image->image.view, extent, {.view_projection = view_camera->view_projection()});
            const std::array to_interface{
                gfx::image_barrier(image->image.image, gfx::ResourceState::COLOR_ATTACHMENT_WRITE, gfx::ResourceState::COLOR_ATTACHMENT_READ_WRITE)};
            recorder.barrier({.image_barriers = to_interface});
            {
                const std::array attachments{gfx::ColorAttachment{.view = image->image.view, .load = gfx::LoadOperation::LOAD}};
                gfx::RenderingScope scope = recorder.begin_rendering(
                    {.area = {.width = extent.width, .height = extent.height}, .color_attachments = attachments, .debug_name = "animation example interface"});
                ui_renderer.record(scope, ui_data);
            }
            if (capture_now && capturing)
            {
                readback = device->create_buffer({.size = std::uint64_t{extent.width} * extent.height * 4,
                                                  .usage = gfx::BufferUsage::TRANSFER_DESTINATION,
                                                  .location = gfx::MemoryLocation::HOST_READBACK,
                                                  .debug_name = "animation example capture"});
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
    world->wait_step();
    device->wait_idle();
    if (trace_recorder != nullptr)
    {
        const gfx::profiler::Trace trace = trace_recorder->finalize_session(trace_session);
        gfx::profiler::set_current_profiler(nullptr);
        gfx::profiler::export_trace(trace, gfx::profiler::TraceFormat::CHROME_JSON, *options.trace);
        std::println("{} frames traced into {}", trace.frames().size(), *options.trace);
    }

    // The summary and the script's checks.
    std::uint32_t knocked = 0;
    std::uint32_t got_up = 0;
    for (const Walker& walker : walkers)
    {
        knocked += walker.knocked;
        got_up += walker.got_up;
    }
    const double below_rate = ankles_checked > 0 ? static_cast<double>(below_ground) / static_cast<double>(ankles_checked) : 0.0;
    if (street)
    {
        std::println("street: wrecking ball knocked {}, staggered {}, {} walker-frames with a hand on a wall", wrecking_knocks, staggers, hand_frames);
    }
    if (!frame_times.empty())
    {
        std::vector<float> sorted = frame_times;
        std::ranges::sort(sorted);
        const auto at = [&](double fraction) { return 1000.0 * sorted[std::min(sorted.size() - 1, static_cast<std::size_t>(fraction * static_cast<double>(sorted.size())))]; };
        const double mean = 1000.0 * std::accumulate(sorted.begin(), sorted.end(), 0.0) / static_cast<double>(sorted.size());
        std::println("frames: mean {:.2f} ms ({:.0f} a second), median {:.2f} ms, 95th percentile {:.2f} ms ({:.0f} a second), 99th {:.2f} ms",
                     mean, 1000.0 / mean, at(0.5), at(0.95), 1000.0 / at(0.95), at(0.99));
    }
    std::println("the animation on the {}", gpu_animation ? "GPU (the script's ankle and pose checks are the CPU path's)" : "CPU");
    std::println("{} frames, {} characters: {} knocked over, {} got up again; animation {:.2f} ms a frame, physics {:.2f} ms; {} non-finite poses, "
                 "{} of {} walking ankles under the ground (the deepest {:.3f} m); {} validation errors",
                 presented, walkers.size(), knocked, got_up, average_animation, average_physics, non_finite, below_ground, ankles_checked,
                 deepest, validation_errors.count());
    bool passed = validation_errors.count() == 0;
    if (options.script)
    {
        const auto check = [&](bool condition, std::string_view what) {
            std::println("{} {}", condition ? "PASS" : "FAIL", what);
            passed = passed && condition;
        };
        check(knocked >= 3, "characters were knocked over by the shots");
        check(got_up >= 1, "a character got up and walked again");
        check(non_finite == 0, "every pose stayed finite");
        check(below_rate < BELOW_GROUND_RATE && deepest < BELOW_GROUND_DEPTH, "walking ankles stayed over the ground (rare dips at step edges)");
        if (street)
        {
            std::uint32_t moved = 0;
            for (const Prop& prop : props)
            {
                moved += gfx::length(prop.body->state().pose.position - prop.start) > 0.3F ? 1U : 0U;
            }
            check(wrecking_knocks >= 1, "the wrecking ball knocked a walker over");
            check(staggers >= 1, "a light hit staggered a walker (active ragdoll)");
            check(moved >= 3, "walkers pushed props aside");
            check(hand_frames >= 60, "walkers put a hand on the walls");
        }
    }
    return passed ? 0 : 1;
}

} // namespace

int
main(int argument_count,
     char** arguments)
{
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
    catch (const std::exception& error)
    {
        std::println(std::cerr, "{}", error.what());
        return 1;
    }
}
