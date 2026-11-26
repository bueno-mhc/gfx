// The solvers: two-bone (analytic), FABRIK (positions, then rotations rebuilt and limited joint by joint), full body (damped
// weighted least squares with adaptive damping on fixed-size matrices); limits, targets, weight springs.
module gfx.animation.inverse_kinematics;

import std;
import gfx.core.math;
import gfx.animation.enums;
import gfx.animation.handles;
import gfx.animation.runtime;

namespace gfx::animation
{

namespace
{

constexpr float PI = 3.14159265F;

/// Radians within which a rotation counts as on its limit (a projected rotation projects onto itself, not limited again).
constexpr float LIMIT_TOLERANCE = 1.0e-4F;

/// @p parent then @p child (translation, rotation, scale; exact for uniform scales).
auto
compose(const JointTransform& parent,
        const JointTransform& child) noexcept -> JointTransform
{
    return {.translation = parent.translation + rotate(parent.rotation, component_multiply(parent.scale, child.translation)),
            .rotation = normalized(parent.rotation * child.rotation),
            .scale = component_multiply(parent.scale, child.scale)};
}

/// The rotation vector (axis × angle) of @p rotation, the shorter way.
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

/// The rotation of the rotation vector @p vector.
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

/// The angle between two vectors (radians, 0 to π).
auto
angle_between(Vector3 first,
              Vector3 second) noexcept -> float
{
    return std::atan2(length(cross(first, second)), dot(first, second));
}

/// The parent's model transform of @p joint (the identity for a root).
auto
parent_transform(const SkeletonView& skeleton,
                 std::span<const SoaJointTransform> local,
                 JointIndex joint) noexcept -> JointTransform
{
    const JointIndex parent = skeleton.parents()[joint];
    return parent == NO_PARENT_JOINT ? JointTransform{} : model_transform(skeleton, local, parent);
}

/// The local rotation giving model rotation @p model under a parent of model rotation @p parent.
auto
local_rotation(const Quaternion& parent,
               const Quaternion& model) noexcept -> Quaternion
{
    return normalized(conjugate(parent) * model);
}

/// Solves the symmetric positive definite @p size × @p size system A x = b in place (Cholesky); false if it is not.
template<std::size_t CAPACITY>
auto
cholesky_solve(std::array<double, CAPACITY * CAPACITY>& matrix,
               std::array<double, CAPACITY>& vector,
               std::size_t size) noexcept -> bool
{
    for (std::size_t column = 0; column < size; ++column)
    {
        double diagonal = matrix[column * CAPACITY + column];
        for (std::size_t inner = 0; inner < column; ++inner)
        {
            diagonal -= matrix[column * CAPACITY + inner] * matrix[column * CAPACITY + inner];
        }
        if (diagonal <= 1.0e-18)
        {
            return false;
        }
        const double root = std::sqrt(diagonal);
        matrix[column * CAPACITY + column] = root;
        for (std::size_t row = column + 1; row < size; ++row)
        {
            double value = matrix[row * CAPACITY + column];
            for (std::size_t inner = 0; inner < column; ++inner)
            {
                value -= matrix[row * CAPACITY + inner] * matrix[column * CAPACITY + inner];
            }
            matrix[row * CAPACITY + column] = value / root;
        }
    }
    for (std::size_t row = 0; row < size; ++row)
    {
        double value = vector[row];
        for (std::size_t inner = 0; inner < row; ++inner)
        {
            value -= matrix[row * CAPACITY + inner] * vector[inner];
        }
        vector[row] = value / matrix[row * CAPACITY + row];
    }
    for (std::size_t row = size; row-- > 0;)
    {
        double value = vector[row];
        for (std::size_t inner = row + 1; inner < size; ++inner)
        {
            value -= matrix[inner * CAPACITY + row] * vector[inner];
        }
        vector[row] = value / matrix[row * CAPACITY + row];
    }
    return true;
}

} // namespace

// ================================================================================================= Limits and transforms

auto
swing_twist(const Quaternion& rotation,
            Vector3 axis) noexcept -> std::pair<Quaternion, Quaternion>
{
    const Vector3 vector{.x = rotation.x, .y = rotation.y, .z = rotation.z};
    const Vector3 projected = axis * dot(vector, axis);
    Quaternion twist{.x = projected.x, .y = projected.y, .z = projected.z, .w = rotation.w};
    const float size = std::sqrt(dot(twist, twist));
    twist = size < 1.0e-9F ? Quaternion{} : Quaternion{.x = twist.x / size, .y = twist.y / size, .z = twist.z / size, .w = twist.w / size};
    return {normalized(rotation * conjugate(twist)), twist};
}

auto
project_onto_limit(const Quaternion& rotation,
                   const Quaternion& rest,
                   const JointLimit& limit,
                   bool& limited) noexcept -> Quaternion
{
    if (limit.kind == JointLimitKind::NONE)
    {
        return rotation;
    }
    const Vector3 axis = normalized(limit.axis);
    const Quaternion relative = normalized(conjugate(rest) * rotation);
    auto [swing, twist] = swing_twist(relative, axis);
    const Vector3 twist_vector{.x = twist.x, .y = twist.y, .z = twist.z};
    const float twist_angle = 2.0F * std::atan2(dot(twist_vector, axis), twist.w);
    const float wrapped = twist_angle > PI ? twist_angle - 2.0F * PI : twist_angle < -PI ? twist_angle + 2.0F * PI : twist_angle;
    const float clamped = std::clamp(wrapped, limit.minimum, limit.maximum);
    if (limit.kind == JointLimitKind::HINGE)
    {
        // Only the rotation about the axis remains, within its range.
        limited = limited || std::abs(clamped - wrapped) > LIMIT_TOLERANCE || rotation_angle(swing) > 1.0e-4F;
        return normalized(rest * Quaternion::from_axis_angle(axis, clamped));
    }
    // The swing within the cone, the twist within its range.
    const float swing_angle = rotation_angle(swing);
    if (swing_angle > limit.swing + LIMIT_TOLERANCE)
    {
        const Vector3 swing_axis = normalized(Vector3{.x = swing.x, .y = swing.y, .z = swing.z});
        swing = Quaternion::from_axis_angle(swing_axis, limit.swing * (swing.w < 0.0F ? -1.0F : 1.0F));
        limited = true;
    }
    limited = limited || std::abs(clamped - wrapped) > LIMIT_TOLERANCE;
    return normalized(rest * (swing * Quaternion::from_axis_angle(axis, clamped)));
}

auto
model_transform(const SkeletonView& skeleton,
                std::span<const SoaJointTransform> local,
                JointIndex joint) noexcept -> JointTransform
{
    std::array<JointIndex, MAXIMUM_JOINTS> path{};
    std::size_t count = 0;
    for (JointIndex current = joint; current != NO_PARENT_JOINT && count < path.size(); current = skeleton.parents()[current])
    {
        path[count++] = current;
    }
    JointTransform model{};
    while (count > 0)
    {
        model = compose(model, pose_joint(local, path[--count]));
    }
    return model;
}

void
model_transforms(const SkeletonView& skeleton,
                 std::span<const SoaJointTransform> local,
                 std::span<JointTransform> model) noexcept
{
    // Parents come before their children: each joint composed onto its parent's (a root onto the identity).
    const std::span<const JointIndex> parents = skeleton.parents();
    const std::size_t count = std::min<std::size_t>(skeleton.joint_count(), model.size());
    for (std::size_t joint = 0; joint < count; ++joint)
    {
        const JointIndex parent = parents[joint];
        model[joint] = compose(parent == NO_PARENT_JOINT ? JointTransform{} : model[parent], pose_joint(local, static_cast<JointIndex>(joint)));
    }
}

// ================================================================================================= Two bones

auto
TwoBoneSolver::solve(const SkeletonView& skeleton,
                     std::span<SoaJointTransform> local,
                     std::span<const EffectorTarget> targets,
                     float weight) const noexcept -> SolveResult
{
    const TwoBoneDescription& chain = m_description;
    if (targets.empty() || weight <= 0.0F || skeleton.parents()[chain.middle] != chain.root || skeleton.parents()[chain.end] != chain.middle)
    {
        return {};
    }
    const EffectorTarget& target = targets[0];
    const JointTransform base = parent_transform(skeleton, local, chain.root);
    const JointTransform root_local = pose_joint(local, chain.root);
    const JointTransform middle_local = pose_joint(local, chain.middle);
    const JointTransform end_local = pose_joint(local, chain.end);
    const JointTransform root = compose(base, root_local);
    const JointTransform middle = compose(root, middle_local);
    const JointTransform end = compose(middle, end_local);
    const Vector3 a = root.translation;
    const Vector3 b = middle.translation;
    const Vector3 c = end.translation;
    const Vector3 goal = c + (target.position - c) * std::clamp(target.position_weight, 0.0F, 1.0F);
    const float upper = length(b - a);
    const float lower = length(c - b);
    if (upper < 1.0e-6F || lower < 1.0e-6F)
    {
        return {};
    }

    // The reach: eased over the last `softness` meters, within what the chain spans.
    SolveResult result;
    const float total = upper + lower;
    const float distance = length(goal - a);
    float reach = distance;
    if (chain.softness > 0.0F && distance > total - chain.softness)
    {
        const float hard = total - chain.softness;
        reach = hard + chain.softness * (1.0F - std::exp(-(distance - hard) / chain.softness));
        result.limited = true;
    }
    reach = std::clamp(reach, std::abs(upper - lower) + 1.0e-5F, total - 1.0e-5F);

    // The middle joint bent to the interior angle the law of cosines gives (within the bend limits).
    const float current_interior = angle_between(a - b, c - b);
    float interior = std::acos(std::clamp((upper * upper + lower * lower - reach * reach) / (2.0F * upper * lower), -1.0F, 1.0F));
    const float bend = std::clamp(PI - interior, chain.minimum_bend, chain.maximum_bend);
    if (std::abs((PI - interior) - bend) > 1.0e-5F)
    {
        result.limited = true;
        interior = PI - bend;
    }
    Vector3 axis = cross(a - b, c - b);
    if (length(axis) < 1.0e-6F)
    {
        // A straight chain: bend toward the pole, else about an axis across the chain.
        const Vector3 along = normalized(c - a);
        axis = chain.pole ? cross(*chain.pole - a, along) : cross(along, std::abs(along.y) < 0.9F ? Vector3{.y = 1.0F} : Vector3{.x = 1.0F});
        if (length(axis) < 1.0e-6F)
        {
            axis = cross(along, Vector3{.z = 1.0F});
        }
    }
    axis = normalized(axis);
    const Quaternion bend_rotation = Quaternion::from_axis_angle(axis, interior - current_interior);
    const Vector3 bent_end = b + rotate(bend_rotation, c - b);

    // The root turned so the end points at the goal, then about that line toward the pole.
    Quaternion aim{};
    if (length(goal - a) > 1.0e-6F && length(bent_end - a) > 1.0e-6F)
    {
        aim = Quaternion::from_rotation_between(normalized(bent_end - a), normalized(goal - a));
    }
    Quaternion swivel{};
    if (chain.pole && length(goal - a) > 1.0e-6F)
    {
        const Vector3 direction = normalized(goal - a);
        const Vector3 aimed_middle = rotate(aim, b - a);
        const Vector3 middle_side = aimed_middle - direction * dot(aimed_middle, direction);
        const Vector3 pole_side = (*chain.pole - a) - direction * dot(*chain.pole - a, direction);
        if (length(middle_side) > 1.0e-6F && length(pole_side) > 1.0e-6F)
        {
            swivel = Quaternion::from_axis_angle(direction, std::atan2(dot(cross(middle_side, pole_side), direction), dot(middle_side, pole_side)));
        }
    }
    const Quaternion turn = normalized(swivel * aim);
    const Quaternion root_rotation = normalized(turn * root.rotation);
    const Quaternion middle_rotation = normalized(turn * bend_rotation * middle.rotation);
    Quaternion end_rotation = normalized(turn * bend_rotation * end.rotation);
    if (target.orientation && target.orientation_weight > 0.0F)
    {
        end_rotation = interpolate(end_rotation, *target.orientation, std::clamp(target.orientation_weight, 0.0F, 1.0F));
    }

    // The locals, by the weight.
    const float amount = std::clamp(weight, 0.0F, 1.0F);
    JointTransform solved_root = root_local;
    JointTransform solved_middle = middle_local;
    JointTransform solved_end = end_local;
    solved_root.rotation = interpolate(root_local.rotation, local_rotation(base.rotation, root_rotation), amount);
    solved_middle.rotation = interpolate(middle_local.rotation, local_rotation(root_rotation, middle_rotation), amount);
    solved_end.rotation = interpolate(end_local.rotation, local_rotation(middle_rotation, end_rotation), amount);
    set_pose_joint(local, chain.root, solved_root);
    set_pose_joint(local, chain.middle, solved_middle);
    set_pose_joint(local, chain.end, solved_end);

    const Vector3 reached = compose(compose(compose(base, solved_root), solved_middle), solved_end).translation;
    result.error = length(target.position - reached);
    result.reached = result.error <= chain.tolerance;
    result.iterations = 1;
    return result;
}

// ================================================================================================= FABRIK

auto
FabrikSolver::solve(const SkeletonView& skeleton,
                    std::span<SoaJointTransform> local,
                    std::span<const EffectorTarget> targets,
                    float weight) const noexcept -> SolveResult
{
    const FabrikDescription& chain = m_description;
    const std::uint32_t count = std::min<std::uint32_t>(chain.joint_count, MAXIMUM_FABRIK_JOINTS);
    if (targets.empty() || weight <= 0.0F || count < 2)
    {
        return {};
    }
    for (std::uint32_t index = 1; index < count; ++index)
    {
        if (skeleton.parents()[chain.joints[index]] != chain.joints[index - 1])
        {
            return {};
        }
    }

    // The chain's model transforms, positions, lengths; the originals kept for the weight.
    std::array<JointTransform, MAXIMUM_FABRIK_JOINTS> locals{};
    std::array<JointTransform, MAXIMUM_FABRIK_JOINTS> originals{};
    std::array<JointTransform, MAXIMUM_FABRIK_JOINTS> models{};
    std::array<Vector3, MAXIMUM_FABRIK_JOINTS> positions{};
    std::array<float, MAXIMUM_FABRIK_JOINTS> lengths{};
    const JointTransform base = parent_transform(skeleton, local, chain.joints[0]);
    for (std::uint32_t index = 0; index < count; ++index)
    {
        locals[index] = pose_joint(local, chain.joints[index]);
        originals[index] = locals[index];
        models[index] = compose(index == 0 ? base : models[index - 1], locals[index]);
        positions[index] = models[index].translation;
    }
    float total = 0.0F;
    for (std::uint32_t index = 0; index + 1 < count; ++index)
    {
        lengths[index] = length(positions[index + 1] - positions[index]);
        total += lengths[index];
    }
    const EffectorTarget& target = targets[0];
    const Vector3 goal = positions[count - 1] + (target.position - positions[count - 1]) * std::clamp(target.position_weight, 0.0F, 1.0F);
    const Vector3 anchor = positions[0];

    // Iterations: positions by passes, then rotations rebuilt, limited, and the positions recomputed from them.
    SolveResult result;
    const auto rebuild = [&] {
        for (std::uint32_t index = 0; index + 1 < count; ++index)
        {
            const JointTransform& parent = index == 0 ? base : models[index - 1];
            const Vector3 current = rotate(models[index].rotation, component_multiply(models[index].scale, locals[index + 1].translation));
            const Vector3 desired = positions[index + 1] - positions[index];
            if (length(current) > 1.0e-7F && length(desired) > 1.0e-7F)
            {
                const Quaternion turned = normalized(Quaternion::from_rotation_between(normalized(current), normalized(desired)) * models[index].rotation);
                locals[index].rotation = project_onto_limit(local_rotation(parent.rotation, turned), skeleton.rest_transform(chain.joints[index]).rotation,
                                                            chain.limits[index], result.limited);
            }
            models[index] = compose(parent, locals[index]);
            models[index + 1] = compose(models[index], locals[index + 1]);
            positions[index + 1] = models[index + 1].translation;
        }
    };
    for (std::uint32_t iteration = 0; iteration < chain.iterations; ++iteration)
    {
        if (length(positions[count - 1] - goal) <= chain.tolerance)
        {
            break;
        }
        ++result.iterations;
        positions[count - 1] = goal;
        for (std::uint32_t index = count - 1; index-- > 0;)
        {
            const Vector3 direction = positions[index] - positions[index + 1];
            positions[index] = positions[index + 1] + (length(direction) > 1.0e-7F ? normalized(direction) : Vector3{.y = -1.0F}) * lengths[index];
        }
        positions[0] = anchor;
        for (std::uint32_t index = 0; index + 1 < count; ++index)
        {
            const Vector3 direction = positions[index + 1] - positions[index];
            positions[index + 1] = positions[index] + (length(direction) > 1.0e-7F ? normalized(direction) : Vector3{.y = 1.0F}) * lengths[index];
            if (chain.collision != nullptr)
            {
                positions[index + 1] = chain.collision->push_out(positions[index + 1], chain.collision_radius);
            }
        }
        rebuild();
    }
    if (result.iterations == 0)
    {
        rebuild();
    }

    // Limited chains: FABRIK's passes put the bending on the last joints, which their limits cap, and its passes do not move
    // it to the joints that still have room. Damped least squares over the chain's joints follows (the full-body solver's
    // iterations, limits projected after each), from FABRIK's limited pose, until the goal is reached or no step helps.
    const bool limited_chain =
        std::ranges::any_of(std::span{chain.limits}.first(count), [](const JointLimit& limit) { return limit.kind != JointLimitKind::NONE; });
    if (limited_chain && length(positions[count - 1] - goal) > chain.tolerance)
    {
        for (std::uint32_t index = 0; index < count; ++index)
        {
            set_pose_joint(local, chain.joints[index], locals[index]);
        }
        FullBodyDescription refinement{.joint_count = count - 1, .effector_count = 1, .iterations = chain.iterations, .tolerance = chain.tolerance};
        for (std::uint32_t index = 0; index + 1 < count; ++index)
        {
            refinement.joints[index] = chain.joints[index];
            refinement.limits[index] = chain.limits[index];
        }
        refinement.effectors[0] = chain.joints[count - 1];
        const EffectorTarget refined_goal{.position = goal};
        const SolveResult refined = FullBodySolver{refinement}.solve(skeleton, local, std::span{&refined_goal, 1}, 1.0F);
        result.iterations += refined.iterations;
        result.limited = result.limited || refined.limited;
        for (std::uint32_t index = 0; index < count; ++index)
        {
            locals[index] = pose_joint(local, chain.joints[index]);
        }
    }

    // The locals, by the weight.
    const float amount = std::clamp(weight, 0.0F, 1.0F);
    for (std::uint32_t index = 0; index < count; ++index)
    {
        JointTransform blended = originals[index];
        blended.rotation = interpolate(originals[index].rotation, locals[index].rotation, amount);
        set_pose_joint(local, chain.joints[index], blended);
    }
    if (target.orientation && target.orientation_weight > 0.0F)
    {
        // The last joint turned toward the orientation in model space.
        const JointTransform parent = parent_transform(skeleton, local, chain.joints[count - 1]);
        JointTransform last = pose_joint(local, chain.joints[count - 1]);
        const Quaternion model = interpolate(normalized(parent.rotation * last.rotation), *target.orientation, std::clamp(target.orientation_weight * amount, 0.0F, 1.0F));
        last.rotation = local_rotation(parent.rotation, model);
        set_pose_joint(local, chain.joints[count - 1], last);
    }
    result.error = length(target.position - model_transform(skeleton, local, chain.joints[count - 1]).translation);
    result.reached = result.error <= chain.tolerance;
    static_cast<void>(total);
    return result;
}

// ================================================================================================= Look-at

auto
LookAtSolver::solve(const SkeletonView& skeleton,
                    std::span<SoaJointTransform> local,
                    std::span<const EffectorTarget> targets,
                    float weight) const noexcept -> SolveResult
{
    const LookAtDescription& chain = m_description;
    const std::uint32_t count = std::min<std::uint32_t>(chain.joint_count, MAXIMUM_LOOK_AT_JOINTS);
    if (targets.empty() || weight <= 0.0F || count == 0)
    {
        return {};
    }
    const EffectorTarget& target = targets[0];
    const JointIndex last = chain.joints[count - 1];
    const Vector3 forward = normalized(chain.forward);
    if (length(forward) < 0.5F)
    {
        return {};
    }
    std::array<JointTransform, MAXIMUM_LOOK_AT_JOINTS> originals{};
    for (std::uint32_t index = 0; index < count; ++index)
    {
        originals[index] = pose_joint(local, chain.joints[index]);
    }

    // Joint after joint: the direction toward the target (limited to the angle from where the last joint looked before the
    // solve) measured from the current pose; the joint takes its fraction of the turn to it.
    SolveResult result;
    const Vector3 original = rotate(model_transform(skeleton, local, last).rotation, forward);
    for (std::uint32_t index = 0; index < count; ++index)
    {
        const JointTransform eye = model_transform(skeleton, local, last);
        const Vector3 looking = rotate(eye.rotation, forward);
        const Vector3 toward = target.position - eye.translation;
        if (length(toward) < 1.0e-6F)
        {
            break;
        }
        Vector3 desired = normalized(toward);
        const Quaternion whole = Quaternion::from_rotation_between(original, desired);
        if (rotation_angle(whole) > chain.maximum_angle)
        {
            const Vector3 axis{.x = whole.x, .y = whole.y, .z = whole.z};
            if (length(axis) > 1.0e-7F)
            {
                desired = rotate(Quaternion::from_axis_angle(normalized(axis), chain.maximum_angle), original);
                result.limited = true;
            }
        }
        const Quaternion turn = Quaternion::from_rotation_between(looking, desired);
        const float share = std::clamp(chain.weights[index], 0.0F, 1.0F) * std::clamp(target.position_weight, 0.0F, 1.0F);
        const Quaternion part = interpolate(Quaternion{}, turn, share);
        const JointIndex joint = chain.joints[index];
        const JointTransform parent = parent_transform(skeleton, local, joint);
        const JointTransform model = compose(parent, pose_joint(local, joint));
        JointTransform updated = pose_joint(local, joint);
        updated.rotation = local_rotation(parent.rotation, normalized(part * model.rotation));
        set_pose_joint(local, joint, updated);
        result.iterations = index + 1;
    }

    // The locals, by the weight; what is left of the turn.
    const float amount = std::clamp(weight, 0.0F, 1.0F);
    for (std::uint32_t index = 0; index < count; ++index)
    {
        JointTransform blended = originals[index];
        blended.rotation = interpolate(originals[index].rotation, pose_joint(local, chain.joints[index]).rotation, amount);
        set_pose_joint(local, chain.joints[index], blended);
    }
    const JointTransform eye = model_transform(skeleton, local, last);
    const Vector3 toward = target.position - eye.translation;
    result.error = length(toward) > 1.0e-6F ? angle_between(rotate(eye.rotation, forward), toward) : 0.0F;
    result.reached = result.error <= 1.0e-3F;
    return result;
}

// ================================================================================================= Full body

auto
FullBodySolver::solve(const SkeletonView& skeleton,
                      std::span<SoaJointTransform> local,
                      std::span<const EffectorTarget> targets,
                      float weight) const noexcept -> SolveResult
{
    constexpr std::size_t ROWS = 6 * MAXIMUM_FULL_BODY_EFFECTORS;
    constexpr std::size_t COLUMNS = 3 * MAXIMUM_FULL_BODY_JOINTS + 3;
    const FullBodyDescription& problem = m_description;
    const std::uint32_t joint_count = std::min<std::uint32_t>(problem.joint_count, MAXIMUM_FULL_BODY_JOINTS);
    const std::uint32_t effector_count = std::min({problem.effector_count, MAXIMUM_FULL_BODY_EFFECTORS, static_cast<std::uint32_t>(targets.size())});
    if (weight <= 0.0F || joint_count == 0 || effector_count == 0)
    {
        return {};
    }

    // Which effectors each joint moves (an effector moves with every ancestor and itself).
    std::array<std::array<bool, MAXIMUM_FULL_BODY_EFFECTORS>, MAXIMUM_FULL_BODY_JOINTS> moves{};
    for (std::uint32_t joint = 0; joint < joint_count; ++joint)
    {
        for (std::uint32_t effector = 0; effector < effector_count; ++effector)
        {
            for (JointIndex current = problem.effectors[effector]; current != NO_PARENT_JOINT; current = skeleton.parents()[current])
            {
                if (current == problem.joints[joint])
                {
                    moves[joint][effector] = true;
                    break;
                }
            }
        }
    }
    std::array<JointTransform, MAXIMUM_FULL_BODY_JOINTS> originals{};
    for (std::uint32_t joint = 0; joint < joint_count; ++joint)
    {
        originals[joint] = pose_joint(local, problem.joints[joint]);
    }
    const std::size_t columns = std::size_t{joint_count} * 3 + (problem.move_root ? 3 : 0);

    // The weighted residual of the current pose (and the effectors' model transforms).
    std::array<JointTransform, MAXIMUM_FULL_BODY_EFFECTORS> effector_models{};
    std::array<double, ROWS> residual{};
    std::array<double, ROWS> row_weight{};
    std::size_t rows = 0;
    float largest_distance = 0.0F;
    const auto evaluate = [&]() -> double {
        rows = 0;
        largest_distance = 0.0F;
        double total = 0.0;
        for (std::uint32_t effector = 0; effector < effector_count; ++effector)
        {
            const EffectorTarget& target = targets[effector];
            effector_models[effector] = model_transform(skeleton, local, problem.effectors[effector]);
            const Vector3 error = target.position - effector_models[effector].translation;
            largest_distance = std::max(largest_distance, target.position_weight > 0.0F ? length(error) : 0.0F);
            const double position_weight = std::sqrt(std::max(0.0F, target.position_weight));
            for (const float component : {error.x, error.y, error.z})
            {
                row_weight[rows] = position_weight;
                residual[rows++] = component * position_weight;
            }
            if (target.orientation && target.orientation_weight > 0.0F)
            {
                const Vector3 turn = rotation_vector(normalized(*target.orientation * conjugate(effector_models[effector].rotation)));
                const double orientation_weight = std::sqrt(target.orientation_weight);
                for (const float component : {turn.x, turn.y, turn.z})
                {
                    row_weight[rows] = orientation_weight;
                    residual[rows++] = component * orientation_weight;
                }
            }
        }
        for (std::size_t row = 0; row < rows; ++row)
        {
            total += residual[row] * residual[row];
        }
        return total;
    };

    SolveResult result;
    float damping = std::max(problem.damping, 1.0e-4F);
    double error = evaluate();
    std::array<JointTransform, MAXIMUM_FULL_BODY_JOINTS> saved{};
    // Joints their limit clipped in the last step: their columns weigh little in the next (an active set), so that the joints
    // with room take the motion instead of steps the projection keeps undoing.
    std::array<bool, MAXIMUM_FULL_BODY_JOINTS> at_limit{};
    for (std::uint32_t iteration = 0; iteration < problem.iterations && largest_distance > problem.tolerance; ++iteration)
    {
        ++result.iterations;

        // The Jacobian of the weighted residual: each joint's three rotation axes (model space) at its pivot, the root's
        // translation.
        std::array<double, ROWS * COLUMNS> jacobian{};
        std::array<double, COLUMNS> inverse_stiffness{};
        for (std::uint32_t joint = 0; joint < joint_count; ++joint)
        {
            const JointTransform pivot = model_transform(skeleton, local, problem.joints[joint]);
            const float stiffness = problem.stiffness[joint] > 0.0F ? problem.stiffness[joint] : 1.0F;
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                const std::size_t column = std::size_t{joint} * 3 + axis;
                inverse_stiffness[column] = (at_limit[joint] ? 0.02 : 1.0) / stiffness;
                const Vector3 direction{.x = axis == 0 ? 1.0F : 0.0F, .y = axis == 1 ? 1.0F : 0.0F, .z = axis == 2 ? 1.0F : 0.0F};
                std::size_t row = 0;
                for (std::uint32_t effector = 0; effector < effector_count; ++effector)
                {
                    const Vector3 moved = moves[joint][effector] ? cross(direction, effector_models[effector].translation - pivot.translation) : Vector3{};
                    for (const float component : {moved.x, moved.y, moved.z})
                    {
                        jacobian[row * COLUMNS + column] = component * row_weight[row];
                        ++row;
                    }
                    if (targets[effector].orientation && targets[effector].orientation_weight > 0.0F)
                    {
                        const Vector3 turned = moves[joint][effector] ? direction : Vector3{};
                        for (const float component : {turned.x, turned.y, turned.z})
                        {
                            jacobian[row * COLUMNS + column] = component * row_weight[row];
                            ++row;
                        }
                    }
                }
            }
        }
        if (problem.move_root)
        {
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                const std::size_t column = std::size_t{joint_count} * 3 + axis;
                inverse_stiffness[column] = 1.0;
                std::size_t row = 0;
                for (std::uint32_t effector = 0; effector < effector_count; ++effector)
                {
                    const bool below = moves[0][effector];
                    for (std::size_t component = 0; component < 3; ++component)
                    {
                        jacobian[row * COLUMNS + column] = below && component == axis ? row_weight[row] : 0.0;
                        ++row;
                    }
                    if (targets[effector].orientation && targets[effector].orientation_weight > 0.0F)
                    {
                        row += 3;
                    }
                }
            }
        }

        // (J S Jᵀ + λ² I) y = r, Δ = S Jᵀ y: the smaller system (rows ≤ 48).
        std::array<double, ROWS * ROWS> system{};
        for (std::size_t first = 0; first < rows; ++first)
        {
            for (std::size_t second = 0; second <= first; ++second)
            {
                double sum = 0.0;
                for (std::size_t column = 0; column < columns; ++column)
                {
                    sum += jacobian[first * COLUMNS + column] * inverse_stiffness[column] * jacobian[second * COLUMNS + column];
                }
                system[first * ROWS + second] = sum + (first == second ? double{damping} * damping : 0.0);
                system[second * ROWS + first] = system[first * ROWS + second];
            }
        }
        std::array<double, ROWS> solution = residual;
        if (!cholesky_solve<ROWS>(system, solution, rows))
        {
            break;
        }

        // The step applied (each joint about its pivot, ancestors' steps composed after), limits projected.
        for (std::uint32_t joint = 0; joint < joint_count; ++joint)
        {
            saved[joint] = pose_joint(local, problem.joints[joint]);
        }
        std::array<Quaternion, MAXIMUM_FULL_BODY_JOINTS> parents{};
        std::array<Quaternion, MAXIMUM_FULL_BODY_JOINTS> rotations{};
        std::array<Vector3, MAXIMUM_FULL_BODY_JOINTS> parent_scales{};
        for (std::uint32_t joint = 0; joint < joint_count; ++joint)
        {
            const JointTransform parent = parent_transform(skeleton, local, problem.joints[joint]);
            parents[joint] = parent.rotation;
            parent_scales[joint] = parent.scale;
            rotations[joint] = model_transform(skeleton, local, problem.joints[joint]).rotation;
        }
        for (std::uint32_t joint = 0; joint < joint_count; ++joint)
        {
            Vector3 step{};
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                const std::size_t column = std::size_t{joint} * 3 + axis;
                double value = 0.0;
                for (std::size_t row = 0; row < rows; ++row)
                {
                    value += jacobian[row * COLUMNS + column] * solution[row];
                }
                (axis == 0 ? step.x : axis == 1 ? step.y : step.z) = static_cast<float>(value * inverse_stiffness[column]);
            }
            JointTransform updated = saved[joint];
            bool clipped = false;
            updated.rotation = project_onto_limit(local_rotation(parents[joint], from_rotation_vector(step) * rotations[joint]),
                                                  skeleton.rest_transform(problem.joints[joint]).rotation, problem.limits[joint], clipped);
            at_limit[joint] = clipped;
            result.limited = result.limited || clipped;
            set_pose_joint(local, problem.joints[joint], updated);
        }
        if (problem.move_root)
        {
            Vector3 step{};
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                const std::size_t column = std::size_t{joint_count} * 3 + axis;
                double value = 0.0;
                for (std::size_t row = 0; row < rows; ++row)
                {
                    value += jacobian[row * COLUMNS + column] * solution[row];
                }
                (axis == 0 ? step.x : axis == 1 ? step.y : step.z) = static_cast<float>(value);
            }
            JointTransform root = pose_joint(local, problem.joints[0]);
            const Vector3 scale = parent_scales[0];
            const Vector3 moved = rotate(conjugate(parents[0]), step);
            root.translation = root.translation + Vector3{.x = moved.x / scale.x, .y = moved.y / scale.y, .z = moved.z / scale.z};
            set_pose_joint(local, problem.joints[0], root);
        }

        // Levenberg–Marquardt: a worse pose is undone and damped more, a better one damped less.
        const double next = evaluate();
        if (next > error)
        {
            for (std::uint32_t joint = 0; joint < joint_count; ++joint)
            {
                set_pose_joint(local, problem.joints[joint], saved[joint]);
            }
            error = evaluate();
            damping = std::min(damping * 4.0F, 10.0F);
        }
        else
        {
            error = next;
            damping = std::max(damping * 0.5F, 1.0e-4F);
        }
    }

    // The locals, by the weight.
    const float amount = std::clamp(weight, 0.0F, 1.0F);
    if (amount < 1.0F)
    {
        for (std::uint32_t joint = 0; joint < joint_count; ++joint)
        {
            const JointTransform solved = pose_joint(local, problem.joints[joint]);
            JointTransform blended = solved;
            blended.rotation = interpolate(originals[joint].rotation, solved.rotation, amount);
            blended.translation = originals[joint].translation + (solved.translation - originals[joint].translation) * amount;
            set_pose_joint(local, problem.joints[joint], blended);
        }
        static_cast<void>(evaluate());
    }
    result.error = largest_distance;
    result.reached = largest_distance <= problem.tolerance;
    return result;
}

// ================================================================================================= Targets and weights

auto
GameplayTargets::target(const TargetContext& context) const noexcept -> std::optional<EffectorTarget>
{
    if (!m_target)
    {
        return std::nullopt;
    }
    EffectorTarget model = *m_target;
    const Quaternion inverse_orientation = conjugate(context.world.orientation);
    model.position = rotate(inverse_orientation, m_target->position - context.world.position);
    if (m_target->orientation)
    {
        model.orientation = normalized(inverse_orientation * *m_target->orientation);
    }
    return model;
}

auto
WeightSpring::update(float goal,
                     float seconds) noexcept -> float
{
    // A critically damped spring (the exact solution over the step).
    const float half_life = std::max(m_half_life, 1.0e-4F);
    const float rate = 0.69314718F * 4.0F / half_life * 0.5F;
    const float offset = m_value - goal;
    const float slope = m_velocity + offset * rate;
    const float decay = std::exp(-rate * seconds);
    m_value = std::clamp(decay * (offset + slope * seconds) + goal, 0.0F, 1.0F);
    m_velocity = decay * (m_velocity - slope * rate * seconds);
    return m_value;
}

} // namespace gfx::animation
