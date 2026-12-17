/// @file open_world_example.cpp
/// @brief gfx_open_world_example: the asset manager's examples together — the virtualized world of gfx_virtual_world_example
///        (cells streamed around the camera, every piece of geometry virtualized, the ground a virtual texture) with physics
///        on the GPU (GPU XPBD) colliding with the cells as they stream, and animated characters in its village: feet placed on
///        the ground by inverse kinematics, hands on the alley's walls, staggered by balls into active ragdolls that keep
///        their feet as their balance allows (less after each hit), falling as limp ragdolls when they lose it, and down for
///        good after a third hit.
///
/// Two streamers over one world asset, as engines do: the drawing one (asset_examples.virtual_world) loads cells within 320 m
/// of the camera; the physics one loads cells within 96 m of two sources — the camera and the village — and gives each a static
/// body with a triangle-mesh collider per instance (gfx::assets::PhysicsCellActivator; the cooker made the collision shapes
/// from the same meshes). The characters live in the village, which the physics streamer keeps whatever the camera does; balls
/// shot where there is no physics any more are removed.
///
/// Each frame: the last step's end (wait_step), its contact events (balls knocking characters over), the streaming (the
/// activators create and destroy bodies between steps), then — when a step of 1/60 s is due — the characters move along their
/// routes, the animation system updates them (an idle and a walk blended by speed; the adaptive layers place the feet on the
/// physics ground through probes), the ragdolls follow their animation (kinematic) or their muscles drive them (active), hands
/// reach for the walls (two-bone IK), and the next step begins on the world's thread while the frame is drawn.
///
///   gfx_open_world_example [common options: see asset_examples.application] [--cells <4..32>] [--detail <5..9>]
///                          [--texture-size <1024..32768>] [--characters <4..96>] [--physics gpu_xpbd|box3d|reference]
///                          [--gpu-optimizations "A | B" | NONE] [--shot-interval <2..600>]
///                          [--views <names, comma separated, or all>] [--surfaces <name>]
///                          [--knock-all <frame>] [--knock-mode stagger|fall|down] [--solver S/P/V]
///
/// --gpu-optimizations: the GPU world's GpuOptimization flags (names joined by ' | ', or NONE; the library's defaults when
/// absent). --shot-interval: frames between the script's shots (45; a few frames shoot the characters in quick succession).
/// --views turns debug views on at start (the panel's "Debug views" section toggles them): wireframe (the clusters'
/// triangles), cells (the drawing streamer's cells by state), physics-cells (the physics streamer's), colliders (wireframes
/// of the colliders within 40 m of the camera, the ragdolls' and the balls'), boxes (their world boxes), contacts (the ragdolls'
/// and balls' contact points and normals), joints (the ragdolls' joints). --surfaces picks how surfaces are colored: shaded,
/// clusters, levels (virtual geometry's), pages (its pages), texture-levels (virtual texturing's level read), texture-fallbacks
/// (where a coarser level stands in).
///
/// Space shoots a ball where the camera looks; M switches what balls do (stagger: active ragdolls; knock over: passive ones); R
/// revives everyone (their hits forgotten, those on the ground get up). A hit character staggers on its muscles with
/// BALANCE_PER_HIT to the power of its hits of its root assist: it walks on if it keeps its feet for ACTIVE_SECONDS, falls (a
/// limp ragdoll) when it loses them, gets up from a fall at rest — unless it took HITS_TO_STAY_DOWN hits: then it stays down.
/// K knocks every standing character over at once (as M says: staggering or falling), a push backward instead of a ball.
///
/// --knock-all <frame>: at that frame (or the first after the characters are made) every character is knocked over —
/// --knock-mode stagger (active ragdolls, the default), fall (limp ragdolls that get up) or down (limp, down for good):
/// many ragdolls at once, to measure them (with --frames, --characters and --trace).
///
/// --solver S/P/V: the world's substeps, position iterations and velocity iterations a substep. Unless given, the GPU world
/// takes GPU_SOLVER_DEFAULT (4/3/2), the other backends the library's defaults (4/3/8): the velocity iterations were half of
/// the GPU step with many ragdolls down (96 limp ragdolls: 6.3 ms a step at 4/3/8, 3.9 ms at 4/3/2; the 99th percentile
/// 13 → 7.5 ms), and the script's checks hold the same.
///
/// --script (frames of 1/60 s, a step each): loads around the village, watches the characters walk (feet on the ground, hands on
/// the walls), shoots balls at them until four stagger and four are knocked over (16 shots at most), waits for every one to
/// stand again, shoots one character until it is down for good (every debug view on meanwhile) and checks it stays on the
/// ground, revives everyone, travels to the world's far corner and back (the village's physics stays; the camera's cells come
/// and go), and checks that nothing failed.
#include <gfx/profiler.hpp>
import std;
import gfx.profiler;
import asset_examples.application;
import asset_examples.virtual_world;
import asset_examples.mesh_renderer;
import asset_examples.font;
import gfx.core.jobs;
import gfx.assets.physics;
import gfx.physics;
import gfx.animation;
import gfx.animation.physics;
#if GFX_OPEN_WORLD_GPU_XPBD
import gfx.physics.gpu_xpbd;
#endif

namespace
{

namespace assets = gfx::assets;
namespace physics = gfx::physics;
namespace animation = gfx::animation;
using asset_examples::ExampleFrame;
using asset_examples::WorldView;
using namespace gfx::animation::literals;

constexpr float STEP_SECONDS = 1.0F / 60.0F;
constexpr std::uint32_t STEPS_PER_SECOND = 60;
constexpr std::uint32_t MAXIMUM_CHARACTERS = 96;
constexpr float SHOT_SPEED = 32.0F;
constexpr float BALL_RADIUS = 0.16F;
/// kg/m³: a ball of 10 kg (a heavy medicine ball at 32 m/s staggers a character; denser ones threw them meters away).
constexpr float BALL_DENSITY = 600.0F;
/// A ball touching a character knocks it over only this fast (at the start of the step that touched): one left rolling in the
/// village after the shots only pushes the walkers it meets.
constexpr float KNOCK_SPEED = 4.0F;
/// How fast a walker turns toward the way it walks (radians a second): half a turn in half a second where an alley walker
/// turns back. Turned at once, its kinematic ragdoll would sweep half a turn in one step (188 rad/s), batting away
/// whatever it passes through.
constexpr float TURN_SPEED = 6.2831853F;
constexpr std::size_t MAXIMUM_BALLS = 32;
constexpr float REST_SECONDS = 3.0F;   ///< A fallen character gets up after resting this long (or at most twice that).
constexpr float ACTIVE_SECONDS = 2.0F; ///< A stagger that kept its feet: seconds after the last hit before it walks on.
/// Hits after which a character stays down once it has fallen (until revived: R): a third ball fells it for good.
constexpr std::uint32_t HITS_TO_STAY_DOWN = 3;
/// A staggering character's balance (the share of its active ragdoll's root assist it keeps) is this to the power of the
/// hits it took: 0.4 after the first, 0.16 after the second — it no longer carries its weight and falls.
constexpr float BALANCE_PER_HIT = 0.4F;
constexpr float HAND_REACH = 0.75F;    ///< A wall within this of a walker's shoulder takes its hand.
/// The GPU world's solver unless --solver says otherwise: substeps, position iterations, velocity iterations a substep. Two
/// velocity iterations instead of the library's eight: the ragdolls look and rest the same, the step costs 40 % less.
constexpr std::array<std::uint32_t, 3> GPU_SOLVER_DEFAULT{4, 3, 2};
/// m/s: the velocity change of a character knocked over without a ball (K, --knock-all), backward.
constexpr float KNOCK_PUSH_SPEED = 2.5F;
constexpr float PHYSICS_LOAD_RADIUS = 96.0F;
constexpr float PHYSICS_UNLOAD_RADIUS = 128.0F;
constexpr physics::LayerMask RAGDOLL_LAYER = physics::LayerMask::LAYER_1;
constexpr physics::LayerMask BALL_LAYER = physics::LayerMask::LAYER_2;
/// Ankles found this far under the physics ground count as below it (the script's check; the probes' rays end on the mesh).
constexpr float BELOW_GROUND_DEPTH = 0.15F;

constexpr std::array KEYS{gfx::platform::Key::SPACE, gfx::platform::Key::M, gfx::platform::Key::R, gfx::platform::Key::K};

/// What knocking every character over does (K, --knock-all).
enum class KnockMode : std::uint8_t
{
    STAGGER, ///< Active ragdolls keeping their feet as their balance allows.
    FALL,    ///< Limp ragdolls that get up at rest.
    DOWN,    ///< Limp ragdolls down for good (until revived).
};

// ------------------------------------------------------------------------------------------------- the debug views

/// Which debug views are on (the panel's "Debug views", --views).
struct DebugViews
{
    bool wireframe = false;     ///< The clusters' triangles over them (virtual geometry).
    bool drawing_cells = false; ///< The drawing streamer's cells, colored by state (world streaming).
    bool physics_cells = false; ///< The physics streamer's cells, colored by state.
    bool colliders = false;     ///< Colliders' wireframes: the cells' within COLLIDER_VIEW_DISTANCE, every ragdoll part, every ball.
    bool boxes = false;         ///< The same colliders' world boxes.
    bool contacts = false;      ///< The ragdolls' and balls' contact points and normals.
    bool joints = false;        ///< The ragdolls' joints: each part's joint to its parent's, a cross at the anchor.

    [[nodiscard]] auto any_physics() const noexcept -> bool
    {
        return colliders || boxes || contacts || joints;
    }
};

/// --views' names, in DebugViews' order.
constexpr std::array<std::string_view, 7> DEBUG_VIEW_NAMES{"wireframe", "cells", "physics-cells", "colliders", "boxes", "contacts", "joints"};

/// --surfaces' names, in WorldView's order.
constexpr std::array<std::string_view, 6> SURFACE_NAMES{"shaded", "clusters", "levels", "pages", "texture-levels", "texture-fallbacks"};

/// Meters from the camera within which the cells' colliders are drawn (their triangle meshes are dense).
constexpr float COLLIDER_VIEW_DISTANCE = 40.0F;
/// Line vertices a frame can draw (the line renderer's room, per frame in flight): two per line. The cells' colliders take what
/// the rest leaves, nearest first — a cell's terrain patch, rocks and walls are meshes of thousands of triangles, and every view
/// on at once in the village asked for more than 262 144 lines a frame.
constexpr std::uint32_t DEBUG_LINE_VERTICES = 1U << 20U;

/// The views' colors (sRGB): cells by state, colliders by motion, boxes, contacts, joints.
constexpr physics::DebugColor CELL_REQUESTED{.red = 90, .green = 140, .blue = 255};
constexpr physics::DebugColor CELL_LOADING{.red = 0, .green = 200, .blue = 255};
constexpr physics::DebugColor CELL_LOADED{.red = 255, .green = 210, .blue = 0};
constexpr physics::DebugColor CELL_ACTIVE{.red = 60, .green = 220, .blue = 80};
constexpr physics::DebugColor CELL_DEACTIVATING{.red = 255, .green = 70, .blue = 60};
constexpr physics::DebugColor STATIC_COLLIDER{.red = 205, .green = 205, .blue = 210};
constexpr physics::DebugColor KINEMATIC_COLLIDER{.red = 120, .green = 180, .blue = 255};
constexpr physics::DebugColor AWAKE_COLLIDER{.red = 255, .green = 150, .blue = 40};
constexpr physics::DebugColor ASLEEP_COLLIDER{.red = 170, .green = 110, .blue = 230};
constexpr physics::DebugColor BOX_COLOR{.red = 255, .green = 230, .blue = 0};
constexpr physics::DebugColor CONTACT_COLOR{.red = 255, .green = 40, .blue = 40};
constexpr physics::DebugColor JOINT_COLOR{.red = 80, .green = 255, .blue = 140};

/// Sets the views @p text names (comma separated; "all" for every one).
auto
parse_debug_views(std::string_view text) -> std::expected<DebugViews, std::string>
{
    DebugViews views{};
    const std::array<bool*, 7> flags{&views.wireframe, &views.drawing_cells, &views.physics_cells, &views.colliders, &views.boxes, &views.contacts, &views.joints};
    for (const auto part : std::views::split(text, ','))
    {
        const std::string_view name{part.begin(), part.end()};
        if (name == "all")
        {
            for (bool* flag : flags)
            {
                *flag = true;
            }
            continue;
        }
        const auto found = std::ranges::find(DEBUG_VIEW_NAMES, name);
        if (found == DEBUG_VIEW_NAMES.end())
        {
            return std::unexpected{std::format("unknown debug view '{}' (wireframe, cells, physics-cells, colliders, boxes, contacts, joints or all)", name)};
        }
        *flags[static_cast<std::size_t>(found - DEBUG_VIEW_NAMES.begin())] = true;
    }
    return views;
}

/// A shape's edges in its frame (two points each), kept with the shape (the cache must not outlive the shapes it names).
struct ShapeEdges
{
    std::shared_ptr<const physics::Shape> shape{};
    std::vector<gfx::Vector3> edges{};
};

/// @p shape's triangle edges, once each (debug tessellation, 12 segments around).
auto
shape_edges(const physics::Shape& shape) -> std::vector<gfx::Vector3>
{
    const physics::DebugMesh mesh = physics::tessellate(shape, {.segments = 12});
    std::set<std::array<std::uint32_t, 6>> seen;
    std::vector<gfx::Vector3> edges;
    const auto key = [](gfx::Vector3 point) { return std::array{std::bit_cast<std::uint32_t>(point.x), std::bit_cast<std::uint32_t>(point.y), std::bit_cast<std::uint32_t>(point.z)}; };
    for (std::size_t corner = 0; corner + 2 < mesh.indices.size(); corner += 3)
    {
        for (std::size_t side = 0; side < 3; ++side)
        {
            const gfx::Vector3 from = mesh.vertices[mesh.indices[corner + side]].position;
            const gfx::Vector3 to = mesh.vertices[mesh.indices[corner + (side + 1) % 3]].position;
            const std::array first = key(from);
            const std::array second = key(to);
            const auto [low, high] = std::minmax(first, second);
            if (seen.insert({low[0], low[1], low[2], high[0], high[1], high[2]}).second)
            {
                edges.push_back(from);
                edges.push_back(to);
            }
        }
    }
    return edges;
}

/// The color of a cell in @p state (nullopt: not drawn).
auto
cell_color(assets::WorldCellState state) -> std::optional<physics::DebugColor>
{
    switch (state)
    {
        case assets::WorldCellState::REQUESTED:
            return CELL_REQUESTED;
        case assets::WorldCellState::LOADING:
            return CELL_LOADING;
        case assets::WorldCellState::LOADED:
            return CELL_LOADED;
        case assets::WorldCellState::ACTIVE:
            return CELL_ACTIVE;
        case assets::WorldCellState::DEACTIVATING:
            return CELL_DEACTIVATING;
        default:
            return std::nullopt;
    }
}

// ------------------------------------------------------------------------------------------------- the character

/// The humanoid's joints (the animation example's: pelvis at 1 m, legs 87 cm to the ankles).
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

/// The radius each bone (from its parent to the joint) is drawn with.
constexpr std::array<float, 22> BONE_RADII{0.10F, 0.10F, 0.10F, 0.10F, 0.05F, 0.12F, 0.05F, 0.055F, 0.045F, 0.04F, 0.05F,
                                           0.055F, 0.045F, 0.04F, 0.075F, 0.06F, 0.045F, 0.04F, 0.075F, 0.06F, 0.045F, 0.04F};

/// A rotation track of @p joint: @p amplitude radians about @p axis, a sine of one cycle over @p duration.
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

/// Radians the upper arms turn down from the skeleton's T-pose about z: idling, walking (they swing 0.05 and 0.1 about it).
constexpr float IDLE_ARM_ANGLE = 1.3F;
constexpr float WALK_ARM_ANGLE = 1.2F;

/// The pose the ragdolls are built in: the rest pose with the arms hanging as idling. A ragdoll's joint limits are
/// relative to the pose it is built in — in the T-pose the shoulders' cones (1.2 rad of swing) could not reach the idle's
/// hanging arms, and the muscles pushed against them all the time.
auto
ragdoll_build_pose(const animation::SkeletonView& skeleton) -> std::vector<animation::SoaJointTransform>
{
    std::vector<animation::SoaJointTransform> pose(skeleton.rest_pose().begin(), skeleton.rest_pose().end());
    for (const auto& [joint, angle] : {std::pair{7U, -IDLE_ARM_ANGLE}, std::pair{11U, IDLE_ARM_ANGLE}})
    {
        animation::JointTransform transform = animation::soa_joint(pose[joint / animation::SOA_JOINTS], joint % animation::SOA_JOINTS);
        transform.rotation = gfx::Quaternion::from_axis_angle({.z = 1.0F}, angle);
        animation::set_soa_joint(pose[joint / animation::SOA_JOINTS], joint % animation::SOA_JOINTS, transform);
    }
    return pose;
}

/// A walk cycle of a second (legs and arms swinging, knees bending), or an idle of three (a slow sway).
auto
make_clip(const animation::SkeletonView& skeleton,
          bool walking) -> animation::AnimationClip
{
    std::deque<std::vector<float>> storage;
    std::vector<animation::ClipTrackDescription> tracks;
    const float duration = walking ? 1.0F : 3.0F;
    const gfx::Vector3 across{.x = 1.0F};
    if (walking)
    {
        tracks.push_back(swing_track(14, across, 0.45F, 0.0F, 0.0F, duration, storage));
        tracks.push_back(swing_track(18, across, 0.45F, 3.1415927F, 0.0F, duration, storage));
        tracks.push_back(swing_track(15, across, 0.35F, 1.2F, -0.4F, duration, storage));
        tracks.push_back(swing_track(19, across, 0.35F, 1.2F + 3.1415927F, -0.4F, duration, storage));
        tracks.push_back(swing_track(7, {.z = 1.0F}, 0.1F, 0.0F, -WALK_ARM_ANGLE, duration, storage));
        tracks.push_back(swing_track(11, {.z = 1.0F}, 0.1F, 0.0F, WALK_ARM_ANGLE, duration, storage));
    }
    else
    {
        tracks.push_back(swing_track(2, {.z = 1.0F}, 0.04F, 0.0F, 0.0F, duration, storage));
        tracks.push_back(swing_track(7, {.z = 1.0F}, 0.05F, 0.0F, -IDLE_ARM_ANGLE, duration, storage));
        tracks.push_back(swing_track(11, {.z = 1.0F}, 0.05F, 0.0F, IDLE_ARM_ANGLE, duration, storage));
    }
    return animation::AnimationClip{skeleton, {.name = walking ? "walk" : "idle", .duration = duration, .tracks = tracks}};
}

/// The locomotion graph: idle and walk blended by "speed" (0 to 1).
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

/// Each arm's two-bone IK (shoulder, elbow, hand), the elbow bending back and down.
constexpr std::array<animation::TwoBoneDescription, 2> HAND_DESCRIPTIONS{
    animation::TwoBoneDescription{.root = 7, .middle = 8, .end = 9, .pole = gfx::Vector3{.x = 0.5F, .y = 1.0F, .z = -0.6F}, .softness = 0.04F},
    animation::TwoBoneDescription{.root = 11, .middle = 12, .end = 13, .pole = gfx::Vector3{.x = -0.5F, .y = 1.0F, .z = -0.6F}, .softness = 0.04F}};

/// The rotation turning +Y onto the unit @p direction.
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

/// The ground's height under (x, z) from a ray straight down from @p top (nothing: nullopt).
auto
probe_height(const animation::GroundProbe& probe,
             float x,
             float z,
             float top) -> std::optional<float>
{
    const std::array requests{animation::ProbeRequest{.origin = {.x = x, .y = top, .z = z}, .direction = {.y = -1.0F}, .length = 8.0F}};
    std::array<animation::ProbeResult, 1> results{};
    probe.cast(requests, results);
    return results[0].hit ? std::optional{results[0].point.y} : std::nullopt;
}

enum class Route : std::uint8_t
{
    ALLEY, ///< Back and forth along the alley (those beside a wall put a hand on it).
    PLAZA, ///< Around the plaza.
};

enum class Phase : std::uint8_t
{
    WALKING,
    STAGGERING, ///< Hit: its active ragdoll's muscles drive it toward the animation, its balance what its hits left it.
    FALLEN,     ///< Off its feet: a limp (passive) ragdoll; it gets up once at rest unless hit HITS_TO_STAY_DOWN times.
    DOWN,       ///< Fallen after HITS_TO_STAY_DOWN hits: it stays where it lies until revived.
    GETTING_UP, ///< Blending back to the animation.
};

/// Whether @p phase simulates the walker's ragdoll.
constexpr auto
ragdolling(Phase phase) noexcept -> bool
{
    return phase == Phase::STAGGERING || phase == Phase::FALLEN || phase == Phase::DOWN;
}

struct Walker
{
    animation::Character character;
    std::unique_ptr<animation::RagdollInstance> ragdoll{};
    std::unique_ptr<animation::ActiveRagdollController> controller{};
    animation::RagdollBlendController blend{0.12F, 0.6F};
    std::vector<animation::SoaJointTransform> previous_pose{};
    std::vector<animation::SoaJointTransform> ragdoll_pose{};
    std::vector<animation::SoaJointTransform> shown_pose{};
    gfx::Transform world{};
    gfx::Transform previous_world{};
    Route route = Route::PLAZA;
    float radius = 5.0F;    ///< The plaza: the circle it walks.
    float angle = 0.0F;
    float lane = 0.0F;      ///< The alley: its lane (z from the alley's middle).
    float along = 0.0F;     ///< The alley: where along it (x from its middle).
    float speed = 1.3F;
    float direction = 1.0F;
    float heading = 0.0F;        ///< The way it faces (yaw), turning toward the way it walks at TURN_SPEED.
    bool heading_known = false;  ///< Whether heading is (the first step faces the way it walks at once).
    bool place_ragdoll = true;   ///< Its kinematic ragdoll is put at the animated pose at once at the next step (it was
                                 ///< built at the skeleton's rest pose, left where the simulation laid it, or the walker
                                 ///< was moved back onto its route).
    std::array<float, 3> color{};
    animation::WeightSpring hand_weight{0.06F};
    Phase phase = Phase::WALKING;
    float phase_time = 0.0F;     ///< Seconds in its phase (a hit while staggering starts it again).
    std::uint32_t hits = 0;      ///< Balls that hit it since it was last revived.
    physics::ColliderHandle last_ball{}; ///< The ball that hit it last, and the step it did (a ball is one hit).
    std::uint64_t last_ball_step = 0;
    std::uint32_t knocked = 0;
    std::uint32_t got_up = 0;
};

struct Ball
{
    std::unique_ptr<physics::RigidBody> body{};
    std::unique_ptr<physics::Collider> collider{};
    float age = 0.0F;
    float speed = 0.0F;      ///< At the start of the step running (contact_events() reads it for that step's contacts).
    gfx::Vector3 velocity{}; ///< Likewise.
};

/// A color of the hue @p hue (0 to 1), linear.
auto
hue_color(float hue) -> std::array<float, 3>
{
    const auto channel = [hue](float offset) {
        const float t = std::abs(std::fmod(hue * 6.0F + offset, 6.0F) - 3.0F) - 1.0F;
        return 0.08F + 0.55F * std::clamp(t, 0.0F, 1.0F);
    };
    return {channel(0.0F), channel(4.0F), channel(2.0F)};
}

auto
mib(std::uint64_t bytes) -> double
{
    return static_cast<double>(bytes) / (1024.0 * 1024.0);
}

enum class ScriptPhase : std::uint8_t
{
    LOADING, ///< Until the village has physics, the characters stand and the world is drawn.
    WALK,    ///< Watching them walk.
    SHOOT,   ///< Eight balls at them.
    RECOVER, ///< Until every one walks again.
    TOPPLE,  ///< Balls at one character until it is down for good, then it stays down.
    REVIVE,  ///< Every character revived: until every one walks again.
    AWAY,    ///< At the world's far corner.
    BACK,    ///< Back at the village.
    DONE,
};

// ------------------------------------------------------------------------------------------------- the example

struct Example
{
    asset_examples::ExampleApplication& app;
    asset_examples::VirtualWorldContent content;
    gfx::ThreadJobScheduler jobs;
    physics::ThreadTaskScheduler physics_tasks;
    std::unique_ptr<physics::PhysicsWorld> world;
    physics::PhysicsBackendKind backend;
    asset_examples::VirtualWorld virtual_world;
    assets::PhysicsCellActivator physics_activator;
    std::optional<assets::WorldStreamer> physics_streamer{};
    assets::StreamingSourceHandle physics_camera{};
    assets::StreamingSourceHandle physics_village{};
    asset_examples::MeshRenderer meshes;
    asset_examples::LineRenderer lines;
    std::array<assets::AssetReference<assets::MeshAsset>, 3> prop_meshes{};

    // The debug views: what is on, the frame's lines (made between steps: contacts are queried then), the shapes' edges.
    DebugViews debug_views{};
    physics::DebugLines debug_lines{};
    std::vector<asset_examples::LineVertex> line_vertices{};
    std::unordered_map<const physics::Shape*, ShapeEdges> edge_cache{};
    std::array<physics::ContactInfo, 32> contact_buffer{};
    std::uint64_t debug_lines_most = 0; ///< The most lines a frame drew (the script checks the views drew).
    std::uint64_t debug_lines_skipped = 0;
    std::uint32_t colliders_cut = 0;    ///< The cells' colliders whose edges did not fit in the lines' room (the last capture).
    /// The cells' colliders near the camera, nearest first (the capture's scratch list).
    std::vector<std::tuple<float, const physics::RigidBody*, const physics::Collider*>> nearby_colliders{};
    DebugViews script_views{};          ///< The views asked for, while the script's TOPPLE turns every one on.

    // The animation.
    animation::AnimationLibrary library{};
    animation::SkeletonView skeleton{};
    animation::AnimationGraphHandle graph{};
    animation::SkeletonHandle skeleton_handle{};
    std::array<animation::ClipSlotBinding, 2> clips{};
    animation::AnimationSystem system;
    animation::DefaultExecutionPolicy policy{{}};
    animation::ProceduralPosePipeline adaptive{humanoid_rig()};
    animation::RagdollSystem ragdolls;
    std::array<animation::TwoBoneSolver, 2> hand_solvers{animation::TwoBoneSolver{HAND_DESCRIPTIONS[0]}, animation::TwoBoneSolver{HAND_DESCRIPTIONS[1]}};
    std::unique_ptr<animation::PhysicsGroundProbe> ground{};
    std::vector<animation::RagdollEntry> entries{};
    std::deque<Walker> walkers{};
    std::unordered_map<physics::ColliderHandle, std::size_t> owners{};
    std::deque<Ball> balls{};
    std::unordered_set<physics::ColliderHandle> ball_colliders{};
    std::shared_ptr<const physics::Shape> ball_shape = physics::make_shape(physics::SphereShape{.radius = BALL_RADIUS});
    std::vector<asset_examples::MeshInstance> cylinders{}; ///< The frame's bones (kept: their storage reused).
    std::vector<asset_examples::MeshInstance> spheres{};   ///< The frame's joints and balls.
    std::uint32_t character_count = 24;
    physics::QueryEngine probe_engine = physics::QueryEngine::BACKEND;

    // The loop's state.
    bool stepping = false;
    double due_seconds = 0.0;
    std::uint64_t steps = 0;
    std::uint64_t village_steps = 0; ///< Steps since the village's cells had physics (colliders are queried after a step).
    bool adapt = true;
    bool hands = true;
    animation::RagdollMode shot_mode = animation::RagdollMode::ACTIVE;
    std::size_t view = 0;
    float pixel_error = 1.5F;
    double step_milliseconds = 0.0;
    double animation_milliseconds = 0.0;
    gfx::Vector3 last_eye{};

    /// A step's statistics, with what the example had going (the summary at the end names the slowest steps).
    struct StepRecord
    {
        std::uint64_t step = 0;
        physics::StepStatistics statistics{};
        std::uint32_t balls = 0;   ///< Balls in the world.
        std::uint32_t knocked = 0; ///< Characters knocked over or staggering (their ragdolls simulated).
    };
    std::vector<StepRecord> step_records{};

    // What the script checks.
    ScriptPhase phase = ScriptPhase::LOADING;
    std::uint64_t phase_frame = 0;
    std::uint64_t frames = 0;
    std::uint64_t done_frames = 0;
    std::uint32_t shots = 0;
    std::uint32_t script_shots = 0;     ///< Shots of the script's SHOOT phase.
    std::uint32_t shot_interval = 45;   ///< Frames between them (--shot-interval).
    std::uint64_t last_script_shot = 0; ///< The phase's frame of its last shot.
    std::uint32_t staggers = 0;
    std::uint32_t knock_overs = 0;
    std::uint32_t falls = 0;            ///< Staggering characters that lost their balance and fell.
    std::uint32_t downs = 0;            ///< Characters that went down for good.
    std::uint32_t revives = 0;
    std::size_t topple_target = 0;      ///< The TOPPLE phase's character.
    std::uint32_t topple_shots = 0;
    std::uint64_t down_frame = 0;       ///< The TOPPLE phase's frame its character went down (0: not yet).
    std::uint64_t hand_steps = 0;
    std::uint64_t ankles_checked = 0;
    std::uint64_t below_ground = 0;
    float deepest = 0.0F;
    std::uint64_t non_finite = 0;
    std::uint64_t balls_removed = 0;
    std::optional<std::uint64_t> knock_all_frame{}; ///< --knock-all: the frame every character is knocked over.
    std::string solver_label{};                     ///< The world's solver, "S/P/V" (the panel shows it).
    KnockMode knock_all_mode = KnockMode::STAGGER;

    Example(asset_examples::ExampleApplication& application,
            const std::filesystem::path& root,
            asset_examples::VirtualWorldContent prepared,
            physics::PhysicsBackendKind physics_backend,
            physics::GpuOptimization gpu_optimizations,
            std::uint32_t characters,
            std::uint32_t shots_apart)
        : app{application}
        , content{std::move(prepared)}
        , jobs{std::clamp(std::thread::hardware_concurrency() / 2, 2U, 8U)}
        , physics_tasks{std::clamp(std::thread::hardware_concurrency() / 2, 2U, 8U)}
        , world{make_world(application, physics_backend, gpu_optimizations, physics_tasks)}
        , backend{physics_backend}
        , virtual_world{{.device = &application.device(),
                         .color_format = application.color_format(),
                         .content = root,
                         .prepared = &content,
                         .jobs = &jobs,
                         .register_types = [](assets::AssetManager& manager) { manager.register_type<assets::PhysicsAsset>(); }}}
        , physics_activator{{.manager = &virtual_world.manager(), .world = world.get(), .cell_size = asset_examples::WORLD_CELL_SIZE}}
        , meshes{application.device(), application.color_format(), virtual_world.sink()}
        , lines{application.device(), application.color_format(), DEBUG_LINE_VERTICES}
        , system{library, {.scheduler = &jobs}}
        , ragdolls{&jobs}
        , character_count{characters}
        // With the GPU backend probes and rays ask the framework's query engine (its BVH on the CPU): a query the GPU answers
        // waits for a submission.
        , probe_engine{physics_backend == physics::PhysicsBackendKind::GPU_XPBD ? physics::QueryEngine::ABSTRACTION : physics::QueryEngine::BACKEND}
        , shot_interval{shots_apart}
    {
        for (std::size_t mesh = 0; mesh < prop_meshes.size(); ++mesh)
        {
            prop_meshes[mesh] = virtual_world.manager().request<assets::MeshAsset>(asset_examples::prop_mesh_guid(static_cast<asset_examples::PropMesh>(mesh)),
                                                                                   {.priority = assets::RequestPriority::HIGH});
        }
        animation::Skeleton humanoid{"humanoid", humanoid_joints()};
        const animation::ClipHandle idle = library.add_clip(make_clip(humanoid.view(), false));
        const animation::ClipHandle walk = library.add_clip(make_clip(humanoid.view(), true));
        skeleton_handle = library.add_skeleton(std::move(humanoid));
        skeleton = library.skeleton(skeleton_handle);
        graph = library.add_graph(animation::AnimationGraph{LOCOMOTION});
        clips = {animation::ClipSlotBinding{.slot = "idle"_clip_slot, .clip = idle}, animation::ClipSlotBinding{.slot = "walk"_clip_slot, .clip = walk}};
        system.set_policy(&policy);
        ground = std::make_unique<animation::PhysicsGroundProbe>(
            *world, animation::PhysicsGroundProbeDescription{.engine = probe_engine,
                                                             .layers = ~(std::to_underlying(RAGDOLL_LAYER) | std::to_underlying(BALL_LAYER))});
        const gfx::Vector3 village = content.plan.village;
        app.aim(village + gfx::Vector3{.y = 1.0F}, 34.0F, 0.5F, -0.42F);
        last_eye = app.camera().position();
    }

    ~Example()
    {
        // The step running finishes, the characters' bodies go, then the cells' (the streamers, before the manager).
        if (stepping)
        {
            world->wait_step();
        }
        walkers.clear();
        balls.clear();
        if (physics_streamer)
        {
            physics_streamer->deactivate_all();
        }
    }

    Example(const Example&) = delete;
    auto operator=(const Example&) -> Example& = delete;

    static auto make_world(asset_examples::ExampleApplication& application,
                           physics::PhysicsBackendKind kind,
                           physics::GpuOptimization gpu_optimizations,
                           physics::TaskScheduler& scheduler) -> std::unique_ptr<physics::PhysicsWorld>
    {
        // Steps on the world's own thread: begun at a frame's end, waited for at the next frame's start.
        const physics::PhysicsWorldDescription description{.asynchronous_stepping = true, .task_scheduler = &scheduler, .debug_name = "open world"};
#if GFX_OPEN_WORLD_GPU_XPBD
        if (kind == physics::PhysicsBackendKind::GPU_XPBD)
        {
            return physics::gpu_xpbd::create_physics_world(description, application.device(), {.optimizations = gpu_optimizations});
        }
#else
        static_cast<void>(application);
        static_cast<void>(gpu_optimizations);
#endif
        return physics::create_physics_world(description, kind);
    }

    /// Whether every cell within 40 m of the village has its physics.
    [[nodiscard]] auto village_has_physics() const -> bool
    {
        if (!physics_streamer)
        {
            return false;
        }
        const gfx::Vector3 village = content.plan.village;
        for (const float dz : {-40.0F, 0.0F, 40.0F})
        {
            for (const float dx : {-40.0F, 0.0F, 40.0F})
            {
                const assets::WorldPosition position = asset_examples::VirtualWorld::position_of(village + gfx::Vector3{.x = dx, .z = dz});
                const std::optional<std::uint32_t> cell = physics_streamer->find_cell(0, {.x = position.cell[0], .z = position.cell[2]});
                if (cell && physics_streamer->cell_state(*cell) != assets::WorldCellState::ACTIVE)
                {
                    return false;
                }
            }
        }
        return true;
    }

    /// Whether the cell under @p point has its physics.
    [[nodiscard]] auto has_physics(gfx::Vector3 point) const -> bool
    {
        if (!physics_streamer)
        {
            return false;
        }
        const assets::WorldPosition position = asset_examples::VirtualWorld::position_of(point);
        const std::optional<std::uint32_t> cell = physics_streamer->find_cell(0, {.x = position.cell[0], .z = position.cell[2]});
        return cell && physics_streamer->cell_state(*cell) == assets::WorldCellState::ACTIVE;
    }

    void spawn_walkers();
    void streaming(const ExampleFrame& frame);
    void contact_events();
    void step_characters();
    void shoot(gfx::Vector3 origin,
               gfx::Vector3 direction);
    void advance_script();
    void interface(gfx::ui::UiFrame& ui);
    void draw(gfx::RenderingCommands& commands,
              const ExampleFrame& frame);

    /// The steps' wall times (all, with characters knocked over, with balls in the world) and the slowest steps.
    void print_physics_summary() const;

    auto update(const ExampleFrame& frame,
                gfx::ui::UiFrame& ui) -> bool
    {
        const bool script = app.options().script;
        // The step begun at the end of the last frame (it ran while that frame was drawn), then what it reported.
        if (stepping)
        {
            PROFILE_SCOPE("Open world: wait for the step");
            world->wait_step();
            stepping = false;
            step_milliseconds = 0.9 * step_milliseconds + 0.1 * world->statistics().wall_seconds * 1000.0;
            const auto knocked = static_cast<std::uint32_t>(std::ranges::count_if(walkers, [](const Walker& walker) { return ragdolling(walker.phase); }));
            step_records.push_back(StepRecord{.step = steps, .statistics = world->statistics(), .balls = static_cast<std::uint32_t>(balls.size()), .knocked = knocked});
            contact_events();
        }
        // Streaming between steps: the physics activator creates and destroys the cells' bodies.
        streaming(frame);
        if (walkers.empty() && village_has_physics() && village_steps >= 2)
        {
            spawn_walkers();
        }
        if (frame.pressed(gfx::platform::Key::SPACE) && frame.pointer_in_scene)
        {
            shoot(app.camera().position() + app.camera().forward() * 0.8F, app.camera().forward());
        }
        if (frame.pressed(gfx::platform::Key::M))
        {
            shot_mode = shot_mode == animation::RagdollMode::ACTIVE ? animation::RagdollMode::PASSIVE : animation::RagdollMode::ACTIVE;
        }
        if (frame.pressed(gfx::platform::Key::R))
        {
            revive();
        }
        if (frame.pressed(gfx::platform::Key::K))
        {
            knock_everyone(shot_mode == animation::RagdollMode::ACTIVE ? KnockMode::STAGGER : KnockMode::FALL);
        }
        if (knock_all_frame && frames >= *knock_all_frame && !walkers.empty())
        {
            knock_everyone(knock_all_mode);
            knock_all_frame.reset();
        }
        // The debug views' lines from the last step's state (contacts_of() refuses while a step runs).
        capture_debug_lines();
        // A step of 1/60 s when due (each frame under --script; at most one a frame: the rest of the time dropped).
        due_seconds = script ? STEP_SECONDS : std::min(due_seconds + static_cast<double>(frame.seconds), 2.0 * STEP_SECONDS);
        if (due_seconds >= STEP_SECONDS - 1.0e-6)
        {
            due_seconds -= STEP_SECONDS;
            step_characters();
            world->begin_step(STEP_SECONDS);
            stepping = true;
            ++steps;
            village_steps = village_has_physics() ? village_steps + 1 : 0;
        }
        if (script)
        {
            advance_script();
        }
        interface(ui);
        ++frames;
        return phase != ScriptPhase::DONE || done_frames++ < 30;
    }

    /// The world's corner farthest from the village, 40 m inside: beyond both streamers' radii of the village at any size.
    [[nodiscard]] auto far_point() const -> gfx::Vector3
    {
        const float reach = 0.5F * content.plan.extent - 40.0F;
        const gfx::Vector3 village = content.plan.village;
        return {.x = village.x < 0.0F ? reach : -reach, .z = village.z < 0.0F ? reach : -reach};
    }

    [[nodiscard]] auto in_phase() const noexcept -> std::uint64_t
    {
        return frames - phase_frame;
    }

    void enter(ScriptPhase next)
    {
        phase = next;
        phase_frame = frames;
    }

    [[nodiscard]] auto walking() const -> std::uint32_t
    {
        return static_cast<std::uint32_t>(std::ranges::count_if(walkers, [](const Walker& walker) { return walker.phase == Phase::WALKING; }));
    }

    [[nodiscard]] auto in_phase_count(Phase wanted) const -> std::uint32_t
    {
        return static_cast<std::uint32_t>(std::ranges::count_if(walkers, [wanted](const Walker& walker) { return walker.phase == wanted; }));
    }

    void revive();
    void get_up(Walker& walker);
    /// Every walking or getting-up character knocked over at once, pushed backward (K, --knock-all).
    void knock_everyone(KnockMode mode);

    /// The debug views' physics and streaming lines, between steps (contacts_of() answers only then).
    void capture_debug_lines();
    /// @p collider's edges at @p body_pose (only those within COLLIDER_VIEW_DISTANCE of the camera when @p near_only), while
    /// the lines are fewer than @p room.
    /// @return Whether every edge wanted was added.
    auto add_collider_edges(const physics::Collider& collider,
                            const gfx::Transform& body_pose,
                            physics::DebugColor color,
                            bool near_only,
                            std::size_t room = DEBUG_LINE_VERTICES / 2) -> bool;
    /// The parts the ragdolls are built from (their parents for the joints' view).
    std::vector<animation::RagdollPartDescription> ragdoll_parts{};
};

void
Example::streaming(const ExampleFrame& frame)
{
    PROFILE_SCOPE("Open world: streaming");
    const gfx::Vector3 eye = app.camera().position();
    const float seconds = std::max(frame.seconds, 1.0e-3F);
    const gfx::Vector3 velocity = (eye - last_eye) * (1.0F / seconds);
    last_eye = eye;
    virtual_world.update(frame.index, eye, velocity, app.camera().forward());
    // The physics streamer once the world is READY (the drawing one exists then): its sources the camera and the village.
    if (!physics_streamer && virtual_world.streamer() != nullptr)
    {
        physics_streamer.emplace(assets::WorldStreamerDescription{.manager = &virtual_world.manager(),
                                                                  .world = virtual_world.world_asset(),
                                                                  .activators = {&physics_activator},
                                                                  .load_radius = PHYSICS_LOAD_RADIUS,
                                                                  .unload_radius = PHYSICS_UNLOAD_RADIUS,
                                                                  .fast_travel_radius = 48.0F});
        physics_camera = physics_streamer->add_source({.position = asset_examples::VirtualWorld::position_of(eye)});
        physics_village = physics_streamer->add_source({.position = asset_examples::VirtualWorld::position_of(content.plan.village), .importance = 4.0F});
        physics_streamer->fast_travel(physics_village, asset_examples::VirtualWorld::position_of(content.plan.village));
    }
    if (physics_streamer)
    {
        physics_streamer->update_source(physics_camera, {.position = asset_examples::VirtualWorld::position_of(eye), .velocity = {velocity.x, velocity.y, velocity.z}});
        physics_streamer->update(frame.index);
    }
    // Balls where there is no physics any more (or too old) leave the world.
    std::erase_if(balls, [&](Ball& ball) {
        ball.age += frame.seconds;
        const gfx::Vector3 position = ball.body->state().pose.position;
        const bool gone = ball.age > 30.0F || !has_physics(position) || position.y < asset_examples::WATER_LEVEL - 50.0F;
        if (gone)
        {
            ball_colliders.erase(ball.collider->handle());
            ++balls_removed;
        }
        return gone;
    });
}

void
Example::spawn_walkers()
{
    PROFILE_SCOPE("Open world: characters made");
    const asset_examples::WorldPlan& plan = content.plan;
    ragdoll_parts = animation::humanoid_ragdoll_parts(0, 1, 3, 5, {7, 8, 9}, {11, 12, 13}, {14, 15, 16}, {18, 19, 20});
    const std::vector<animation::RagdollPartDescription>& parts = ragdoll_parts;
    const animation::ActiveRagdollDescription active{.root_assist_force = 3000.0F, .root_assist_torque = 1200.0F};
    const std::vector<animation::SoaJointTransform> build_pose = ragdoll_build_pose(skeleton);
    std::mt19937 generator{7};
    std::uniform_real_distribution<float> unit{0.0F, 1.0F};
    const float alley_half = 0.5F * (plan.alley_end.x - plan.alley_start.x) - 1.5F;
    for (std::uint32_t index = 0; index < character_count; ++index)
    {
        Walker& walker = walkers.emplace_back(Walker{.character = system.create_character(
                                                         {.graph = graph, .skeleton = skeleton_handle, .clips = clips, .bounding_radius = 1.0F, .procedural = &adaptive})});
        walker.route = index % 2 == 0 ? Route::ALLEY : Route::PLAZA;
        walker.speed = 0.8F + 0.7F * unit(generator);
        walker.direction = unit(generator) < 0.5F ? -1.0F : 1.0F;
        walker.color = hue_color(static_cast<float>(index) * 0.618034F);
        walker.character.set_parameter("speed"_parameter, std::min(1.0F, walker.speed / 1.4F));
        walker.previous_pose.assign(skeleton.rest_pose().begin(), skeleton.rest_pose().end());
        walker.ragdoll_pose = walker.previous_pose;
        walker.shown_pose = walker.previous_pose;
        gfx::Vector3 start{};
        gfx::Quaternion facing{};
        if (walker.route == Route::ALLEY)
        {
            // A third beside a wall (their hands on it), the others anywhere across the alley.
            const float side = unit(generator) < 0.5F ? -1.0F : 1.0F;
            walker.lane = index % 3 == 0 ? side * (asset_examples::ALLEY_HALF_WIDTH - 0.45F - 0.1F * unit(generator))
                                         : (2.0F * unit(generator) - 1.0F) * (asset_examples::ALLEY_HALF_WIDTH - 0.9F);
            walker.along = (2.0F * unit(generator) - 1.0F) * alley_half;
            start = {.x = plan.village.x + walker.along, .z = plan.village.z + walker.lane};
            facing = gfx::Quaternion::from_axis_angle({.y = 1.0F}, walker.direction * 1.5707964F);
        }
        else
        {
            walker.radius = 3.0F + 8.0F * unit(generator);
            walker.angle = 6.2831853F * unit(generator);
            start = {.x = plan.plaza.x + walker.radius * std::cos(walker.angle), .z = plan.plaza.z + walker.radius * std::sin(walker.angle)};
            facing = gfx::Quaternion::from_axis_angle({.y = 1.0F}, -walker.angle + (walker.direction < 0.0F ? 3.1415927F : 0.0F));
        }
        start.y = probe_height(*ground, start.x, start.z, asset_examples::ground_height(start.x, start.z) + 2.0F)
                      .value_or(asset_examples::ground_height(start.x, start.z));
        walker.world = {.position = start, .orientation = facing};
        walker.previous_world = walker.world;
        walker.ragdoll = std::make_unique<animation::RagdollInstance>(
            animation::RagdollBuilder::build(*world, skeleton, {.parts = parts, .filter = {.category = RAGDOLL_LAYER}}, build_pose, walker.world));
        walker.controller = std::make_unique<animation::ActiveRagdollController>(*walker.ragdoll, skeleton, active);
        for (std::uint32_t part = 0; part < walker.ragdoll->part_count(); ++part)
        {
            owners.emplace(walker.ragdoll->collider(part).handle(), walkers.size() - 1);
        }
    }
    entries.reserve(walkers.size());
    std::println("{} characters in the village ({} physics cells, {} colliders)", walkers.size(), physics_activator.statistics().cells,
                 physics_activator.statistics().colliders);
}

auto
Example::add_collider_edges(const physics::Collider& collider,
                            const gfx::Transform& body_pose,
                            physics::DebugColor color,
                            bool near_only,
                            std::size_t room) -> bool
{
    // The shape's edges (made once per shape, kept with it), placed; a dense mesh's only near the camera.
    const std::shared_ptr<const physics::Shape>& shape = collider.shape();
    if (edge_cache.size() > 1024)
    {
        edge_cache.clear();
    }
    auto [entry, made] = edge_cache.try_emplace(shape.get());
    if (made)
    {
        entry->second = {.shape = shape, .edges = shape_edges(*shape)};
    }
    const gfx::Transform pose = body_pose * collider.description().pose;
    const gfx::Vector3 eye = app.camera().position();
    const std::vector<gfx::Vector3>& edges = entry->second.edges;
    for (std::size_t index = 0; index + 1 < edges.size(); index += 2)
    {
        const gfx::Vector3 from = gfx::transform_point(pose, edges[index]);
        const gfx::Vector3 to = gfx::transform_point(pose, edges[index + 1]);
        if (near_only && gfx::length((from + to) * 0.5F - eye) > COLLIDER_VIEW_DISTANCE)
        {
            continue;
        }
        if (debug_lines.line_count() >= room)
        {
            return false;
        }
        debug_lines.add_line(from, to, color);
    }
    return true;
}

void
Example::capture_debug_lines()
{
    PROFILE_SCOPE("Open world: debug views");
    debug_lines.clear();
    // The streamed cells: each cell's footprint at its instances' heights, the physics streamer's half a meter inside.
    const auto add_cells = [this](const assets::WorldStreamer& streamer, float inset) {
        const assets::WorldView& cells = streamer.world();
        for (std::uint32_t index = 0; index < cells.cell_count(); ++index)
        {
            const std::optional<physics::DebugColor> color = cell_color(streamer.cell_state(index));
            if (!color)
            {
                continue;
            }
            const assets::WorldCell cell = cells.cell(index);
            const float size = cells.cell_size();
            const gfx::Vector3 corner{.x = static_cast<float>(cell.coordinates.x) * size, .z = static_cast<float>(cell.coordinates.z) * size};
            debug_lines.add_box(physics::Aabb{.minimum = {.x = corner.x + inset, .y = cell.bounds.minimum[1] + inset, .z = corner.z + inset},
                                              .maximum = {.x = corner.x + size - inset, .y = cell.bounds.maximum[1] - inset, .z = corner.z + size - inset}},
                                *color);
        }
    };
    if (debug_views.drawing_cells && virtual_world.streamer() != nullptr)
    {
        add_cells(*virtual_world.streamer(), 0.0F);
    }
    if (debug_views.physics_cells && physics_streamer)
    {
        add_cells(*physics_streamer, 0.5F);
    }
    if (!debug_views.any_physics() || stepping)
    {
        return;
    }

    // The ragdolls' parts and the balls first: every one (they are few), colored by how they move; their contacts; the joints.
    const auto add_body = [&](const physics::RigidBody& body, const physics::Collider& collider, bool simulated) {
        const physics::RigidBodyState state = body.state();
        if (debug_views.colliders)
        {
            add_collider_edges(collider, state.pose, !simulated ? KINEMATIC_COLLIDER : state.awake ? AWAKE_COLLIDER : ASLEEP_COLLIDER, false);
        }
        if (debug_views.boxes)
        {
            debug_lines.add_box(collider.world_bounds(), BOX_COLOR);
        }
        if (debug_views.contacts && simulated)
        {
            const physics::QueryResult<std::span<physics::ContactInfo>> contacts = world->contacts_of(body.handle(), contact_buffer);
            if (contacts)
            {
                for (const physics::ContactInfo& contact : *contacts)
                {
                    debug_lines.add_contacts(contact.manifold, CONTACT_COLOR, 0.08F, 0.3F);
                }
            }
        }
    };
    for (const Walker& walker : walkers)
    {
        const animation::RagdollInstance& ragdoll = *walker.ragdoll;
        const bool simulated = ragdoll.simulated();
        for (std::uint32_t part = 0; part < ragdoll.part_count(); ++part)
        {
            add_body(ragdoll.body(part), ragdoll.collider(part), simulated);
            if (debug_views.joints && part < ragdoll_parts.size() && ragdoll_parts[part].parent != animation::NO_RAGDOLL_PART)
            {
                const gfx::Vector3 anchor = ragdoll.body(part).state().pose.position;
                debug_lines.add_line(ragdoll.body(ragdoll_parts[part].parent).state().pose.position, anchor, JOINT_COLOR);
                debug_lines.add_cross(anchor, 0.06F, JOINT_COLOR);
            }
        }
    }
    for (const Ball& ball : balls)
    {
        add_body(*ball.body, *ball.collider, true);
    }

    // Then the cells' colliders near the camera, nearest first, as long as the lines' room lasts (what does not fit is
    // counted: the panel says how many).
    colliders_cut = 0;
    if (!debug_views.colliders && !debug_views.boxes)
    {
        return;
    }
    const gfx::Vector3 eye = app.camera().position();
    nearby_colliders.clear();
    physics_activator.visit_colliders([&](std::uint32_t, const physics::RigidBody& body, const physics::Collider& collider) {
        const physics::Aabb box = collider.world_bounds();
        const gfx::Vector3 closest{.x = std::clamp(eye.x, box.minimum.x, box.maximum.x),
                                   .y = std::clamp(eye.y, box.minimum.y, box.maximum.y),
                                   .z = std::clamp(eye.z, box.minimum.z, box.maximum.z)};
        const float distance = gfx::length(closest - eye);
        if (distance <= COLLIDER_VIEW_DISTANCE)
        {
            nearby_colliders.emplace_back(distance, &body, &collider);
        }
    });
    std::ranges::sort(nearby_colliders, std::less{}, [](const auto& entry) { return std::get<0>(entry); });
    constexpr std::size_t room = DEBUG_LINE_VERTICES / 2;
    for (const auto& [distance, body, collider] : nearby_colliders)
    {
        if (debug_views.boxes && debug_lines.line_count() + 12 <= room)
        {
            debug_lines.add_box(collider->world_bounds(), BOX_COLOR);
        }
        if (debug_views.colliders && !add_collider_edges(*collider, body->state().pose, STATIC_COLLIDER, true, room))
        {
            ++colliders_cut;
        }
    }
}

void
Example::print_physics_summary() const
{
    if (step_records.empty())
    {
        return;
    }
    // Medians, 99th percentiles and maxima of the steps' wall times, over every step and over those with knocked characters
    // or balls.
    const auto line = [this](std::string_view what, auto&& keep) {
        std::vector<double> times;
        for (const StepRecord& record : step_records)
        {
            if (keep(record))
            {
                times.push_back(record.statistics.wall_seconds * 1000.0);
            }
        }
        if (times.empty())
        {
            return;
        }
        std::ranges::sort(times);
        const auto at = [&times](double fraction) { return times[std::min(times.size() - 1, static_cast<std::size_t>(fraction * static_cast<double>(times.size())))]; };
        std::println("physics steps {}: {}, median {:.2f} ms, 99th percentile {:.2f}, slowest {:.2f}", what, times.size(), at(0.5), at(0.99), times.back());
    };
    line("in all", [](const StepRecord&) { return true; });
    line("with nobody knocked over and no ball", [](const StepRecord& record) { return record.knocked == 0 && record.balls == 0; });
    line("with balls in the world", [](const StepRecord& record) { return record.balls != 0; });
    line("with characters knocked over", [](const StepRecord& record) { return record.knocked != 0; });

    // The slowest steps, with their phases and counts.
    std::vector<const StepRecord*> slowest;
    for (const StepRecord& record : step_records)
    {
        slowest.push_back(&record);
    }
    const std::size_t shown = std::min<std::size_t>(8, slowest.size());
    std::ranges::partial_sort(slowest, slowest.begin() + static_cast<std::ptrdiff_t>(shown),
                              [](const StepRecord* left, const StepRecord* right) { return left->statistics.wall_seconds > right->statistics.wall_seconds; });
    for (std::size_t index = 0; index < shown; ++index)
    {
        const StepRecord& record = *slowest[index];
        const physics::StepStatistics& statistics = record.statistics;
        const auto phase_ms = [&statistics](physics::StepPhase which) { return statistics.phase_seconds[std::to_underlying(which)] * 1000.0; };
        std::println("  step {}: {:.2f} ms (edits {:.2f}, broad phase {:.2f}, narrow phase {:.2f}, solver {:.2f}, events {:.2f}); {} pairs, {} contacts, "
                     "{} of {} bodies awake, {} joints, {} edits; {} balls, {} knocked over",
                     record.step, statistics.wall_seconds * 1000.0, phase_ms(physics::StepPhase::EDITS), phase_ms(physics::StepPhase::BROAD_PHASE),
                     phase_ms(physics::StepPhase::NARROW_PHASE), phase_ms(physics::StepPhase::SOLVER), phase_ms(physics::StepPhase::EVENTS), statistics.pairs,
                     statistics.contacts, statistics.awake_bodies, statistics.rigid_bodies, statistics.joints, statistics.edits, record.balls, record.knocked);
    }
}

void
Example::shoot(gfx::Vector3 origin,
               gfx::Vector3 direction)
{
    if (!has_physics(origin))
    {
        return;
    }
    if (balls.size() >= MAXIMUM_BALLS)
    {
        ball_colliders.erase(balls.front().collider->handle());
        balls.pop_front();
    }
    Ball& ball = balls.emplace_back();
    ball.body = world->create_rigid_body({.pose = {.position = origin}, .linear_velocity = direction * SHOT_SPEED, .motion_quality = physics::MotionQuality::CONTINUOUS});
    ball.collider = ball.body->add_collider({.shape = ball_shape, .density = BALL_DENSITY, .filter = {.category = BALL_LAYER}});
    ball.speed = SHOT_SPEED;
    ball.velocity = direction * SHOT_SPEED;
    ball_colliders.insert(ball.collider->handle());
    ++shots;
}

void
Example::contact_events()
{
    // A fast ball touching a character's ragdoll is a hit. A walking character staggers (its active ragdoll keeping its feet
    // with the balance its hits left it) or is knocked over (passive), as the shot mode says; a staggering one is hit again
    // (weaker, less balance; at HITS_TO_STAY_DOWN hits it collapses); a fallen one counts the hit. Then each ball's speed for
    // the step about to begin.
    for (const physics::ContactEvent& contact : world->events().contacts)
    {
        if (contact.kind != physics::ContactEventKind::BEGIN)
        {
            continue;
        }
        const bool first_ball = ball_colliders.contains(contact.first);
        const bool second_ball = ball_colliders.contains(contact.second);
        if (first_ball == second_ball)
        {
            continue;
        }
        const auto owner = owners.find(first_ball ? contact.second : contact.first);
        const physics::ColliderHandle ball_collider = first_ball ? contact.first : contact.second;
        const auto ball = std::ranges::find_if(balls, [&](const Ball& candidate) { return candidate.collider->handle() == ball_collider; });
        if (owner == owners.end() || ball == balls.end() || ball->speed < KNOCK_SPEED)
        {
            continue;
        }
        Walker& walker = walkers[owner->second];
        if (walker.phase == Phase::DOWN || (walker.last_ball == ball_collider && steps < walker.last_ball_step + STEPS_PER_SECOND / 2))
        {
            // Down for good; or the ball that hit it a moment ago touching another of its parts: one hit.
            continue;
        }
        walker.last_ball = ball_collider;
        walker.last_ball_step = steps;
        ++walker.hits;
        // The part the ball touched, weakened with its neighbours (the contact pushed it already: no impulse added).
        std::uint32_t part = 0;
        for (std::uint32_t candidate = 0; candidate < walker.ragdoll->part_count(); ++candidate)
        {
            part = walker.ragdoll->collider(candidate).handle() == owner->first ? candidate : part;
        }
        gfx::Vector3 handed{}; // the momentum the hit hands the ragdoll (none when its bodies took the ball themselves)
        if (walker.phase == Phase::WALKING || walker.phase == Phase::GETTING_UP)
        {
            // Off its route: its ragdoll takes over from the animated pose, standing still (the idle pose the muscles follow).
            // Its bodies were kinematic when the ball touched them — the ball bounced off as off a wall —, so the hit's
            // momentum is handed over now, as an inelastic hit of the ball on the whole body would: m M / (m + M) times the
            // ball's velocity, each part its mass's share (the same velocity change everywhere: on the touched part alone it
            // tore the joints apart); the ball keeps the rest (momentum conserved). The feet's friction then tips the body.
            ++walker.knocked;
            (shot_mode == animation::RagdollMode::ACTIVE ? staggers : knock_overs) += 1;
            walker.ragdoll->activate(skeleton, walker.previous_pose, walker.previous_world, walker.character.local_pose(), walker.world, STEP_SECONDS);
            float body_mass = 0.0F;
            for (std::uint32_t index = 0; index < walker.ragdoll->part_count(); ++index)
            {
                body_mass += walker.ragdoll->part_mass(index);
            }
            constexpr float ball_mass = 4.1887902F * BALL_RADIUS * BALL_RADIUS * BALL_RADIUS * BALL_DENSITY; // 4/3 π r³ ρ
            handed = ball->velocity * (ball_mass * body_mass / (ball_mass + body_mass));
            ball->body->set_linear_velocity(ball->velocity - handed * (1.0F / ball_mass));
            walker.blend.activate();
            walker.controller->recover();
            walker.character.set_parameter("speed"_parameter, 0.0F);
            walker.character.set_motion({});
            walker.phase = shot_mode == animation::RagdollMode::ACTIVE ? Phase::STAGGERING : Phase::FALLEN;
            walker.phase_time = 0.0F;
            if (walker.phase == Phase::FALLEN)
            {
                walker.controller->set_mode(animation::RagdollMode::PASSIVE);
            }
            for (std::uint32_t index = 0; index < walker.ragdoll->part_count(); ++index)
            {
                walker.ragdoll->body(index).apply_linear_impulse(handed * (walker.ragdoll->part_mass(index) / body_mass));
            }
        }
        if (walker.phase == Phase::STAGGERING)
        {
            // The stagger starts again from each hit.
            walker.phase_time = 0.0F;
            walker.controller->set_mode(animation::RagdollMode::ACTIVE);
            walker.controller->set_balance(std::pow(BALANCE_PER_HIT, static_cast<float>(walker.hits)));
            static_cast<void>(walker.controller->hit(part, contact.point, {}));
            if (walker.hits >= HITS_TO_STAY_DOWN)
            {
                // Too many: it collapses where it stands, down for good.
                walker.controller->set_mode(animation::RagdollMode::PASSIVE);
                walker.phase = Phase::DOWN;
                walker.phase_time = 0.0F;
                ++downs;
            }
        }
        else if (walker.phase == Phase::FALLEN && walker.hits >= HITS_TO_STAY_DOWN)
        {
            walker.phase = Phase::DOWN;
            walker.phase_time = 0.0F;
            ++downs;
        }
    }
    for (Ball& ball : balls)
    {
        ball.velocity = ball.body->state().linear_velocity;
        ball.speed = gfx::length(ball.velocity);
    }
}

void
Example::get_up(Walker& walker)
{
    // Back onto its route nearest where it lies or stands, blending back to the animation (walking again once blended).
    const asset_examples::WorldPlan& plan = content.plan;
    const float alley_half = 0.5F * (plan.alley_end.x - plan.alley_start.x) - 1.5F;
    const gfx::Transform stand = walker.ragdoll->get_up_transform(0.0F);
    if (walker.route == Route::ALLEY)
    {
        walker.along = std::clamp(stand.position.x - plan.village.x, -alley_half, alley_half);
    }
    else
    {
        walker.angle = std::atan2(stand.position.z - plan.plaza.z, stand.position.x - plan.plaza.x);
    }
    walker.ragdoll->deactivate();
    walker.controller->recover();
    walker.controller->set_balance(1.0F);
    walker.place_ragdoll = true;
    walker.blend.deactivate();
    walker.phase = Phase::GETTING_UP;
    walker.phase_time = 0.0F;
}

void
Example::knock_everyone(KnockMode mode)
{
    // As a ball's hit (contact_events()) without the ball: the ragdoll takes over from the animated pose, every part the same
    // velocity change backward; then staggering on its muscles, falling limp, or down for good.
    for (Walker& walker : walkers)
    {
        if (walker.phase != Phase::WALKING && walker.phase != Phase::GETTING_UP)
        {
            continue;
        }
        ++walker.hits;
        ++walker.knocked;
        walker.ragdoll->activate(skeleton, walker.previous_pose, walker.previous_world, walker.character.local_pose(), walker.world, STEP_SECONDS);
        walker.blend.activate();
        walker.controller->recover();
        walker.character.set_parameter("speed"_parameter, 0.0F);
        walker.character.set_motion({});
        const gfx::Vector3 push = gfx::rotate(walker.world.orientation, gfx::Vector3{.z = -KNOCK_PUSH_SPEED});
        for (std::uint32_t index = 0; index < walker.ragdoll->part_count(); ++index)
        {
            walker.ragdoll->body(index).apply_linear_impulse(push * walker.ragdoll->part_mass(index));
        }
        walker.phase_time = 0.0F;
        switch (mode)
        {
            case KnockMode::STAGGER:
                walker.phase = Phase::STAGGERING;
                walker.controller->set_mode(animation::RagdollMode::ACTIVE);
                walker.controller->set_balance(std::pow(BALANCE_PER_HIT, static_cast<float>(walker.hits)));
                ++staggers;
                break;
            case KnockMode::FALL:
                walker.phase = Phase::FALLEN;
                walker.controller->set_mode(animation::RagdollMode::PASSIVE);
                ++knock_overs;
                break;
            case KnockMode::DOWN:
                walker.phase = Phase::DOWN;
                walker.hits = std::max(walker.hits, HITS_TO_STAY_DOWN);
                walker.controller->set_mode(animation::RagdollMode::PASSIVE);
                ++knock_overs;
                ++downs;
                break;
        }
    }
}

void
Example::revive()
{
    // Every character's hits forgotten; those on the ground get up.
    for (Walker& walker : walkers)
    {
        walker.hits = 0;
        if (walker.phase == Phase::FALLEN || walker.phase == Phase::DOWN)
        {
            get_up(walker);
        }
    }
    ++revives;
}

void
Example::step_characters()
{
    if (walkers.empty())
    {
        return;
    }
    PROFILE_SCOPE("Open world: characters");
    const auto started = std::chrono::steady_clock::now();
    const asset_examples::WorldPlan& plan = content.plan;
    const float alley_half = 0.5F * (plan.alley_end.x - plan.alley_start.x) - 1.5F;
    // The walkers along their routes, their roots on the physics ground below (the drawn mesh's own height where the probe
    // finds nothing).
    for (Walker& walker : walkers)
    {
        walker.previous_world = walker.world;
        walker.phase_time += STEP_SECONDS;
        if (walker.phase == Phase::WALKING)
        {
            gfx::Vector3 next{};
            float walking_yaw = 0.0F;
            if (walker.route == Route::ALLEY)
            {
                if (std::abs(walker.along + walker.direction * 0.6F) > alley_half)
                {
                    walker.direction = -walker.direction;
                }
                walker.along += walker.direction * walker.speed * STEP_SECONDS;
                next = {.x = plan.village.x + walker.along, .z = plan.village.z + walker.lane};
                walking_yaw = walker.direction * 1.5707964F;
            }
            else
            {
                walker.angle += walker.direction * walker.speed / walker.radius * STEP_SECONDS;
                next = {.x = plan.plaza.x + walker.radius * std::cos(walker.angle), .z = plan.plaza.z + walker.radius * std::sin(walker.angle)};
                walking_yaw = -walker.angle + (walker.direction < 0.0F ? 3.1415927F : 0.0F);
            }
            // Facing the way it walks, turning toward it at TURN_SPEED (the shorter way round).
            const float turn = std::remainder(walking_yaw - walker.heading, 6.2831853F);
            walker.heading = walker.heading_known ? walker.heading + std::clamp(turn, -TURN_SPEED * STEP_SECONDS, TURN_SPEED * STEP_SECONDS) : walking_yaw;
            walker.heading_known = true;
            const float drawn = asset_examples::ground_height(next.x, next.z);
            next.y = probe_height(*ground, next.x, next.z, std::max(walker.world.position.y, drawn) + 1.0F).value_or(drawn);
            walker.world = {.position = next, .orientation = gfx::Quaternion::from_axis_angle({.y = 1.0F}, walker.heading)};
            walker.character.set_motion({.velocity = (walker.world.position - walker.previous_world.position) * (1.0F / STEP_SECONDS)});
        }
        walker.character.set_world_transform(walker.world);
        walker.character.set_override(animation::ExecutionChoice{.skinning = animation::SkinningPath::NONE});
    }

    // The animation: the adaptive layers' probes between steps, then the update.
    system.run_probes(adapt ? ground.get() : nullptr);
    const gfx::Vector3 eye = app.camera().position();
    static_cast<void>(system.update({.time = static_cast<double>(steps) * STEP_SECONDS, .delta_seconds = STEP_SECONDS, .frame = steps, .camera_position = eye,
                                     .projection_scale = 900.0F}));

    // The ragdolls: kinematic ones follow their animation (put at its pose at once where the walker was moved); active ones
    // are driven by their muscles.
    entries.clear();
    for (Walker& walker : walkers)
    {
        const std::span<const animation::SoaJointTransform> pose = walker.character.local_pose();
        if (walker.phase == Phase::WALKING || walker.phase == Phase::GETTING_UP)
        {
            if (walker.place_ragdoll)
            {
                walker.ragdoll->place(skeleton, pose, walker.world);
                walker.place_ragdoll = false;
            }
            else
            {
                walker.ragdoll->follow(skeleton, pose, walker.world, STEP_SECONDS);
            }
        }
        else if (walker.phase == Phase::STAGGERING)
        {
            // The animation it follows stands where its body is: the root assist keeps it upright as its balance allows and
            // never pulls it back to where it was hit.
            const gfx::Vector3 pelvis = walker.ragdoll->body(0).state().pose.position;
            const float drawn = asset_examples::ground_height(pelvis.x, pelvis.z);
            walker.world.position = {.x = pelvis.x,
                                     .y = probe_height(*ground, pelvis.x, pelvis.z, std::max(walker.world.position.y, drawn) + 1.0F).value_or(drawn),
                                     .z = pelvis.z};
            entries.push_back({.controller = walker.controller.get(), .previous_local = walker.previous_pose, .local = pose, .world = walker.world});
        }
    }
    ragdolls.before_step(entries, STEP_SECONDS);

    // Ragdolling characters: their shown pose blended toward the bodies'. A staggering one that lost its balance (its
    // controller found it fallen and went limp) has fallen; one that kept its feet walks on after the stagger; a fallen one at
    // rest gets up — where it lies — unless it was hit too often: then it stays down.
    for (Walker& walker : walkers)
    {
        const std::span<const animation::SoaJointTransform> pose = walker.character.local_pose();
        walker.blend.update(STEP_SECONDS);
        if (ragdolling(walker.phase))
        {
            std::ranges::copy(pose, walker.ragdoll_pose.begin());
            walker.ragdoll->read_pose(skeleton, walker.ragdoll_pose, walker.world);
            if (walker.phase == Phase::STAGGERING && walker.controller->report().fallen)
            {
                walker.phase = walker.hits >= HITS_TO_STAY_DOWN ? Phase::DOWN : Phase::FALLEN;
                walker.phase_time = 0.0F;
                ++falls;
                downs += walker.phase == Phase::DOWN ? 1U : 0U;
            }
            const bool at_rest = (walker.phase_time > 1.0F && walker.ragdoll->at_rest(0.15F, 0.3F)) || walker.phase_time > 2.0F * REST_SECONDS;
            if ((walker.phase == Phase::FALLEN && at_rest) || (walker.phase == Phase::STAGGERING && walker.phase_time > ACTIVE_SECONDS))
            {
                get_up(walker);
            }
        }
        else if (walker.phase == Phase::GETTING_UP && walker.blend.state() == animation::RagdollState::ANIMATION)
        {
            walker.phase = Phase::WALKING;
            walker.place_ragdoll = true; // the next step puts it back onto its route
            walker.character.set_parameter("speed"_parameter, std::min(1.0F, walker.speed / 1.4F));
            ++walker.got_up;
        }
        walker.blend.blend(skeleton, pose, walker.ragdoll_pose, walker.shown_pose);
        std::ranges::copy(pose, walker.previous_pose.begin());
    }

    // Hands on the alley's walls: a ray from the wall-side shoulder finds the wall, the hand's target a little ahead and below
    // the shoulder on it, two-bone IK of that arm, eased in and out.
    for (Walker& walker : walkers)
    {
        float goal = 0.0F;
        gfx::Vector3 target{};
        std::size_t arm = 0;
        if (hands && walker.route == Route::ALLEY && walker.phase == Phase::WALKING && asset_examples::ALLEY_HALF_WIDTH - std::abs(walker.lane) < HAND_REACH + 0.2F)
        {
            const gfx::Vector3 toward_wall{.z = walker.lane < 0.0F ? -1.0F : 1.0F};
            const gfx::Vector3 in_model = gfx::rotate(gfx::conjugate(walker.world.orientation), toward_wall);
            arm = in_model.x > 0.0F ? 0 : 1;
            const animation::JointIndex shoulder_joint = arm == 0 ? 7 : 11;
            const gfx::Vector3 shoulder = gfx::transform_point(walker.world, animation::model_transform(skeleton, walker.shown_pose, shoulder_joint).translation);
            const physics::QueryResult<physics::RayHit> hit = world->ray_cast(
                {.origin = shoulder, .direction = toward_wall}, HAND_REACH,
                {.filter = {.category = physics::ALL_LAYERS, .mask = ~(RAGDOLL_LAYER | BALL_LAYER)}, .engine = probe_engine});
            if (hit)
            {
                goal = 1.0F;
                const gfx::Vector3 forward = gfx::rotate(walker.world.orientation, gfx::Vector3{.z = 1.0F});
                target = hit->point - toward_wall * 0.04F + forward * 0.25F + gfx::Vector3{.y = -0.15F};
            }
        }
        const float weight = walker.hand_weight.update(goal, STEP_SECONDS);
        if (weight > 0.01F && goal > 0.0F)
        {
            const std::array targets{animation::EffectorTarget{.position = gfx::transform_point(gfx::inverse(walker.world), target)}};
            static_cast<void>(hand_solvers[arm].solve(skeleton, walker.shown_pose, targets, weight));
            hand_steps += weight > 0.5F ? 1U : 0U;
        }
    }

    // Every step's checks: finite poses; ankles of walking characters not under the physics ground (the script's runs).
    for (const Walker& walker : walkers)
    {
        const gfx::Vector3 pelvis = animation::model_transform(skeleton, walker.shown_pose, 0).translation;
        non_finite += std::isfinite(pelvis.x) && std::isfinite(pelvis.y) && std::isfinite(pelvis.z) ? 0U : 1U;
        if (app.options().script && walker.phase == Phase::WALKING && walker.phase_time > 1.0F && adapt)
        {
            for (const animation::JointIndex ankle : {animation::JointIndex{16}, animation::JointIndex{20}})
            {
                const gfx::Vector3 position = gfx::transform_point(walker.world, animation::model_transform(skeleton, walker.shown_pose, ankle).translation);
                const std::optional<float> height = probe_height(*ground, position.x, position.z, position.y + 0.6F);
                if (!height)
                {
                    continue;
                }
                const float depth = *height + 0.02F - position.y;
                below_ground += depth > BELOW_GROUND_DEPTH ? 1U : 0U;
                deepest = std::max(deepest, depth);
                ++ankles_checked;
            }
        }
    }
    animation_milliseconds = 0.9 * animation_milliseconds + 0.1 * std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
}

void
Example::advance_script()
{
    asset_examples::ScriptChecks& checks = app.checks();
    const asset_examples::WorldPlan& plan = content.plan;
    switch (phase)
    {
        case ScriptPhase::LOADING:
            if (!walkers.empty() && virtual_world.ready() && in_phase() > 30)
            {
                checks.check(true, std::format("the village loaded with its physics in {} frames: {} characters, {} cells with physics ({} colliders)", in_phase(),
                                               walkers.size(), physics_activator.statistics().cells, physics_activator.statistics().colliders));
                // Looking down the alley from its west end.
                app.aim(plan.village + gfx::Vector3{.y = 1.0F}, 22.0F, 1.2F, -0.35F);
                enter(ScriptPhase::WALK);
            }
            else if (in_phase() > 3600)
            {
                checks.check(false, "the village loaded with its physics within 3600 frames");
                enter(ScriptPhase::DONE);
            }
            break;
        case ScriptPhase::WALK:
            if (in_phase() == 300)
            {
                checks.check(ankles_checked > 0 && static_cast<double>(below_ground) <= 0.01 * static_cast<double>(ankles_checked),
                             std::format("feet stay on the ground: {} of {} ankles more than {:.0f} cm under it, the deepest {:.1f} cm", below_ground, ankles_checked,
                                         BELOW_GROUND_DEPTH * 100.0F, deepest * 100.0F));
                checks.check(hand_steps > 0, std::format("hands reached for the alley's walls ({} character steps with a hand on a wall)", hand_steps));
                enter(ScriptPhase::SHOOT);
            }
            break;
        case ScriptPhase::SHOOT:
        {
            const std::uint64_t frame = in_phase();
            constexpr std::uint32_t WANTED = 4;
            constexpr std::uint32_t MAXIMUM_SHOTS = 16;
            const bool enough = staggers >= WANTED && knock_overs >= WANTED;
            if (!enough && script_shots < MAXIMUM_SHOTS && frame >= 10 && (frame - 10) % shot_interval == 0)
            {
                // At a walking character's chest from about two and a half meters along the alley's axis (from the side, a ball
                // aimed at someone beside a wall started behind it), staggers and knock-overs in turn while both are wanted (a
                // ball meeting a wall or another character first arrives too slow to knock anyone: another shot follows).
                const bool active = staggers < WANTED && (knock_overs >= WANTED || script_shots % 2 == 0);
                shot_mode = active ? animation::RagdollMode::ACTIVE : animation::RagdollMode::PASSIVE;
                for (std::size_t offset = 0; offset < walkers.size(); ++offset)
                {
                    Walker& target = walkers[(script_shots * 5 + offset) % walkers.size()];
                    if (target.phase == Phase::WALKING)
                    {
                        const gfx::Vector3 chest = target.world.position + gfx::Vector3{.y = 1.35F};
                        const gfx::Vector3 origin = chest + gfx::Vector3{.x = 2.2F, .y = 0.9F, .z = 0.2F};
                        shoot(origin, gfx::normalized(chest - origin));
                        break;
                    }
                }
                ++script_shots;
                last_script_shot = frame;
            }
            if ((enough || script_shots == MAXIMUM_SHOTS) && frame == last_script_shot + 60)
            {
                checks.check(enough, std::format("balls knocked characters over: {} staggered (active ragdolls), {} knocked down (passive) in {} shots", staggers,
                                                 knock_overs, script_shots));
                enter(ScriptPhase::RECOVER);
            }
            break;
        }
        case ScriptPhase::RECOVER:
            if (walking() + in_phase_count(Phase::DOWN) == walkers.size() && in_phase() > 30)
            {
                std::uint32_t got_up = 0;
                for (const Walker& walker : walkers)
                {
                    got_up += walker.got_up;
                }
                checks.check(got_up + in_phase_count(Phase::DOWN) >= staggers + knock_overs,
                             std::format("every character hit fewer than {} times got up again ({} times, {} fell after losing their balance) in {} frames",
                                         HITS_TO_STAY_DOWN, got_up, falls, in_phase()));
                enter(ScriptPhase::TOPPLE);
            }
            else if (in_phase() > 1500)
            {
                checks.check(false, std::format("every character got up again within 1500 frames ({} of {} walking)", walking(), walkers.size()));
                enter(ScriptPhase::DONE);
            }
            break;
        case ScriptPhase::TOPPLE:
        {
            // One character on the plaza shot until it is down for good: the balls staggering it with less balance each
            // time, the third felling it; it lies on the ground and stays there.
            const std::uint64_t frame = in_phase();
            if (frame == 1)
            {
                shot_mode = animation::RagdollMode::ACTIVE;
                const auto plaza = std::ranges::find_if(walkers, [](const Walker& walker) { return walker.route == Route::PLAZA && walker.phase == Phase::WALKING; });
                topple_target = static_cast<std::size_t>((plaza != walkers.end() ? plaza : walkers.begin()) - walkers.begin());
                topple_shots = 0;
                down_frame = 0;
                app.aim(walkers[topple_target].world.position + gfx::Vector3{.y = 1.0F}, 9.0F, 0.8F, -0.3F);
                // Every debug view on meanwhile (their lines drawn under the validation layers); back as asked after.
                script_views = debug_views;
                debug_views = {.wireframe = true, .drawing_cells = true, .physics_cells = true, .colliders = true, .boxes = true, .contacts = true, .joints = true};
                debug_lines_most = 0;
                debug_lines_skipped = 0;
            }
            Walker& target = walkers[topple_target];
            if (target.phase != Phase::DOWN && target.hits < HITS_TO_STAY_DOWN && topple_shots < 12 && frame >= 30 && (frame - 30) % 50 == 0)
            {
                // At the chest of a standing character, at the pelvis of a falling one, from beside it and above.
                const gfx::Vector3 at = ragdolling(target.phase) ? target.ragdoll->body(0).state().pose.position + gfx::Vector3{.y = 0.1F}
                                                                 : target.world.position + gfx::Vector3{.y = 1.35F};
                const gfx::Vector3 origin = at + gfx::Vector3{.x = 2.0F, .y = 1.2F, .z = 0.3F};
                shoot(origin, gfx::normalized(at - origin));
                ++topple_shots;
            }
            if (target.phase == Phase::DOWN && down_frame == 0)
            {
                down_frame = frame;
            }
            if (down_frame != 0 && frame == down_frame + 300)
            {
                const gfx::Vector3 pelvis = target.ragdoll->body(0).state().pose.position;
                const float above = pelvis.y - asset_examples::ground_height(pelvis.x, pelvis.z);
                checks.check(target.phase == Phase::DOWN && target.hits >= HITS_TO_STAY_DOWN && above < 0.5F,
                             std::format("a character hit {} times by {} balls went down and stayed down for 5 s: its pelvis {:.2f} m above the ground "
                                         "({} staggered characters fell after losing their balance)",
                                         target.hits, topple_shots, above, falls));
                checks.check(debug_lines_most > 1000 && debug_lines_skipped == 0,
                             std::format("every debug view drew: at most {} lines a frame, {} past the frames' room", debug_lines_most, debug_lines_skipped));
                debug_views = script_views;
                revive();
                enter(ScriptPhase::REVIVE);
            }
            else if (down_frame == 0 && frame > 1500)
            {
                checks.check(false, std::format("a character went down for good within 1500 frames ({} hits, {} shots, {})", target.hits, topple_shots,
                                                std::to_underlying(target.phase)));
                enter(ScriptPhase::DONE);
            }
            break;
        }
        case ScriptPhase::REVIVE:
            if (walking() == walkers.size() && in_phase() > 30)
            {
                checks.check(true, std::format("revived, every character walks again in {} frames", in_phase()));
                // Far away: the camera's cells come and go, the village keeps its physics.
                virtual_world.fast_travel(far_point());
                enter(ScriptPhase::AWAY);
            }
            else if (in_phase() > 1500)
            {
                checks.check(false, std::format("revived, every character walks again within 1500 frames ({} of {} walking)", walking(), walkers.size()));
                enter(ScriptPhase::DONE);
            }
            break;
        case ScriptPhase::AWAY:
            if (in_phase() == 1)
            {
                const gfx::Vector3 far = far_point();
                app.place(gfx::Vector3{.x = far.x, .y = asset_examples::ground_height(far.x, far.z) + 40.0F, .z = far.z}, 1.5707964F, -0.3F);
            }
            if (in_phase() == 300)
            {
                const gfx::Vector3 far = far_point();
                checks.check(village_has_physics() && has_physics(far),
                             std::format("{:.0f} m away the village keeps its physics and the camera's cells have theirs ({} cells with physics)",
                                         gfx::length(far - gfx::Vector3{.x = plan.village.x, .z = plan.village.z}), physics_activator.statistics().cells));
                checks.check(walking() == walkers.size(), std::format("the characters kept walking out of sight ({} of {})", walking(), walkers.size()));
                virtual_world.fast_travel(plan.village);
                enter(ScriptPhase::BACK);
            }
            break;
        case ScriptPhase::BACK:
            if (in_phase() == 1)
            {
                app.aim(plan.village + gfx::Vector3{.y = 1.0F}, 34.0F, 0.5F, -0.42F);
            }
            if (in_phase() == 300)
            {
                checks.check(non_finite == 0, std::format("every pose stayed finite ({} not)", non_finite));
                const assets::PhysicsCellActivatorStatistics activated = physics_activator.statistics();
                checks.check(activated.missing_shapes == 0 && activated.destroyed > 0,
                             std::format("the cells' colliders came and went: {} created, {} destroyed, {} without a shape", activated.created, activated.destroyed,
                                         activated.missing_shapes));
                const assets::GeometryStreamingStatistics& geometry = virtual_world.geometry().statistics();
                checks.check(geometry.total_failures == 0 && virtual_world.manager().statistics().failed == 0,
                             std::format("nothing failed to load ({} page reads failed)", geometry.total_failures));
                enter(ScriptPhase::DONE);
            }
            break;
        case ScriptPhase::DONE:
            break;
    }
}

void
Example::interface(gfx::ui::UiFrame& ui)
{
    ui.set_next_window_position({.x = 12.0F, .y = 12.0F}, gfx::ui::UiCondition::ONCE);
    ui.set_next_window_background_alpha(0.85F);
    if (ui.begin_window("Open world", gfx::ui::UiWindowFlag::ALWAYS_AUTO_RESIZE))
    {
        const assets::WorldStreamer* streamer = virtual_world.streamer();
        if (streamer == nullptr)
        {
            ui.text("Loading the world...");
        }
        else
        {
            if (ui.collapsing_header("World", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                asset_examples::draw_cell_map(ui, virtual_world, app.camera().position(), app.camera().forward(), 168.0F);
                const asset_examples::VirtualWorldStatistics drawn = virtual_world.statistics();
                const asset_examples::TraversalCounts& counts = virtual_world.clusters().counts();
                ui.text("{} instances, {:.2f} M of {:.1f} M triangles", drawn.instances, static_cast<double>(counts.triangles) / 1.0e6,
                        static_cast<double>(drawn.full_triangles) / 1.0e6);
                ui.text("{} geometries; pages {:.1f} MiB, tiles {:.1f} MiB", drawn.geometries, mib(virtual_world.geometry().statistics().resident_bytes),
                        virtual_world.textures() != nullptr ? mib(virtual_world.textures()->statistics().resident_bytes) : 0.0);
            }
            if (ui.collapsing_header("Physics", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                const assets::PhysicsCellActivatorStatistics activated = physics_activator.statistics();
                ui.text("{}: a step {:.2f} ms (its own thread), solver {}", backend, step_milliseconds, solver_label);
                ui.text("{} cells within {:.0f} m: {} colliders", activated.cells, PHYSICS_LOAD_RADIUS, activated.colliders);
                ui.text("  ({} created, {} destroyed)", activated.created, activated.destroyed);
                ui.text("{} balls ({} removed off the physics)", balls.size(), balls_removed);
            }
            if (ui.collapsing_header("Characters", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                ui.text("{} characters: {} walking, {} staggering, {} fallen, {} down, {} getting up", walkers.size(), walking(),
                        in_phase_count(Phase::STAGGERING), in_phase_count(Phase::FALLEN), in_phase_count(Phase::DOWN), in_phase_count(Phase::GETTING_UP));
                ui.text("Animation {:.2f} ms a step", animation_milliseconds);
                ui.text("Shots: {} ({} staggers, {} knock-overs, {} falls, {} down for good)", shots, staggers, knock_overs, falls, downs);
                ui.text("A third hit fells a character for good.");
                if (ui.button("Revive everyone (R)"))
                {
                    revive();
                }
                ui.same_line();
                if (ui.button("Knock everyone over (K)"))
                {
                    knock_everyone(shot_mode == animation::RagdollMode::ACTIVE ? KnockMode::STAGGER : KnockMode::FALL);
                }
                ui.checkbox("Feet on the ground (IK)", adapt);
                ui.checkbox("Hands on the walls", hands);
                bool active = shot_mode == animation::RagdollMode::ACTIVE;
                if (ui.checkbox("Balls stagger (active ragdolls; M)", active))
                {
                    shot_mode = active ? animation::RagdollMode::ACTIVE : animation::RagdollMode::PASSIVE;
                }
            }
            if (ui.collapsing_header("Debug views"))
            {
                ui.combo("Surfaces", view, asset_examples::WORLD_VIEW_NAMES);
                ui.text("clusters, levels, pages: virtual geometry;");
                ui.text("texture levels, fallbacks: virtual texturing");
                if (virtual_world.clusters().has_wireframe())
                {
                    ui.checkbox("Triangles (wireframe)", debug_views.wireframe);
                }
                ui.checkbox("Streamed cells: drawing", debug_views.drawing_cells);
                ui.checkbox("Streamed cells: physics", debug_views.physics_cells);
                ui.text("  requested blue, loading cyan, loaded yellow,");
                ui.text("  active green, deactivating red");
                ui.checkbox("Colliders (cells' within 40 m)", debug_views.colliders);
                ui.checkbox("Collider boxes", debug_views.boxes);
                ui.checkbox("Contacts", debug_views.contacts);
                ui.checkbox("Ragdoll joints", debug_views.joints);
                const asset_examples::LineRendererStatistics drawn = lines.statistics();
                ui.text("{} lines{}", drawn.lines, drawn.skipped > 0 ? std::format(" ({} past the frame's room)", drawn.skipped) : std::string{});
                if (colliders_cut > 0)
                {
                    ui.text("{} farther colliders left out (room for {} lines)", colliders_cut, DEBUG_LINE_VERTICES / 2);
                }
            }
            if (ui.collapsing_header("View"))
            {
                ui.slider("Pixel error", pixel_error, 0.5F, 16.0F, "{:.1f}");
                if (ui.button("Back to the village"))
                {
                    virtual_world.fast_travel(content.plan.village);
                    app.aim(content.plan.village + gfx::Vector3{.y = 1.0F}, 34.0F, 0.5F, -0.42F);
                }
            }
            ui.text("Space shoots a ball where you look;");
            ui.text("right drag turns, middle pans, wheel zooms;");
            ui.text("F flies (W A S D, Q E).");
        }
    }
    ui.end_window();
}

void
Example::draw(gfx::RenderingCommands& commands,
              const ExampleFrame& frame)
{
    virtual_world.draw(commands, frame, static_cast<WorldView>(view), debug_views.wireframe);
    // The debug views' lines (made between steps), over the world.
    lines.begin(frame.gpu_frame, app.camera().view_projection());
    if (!debug_lines.vertices().empty())
    {
        line_vertices.resize(debug_lines.vertices().size());
        std::ranges::transform(debug_lines.vertices(), line_vertices.begin(), [](const physics::DebugLineVertex& vertex) {
            return asset_examples::LineVertex{.position = vertex.position, .color = vertex.color.packed()};
        });
        lines.draw(commands, line_vertices);
        debug_lines_most = std::max<std::uint64_t>(debug_lines_most, lines.statistics().lines);
        debug_lines_skipped += lines.statistics().skipped;
    }
    // What moves: the characters' bones and the balls, plain meshes from the props' scene.
    const assets::AssetManager& manager = virtual_world.manager();
    if (manager.state(prop_meshes[0]) != assets::AssetState::READY || manager.state(prop_meshes[1]) != assets::AssetState::READY)
    {
        return;
    }
    const assets::MeshAsset& cylinder = manager.get(prop_meshes[std::to_underlying(asset_examples::PropMesh::CYLINDER)]);
    const assets::MeshAsset& sphere = manager.get(prop_meshes[std::to_underlying(asset_examples::PropMesh::SPHERE)]);
    const std::array white{asset_examples::DrawnMaterial{}};
    // Every bone of every character and every ball: two instanced draws (a draw per bone was ~700 draws for 16 characters,
    // the frame's main cost under the validation layers).
    meshes.begin(frame.gpu_frame, app.camera().view_projection(), gfx::normalized(gfx::Vector3{.x = -0.45F, .y = 0.80F, .z = -0.40F}));
    cylinders.clear();
    spheres.clear();
    std::array<gfx::Vector3, 22> positions{};
    for (const Walker& walker : walkers)
    {
        const std::array<float, 3> shade = walker.phase == Phase::WALKING ? walker.color : std::array{0.75F, 0.30F, 0.08F};
        const std::array tint{shade[0], shade[1], shade[2], 1.0F};
        for (std::uint32_t joint = 0; joint < skeleton.joint_count(); ++joint)
        {
            positions[joint] = gfx::transform_point(walker.world, animation::model_transform(skeleton, walker.shown_pose, static_cast<animation::JointIndex>(joint)).translation);
        }
        for (std::uint32_t joint = 1; joint < skeleton.joint_count(); ++joint)
        {
            const gfx::Vector3 from = positions[skeleton.parents()[joint]];
            const gfx::Vector3 to = positions[joint];
            const gfx::Vector3 bone = to - from;
            const float length = gfx::length(bone);
            const float radius = BONE_RADII[joint];
            if (length > 1.0e-4F && joint != 6 && joint != 10)
            {
                cylinders.push_back({.pose = {.position = (from + to) * 0.5F, .orientation = from_up(bone * (1.0F / length))}, .scale = {radius, length, radius}, .tint = tint});
            }
            const float joint_radius = joint == 5 ? 0.13F : radius;
            spheres.push_back({.pose = {.position = to}, .scale = {joint_radius, joint_radius, joint_radius}, .tint = tint});
        }
        spheres.push_back({.pose = {.position = positions[0]}, .scale = {BONE_RADII[0], BONE_RADII[0], BONE_RADII[0]}, .tint = tint});
    }
    for (const Ball& ball : balls)
    {
        spheres.push_back({.pose = ball.body->state().pose, .scale = {BALL_RADIUS, BALL_RADIUS, BALL_RADIUS}, .tint = {0.9F, 0.9F, 0.85F, 1.0F}});
    }
    meshes.draw_instances(commands, cylinder, white, cylinders);
    meshes.draw_instances(commands, sphere, white, spheres);
}

/// --name <value> as a number within [low, high] (fallback when absent).
auto
number_option(std::vector<std::string>& extra,
              std::string_view name,
              std::uint32_t fallback,
              std::uint32_t low,
              std::uint32_t high) -> std::uint32_t
{
    if (const std::optional<std::string> text = asset_examples::take_option(extra, name))
    {
        std::uint32_t value = 0;
        const auto [end, error] = std::from_chars(text->data(), text->data() + text->size(), value);
        if (error != std::errc{} || end != text->data() + text->size() || value < low || value > high)
        {
            throw std::invalid_argument{std::format("{} takes a number from {} to {}", name, low, high)};
        }
        return value;
    }
    return fallback;
}

} // namespace

auto
main(int argc,
     char** argv) -> int
{
    try
    {
        const std::expected<asset_examples::ExampleOptions, std::string> options =
            asset_examples::parse_example_options(std::span{argv, static_cast<std::size_t>(argc)}, GFX_ASSET_EXAMPLE_CONTENT);
        if (!options)
        {
            std::println(std::cerr, "{}", options.error());
            return 2;
        }
        asset_examples::ExampleOptions parsed = *options;
        asset_examples::VirtualWorldSettings settings{.collision = true, .props = true, .regenerate = parsed.regenerate};
        settings.cells = number_option(parsed.extra, "--cells", 16, 4, 32);
        settings.detail = number_option(parsed.extra, "--detail", 7, 5, 9);
        settings.texture_size = number_option(parsed.extra, "--texture-size", 8192, 1024, 32768);
        const std::uint32_t characters = number_option(parsed.extra, "--characters", 24, 4, MAXIMUM_CHARACTERS);
        const std::uint32_t shot_interval = number_option(parsed.extra, "--shot-interval", 45, 2, 600);
        DebugViews views{};
        if (const std::optional<std::string> text = asset_examples::take_option(parsed.extra, "--views"))
        {
            const std::expected<DebugViews, std::string> chosen = parse_debug_views(*text);
            if (!chosen)
            {
                std::println(std::cerr, "{}", chosen.error());
                return 2;
            }
            views = *chosen;
        }
        std::size_t surfaces = 0;
        if (const std::optional<std::string> text = asset_examples::take_option(parsed.extra, "--surfaces"))
        {
            const auto found = std::ranges::find(SURFACE_NAMES, *text);
            if (found == SURFACE_NAMES.end())
            {
                std::println(std::cerr, "--surfaces takes shaded, clusters, levels, pages, texture-levels or texture-fallbacks");
                return 2;
            }
            surfaces = static_cast<std::size_t>(found - SURFACE_NAMES.begin());
        }
        const std::uint32_t knock_all = number_option(parsed.extra, "--knock-all", 0, 1, 10000000); // 0: not asked
        std::optional<std::array<std::uint32_t, 3>> solver_choice{};
        if (const std::optional<std::string> text = asset_examples::take_option(parsed.extra, "--solver"))
        {
            std::array<std::uint32_t, 3> values{};
            const char* cursor = text->data();
            const char* const end = text->data() + text->size();
            bool valid = true;
            for (std::size_t index = 0; index < values.size() && valid; ++index)
            {
                const auto [after, error] = std::from_chars(cursor, end, values[index]);
                valid = error == std::errc{} && values[index] >= 1 && values[index] <= 64 && (index == 2 ? after == end : after != end && *after == '/');
                cursor = after + 1;
            }
            if (!valid)
            {
                std::println(std::cerr, "--solver takes S/P/V: substeps, position iterations, velocity iterations a substep (1 to 64 each)");
                return 2;
            }
            solver_choice = values;
        }
        KnockMode knock_mode = KnockMode::STAGGER;
        if (const std::optional<std::string> text = asset_examples::take_option(parsed.extra, "--knock-mode"))
        {
            constexpr std::array<std::string_view, 3> KNOCK_MODE_NAMES{"stagger", "fall", "down"};
            const auto found = std::ranges::find(KNOCK_MODE_NAMES, *text);
            if (found == KNOCK_MODE_NAMES.end())
            {
                std::println(std::cerr, "--knock-mode takes stagger, fall or down");
                return 2;
            }
            knock_mode = static_cast<KnockMode>(found - KNOCK_MODE_NAMES.begin());
        }
        physics::GpuOptimization gpu_optimizations = physics::DEFAULT_GPU_OPTIMIZATIONS;
        if (const std::optional<std::string> text = asset_examples::take_option(parsed.extra, "--gpu-optimizations"))
        {
            const std::optional<physics::GpuOptimization> chosen = gfx::from_string<physics::GpuOptimization>(*text);
            if (!chosen)
            {
                std::println(std::cerr, "unknown GPU optimizations '{}' (GpuOptimization names joined by ' | ', or NONE)", *text);
                return 2;
            }
            gpu_optimizations = *chosen;
        }
        physics::PhysicsBackendKind backend = GFX_OPEN_WORLD_GPU_XPBD ? physics::PhysicsBackendKind::GPU_XPBD : physics::PhysicsBackendKind::BOX3D;
        if (const std::optional<std::string> name = asset_examples::take_option(parsed.extra, "--physics"))
        {
            const std::string upper = [&] {
                std::string text = *name;
                std::ranges::transform(text, text.begin(), [](char character) { return static_cast<char>(std::toupper(static_cast<unsigned char>(character))); });
                return text;
            }();
            const std::optional<physics::PhysicsBackendKind> chosen = gfx::from_string<physics::PhysicsBackendKind>(upper);
            if (!chosen || (*chosen == physics::PhysicsBackendKind::GPU_XPBD && !GFX_OPEN_WORLD_GPU_XPBD))
            {
                std::println(std::cerr, "--physics takes gpu_xpbd (when built), box3d or reference");
                return 2;
            }
            backend = *chosen;
        }
        if (backend != physics::PhysicsBackendKind::GPU_XPBD && !physics::physics_backend_availability(backend).available)
        {
            std::println(std::cerr, "skipped: the {} physics backend is unavailable: {}", backend, physics::physics_backend_availability(backend).reason);
            return 77;
        }
        if (!parsed.extra.empty())
        {
            std::println(std::cerr, "unknown argument '{}'", parsed.extra.front());
            return 2;
        }
        const std::filesystem::path root = parsed.content;
        gfx::ThreadJobScheduler cook_jobs{std::max(std::thread::hardware_concurrency(), 2U)};
        asset_examples::VirtualWorldContent content = asset_examples::prepare_virtual_world(root, settings, cook_jobs);

        asset_examples::ExampleApplication app{{.title = "gfx open world",
                                                .font = asset_examples::example_font,
                                                .font_size = 13.0F,
                                                .compute_queue = backend == physics::PhysicsBackendKind::GPU_XPBD,
                                                .orbit = {.distance = 34.0F, .maximum_distance = 2000.0F},
                                                .fly_speed = 12.0F,
                                                .keys = KEYS,
                                                .background = {0.50F, 0.60F, 0.72F, 1.0F}},
                                               std::move(parsed)};
        Example example{app, root, std::move(content), backend, gpu_optimizations, characters, shot_interval};
        example.debug_views = views;
        example.view = surfaces;
        {
            // The world's solver: --solver, else GPU_SOLVER_DEFAULT on the GPU backend, else the library's.
            physics::SolverDescription solver = example.world->description().solver;
            if (solver_choice)
            {
                solver.sub_steps = (*solver_choice)[0];
                solver.position_iterations = (*solver_choice)[1];
                solver.velocity_iterations = (*solver_choice)[2];
            }
            else if (backend == physics::PhysicsBackendKind::GPU_XPBD)
            {
                solver.sub_steps = GPU_SOLVER_DEFAULT[0];
                solver.position_iterations = GPU_SOLVER_DEFAULT[1];
                solver.velocity_iterations = GPU_SOLVER_DEFAULT[2];
            }
            example.world->set_solver_description(solver);
            example.solver_label = std::format("{}/{}/{}", solver.sub_steps, solver.position_iterations, solver.velocity_iterations);
        }
        if (knock_all > 0)
        {
            example.knock_all_frame = knock_all;
            example.knock_all_mode = knock_mode;
        }
        return app.run({.update = [&](const ExampleFrame& frame, gfx::ui::UiFrame& ui) { return example.update(frame, ui); },
                        .prepare = [&](gfx::GraphicsRecorder& recorder, const ExampleFrame& frame) {
                            example.virtual_world.prepare(recorder, frame, app.camera(), {.pixel_error = example.pixel_error});
                        },
                        .draw = [&](gfx::RenderingCommands& commands, const ExampleFrame& frame) { example.draw(commands, frame); },
                        .finish = [&](gfx::GraphicsRecorder& recorder, const ExampleFrame& frame) { example.virtual_world.finish(recorder, frame); },
                        .synchronize = [&](const ExampleFrame&, std::vector<gfx::TimelineSemaphoreWait>& waits, std::vector<gfx::TimelineSemaphoreSignal>&) {
                            example.virtual_world.synchronize(waits);
                        },
                        .summary = [&] {
                            example.print_physics_summary();
                            const double rate = app.options().frame_rate.value_or(0.0);
                            asset_examples::print_resolve_latency("geometry pages", example.virtual_world.geometry().statistics(), rate);
                            if (example.virtual_world.textures() != nullptr)
                            {
                                asset_examples::print_resolve_latency("texture tiles", example.virtual_world.textures()->statistics(), rate);
                            }
                        }});
    }
    catch (const asset_examples::ExampleSkipped& skipped)
    {
        std::println(std::cerr, "skipped: {}", skipped.what());
        return 77;
    }
    catch (const std::exception& error)
    {
        std::println(std::cerr, "error: {}", error.what());
        return 1;
    }
}
