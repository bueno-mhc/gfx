/// @file animation_graph.cppm
/// @brief A checked graph (AnimationGraph: immutable, shared by characters, owning its names) and its per-character state
///        (AnimationGraphInstance: parameters, clip times and cursors, state machines, inertialization offsets, pose
///        buffers — everything allocated when made, nothing per frame). An update takes transitions, computes every
///        node's weight, advances the clips (sync groups follow their heaviest clip's phase), blends their root motion,
///        reports their events, then evaluates the pose: branches lighter than BLEND_WEIGHT_EPSILON are not evaluated.
export module gfx.animation.graph:graph;

import std;
import gfx.core.math;
import gfx.animation.enums;
import gfx.animation.handles;
import gfx.animation.errors;
import gfx.animation.runtime;
import :definition;

export namespace gfx::animation
{

/// @brief A checked graph: shared by the characters playing it.
class AnimationGraph
{
public:
    /// @brief The graph of @p definition, its names copied.
    /// @throws AnimationError listing every problem graph_problems() finds, with the names concerned.
    explicit AnimationGraph(const AnimationGraphDefinition& definition);

    AnimationGraph(const AnimationGraph&) = delete;
    auto operator=(const AnimationGraph&) -> AnimationGraph& = delete;
    AnimationGraph(AnimationGraph&&) noexcept = default;
    auto operator=(AnimationGraph&&) noexcept -> AnimationGraph& = default;
    ~AnimationGraph() = default;

    /// @brief The definition (its names point into this graph).
    [[nodiscard]] auto definition() const noexcept -> const AnimationGraphDefinition&
    {
        return *m_definition;
    }

    /// @brief The parameter named @p name, or nullopt.
    [[nodiscard]] auto find_parameter(ParameterName name) const noexcept -> std::optional<GraphIndex>;

    /// @brief The clip slots its CLIP nodes name, without repeats (index = slot index).
    [[nodiscard]] auto clip_slots() const noexcept -> std::span<const ClipSlotName>
    {
        return m_slots;
    }

    /// @brief The slot index of CLIP node @p node.
    [[nodiscard]] auto slot_of(GraphIndex node) const noexcept -> std::uint32_t
    {
        return m_node_slots[node];
    }

    /// @brief Pose buffers an evaluation uses at once (the output included).
    [[nodiscard]] auto pose_buffers() const noexcept -> std::uint32_t
    {
        return m_pose_buffers;
    }

    /// @brief The sync group of CLIP node @p node (an index), or NO_GRAPH_NODE.
    [[nodiscard]] auto sync_group_of(GraphIndex node) const noexcept -> GraphIndex
    {
        return m_sync_groups[node];
    }

    /// @brief Sync groups.
    [[nodiscard]] auto sync_group_count() const noexcept -> std::uint32_t
    {
        return m_sync_group_count;
    }

    /// @brief The CLIP nodes under state @p state (an index in the definition's states).
    [[nodiscard]] auto state_clips(GraphIndex state) const noexcept -> std::span<const GraphIndex>
    {
        return std::span{m_state_clip_nodes}.subspan(m_state_clip_ranges[state].first, m_state_clip_ranges[state].second);
    }

    /// @brief The nodes under @p node (itself included), pre-order.
    [[nodiscard]] auto subtree(GraphIndex node) const noexcept -> std::span<const GraphIndex>
    {
        return std::span{m_subtree_nodes}.subspan(m_subtree_ranges[node].first, m_subtree_ranges[node].second);
    }

private:
    std::unique_ptr<AnimationGraphDefinition> m_definition{};
    std::vector<char> m_names{};
    std::vector<ClipSlotName> m_slots{};
    std::vector<std::uint32_t> m_node_slots{};
    std::vector<GraphIndex> m_sync_groups{};
    std::uint32_t m_sync_group_count = 0;
    std::uint32_t m_pose_buffers = 1;
    std::vector<GraphIndex> m_state_clip_nodes{};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> m_state_clip_ranges{};
    std::vector<GraphIndex> m_subtree_nodes{};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> m_subtree_ranges{};
};

/// @brief Texts of the problems of @p definition, with the names concerned (empty: none).
[[nodiscard]] auto describe_graph_problems(const AnimationGraphDefinition& definition) -> std::vector<std::string>;

/// @brief A clip bound to a slot of a graph.
struct ClipBinding
{
    ClipSlotName slot{}; ///< The graph's slot.
    ClipView clip{};     ///< The clip (it must outlive the instances using it; its skeleton the instance's).
};

/// @brief What an update produced besides the pose.
struct GraphUpdateResult
{
    Transform root_motion{};       ///< The blended root motion of the update, in the character's frame.
    std::uint32_t clips_sampled = 0; ///< CLIP nodes sampled for the pose.
    std::uint32_t transitions_started = 0; ///< Transitions that started.
};

/// @brief A command of a pose program: 16 bytes, the layout the GPU reads (gfx.animation.gpu's evaluation pass).
struct PoseCommand
{
    PoseCommandKind kind = PoseCommandKind::SAMPLE; ///< What it does.
    std::uint8_t output = 0;      ///< The register it writes (OVERRIDE, ADDITIVE: the base it also reads).
    std::uint8_t input = 0;       ///< OVERRIDE, ADDITIVE: the layer's register; BLEND: how many registers it averages;
                                  ///< INERTIALIZE, HISTORY: the state machine.
    std::uint8_t reserved = 0;    ///< 0.
    std::uint16_t operand = 0;    ///< SAMPLE: the clip slot; BLEND: its first weight; OVERRIDE, ADDITIVE: the mask (or NO_POSE_MASK);
                                  ///< INERTIALIZE: its first weight (time, duration, velocity rate, flags: 1 starting, 2 history).
    std::uint16_t reserved_2 = 0; ///< 0.
    float value = 0.0F;           ///< SAMPLE: the clip's time; OVERRIDE, ADDITIVE: the layer's weight.
    std::uint32_t reserved_3 = 0; ///< 0.
};
static_assert(sizeof(PoseCommand) == 16);

/// @brief An animation graph's pose evaluation as commands over pose registers, in the order the CPU evaluates it
///        (AnimationGraphInstance::emit_program()): run per joint by the GPU, register 0 the result.
struct PoseProgram
{
    std::array<PoseCommand, MAXIMUM_POSE_COMMANDS> commands{}; ///< The commands, the first command_count in use.
    std::uint32_t command_count = 0;                            ///< Commands in use.
    std::array<float, MAXIMUM_POSE_WEIGHTS> weights{};          ///< BLEND weights (each BLEND's in its registers' order).
    std::array<std::uint8_t, MAXIMUM_POSE_WEIGHTS> blend_registers{}; ///< The register each BLEND weight applies to.
    std::uint32_t weight_count = 0;                             ///< Weights in use.
    std::array<const JointMask*, MAXIMUM_GRAPH_MASKS> masks{};  ///< The masks OVERRIDE and ADDITIVE commands name.
    std::uint32_t mask_count = 0;                               ///< Masks in use.
    std::span<const SoaJointTransform> snapshot{};             ///< SNAPSHOT's pose (the instance's stored snapshot).
    std::uint32_t registers = 0;                                ///< Registers the commands use.
    std::array<std::uint8_t, MAXIMUM_POSE_MACHINES> machines{}; ///< The state machines it evaluates (HISTORY commands).
    std::uint32_t machine_count = 0;                            ///< State machines in use.
    Transform world{};                                          ///< The character's world transform (set by the system: the
                                                                ///< resolver's work in world space, GPU ragdolls).
};

/// @brief One character's state of a graph.
class AnimationGraphInstance
{
public:
    /// @brief An instance of @p graph for @p skeleton playing @p clips (every slot bound, each clip of @p skeleton).
    /// @throws AnimationError naming slots left unbound, clips of another skeleton, or mask joints @p skeleton lacks.
    AnimationGraphInstance(const AnimationGraph& graph,
                           const SkeletonView& skeleton,
                           std::span<const ClipBinding> clips);

    /// @brief The graph.
    [[nodiscard]] auto graph() const noexcept -> const AnimationGraph&
    {
        return *m_graph;
    }

    /// @brief Plays @p clips from now on (a hot reload replaced them): every slot's clip swapped, the sampling cursors reset,
    ///        each clip's time kept within its new duration. Nothing changes when a slot is unbound or a clip animates another
    ///        skeleton (returns false). Allocates when the clips have more tracks than before.
    auto rebind_clips(std::span<const ClipBinding> clips) -> bool;

    /// @brief Sets FLOAT, INTEGER or BOOLEAN parameter @p parameter (an index from find_parameter()).
    void set_parameter(GraphIndex parameter,
                       float value) noexcept;

    /// @brief Sets parameter @p name.
    /// @throws AnimationError for an unknown name or a TRIGGER.
    void set_parameter(ParameterName name,
                       float value);

    /// @brief Fires TRIGGER @p parameter (consumed by the transition it lets through, cleared after the next update).
    void fire(GraphIndex parameter) noexcept;

    /// @brief Fires trigger @p name.
    /// @throws AnimationError for an unknown name or a parameter that is not a TRIGGER.
    void fire(ParameterName name);

    /// @brief Parameter @p parameter's value (booleans and fired triggers: 1).
    [[nodiscard]] auto parameter(GraphIndex parameter) const noexcept -> float
    {
        return m_parameters[parameter];
    }

    /// @brief Stores @p pose as the POSE_SNAPSHOT nodes' pose.
    void store_pose_snapshot(std::span<const SoaJointTransform> pose) noexcept;

    /// @brief Advances by @p seconds: transitions, weights, clip times, root motion, events into @p events (with @p source),
    ///        and, with @p evaluate_pose, the local pose (pose()). Allocates nothing.
    auto update(float seconds,
                AnimationEventQueue* events,
                std::uint32_t source,
                bool evaluate_pose) noexcept -> GraphUpdateResult;

    /// @brief update() for a pose evaluated elsewhere as a program (emit_program(), program_accepted()): no pose here, the
    ///        state machines' histories kept where the programs keep them (started over when the evaluation moved there).
    auto update_for_program(float seconds,
                            AnimationEventQueue* events,
                            std::uint32_t source) noexcept -> GraphUpdateResult;

    /// @brief Records that the program emit_program() wrote into @p program ran (its state machines' histories were shifted,
    ///        their inertializations started): what evaluating the pose here would have recorded.
    void program_accepted(const PoseProgram& program) noexcept;

    /// @brief State machines of the graph (each keeps a history and offsets when evaluated elsewhere).
    [[nodiscard]] auto state_machine_count() const noexcept -> std::uint32_t
    {
        return static_cast<std::uint32_t>(m_machines.size());
    }

    /// @brief Writes the pose evaluation of the last update (made with or without a pose) into @p program: the same
    ///        samples, blends, layers and crossfades the CPU's evaluation makes, in its order. @return false when the pose
    ///        cannot be a program this time — more than MAXIMUM_POSE_REGISTERS registers, MAXIMUM_POSE_COMMANDS commands,
    ///        MAXIMUM_POSE_WEIGHTS weights or MAXIMUM_POSE_MACHINES state machines — (evaluate it on the CPU: evaluate_pose()).
    ///        Allocates nothing.
    [[nodiscard]] auto emit_program(PoseProgram& program) const noexcept -> bool;

    /// @brief Evaluates the pose of the last update (made without one) on the CPU: pose() is then current (the state
    ///        machines' histories start over here when they were kept by programs).
    /// @return The CLIP nodes it sampled.
    auto evaluate_pose() noexcept -> std::uint32_t;

    /// @brief The local pose the last evaluating update made.
    [[nodiscard]] auto pose() const noexcept -> std::span<const SoaJointTransform>
    {
        return std::span{m_poses}.first(m_groups);
    }

    /// @brief The current state of state machine node @p machine (an index in its states).
    [[nodiscard]] auto current_state(GraphIndex machine) const noexcept -> GraphIndex
    {
        return m_machines[m_machine_slots[machine]].current;
    }

    /// @brief Whether state machine node @p machine is in a transition.
    [[nodiscard]] auto in_transition(GraphIndex machine) const noexcept -> bool
    {
        return m_machines[m_machine_slots[machine]].transition != NO_GRAPH_NODE;
    }

    /// @brief CLIP node @p node's time in its clip.
    [[nodiscard]] auto clip_time(GraphIndex node) const noexcept -> float
    {
        return m_clips[node].time;
    }

    /// @brief Node @p node's weight in the last update.
    [[nodiscard]] auto node_weight(GraphIndex node) const noexcept -> float
    {
        return m_weights[node];
    }

private:
    /// A CLIP node's playback.
    struct ClipPlayback
    {
        ClipView clip{};
        float time = 0.0F;
        float previous_time = 0.0F;
        std::int32_t wraps = 0;
        std::int32_t cycles = 0;
        bool finished = false;
        std::uint32_t first_cursor = 0;
    };

    /// A state machine's state.
    struct MachineState
    {
        GraphIndex node = NO_GRAPH_NODE;
        GraphIndex current = 0;
        GraphIndex source = NO_GRAPH_NODE;
        GraphIndex transition = NO_GRAPH_NODE;
        float transition_elapsed = 0.0F;
        float state_elapsed = 0.0F;
        bool inertialization_pending = false;
        bool has_history = false;
        bool has_velocity_history = false;
        std::uint32_t first_offset = 0;
        std::uint32_t history = 0;
    };

    /// An inertialization offset of one joint.
    struct JointOffset
    {
        Vector3 translation{};
        Vector3 translation_velocity{};
        Vector3 rotation{};
        Vector3 rotation_velocity{};
        Vector3 scale{};
        Vector3 scale_velocity{};
    };

    void reset_subtree(GraphIndex node) noexcept;
    auto advance(float seconds,
                 AnimationEventQueue* events,
                 std::uint32_t source) noexcept -> GraphUpdateResult;
    void finish_update(float seconds) noexcept;
    void reset_histories() noexcept;
    void update_machines(GraphIndex node,
                         float seconds,
                         GraphUpdateResult& result) noexcept;
    auto conditions_hold(const MachineState& machine,
                         const GraphTransition& transition) const noexcept -> bool;
    void compute_weights(GraphIndex node,
                         float weight) noexcept;
    void advance_clips(float seconds) noexcept;
    auto pose_buffer(std::uint32_t index) noexcept -> std::span<SoaJointTransform>;
    void evaluate(GraphIndex node,
                  std::uint32_t output,
                  GraphUpdateResult& result) noexcept;
    void blend_inputs(std::span<const GraphIndex> nodes,
                      std::span<const float> weights,
                      std::uint32_t output,
                      GraphUpdateResult& result) noexcept;
    void evaluate_machine(GraphIndex node,
                          std::uint32_t output,
                          GraphUpdateResult& result) noexcept;
    auto emit(GraphIndex node,
              std::uint32_t output,
              PoseProgram& program) const noexcept -> bool;

    const AnimationGraph* m_graph = nullptr;
    SkeletonView m_skeleton{};
    std::uint32_t m_groups = 0;
    std::vector<float> m_parameters{};
    std::vector<ClipPlayback> m_clips{};
    std::vector<std::uint32_t> m_cursors{};
    std::vector<MachineState> m_machines{};
    std::vector<std::uint32_t> m_machine_slots{};
    std::vector<JointOffset> m_offsets{};
    std::vector<SoaJointTransform> m_history{};
    std::vector<float> m_weights{};
    std::vector<JointMask> m_masks{};
    std::vector<SoaJointTransform> m_poses{};
    std::vector<SoaJointTransform> m_snapshot{};
    std::vector<float> m_sync_phase{};
    std::vector<float> m_sync_leader_weight{};
    std::vector<std::int32_t> m_sync_wraps{};
    std::vector<GraphIndex> m_scratch_nodes{};
    std::vector<float> m_scratch_weights{};
    std::vector<BlendLayer> m_scratch_layers{};
    float m_last_seconds = 0.0F;
    float m_evaluation_seconds = 0.0F; ///< The previous update's seconds: what the pose of the current one is evaluated with.
    bool m_program_histories = false;  ///< The state machines' histories are kept by programs (evaluated elsewhere).
};

// ================================================================================================= Inertialization

/// @brief Bollo's quintic inertialization: what is left at @p time of an offset @p offset moving at @p velocity when the
///        transition began, decaying to 0 in @p duration seconds (sooner when the velocity would overshoot) with no jump in
///        value, velocity or acceleration at the start and none in value, velocity or acceleration at the end.
[[nodiscard]] constexpr auto
inertialize(float offset,
            float velocity,
            float duration,
            float time) noexcept -> float
{
    if (duration <= 0.0F || offset == 0.0F)
    {
        return 0.0F;
    }
    // Only a velocity toward 0 is kept (one away from it would overshoot); the decay ends sooner when it would.
    float v0 = velocity;
    if (v0 * offset > 0.0F)
    {
        v0 = 0.0F;
    }
    float t1 = duration;
    if (v0 != 0.0F)
    {
        t1 = std::min(t1, -5.0F * offset / v0);
    }
    if (time >= t1 || t1 <= 0.0F)
    {
        return 0.0F;
    }
    const float a0 = (-8.0F * v0 * t1 - 20.0F * offset) / (t1 * t1);
    const float t1_2 = t1 * t1;
    const float t1_3 = t1_2 * t1;
    const float t1_4 = t1_3 * t1;
    const float t1_5 = t1_4 * t1;
    const float a = -(a0 * t1_2 + 6.0F * v0 * t1 + 12.0F * offset) / (2.0F * t1_5);
    const float b = (3.0F * a0 * t1_2 + 16.0F * v0 * t1 + 30.0F * offset) / (2.0F * t1_4);
    const float c = -(3.0F * a0 * t1_2 + 12.0F * v0 * t1 + 20.0F * offset) / (2.0F * t1_3);
    const float t = time;
    return (((((a * t + b) * t + c) * t + a0 * 0.5F) * t + v0) * t) + offset;
}

} // namespace gfx::animation
