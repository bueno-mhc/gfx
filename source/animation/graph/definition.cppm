/// @file definition.cppm
/// @brief Animation graphs as data: an AnimationGraphDefinition holds parameters, nodes (clips, blends, blend spaces, layers,
///        additive inputs, state machines, pose snapshots), their inputs, blend-space coordinates, states, transitions,
///        conditions and masks in fixed arrays, so that a graph written in code is built and checked by the compiler:
/// @code
/// constexpr auto LOCOMOTION = make_animation_graph([](GraphBuilder& graph) {
///     const auto speed = graph.float_parameter("speed");
///     const auto jump = graph.trigger_parameter("jump");
///     const auto move = graph.blend_space_1d(speed, {{0.0F, graph.clip("idle")}, {1.5F, graph.clip("walk", {.sync_group = "feet"})},
///                                                    {4.0F, graph.clip("run", {.sync_group = "feet"})}});
///     const std::array to_jump{when_triggered(jump)};
///     const std::array to_move{when_state_ends()};
///     return graph.state_machine("root",
///                                {{"move", move}, {"jump", graph.clip("jump", {.loop = LoopMode::ONCE})}},
///                                {{.from = "move", .to = "jump", .conditions = to_jump, .duration = 0.15F,
///                                  .blend = TransitionBlend::INERTIALIZATION},
///                                 {.from = "jump", .to = "move", .conditions = to_move, .duration = 0.2F}});
/// });
/// @endcode
///        A problem (an unknown state, a parameter of the wrong kind, an unreachable state, a node used twice…) stops the
///        compilation with an error naming it ("call to non-'constexpr' function 'void
///        gfx::animation::animation_graph_error_a_transition_names_an_unknown_state()'"). Built at run time
///        (build_animation_graph()), the same checks list every problem when an AnimationGraph is made from it.
export module gfx.animation.graph:definition;

import std;
import gfx.animation.enums;

export namespace gfx::animation
{

/// @brief An index into a definition's arrays (NO_GRAPH_NODE: none).
using GraphIndex = std::uint16_t;

/// @brief A parameter the game writes before each update.
struct GraphParameter
{
    std::string_view name{};                 ///< Not empty, unique.
    ParameterKind kind = ParameterKind::FLOAT; ///< Its type.
    float default_value = 0.0F;              ///< Its value until written (booleans: non-zero is true).
};

/// @brief A node of the graph.
struct GraphNode
{
    GraphNodeKind kind = GraphNodeKind::CLIP;    ///< What it does.
    std::string_view name{};                     ///< CLIP: its clip slot; STATE_MACHINE: its name; others: unused.
    GraphIndex parameter = NO_GRAPH_NODE;        ///< BLEND, ADDITIVE: the weight; BLEND_SPACE_1D/2D: the x coordinate.
    GraphIndex second_parameter = NO_GRAPH_NODE; ///< BLEND_SPACE_2D: the y coordinate.
    GraphIndex first_input = 0;                  ///< Its inputs in GraphInput order (LAYERS: the base first).
    GraphIndex input_count = 0;                  ///< Inputs.
    GraphIndex first_value = 0;                  ///< BLEND_SPACE_1D: one coordinate per input; 2D: two (x, y).
    GraphIndex first_state = 0;                  ///< STATE_MACHINE: its states (the first is the initial one).
    GraphIndex state_count = 0;                  ///< States.
    GraphIndex first_transition = 0;             ///< STATE_MACHINE: its transitions.
    GraphIndex transition_count = 0;             ///< Transitions.
    LoopMode loop = LoopMode::LOOP;              ///< CLIP: played once or looping.
    float speed = 1.0F;                          ///< CLIP: playback rate (finite, may be negative or 0).
    std::string_view sync_group{};               ///< CLIP: clips of a group follow the phase of the heaviest one.
};

/// @brief An input of a node: a child, and for a LAYERS node's layers their weight (a parameter, else the constant), mask
///        and blend mode.
struct GraphInput
{
    GraphIndex node = NO_GRAPH_NODE;            ///< The input node.
    GraphIndex parameter = NO_GRAPH_NODE;       ///< LAYERS: a FLOAT parameter weighting the layer (else `weight`).
    GraphIndex mask = NO_GRAPH_NODE;            ///< LAYERS: the joints the layer affects (none: every joint).
    LayerBlendMode mode = LayerBlendMode::OVERRIDE; ///< LAYERS: replaces or adds.
    float weight = 1.0F;                        ///< LAYERS: the constant weight, in [0, 1].
};

/// @brief A state of a state machine: a name and the node it plays.
struct GraphState
{
    std::string_view name{};         ///< Not empty, unique in its machine.
    GraphIndex node = NO_GRAPH_NODE; ///< Its sub-graph.
};

/// @brief A condition of a transition.
struct GraphCondition
{
    ConditionKind kind = ConditionKind::TRIGGERED; ///< What it tests.
    GraphIndex parameter = NO_GRAPH_NODE;          ///< The parameter tested (none for STATE_ENDS and STATE_TIME).
    float value = 0.0F;                            ///< The comparison's value, the fraction of the state, or seconds.
};

/// @brief A transition between two states of a state machine.
struct GraphTransition
{
    GraphIndex from = NO_GRAPH_NODE;         ///< The source state (index in its machine), or NO_GRAPH_NODE: any state.
    GraphIndex to = 0;                       ///< The target state.
    GraphIndex first_condition = 0;          ///< Its conditions, all of which must hold (none: always).
    GraphIndex condition_count = 0;          ///< Conditions.
    float duration = 0.2F;                   ///< Seconds, at least 0.
    TransitionBlend blend = TransitionBlend::CROSSFADE; ///< Crossfade or inertialization.
    BlendCurve curve = BlendCurve::SMOOTH;   ///< A crossfade's weight curve.
    bool interruptible = true;               ///< Another transition from the target may start before it ends.
};

/// @brief A mask: joints by name with their weights.
struct GraphMask
{
    std::string_view name{};     ///< Not empty, unique.
    GraphIndex first_joint = 0;  ///< Its joints in GraphMaskJoint order.
    GraphIndex joint_count = 0;  ///< Joints named.
};

/// @brief A joint of a mask.
struct GraphMaskJoint
{
    std::string_view joint{};        ///< The joint's name (resolved against each character's skeleton).
    float weight = 1.0F;             ///< In [0, 1].
    bool include_descendants = true; ///< Its descendants get the weight too (unless a mask joint below names them).
};

/// @brief A problem of a definition: what, and the node, parameter, state, transition or mask concerned.
struct GraphProblemRecord
{
    GraphProblem problem = GraphProblem::MISSING_ROOT; ///< What is wrong.
    GraphIndex item = NO_GRAPH_NODE;                   ///< The index concerned (in the array the problem names).
};

/// @brief A whole graph in fixed arrays (usable in constant expressions; names are string views of the caller's strings:
///        literals for graphs written in code — an AnimationGraph copies them).
struct AnimationGraphDefinition
{
    std::array<GraphParameter, MAXIMUM_GRAPH_PARAMETERS> parameters{};  ///< Its parameters.
    std::uint32_t parameter_count = 0;                                    ///< Used entries.
    std::array<GraphNode, MAXIMUM_GRAPH_NODES> nodes{};                   ///< Its nodes.
    std::uint32_t node_count = 0;                                         ///< Used entries.
    std::array<GraphInput, MAXIMUM_GRAPH_INPUTS> inputs{};                ///< The nodes' inputs.
    std::uint32_t input_count = 0;                                        ///< Used entries.
    std::array<float, MAXIMUM_GRAPH_VALUES> values{};                     ///< Blend-space coordinates.
    std::uint32_t value_count = 0;                                        ///< Used entries.
    std::array<GraphState, MAXIMUM_GRAPH_STATES> states{};                ///< States of every machine.
    std::uint32_t state_count = 0;                                        ///< Used entries.
    std::array<GraphTransition, MAXIMUM_GRAPH_TRANSITIONS> transitions{}; ///< Transitions of every machine.
    std::uint32_t transition_count = 0;                                   ///< Used entries.
    std::array<GraphCondition, MAXIMUM_GRAPH_CONDITIONS> conditions{};    ///< Conditions of every transition.
    std::uint32_t condition_count = 0;                                    ///< Used entries.
    std::array<GraphMask, MAXIMUM_GRAPH_MASKS> masks{};                   ///< Masks.
    std::uint32_t mask_count = 0;                                         ///< Used entries.
    std::array<GraphMaskJoint, MAXIMUM_GRAPH_MASK_JOINTS> mask_joints{};  ///< The masks' joints.
    std::uint32_t mask_joint_count = 0;                                   ///< Used entries.
    GraphIndex root = NO_GRAPH_NODE;                                      ///< The node evaluated.
    float event_weight_threshold = DEFAULT_EVENT_WEIGHT_THRESHOLD;        ///< Events of lighter clips are not reported.
    std::optional<GraphProblemRecord> builder_problem{};                  ///< What the builder could not record, if anything.
};

// ================================================================================================= Building

/// @brief Options of a clip node.
struct ClipNodeOptions
{
    LoopMode loop = LoopMode::LOOP; ///< Played once or looping.
    float speed = 1.0F;             ///< Playback rate.
    std::string_view sync_group{};  ///< The sync group it joins (empty: none).
};

/// @brief A point of a 1D blend space.
struct BlendSpacePoint1D
{
    float position = 0.0F;           ///< Where the input sits on the line (increasing from point to point).
    GraphIndex node = NO_GRAPH_NODE; ///< The input.
};

/// @brief A point of a 2D blend space.
struct BlendSpacePoint2D
{
    float x = 0.0F;                  ///< Where the input sits.
    float y = 0.0F;                  ///< Where the input sits.
    GraphIndex node = NO_GRAPH_NODE; ///< The input.
};

/// @brief A layer of a LAYERS node.
struct GraphLayerDescription
{
    GraphIndex node = NO_GRAPH_NODE;                ///< The layer's input.
    GraphIndex parameter = NO_GRAPH_NODE;           ///< Its weight parameter (none: `weight`).
    float weight = 1.0F;                            ///< Its constant weight.
    GraphIndex mask = NO_GRAPH_NODE;                ///< Its mask (none: every joint).
    LayerBlendMode mode = LayerBlendMode::OVERRIDE; ///< Replaces or adds.
};

/// @brief A state as given to state_machine().
struct GraphStateDescription
{
    std::string_view name{};         ///< Not empty, unique in the machine.
    GraphIndex node = NO_GRAPH_NODE; ///< Its sub-graph.
};

/// @brief A transition as given to state_machine(): states by name.
struct GraphTransitionDescription
{
    std::string_view from{};                         ///< The source state (empty: any state).
    std::string_view to{};                           ///< The target state.
    std::span<const GraphCondition> conditions{};    ///< All must hold (none: always).
    float duration = 0.2F;                           ///< Seconds.
    TransitionBlend blend = TransitionBlend::CROSSFADE; ///< Crossfade or inertialization.
    BlendCurve curve = BlendCurve::SMOOTH;           ///< A crossfade's weight curve.
    bool interruptible = true;                       ///< Another transition may start before it ends.
};

/// @brief A condition: @p trigger was fired.
[[nodiscard]] constexpr auto
when_triggered(GraphIndex trigger) noexcept -> GraphCondition
{
    return {.kind = ConditionKind::TRIGGERED, .parameter = trigger};
}

/// @brief A condition: @p parameter (FLOAT or INTEGER) > @p value.
[[nodiscard]] constexpr auto
when_greater(GraphIndex parameter,
             float value) noexcept -> GraphCondition
{
    return {.kind = ConditionKind::GREATER, .parameter = parameter, .value = value};
}

/// @brief A condition: @p parameter (FLOAT or INTEGER) < @p value.
[[nodiscard]] constexpr auto
when_less(GraphIndex parameter,
          float value) noexcept -> GraphCondition
{
    return {.kind = ConditionKind::LESS, .parameter = parameter, .value = value};
}

/// @brief A condition: @p parameter (INTEGER) = @p value.
[[nodiscard]] constexpr auto
when_equal(GraphIndex parameter,
           std::int32_t value) noexcept -> GraphCondition
{
    return {.kind = ConditionKind::EQUAL, .parameter = parameter, .value = static_cast<float>(value)};
}

/// @brief A condition: @p parameter (BOOLEAN) is true.
[[nodiscard]] constexpr auto
when_true(GraphIndex parameter) noexcept -> GraphCondition
{
    return {.kind = ConditionKind::IS_TRUE, .parameter = parameter};
}

/// @brief A condition: @p parameter (BOOLEAN) is false.
[[nodiscard]] constexpr auto
when_false(GraphIndex parameter) noexcept -> GraphCondition
{
    return {.kind = ConditionKind::IS_FALSE, .parameter = parameter};
}

/// @brief A condition: the source state's clips reached @p fraction of their duration (1: their end).
[[nodiscard]] constexpr auto
when_state_ends(float fraction = 1.0F) noexcept -> GraphCondition
{
    return {.kind = ConditionKind::STATE_ENDS, .value = fraction};
}

/// @brief A condition: the source state has been active for @p seconds.
[[nodiscard]] constexpr auto
when_state_time(float seconds) noexcept -> GraphCondition
{
    return {.kind = ConditionKind::STATE_TIME, .value = seconds};
}

/// @brief Fills an AnimationGraphDefinition (usable in constant expressions). What does not fit, or a transition naming a
///        state its machine lacks, is recorded in builder_problem (the checks then report it).
class GraphBuilder
{
public:
    /// @brief A builder writing into @p definition.
    constexpr explicit GraphBuilder(AnimationGraphDefinition& definition) noexcept
        : m_definition{definition}
    {
    }

    /// @brief A FLOAT parameter.
    constexpr auto float_parameter(std::string_view name,
                                   float default_value = 0.0F) noexcept -> GraphIndex
    {
        return add_parameter(name, ParameterKind::FLOAT, default_value);
    }

    /// @brief An INTEGER parameter.
    constexpr auto integer_parameter(std::string_view name,
                                     std::int32_t default_value = 0) noexcept -> GraphIndex
    {
        return add_parameter(name, ParameterKind::INTEGER, static_cast<float>(default_value));
    }

    /// @brief A BOOLEAN parameter.
    constexpr auto boolean_parameter(std::string_view name,
                                     bool default_value = false) noexcept -> GraphIndex
    {
        return add_parameter(name, ParameterKind::BOOLEAN, default_value ? 1.0F : 0.0F);
    }

    /// @brief A TRIGGER parameter.
    constexpr auto trigger_parameter(std::string_view name) noexcept -> GraphIndex
    {
        return add_parameter(name, ParameterKind::TRIGGER, 0.0F);
    }

    /// @brief A mask of @p joints.
    constexpr auto mask(std::string_view name,
                        std::initializer_list<GraphMaskJoint> joints) noexcept -> GraphIndex
    {
        AnimationGraphDefinition& definition = m_definition;
        if (definition.mask_count >= MAXIMUM_GRAPH_MASKS || definition.mask_joint_count + joints.size() > MAXIMUM_GRAPH_MASK_JOINTS)
        {
            return overflow();
        }
        definition.masks[definition.mask_count] = {.name = name,
                                                   .first_joint = static_cast<GraphIndex>(definition.mask_joint_count),
                                                   .joint_count = static_cast<GraphIndex>(joints.size())};
        for (const GraphMaskJoint& joint : joints)
        {
            definition.mask_joints[definition.mask_joint_count++] = joint;
        }
        return static_cast<GraphIndex>(definition.mask_count++);
    }

    /// @brief A node playing clip slot @p slot.
    constexpr auto clip(std::string_view slot,
                        ClipNodeOptions options = {}) noexcept -> GraphIndex
    {
        return add_node({.kind = GraphNodeKind::CLIP, .name = slot, .loop = options.loop, .speed = options.speed, .sync_group = options.sync_group}, {});
    }

    /// @brief @p first and @p second blended by @p parameter (0: first, 1: second).
    constexpr auto blend(GraphIndex first,
                         GraphIndex second,
                         GraphIndex parameter) noexcept -> GraphIndex
    {
        const std::array inputs{GraphInput{.node = first}, GraphInput{.node = second}};
        return add_node({.kind = GraphNodeKind::BLEND, .parameter = parameter}, inputs);
    }

    /// @brief Inputs along a line, blended by @p parameter between the two nearest (clamped at the ends).
    constexpr auto blend_space_1d(GraphIndex parameter,
                                  std::initializer_list<BlendSpacePoint1D> points) noexcept -> GraphIndex
    {
        if (points.size() > MAXIMUM_GRAPH_INPUTS || m_definition.value_count + points.size() > MAXIMUM_GRAPH_VALUES)
        {
            return overflow();
        }
        const auto first_value = static_cast<GraphIndex>(m_definition.value_count);
        std::array<GraphInput, MAXIMUM_GRAPH_INPUTS> inputs{};
        std::size_t count = 0;
        for (const BlendSpacePoint1D& point : points)
        {
            m_definition.values[m_definition.value_count++] = point.position;
            inputs[count++] = {.node = point.node};
        }
        return add_node({.kind = GraphNodeKind::BLEND_SPACE_1D, .parameter = parameter, .first_value = first_value},
                        std::span{inputs}.first(count));
    }

    /// @brief Inputs in a plane, blended by (@p x, @p y) with gradient-band weights.
    constexpr auto blend_space_2d(GraphIndex x,
                                  GraphIndex y,
                                  std::initializer_list<BlendSpacePoint2D> points) noexcept -> GraphIndex
    {
        if (points.size() > MAXIMUM_GRAPH_INPUTS || m_definition.value_count + 2 * points.size() > MAXIMUM_GRAPH_VALUES)
        {
            return overflow();
        }
        const auto first_value = static_cast<GraphIndex>(m_definition.value_count);
        std::array<GraphInput, MAXIMUM_GRAPH_INPUTS> inputs{};
        std::size_t count = 0;
        for (const BlendSpacePoint2D& point : points)
        {
            m_definition.values[m_definition.value_count++] = point.x;
            m_definition.values[m_definition.value_count++] = point.y;
            inputs[count++] = {.node = point.node};
        }
        return add_node({.kind = GraphNodeKind::BLEND_SPACE_2D, .parameter = x, .second_parameter = y, .first_value = first_value},
                        std::span{inputs}.first(count));
    }

    /// @brief @p base with @p layers on top, in order.
    constexpr auto layers(GraphIndex base,
                          std::initializer_list<GraphLayerDescription> layers) noexcept -> GraphIndex
    {
        if (layers.size() + 1 > MAXIMUM_GRAPH_INPUTS)
        {
            return overflow();
        }
        std::array<GraphInput, MAXIMUM_GRAPH_INPUTS> inputs{};
        inputs[0] = {.node = base};
        std::size_t count = 1;
        for (const GraphLayerDescription& layer : layers)
        {
            inputs[count++] = {.node = layer.node, .parameter = layer.parameter, .mask = layer.mask, .mode = layer.mode, .weight = layer.weight};
        }
        return add_node({.kind = GraphNodeKind::LAYERS}, std::span{inputs}.first(count));
    }

    /// @brief @p base with the deltas of @p additive applied, weighted by @p parameter.
    constexpr auto additive(GraphIndex base,
                            GraphIndex additive,
                            GraphIndex parameter) noexcept -> GraphIndex
    {
        const std::array inputs{GraphInput{.node = base}, GraphInput{.node = additive}};
        return add_node({.kind = GraphNodeKind::ADDITIVE, .parameter = parameter}, inputs);
    }

    /// @brief The pose stored on the character (Character::store_pose_snapshot()).
    constexpr auto pose_snapshot() noexcept -> GraphIndex
    {
        return add_node({.kind = GraphNodeKind::POSE_SNAPSHOT}, {});
    }

    /// @brief A state machine of @p states (the first is the initial one) and @p transitions between them.
    constexpr auto state_machine(std::string_view name,
                                 std::initializer_list<GraphStateDescription> states,
                                 std::initializer_list<GraphTransitionDescription> transitions) noexcept -> GraphIndex
    {
        AnimationGraphDefinition& definition = m_definition;
        std::size_t conditions = 0;
        for (const GraphTransitionDescription& transition : transitions)
        {
            conditions += transition.conditions.size();
        }
        if (definition.state_count + states.size() > MAXIMUM_GRAPH_STATES || definition.transition_count + transitions.size() > MAXIMUM_GRAPH_TRANSITIONS
            || definition.condition_count + conditions > MAXIMUM_GRAPH_CONDITIONS)
        {
            return overflow();
        }
        const auto first_state = static_cast<GraphIndex>(definition.state_count);
        const auto first_transition = static_cast<GraphIndex>(definition.transition_count);
        for (const GraphStateDescription& state : states)
        {
            definition.states[definition.state_count++] = {.name = state.name, .node = state.node};
        }
        const std::span<const GraphState> machine_states = std::span{definition.states}.subspan(first_state, states.size());
        const auto find_state = [&](std::string_view state_name) constexpr -> std::optional<GraphIndex> {
            for (std::size_t index = 0; index < machine_states.size(); ++index)
            {
                if (machine_states[index].name == state_name)
                {
                    return static_cast<GraphIndex>(index);
                }
            }
            return std::nullopt;
        };
        for (const GraphTransitionDescription& transition : transitions)
        {
            const std::optional<GraphIndex> from = transition.from.empty() ? std::optional<GraphIndex>{NO_GRAPH_NODE} : find_state(transition.from);
            const std::optional<GraphIndex> to = find_state(transition.to);
            if (!from || !to)
            {
                record({.problem = GraphProblem::UNKNOWN_STATE, .item = static_cast<GraphIndex>(definition.transition_count)});
            }
            definition.transitions[definition.transition_count++] = {.from = from.value_or(NO_GRAPH_NODE),
                                                                     .to = to.value_or(0),
                                                                     .first_condition = static_cast<GraphIndex>(definition.condition_count),
                                                                     .condition_count = static_cast<GraphIndex>(transition.conditions.size()),
                                                                     .duration = transition.duration,
                                                                     .blend = transition.blend,
                                                                     .curve = transition.curve,
                                                                     .interruptible = transition.interruptible};
            for (const GraphCondition& condition : transition.conditions)
            {
                definition.conditions[definition.condition_count++] = condition;
            }
        }
        return add_node({.kind = GraphNodeKind::STATE_MACHINE,
                         .name = name,
                         .first_state = first_state,
                         .state_count = static_cast<GraphIndex>(states.size()),
                         .first_transition = first_transition,
                         .transition_count = static_cast<GraphIndex>(transitions.size())},
                        {});
    }

    /// @brief Events of clips weighing less than @p threshold (in [0, 1]) are not reported.
    constexpr void set_event_weight_threshold(float threshold) noexcept
    {
        m_definition.event_weight_threshold = threshold;
    }

private:
    constexpr auto add_parameter(std::string_view name,
                                 ParameterKind kind,
                                 float default_value) noexcept -> GraphIndex
    {
        if (m_definition.parameter_count >= MAXIMUM_GRAPH_PARAMETERS)
        {
            return overflow();
        }
        m_definition.parameters[m_definition.parameter_count] = {.name = name, .kind = kind, .default_value = default_value};
        return static_cast<GraphIndex>(m_definition.parameter_count++);
    }

    constexpr auto add_node(GraphNode node,
                            std::span<const GraphInput> inputs) noexcept -> GraphIndex
    {
        if (m_definition.node_count >= MAXIMUM_GRAPH_NODES || m_definition.input_count + inputs.size() > MAXIMUM_GRAPH_INPUTS)
        {
            return overflow();
        }
        node.first_input = static_cast<GraphIndex>(m_definition.input_count);
        node.input_count = static_cast<GraphIndex>(inputs.size());
        for (const GraphInput& input : inputs)
        {
            m_definition.inputs[m_definition.input_count++] = input;
        }
        m_definition.nodes[m_definition.node_count] = node;
        return static_cast<GraphIndex>(m_definition.node_count++);
    }

    constexpr auto overflow() noexcept -> GraphIndex
    {
        record({.problem = GraphProblem::CAPACITY_EXCEEDED});
        return NO_GRAPH_NODE;
    }

    constexpr void record(GraphProblemRecord problem) noexcept
    {
        if (!m_definition.builder_problem)
        {
            m_definition.builder_problem = problem;
        }
    }

    AnimationGraphDefinition& m_definition;
};

// ================================================================================================= Checks

/// @brief The problems of @p definition, written into @p problems (at most its size); returns how many there are in all.
///        Usable in constant expressions.
[[nodiscard]] constexpr auto
graph_problems(const AnimationGraphDefinition& definition,
               std::span<GraphProblemRecord> problems) noexcept -> std::size_t
{
    std::size_t count = 0;
    const auto report = [&](GraphProblem problem, std::size_t item) constexpr {
        if (count < problems.size())
        {
            problems[count] = {.problem = problem, .item = static_cast<GraphIndex>(item)};
        }
        ++count;
    };
    const auto finite = [](float value) constexpr {
        return value == value && value <= std::numeric_limits<float>::max() && value >= -std::numeric_limits<float>::max();
    };
    if (definition.builder_problem)
    {
        report(definition.builder_problem->problem, definition.builder_problem->item);
    }

    // Parameters: named, unique.
    for (std::size_t index = 0; index < definition.parameter_count; ++index)
    {
        const GraphParameter& parameter = definition.parameters[index];
        if (parameter.name.empty())
        {
            report(GraphProblem::MISSING_NAME, index);
        }
        for (std::size_t other = 0; other < index; ++other)
        {
            if (!parameter.name.empty() && definition.parameters[other].name == parameter.name)
            {
                report(GraphProblem::DUPLICATE_PARAMETER, index);
            }
        }
        if (!finite(parameter.default_value))
        {
            report(GraphProblem::INVALID_VALUE, index);
        }
    }
    const auto parameter_is = [&](GraphIndex parameter, std::initializer_list<ParameterKind> kinds) constexpr {
        if (parameter >= definition.parameter_count)
        {
            return false;
        }
        for (const ParameterKind kind : kinds)
        {
            if (definition.parameters[parameter].kind == kind)
            {
                return true;
            }
        }
        return false;
    };
    const auto check_parameter = [&](GraphIndex parameter, std::initializer_list<ParameterKind> kinds, std::size_t item) constexpr {
        if (parameter >= definition.parameter_count)
        {
            report(GraphProblem::UNKNOWN_PARAMETER, item);
        }
        else if (!parameter_is(parameter, kinds))
        {
            report(GraphProblem::PARAMETER_KIND_MISMATCH, item);
        }
    };

    // Masks: named, unique, not empty, weights within [0, 1].
    for (std::size_t index = 0; index < definition.mask_count; ++index)
    {
        const GraphMask& mask = definition.masks[index];
        if (mask.name.empty())
        {
            report(GraphProblem::MISSING_NAME, index);
        }
        for (std::size_t other = 0; other < index; ++other)
        {
            if (!mask.name.empty() && definition.masks[other].name == mask.name)
            {
                report(GraphProblem::DUPLICATE_MASK, index);
            }
        }
        if (mask.joint_count == 0)
        {
            report(GraphProblem::EMPTY_MASK, index);
        }
        for (std::size_t joint = mask.first_joint; joint < std::size_t{mask.first_joint} + mask.joint_count; ++joint)
        {
            const GraphMaskJoint& entry = definition.mask_joints[joint];
            if (entry.joint.empty())
            {
                report(GraphProblem::MISSING_NAME, index);
            }
            if (!finite(entry.weight) || entry.weight < 0.0F || entry.weight > 1.0F)
            {
                report(GraphProblem::INVALID_VALUE, index);
            }
        }
    }

    // Nodes: inputs that exist, used once; kinds of their parameters; values; state machines.
    std::array<std::uint8_t, MAXIMUM_GRAPH_NODES> parents{};
    const auto use = [&](GraphIndex node, std::size_t item) constexpr {
        if (node >= definition.node_count)
        {
            report(GraphProblem::UNKNOWN_NODE, item);
        }
        else if (++parents[node] == 2)
        {
            report(GraphProblem::NODE_USED_TWICE, node);
        }
    };
    if (definition.root >= definition.node_count)
    {
        report(GraphProblem::MISSING_ROOT, definition.root);
    }
    else
    {
        use(definition.root, definition.root);
    }
    for (std::size_t index = 0; index < definition.node_count; ++index)
    {
        const GraphNode& node = definition.nodes[index];
        const std::span<const GraphInput> inputs = std::span{definition.inputs}.subspan(node.first_input, node.input_count);
        for (const GraphInput& input : inputs)
        {
            use(input.node, index);
        }
        switch (node.kind)
        {
            case GraphNodeKind::CLIP:
                if (node.name.empty())
                {
                    report(GraphProblem::MISSING_NAME, index);
                }
                if (!finite(node.speed))
                {
                    report(GraphProblem::INVALID_VALUE, index);
                }
                break;
            case GraphNodeKind::BLEND:
            case GraphNodeKind::ADDITIVE:
                if (node.input_count != 2)
                {
                    report(GraphProblem::WRONG_INPUT_COUNT, index);
                }
                check_parameter(node.parameter, {ParameterKind::FLOAT}, index);
                break;
            case GraphNodeKind::BLEND_SPACE_1D:
                if (node.input_count < 2)
                {
                    report(GraphProblem::WRONG_INPUT_COUNT, index);
                }
                check_parameter(node.parameter, {ParameterKind::FLOAT}, index);
                for (std::size_t point = 1; point < node.input_count; ++point)
                {
                    const float before = definition.values[node.first_value + point - 1];
                    const float position = definition.values[node.first_value + point];
                    if (!finite(position) || !finite(before) || position <= before)
                    {
                        report(GraphProblem::BLEND_SPACE_POSITIONS, index);
                    }
                }
                break;
            case GraphNodeKind::BLEND_SPACE_2D:
                if (node.input_count < 2)
                {
                    report(GraphProblem::WRONG_INPUT_COUNT, index);
                }
                check_parameter(node.parameter, {ParameterKind::FLOAT}, index);
                check_parameter(node.second_parameter, {ParameterKind::FLOAT}, index);
                for (std::size_t point = 0; point < node.input_count; ++point)
                {
                    const float x = definition.values[node.first_value + 2 * point];
                    const float y = definition.values[node.first_value + 2 * point + 1];
                    if (!finite(x) || !finite(y))
                    {
                        report(GraphProblem::BLEND_SPACE_POSITIONS, index);
                    }
                    for (std::size_t other = 0; other < point; ++other)
                    {
                        if (definition.values[node.first_value + 2 * other] == x && definition.values[node.first_value + 2 * other + 1] == y)
                        {
                            report(GraphProblem::BLEND_SPACE_POSITIONS, index);
                        }
                    }
                }
                break;
            case GraphNodeKind::LAYERS:
                if (node.input_count < 1)
                {
                    report(GraphProblem::WRONG_INPUT_COUNT, index);
                }
                for (std::size_t layer = 1; layer < node.input_count; ++layer)
                {
                    const GraphInput& input = inputs[layer];
                    if (input.parameter != NO_GRAPH_NODE)
                    {
                        check_parameter(input.parameter, {ParameterKind::FLOAT}, index);
                    }
                    if (input.mask != NO_GRAPH_NODE && input.mask >= definition.mask_count)
                    {
                        report(GraphProblem::UNKNOWN_MASK, index);
                    }
                    if (!finite(input.weight) || input.weight < 0.0F || input.weight > 1.0F)
                    {
                        report(GraphProblem::INVALID_VALUE, index);
                    }
                }
                break;
            case GraphNodeKind::STATE_MACHINE:
            {
                if (node.name.empty())
                {
                    report(GraphProblem::MISSING_NAME, index);
                }
                if (node.state_count == 0)
                {
                    report(GraphProblem::EMPTY_STATE_MACHINE, index);
                    break;
                }
                const std::span<const GraphState> states = std::span{definition.states}.subspan(node.first_state, node.state_count);
                const std::span<const GraphTransition> transitions = std::span{definition.transitions}.subspan(node.first_transition, node.transition_count);
                for (std::size_t state = 0; state < states.size(); ++state)
                {
                    if (states[state].name.empty())
                    {
                        report(GraphProblem::MISSING_NAME, node.first_state + state);
                    }
                    for (std::size_t other = 0; other < state; ++other)
                    {
                        if (!states[state].name.empty() && states[other].name == states[state].name)
                        {
                            report(GraphProblem::DUPLICATE_STATE, node.first_state + state);
                        }
                    }
                    use(states[state].node, index);
                }
                // Reachable states: from the initial one through transitions (any-state transitions reach their target).
                std::array<bool, MAXIMUM_GRAPH_STATES> reached{};
                reached[0] = true;
                for (bool changed = true; changed;)
                {
                    changed = false;
                    for (const GraphTransition& transition : transitions)
                    {
                        if (transition.to < states.size() && !reached[transition.to] && (transition.from == NO_GRAPH_NODE || (transition.from < states.size() && reached[transition.from])))
                        {
                            reached[transition.to] = true;
                            changed = true;
                        }
                    }
                }
                for (std::size_t state = 0; state < states.size(); ++state)
                {
                    if (!reached[state])
                    {
                        report(GraphProblem::UNREACHABLE_STATE, node.first_state + state);
                    }
                }
                for (std::size_t transition_index = 0; transition_index < transitions.size(); ++transition_index)
                {
                    const GraphTransition& transition = transitions[transition_index];
                    const std::size_t item = node.first_transition + transition_index;
                    if ((transition.from != NO_GRAPH_NODE && transition.from >= states.size()) || transition.to >= states.size())
                    {
                        report(GraphProblem::UNKNOWN_STATE, item);
                    }
                    if (!finite(transition.duration) || transition.duration < 0.0F)
                    {
                        report(GraphProblem::INVALID_VALUE, item);
                    }
                    for (std::size_t condition_index = transition.first_condition;
                         condition_index < std::size_t{transition.first_condition} + transition.condition_count; ++condition_index)
                    {
                        const GraphCondition& condition = definition.conditions[condition_index];
                        switch (condition.kind)
                        {
                            case ConditionKind::TRIGGERED:
                                check_parameter(condition.parameter, {ParameterKind::TRIGGER}, item);
                                break;
                            case ConditionKind::GREATER:
                            case ConditionKind::LESS:
                                check_parameter(condition.parameter, {ParameterKind::FLOAT, ParameterKind::INTEGER}, item);
                                break;
                            case ConditionKind::EQUAL:
                                check_parameter(condition.parameter, {ParameterKind::INTEGER}, item);
                                break;
                            case ConditionKind::IS_TRUE:
                            case ConditionKind::IS_FALSE:
                                check_parameter(condition.parameter, {ParameterKind::BOOLEAN}, item);
                                break;
                            case ConditionKind::STATE_ENDS:
                            case ConditionKind::STATE_TIME:
                                break;
                        }
                        if (!finite(condition.value))
                        {
                            report(GraphProblem::INVALID_VALUE, item);
                        }
                    }
                }
                break;
            }
            case GraphNodeKind::POSE_SNAPSHOT:
                break;
        }
    }
    for (std::size_t index = 0; index < definition.node_count; ++index)
    {
        if (parents[index] == 0)
        {
            report(GraphProblem::UNUSED_NODE, index);
        }
    }

    // Depth: walked from the root (a tree, when the checks above pass).
    if (count == 0 && definition.root < definition.node_count)
    {
        std::array<std::pair<GraphIndex, std::uint8_t>, MAXIMUM_GRAPH_NODES> stack{};
        std::size_t top = 0;
        stack[top++] = {definition.root, 1};
        while (top > 0)
        {
            const auto [node_index, depth] = stack[--top];
            if (depth > MAXIMUM_GRAPH_DEPTH)
            {
                report(GraphProblem::TOO_DEEP, node_index);
                break;
            }
            const GraphNode& node = definition.nodes[node_index];
            for (std::size_t input = 0; input < node.input_count; ++input)
            {
                stack[top++] = {definition.inputs[node.first_input + input].node, static_cast<std::uint8_t>(depth + 1)};
            }
            for (std::size_t state = 0; state < node.state_count; ++state)
            {
                stack[top++] = {definition.states[node.first_state + state].node, static_cast<std::uint8_t>(depth + 1)};
            }
        }
    }
    if (!finite(definition.event_weight_threshold) || definition.event_weight_threshold < 0.0F || definition.event_weight_threshold > 1.0F)
    {
        report(GraphProblem::INVALID_VALUE, NO_GRAPH_NODE);
    }
    return count;
}

// ================================================================================================= Compile-time graphs

// A constant expression cannot throw: make_animation_graph() calls one of these functions, which are not constexpr, so that
// the compiler reports the problem by its name, below an "in 'constexpr' expansion of" line pointing at the graph.

/// @cond INTERNAL
inline void animation_graph_error_too_many_nodes_parameters_states_transitions_or_masks() {}
inline void animation_graph_error_the_graph_has_no_root() {}
inline void animation_graph_error_a_parameter_clip_slot_state_or_mask_has_no_name() {}
inline void animation_graph_error_two_parameters_have_the_same_name() {}
inline void animation_graph_error_two_states_of_a_state_machine_have_the_same_name() {}
inline void animation_graph_error_two_masks_have_the_same_name() {}
inline void animation_graph_error_a_node_refers_to_a_node_that_does_not_exist() {}
inline void animation_graph_error_a_node_or_condition_refers_to_an_unknown_parameter() {}
inline void animation_graph_error_a_transition_names_an_unknown_state() {}
inline void animation_graph_error_a_layer_names_an_unknown_mask() {}
inline void animation_graph_error_a_parameter_is_used_as_another_kind() {}
inline void animation_graph_error_a_node_has_two_parents() {}
inline void animation_graph_error_a_node_is_not_under_the_root() {}
inline void animation_graph_error_a_node_has_a_number_of_inputs_its_kind_does_not_take() {}
inline void animation_graph_error_blend_space_positions_are_not_increasing_or_coincide() {}
inline void animation_graph_error_a_state_machine_has_no_state() {}
inline void animation_graph_error_a_state_is_unreachable() {}
inline void animation_graph_error_a_duration_speed_weight_or_threshold_is_invalid() {}
inline void animation_graph_error_nodes_nest_too_deep() {}
inline void animation_graph_error_a_mask_names_no_joint() {}

/// Stops constant evaluation on @p problem.
constexpr void
reject_animation_graph(GraphProblem problem)
{
    switch (problem)
    {
        case GraphProblem::CAPACITY_EXCEEDED: animation_graph_error_too_many_nodes_parameters_states_transitions_or_masks(); break;
        case GraphProblem::MISSING_ROOT: animation_graph_error_the_graph_has_no_root(); break;
        case GraphProblem::MISSING_NAME: animation_graph_error_a_parameter_clip_slot_state_or_mask_has_no_name(); break;
        case GraphProblem::DUPLICATE_PARAMETER: animation_graph_error_two_parameters_have_the_same_name(); break;
        case GraphProblem::DUPLICATE_STATE: animation_graph_error_two_states_of_a_state_machine_have_the_same_name(); break;
        case GraphProblem::DUPLICATE_MASK: animation_graph_error_two_masks_have_the_same_name(); break;
        case GraphProblem::UNKNOWN_NODE: animation_graph_error_a_node_refers_to_a_node_that_does_not_exist(); break;
        case GraphProblem::UNKNOWN_PARAMETER: animation_graph_error_a_node_or_condition_refers_to_an_unknown_parameter(); break;
        case GraphProblem::UNKNOWN_STATE: animation_graph_error_a_transition_names_an_unknown_state(); break;
        case GraphProblem::UNKNOWN_MASK: animation_graph_error_a_layer_names_an_unknown_mask(); break;
        case GraphProblem::PARAMETER_KIND_MISMATCH: animation_graph_error_a_parameter_is_used_as_another_kind(); break;
        case GraphProblem::NODE_USED_TWICE: animation_graph_error_a_node_has_two_parents(); break;
        case GraphProblem::UNUSED_NODE: animation_graph_error_a_node_is_not_under_the_root(); break;
        case GraphProblem::WRONG_INPUT_COUNT: animation_graph_error_a_node_has_a_number_of_inputs_its_kind_does_not_take(); break;
        case GraphProblem::BLEND_SPACE_POSITIONS: animation_graph_error_blend_space_positions_are_not_increasing_or_coincide(); break;
        case GraphProblem::EMPTY_STATE_MACHINE: animation_graph_error_a_state_machine_has_no_state(); break;
        case GraphProblem::UNREACHABLE_STATE: animation_graph_error_a_state_is_unreachable(); break;
        case GraphProblem::INVALID_VALUE: animation_graph_error_a_duration_speed_weight_or_threshold_is_invalid(); break;
        case GraphProblem::TOO_DEEP: animation_graph_error_nodes_nest_too_deep(); break;
        case GraphProblem::EMPTY_MASK: animation_graph_error_a_mask_names_no_joint(); break;
    }
}
/// @endcond

/// @brief The definition @p build fills (a callable taking a GraphBuilder& and returning the root node), built at run time
///        without checks (AnimationGraph checks it and lists every problem).
template<class Build>
[[nodiscard]] constexpr auto
build_animation_graph(Build&& build) -> AnimationGraphDefinition
{
    AnimationGraphDefinition definition;
    GraphBuilder builder{definition};
    definition.root = std::forward<Build>(build)(builder);
    return definition;
}

/// @brief The definition @p build fills, built and checked by the compiler: a problem is a compilation error naming it.
template<class Build>
[[nodiscard]] consteval auto
make_animation_graph(Build build) -> AnimationGraphDefinition
{
    AnimationGraphDefinition definition = build_animation_graph(build);
    std::array<GraphProblemRecord, 1> first{};
    if (graph_problems(definition, first) > 0)
    {
        reject_animation_graph(first[0].problem);
    }
    return definition;
}

} // namespace gfx::animation
