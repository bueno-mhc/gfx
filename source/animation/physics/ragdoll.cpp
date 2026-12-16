// Ragdolls: a body per part in its joint's frame (the shape from the joint toward the part's end), joints at the child joints'
// positions, kinematic following, activation with the animation's velocities, the pose read back parents first.
module gfx.animation.physics;

import std;
import gfx.core.math;
import gfx.animation;
import gfx.physics.interface;

namespace gfx::animation
{

namespace
{

constexpr float PI = 3.14159265F;

/// Joint @p joint of the pose @p local of the character at @p world, in world space (scale left out).
auto
joint_world(const SkeletonView& skeleton,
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

/// The rotation turning +y onto the unit @p direction.
auto
from_up(Vector3 direction) noexcept -> Quaternion
{
    const Vector3 up{.y = 1.0F};
    const float cosine = dot(up, direction);
    if (cosine > 0.99999F)
    {
        return {};
    }
    if (cosine < -0.99999F)
    {
        return Quaternion::from_axis_angle({.x = 1.0F}, PI);
    }
    return Quaternion::from_axis_angle(normalized(cross(up, direction)), std::acos(std::clamp(cosine, -1.0F, 1.0F)));
}

/// The rotation vector of @p rotation (the shorter way).
auto
rotation_vector(Quaternion rotation) noexcept -> Vector3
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

/// The first line of @p text.
auto
first_line(std::string_view text) -> std::string
{
    return std::string{text.substr(0, text.find('\n'))};
}

/// A part's shape, its pose in the body's (the joint's) frame, its volume.
struct PartGeometry
{
    physics::ShapeGeometry shape;
    Transform pose{};
    float volume = 0.0F;
    Vector3 bone{.y = 1.0F};
};

auto
part_geometry(const SkeletonView& skeleton,
              std::span<const SoaJointTransform> local,
              const RagdollPartDescription& part) -> PartGeometry
{
    // The part's end in its joint's frame: the end joint's position, or along y.
    Vector3 end{.y = part.length};
    if (part.end != NO_PARENT_JOINT)
    {
        const JointTransform joint = model_transform(skeleton, local, part.joint);
        const JointTransform reached = model_transform(skeleton, local, part.end);
        end = rotate(conjugate(joint.rotation), reached.translation - joint.translation);
    }
    const float bone_length = std::max(length(end), 1.0e-3F);
    const Vector3 bone = end * (1.0F / bone_length);
    switch (part.shape)
    {
        case RagdollShape::CAPSULE:
        {
            const float half_height = bone_length * 0.5F;
            return {.shape = physics::CapsuleShape{.half_height = half_height, .radius = part.radius},
                    .pose = {.position = end * 0.5F, .orientation = from_up(bone)},
                    .volume = PI * part.radius * part.radius * (2.0F * half_height) + 4.0F / 3.0F * PI * part.radius * part.radius * part.radius,
                    .bone = bone};
        }
        case RagdollShape::BOX:
        {
            Vector3 half = part.half_extents;
            half.y = half.y > 0.0F ? half.y : bone_length * 0.5F;
            return {.shape = physics::BoxShape{.half_extents = half},
                    .pose = {.position = end * 0.5F, .orientation = from_up(bone)},
                    .volume = 8.0F * half.x * half.y * half.z,
                    .bone = bone};
        }
        case RagdollShape::SPHERE:
        default:
            return {.shape = physics::SphereShape{.radius = part.radius}, .pose = {}, .volume = 4.0F / 3.0F * PI * part.radius * part.radius * part.radius, .bone = bone};
    }
}

} // namespace

// ================================================================================================= RagdollInstance

struct RagdollInstance::State
{
    struct Part
    {
        std::unique_ptr<physics::RigidBody> body{};
        std::unique_ptr<physics::Collider> collider{};
        std::unique_ptr<physics::Joint> joint{};
        JointIndex joint_index = 0;
        float mass = 0.0F;
        physics::MassProperties mass_properties{}; ///< In the body's frame (its collider's, as a dynamic body).
    };

    State() noexcept
    {
        part_of.fill(NO_RAGDOLL_PART);
    }

    State(const State&) = delete;
    auto operator=(const State&) -> State& = delete;

    ~State()
    {
        // Joints first, then colliders, then bodies.
        for (Part& part : parts)
        {
            part.joint.reset();
        }
        for (Part& part : parts)
        {
            part.collider.reset();
            part.body.reset();
        }
    }

    std::vector<Part> parts{};
    std::vector<RagdollNote> notes{};
    std::array<std::uint32_t, MAXIMUM_JOINTS> part_of{};
    bool simulated = false;
    Vector3 forward{.z = 1.0F};
    std::vector<JointTransform> model{};          ///< Scratch: the pose's model transforms (sized when built).
    std::vector<JointTransform> previous_model{}; ///< Scratch: the previous pose's.
};

RagdollInstance::RagdollInstance(std::unique_ptr<State> state) noexcept
    : m_state{std::move(state)}
{
}

RagdollInstance::RagdollInstance(RagdollInstance&&) noexcept = default;
auto RagdollInstance::operator=(RagdollInstance&&) noexcept -> RagdollInstance& = default;
RagdollInstance::~RagdollInstance() = default;

auto
RagdollInstance::part_count() const noexcept -> std::uint32_t
{
    return static_cast<std::uint32_t>(m_state->parts.size());
}

auto
RagdollInstance::body(std::uint32_t part) const noexcept -> physics::RigidBody&
{
    return *m_state->parts[part].body;
}

auto
RagdollInstance::collider(std::uint32_t part) const noexcept -> physics::Collider&
{
    return *m_state->parts[part].collider;
}

auto
RagdollInstance::joint(std::uint32_t part) const noexcept -> physics::Joint*
{
    return m_state->parts[part].joint.get();
}

auto
RagdollInstance::skeleton_joint(std::uint32_t part) const noexcept -> JointIndex
{
    return m_state->parts[part].joint_index;
}

auto
RagdollInstance::part_of(JointIndex joint) const noexcept -> std::uint32_t
{
    return joint < m_state->part_of.size() ? m_state->part_of[joint] : NO_RAGDOLL_PART;
}

auto
RagdollInstance::part_mass(std::uint32_t part) const noexcept -> float
{
    return m_state->parts[part].mass;
}

auto
RagdollInstance::part_mass_properties(std::uint32_t part) const noexcept -> physics::MassProperties
{
    return m_state->parts[part].mass_properties;
}

auto
RagdollInstance::part_center_of_mass(std::uint32_t part) const noexcept -> Vector3
{
    return m_state->parts[part].mass_properties.center_of_mass;
}

auto
RagdollInstance::notes() const noexcept -> std::span<const RagdollNote>
{
    return m_state->notes;
}

auto
RagdollInstance::simulated() const noexcept -> bool
{
    return m_state->simulated;
}

void
RagdollInstance::follow(const SkeletonView& skeleton,
                        std::span<const SoaJointTransform> local,
                        const Transform& world,
                        float seconds)
{
    if (m_state->simulated)
    {
        return;
    }
    // Every joint's model transform in one pass (the parts' joints read from it), then each part moved.
    std::vector<JointTransform>& model = m_state->model;
    model.resize(skeleton.joint_count());
    model_transforms(skeleton, local, model);
    for (State::Part& part : m_state->parts)
    {
        part.body->move_kinematic(in_world(model[part.joint_index], world), seconds);
    }
}

void
RagdollInstance::place(const SkeletonView& skeleton,
                       std::span<const SoaJointTransform> local,
                       const Transform& world)
{
    if (m_state->simulated)
    {
        return;
    }
    // Every joint's model transform in one pass, then each part put there at rest (no motion over a step).
    std::vector<JointTransform>& model = m_state->model;
    model.resize(skeleton.joint_count());
    model_transforms(skeleton, local, model);
    for (State::Part& part : m_state->parts)
    {
        part.body->set_pose(in_world(model[part.joint_index], world));
        part.body->set_linear_velocity({});
        part.body->set_angular_velocity({});
    }
}

void
RagdollInstance::activate(const SkeletonView& skeleton,
                          std::span<const SoaJointTransform> previous_local,
                          const Transform& previous_world,
                          std::span<const SoaJointTransform> local,
                          const Transform& world,
                          float seconds)
{
    // Dynamic at the animated pose, moving as the animation moved over its last frame.
    const float inverse_seconds = seconds > 0.0F ? 1.0F / seconds : 0.0F;
    std::vector<JointTransform>& model = m_state->model;
    std::vector<JointTransform>& previous_model = m_state->previous_model;
    model.resize(skeleton.joint_count());
    previous_model.resize(skeleton.joint_count());
    model_transforms(skeleton, local, model);
    model_transforms(skeleton, previous_local, previous_model);
    for (State::Part& part : m_state->parts)
    {
        const Transform before = in_world(previous_model[part.joint_index], previous_world);
        const Transform now = in_world(model[part.joint_index], world);
        part.body->set_kind(physics::BodyKind::DYNAMIC);
        part.body->set_pose(now);
        part.body->set_linear_velocity((now.position - before.position) * inverse_seconds);
        part.body->set_angular_velocity(rotation_vector(normalized(now.orientation * conjugate(before.orientation))) * inverse_seconds);
        part.body->wake_up();
    }
    m_state->simulated = true;
}

void
RagdollInstance::activate_in_place()
{
    // Dynamic where they are: the bodies keep the poses and velocities the steps gave them.
    for (State::Part& part : m_state->parts)
    {
        part.body->set_kind(physics::BodyKind::DYNAMIC);
        part.body->wake_up();
    }
    m_state->simulated = true;
}

void
RagdollInstance::deactivate()
{
    for (State::Part& part : m_state->parts)
    {
        part.body->set_kind(physics::BodyKind::KINEMATIC);
    }
    m_state->simulated = false;
}

void
RagdollInstance::read_pose(const SkeletonView& skeleton,
                           std::span<SoaJointTransform> local,
                           const Transform& world) const
{
    // Parents first: each part's joint in its parent joint's frame, the parent's model transform from the pose as written.
    const Quaternion to_model = conjugate(world.orientation);
    for (const State::Part& part : m_state->parts)
    {
        const physics::RigidBodyState state = part.body->state();
        const Quaternion model_rotation = normalized(to_model * state.pose.orientation);
        const Vector3 model_position = rotate(to_model, state.pose.position - world.position);
        const JointIndex parent = skeleton.parents()[part.joint_index];
        const JointTransform parent_model = parent == NO_PARENT_JOINT ? JointTransform{} : model_transform(skeleton, local, parent);
        JointTransform joint = pose_joint(local, part.joint_index);
        const Vector3 offset = rotate(conjugate(parent_model.rotation), model_position - parent_model.translation);
        joint.translation = {.x = offset.x / parent_model.scale.x, .y = offset.y / parent_model.scale.y, .z = offset.z / parent_model.scale.z};
        joint.rotation = normalized(conjugate(parent_model.rotation) * model_rotation);
        set_pose_joint(local, part.joint_index, joint);
    }
}

void
RagdollInstance::apply_hit(std::uint32_t part,
                           Vector3 point,
                           Vector3 impulse)
{
    if (part < m_state->parts.size())
    {
        m_state->parts[part].body->wake_up();
        m_state->parts[part].body->apply_linear_impulse_at(impulse, point);
    }
}

auto
RagdollInstance::at_rest(float linear,
                         float angular) const -> bool
{
    return std::ranges::all_of(m_state->parts, [&](const State::Part& part) {
        const physics::RigidBodyState state = part.body->state();
        return !state.awake || (length(state.linear_velocity) < linear && length(state.angular_velocity) < angular);
    });
}

auto
RagdollInstance::get_up_side() const -> GetUpSide
{
    const physics::RigidBodyState root = m_state->parts.front().body->state();
    return rotate(root.pose.orientation, m_state->forward).y >= 0.0F ? GetUpSide::FACE_UP : GetUpSide::FACE_DOWN;
}

auto
RagdollInstance::get_up_transform(float ground_height) const -> Transform
{
    // Under the root part, turned toward the head (the root's y axis on the ground).
    const physics::RigidBodyState root = m_state->parts.front().body->state();
    Vector3 head = rotate(root.pose.orientation, Vector3{.y = 1.0F});
    head.y = 0.0F;
    const float yaw = length(head) > 1.0e-4F ? std::atan2(head.x, head.z) : 0.0F;
    return {.position = {.x = root.pose.position.x, .y = ground_height, .z = root.pose.position.z},
            .orientation = Quaternion::from_axis_angle({.y = 1.0F}, yaw)};
}

// ================================================================================================= RagdollBuilder

auto
RagdollBuilder::build(physics::PhysicsWorld& world,
                      const SkeletonView& skeleton,
                      const RagdollProfile& profile,
                      std::span<const SoaJointTransform> local,
                      const Transform& world_transform,
                      bool simulated) -> RagdollInstance
{
    // The profile checked as a whole.
    std::vector<std::string> problems;
    if (profile.parts.empty() || profile.parts.size() > MAXIMUM_RAGDOLL_PARTS)
    {
        problems.push_back(std::format("{} parts: a ragdoll has 1 to {}", profile.parts.size(), MAXIMUM_RAGDOLL_PARTS));
    }
    if (!(profile.total_mass > 0.0F) || !std::isfinite(profile.total_mass))
    {
        problems.push_back(std::format("a total mass of {} kg: positive and finite", profile.total_mass));
    }
    std::array<bool, MAXIMUM_JOINTS> carried{};
    for (std::size_t index = 0; index < profile.parts.size(); ++index)
    {
        const RagdollPartDescription& part = profile.parts[index];
        if (part.joint >= skeleton.joint_count())
        {
            problems.push_back(std::format("part {}: joint {} is not a joint of '{}'", index, part.joint, skeleton.name()));
            continue;
        }
        if (carried[part.joint])
        {
            problems.push_back(std::format("part {}: joint '{}' is carried by an earlier part", index, skeleton.joint_name(part.joint)));
        }
        carried[part.joint] = true;
        if (part.end != NO_PARENT_JOINT && part.end >= skeleton.joint_count())
        {
            problems.push_back(std::format("part {}: its end, joint {}, is not a joint of '{}'", index, part.end, skeleton.name()));
        }
        if (part.parent != NO_RAGDOLL_PART && part.parent >= index)
        {
            problems.push_back(std::format("part {}: its parent part {} does not come before it", index, part.parent));
        }
        if (index > 0 && part.parent == NO_RAGDOLL_PART)
        {
            problems.push_back(std::format("part {}: only the first part may have no parent part", index));
        }
        if (!(part.radius > 0.0F) || !(part.length > 0.0F) || !(part.mass_fraction >= 0.0F))
        {
            problems.push_back(std::format("part {}: radius {}, length {}, mass fraction {} (positive, positive, at least 0)", index, part.radius, part.length,
                                           part.mass_fraction));
        }
        if (part.minimum > part.maximum || !(part.swing > 0.0F && part.swing < PI))
        {
            problems.push_back(std::format("part {}: limits [{}, {}] and a swing of {} rad (ordered; the swing in (0, π))", index, part.minimum, part.maximum, part.swing));
        }
    }
    if (!problems.empty())
    {
        throw AnimationError({.subsystem = AnimationSubsystem::RAGDOLL,
                              .operation = "RagdollBuilder::build",
                              .problems = std::move(problems),
                              .suggestion = "give each part a joint of the skeleton once, parents before children, and positive sizes"});
    }

    // Masses: the fractions normalized to sum 1, or by volume when every fraction is 0.
    std::vector<PartGeometry> geometry;
    float volumes = 0.0F;
    float fractions = 0.0F;
    for (const RagdollPartDescription& part : profile.parts)
    {
        geometry.push_back(part_geometry(skeleton, local, part));
        volumes += geometry.back().volume;
        fractions += part.mass_fraction;
    }

    // A negative group of its own keeps the parts apart from one another when they must not collide.
    static std::atomic<std::int32_t> groups{0};
    physics::CollisionFilter filter = profile.filter;
    filter.group = profile.self_collision ? 0 : -(1 + groups.fetch_add(1, std::memory_order_relaxed) % 0x3FFFFFFF);

    auto state = std::make_unique<RagdollInstance::State>();
    state->model.resize(skeleton.joint_count());
    state->previous_model.resize(skeleton.joint_count());
    state->forward = profile.forward;
    state->simulated = simulated;
    for (std::size_t index = 0; index < profile.parts.size(); ++index)
    {
        const RagdollPartDescription& part = profile.parts[index];
        const PartGeometry& shape = geometry[index];
        const float mass = profile.total_mass * (fractions > 0.0F ? part.mass_fraction / fractions : shape.volume / volumes);
        RagdollInstance::State::Part& made = state->parts.emplace_back();
        made.joint_index = part.joint;
        made.mass = mass;
        made.body = world.create_rigid_body({.kind = simulated ? physics::BodyKind::DYNAMIC : physics::BodyKind::KINEMATIC,
                                             .pose = joint_world(skeleton, local, part.joint, world_transform),
                                             .linear_damping = profile.linear_damping,
                                             .angular_damping = profile.angular_damping,
                                             .user_data = index});
        const std::shared_ptr<const physics::Shape> part_shape = physics::make_shape(shape.shape);
        const float density = mass / std::max(shape.volume, 1.0e-9F);
        made.mass_properties = physics::transformed(part_shape->mass_properties(density), shape.pose);
        made.collider = made.body->add_collider({.shape = part_shape,
                                                 .pose = shape.pose,
                                                 .material = profile.material,
                                                 .density = mass / std::max(shape.volume, 1.0e-9F),
                                                 .filter = filter,
                                                 .user_data = index});
        state->part_of[part.joint] = static_cast<std::uint32_t>(index);
        if (part.parent == NO_RAGDOLL_PART)
        {
            continue;
        }

        // The joint at the child joint, its axis in world space.
        const Transform pose = joint_world(skeleton, local, part.joint, world_transform);
        const Vector3 local_axis = part.axis ? normalized(*part.axis) : part.joint_kind == RagdollJoint::HINGE ? Vector3{.x = 1.0F} : shape.bone;
        const Vector3 axis = normalized(rotate(pose.orientation, local_axis));
        const physics::RigidBodyHandle first = state->parts[part.parent].body->handle();
        const physics::RigidBodyHandle second = made.body->handle();
        physics::JointDescription joint;
        switch (part.joint_kind)
        {
            case RagdollJoint::CONE_TWIST:
                joint = physics::ConeTwistJointDescription{.first = first,
                                                           .second = second,
                                                           .anchor = pose.position,
                                                           .axis = axis,
                                                           .swing_limit = part.swing,
                                                           .twist_limits = physics::JointLimits{.lower = part.minimum, .upper = part.maximum}};
                break;
            case RagdollJoint::HINGE:
                joint = physics::HingeJointDescription{.first = first,
                                                       .second = second,
                                                       .anchor = pose.position,
                                                       .axis = axis,
                                                       .limits = physics::JointLimits{.lower = part.minimum, .upper = part.maximum},
                                                       .motor = part.friction > 0.0F ? std::optional{physics::JointMotor{.maximum_force = part.friction}} : std::nullopt};
                break;
            case RagdollJoint::BALL_AND_SOCKET:
                joint = physics::BallAndSocketJointDescription{.first = first, .second = second, .anchor = pose.position};
                break;
            case RagdollJoint::FIXED:
                joint = physics::FixedJointDescription{.first = first, .second = second, .anchor = pose.position};
                break;
        }
        try
        {
            made.joint = world.create_joint(joint);
        }
        catch (const BackendCapabilityError& error)
        {
            // Refused: a ball and socket instead (every backend has it), noted.
            made.joint = world.create_joint(physics::BallAndSocketJointDescription{.first = first, .second = second, .anchor = pose.position});
            state->notes.push_back({.part = static_cast<std::uint32_t>(index), .refused = first_line(error.what()), .substitute = "a ball-and-socket joint"});
        }
    }
    return RagdollInstance{std::move(state)};
}

auto
humanoid_ragdoll_parts(JointIndex pelvis,
                       JointIndex spine,
                       JointIndex chest,
                       JointIndex head,
                       std::array<JointIndex, 3> left_arm,
                       std::array<JointIndex, 3> right_arm,
                       std::array<JointIndex, 3> left_leg,
                       std::array<JointIndex, 3> right_leg) -> std::vector<RagdollPartDescription>
{
    // Mass fractions after de Leva (1996), lumped: lower trunk, middle trunk, upper trunk, head, upper arm, forearm with the
    // hand, thigh, shank with the foot.
    std::vector<RagdollPartDescription> parts;
    parts.push_back({.joint = pelvis, .shape = RagdollShape::SPHERE, .radius = 0.11F, .mass_fraction = 0.112F});
    parts.push_back({.joint = spine, .end = chest, .radius = 0.1F, .mass_fraction = 0.163F, .parent = 0, .swing = 0.35F, .minimum = -0.3F, .maximum = 0.3F});
    parts.push_back({.joint = chest, .end = head, .radius = 0.11F, .mass_fraction = 0.16F, .parent = 1, .swing = 0.3F, .minimum = -0.25F, .maximum = 0.25F});
    parts.push_back({.joint = head, .length = 0.18F, .shape = RagdollShape::SPHERE, .radius = 0.09F, .mass_fraction = 0.069F, .parent = 2, .swing = 0.6F,
                     .minimum = -0.6F, .maximum = 0.6F});
    const auto limb = [&](std::array<JointIndex, 3> joints, std::uint32_t parent, float radius, float upper_fraction, float lower_fraction, Vector3 hinge_axis,
                          float swing) {
        parts.push_back({.joint = joints[0], .end = joints[1], .radius = radius, .mass_fraction = upper_fraction, .parent = parent, .swing = swing,
                         .minimum = -0.7F, .maximum = 0.7F});
        const auto upper = static_cast<std::uint32_t>(parts.size() - 1);
        parts.push_back({.joint = joints[1], .end = joints[2], .radius = radius * 0.85F, .mass_fraction = lower_fraction, .parent = upper,
                         .joint_kind = RagdollJoint::HINGE, .axis = hinge_axis, .minimum = -2.2F, .maximum = 0.05F, .friction = 2.0F});
    };
    limb(left_arm, 2, 0.045F, 0.027F, 0.022F, Vector3{.y = 1.0F}, 1.2F);
    limb(right_arm, 2, 0.045F, 0.027F, 0.022F, Vector3{.y = 1.0F}, 1.2F);
    limb(left_leg, 0, 0.065F, 0.142F, 0.058F, Vector3{.x = 1.0F}, 0.9F);
    limb(right_leg, 0, 0.065F, 0.142F, 0.058F, Vector3{.x = 1.0F}, 0.9F);
    return parts;
}

} // namespace gfx::animation
