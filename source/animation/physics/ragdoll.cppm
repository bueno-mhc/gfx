/// @file ragdoll.cppm
/// @brief Ragdolls (part of gfx.animation.physics): bodies for a skeleton's joints built from a profile at the pose the
///        animation shows, joined by cone-twist, hinge, ball or fixed joints; kinematic while the character is animated
///        (following its pose, so projectiles hit them), dynamic once activated (with the animation's velocities, so physics
///        starts where the animation was); their pose read back into the skeleton; hits, rest detection and the side the
///        ragdoll lies on for getting up. Physics refusals are caught: the joint is substituted and a note kept.
export module gfx.animation.physics:ragdoll;

import std;
import gfx.core.math;
import gfx.animation;
import gfx.physics.interface;

export namespace gfx::animation
{

/// @brief A body of a ragdoll: the joint it carries, its shape and mass, how it is joined to its parent part.
struct RagdollPartDescription
{
    JointIndex joint = 0;                          ///< The skeleton joint the body carries (its frame is the joint's).
    JointIndex end = NO_PARENT_JOINT;              ///< CAPSULE, BOX: the joint the shape reaches (none: along `length`).
    float length = 0.1F;                           ///< CAPSULE, BOX without `end`: along the joint's y axis.
    RagdollShape shape = RagdollShape::CAPSULE;    ///< Capsule, box or sphere.
    float radius = 0.05F;                          ///< CAPSULE, SPHERE.
    Vector3 half_extents{.x = 0.1F, .y = 0.1F, .z = 0.1F}; ///< BOX: across the bone (y: half its length when 0).
    float mass_fraction = 0.0F;                    ///< Of the profile's total mass (every part 0: by volume).
    std::uint32_t parent = NO_RAGDOLL_PART;        ///< The part it is joined to (parents before children; none: the root).
    RagdollJoint joint_kind = RagdollJoint::CONE_TWIST; ///< How.
    std::optional<Vector3> axis{};                 ///< The twist or hinge axis in the joint's frame (none: the bone, the
                                                   ///< joint's x axis for hinges).
    float swing = 0.7F;                            ///< CONE_TWIST: the cone's half angle (radians).
    float minimum = -0.5F;                         ///< CONE_TWIST: the smallest twist; HINGE: the smallest angle.
    float maximum = 0.5F;                          ///< CONE_TWIST: the largest twist; HINGE: the largest angle.
    float friction = 0.0F;                         ///< HINGE: a friction torque (N·m) resisting its rotation.
};

/// @brief A ragdoll's parts and the bodies' settings.
struct RagdollProfile
{
    std::span<const RagdollPartDescription> parts{}; ///< 1 to MAXIMUM_RAGDOLL_PARTS, parents first.
    float total_mass = 70.0F;                       ///< Kilograms.
    bool self_collision = false;                    ///< Parts collide with one another except joined pairs (false: never).
    physics::CollisionFilter filter{};              ///< Layers and mask against the world (the group is the builder's).
    physics::SurfaceMaterial material{};            ///< Friction and restitution.
    float linear_damping = 0.05F;                   ///< Per second.
    float angular_damping = 0.6F;                   ///< Per second.
    Vector3 forward{.z = 1.0F};                     ///< The root part's forward axis in its joint's frame (get-up side).
};

/// @brief A substitution the builder made for a capability the backend refused.
struct RagdollNote
{
    std::uint32_t part = NO_RAGDOLL_PART; ///< The part.
    std::string refused{};                ///< What the backend refused (the error's first line).
    std::string substitute{};             ///< What was used instead.
};

/// @brief The bodies of one ragdoll (RAII: joints destroyed before bodies).
class RagdollInstance
{
public:
    RagdollInstance(RagdollInstance&&) noexcept;
    auto operator=(RagdollInstance&&) noexcept -> RagdollInstance&;
    RagdollInstance(const RagdollInstance&) = delete;
    auto operator=(const RagdollInstance&) -> RagdollInstance& = delete;
    ~RagdollInstance();

    /// @brief Parts.
    [[nodiscard]] auto part_count() const noexcept -> std::uint32_t;

    /// @brief Part @p part's body.
    [[nodiscard]] auto body(std::uint32_t part) const noexcept -> physics::RigidBody&;

    /// @brief Part @p part's collider.
    [[nodiscard]] auto collider(std::uint32_t part) const noexcept -> physics::Collider&;

    /// @brief Part @p part's joint to its parent (null for the root).
    [[nodiscard]] auto joint(std::uint32_t part) const noexcept -> physics::Joint*;

    /// @brief The skeleton joint part @p part carries.
    [[nodiscard]] auto skeleton_joint(std::uint32_t part) const noexcept -> JointIndex;

    /// @brief The part carrying skeleton joint @p joint (NO_RAGDOLL_PART: none).
    [[nodiscard]] auto part_of(JointIndex joint) const noexcept -> std::uint32_t;

    /// @brief Each part's mass (kilograms).
    [[nodiscard]] auto part_mass(std::uint32_t part) const noexcept -> float;

    /// @brief Part @p part's mass properties in its body's frame, as a dynamic body (its collider's).
    [[nodiscard]] auto part_mass_properties(std::uint32_t part) const noexcept -> physics::MassProperties;

    /// @brief Part @p part's center of mass in its body's frame, as a dynamic body (its collider's).
    [[nodiscard]] auto part_center_of_mass(std::uint32_t part) const noexcept -> Vector3;

    /// @brief Substitutions made while building.
    [[nodiscard]] auto notes() const noexcept -> std::span<const RagdollNote>;

    /// @brief Whether the bodies are dynamic (simulated).
    [[nodiscard]] auto simulated() const noexcept -> bool;

    /// @brief Kinematic bodies follow the animated pose @p local of the character at @p world over the next step of
    ///        @p seconds (between steps): each moves there at the speed that takes it there in the step, and what it sweeps
    ///        through on the way is pushed. A pose far from the last one (a character turned or moved at once) gives fast
    ///        bodies: place() them instead.
    void follow(const SkeletonView& skeleton,
                std::span<const SoaJointTransform> local,
                const Transform& world,
                float seconds);

    /// @brief Kinematic bodies put at the animated pose @p local of the character at @p world at once, at rest (between
    ///        steps): nothing in between is swept. For a character that was moved at once, or before it follows its
    ///        animation again after deactivate() (the bodies lie where the simulation left them). Does nothing while the
    ///        bodies are simulated.
    void place(const SkeletonView& skeleton,
               std::span<const SoaJointTransform> local,
               const Transform& world);

    /// @brief Makes the bodies dynamic at the pose @p local of the character at @p world, moving as the animation moved
    ///        from @p previous_local at @p previous_world @p seconds earlier (between steps).
    void activate(const SkeletonView& skeleton,
                  std::span<const SoaJointTransform> previous_local,
                  const Transform& previous_world,
                  std::span<const SoaJointTransform> local,
                  const Transform& world,
                  float seconds);

    /// @brief Makes the bodies dynamic where they are, moving as they move (between steps): for bodies another pass drove —
    ///        a GPU world's body feed following the animation on the GPU (gfx.animation.gpu_physics's GpuRagdollFeed).
    void activate_in_place();

    /// @brief Makes the bodies kinematic again (they follow the animation from the next follow()).
    void deactivate();

    /// @brief Writes the simulated joints' local transforms into @p local (the character at @p world; joints without a
    ///        part keep theirs, relative to their simulated parents), from the bodies after the last step.
    void read_pose(const SkeletonView& skeleton,
                   std::span<SoaJointTransform> local,
                   const Transform& world) const;

    /// @brief An impulse @p impulse at the world point @p point on part @p part.
    void apply_hit(std::uint32_t part,
                   Vector3 point,
                   Vector3 impulse);

    /// @brief Whether every body is asleep or moves slower than @p linear (m/s) and @p angular (rad/s).
    [[nodiscard]] auto at_rest(float linear,
                               float angular) const -> bool;

    /// @brief Which way it lies: its root part's forward axis up (FACE_UP) or down.
    [[nodiscard]] auto get_up_side() const -> GetUpSide;

    /// @brief Where the character should stand to get up: under the root part (at @p ground_height), turned to its
    ///        forward axis on the ground (FACE_UP: the opposite way, the feet toward where it lies).
    [[nodiscard]] auto get_up_transform(float ground_height) const -> Transform;

private:
    friend class RagdollBuilder;
    struct State;
    explicit RagdollInstance(std::unique_ptr<State> state) noexcept;

    std::unique_ptr<State> m_state;
};

/// @brief Builds ragdolls.
class RagdollBuilder
{
public:
    /// @brief The ragdoll of @p profile in @p world (which must outlive it) at the pose @p local of @p skeleton for the
    ///        character at @p world_transform: kinematic, or dynamic when @p simulated.
    /// @throws AnimationError naming every problem of the profile (joints of another skeleton, parents after children, sizes).
    /// @throws physics::PhysicsError when the world refuses the bodies' data. BackendCapabilityError is caught: substituted.
    [[nodiscard]] static auto build(physics::PhysicsWorld& world,
                                    const SkeletonView& skeleton,
                                    const RagdollProfile& profile,
                                    std::span<const SoaJointTransform> local,
                                    const Transform& world_transform,
                                    bool simulated = false) -> RagdollInstance;
};

/// @brief A profile of the test humanoid's twelve parts (pelvis, two spine bodies, head, upper and lower arms, thighs and
///        calves) with a human's mass fractions — an example of a profile, for the samples and the tests.
[[nodiscard]] auto humanoid_ragdoll_parts(JointIndex pelvis,
                                          JointIndex spine,
                                          JointIndex chest,
                                          JointIndex head,
                                          std::array<JointIndex, 3> left_arm,
                                          std::array<JointIndex, 3> right_arm,
                                          std::array<JointIndex, 3> left_leg,
                                          std::array<JointIndex, 3> right_leg) -> std::vector<RagdollPartDescription>;

} // namespace gfx::animation
