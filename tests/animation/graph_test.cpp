// Animation graphs: definitions checked by the compiler (and every problem listed at run time), each node kind's weights and
// poses, state machines (crossfade, triggers consumed, ONCE states ending, any-state transitions), quintic inertialization
// (continuity at the switch, the target reached after the duration), sync groups, event filtering by weight, blended root
// motion and pose snapshots — on the humanoid skeleton of the test support with clips built in code.
#include <gtest/gtest.h>

import std;
import gfx.core.math;
import gfx.animation;
import gfx.tests.animation_support;

namespace
{

using namespace gfx;
using namespace gfx::animation;
using namespace gfx::animation::literals;

// A graph written in code, checked by the compiler.
constexpr AnimationGraphDefinition LOCOMOTION = make_animation_graph([](GraphBuilder& graph) {
    const GraphIndex speed = graph.float_parameter("speed");
    const GraphIndex jump = graph.trigger_parameter("jump");
    const GraphIndex aim = graph.float_parameter("aim");
    const GraphIndex upper = graph.mask("upper_body", {{.joint = "spine_01"}});
    const GraphIndex move = graph.blend_space_1d(speed, {{0.0F, graph.clip("idle")},
                                                         {1.5F, graph.clip("walk", {.sync_group = "feet"})},
                                                         {4.0F, graph.clip("run", {.sync_group = "feet"})}});
    const GraphIndex moving = graph.layers(move, {{.node = graph.clip("aim"), .parameter = aim, .mask = upper}});
    const std::array to_jump{when_triggered(jump)};
    const std::array to_move{when_state_ends()};
    return graph.state_machine("root", {{"move", moving}, {"jump", graph.clip("jump", {.loop = LoopMode::ONCE})}},
                               {{.from = "move", .to = "jump", .conditions = to_jump, .duration = 0.15F, .blend = TransitionBlend::INERTIALIZATION},
                                {.from = "jump", .to = "move", .conditions = to_move, .duration = 0.2F}});
});
static_assert(LOCOMOTION.node_count == 8);
static_assert(LOCOMOTION.parameter_count == 3);
static_assert(LOCOMOTION.state_count == 2 && LOCOMOTION.transition_count == 2);
static_assert(graph_problems(LOCOMOTION, std::span<GraphProblemRecord>{}) == 0);
static_assert(inertialize(-1.0F, 0.0F, 0.5F, 0.0F) == -1.0F);
static_assert(inertialize(-1.0F, 0.0F, 0.5F, 0.5F) == 0.0F);

/// A clip of the humanoid holding joint @p joint at translation @p translation (plus the rest pose elsewhere).
auto
holding_clip(const SkeletonView& skeleton,
             std::string_view name,
             JointIndex joint,
             Vector3 translation,
             float duration = 1.0F,
             std::span<const ClipEventDescription> events = {}) -> AnimationClip
{
    const std::array times{0.0F, duration};
    const std::array values{translation.x, translation.y, translation.z, translation.x, translation.y, translation.z};
    const std::array tracks{ClipTrackDescription{.target = TrackTarget::TRANSLATION, .target_index = joint, .times = times, .values = values}};
    return AnimationClip{skeleton, {.name = name, .duration = duration, .tracks = tracks, .events = events, .encoding = KeyEncoding::EXACT}};
}

/// A clip moving the pelvis from @p from to @p to over @p duration (root motion extracted as @p mode).
auto
moving_clip(const SkeletonView& skeleton,
            std::string_view name,
            Vector3 from,
            Vector3 to,
            float duration,
            RootMotionMode mode = RootMotionMode::NONE) -> AnimationClip
{
    const std::array times{0.0F, duration};
    const std::array values{from.x, from.y, from.z, to.x, to.y, to.z};
    const std::array tracks{ClipTrackDescription{.target = TrackTarget::TRANSLATION, .target_index = 0, .times = times, .values = values}};
    return AnimationClip{skeleton, {.name = name, .duration = duration, .tracks = tracks, .root_motion = mode, .encoding = KeyEncoding::EXACT}};
}

/// Joint @p joint of @p pose.
auto
joint_of(std::span<const SoaJointTransform> pose,
         JointIndex joint) -> JointTransform
{
    return pose_joint(pose, joint);
}

/// Clips bound to slots, kept alive with their bindings.
struct Bound
{
    std::vector<std::unique_ptr<AnimationClip>> clips{};
    std::vector<ClipBinding> bindings{};

    void add(std::string_view slot,
             AnimationClip clip)
    {
        clips.push_back(std::make_unique<AnimationClip>(std::move(clip)));
        bindings.push_back({.slot = ClipSlotName::from_name(slot), .clip = clips.back()->view()});
    }
};

TEST(AnimationGraphTest, ProblemsAreFoundByTheCompilerAndListedAtRunTime)
{
    // The compile-time graph above passes; a graph with four kinds of mistakes is refused with each named.
    const AnimationGraph locomotion{LOCOMOTION};
    EXPECT_EQ(locomotion.clip_slots().size(), 5U);
    EXPECT_EQ(locomotion.find_parameter("jump"_parameter), 1U);
    const AnimationGraphDefinition broken = build_animation_graph([](GraphBuilder& graph) {
        const GraphIndex speed = graph.float_parameter("speed");
        graph.float_parameter("speed");
        const GraphIndex jump = graph.trigger_parameter("jump");
        const GraphIndex blend = graph.blend(graph.clip("a"), graph.clip("b"), jump);
        const std::array never{when_greater(speed, 1.0F)};
        return graph.state_machine("root", {{"one", blend}, {"two", graph.clip("c")}, {"three", graph.clip("d")}},
                                   {{.from = "one", .to = "nowhere", .conditions = never}});
    });
    try
    {
        const AnimationGraph graph{broken};
        FAIL() << "the graph was accepted";
    }
    catch (const AnimationError& error)
    {
        const std::string message = error.what();
        EXPECT_NE(message.find("DUPLICATE_PARAMETER"), std::string::npos) << message;
        EXPECT_NE(message.find("PARAMETER_KIND_MISMATCH"), std::string::npos) << message;
        EXPECT_NE(message.find("UNKNOWN_STATE"), std::string::npos) << message;
        EXPECT_NE(message.find("state 'three'"), std::string::npos) << message << " (unreachable)";
    }
}

TEST(AnimationGraphTest, BlendsAndBlendSpacesWeighTheirInputs)
{
    const Skeleton skeleton = gfx::tests::humanoid();
    const AnimationGraphDefinition definition = build_animation_graph([](GraphBuilder& graph) {
        const GraphIndex x = graph.float_parameter("x");
        const GraphIndex y = graph.float_parameter("y");
        const GraphIndex line = graph.blend_space_1d(x, {{0.0F, graph.clip("a")}, {1.0F, graph.clip("b")}, {3.0F, graph.clip("c")}});
        const GraphIndex plane = graph.blend_space_2d(x, y, {{.x = 0.0F, .y = 0.0F, .node = graph.clip("d")}, {.x = 1.0F, .y = 0.0F, .node = graph.clip("e")},
                                                             {.x = 0.0F, .y = 1.0F, .node = graph.clip("f")}, {.x = 1.0F, .y = 1.0F, .node = graph.clip("g")}});
        return graph.blend(line, plane, graph.float_parameter("mix"));
    });
    const AnimationGraph graph{definition};
    Bound bound;
    const std::array<std::pair<std::string_view, float>, 7> clips{{{"a", 0.0F}, {"b", 1.0F}, {"c", 3.0F}, {"d", 10.0F}, {"e", 20.0F}, {"f", 30.0F}, {"g", 40.0F}}};
    for (const auto& [slot, x] : clips)
    {
        bound.add(slot, holding_clip(skeleton.view(), slot, 7, {.x = x}));
    }
    AnimationGraphInstance instance{graph, skeleton.view(), bound.bindings};
    const auto weight_of = [&](std::string_view slot) {
        for (GraphIndex node = 0; node < graph.definition().node_count; ++node)
        {
            if (graph.definition().nodes[node].kind == GraphNodeKind::CLIP && graph.definition().nodes[node].name == slot)
            {
                return instance.node_weight(node);
            }
        }
        return -1.0F;
    };

    // The line: x = 2 is halfway from b to c; clamped beyond the ends.
    instance.set_parameter("x"_parameter, 2.0F);
    instance.set_parameter("mix"_parameter, 0.0F);
    instance.update(0.0F, nullptr, 0, true);
    EXPECT_FLOAT_EQ(weight_of("b"), 0.5F);
    EXPECT_FLOAT_EQ(weight_of("c"), 0.5F);
    EXPECT_FLOAT_EQ(weight_of("a"), 0.0F);
    EXPECT_NEAR(joint_of(instance.pose(), 7).translation.x, 2.0F, 1.0e-5F);
    instance.set_parameter("x"_parameter, -5.0F);
    instance.update(0.0F, nullptr, 0, true);
    EXPECT_FLOAT_EQ(weight_of("a"), 1.0F);

    // The plane: a corner weighs 1 at its point, the four a quarter each at the center.
    instance.set_parameter("mix"_parameter, 1.0F);
    instance.set_parameter("x"_parameter, 1.0F);
    instance.set_parameter("y"_parameter, 1.0F);
    instance.update(0.0F, nullptr, 0, true);
    EXPECT_NEAR(weight_of("g"), 1.0F, 1.0e-6F);
    EXPECT_NEAR(joint_of(instance.pose(), 7).translation.x, 40.0F, 1.0e-4F);
    instance.set_parameter("x"_parameter, 0.5F);
    instance.set_parameter("y"_parameter, 0.5F);
    instance.update(0.0F, nullptr, 0, true);
    for (const std::string_view slot : {"d", "e", "f", "g"})
    {
        EXPECT_NEAR(weight_of(slot), 0.25F, 1.0e-6F) << slot;
    }
    EXPECT_NEAR(joint_of(instance.pose(), 7).translation.x, 25.0F, 1.0e-4F);
}

TEST(AnimationGraphTest, LayersOverrideTheirMaskedJointsAndAdditiveInputsAddDeltas)
{
    // Base: the left upper arm at x 1 and the left calf at z 1; layer (spine and below it, half weight): the arm at x 3, the
    // calf at z 5 (not masked); an additive input moving the head 0.25 along y.
    const Skeleton skeleton = gfx::tests::humanoid();
    const AnimationGraphDefinition definition = build_animation_graph([](GraphBuilder& graph) {
        const GraphIndex upper = graph.mask("upper", {{.joint = "spine_01"}});
        const GraphIndex layered = graph.layers(graph.clip("base"), {{.node = graph.clip("layer"), .weight = 0.5F, .mask = upper}});
        return graph.additive(layered, graph.clip("nod"), graph.float_parameter("nod", 1.0F));
    });
    const AnimationGraph graph{definition};
    Bound bound;
    const std::array base_times{0.0F, 1.0F};
    const std::array base_values{1.0F, 0.0F, 0.0F, 1.0F, 0.0F, 0.0F};
    const std::array calf_values{0.0F, -0.45F, 1.0F, 0.0F, -0.45F, 1.0F};
    const std::array base_tracks{ClipTrackDescription{.target = TrackTarget::TRANSLATION, .target_index = 7, .times = base_times, .values = base_values},
                                 ClipTrackDescription{.target = TrackTarget::TRANSLATION, .target_index = 15, .times = base_times, .values = calf_values}};
    bound.add("base", AnimationClip{skeleton.view(), {.name = "base", .duration = 1.0F, .tracks = base_tracks, .encoding = KeyEncoding::EXACT}});
    const std::array layer_values{3.0F, 0.0F, 0.0F, 3.0F, 0.0F, 0.0F};
    const std::array layer_calf{0.0F, -0.45F, 5.0F, 0.0F, -0.45F, 5.0F};
    const std::array layer_tracks{ClipTrackDescription{.target = TrackTarget::TRANSLATION, .target_index = 7, .times = base_times, .values = layer_values},
                                  ClipTrackDescription{.target = TrackTarget::TRANSLATION, .target_index = 15, .times = base_times, .values = layer_calf}};
    bound.add("layer", AnimationClip{skeleton.view(), {.name = "layer", .duration = 1.0F, .tracks = layer_tracks, .encoding = KeyEncoding::EXACT}});
    const AnimationClip nod_source = holding_clip(skeleton.view(), "nod", 5, {.y = 0.35F});
    bound.add("nod", make_additive_clip(nod_source, skeleton.view(), skeleton.view().rest_pose()));
    AnimationGraphInstance instance{graph, skeleton.view(), bound.bindings};
    instance.update(0.25F, nullptr, 0, true);
    EXPECT_NEAR(joint_of(instance.pose(), 7).translation.x, 2.0F, 1.0e-5F) << "halfway to the layer";
    EXPECT_NEAR(joint_of(instance.pose(), 15).translation.z, 1.0F, 1.0e-5F) << "outside the mask";
    EXPECT_NEAR(joint_of(instance.pose(), 5).translation.y, 0.35F, 1.0e-5F) << "rest 0.1 + delta 0.25";
    instance.set_parameter("nod"_parameter, 0.0F);
    instance.update(0.25F, nullptr, 0, true);
    EXPECT_NEAR(joint_of(instance.pose(), 5).translation.y, 0.1F, 1.0e-5F);
}

TEST(AnimationGraphTest, StateMachinesCrossfadeConsumeTriggersAndLeaveEndedStates)
{
    // idle → wave on a trigger (0.2 s linear crossfade); wave (ONCE, 0.5 s) → idle when it ends; any state → fall when
    // "falling" is true.
    const Skeleton skeleton = gfx::tests::humanoid();
    const AnimationGraphDefinition definition = build_animation_graph([](GraphBuilder& graph) {
        const GraphIndex wave = graph.trigger_parameter("wave");
        const GraphIndex falling = graph.boolean_parameter("falling");
        const std::array to_wave{when_triggered(wave)};
        const std::array to_idle{when_state_ends()};
        const std::array to_fall{when_true(falling)};
        return graph.state_machine("root", {{"idle", graph.clip("idle")}, {"wave", graph.clip("wave", {.loop = LoopMode::ONCE})}, {"fall", graph.clip("fall")}},
                                   {{.from = "idle", .to = "wave", .conditions = to_wave, .duration = 0.2F, .curve = BlendCurve::LINEAR},
                                    {.from = "wave", .to = "idle", .conditions = to_idle, .duration = 0.0F},
                                    {.to = "fall", .conditions = to_fall, .duration = 0.0F}});
    });
    const AnimationGraph graph{definition};
    const GraphIndex machine = graph.definition().root;
    Bound bound;
    bound.add("idle", holding_clip(skeleton.view(), "idle", 7, {.x = 0.0F}));
    bound.add("wave", holding_clip(skeleton.view(), "wave", 7, {.x = 1.0F}, 0.5F));
    bound.add("fall", holding_clip(skeleton.view(), "fall", 7, {.x = 9.0F}));
    AnimationGraphInstance instance{graph, skeleton.view(), bound.bindings};
    instance.update(0.1F, nullptr, 0, true);
    EXPECT_EQ(instance.current_state(machine), 0U);
    instance.fire("wave"_parameter);
    GraphUpdateResult result = instance.update(0.0F, nullptr, 0, true);
    EXPECT_EQ(result.transitions_started, 1U);
    EXPECT_EQ(instance.current_state(machine), 1U);
    EXPECT_EQ(instance.parameter(*graph.find_parameter("wave"_parameter)), 0.0F) << "consumed";
    instance.update(0.1F, nullptr, 0, true);
    EXPECT_TRUE(instance.in_transition(machine));
    EXPECT_NEAR(joint_of(instance.pose(), 7).translation.x, 0.5F, 1.0e-5F) << "halfway through the crossfade";
    instance.update(0.1F, nullptr, 0, true);
    EXPECT_FALSE(instance.in_transition(machine));
    EXPECT_NEAR(joint_of(instance.pose(), 7).translation.x, 1.0F, 1.0e-5F);
    instance.update(0.4F, nullptr, 0, true);
    instance.update(0.0F, nullptr, 0, true);
    EXPECT_EQ(instance.current_state(machine), 0U) << "the ONCE state ended";
    instance.set_parameter("falling"_parameter, 1.0F);
    instance.update(0.0F, nullptr, 0, true);
    EXPECT_EQ(instance.current_state(machine), 2U) << "from any state";
    instance.update(0.1F, nullptr, 0, true);
    EXPECT_EQ(instance.current_state(machine), 2U) << "any-state transitions do not restart their own target";
    EXPECT_NEAR(joint_of(instance.pose(), 7).translation.x, 9.0F, 1.0e-5F);
}

TEST(AnimationGraphTest, InertializationStartsFromTheLastPoseAndSettlesOnTheTarget)
{
    // The curve: the offset at 0, nothing after the duration, the start velocity kept, no overshoot.
    EXPECT_FLOAT_EQ(inertialize(2.0F, -1.0F, 1.0F, 0.0F), 2.0F);
    EXPECT_FLOAT_EQ(inertialize(2.0F, -1.0F, 1.0F, 1.0F), 0.0F);
    const float h = 1.0e-3F;
    EXPECT_NEAR((inertialize(2.0F, -1.0F, 1.0F, h) - 2.0F) / h, -1.0F, 0.02F);
    for (float time = 0.0F; time <= 1.0F; time += 0.01F)
    {
        EXPECT_GE(inertialize(2.0F, -1.0F, 1.0F, time), -1.0e-6F) << time;
    }

    // A pose moving along x at 1 m/s switches to a pose held at x = 0.6 (0.1 ahead): the first frame continues from the last
    // pose at its speed, the offset decays without turning back, the target is reached.
    const Skeleton skeleton = gfx::tests::humanoid();
    const AnimationGraphDefinition definition = build_animation_graph([](GraphBuilder& graph) {
        const GraphIndex go = graph.trigger_parameter("go");
        const std::array conditions{when_triggered(go)};
        return graph.state_machine("root", {{"moving", graph.clip("moving")}, {"held", graph.clip("held")}},
                                   {{.from = "moving", .to = "held", .conditions = conditions, .duration = 1.0F, .blend = TransitionBlend::INERTIALIZATION}});
    });
    const AnimationGraph graph{definition};
    Bound bound;
    bound.add("moving", moving_clip(skeleton.view(), "moving", {.y = 1.0F}, {.x = 10.0F, .y = 1.0F}, 10.0F));
    bound.add("held", moving_clip(skeleton.view(), "held", {.x = 0.6F, .y = 1.0F}, {.x = 0.6F, .y = 1.0F}, 1.0F));
    AnimationGraphInstance instance{graph, skeleton.view(), bound.bindings};
    const float step = 1.0F / 60.0F;
    for (int frame = 0; frame < 30; ++frame)
    {
        instance.update(step, nullptr, 0, true);
    }
    const float before = joint_of(instance.pose(), 0).translation.x;
    EXPECT_NEAR(before, 0.5F, 1.0e-4F);
    instance.fire("go"_parameter);
    instance.update(step, nullptr, 0, true);
    const float first = joint_of(instance.pose(), 0).translation.x;
    EXPECT_NEAR(first, before + step, 2.0e-3F) << "the motion goes on through the switch";
    float last = first;
    for (int frame = 1; frame < 59; ++frame)
    {
        instance.update(step, nullptr, 0, true);
        const float now = joint_of(instance.pose(), 0).translation.x;
        EXPECT_GE(now, last - 1.0e-5F) << frame << ": toward the target without turning back";
        EXPECT_LE(now, 0.6F + 1.0e-5F) << frame << ": no overshoot";
        last = now;
    }
    instance.update(step, nullptr, 0, true);
    EXPECT_NEAR(joint_of(instance.pose(), 0).translation.x, 0.6F, 1.0e-5F) << "settled after the duration";
}

TEST(AnimationGraphTest, SyncGroupsKeepFollowersInTheirLeadersPhase)
{
    // A 1 s walk and a 0.5 s run in a sync group: whichever weighs more leads, the other takes its phase.
    const Skeleton skeleton = gfx::tests::humanoid();
    const AnimationGraphDefinition definition = build_animation_graph([](GraphBuilder& graph) {
        return graph.blend(graph.clip("walk", {.sync_group = "feet"}), graph.clip("run", {.sync_group = "feet"}), graph.float_parameter("speed"));
    });
    const AnimationGraph graph{definition};
    Bound bound;
    bound.add("walk", holding_clip(skeleton.view(), "walk", 7, {.x = 1.0F}, 1.0F));
    bound.add("run", holding_clip(skeleton.view(), "run", 7, {.x = 2.0F}, 0.5F));
    AnimationGraphInstance instance{graph, skeleton.view(), bound.bindings};
    const GraphIndex walk = graph.definition().inputs[graph.definition().nodes[graph.definition().root].first_input].node;
    const GraphIndex run = graph.definition().inputs[graph.definition().nodes[graph.definition().root].first_input + 1].node;
    instance.set_parameter("speed"_parameter, 0.3F);
    instance.update(0.3F, nullptr, 0, true);
    EXPECT_NEAR(instance.clip_time(walk), 0.3F, 1.0e-6F) << "the walk leads";
    EXPECT_NEAR(instance.clip_time(run), 0.15F, 1.0e-6F) << "the run follows at the same phase";
    instance.set_parameter("speed"_parameter, 0.8F);
    instance.update(0.1F, nullptr, 0, true);
    EXPECT_NEAR(instance.clip_time(run), 0.25F, 1.0e-6F) << "the run leads now";
    EXPECT_NEAR(instance.clip_time(walk), 0.5F, 1.0e-6F);
}

TEST(AnimationGraphTest, EventsOfLightClipsAreFilteredAndRootMotionIsBlended)
{
    // Two clips with root motion (+x and +z at 1 m/s), the first with an event at 0.5 s; the threshold 0.5.
    const Skeleton skeleton = gfx::tests::humanoid();
    const AnimationGraphDefinition definition = build_animation_graph([](GraphBuilder& graph) {
        return graph.blend(graph.clip("east"), graph.clip("north"), graph.float_parameter("turn"));
    });
    const AnimationGraph graph{definition};
    Bound bound;
    AnimationClip east = moving_clip(skeleton.view(), "east", {.y = 1.0F}, {.x = 2.0F, .y = 1.0F}, 2.0F, RootMotionMode::TRANSLATION);
    const std::array events{ClipEventDescription{.time = 0.5F, .name = "step", .payload = 7}};
    const std::array times{0.0F, 2.0F};
    const std::array values{0.0F, 1.0F, 0.0F, 2.0F, 1.0F, 0.0F};
    const std::array tracks{ClipTrackDescription{.target = TrackTarget::TRANSLATION, .target_index = 0, .times = times, .values = values}};
    bound.add("east", AnimationClip{skeleton.view(), {.name = "east", .duration = 2.0F, .tracks = tracks, .events = events,
                                                      .root_motion = RootMotionMode::TRANSLATION, .encoding = KeyEncoding::EXACT}});
    bound.add("north", moving_clip(skeleton.view(), "north", {.y = 1.0F}, {.y = 1.0F, .z = 2.0F}, 2.0F, RootMotionMode::TRANSLATION));
    AnimationGraphInstance instance{graph, skeleton.view(), bound.bindings};
    AnimationEventQueue queue{8};
    instance.set_parameter("turn"_parameter, 0.7F);
    GraphUpdateResult result = instance.update(1.0F, &queue, 42, true);
    EXPECT_TRUE(queue.events().empty()) << "the east clip weighs 0.3";
    EXPECT_NEAR(result.root_motion.position.x, 0.3F, 1.0e-4F);
    EXPECT_NEAR(result.root_motion.position.z, 0.7F, 1.0e-4F);
    EXPECT_NEAR(joint_of(instance.pose(), 0).translation.x, 0.0F, 1.0e-5F) << "the motion is in the root track, not the pelvis";
    instance.set_parameter("turn"_parameter, 0.2F);
    instance.update(1.6F, &queue, 42, true);
    ASSERT_EQ(queue.events().size(), 1U) << "the event at 0.5 s of the next cycle";
    EXPECT_EQ(queue.events()[0].event, "step"_event);
    EXPECT_EQ(queue.events()[0].source, 42U);
    EXPECT_NEAR(queue.events()[0].weight, 0.8F, 1.0e-6F);
}

TEST(AnimationGraphTest, PoseSnapshotsPlayTheStoredPose)
{
    const Skeleton skeleton = gfx::tests::humanoid();
    const AnimationGraphDefinition definition = build_animation_graph([](GraphBuilder& graph) {
        return graph.blend(graph.pose_snapshot(), graph.clip("stand"), graph.float_parameter("recover"));
    });
    const AnimationGraph graph{definition};
    Bound bound;
    bound.add("stand", holding_clip(skeleton.view(), "stand", 0, {.y = 1.0F}));
    AnimationGraphInstance instance{graph, skeleton.view(), bound.bindings};
    std::vector<SoaJointTransform> lying(soa_group_count(skeleton.joint_count()));
    copy_rest_pose(skeleton.view(), lying);
    set_pose_joint(lying, 0, {.translation = {.y = 0.2F}});
    instance.store_pose_snapshot(lying);
    instance.update(0.1F, nullptr, 0, true);
    EXPECT_NEAR(joint_of(instance.pose(), 0).translation.y, 0.2F, 1.0e-6F);
    instance.set_parameter("recover"_parameter, 0.5F);
    instance.update(0.1F, nullptr, 0, true);
    EXPECT_NEAR(joint_of(instance.pose(), 0).translation.y, 0.6F, 1.0e-6F);
}

TEST(AnimationGraphTest, InstancesRefuseUnboundSlotsAndClipsOfOtherSkeletons)
{
    const Skeleton skeleton = gfx::tests::humanoid();
    const std::array other_joints{JointDescription{.name = "root"}};
    const Skeleton other{"other", other_joints};
    const AnimationGraph graph{build_animation_graph([](GraphBuilder& builder) { return builder.blend(builder.clip("a"), builder.clip("b"), builder.float_parameter("t")); })};
    Bound bound;
    bound.add("a", holding_clip(other.view(), "a", 0, {.x = 1.0F}));
    try
    {
        AnimationGraphInstance instance{graph, skeleton.view(), bound.bindings};
        FAIL() << "accepted";
    }
    catch (const AnimationError& error)
    {
        const std::string message = error.what();
        EXPECT_NE(message.find("slot 'b' is not bound"), std::string::npos) << message;
        EXPECT_NE(message.find("animates another skeleton"), std::string::npos) << message;
    }
}

} // namespace
