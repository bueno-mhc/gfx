/// @file active.cppm
/// @brief Active ragdolls (part of gfx.animation.physics): muscles drive each part toward the animated pose relative to its
///        parent part — the weight of the parts below the joint carried, stable PD torques on the child and their opposite on
///        the parent (internal: momentum kept), the gains of the muscles meeting at a part sharing its inertia —, an optional
///        root assist carrying the body (a uniform field turning and moving the whole body, every part by its share), impacts that weaken the hit part and its neighbours then recover, stability guards (angular
///        speeds clamped, non-finite states and separated joints detected and reset), a fall detected from the pelvis's tilt
///        and height (the controller then goes limp), and RagdollSystem running many controllers' torques in parallel and
///        recording them in ragdoll order between steps.
export module gfx.animation.physics:active;

import std;
import gfx.core.math;
import gfx.core.jobs;
import gfx.animation;
import gfx.physics.interface;
import :ragdoll;

export namespace gfx::animation
{

/// @brief A part's muscle.
struct MuscleSettings
{
    float frequency = 6.0F;       ///< Hertz: how fast the part follows its target (at most the description's
                                  ///< muscle_frequency_limit of the step rate).
    float damping_ratio = 1.0F;   ///< 1: critical.
    float strength = 400.0F;      ///< The largest torque (N·m) at full strength.
};

/// @brief An active ragdoll's settings.
struct ActiveRagdollDescription
{
    std::span<const MuscleSettings> muscles{}; ///< One per part (empty: `default_muscle` for every part).
    MuscleSettings default_muscle{};          ///< Parts without their own.
    float impact_strength = 0.2F;             ///< A hit part's strength multiplier at the hit.
    float impact_falloff = 0.5F;              ///< Neighbours' weakening per part of distance (0: only the hit part).
    float recovery_time = 1.0F;               ///< Seconds back to full strength (eased).
    float root_assist_force = 0.0F;           ///< Newtons the root assist may use: the whole ragdoll's weight carried at its
                                              ///< root and the whole body moved toward the root's animated place (0: none,
                                              ///< a labelled assist).
    float root_assist_torque = 0.0F;          ///< N·m the root assist may use turning the whole body toward the root's
                                              ///< animated orientation, the torque of its weight about the root included
                                              ///< (0: none).
    float root_position_frequency = 2.0F;     ///< Hertz of the root assist's spring toward the animated place (critical).
    float root_orientation_frequency = 4.0F;  ///< Hertz of the root assist's turn toward the animated orientation (critical).
    Vector3 gravity{.y = -physics::STANDARD_GRAVITY}; ///< The world's gravity: the weights muscles and the assist carry.
    float muscle_frequency_limit = 0.05F;     ///< The largest muscle frequency as a fraction of the step rate (3 Hz at 60
                                              ///< steps a second): stiffer muscles made light parts oscillate.
    float maximum_angular_speed = 40.0F;      ///< rad/s: faster parts are slowed to it, and parts moving faster relative
                                              ///< to the body's center of mass than the body spinning at it would move them.
    float separation_limit = 0.1F;            ///< Meters a joint may come apart before it counts as separated.
    std::uint32_t separation_steps = 10;      ///< Steps separated (in a row) before the ragdoll is reset.
    float fall_tilt = 1.0F;                   ///< Radians the root part may tilt from upright before the ragdoll has fallen.
    float fall_height = 0.5F;                 ///< The root part below this fraction of its animated height: fallen.
};

/// @brief What a controller's step did.
struct ActiveRagdollReport
{
    bool fallen = false;             ///< The fall was detected (the controller went limp).
    bool reset = false;              ///< The bodies were reset to the animated pose this step.
    std::uint32_t clamped = 0;       ///< Parts whose angular speed was clamped.
    std::uint32_t saturated = 0;     ///< Muscles at their largest torque.
    float largest_error = 0.0F;      ///< The largest orientation error of a part relative to its parent (radians).
};

/// @brief A hit the game is told about (to start a stagger the muscles then follow).
struct RagdollHit
{
    std::uint32_t part = NO_RAGDOLL_PART; ///< The part hit.
    Vector3 direction{};                  ///< The impulse's direction (unit).
    float impulse = 0.0F;                 ///< N·s.
};

/// @brief Drives one ragdoll's parts toward an animated pose. Its torques for the next step are computed by compute() (any
///        thread, reading the bodies' states) and recorded by apply() (between steps, in ragdoll order).
class ActiveRagdollController
{
public:
    /// @brief A controller of @p ragdoll (which must outlive it) for @p skeleton.
    ActiveRagdollController(RagdollInstance& ragdoll,
                            const SkeletonView& skeleton,
                            const ActiveRagdollDescription& description = {});

    /// @brief Computes the torques of the next step of @p seconds toward the animated pose @p local of the character at @p world
    ///        (moving from @p previous_local, @p seconds earlier), the impact recovery, the guards' findings. Touches only this
    ///        controller and reads the bodies: controllers of different ragdolls may compute at once.
    void compute(std::span<const SoaJointTransform> previous_local,
                 std::span<const SoaJointTransform> local,
                 const Transform& world,
                 float seconds);

    /// @brief Records the computed torques, the clamped speeds and a reset (between steps).
    void apply(std::span<const SoaJointTransform> local,
               const Transform& world);

    /// @brief A hit: the impulse on @p part at @p point, the part and its neighbours weakened (recovering over the recovery
    ///        time).
    auto hit(std::uint32_t part,
             Vector3 point,
             Vector3 impulse) -> RagdollHit;

    /// @brief The strength multiplier of @p part now (1: full).
    [[nodiscard]] auto strength(std::uint32_t part) const noexcept -> float;

    /// @brief Muscles on (ACTIVE) or limp (PASSIVE: no torque, the root assist off).
    void set_mode(RagdollMode mode) noexcept;

    [[nodiscard]] auto mode() const noexcept -> RagdollMode
    {
        return m_mode;
    }

    /// @brief Gets up from a fall: back to ACTIVE, full strength, the fall forgotten (the balance is kept).
    void recover() noexcept;

    /// @brief How much of the root assist it may use (1: the description's force and torque; 0: none — the muscles alone,
    ///        which cannot keep a ragdoll on its feet). A game lowers it as hits accumulate, so a staggering character loses
    ///        its balance, falls and is found fallen (the controller then goes limp). Clamped to [0, 1].
    void set_balance(float balance) noexcept;

    /// @brief The balance set_balance() gave (1 at construction).
    [[nodiscard]] auto balance() const noexcept -> float
    {
        return m_balance;
    }

    /// @brief The torque compute() decided on @p part for the next step (the root assist's included; 0 past the parts).
    [[nodiscard]] auto torque(std::uint32_t part) const noexcept -> Vector3;

    /// @brief The force compute() decided on @p part's center of mass for the next step (the root assist's).
    [[nodiscard]] auto force(std::uint32_t part) const noexcept -> Vector3;

    /// @brief What the last compute()/apply() did.
    [[nodiscard]] auto report() const noexcept -> const ActiveRagdollReport&
    {
        return m_report;
    }

    /// @brief Its ragdoll.
    [[nodiscard]] auto ragdoll() const noexcept -> RagdollInstance&
    {
        return *m_ragdoll;
    }

private:
    RagdollInstance* m_ragdoll = nullptr;
    SkeletonView m_skeleton{};
    ActiveRagdollDescription m_description{};
    std::vector<MuscleSettings> m_muscles{};
    std::vector<std::uint32_t> m_parents{};          ///< Each part's parent part.
    std::vector<std::uint32_t> m_connections{};      ///< Muscles acting on each part: their share of it.
    std::vector<float> m_strength{};                 ///< Multipliers.
    std::vector<Vector3> m_torques{};                ///< Computed for the next step (on each part, the parent's share included).
    std::vector<std::uint8_t> m_clamp{};             ///< Parts to slow down: bit 0 turning, bit 1 moving.
    std::vector<Vector3> m_clamped_velocity{};       ///< Angular (m_clamp bit 0).
    std::vector<Vector3> m_clamped_linear{};         ///< Of the frame's origin (m_clamp bit 1).
    std::vector<JointTransform> m_model{};           ///< Scratch: the animated pose's model transforms (one pass per compute).
    std::vector<JointTransform> m_previous_model{};  ///< Scratch: the previous animated pose's.
    std::vector<Vector3> m_forces{};                 ///< The root assist's, on each part's center of mass.
    std::uint32_t m_separated_steps = 0;
    bool m_reset_requested = false;
    bool m_fallen = false;
    RagdollMode m_mode = RagdollMode::ACTIVE;
    float m_standing_height = 0.0F;
    float m_balance = 1.0F;
    ActiveRagdollReport m_report{};
};

/// @brief A ragdoll a RagdollSystem drives: its controller, the animated poses it follows, where the character is.
struct RagdollEntry
{
    ActiveRagdollController* controller = nullptr;            ///< Not owned.
    std::span<const SoaJointTransform> previous_local{};       ///< The animated pose one step earlier.
    std::span<const SoaJointTransform> local{};                ///< The animated pose now.
    Transform world{};                                         ///< The character.
    std::uint32_t update_interval = 1;                         ///< LOD: the torques recomputed every N steps (held between).
};

/// @brief Many active ragdolls: torques computed in parallel (one job range per ragdolls), then recorded in entry order so
///        the world's edits are the same whatever the threads.
class RagdollSystem
{
public:
    /// @brief A system computing on @p scheduler (null: the caller's thread).
    explicit RagdollSystem(JobScheduler* scheduler = nullptr) noexcept
        : m_scheduler{scheduler}
    {
    }

    /// @brief Between wait_step() and begin_step(): every entry's torques for the next step of @p seconds.
    void before_step(std::span<RagdollEntry> entries,
                     float seconds);

    /// @brief Steps run (the LOD intervals count them).
    [[nodiscard]] auto steps() const noexcept -> std::uint64_t
    {
        return m_steps;
    }

private:
    JobScheduler* m_scheduler = nullptr;
    std::uint64_t m_steps = 0;
};

} // namespace gfx::animation
