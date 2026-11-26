/// @file procedural.cppm
/// @brief Adaptive movement and the procedural pose pipeline (`import gfx.animation.procedural;`, re-exported by
///        gfx.animation): after a character's graph, its pose adapts to the ground the game's collision reports through a
///        GroundProbe — feet placed on the ground and locked while planted, the pelvis lowered by the largest drop a foot
///        needs, feet and spine tilted on slopes, stairs recognized ahead (their height for the graph), the pelvis shifted
///        when the capture point leaves the support of the planted feet — then the legs solved by two-bone IK.
///        Probes are gathered per character into fixed slots (ProbeSlots: a result reused while the request stays within the
///        reuse distance), cast in a batch between physics steps (AnimationSystem::run_probes()), and used by the next
///        update (each foot keeps its local ground plane). Every layer has a fixed cost and allocates nothing.
export module gfx.animation.procedural;

import std;
import gfx.core.math;
import gfx.animation.enums;
import gfx.animation.handles;
import gfx.animation.runtime;
import gfx.animation.inverse_kinematics;

export namespace gfx::animation
{

/// @brief A ray or sphere cast the adaptive layers ask for (world space).
struct ProbeRequest
{
    ProbeKind kind = ProbeKind::RAY;      ///< A ray, or a sphere moved along the direction.
    Vector3 origin{};                     ///< Where it starts.
    Vector3 direction{.y = -1.0F};        ///< Unit length.
    float length = 1.0F;                  ///< How far.
    float radius = 0.0F;                  ///< SPHERE: its radius.
    std::uint64_t filter = ~std::uint64_t{0}; ///< What it may hit (the adapter's layers).
};

/// @brief What a probe found.
struct ProbeResult
{
    bool hit = false;              ///< Something was found within the length.
    Vector3 point{};               ///< The contact (world space).
    Vector3 normal{.y = 1.0F};     ///< The surface's normal there.
    float distance = 0.0F;         ///< Along the direction.
};

/// @brief The adapter answering probes: over a physics world (gfx::animation_physics) or the game's own collision.
class GroundProbe
{
public:
    virtual ~GroundProbe() = default;

    /// @brief Answers @p requests into @p results (same size). Called from several threads at once; allocates nothing.
    virtual void cast(std::span<const ProbeRequest> requests,
                      std::span<ProbeResult> results) const noexcept = 0;
};

/// @brief How the character moves (the game's controller).
struct CharacterMotion
{
    Vector3 velocity{};               ///< World space, meters per second.
    Vector3 acceleration{};           ///< World space.
    bool grounded = true;             ///< Standing on something.
    Vector3 ground_normal{.y = 1.0F}; ///< Under it.
};

/// @brief A leg of the rig.
struct FootDescription
{
    JointIndex thigh = 0;          ///< Hip joint.
    JointIndex calf = 0;           ///< Knee joint (the thigh's child).
    JointIndex foot = 0;           ///< Ankle joint (the calf's child).
    float ankle_height = 0.08F;    ///< Ankle above the sole.
    float sole_length = 0.24F;     ///< The sole's rectangle (balance support).
    float sole_width = 0.1F;       ///< The sole's rectangle.
};

/// @brief The joints the adaptive layers move.
struct ProceduralRig
{
    JointIndex pelvis = 0;                               ///< The joint the pelvis offset moves (a root's child or a root).
    std::array<FootDescription, MAXIMUM_FEET> feet{};    ///< The legs.
    std::uint32_t foot_count = 0;                        ///< 1 to MAXIMUM_FEET.
    JointIndex lean = NO_PARENT_JOINT;                   ///< The joint leaned on slopes (a spine joint; none: no lean).
};

/// @brief What the adaptive layers do and their limits.
struct AdaptiveSettings
{
    bool place_feet = true;            ///< FootPlacement.
    bool align_to_slopes = true;       ///< SlopeAlignment.
    bool adapt_to_stairs = true;       ///< StairAdaptation.
    bool keep_balance = true;          ///< BalanceAdjustment.
    float probe_height = 0.6F;         ///< Feet probes start this far above the predicted ankle.
    float maximum_step_down = 0.5F;    ///< The lowest a foot reaches below its animated place.
    float maximum_step_up = 0.5F;      ///< The highest.
    float maximum_pelvis_drop = 0.4F;  ///< The pelvis is lowered at most this much.
    float pelvis_half_life = 0.06F;    ///< Seconds: the pelvis offset's spring.
    float planted_speed = 0.15F;       ///< A foot slower than this (m/s) is planted and locked in place.
    float release_distance = 0.08F;    ///< A locked foot is released when the animation moves it this far.
    float maximum_foot_tilt = 0.6F;    ///< Radians a foot turns to the ground at most.
    float slope_lean = 0.3F;           ///< The lean joint turns this fraction of the slope.
    float maximum_lean = 0.25F;        ///< Radians at most.
    float minimum_step_height = 0.05F; ///< Stairs: a height difference within [minimum, maximum] is a step.
    float maximum_step_height = 0.45F; ///< Stairs.
    float stair_probe_distance = 0.5F; ///< Stairs: how far ahead the riser and tread probes look.
    float balance_margin = 0.02F;      ///< Balance: the support polygon shrunk by this.
    float maximum_balance_shift = 0.15F; ///< Balance: the pelvis moves at most this far.
    float gravity = 9.81F;             ///< Balance: the capture point's ω₀ = √(g / h).
    float reuse_distance = 0.02F;      ///< Probes whose origin moved less than this reuse their last result.
};

/// @brief A character's probe slots: requests, results, and what each result was cast from (reuse).
struct ProbeSlots
{
    std::array<ProbeRequest, MAXIMUM_PROBES_PER_CHARACTER> requests{}; ///< This frame's.
    std::array<ProbeResult, MAXIMUM_PROBES_PER_CHARACTER> results{};   ///< The answers.
    std::array<ProbeRequest, MAXIMUM_PROBES_PER_CHARACTER> cast_from{}; ///< The request each result answers.
    std::array<bool, MAXIMUM_PROBES_PER_CHARACTER> fresh{};            ///< Cast this frame (else reused).
    std::uint32_t count = 0;                                           ///< Slots used.
};

/// @brief A foot's state across frames.
struct FootState
{
    bool planted = false;          ///< Locked in place.
    Vector3 locked{};              ///< Where (world space).
    Vector3 ground_point{};        ///< Its local ground plane (world space).
    Vector3 ground_normal{.y = 1.0F};
    bool has_ground = false;
    Vector3 last_animated{};       ///< The animated ankle last frame (world space).
    bool has_last = false;
};

/// @brief One character's adaptive state (made per character; the pipeline is shared).
struct ProceduralState
{
    ProbeSlots probes{};
    std::array<FootState, MAXIMUM_FEET> feet{};
    float pelvis_offset = 0.0F;         ///< Current (smoothed).
    float pelvis_velocity = 0.0F;
    Vector3 balance_shift{};            ///< Current (smoothed, model space).
    Vector3 balance_velocity{};
    StairState stair = StairState::NONE;
    float step_height = 0.0F;           ///< The last step found (signed: up positive).
    std::uint32_t probes_cast = 0;      ///< Probes cast by the last run (not reused).
};

/// @brief What a pipeline run produced besides the pose.
struct ProceduralOutput
{
    float pelvis_offset = 0.0F;        ///< Applied to the pelvis (meters, negative: lowered).
    StairState stair = StairState::NONE; ///< Stairs ahead.
    float step_height = 0.0F;          ///< Their step height (signed).
    Vector3 balance_shift{};           ///< Applied to the pelvis (model space).
    std::uint32_t feet_planted = 0;    ///< Feet locked in place.
    std::uint32_t feet_on_ground = 0;  ///< Feet whose probe found ground.
};

/// @brief The adaptive layers and the legs' IK for one rig (shared by the characters using it).
class ProceduralPosePipeline
{
public:
    /// @brief A pipeline for @p rig.
    ProceduralPosePipeline(const ProceduralRig& rig,
                           const AdaptiveSettings& settings = {}) noexcept
        : m_rig{rig}
        , m_settings{settings}
    {
    }

    /// @brief Writes the probes this frame needs into @p state's slots (from the pose @p local of the last frame, the
    ///        character at @p world moving as @p motion, @p seconds ahead); unchanged requests keep their result.
    void gather_probes(ProceduralState& state,
                       const SkeletonView& skeleton,
                       std::span<const SoaJointTransform> local,
                       const Transform& world,
                       const CharacterMotion& motion,
                       float seconds) const noexcept;

    /// @brief Casts @p state's fresh probes through @p probe (none: nothing hits).
    static void cast_probes(ProceduralState& state,
                            const GroundProbe* probe) noexcept;

    /// @brief Adapts @p local (the graph's pose) to the probes' ground: pelvis, feet, lean, balance, then the legs' IK.
    auto apply(ProceduralState& state,
               const SkeletonView& skeleton,
               std::span<SoaJointTransform> local,
               const Transform& world,
               const CharacterMotion& motion,
               float seconds) const noexcept -> ProceduralOutput;

    /// @brief The rig.
    [[nodiscard]] auto rig() const noexcept -> const ProceduralRig&
    {
        return m_rig;
    }

    /// @brief The settings.
    [[nodiscard]] auto settings() const noexcept -> const AdaptiveSettings&
    {
        return m_settings;
    }

    /// @brief Changes the settings (between updates).
    void set_settings(const AdaptiveSettings& settings) noexcept
    {
        m_settings = settings;
    }

private:
    ProceduralRig m_rig{};
    AdaptiveSettings m_settings{};
};

/// @brief Between animation and a ragdoll (physics-free: poses in, pose out): the state machine ANIMATION →
///        BLENDING_TO_RAGDOLL → RAGDOLL → BLENDING_TO_ANIMATION → ANIMATION (a hit while blending back blends to the ragdoll
///        again from where it is), a weight eased over each blend time (0: the animation, 1: the ragdoll) and a weight per joint
///        (a partial ragdoll: an arm alone).
class RagdollBlendController
{
public:
    /// @brief Blends of @p to_ragdoll and @p to_animation seconds by default.
    explicit RagdollBlendController(float to_ragdoll = 0.15F,
                                    float to_animation = 0.6F) noexcept;

    /// @brief Starts blending to the ragdoll (over @p seconds, or the default), from the current weight.
    void activate(std::optional<float> seconds = std::nullopt) noexcept;

    /// @brief Starts blending back to the animation (over @p seconds, or the default), from the current weight.
    void deactivate(std::optional<float> seconds = std::nullopt) noexcept;

    /// @brief Advances the blend by @p seconds.
    void update(float seconds) noexcept;

    /// @brief Where it is.
    [[nodiscard]] auto state() const noexcept -> RagdollState
    {
        return m_state;
    }

    /// @brief The blend weight: 0 the animation, 1 the ragdoll (eased).
    [[nodiscard]] auto weight() const noexcept -> float;

    /// @brief Joint @p joint follows the ragdoll by @p weight of the blend weight (1 by default; 0: the animation always).
    void set_joint_weight(JointIndex joint,
                          float weight) noexcept;

    /// @brief Every joint's weight to @p weight.
    void set_joint_weights(float weight) noexcept;

    /// @brief Joint @p joint's weight (set_joint_weight(); 0 past the joints).
    [[nodiscard]] auto joint_weight(JointIndex joint) const noexcept -> float;

    /// @brief Writes into @p output (local, @p skeleton's groups) the animated pose @p animated moved toward the ragdoll's
    ///        @p ragdoll by each joint's weight × the blend weight (translations lerped, rotations by the shorter way).
    void blend(const SkeletonView& skeleton,
               std::span<const SoaJointTransform> animated,
               std::span<const SoaJointTransform> ragdoll,
               std::span<SoaJointTransform> output) const noexcept;

private:
    RagdollState m_state = RagdollState::ANIMATION;
    float m_to_ragdoll = 0.15F;
    float m_to_animation = 0.6F;
    float m_duration = 0.0F;
    float m_progress = 0.0F;   ///< Linear blend weight, 0 to 1.
    float m_start = 0.0F;      ///< The linear weight the current blend started from.
    float m_elapsed = 0.0F;
    std::array<float, MAXIMUM_JOINTS> m_joint_weights{};
};

} // namespace gfx::animation
