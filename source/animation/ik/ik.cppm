/// @file ik.cppm
/// @brief Inverse kinematics (`import gfx.animation.inverse_kinematics;`, re-exported by gfx.animation): solvers working on a
///        local pose in the character's model space — TwoBoneSolver (law of cosines, pole vector, bend limits, soft reach,
///        end orientation), FabrikSolver (chains of up to MAXIMUM_FABRIK_JOINTS joints, hinge and swing-twist limits after
///        each pass, collision push-out), FullBodySolver (damped weighted least squares over up to MAXIMUM_FULL_BODY_JOINTS
///        joints and MAXIMUM_FULL_BODY_EFFECTORS effectors, stiffness toward the authored pose, adaptive damping) —, joint
///        limits projected onto every result, target providers, and critically damped weights. Solvers are noexcept, use
///        fixed storage and allocate nothing. Model transforms are composed as translation, rotation and scale (exact for
///        uniform scales).
export module gfx.animation.inverse_kinematics;

import std;
import gfx.core.math;
import gfx.animation.enums;
import gfx.animation.handles;
import gfx.animation.runtime;

export namespace gfx::animation
{

/// @brief A target of an effector, in the character's model space.
struct EffectorTarget
{
    Vector3 position{};                     ///< Where the effector should be.
    std::optional<Quaternion> orientation{}; ///< How it should be turned (model space), when it matters.
    float position_weight = 1.0F;           ///< 0 to 1.
    float orientation_weight = 0.0F;        ///< 0 to 1 (with an orientation).
};

/// @brief What a solve did.
struct SolveResult
{
    bool reached = false;          ///< Every effector within its solver's tolerance.
    float error = 0.0F;            ///< The largest effector distance left, meters.
    std::uint32_t iterations = 0;  ///< Iterations run.
    bool limited = false;          ///< A joint limit, the bend limits or the soft reach changed the solution.
};

/// @brief A joint's limits, relative to its rest rotation (its local frame at rest).
struct JointLimit
{
    JointLimitKind kind = JointLimitKind::NONE; ///< None, a hinge, or a cone with a twist range.
    Vector3 axis{.x = 1.0F};       ///< HINGE: the axis; SWING_TWIST: the twist axis (usually the bone). In the rest frame.
    float minimum = -3.1415927F;   ///< HINGE: the smallest angle about the axis (radians); SWING_TWIST: the smallest twist.
    float maximum = 3.1415927F;    ///< HINGE: the largest angle; SWING_TWIST: the largest twist.
    float swing = 3.1415927F;      ///< SWING_TWIST: the cone's half angle about the axis.
};

/// @brief @p rotation (a joint's local rotation) projected onto @p limit around @p rest (its rest rotation); @p limited set
///        when it changed.
[[nodiscard]] auto project_onto_limit(const Quaternion& rotation,
                                      const Quaternion& rest,
                                      const JointLimit& limit,
                                      bool& limited) noexcept -> Quaternion;

/// @brief The rotation @p rotation decomposed about the unit @p axis: swing (no component about it) ⊗ twist (about it).
[[nodiscard]] auto swing_twist(const Quaternion& rotation,
                               Vector3 axis) noexcept -> std::pair<Quaternion, Quaternion>;

/// @brief Joint @p joint's model transform composed from the local pose (translation, rotation, scale).
[[nodiscard]] auto model_transform(const SkeletonView& skeleton,
                                   std::span<const SoaJointTransform> local,
                                   JointIndex joint) noexcept -> JointTransform;

/// @brief Every joint's model transform in one pass, parents first, into @p model (at least the joint count): the same
///        compositions as model_transform() makes for each joint (the same bits), without walking each joint's chain.
void model_transforms(const SkeletonView& skeleton,
                      std::span<const SoaJointTransform> local,
                      std::span<JointTransform> model) noexcept;

/// @brief A solver: changes the local pose so that its effectors reach their targets, by @p weight (0: unchanged).
class InverseKinematicsSolver
{
public:
    virtual ~InverseKinematicsSolver() = default;

    /// @brief Solves @p targets (as many as the solver has effectors) on @p local (soa groups of @p skeleton).
    virtual auto solve(const SkeletonView& skeleton,
                       std::span<SoaJointTransform> local,
                       std::span<const EffectorTarget> targets,
                       float weight) const noexcept -> SolveResult = 0;
};

/// @brief A two-bone chain: root (thigh, upper arm), middle (knee, elbow), end (ankle, hand); each the parent of the next.
struct TwoBoneDescription
{
    JointIndex root = 0;                 ///< The chain's first joint.
    JointIndex middle = 0;               ///< Its child.
    JointIndex end = 0;                  ///< The middle's child: the effector.
    std::optional<Vector3> pole{};       ///< A model-space point the middle joint bends toward (none: it keeps its plane).
    float minimum_bend = 0.0F;           ///< The smallest bend at the middle (radians; 0: straight).
    float maximum_bend = 3.0F;           ///< The largest bend.
    float softness = 0.0F;               ///< The last meters of reach eased (0: none), so the chain never snaps straight.
    float tolerance = 1.0e-3F;           ///< Reached within this distance.
};

/// @brief Analytic two-bone IK (one target).
class TwoBoneSolver final : public InverseKinematicsSolver
{
public:
    /// @brief A solver of @p description's chain.
    explicit TwoBoneSolver(TwoBoneDescription description) noexcept
        : m_description{description}
    {
    }

    auto solve(const SkeletonView& skeleton,
               std::span<SoaJointTransform> local,
               std::span<const EffectorTarget> targets,
               float weight) const noexcept -> SolveResult override;

private:
    TwoBoneDescription m_description{};
};

/// @brief A look-at chain: joints (first to last, each an ancestor of the next) turned so that the last one's forward axis
///        points at the target, the turn shared among them by their weights (a spine, the neck, the head).
struct LookAtDescription
{
    std::array<JointIndex, MAXIMUM_LOOK_AT_JOINTS> joints{}; ///< First to last (the one that looks).
    std::array<float, MAXIMUM_LOOK_AT_JOINTS> weights{};     ///< The fraction of the turn left that each joint takes (0 to 1; the
                                                             ///< last usually 1).
    std::uint32_t joint_count = 0;                           ///< 1 to MAXIMUM_LOOK_AT_JOINTS.
    Vector3 forward{.z = 1.0F};                              ///< The last joint's axis (its local frame) that should point at the target.
    float maximum_angle = 1.3F;                              ///< The direction looked at stays within this angle (radians) of
                                                             ///< the one before the solve.
};

/// @brief Look-at (one target): joint after joint, the turn taking the last joint's forward axis toward the target is
///        measured again and the joint takes its weight's fraction of it, in model space; the direction looked at is kept
///        within the maximum angle of where the last joint looked before the solve.
class LookAtSolver final : public InverseKinematicsSolver
{
public:
    /// @brief A solver of @p description's chain.
    explicit LookAtSolver(const LookAtDescription& description) noexcept
        : m_description{description}
    {
    }

    auto solve(const SkeletonView& skeleton,
               std::span<SoaJointTransform> local,
               std::span<const EffectorTarget> targets,
               float weight) const noexcept -> SolveResult override;

private:
    LookAtDescription m_description{};
};

/// @brief Something joints must stay out of: a point within @p radius of it is moved out (the point returned).
class CollisionCheck
{
public:
    virtual ~CollisionCheck() = default;

    /// @brief @p point, moved out of what it is inside of (by at least @p radius), or unchanged.
    [[nodiscard]] virtual auto push_out(Vector3 point,
                                        float radius) const noexcept -> Vector3 = 0;
};

/// @brief A FABRIK chain.
struct FabrikDescription
{
    std::array<JointIndex, MAXIMUM_FABRIK_JOINTS> joints{};  ///< First to last (the effector), each the parent of the next.
    std::uint32_t joint_count = 0;                           ///< 2 to MAXIMUM_FABRIK_JOINTS.
    std::array<JointLimit, MAXIMUM_FABRIK_JOINTS> limits{};  ///< One per joint.
    float tolerance = 1.0e-3F;                               ///< Reached within this distance.
    std::uint32_t iterations = 16;                           ///< At most.
    const CollisionCheck* collision = nullptr;               ///< Joints pushed out of it after each pass (none: no check).
    float collision_radius = 0.05F;                          ///< The joints' radius for the check.
};

/// @brief FABRIK (one target): backward and forward passes on positions, rotations rebuilt joint by joint (keeping each
///        joint's twist), limits projected, positions recomputed; a chain with limits that FABRIK leaves short (its passes put
///        the bending on the last joints, which the limits cap) is then refined by damped least squares over its joints (the
///        full-body solver's iterations, limits projected after each), which moves the bending to joints that have room.
class FabrikSolver final : public InverseKinematicsSolver
{
public:
    /// @brief A solver of @p description's chain.
    explicit FabrikSolver(const FabrikDescription& description) noexcept
        : m_description{description}
    {
    }

    auto solve(const SkeletonView& skeleton,
               std::span<SoaJointTransform> local,
               std::span<const EffectorTarget> targets,
               float weight) const noexcept -> SolveResult override;

private:
    FabrikDescription m_description{};
};

/// @brief A full-body problem: the joints that move (ancestors before descendants), their limits and stiffness, the effectors.
struct FullBodyDescription
{
    std::array<JointIndex, MAXIMUM_FULL_BODY_JOINTS> joints{};   ///< The joints whose rotations are solved.
    std::uint32_t joint_count = 0;                               ///< 1 to MAXIMUM_FULL_BODY_JOINTS.
    std::array<JointLimit, MAXIMUM_FULL_BODY_JOINTS> limits{};   ///< One per joint.
    std::array<float, MAXIMUM_FULL_BODY_JOINTS> stiffness{};     ///< Per joint (0 is taken as 1): larger moves less.
    std::array<JointIndex, MAXIMUM_FULL_BODY_EFFECTORS> effectors{}; ///< The joints that reach targets (in the targets' order).
    std::uint32_t effector_count = 0;                            ///< 1 to MAXIMUM_FULL_BODY_EFFECTORS.
    bool move_root = false;                                      ///< The first joint's translation is solved too (a pelvis).
    std::uint32_t iterations = 12;                               ///< At most.
    float damping = 0.05F;                                       ///< The starting damping λ (adapted per iteration).
    float tolerance = 1.0e-3F;                                   ///< Reached within this distance.
};

/// @brief Damped weighted least squares over several effectors (Levenberg–Marquardt with adaptive damping).
class FullBodySolver final : public InverseKinematicsSolver
{
public:
    /// @brief A solver of @p description's problem.
    explicit FullBodySolver(const FullBodyDescription& description) noexcept
        : m_description{description}
    {
    }

    auto solve(const SkeletonView& skeleton,
               std::span<SoaJointTransform> local,
               std::span<const EffectorTarget> targets,
               float weight) const noexcept -> SolveResult override;

private:
    FullBodyDescription m_description{};
};

/// @brief What a target provider is asked.
struct TargetContext
{
    float time = 0.0F;          ///< The character's clip time or the application's.
    Transform world{};          ///< The character's world transform (targets are returned in model space).
};

/// @brief Gives an effector's target each frame (gameplay, clip curves, physics, the adaptive layers).
class TargetProvider
{
public:
    virtual ~TargetProvider() = default;

    /// @brief The target now, or nullopt (the effector's weight eases to 0).
    [[nodiscard]] virtual auto target(const TargetContext& context) const noexcept -> std::optional<EffectorTarget> = 0;
};

/// @brief Targets the game writes (world space), converted to model space for the solvers.
class GameplayTargets final : public TargetProvider
{
public:
    /// @brief Sets the world-space target (nullopt: none).
    void set(std::optional<EffectorTarget> world_target) noexcept
    {
        m_target = world_target;
    }

    [[nodiscard]] auto target(const TargetContext& context) const noexcept -> std::optional<EffectorTarget> override;

private:
    std::optional<EffectorTarget> m_target{};
};

/// @brief A weight that follows its goal with a critically damped spring (no pop when an effector fades in or out).
class WeightSpring
{
public:
    /// @brief A spring settling in about @p half_life × 4 seconds.
    explicit constexpr WeightSpring(float half_life = 0.1F) noexcept
        : m_half_life{half_life}
    {
    }

    /// @brief Advances by @p seconds toward @p goal; returns the weight.
    auto update(float goal,
                float seconds) noexcept -> float;

    /// @brief The weight.
    [[nodiscard]] constexpr auto value() const noexcept -> float
    {
        return m_value;
    }

private:
    float m_half_life = 0.1F;
    float m_value = 0.0F;
    float m_velocity = 0.0F;
};

} // namespace gfx::animation
