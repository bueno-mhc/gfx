// AnimationGraph (checks, owned names, precomputed slots, sync groups, pose-buffer needs, state clip lists) and
// AnimationGraphInstance (transitions, weights, clip times, root motion, events, pose evaluation, inertialization).
module gfx.animation.graph;

import std;
import gfx.core.math;
import gfx.core.types;
import gfx.animation.enums;
import gfx.animation.handles;
import gfx.animation.errors;
import gfx.animation.runtime;

namespace gfx::animation
{

namespace
{

/// What a problem means, for messages.
auto
explanation(GraphProblem problem) -> std::string_view
{
    switch (problem)
    {
        case GraphProblem::CAPACITY_EXCEEDED: return "more nodes, parameters, states, transitions, conditions, values or masks than a graph holds";
        case GraphProblem::MISSING_ROOT: return "the graph has no root node";
        case GraphProblem::MISSING_NAME: return "a parameter, clip slot, state, mask, mask joint or state machine has no name";
        case GraphProblem::DUPLICATE_PARAMETER: return "two parameters have the same name";
        case GraphProblem::DUPLICATE_STATE: return "two states of a state machine have the same name";
        case GraphProblem::DUPLICATE_MASK: return "two masks have the same name";
        case GraphProblem::UNKNOWN_NODE: return "a node refers to a node that does not exist";
        case GraphProblem::UNKNOWN_PARAMETER: return "a node or condition refers to a parameter that does not exist";
        case GraphProblem::UNKNOWN_STATE: return "a transition names a state its state machine lacks";
        case GraphProblem::UNKNOWN_MASK: return "a layer names a mask the graph lacks";
        case GraphProblem::PARAMETER_KIND_MISMATCH: return "a parameter is used as another kind";
        case GraphProblem::NODE_USED_TWICE: return "a node has two parents (graphs are trees)";
        case GraphProblem::UNUSED_NODE: return "a node is not under the root";
        case GraphProblem::WRONG_INPUT_COUNT: return "a node has a number of inputs its kind does not take";
        case GraphProblem::BLEND_SPACE_POSITIONS: return "blend-space positions are not increasing (1D) or two coincide (2D)";
        case GraphProblem::EMPTY_STATE_MACHINE: return "a state machine has no state";
        case GraphProblem::UNREACHABLE_STATE: return "no transition leads to a state";
        case GraphProblem::INVALID_VALUE: return "a duration, speed, weight or threshold is not finite or out of range";
        case GraphProblem::TOO_DEEP: return "nodes nest deeper than MAXIMUM_GRAPH_DEPTH";
        case GraphProblem::EMPTY_MASK: return "a mask names no joint";
    }
    return "unknown problem";
}

/// The rotation vector (axis × angle) of the unit quaternion @p rotation, the shorter way.
auto
rotation_vector(Quaternion rotation) noexcept -> Vector3
{
    if (rotation.w < 0.0F)
    {
        rotation = Quaternion{.x = -rotation.x, .y = -rotation.y, .z = -rotation.z, .w = -rotation.w};
    }
    const Vector3 axis{.x = rotation.x, .y = rotation.y, .z = rotation.z};
    const float sine_half = length(axis);
    if (sine_half < 1.0e-7F)
    {
        return axis * 2.0F;
    }
    return axis * (2.0F * std::atan2(sine_half, rotation.w) / sine_half);
}

/// The unit quaternion of the rotation vector @p vector.
auto
from_rotation_vector(Vector3 vector) noexcept -> Quaternion
{
    const float angle = length(vector);
    if (angle < 1.0e-7F)
    {
        return normalized(Quaternion{.x = vector.x * 0.5F, .y = vector.y * 0.5F, .z = vector.z * 0.5F, .w = 1.0F});
    }
    const Vector3 axis = vector * (std::sin(angle * 0.5F) / angle);
    return Quaternion{.x = axis.x, .y = axis.y, .z = axis.z, .w = std::cos(angle * 0.5F)};
}

/// @p offset decayed as inertialize() decays it, along its own direction (its velocity projected on it).
auto
inertialize_vector(Vector3 offset,
                   Vector3 velocity,
                   float duration,
                   float time) noexcept -> Vector3
{
    const float magnitude = length(offset);
    if (magnitude < 1.0e-9F)
    {
        return {};
    }
    const Vector3 direction = offset * (1.0F / magnitude);
    return direction * inertialize(magnitude, dot(velocity, direction), duration, time);
}

/// A crossfade's weight of the target at @p fraction.
auto
curve_weight(BlendCurve curve,
             float fraction) noexcept -> float
{
    const float t = std::clamp(fraction, 0.0F, 1.0F);
    return curve == BlendCurve::SMOOTH ? t * t * (3.0F - 2.0F * t) : t;
}

/// @p base made a fraction weight × mask of the way to @p layer, joint by joint (rotations the shorter way).
void
override_layer(std::uint32_t joint_count,
               std::span<SoaJointTransform> base,
               std::span<const SoaJointTransform> layer,
               float weight,
               const JointMask* mask) noexcept
{
    for (std::uint32_t joint = 0; joint < joint_count; ++joint)
    {
        const float fraction = weight * (mask != nullptr ? mask->weight(static_cast<JointIndex>(joint)) : 1.0F);
        if (fraction <= BLEND_WEIGHT_EPSILON)
        {
            continue;
        }
        const JointTransform from = pose_joint(base, static_cast<JointIndex>(joint));
        const JointTransform to = pose_joint(layer, static_cast<JointIndex>(joint));
        const float sign = dot(from.rotation, to.rotation) < 0.0F ? -1.0F : 1.0F;
        const Quaternion rotation{.x = from.rotation.x + (to.rotation.x * sign - from.rotation.x) * fraction,
                                  .y = from.rotation.y + (to.rotation.y * sign - from.rotation.y) * fraction,
                                  .z = from.rotation.z + (to.rotation.z * sign - from.rotation.z) * fraction,
                                  .w = from.rotation.w + (to.rotation.w * sign - from.rotation.w) * fraction};
        set_pose_joint(base, static_cast<JointIndex>(joint),
                       {.translation = from.translation + (to.translation - from.translation) * fraction,
                        .rotation = normalized(rotation),
                        .scale = from.scale + (to.scale - from.scale) * fraction});
    }
}

/// How far a CLIP node's playback has come: ONCE 0 to 1, LOOP cycles completed plus the fraction of the current one.
auto
progress(const ClipView& clip,
         LoopMode loop,
         float time,
         std::int32_t cycles,
         bool finished,
         float speed) noexcept -> float
{
    const float duration = clip.duration();
    float fraction = duration > 0.0F ? time / duration : 1.0F;
    if (speed < 0.0F)
    {
        fraction = 1.0F - fraction;
    }
    if (loop == LoopMode::ONCE)
    {
        return finished ? 1.0F : fraction;
    }
    return static_cast<float>(cycles) + fraction;
}

/// @p time advanced by @p seconds in a clip of @p duration played as @p loop says (the node's mode, not the clip's).
auto
advance_playback(LoopMode loop,
                 float duration,
                 float time,
                 float seconds) noexcept -> ClipTime
{
    if (duration <= 0.0F)
    {
        return {.finished = loop == LoopMode::ONCE};
    }
    const float moved = time + seconds;
    if (loop == LoopMode::ONCE)
    {
        return {.time = std::clamp(moved, 0.0F, duration), .finished = seconds >= 0.0F ? moved >= duration : moved <= 0.0F};
    }
    const float wraps = std::floor(moved / duration);
    float wrapped = moved - wraps * duration;
    if (!(wrapped >= 0.0F) || wrapped >= duration)
    {
        wrapped = 0.0F;
    }
    return {.time = wrapped, .wraps = static_cast<std::int32_t>(wraps)};
}

} // namespace

// ================================================================================================= AnimationGraph

AnimationGraph::AnimationGraph(const AnimationGraphDefinition& definition)
{
    // Checked first: every problem at once.
    std::vector<std::string> problems = describe_graph_problems(definition);
    if (!problems.empty())
    {
        throw AnimationError({.subsystem = AnimationSubsystem::GRAPH,
                              .operation = "AnimationGraph::AnimationGraph",
                              .problems = std::move(problems),
                              .suggestion = "fix the graph's description (make_animation_graph() finds these problems at compile time)"});
    }

    // A copy whose names point into this graph's storage.
    m_definition = std::make_unique<AnimationGraphDefinition>(definition);
    AnimationGraphDefinition& own = *m_definition;
    std::size_t characters = 0;
    const auto count_name = [&](std::string_view name) { characters += name.size(); };
    for (std::size_t index = 0; index < own.parameter_count; ++index) count_name(own.parameters[index].name);
    for (std::size_t index = 0; index < own.node_count; ++index)
    {
        count_name(own.nodes[index].name);
        count_name(own.nodes[index].sync_group);
    }
    for (std::size_t index = 0; index < own.state_count; ++index) count_name(own.states[index].name);
    for (std::size_t index = 0; index < own.mask_count; ++index) count_name(own.masks[index].name);
    for (std::size_t index = 0; index < own.mask_joint_count; ++index) count_name(own.mask_joints[index].joint);
    m_names.reserve(characters);
    const auto keep = [&](std::string_view& name) {
        const std::size_t at = m_names.size();
        m_names.insert(m_names.end(), name.begin(), name.end());
        name = std::string_view{m_names.data() + at, name.size()};
    };
    for (std::size_t index = 0; index < own.parameter_count; ++index) keep(own.parameters[index].name);
    for (std::size_t index = 0; index < own.node_count; ++index)
    {
        keep(own.nodes[index].name);
        keep(own.nodes[index].sync_group);
    }
    for (std::size_t index = 0; index < own.state_count; ++index) keep(own.states[index].name);
    for (std::size_t index = 0; index < own.mask_count; ++index) keep(own.masks[index].name);
    for (std::size_t index = 0; index < own.mask_joint_count; ++index) keep(own.mask_joints[index].joint);

    // Clip slots and sync groups, without repeats.
    m_node_slots.assign(own.node_count, 0);
    m_sync_groups.assign(own.node_count, NO_GRAPH_NODE);
    std::vector<std::string_view> groups;
    for (std::size_t index = 0; index < own.node_count; ++index)
    {
        const GraphNode& node = own.nodes[index];
        if (node.kind != GraphNodeKind::CLIP)
        {
            continue;
        }
        const ClipSlotName slot = ClipSlotName::from_name(node.name);
        const auto found = std::ranges::find(m_slots, slot);
        m_node_slots[index] = static_cast<std::uint32_t>(found - m_slots.begin());
        if (found == m_slots.end())
        {
            m_slots.push_back(slot);
        }
        if (!node.sync_group.empty())
        {
            const auto group = std::ranges::find(groups, node.sync_group);
            m_sync_groups[index] = static_cast<GraphIndex>(group - groups.begin());
            if (group == groups.end())
            {
                groups.push_back(node.sync_group);
            }
        }
    }
    m_sync_group_count = static_cast<std::uint32_t>(groups.size());

    // Subtrees (pre-order) and pose buffers: an input i of a node is evaluated i buffers above the node's output.
    m_subtree_ranges.assign(own.node_count, {0, 0});
    const auto children = [&](GraphIndex node_index, auto&& visit) {
        const GraphNode& node = own.nodes[node_index];
        for (std::size_t input = 0; input < node.input_count; ++input)
        {
            visit(own.inputs[node.first_input + input].node, input);
        }
        for (std::size_t state = 0; state < node.state_count; ++state)
        {
            visit(own.states[node.first_state + state].node, std::size_t{1});
        }
    };
    const auto collect = [&](auto&& self, GraphIndex node_index) -> void {
        m_subtree_nodes.push_back(node_index);
        children(node_index, [&](GraphIndex child, std::size_t) { self(self, child); });
    };
    for (GraphIndex index = 0; index < own.node_count; ++index)
    {
        const auto first = static_cast<std::uint32_t>(m_subtree_nodes.size());
        collect(collect, index);
        m_subtree_ranges[index] = {first, static_cast<std::uint32_t>(m_subtree_nodes.size()) - first};
    }
    const auto need = [&](auto&& self, GraphIndex node_index) -> std::uint32_t {
        std::uint32_t buffers = 1;
        children(node_index, [&](GraphIndex child, std::size_t offset) { buffers = std::max(buffers, static_cast<std::uint32_t>(offset) + self(self, child)); });
        return buffers;
    };
    m_pose_buffers = need(need, own.root);

    // The CLIP nodes under each state.
    m_state_clip_ranges.assign(own.state_count, {0, 0});
    for (std::size_t state = 0; state < own.state_count; ++state)
    {
        const auto first = static_cast<std::uint32_t>(m_state_clip_nodes.size());
        for (const GraphIndex node : subtree(own.states[state].node))
        {
            if (own.nodes[node].kind == GraphNodeKind::CLIP)
            {
                m_state_clip_nodes.push_back(node);
            }
        }
        m_state_clip_ranges[state] = {first, static_cast<std::uint32_t>(m_state_clip_nodes.size()) - first};
    }
}

auto
AnimationGraph::find_parameter(ParameterName name) const noexcept -> std::optional<GraphIndex>
{
    for (GraphIndex index = 0; index < m_definition->parameter_count; ++index)
    {
        if (ParameterName::from_name(m_definition->parameters[index].name) == name)
        {
            return index;
        }
    }
    return std::nullopt;
}

auto
describe_graph_problems(const AnimationGraphDefinition& definition) -> std::vector<std::string>
{
    std::array<GraphProblemRecord, 64> records{};
    const std::size_t count = graph_problems(definition, records);
    std::vector<std::string> problems;
    for (std::size_t index = 0; index < std::min(count, records.size()); ++index)
    {
        const GraphProblemRecord& record = records[index];
        std::string where;
        switch (record.problem)
        {
            case GraphProblem::DUPLICATE_PARAMETER:
                where = std::format("parameter '{}'", definition.parameters[record.item].name);
                break;
            case GraphProblem::DUPLICATE_STATE:
            case GraphProblem::UNREACHABLE_STATE:
                where = std::format("state '{}'", definition.states[record.item].name);
                break;
            case GraphProblem::DUPLICATE_MASK:
            case GraphProblem::EMPTY_MASK:
                where = std::format("mask '{}'", definition.masks[record.item].name);
                break;
            case GraphProblem::UNKNOWN_STATE:
                where = std::format("transition {}", record.item);
                break;
            default:
                where = record.item == NO_GRAPH_NODE ? std::string{"the graph"} : std::format("item {}", record.item);
                break;
        }
        problems.push_back(std::format("{}: {} ({})", where, explanation(record.problem), to_string(record.problem)));
    }
    if (count > records.size())
    {
        problems.push_back(std::format("and {} more problems", count - records.size()));
    }
    return problems;
}

// ================================================================================================= AnimationGraphInstance

auto
AnimationGraphInstance::rebind_clips(std::span<const ClipBinding> clips) -> bool
{
    // Every CLIP node's slot bound to a clip of this skeleton, or nothing changes.
    const AnimationGraphDefinition& definition = m_graph->definition();
    for (GraphIndex node = 0; node < definition.node_count; ++node)
    {
        if (definition.nodes[node].kind != GraphNodeKind::CLIP)
        {
            continue;
        }
        const ClipSlotName slot = m_graph->clip_slots()[m_graph->slot_of(node)];
        const auto found = std::ranges::find(clips, slot, &ClipBinding::slot);
        if (found == clips.end() || found->clip.skeleton_hash() != m_skeleton.hash() || found->clip.parts().joint_count != m_skeleton.joint_count())
        {
            return false;
        }
    }
    // The clips swapped, cursors laid out again from zero, times kept within the new durations.
    std::uint32_t cursors = 0;
    for (GraphIndex node = 0; node < definition.node_count; ++node)
    {
        if (definition.nodes[node].kind != GraphNodeKind::CLIP)
        {
            continue;
        }
        const ClipSlotName slot = m_graph->clip_slots()[m_graph->slot_of(node)];
        const ClipView clip = std::ranges::find(clips, slot, &ClipBinding::slot)->clip;
        ClipPlayback& playback = m_clips[node];
        playback.clip = clip;
        playback.first_cursor = cursors;
        playback.time = std::clamp(playback.time, 0.0F, clip.duration());
        playback.previous_time = playback.time;
        cursors += clip.track_count();
    }
    m_cursors.assign(cursors, 0);
    return true;
}

AnimationGraphInstance::AnimationGraphInstance(const AnimationGraph& graph,
                                               const SkeletonView& skeleton,
                                               std::span<const ClipBinding> clips)
    : m_graph{&graph}
    , m_skeleton{skeleton}
    , m_groups{soa_group_count(skeleton.joint_count())}
{
    const AnimationGraphDefinition& definition = graph.definition();
    std::vector<std::string> problems;

    // Clips per slot, each of this skeleton.
    m_clips.assign(definition.node_count, {});
    std::uint32_t cursors = 0;
    for (GraphIndex node = 0; node < definition.node_count; ++node)
    {
        if (definition.nodes[node].kind != GraphNodeKind::CLIP)
        {
            continue;
        }
        const ClipSlotName slot = graph.clip_slots()[graph.slot_of(node)];
        const auto found = std::ranges::find(clips, slot, &ClipBinding::slot);
        if (found == clips.end())
        {
            problems.push_back(std::format("clip slot '{}' is not bound", definition.nodes[node].name));
            continue;
        }
        if (found->clip.skeleton_hash() != skeleton.hash() || found->clip.parts().joint_count != skeleton.joint_count())
        {
            problems.push_back(std::format("clip '{}' bound to slot '{}' animates another skeleton than '{}'", found->clip.name(),
                                           definition.nodes[node].name, skeleton.name()));
            continue;
        }
        m_clips[node] = {.clip = found->clip, .first_cursor = cursors};
        cursors += found->clip.track_count();
    }
    m_cursors.assign(cursors, 0);

    // Masks for this skeleton: listed joints in order (later entries win), with their descendants when asked.
    for (std::size_t index = 0; index < definition.mask_count; ++index)
    {
        const GraphMask& mask = definition.masks[index];
        JointMask resolved = JointMask::uniform(skeleton.joint_count(), 0.0F);
        for (std::size_t entry = mask.first_joint; entry < std::size_t{mask.first_joint} + mask.joint_count; ++entry)
        {
            const GraphMaskJoint& joint = definition.mask_joints[entry];
            const std::optional<JointIndex> found = skeleton.find_joint(joint.joint);
            if (!found)
            {
                problems.push_back(std::format("mask '{}' names joint '{}', which skeleton '{}' lacks", mask.name, joint.joint, skeleton.name()));
                continue;
            }
            resolved.set_weight(*found, joint.weight);
            for (std::uint32_t other = *found + 1U; joint.include_descendants && other < skeleton.joint_count(); ++other)
            {
                for (JointIndex ancestor = skeleton.parents()[other]; ancestor != NO_PARENT_JOINT; ancestor = skeleton.parents()[ancestor])
                {
                    if (ancestor == *found)
                    {
                        resolved.set_weight(static_cast<JointIndex>(other), joint.weight);
                        break;
                    }
                }
            }
        }
        m_masks.push_back(resolved);
    }
    if (!problems.empty())
    {
        throw AnimationError({.subsystem = AnimationSubsystem::GRAPH,
                              .operation = "AnimationGraphInstance::AnimationGraphInstance",
                              .problems = std::move(problems),
                              .suggestion = "bind a clip of this skeleton to every slot the graph names, and name only joints the skeleton has"});
    }

    // Parameters, state machines (offsets and history per machine), pose buffers, scratch.
    m_parameters.resize(definition.parameter_count);
    for (std::size_t index = 0; index < definition.parameter_count; ++index)
    {
        m_parameters[index] = definition.parameters[index].default_value;
    }
    m_machine_slots.assign(definition.node_count, 0);
    for (GraphIndex node = 0; node < definition.node_count; ++node)
    {
        if (definition.nodes[node].kind == GraphNodeKind::STATE_MACHINE)
        {
            m_machine_slots[node] = static_cast<std::uint32_t>(m_machines.size());
            m_machines.push_back({.node = node,
                                  .first_offset = static_cast<std::uint32_t>(m_machines.size() * skeleton.joint_count()),
                                  .history = static_cast<std::uint32_t>(m_machines.size() * 2 * m_groups)});
        }
    }
    m_offsets.assign(m_machines.size() * skeleton.joint_count(), {});
    m_history.assign(m_machines.size() * 2 * m_groups, {});
    m_weights.assign(definition.node_count, 0.0F);
    m_poses.assign(std::size_t{graph.pose_buffers()} * m_groups, {});
    m_snapshot.assign(skeleton.rest_pose().begin(), skeleton.rest_pose().end());
    m_sync_phase.assign(graph.sync_group_count(), 0.0F);
    m_sync_leader_weight.assign(graph.sync_group_count(), 0.0F);
    m_sync_wraps.assign(graph.sync_group_count(), 0);
    m_scratch_nodes.resize(MAXIMUM_GRAPH_INPUTS);
    m_scratch_weights.resize(MAXIMUM_GRAPH_INPUTS);
    m_scratch_layers.resize(MAXIMUM_GRAPH_INPUTS);
    copy_rest_pose(skeleton, pose_buffer(0));
    reset_subtree(definition.root);
}

void
AnimationGraphInstance::set_parameter(GraphIndex parameter,
                                      float value) noexcept
{
    if (parameter < m_parameters.size())
    {
        m_parameters[parameter] = value;
    }
}

void
AnimationGraphInstance::set_parameter(ParameterName name,
                                      float value)
{
    const std::optional<GraphIndex> parameter = m_graph->find_parameter(name);
    if (!parameter || m_graph->definition().parameters[*parameter].kind == ParameterKind::TRIGGER)
    {
        throw AnimationError({.subsystem = AnimationSubsystem::GRAPH,
                              .operation = "AnimationGraphInstance::set_parameter",
                              .problems = {std::format("{} is {} of the graph", name, parameter ? "a trigger" : "not a parameter")},
                              .suggestion = "set the graph's FLOAT, INTEGER and BOOLEAN parameters; fire() its triggers"});
    }
    m_parameters[*parameter] = value;
}

void
AnimationGraphInstance::fire(GraphIndex parameter) noexcept
{
    if (parameter < m_parameters.size())
    {
        m_parameters[parameter] = 1.0F;
    }
}

void
AnimationGraphInstance::fire(ParameterName name)
{
    const std::optional<GraphIndex> parameter = m_graph->find_parameter(name);
    if (!parameter || m_graph->definition().parameters[*parameter].kind != ParameterKind::TRIGGER)
    {
        throw AnimationError({.subsystem = AnimationSubsystem::GRAPH,
                              .operation = "AnimationGraphInstance::fire",
                              .problems = {std::format("{} is {}", name, parameter ? "not a trigger" : "not a parameter of the graph")},
                              .suggestion = "fire the graph's TRIGGER parameters; set the others"});
    }
    m_parameters[*parameter] = 1.0F;
}

void
AnimationGraphInstance::store_pose_snapshot(std::span<const SoaJointTransform> pose) noexcept
{
    std::copy_n(pose.begin(), std::min<std::size_t>(pose.size(), m_snapshot.size()), m_snapshot.begin());
}

auto
AnimationGraphInstance::pose_buffer(std::uint32_t index) noexcept -> std::span<SoaJointTransform>
{
    return std::span{m_poses}.subspan(std::size_t{index} * m_groups, m_groups);
}

void
AnimationGraphInstance::reset_subtree(GraphIndex node) noexcept
{
    const AnimationGraphDefinition& definition = m_graph->definition();
    for (const GraphIndex index : m_graph->subtree(node))
    {
        const GraphNode& entry = definition.nodes[index];
        if (entry.kind == GraphNodeKind::CLIP)
        {
            ClipPlayback& clip = m_clips[index];
            clip.time = entry.speed < 0.0F ? clip.clip.duration() : 0.0F;
            clip.previous_time = clip.time;
            clip.wraps = 0;
            clip.cycles = 0;
            clip.finished = false;
            std::fill_n(m_cursors.begin() + clip.first_cursor, clip.clip.track_count(), 0U);
        }
        else if (entry.kind == GraphNodeKind::STATE_MACHINE)
        {
            MachineState& machine = m_machines[m_machine_slots[index]];
            machine.current = 0;
            machine.source = NO_GRAPH_NODE;
            machine.transition = NO_GRAPH_NODE;
            machine.transition_elapsed = 0.0F;
            machine.state_elapsed = 0.0F;
            machine.inertialization_pending = false;
            machine.has_history = false;
            machine.has_velocity_history = false;
        }
    }
}

auto
AnimationGraphInstance::conditions_hold(const MachineState& machine,
                                        const GraphTransition& transition) const noexcept -> bool
{
    const AnimationGraphDefinition& definition = m_graph->definition();
    for (std::size_t index = transition.first_condition; index < std::size_t{transition.first_condition} + transition.condition_count; ++index)
    {
        const GraphCondition& condition = definition.conditions[index];
        const float value = condition.parameter < m_parameters.size() ? m_parameters[condition.parameter] : 0.0F;
        bool holds = false;
        switch (condition.kind)
        {
            case ConditionKind::TRIGGERED:
            case ConditionKind::IS_TRUE:
                holds = value != 0.0F;
                break;
            case ConditionKind::IS_FALSE:
                holds = value == 0.0F;
                break;
            case ConditionKind::GREATER:
                holds = value > condition.value;
                break;
            case ConditionKind::LESS:
                holds = value < condition.value;
                break;
            case ConditionKind::EQUAL:
                holds = std::round(value) == condition.value;
                break;
            case ConditionKind::STATE_TIME:
                holds = machine.state_elapsed >= condition.value;
                break;
            case ConditionKind::STATE_ENDS:
            {
                // The heaviest clip of the state (its first when none weighed anything yet).
                const GraphNode& node = definition.nodes[machine.node];
                const std::span<const GraphIndex> state_clips = m_graph->state_clips(static_cast<GraphIndex>(node.first_state + machine.current));
                if (state_clips.empty())
                {
                    break;
                }
                GraphIndex heaviest = state_clips.front();
                for (const GraphIndex clip : state_clips)
                {
                    if (m_weights[clip] > m_weights[heaviest])
                    {
                        heaviest = clip;
                    }
                }
                const ClipPlayback& playback = m_clips[heaviest];
                holds = progress(playback.clip, definition.nodes[heaviest].loop, playback.time, playback.cycles, playback.finished,
                                 definition.nodes[heaviest].speed)
                        >= condition.value - 1.0e-6F;
                break;
            }
        }
        if (!holds)
        {
            return false;
        }
    }
    return true;
}

void
AnimationGraphInstance::update_machines(GraphIndex node_index,
                                        float seconds,
                                        GraphUpdateResult& result) noexcept
{
    const AnimationGraphDefinition& definition = m_graph->definition();
    const GraphNode& node = definition.nodes[node_index];
    if (node.kind != GraphNodeKind::STATE_MACHINE)
    {
        for (std::size_t input = 0; input < node.input_count; ++input)
        {
            update_machines(definition.inputs[node.first_input + input].node, seconds, result);
        }
        return;
    }
    MachineState& machine = m_machines[m_machine_slots[node_index]];

    // A transition in progress goes on, and ends after its duration.
    if (machine.transition != NO_GRAPH_NODE)
    {
        machine.transition_elapsed += seconds;
        if (machine.transition_elapsed >= definition.transitions[machine.transition].duration)
        {
            machine.transition = NO_GRAPH_NODE;
            machine.source = NO_GRAPH_NODE;
        }
    }

    // The first transition whose conditions hold starts (unless the current one may not be interrupted).
    const bool interruptible = machine.transition == NO_GRAPH_NODE || definition.transitions[machine.transition].interruptible;
    for (std::size_t index = 0; interruptible && index < node.transition_count; ++index)
    {
        const auto transition_index = static_cast<GraphIndex>(node.first_transition + index);
        const GraphTransition& transition = definition.transitions[transition_index];
        const bool from_here = transition.from == machine.current || (transition.from == NO_GRAPH_NODE && transition.to != machine.current);
        if (!from_here || !conditions_hold(machine, transition))
        {
            continue;
        }
        for (std::size_t condition = transition.first_condition; condition < std::size_t{transition.first_condition} + transition.condition_count; ++condition)
        {
            if (definition.conditions[condition].kind == ConditionKind::TRIGGERED)
            {
                m_parameters[definition.conditions[condition].parameter] = 0.0F;
            }
        }
        machine.source = machine.current;
        machine.current = transition.to;
        machine.transition = transition.duration > 0.0F ? transition_index : NO_GRAPH_NODE;
        machine.transition_elapsed = 0.0F;
        machine.state_elapsed = 0.0F;
        machine.inertialization_pending = transition.blend == TransitionBlend::INERTIALIZATION && transition.duration > 0.0F;
        reset_subtree(definition.states[node.first_state + machine.current].node);
        ++result.transitions_started;
        break;
    }
    machine.state_elapsed += seconds;

    // The states playing: the current one, and the source of a crossfade.
    update_machines(definition.states[node.first_state + machine.current].node, seconds, result);
    if (machine.transition != NO_GRAPH_NODE && definition.transitions[machine.transition].blend == TransitionBlend::CROSSFADE && machine.source != NO_GRAPH_NODE
        && machine.source != machine.current)
    {
        update_machines(definition.states[node.first_state + machine.source].node, seconds, result);
    }
}

void
AnimationGraphInstance::compute_weights(GraphIndex node_index,
                                        float weight) noexcept
{
    const AnimationGraphDefinition& definition = m_graph->definition();
    const GraphNode& node = definition.nodes[node_index];
    m_weights[node_index] = weight;
    const auto input = [&](std::size_t index) { return definition.inputs[node.first_input + index].node; };
    switch (node.kind)
    {
        case GraphNodeKind::CLIP:
        case GraphNodeKind::POSE_SNAPSHOT:
            break;
        case GraphNodeKind::BLEND:
        {
            const float t = std::clamp(m_parameters[node.parameter], 0.0F, 1.0F);
            compute_weights(input(0), weight * (1.0F - t));
            compute_weights(input(1), weight * t);
            break;
        }
        case GraphNodeKind::BLEND_SPACE_1D:
        {
            const float x = m_parameters[node.parameter];
            const std::span<const float> positions = std::span{definition.values}.subspan(node.first_value, node.input_count);
            std::size_t upper = 0;
            while (upper < positions.size() && positions[upper] <= x)
            {
                ++upper;
            }
            for (std::size_t index = 0; index < node.input_count; ++index)
            {
                float share = 0.0F;
                if (upper == 0)
                {
                    share = index == 0 ? 1.0F : 0.0F;
                }
                else if (upper == positions.size())
                {
                    share = index + 1 == positions.size() ? 1.0F : 0.0F;
                }
                else
                {
                    const float fraction = (x - positions[upper - 1]) / (positions[upper] - positions[upper - 1]);
                    share = index == upper - 1 ? 1.0F - fraction : index == upper ? fraction : 0.0F;
                }
                compute_weights(input(index), weight * share);
            }
            break;
        }
        case GraphNodeKind::BLEND_SPACE_2D:
        {
            // Gradient-band interpolation (Johansen 2009): each point's weight is the smallest of its bands toward the others.
            const float x = m_parameters[node.parameter];
            const float y = m_parameters[node.second_parameter];
            const auto point = [&](std::size_t index) {
                return Vector2{.x = definition.values[node.first_value + 2 * index], .y = definition.values[node.first_value + 2 * index + 1]};
            };
            float total = 0.0F;
            for (std::size_t index = 0; index < node.input_count; ++index)
            {
                float share = 1.0F;
                const Vector2 from = point(index);
                for (std::size_t other = 0; other < node.input_count; ++other)
                {
                    if (other == index)
                    {
                        continue;
                    }
                    const Vector2 to = point(other);
                    const float edge_x = to.x - from.x;
                    const float edge_y = to.y - from.y;
                    const float along = ((x - from.x) * edge_x + (y - from.y) * edge_y) / (edge_x * edge_x + edge_y * edge_y);
                    share = std::min(share, std::clamp(1.0F - along, 0.0F, 1.0F));
                }
                m_scratch_weights[index] = share;
                total += share;
            }
            for (std::size_t index = 0; index < node.input_count; ++index)
            {
                compute_weights(input(index), total > 0.0F ? weight * m_scratch_weights[index] / total : (index == 0 ? weight : 0.0F));
            }
            break;
        }
        case GraphNodeKind::LAYERS:
        {
            compute_weights(input(0), weight);
            for (std::size_t index = 1; index < node.input_count; ++index)
            {
                const GraphInput& layer = definition.inputs[node.first_input + index];
                const float layer_weight = layer.parameter != NO_GRAPH_NODE ? std::clamp(m_parameters[layer.parameter], 0.0F, 1.0F) : layer.weight;
                compute_weights(layer.node, weight * layer_weight);
            }
            break;
        }
        case GraphNodeKind::ADDITIVE:
            compute_weights(input(0), weight);
            compute_weights(input(1), weight * std::clamp(m_parameters[node.parameter], 0.0F, 1.0F));
            break;
        case GraphNodeKind::STATE_MACHINE:
        {
            const MachineState& machine = m_machines[m_machine_slots[node_index]];
            const GraphIndex current = definition.states[node.first_state + machine.current].node;
            if (machine.transition != NO_GRAPH_NODE && definition.transitions[machine.transition].blend == TransitionBlend::CROSSFADE
                && machine.source != NO_GRAPH_NODE && machine.source != machine.current)
            {
                const GraphTransition& transition = definition.transitions[machine.transition];
                const float target = curve_weight(transition.curve, machine.transition_elapsed / transition.duration);
                compute_weights(definition.states[node.first_state + machine.source].node, weight * (1.0F - target));
                compute_weights(current, weight * target);
            }
            else
            {
                compute_weights(current, weight);
            }
            break;
        }
    }
}

void
AnimationGraphInstance::advance_clips(float seconds) noexcept
{
    // Leaders (the heaviest clip of each sync group) and clips of no group advance by their speed; followers take their
    // leader's phase and wraps.
    const AnimationGraphDefinition& definition = m_graph->definition();
    std::ranges::fill(m_sync_leader_weight, 0.0F);
    std::array<GraphIndex, MAXIMUM_GRAPH_NODES> leaders{};
    std::ranges::fill(leaders, NO_GRAPH_NODE);
    for (GraphIndex node = 0; node < definition.node_count; ++node)
    {
        const GraphIndex group = m_graph->sync_group_of(node);
        if (definition.nodes[node].kind == GraphNodeKind::CLIP && group != NO_GRAPH_NODE && m_weights[node] > m_sync_leader_weight[group])
        {
            m_sync_leader_weight[group] = m_weights[node];
            leaders[group] = node;
        }
    }
    for (int pass = 0; pass < 2; ++pass)
    {
        for (GraphIndex node = 0; node < definition.node_count; ++node)
        {
            const GraphNode& entry = definition.nodes[node];
            if (entry.kind != GraphNodeKind::CLIP)
            {
                continue;
            }
            ClipPlayback& playback = m_clips[node];
            const GraphIndex group = m_graph->sync_group_of(node);
            const bool follower = group != NO_GRAPH_NODE && leaders[group] != node;
            if ((pass == 0) == follower)
            {
                continue;
            }
            playback.previous_time = playback.time;
            playback.wraps = 0;
            if (m_weights[node] <= BLEND_WEIGHT_EPSILON)
            {
                continue;
            }
            if (!follower)
            {
                const ClipTime advanced = advance_playback(entry.loop, playback.clip.duration(), playback.time, seconds * entry.speed);
                playback.time = advanced.time;
                playback.wraps = advanced.wraps;
                playback.finished = playback.finished || advanced.finished;
                if (group != NO_GRAPH_NODE)
                {
                    const float duration = playback.clip.duration();
                    m_sync_phase[group] = duration > 0.0F ? playback.time / duration : 0.0F;
                    m_sync_wraps[group] = advanced.wraps;
                }
            }
            else
            {
                playback.time = std::clamp(m_sync_phase[group], 0.0F, 1.0F) * playback.clip.duration();
                playback.wraps = m_sync_wraps[group];
                playback.finished = m_clips[leaders[group]].finished;
            }
            playback.cycles += playback.wraps < 0 ? -playback.wraps : playback.wraps;
        }
    }
}

auto
AnimationGraphInstance::update(float seconds,
                               AnimationEventQueue* events,
                               std::uint32_t source,
                               bool evaluate_pose) noexcept -> GraphUpdateResult
{
    GraphUpdateResult result = advance(seconds, events, source);

    // The pose (the histories start over here when programs kept them); without it, histories of inertialization go stale.
    if (!evaluate_pose || m_program_histories)
    {
        reset_histories();
    }
    m_program_histories = false;
    if (evaluate_pose)
    {
        evaluate(m_graph->definition().root, 0, result);
    }
    finish_update(seconds);
    return result;
}

auto
AnimationGraphInstance::update_for_program(float seconds,
                                           AnimationEventQueue* events,
                                           std::uint32_t source) noexcept -> GraphUpdateResult
{
    // No pose here; the histories the programs keep go on (none yet: they start over).
    GraphUpdateResult result = advance(seconds, events, source);
    if (!m_program_histories)
    {
        reset_histories();
    }
    finish_update(seconds);
    return result;
}

void
AnimationGraphInstance::program_accepted(const PoseProgram& program) noexcept
{
    // What evaluate_machine() records for each machine it evaluates.
    const AnimationGraphDefinition& definition = m_graph->definition();
    for (std::uint32_t index = 0; index < program.machine_count; ++index)
    {
        MachineState& machine = m_machines[program.machines[index]];
        if (machine.transition != NO_GRAPH_NODE && definition.transitions[machine.transition].blend == TransitionBlend::INERTIALIZATION)
        {
            machine.inertialization_pending = false;
        }
        machine.has_velocity_history = machine.has_history;
        machine.has_history = true;
    }
    m_program_histories = true;
}

void
AnimationGraphInstance::reset_histories() noexcept
{
    for (MachineState& machine : m_machines)
    {
        machine.has_history = false;
        machine.has_velocity_history = false;
    }
}

void
AnimationGraphInstance::finish_update(float seconds) noexcept
{
    // Triggers last only one update.
    const AnimationGraphDefinition& definition = m_graph->definition();
    for (std::size_t index = 0; index < definition.parameter_count; ++index)
    {
        if (definition.parameters[index].kind == ParameterKind::TRIGGER)
        {
            m_parameters[index] = 0.0F;
        }
    }
    m_last_seconds = seconds;
}

auto
AnimationGraphInstance::advance(float seconds,
                                AnimationEventQueue* events,
                                std::uint32_t source) noexcept -> GraphUpdateResult
{
    const AnimationGraphDefinition& definition = m_graph->definition();
    GraphUpdateResult result;
    m_evaluation_seconds = m_last_seconds;

    // Transitions, weights, clip times.
    update_machines(definition.root, seconds, result);
    std::ranges::fill(m_weights, 0.0F);
    compute_weights(definition.root, 1.0F);
    advance_clips(seconds);

    // Root motion blended by weight (additive clips left out), events of the clips weighing enough.
    Vector3 translation{};
    Quaternion rotation{.x = 0.0F, .y = 0.0F, .z = 0.0F, .w = 0.0F};
    float total = 0.0F;
    for (GraphIndex node = 0; node < definition.node_count; ++node)
    {
        const float weight = m_weights[node];
        if (definition.nodes[node].kind != GraphNodeKind::CLIP || weight <= BLEND_WEIGHT_EPSILON)
        {
            continue;
        }
        const ClipPlayback& playback = m_clips[node];
        if (!playback.clip.is_additive())
        {
            const Transform delta = root_motion_delta(playback.clip, playback.previous_time, playback.time, playback.wraps);
            translation = translation + delta.position * weight;
            const float sign = rotation.w * delta.orientation.w + rotation.x * delta.orientation.x + rotation.y * delta.orientation.y
                                       + rotation.z * delta.orientation.z < 0.0F ? -1.0F : 1.0F;
            rotation = Quaternion{.x = rotation.x + delta.orientation.x * weight * sign,
                                  .y = rotation.y + delta.orientation.y * weight * sign,
                                  .z = rotation.z + delta.orientation.z * weight * sign,
                                  .w = rotation.w + delta.orientation.w * weight * sign};
            total += weight;
        }
        if (events != nullptr && weight >= definition.event_weight_threshold)
        {
            collect_events(playback.clip, playback.previous_time, playback.time, playback.wraps, weight, source, *events);
        }
    }
    if (total > 0.0F)
    {
        result.root_motion = {.position = translation * (1.0F / total), .orientation = normalized(rotation)};
    }
    return result;
}

auto
AnimationGraphInstance::evaluate_pose() noexcept -> std::uint32_t
{
    if (m_program_histories)
    {
        reset_histories();
        m_program_histories = false;
    }
    GraphUpdateResult result{};
    evaluate(m_graph->definition().root, 0, result);
    return result.clips_sampled;
}

auto
AnimationGraphInstance::emit_program(PoseProgram& program) const noexcept -> bool
{
    program.command_count = 0;
    program.weight_count = 0;
    program.mask_count = 0;
    program.snapshot = {};
    program.registers = 0;
    program.machine_count = 0;
    return emit(m_graph->definition().root, 0, program);
}

auto
AnimationGraphInstance::emit(GraphIndex node_index,
                             std::uint32_t output,
                             PoseProgram& program) const noexcept -> bool
{
    // evaluate()'s recursion, each pose operation a command (the same registers: an input i of a blend in output + i, a layer
    // in output + 1).
    const AnimationGraphDefinition& definition = m_graph->definition();
    const GraphNode& node = definition.nodes[node_index];
    const float weight = m_weights[node_index];
    const auto command = [&](PoseCommand value) noexcept {
        if (program.command_count >= MAXIMUM_POSE_COMMANDS)
        {
            return false;
        }
        program.commands[program.command_count++] = value;
        return true;
    };
    const auto uses = [&](std::uint32_t registers) noexcept {
        program.registers = std::max(program.registers, registers);
        return registers <= MAXIMUM_POSE_REGISTERS;
    };
    const auto mask_operand = [&](GraphIndex mask) noexcept -> std::optional<std::uint16_t> {
        if (mask == NO_GRAPH_NODE)
        {
            return NO_POSE_MASK;
        }
        if (program.mask_count >= MAXIMUM_GRAPH_MASKS)
        {
            return std::nullopt;
        }
        program.masks[program.mask_count] = &m_masks[mask];
        return static_cast<std::uint16_t>(program.mask_count++);
    };
    // A BLEND of the registers @p registers by @p weights (in their order) into output.
    const auto blend = [&](std::span<const std::uint32_t> registers,
                           std::span<const float> weights) noexcept {
        if (program.weight_count + registers.size() > MAXIMUM_POSE_WEIGHTS)
        {
            return false;
        }
        const auto first = static_cast<std::uint16_t>(program.weight_count);
        for (std::size_t index = 0; index < registers.size(); ++index)
        {
            program.weights[program.weight_count] = weights[index];
            program.blend_registers[program.weight_count] = static_cast<std::uint8_t>(registers[index]);
            ++program.weight_count;
        }
        return command({.kind = PoseCommandKind::BLEND,
                        .output = static_cast<std::uint8_t>(output),
                        .input = static_cast<std::uint8_t>(registers.size()),
                        .operand = first});
    };
    if (!uses(output + 1))
    {
        return false;
    }
    switch (node.kind)
    {
        case GraphNodeKind::CLIP:
            return command({.kind = PoseCommandKind::SAMPLE,
                            .output = static_cast<std::uint8_t>(output),
                            .operand = static_cast<std::uint16_t>(m_graph->slot_of(node_index)),
                            .value = m_clips[node_index].time});
        case GraphNodeKind::POSE_SNAPSHOT:
            program.snapshot = m_snapshot;
            return command({.kind = PoseCommandKind::SNAPSHOT, .output = static_cast<std::uint8_t>(output)});
        case GraphNodeKind::BLEND:
        case GraphNodeKind::BLEND_SPACE_1D:
        case GraphNodeKind::BLEND_SPACE_2D:
        {
            // The inputs that weigh anything, as evaluate() picks them; each into output + its index, then averaged.
            std::array<GraphIndex, MAXIMUM_GRAPH_INPUTS> nodes{};
            std::array<float, MAXIMUM_GRAPH_INPUTS> weights{};
            std::size_t count = 0;
            for (std::size_t input = 0; input < node.input_count; ++input)
            {
                const GraphIndex child = definition.inputs[node.first_input + input].node;
                if (m_weights[child] > BLEND_WEIGHT_EPSILON)
                {
                    nodes[count] = child;
                    weights[count] = weight > 0.0F ? m_weights[child] / weight : 0.0F;
                    ++count;
                }
            }
            if (count == 0)
            {
                nodes[0] = definition.inputs[node.first_input].node;
                weights[0] = 1.0F;
                count = 1;
            }
            std::array<std::uint32_t, MAXIMUM_GRAPH_INPUTS> registers{};
            for (std::size_t index = 0; index < count; ++index)
            {
                registers[index] = output + static_cast<std::uint32_t>(index);
                if (!emit(nodes[index], registers[index], program))
                {
                    return false;
                }
            }
            return count < 2 || blend(std::span{registers}.first(count), std::span{weights}.first(count));
        }
        case GraphNodeKind::LAYERS:
        {
            if (!emit(definition.inputs[node.first_input].node, output, program))
            {
                return false;
            }
            for (std::size_t index = 1; index < node.input_count; ++index)
            {
                const GraphInput& layer = definition.inputs[node.first_input + index];
                const float layer_weight = layer.parameter != NO_GRAPH_NODE ? std::clamp(m_parameters[layer.parameter], 0.0F, 1.0F) : layer.weight;
                if (layer_weight <= BLEND_WEIGHT_EPSILON)
                {
                    continue;
                }
                const std::optional<std::uint16_t> mask = mask_operand(layer.mask);
                if (!mask || !emit(layer.node, output + 1, program)
                    || !command({.kind = layer.mode == LayerBlendMode::OVERRIDE ? PoseCommandKind::OVERRIDE : PoseCommandKind::ADDITIVE,
                                 .output = static_cast<std::uint8_t>(output),
                                 .input = static_cast<std::uint8_t>(output + 1),
                                 .operand = *mask,
                                 .value = layer_weight}))
                {
                    return false;
                }
            }
            return true;
        }
        case GraphNodeKind::ADDITIVE:
        {
            if (!emit(definition.inputs[node.first_input].node, output, program))
            {
                return false;
            }
            const float additive_weight = std::clamp(m_parameters[node.parameter], 0.0F, 1.0F);
            if (additive_weight <= BLEND_WEIGHT_EPSILON)
            {
                return true;
            }
            return emit(definition.inputs[node.first_input + 1].node, output + 1, program)
                   && command({.kind = PoseCommandKind::ADDITIVE,
                               .output = static_cast<std::uint8_t>(output),
                               .input = static_cast<std::uint8_t>(output + 1),
                               .operand = NO_POSE_MASK,
                               .value = additive_weight});
        }
        case GraphNodeKind::STATE_MACHINE:
        {
            // evaluate_machine(): the current state, then the transition (a crossfade, or the inertialization's offsets from
            // the machine's history), then the history shifted.
            const std::uint32_t slot = m_machine_slots[node_index];
            const MachineState& machine = m_machines[slot];
            if (!emit(definition.states[node.first_state + machine.current].node, output, program))
            {
                return false;
            }
            if (machine.transition != NO_GRAPH_NODE)
            {
                const GraphTransition& transition = definition.transitions[machine.transition];
                if (transition.blend == TransitionBlend::CROSSFADE && machine.source != NO_GRAPH_NODE && machine.source != machine.current)
                {
                    const float fade = curve_weight(transition.curve, machine.transition_elapsed / transition.duration);
                    if (fade < 1.0F - BLEND_WEIGHT_EPSILON)
                    {
                        // The source in output + 1, then both blended in evaluate_machine()'s order: the source first.
                        if (!emit(definition.states[node.first_state + machine.source].node, output + 1, program))
                        {
                            return false;
                        }
                        const std::array<std::uint32_t, 2> registers{output + 1, output};
                        const std::array<float, 2> weights{1.0F - fade, fade};
                        if (!blend(registers, weights))
                        {
                            return false;
                        }
                    }
                }
                else if (transition.blend == TransitionBlend::INERTIALIZATION)
                {
                    // Time and duration, the velocity rate and the flags (1: the offsets taken now, 2: from a history) as
                    // four weights.
                    if (program.weight_count + 4 > MAXIMUM_POSE_WEIGHTS)
                    {
                        return false;
                    }
                    const auto first = static_cast<std::uint16_t>(program.weight_count);
                    const float rate = machine.has_velocity_history && m_evaluation_seconds > 0.0F ? 1.0F / m_evaluation_seconds : 0.0F;
                    const float flags = (machine.inertialization_pending ? 1.0F : 0.0F) + (machine.has_history ? 2.0F : 0.0F);
                    for (const float value : {machine.transition_elapsed + m_evaluation_seconds, transition.duration, rate, flags})
                    {
                        program.weights[program.weight_count] = value;
                        program.blend_registers[program.weight_count] = 0;
                        ++program.weight_count;
                    }
                    if (!command({.kind = PoseCommandKind::INERTIALIZE,
                                  .output = static_cast<std::uint8_t>(output),
                                  .input = static_cast<std::uint8_t>(slot),
                                  .operand = first}))
                    {
                        return false;
                    }
                }
            }
            if (program.machine_count >= MAXIMUM_POSE_MACHINES)
            {
                return false;
            }
            program.machines[program.machine_count++] = static_cast<std::uint8_t>(slot);
            return command({.kind = PoseCommandKind::HISTORY, .output = static_cast<std::uint8_t>(output), .input = static_cast<std::uint8_t>(slot)});
        }
    }
    return false;
}

void
AnimationGraphInstance::blend_inputs(std::span<const GraphIndex> nodes,
                                     std::span<const float> weights,
                                     std::uint32_t output,
                                     GraphUpdateResult& result) noexcept
{
    // Each input in a buffer of its own above the output (the first in the output), then averaged by weight.
    for (std::size_t index = 0; index < nodes.size(); ++index)
    {
        evaluate(nodes[index], output + static_cast<std::uint32_t>(index), result);
    }
    if (nodes.size() < 2)
    {
        return;
    }
    for (std::size_t index = 0; index < nodes.size(); ++index)
    {
        m_scratch_layers[index] = {.pose = pose_buffer(output + static_cast<std::uint32_t>(index)), .weight = weights[index]};
    }
    blend_poses(m_skeleton, std::span{m_scratch_layers}.first(nodes.size()), pose_buffer(output));
}

void
AnimationGraphInstance::evaluate(GraphIndex node_index,
                                 std::uint32_t output,
                                 GraphUpdateResult& result) noexcept
{
    const AnimationGraphDefinition& definition = m_graph->definition();
    const GraphNode& node = definition.nodes[node_index];
    const float weight = m_weights[node_index];
    switch (node.kind)
    {
        case GraphNodeKind::CLIP:
        {
            ClipPlayback& playback = m_clips[node_index];
            sample_clip(playback.clip, m_skeleton, playback.time, std::span{m_cursors}.subspan(playback.first_cursor, playback.clip.track_count()),
                        pose_buffer(output));
            ++result.clips_sampled;
            break;
        }
        case GraphNodeKind::POSE_SNAPSHOT:
            std::ranges::copy(m_snapshot, pose_buffer(output).begin());
            break;
        case GraphNodeKind::BLEND:
        case GraphNodeKind::BLEND_SPACE_1D:
        case GraphNodeKind::BLEND_SPACE_2D:
        {
            // The inputs that weigh anything (their weights relative to this node's).
            std::size_t count = 0;
            for (std::size_t input = 0; input < node.input_count; ++input)
            {
                const GraphIndex child = definition.inputs[node.first_input + input].node;
                if (m_weights[child] > BLEND_WEIGHT_EPSILON)
                {
                    m_scratch_nodes[count] = child;
                    m_scratch_weights[count] = weight > 0.0F ? m_weights[child] / weight : 0.0F;
                    ++count;
                }
            }
            if (count == 0)
            {
                // Weightless (an evaluation forced from above): the first input.
                m_scratch_nodes[0] = definition.inputs[node.first_input].node;
                m_scratch_weights[0] = 1.0F;
                count = 1;
            }
            // The scratch arrays are reused by nested nodes: copy this node's choice to the stack frame first.
            std::array<GraphIndex, MAXIMUM_GRAPH_INPUTS> nodes{};
            std::array<float, MAXIMUM_GRAPH_INPUTS> weights{};
            std::copy_n(m_scratch_nodes.begin(), count, nodes.begin());
            std::copy_n(m_scratch_weights.begin(), count, weights.begin());
            blend_inputs(std::span{nodes}.first(count), std::span{weights}.first(count), output, result);
            break;
        }
        case GraphNodeKind::LAYERS:
        {
            evaluate(definition.inputs[node.first_input].node, output, result);
            for (std::size_t index = 1; index < node.input_count; ++index)
            {
                const GraphInput& layer = definition.inputs[node.first_input + index];
                const float layer_weight = layer.parameter != NO_GRAPH_NODE ? std::clamp(m_parameters[layer.parameter], 0.0F, 1.0F) : layer.weight;
                if (layer_weight <= BLEND_WEIGHT_EPSILON)
                {
                    continue;
                }
                evaluate(layer.node, output + 1, result);
                const JointMask* mask = layer.mask != NO_GRAPH_NODE ? &m_masks[layer.mask] : nullptr;
                if (layer.mode == LayerBlendMode::OVERRIDE)
                {
                    override_layer(m_skeleton.joint_count(), pose_buffer(output), pose_buffer(output + 1), layer_weight, mask);
                }
                else
                {
                    const std::array layers{BlendLayer{.pose = pose_buffer(output)},
                                            BlendLayer{.pose = pose_buffer(output + 1), .weight = layer_weight, .mask = mask, .mode = LayerBlendMode::ADDITIVE}};
                    blend_poses(m_skeleton, layers, pose_buffer(output));
                }
            }
            break;
        }
        case GraphNodeKind::ADDITIVE:
        {
            evaluate(definition.inputs[node.first_input].node, output, result);
            const float additive_weight = std::clamp(m_parameters[node.parameter], 0.0F, 1.0F);
            if (additive_weight > BLEND_WEIGHT_EPSILON)
            {
                evaluate(definition.inputs[node.first_input + 1].node, output + 1, result);
                const std::array layers{BlendLayer{.pose = pose_buffer(output)},
                                        BlendLayer{.pose = pose_buffer(output + 1), .weight = additive_weight, .mode = LayerBlendMode::ADDITIVE}};
                blend_poses(m_skeleton, layers, pose_buffer(output));
            }
            break;
        }
        case GraphNodeKind::STATE_MACHINE:
            evaluate_machine(node_index, output, result);
            break;
    }
}

void
AnimationGraphInstance::evaluate_machine(GraphIndex node_index,
                                         std::uint32_t output,
                                         GraphUpdateResult& result) noexcept
{
    const AnimationGraphDefinition& definition = m_graph->definition();
    const GraphNode& node = definition.nodes[node_index];
    MachineState& machine = m_machines[m_machine_slots[node_index]];
    const std::uint32_t joints = m_skeleton.joint_count();
    const std::span<SoaJointTransform> target = pose_buffer(output);
    const std::span<SoaJointTransform> last = std::span{m_history}.subspan(machine.history, m_groups);
    const std::span<SoaJointTransform> before_last = std::span{m_history}.subspan(machine.history + m_groups, m_groups);
    evaluate(definition.states[node.first_state + machine.current].node, output, result);

    if (machine.transition != NO_GRAPH_NODE)
    {
        const GraphTransition& transition = definition.transitions[machine.transition];
        if (transition.blend == TransitionBlend::CROSSFADE && machine.source != NO_GRAPH_NODE && machine.source != machine.current)
        {
            // Both states, blended by the curve.
            const float weight = curve_weight(transition.curve, machine.transition_elapsed / transition.duration);
            if (weight < 1.0F - BLEND_WEIGHT_EPSILON)
            {
                evaluate(definition.states[node.first_state + machine.source].node, output + 1, result);
                const std::array layers{BlendLayer{.pose = pose_buffer(output + 1), .weight = 1.0F - weight}, BlendLayer{.pose = target, .weight = weight}};
                blend_poses(m_skeleton, layers, target);
            }
        }
        else if (transition.blend == TransitionBlend::INERTIALIZATION)
        {
            const std::span<JointOffset> offsets = std::span{m_offsets}.subspan(machine.first_offset, joints);
            if (machine.inertialization_pending)
            {
                // The offset of the last pose shown from the new state's pose, and the velocity the last two showed.
                machine.inertialization_pending = false;
                const float rate = machine.has_velocity_history && m_evaluation_seconds > 0.0F ? 1.0F / m_evaluation_seconds : 0.0F;
                for (std::uint32_t joint = 0; joint < joints; ++joint)
                {
                    const auto index = static_cast<JointIndex>(joint);
                    if (!machine.has_history)
                    {
                        offsets[joint] = {};
                        continue;
                    }
                    const JointTransform from = pose_joint(last, index);
                    const JointTransform to = pose_joint(target, index);
                    const JointTransform earlier = pose_joint(before_last, index);
                    offsets[joint] = {.translation = from.translation - to.translation,
                                      .translation_velocity = (from.translation - earlier.translation) * rate,
                                      .rotation = rotation_vector(from.rotation * conjugate(to.rotation)),
                                      .rotation_velocity = rotation_vector(from.rotation * conjugate(earlier.rotation)) * rate,
                                      .scale = from.scale - to.scale,
                                      .scale_velocity = (from.scale - earlier.scale) * rate};
                }
            }
            // The offsets decayed to the time since the last pose shown.
            const float time = machine.transition_elapsed + m_evaluation_seconds;
            for (std::uint32_t joint = 0; joint < joints; ++joint)
            {
                const JointOffset& offset = offsets[joint];
                const auto index = static_cast<JointIndex>(joint);
                JointTransform pose = pose_joint(target, index);
                pose.translation = pose.translation + inertialize_vector(offset.translation, offset.translation_velocity, transition.duration, time);
                pose.rotation = normalized(from_rotation_vector(inertialize_vector(offset.rotation, offset.rotation_velocity, transition.duration, time)) * pose.rotation);
                pose.scale = pose.scale + inertialize_vector(offset.scale, offset.scale_velocity, transition.duration, time);
                set_pose_joint(target, index, pose);
            }
        }
    }

    // The machine's last two poses, for the next inertialization.
    std::ranges::copy(last, before_last.begin());
    std::ranges::copy(target, last.begin());
    machine.has_velocity_history = machine.has_history;
    machine.has_history = true;
}

} // namespace gfx::animation
