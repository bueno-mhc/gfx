// Active ragdolls: stable PD muscles in joint space (each part toward its animated orientation relative to its parent part,
// the weight below each joint carried, gains from the pair's inertias shared among the muscles meeting at a part), the root
// assist (the body's weight and springs toward the root's animated pose), impact weakening and recovery, guards, fall detection,
// and the system running many controllers.
module;

#define GFX_PROFILE_CATEGORY ::gfx::profiler::ProfilerCategory::ANIMATION
#include <gfx/profiler.hpp>

module gfx.animation.physics;

import std;
import gfx.core.log;
import gfx.core.math;
import gfx.core.jobs;
import gfx.profiler;
import gfx.animation;
import gfx.physics.interface;

namespace gfx::animation
{

namespace
{

constexpr float TWO_PI = 6.2831853F;

/// Joint @p joint of @p local for the character at @p world, in world space (scale left out).
auto
animated_world(const SkeletonView& skeleton,
               std::span<const SoaJointTransform> local,
               JointIndex joint,
               const Transform& world) noexcept -> Transform
{
    const JointTransform model = model_transform(skeleton, local, joint);
    return {.position = world.position + rotate(world.orientation, model.translation), .orientation = normalized(world.orientation * model.rotation)};
}

/// The model transform @p model of a joint of the character at @p world, in world space (scale left out).
auto
in_world(const JointTransform& model,
         const Transform& world) noexcept -> Transform
{
    return {.position = world.position + rotate(world.orientation, model.translation), .orientation = normalized(world.orientation * model.rotation)};
}

/// The rotation vector of @p rotation (the shorter way).
auto
rotation_vector_of(Quaternion rotation) noexcept -> Vector3
{
    if (rotation.w < 0.0F)
    {
        rotation = {.x = -rotation.x, .y = -rotation.y, .z = -rotation.z, .w = -rotation.w};
    }
    const Vector3 axis{.x = rotation.x, .y = rotation.y, .z = rotation.z};
    const float sine_half = length(axis);
    if (sine_half < 1.0e-7F)
    {
        return axis * 2.0F;
    }
    return axis * (2.0F * std::atan2(sine_half, rotation.w) / sine_half);
}

/// The inertia tensor (world axes) of a point of mass @p mass at @p offset from the pivot: m (|r|² E − r rᵀ).
auto
point_inertia(float mass,
              Vector3 offset) noexcept -> Matrix3
{
    const float squared = length_squared(offset);
    const auto column = [&](float component, Vector3 axis) noexcept -> Vector3 {
        return (axis * squared - offset * component) * mass;
    };
    return Matrix3{.columns = {column(offset.x, Vector3{.x = 1.0F}), column(offset.y, Vector3{.y = 1.0F}), column(offset.z, Vector3{.z = 1.0F})}};
}

/// The inertia tensor (world axes) of a body about @p pivot: its own about its center of mass @p center, turned by
/// @p orientation, and its mass's offset from the pivot (parallel axes).
auto
inertia_about_pivot(const physics::MassProperties& properties,
                    const Quaternion& orientation,
                    Vector3 center,
                    Vector3 pivot) noexcept -> Matrix3
{
    const Matrix3 rotation = Matrix3::from_rotation(orientation);
    return rotation * properties.inertia * transpose(rotation) + point_inertia(properties.mass, center - pivot);
}

/// Every component finite.
auto
finite(Vector3 value) noexcept -> bool
{
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

} // namespace

ActiveRagdollController::ActiveRagdollController(RagdollInstance& ragdoll,
                                                 const SkeletonView& skeleton,
                                                 const ActiveRagdollDescription& description)
    : m_ragdoll{&ragdoll}
    , m_skeleton{skeleton}
    , m_description{description}
{
    // Each part's muscle and parent part (the nearest ancestor joint a part carries).
    const std::uint32_t parts = ragdoll.part_count();
    for (std::uint32_t part = 0; part < parts; ++part)
    {
        m_muscles.push_back(part < description.muscles.size() ? description.muscles[part] : description.default_muscle);
        std::uint32_t parent = NO_RAGDOLL_PART;
        for (JointIndex joint = skeleton.parents()[ragdoll.skeleton_joint(part)]; joint != NO_PARENT_JOINT && parent == NO_RAGDOLL_PART;
             joint = skeleton.parents()[joint])
        {
            parent = ragdoll.part_of(joint);
        }
        m_parents.push_back(parent);
    }
    // The muscles meeting at each part (its own and its children's): each muscle's gains take that share of the part's
    // inertia, so the torques several muscles put on one light part at once stay stable.
    m_connections.assign(parts, 0);
    for (std::uint32_t part = 0; part < parts; ++part)
    {
        if (m_parents[part] != NO_RAGDOLL_PART)
        {
            ++m_connections[part];
            ++m_connections[m_parents[part]];
        }
    }
    for (std::uint32_t& connections : m_connections)
    {
        connections = std::max(connections, 1U);
    }
    m_strength.assign(parts, 1.0F);
    m_torques.assign(parts, Vector3{});
    m_forces.assign(parts, Vector3{});
    m_clamp.assign(parts, 0);
    m_clamped_velocity.assign(parts, Vector3{});
    m_clamped_linear.assign(parts, Vector3{});
    m_model.assign(skeleton.joint_count(), JointTransform{});
    m_previous_model.assign(skeleton.joint_count(), JointTransform{});
    m_description.muscles = {};
}

void
ActiveRagdollController::compute(std::span<const SoaJointTransform> previous_local,
                                 std::span<const SoaJointTransform> local,
                                 const Transform& world,
                                 float seconds)
{
    const std::uint32_t parts = m_ragdoll->part_count();
    m_report = {.fallen = m_fallen};
    std::ranges::fill(m_torques, Vector3{});
    std::ranges::fill(m_clamp, std::uint8_t{0});
    std::ranges::fill(m_forces, Vector3{});
    if (seconds <= 0.0F || !m_ragdoll->simulated())
    {
        return;
    }

    // The animated poses' model transforms, one pass each (the parts read their joints from them: no chain walked per part).
    model_transforms(m_skeleton, local, m_model);
    model_transforms(m_skeleton, previous_local, m_previous_model);

    // The strengths recover toward 1 (eased: slow at first).
    for (float& strength : m_strength)
    {
        if (strength < 1.0F)
        {
            const float step = (1.0F - m_description.impact_strength) * seconds / std::max(m_description.recovery_time, 1.0e-3F);
            strength = std::min(1.0F, strength + step * (0.5F + strength));
        }
    }

    // One state read per body; the guards: non-finite states, angular speeds, speeds relative to the body, separated joints.
    std::array<physics::RigidBodyState, MAXIMUM_RAGDOLL_PARTS> states{};
    std::array<physics::MassProperties, MAXIMUM_RAGDOLL_PARTS> masses{};
    std::array<Vector3, MAXIMUM_RAGDOLL_PARTS> centers{};
    bool broken = false;
    bool separated = false;
    for (std::uint32_t part = 0; part < parts; ++part)
    {
        states[part] = m_ragdoll->body(part).state();
        if (!finite(states[part].pose.position) || !finite(states[part].linear_velocity) || !finite(states[part].angular_velocity))
        {
            broken = true;
            continue;
        }
        masses[part] = m_ragdoll->body(part).mass_properties();
        centers[part] = states[part].pose.position + rotate(states[part].pose.orientation, masses[part].center_of_mass);
        const float speed = length(states[part].angular_velocity);
        m_clamped_velocity[part] = states[part].angular_velocity;
        if (speed > m_description.maximum_angular_speed)
        {
            m_clamp[part] = 1;
            m_clamped_velocity[part] = states[part].angular_velocity * (m_description.maximum_angular_speed / speed);
        }
    }
    // A part flung by a hit moves faster than any turn of the body could move it; its joint would turn that speed into spin
    // in the next step (a forearm hit by 150 N·s spun at 124 rad/s four steps later with the angular clamp alone): each part's
    // center moves at most as fast relative to the body's center of mass as the body spinning at the largest angular speed
    // would move it there.
    float total_mass = 0.0F;
    Vector3 mass_moment{};
    Vector3 parts_momentum{};
    std::array<Vector3, MAXIMUM_RAGDOLL_PARTS> center_velocities{};
    for (std::uint32_t part = 0; part < parts && !broken; ++part)
    {
        center_velocities[part] = states[part].linear_velocity + cross(states[part].angular_velocity, centers[part] - states[part].pose.position);
        total_mass += masses[part].mass;
        mass_moment = mass_moment + centers[part] * masses[part].mass;
        parts_momentum = parts_momentum + center_velocities[part] * masses[part].mass;
    }
    if (!broken && total_mass > 0.0F)
    {
        const Vector3 body_center = mass_moment * (1.0F / total_mass);
        const Vector3 body_velocity = parts_momentum * (1.0F / total_mass);
        for (std::uint32_t part = 0; part < parts; ++part)
        {
            const Vector3 relative = center_velocities[part] - body_velocity;
            const float limit = m_description.maximum_angular_speed * length(centers[part] - body_center);
            if (length(relative) > limit)
            {
                const Vector3 center_velocity = body_velocity + relative * (limit / length(relative));
                m_clamp[part] = static_cast<std::uint8_t>(m_clamp[part] | 2U);
                m_clamped_linear[part] = center_velocity - cross(m_clamped_velocity[part], centers[part] - states[part].pose.position);
            }
        }
    }
    for (std::uint32_t part = 0; part < parts; ++part)
    {
        m_report.clamped += m_clamp[part] != 0 ? 1U : 0U;
    }
    for (std::uint32_t part = 0; part < parts && !broken; ++part)
    {
        const std::uint32_t parent = m_parents[part];
        if (parent == NO_RAGDOLL_PART)
        {
            continue;
        }
        // The child's joint where the parent body says it should be (its animated offset in the parent's frame).
        const Transform parent_animated = in_world(m_model[m_ragdoll->skeleton_joint(parent)], world);
        const Transform child_animated = in_world(m_model[m_ragdoll->skeleton_joint(part)], world);
        const Vector3 offset = rotate(conjugate(parent_animated.orientation), child_animated.position - parent_animated.position);
        const Vector3 expected = states[parent].pose.position + rotate(states[parent].pose.orientation, offset);
        separated = separated || length(states[part].pose.position - expected) > m_description.separation_limit;
    }
    m_separated_steps = separated ? m_separated_steps + 1 : 0;
    m_reset_requested = broken || m_separated_steps >= m_description.separation_steps;
    if (m_reset_requested)
    {
        log_message(LogSeverity::WARNING, "gfx::animation::RAGDOLL", "a ragdoll is reset to the animated pose: {}",
                    broken ? "a body's state is not finite" : "a joint stayed separated");
        return;
    }

    // The fall: the root part tilted past the limit, or sunk below a fraction of its animated height.
    const Transform root_animated = in_world(m_model[m_ragdoll->skeleton_joint(0)], world);
    if (m_standing_height <= 0.0F)
    {
        m_standing_height = std::max(root_animated.position.y - world.position.y, 1.0e-3F);
    }
    const Vector3 root_up = rotate(states[0].pose.orientation, Vector3{.y = 1.0F});
    const Vector3 animated_up = rotate(root_animated.orientation, Vector3{.y = 1.0F});
    const float tilt = std::acos(std::clamp(dot(root_up, animated_up), -1.0F, 1.0F));
    if (!m_fallen && (tilt > m_description.fall_tilt || states[0].pose.position.y - world.position.y < m_description.fall_height * m_standing_height))
    {
        m_fallen = true;
        m_mode = RagdollMode::PASSIVE;
        log_message(LogSeverity::INFORMATION, "gfx::animation::RAGDOLL", "a ragdoll fell (tilt {:.2f} rad): its controller goes limp", tilt);
    }
    m_report.fallen = m_fallen;
    if (m_mode == RagdollMode::PASSIVE)
    {
        return;
    }

    // Each subtree's mass and center (the parts a joint carries).
    std::array<float, MAXIMUM_RAGDOLL_PARTS> subtree_mass{};
    std::array<Vector3, MAXIMUM_RAGDOLL_PARTS> subtree_moment{};
    for (std::uint32_t part = 0; part < parts; ++part)
    {
        for (std::uint32_t ancestor = part; ancestor != NO_RAGDOLL_PART; ancestor = m_parents[ancestor])
        {
            subtree_mass[ancestor] += masses[part].mass;
            subtree_moment[ancestor] = subtree_moment[ancestor] + centers[part] * masses[part].mass;
        }
    }
    const auto subtree_center = [&](std::uint32_t part) noexcept -> Vector3 {
        return subtree_mass[part] > 0.0F ? subtree_moment[part] * (1.0F / subtree_mass[part]) : states[part].pose.position;
    };
    // A part's inertia tensor about its joint (its frame's origin), divided among the muscles meeting at it: its own, and the
    // parts below it as masses riding at its children's joints (what turning it drags along; their own turns are their
    // muscles') — reduced masses m M / (m + M), since the joints drag them only as far as the part itself is held (the root is
    // free: with the whole masses its gains came out four times too stiff and it oscillated, doubling every step). A little
    // added to every axis keeps it invertible.
    const auto joint_inertia_share = [&](std::uint32_t part) noexcept -> Matrix3 {
        const Vector3 pivot = states[part].pose.position;
        Matrix3 inertia = inertia_about_pivot(masses[part], states[part].pose.orientation, centers[part], pivot) + Matrix3::identity() * 1.0e-6F;
        for (std::uint32_t child = 0; child < parts; ++child)
        {
            if (m_parents[child] == part)
            {
                const float reduced = subtree_mass[child] * masses[part].mass / std::max(subtree_mass[child] + masses[part].mass, 1.0e-6F);
                inertia = inertia + point_inertia(reduced, states[child].pose.position - pivot);
            }
        }
        return inertia * (1.0F / static_cast<float>(m_connections[part]));
    };

    // Stable PD per part relative to its parent with gains proportional to the pair's reduced inertia tensor, each side its
    // share: I = (I_child⁻¹ + I_parent⁻¹)⁻¹, kp = I ω², kd = 2 ζ ω I, so the stable denominator 1 + Δt kd I⁻¹ is the number
    // 1 + 2 ζ ω Δt and every axis is damped by its own inertia: τ = I (ω² (e − Δt ω_rel) − 2 ζ ω (ω_rel − ω*)) / (1 + 2 ζ ω Δt),
    // plus the weight of the parts below the joint carried; |τ| ≤ strength.
    for (std::uint32_t part = 0; part < parts; ++part)
    {
        const std::uint32_t parent = m_parents[part];
        if (parent == NO_RAGDOLL_PART)
        {
            continue;
        }
        const JointIndex joint = m_ragdoll->skeleton_joint(part);
        const JointIndex parent_joint = m_ragdoll->skeleton_joint(parent);
        const Transform child_now = in_world(m_model[joint], world);
        const Transform parent_now = in_world(m_model[parent_joint], world);
        const Transform child_before = in_world(m_previous_model[joint], world);
        const Transform parent_before = in_world(m_previous_model[parent_joint], world);
        const Quaternion relative_target = normalized(conjugate(parent_now.orientation) * child_now.orientation);
        const Quaternion relative_before = normalized(conjugate(parent_before.orientation) * child_before.orientation);
        const Quaternion& parent_orientation = states[parent].pose.orientation;

        // The error as a world rotation vector; the target's relative angular velocity in world space.
        const Quaternion wanted = normalized(parent_orientation * relative_target);
        const Vector3 error = rotation_vector_of(normalized(wanted * conjugate(states[part].pose.orientation)));
        const Vector3 target_velocity = rotate(parent_orientation, rotation_vector_of(normalized(relative_target * conjugate(relative_before))) * (1.0F / seconds));
        const Vector3 relative_velocity = states[part].angular_velocity - states[parent].angular_velocity;
        m_report.largest_error = std::max(m_report.largest_error, length(error));

        // Gains from the frequency and the damping ratio on the pair's reduced inertia tensor.
        const MuscleSettings& muscle = m_muscles[part];
        const Matrix3 inertia = inverse(inverse(joint_inertia_share(part)) + inverse(joint_inertia_share(parent)));
        // At most a fraction of the step rate: at 6 Hz on 60 Hz steps a forearm hit hard kept oscillating against its elbow at
        // up to 162 rad/s on the reference backend (3 Hz: 38 rad/s), the explicit torques outpacing the parts they turn.
        const float omega = TWO_PI * std::min(muscle.frequency, m_description.muscle_frequency_limit / seconds);
        const float damping_rate = 2.0F * muscle.damping_ratio * omega;
        // The weight of the parts below the joint, carried about it.
        const Vector3 carried = cross(subtree_center(part) - states[part].pose.position, m_description.gravity * -subtree_mass[part]);
        Vector3 torque = inertia * ((error - relative_velocity * seconds) * (omega * omega) - (relative_velocity - target_velocity) * damping_rate)
                             * (1.0F / (1.0F + seconds * damping_rate))
                         + carried;
        const float limit = muscle.strength * m_strength[part];
        const float magnitude = length(torque);
        if (magnitude > limit)
        {
            torque = torque * (limit / magnitude);
            ++m_report.saturated;
        }
        // On the child, the opposite on the parent: internal, momentum kept.
        m_torques[part] = m_torques[part] + torque;
        m_torques[parent] = m_torques[parent] - torque;
    }

    // The root assist (off by default, a labelled assist). The body's weight is carried at the root's center of mass (with the
    // torque of that weight about it), as the muscles carry theirs from the root out. The springs toward the root's animated
    // place and orientation act on the whole body as a uniform field: one linear and one angular acceleration from the body's
    // momentum, mass and inertia tensor about its center (stable PD: gains proportional to them), each part receiving its own
    // mass's and inertia's share — no part is pushed against its neighbours, so the whole body's gains stay stable however
    // light the root is (on the root alone they turned a 70 kg body with the pelvis's 0.03 kg·m² and could not stop a stagger).
    const float body_mass = subtree_mass[0];
    // The balance left: the assist's force and torque scaled by it (a character hit often carries less of its weight).
    const float assist_force = m_description.root_assist_force * m_balance;
    const float assist_torque = m_description.root_assist_torque * m_balance;
    const bool pushes = assist_force > 0.0F;
    const bool turns = assist_torque > 0.0F;
    if ((pushes || turns) && body_mass > 0.0F)
    {
        const Vector3 body_center = subtree_center(0);
        std::array<Matrix3, MAXIMUM_RAGDOLL_PARTS> own_inertia{};
        Matrix3 body_inertia = Matrix3::identity() * 1.0e-6F;
        Vector3 momentum{};
        Vector3 angular_momentum{};
        for (std::uint32_t part = 0; part < parts; ++part)
        {
            const Matrix3 rotation = Matrix3::from_rotation(states[part].pose.orientation);
            own_inertia[part] = rotation * masses[part].inertia * transpose(rotation);
            const Vector3 offset = centers[part] - body_center;
            const Vector3 velocity = states[part].linear_velocity + cross(states[part].angular_velocity, centers[part] - states[part].pose.position);
            body_inertia = body_inertia + own_inertia[part] + point_inertia(masses[part].mass, offset);
            momentum = momentum + velocity * masses[part].mass;
            angular_momentum = angular_momentum + own_inertia[part] * states[part].angular_velocity + cross(offset, velocity * masses[part].mass);
        }
        const Vector3 body_velocity = momentum * (1.0F / body_mass);
        const Vector3 body_spin = inverse(body_inertia) * angular_momentum;
        Vector3 linear{};
        Vector3 angular{};
        if (pushes)
        {
            // The weight at the root (at most the assist's force), the rest for the spring.
            Vector3 weight = m_description.gravity * -body_mass;
            if (length(weight) > assist_force)
            {
                weight = normalized(weight) * assist_force;
            }
            m_forces[0] = weight;
            const float omega = TWO_PI * m_description.root_position_frequency;
            const Vector3 gap = root_animated.position - states[0].pose.position;
            linear = ((gap - body_velocity * seconds) * (omega * omega) - body_velocity * (2.0F * omega)) * (1.0F / (1.0F + seconds * 2.0F * omega));
            const float available = std::max(assist_force - length(weight), 0.0F);
            if (length(linear) * body_mass > available)
            {
                linear = linear * (available / (length(linear) * body_mass));
            }
        }
        if (turns)
        {
            const float omega = TWO_PI * m_description.root_orientation_frequency;
            const Vector3 error = rotation_vector_of(normalized(root_animated.orientation * conjugate(states[0].pose.orientation)));
            angular = ((error - body_spin * seconds) * (omega * omega) - body_spin * (2.0F * omega)) * (1.0F / (1.0F + seconds * 2.0F * omega));
            const float size = length(body_inertia * angular);
            if (size > assist_torque)
            {
                angular = angular * (assist_torque / size);
            }
            if (pushes)
            {
                Vector3 carried = cross(body_center - centers[0], m_description.gravity * -body_mass);
                if (length(carried) > assist_torque)
                {
                    carried = normalized(carried) * assist_torque;
                }
                m_torques[0] = m_torques[0] + carried;
            }
        }
        for (std::uint32_t part = 0; part < parts; ++part)
        {
            m_forces[part] = m_forces[part] + (linear + cross(angular, centers[part] - body_center)) * masses[part].mass;
            m_torques[part] = m_torques[part] + own_inertia[part] * angular;
        }
    }
}

void
ActiveRagdollController::apply(std::span<const SoaJointTransform> local,
                               const Transform& world)
{
    // A reset teleports the bodies to the animated pose at rest; otherwise the torques, the clamps and the assist.
    const std::uint32_t parts = m_ragdoll->part_count();
    if (m_reset_requested)
    {
        for (std::uint32_t part = 0; part < parts; ++part)
        {
            physics::RigidBody& body = m_ragdoll->body(part);
            body.set_pose(animated_world(m_skeleton, local, m_ragdoll->skeleton_joint(part), world));
            body.set_linear_velocity({});
            body.set_angular_velocity({});
        }
        m_reset_requested = false;
        m_separated_steps = 0;
        m_report.reset = true;
        return;
    }
    for (std::uint32_t part = 0; part < parts; ++part)
    {
        physics::RigidBody& body = m_ragdoll->body(part);
        if ((m_clamp[part] & 1U) != 0)
        {
            body.set_angular_velocity(m_clamped_velocity[part]);
        }
        if ((m_clamp[part] & 2U) != 0)
        {
            body.set_linear_velocity(m_clamped_linear[part]);
        }
        if (length(m_torques[part]) > 0.0F)
        {
            body.apply_torque(m_torques[part]);
        }
    }
    // Clamps are one-off (held torques are re-applied on the steps between computations; stale speeds are not).
    std::ranges::fill(m_clamp, std::uint8_t{0});
    for (std::uint32_t part = 0; part < parts; ++part)
    {
        if (length(m_forces[part]) > 0.0F)
        {
            m_ragdoll->body(part).apply_force(m_forces[part]);
        }
    }
}

auto
ActiveRagdollController::hit(std::uint32_t part,
                             Vector3 point,
                             Vector3 impulse) -> RagdollHit
{
    // The impulse, then the hit part weakened to the impact strength and its neighbours less by their distance in parts.
    m_ragdoll->apply_hit(part, point, impulse);
    const std::uint32_t parts = m_ragdoll->part_count();
    for (std::uint32_t other = 0; other < parts && part < parts; ++other)
    {
        std::uint32_t distance = 0;
        bool related = false;
        // The distance up the part tree from either side to the other.
        for (std::uint32_t walk = other, steps = 0; walk != NO_RAGDOLL_PART; walk = m_parents[walk], ++steps)
        {
            if (walk == part)
            {
                distance = steps;
                related = true;
                break;
            }
        }
        for (std::uint32_t walk = part, steps = 0; !related && walk != NO_RAGDOLL_PART; walk = m_parents[walk], ++steps)
        {
            if (walk == other)
            {
                distance = steps;
                related = true;
            }
        }
        if (!related)
        {
            continue;
        }
        const float falloff = std::pow(m_description.impact_falloff, static_cast<float>(distance));
        const float weakened = 1.0F - (1.0F - m_description.impact_strength) * falloff;
        m_strength[other] = std::min(m_strength[other], weakened);
    }
    const float size = length(impulse);
    return {.part = part, .direction = size > 0.0F ? impulse * (1.0F / size) : Vector3{}, .impulse = size};
}

auto
ActiveRagdollController::torque(std::uint32_t part) const noexcept -> Vector3
{
    return part < m_torques.size() ? m_torques[part] : Vector3{};
}

auto
ActiveRagdollController::force(std::uint32_t part) const noexcept -> Vector3
{
    return part < m_forces.size() ? m_forces[part] : Vector3{};
}

auto
ActiveRagdollController::strength(std::uint32_t part) const noexcept -> float
{
    return part < m_strength.size() ? m_strength[part] : 0.0F;
}

void
ActiveRagdollController::set_mode(RagdollMode mode) noexcept
{
    m_mode = mode;
}

void
ActiveRagdollController::recover() noexcept
{
    m_mode = RagdollMode::ACTIVE;
    m_fallen = false;
    std::ranges::fill(m_strength, 1.0F);
}

void
ActiveRagdollController::set_balance(float balance) noexcept
{
    // NaN counts as none.
    m_balance = balance >= 0.0F ? std::min(balance, 1.0F) : 0.0F;
}

void
RagdollSystem::before_step(std::span<RagdollEntry> entries,
                           float seconds)
{
    // Torques computed in parallel (each controller touches only itself), then recorded in entry order.
    PROFILE_SCOPE("Animation: ragdoll controllers");
    const std::uint64_t step = m_steps++;
    const auto compute = [&](std::uint32_t begin, std::uint32_t end) {
        for (std::uint32_t index = begin; index < end; ++index)
        {
            RagdollEntry& entry = entries[index];
            const std::uint32_t interval = std::max(entry.update_interval, 1U);
            if (step % interval == index % interval)
            {
                entry.controller->compute(entry.previous_local, entry.local, entry.world, seconds * static_cast<float>(interval));
            }
        }
    };
    for_each_range(m_scheduler, static_cast<std::uint32_t>(entries.size()), 2, compute);
    for (RagdollEntry& entry : entries)
    {
        entry.controller->apply(entry.local, entry.world);
    }
}

} // namespace gfx::animation
