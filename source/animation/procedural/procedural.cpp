// The adaptive layers: probes gathered from the predicted feet and the stairs ahead, cast in a batch, then foot placement
// (ground height relative to the character's base, planted feet locked), pelvis drop, slope tilt and lean, balance from the
// capture point against the planted soles, and the legs solved by two-bone IK.
module gfx.animation.procedural;

import std;
import gfx.core.math;
import gfx.core.types;
import gfx.animation.enums;
import gfx.animation.handles;
import gfx.animation.runtime;
import gfx.animation.inverse_kinematics;

namespace gfx::animation
{

namespace
{

constexpr Vector3 UP{.y = 1.0F};

/// Meters of a leg's reach its two-bone IK eases (soft reach): the pelvis comes down so that every foot reaches within the rest.
constexpr float LEG_SOFTNESS = 0.02F;

/// A critically damped spring on @p value toward @p goal over @p seconds (half-life @p half_life).
template<class Value>
void
spring(Value& value,
       Value& velocity,
       Value goal,
       float half_life,
       float seconds) noexcept
{
    const float rate = 0.69314718F * 2.0F / std::max(half_life, 1.0e-4F);
    const Value offset = value - goal;
    const Value slope = velocity + offset * rate;
    const float decay = std::exp(-rate * seconds);
    value = (offset + slope * seconds) * decay + goal;
    velocity = (velocity - slope * (rate * seconds)) * decay;
}

/// Whether @p request asks what @p earlier asked (its result can be reused).
auto
same_probe(const ProbeRequest& request,
           const ProbeRequest& earlier,
           float reuse_distance) noexcept -> bool
{
    return request.kind == earlier.kind && std::abs(request.length - earlier.length) < 1.0e-3F && std::abs(request.radius - earlier.radius) < 1.0e-4F
           && dot(request.direction, earlier.direction) > 0.9999F && length(request.origin - earlier.origin) < reuse_distance && request.filter == earlier.filter;
}

/// The ground's height under (x, z) on the plane through @p point with @p normal.
auto
plane_height(Vector3 point,
             Vector3 normal,
             float x,
             float z) noexcept -> float
{
    if (std::abs(normal.y) < 1.0e-4F)
    {
        return point.y;
    }
    return point.y - (normal.x * (x - point.x) + normal.z * (z - point.z)) / normal.y;
}

/// The convex hull of @p points (x, z), counter-clockwise, into @p hull; its size.
auto
convex_hull(std::span<Vector2> points,
            std::span<Vector2> hull) noexcept -> std::size_t
{
    std::ranges::sort(points, [](const Vector2& first, const Vector2& second) { return first.x != second.x ? first.x < second.x : first.y < second.y; });
    const auto turn = [](Vector2 origin, Vector2 first, Vector2 second) {
        return (first.x - origin.x) * (second.y - origin.y) - (first.y - origin.y) * (second.x - origin.x);
    };
    std::size_t size = 0;
    for (const Vector2& point : points)
    {
        while (size >= 2 && turn(hull[size - 2], hull[size - 1], point) <= 0.0F)
        {
            --size;
        }
        hull[size++] = point;
    }
    const std::size_t lower = size + 1;
    for (std::size_t index = points.size() - 1; index-- > 0;)
    {
        while (size >= lower && turn(hull[size - 2], hull[size - 1], points[index]) <= 0.0F)
        {
            --size;
        }
        hull[size++] = points[index];
    }
    return size > 1 ? size - 1 : size;
}

/// The point of the convex polygon @p hull (counter-clockwise) shrunk by @p margin nearest to @p point (the point itself if
/// inside).
auto
nearest_in_polygon(std::span<const Vector2> hull,
                   Vector2 point,
                   float margin) noexcept -> Vector2
{
    if (hull.size() < 3)
    {
        return hull.empty() ? point : hull[0];
    }
    bool inside = true;
    Vector2 best = point;
    float best_distance = std::numeric_limits<float>::max();
    for (std::size_t index = 0; index < hull.size(); ++index)
    {
        const Vector2 first = hull[index];
        const Vector2 second = hull[(index + 1) % hull.size()];
        const Vector2 edge{.x = second.x - first.x, .y = second.y - first.y};
        const float edge_length = std::sqrt(edge.x * edge.x + edge.y * edge.y);
        if (edge_length < 1.0e-6F)
        {
            continue;
        }
        // Inward normal of a counter-clockwise edge: (-y, x).
        const Vector2 inward{.x = -edge.y / edge_length, .y = edge.x / edge_length};
        const float depth = (point.x - first.x) * inward.x + (point.y - first.y) * inward.y;
        if (depth < margin)
        {
            inside = false;
        }
        // The nearest point of the edge moved inward by the margin.
        const float along = std::clamp(((point.x - first.x) * edge.x + (point.y - first.y) * edge.y) / (edge_length * edge_length), 0.0F, 1.0F);
        const Vector2 candidate{.x = first.x + edge.x * along + inward.x * margin, .y = first.y + edge.y * along + inward.y * margin};
        const float distance = (candidate.x - point.x) * (candidate.x - point.x) + (candidate.y - point.y) * (candidate.y - point.y);
        if (distance < best_distance)
        {
            best_distance = distance;
            best = candidate;
        }
    }
    return inside ? point : best;
}

} // namespace

void
ProceduralPosePipeline::gather_probes(ProceduralState& state,
                                      const SkeletonView& skeleton,
                                      std::span<const SoaJointTransform> local,
                                      const Transform& world,
                                      const CharacterMotion& motion,
                                      float seconds) const noexcept
{
    ProbeSlots& slots = state.probes;
    slots.count = 0;
    const auto add = [&](const ProbeRequest& request) {
        const std::uint32_t index = slots.count++;
        slots.fresh[index] = !same_probe(request, slots.cast_from[index], m_settings.reuse_distance);
        slots.requests[index] = request;
    };

    // Each foot: down through its ankle predicted for this frame, from above it past the lowest step.
    for (std::uint32_t foot = 0; foot < std::min(m_rig.foot_count, MAXIMUM_FEET); ++foot)
    {
        const FootDescription& leg = m_rig.feet[foot];
        const Vector3 ankle = world.position + rotate(world.orientation, model_transform(skeleton, local, leg.foot).translation) + motion.velocity * seconds;
        add({.kind = ProbeKind::RAY, .origin = ankle + UP * m_settings.probe_height, .direction = UP * -1.0F,
             .length = m_settings.probe_height + m_settings.maximum_step_down + leg.ankle_height});
    }

    // Stairs ahead, while moving: a sphere above the lowest step height toward a riser, a ray down onto the tread beyond.
    const Vector3 horizontal = motion.velocity - UP * dot(motion.velocity, UP);
    if (m_settings.adapt_to_stairs && length(horizontal) > 0.2F)
    {
        const Vector3 direction = normalized(horizontal);
        add({.kind = ProbeKind::SPHERE, .origin = world.position + UP * (m_settings.minimum_step_height + 0.07F), .direction = direction,
             .length = m_settings.stair_probe_distance, .radius = 0.05F});
        add({.kind = ProbeKind::RAY, .origin = world.position + direction * m_settings.stair_probe_distance + UP * (m_settings.maximum_step_height + 0.1F),
             .direction = UP * -1.0F, .length = 2.0F * m_settings.maximum_step_height + 0.2F});
    }
}

void
ProceduralPosePipeline::cast_probes(ProceduralState& state,
                                    const GroundProbe* probe) noexcept
{
    // The fresh requests in one call; reused slots keep their result.
    ProbeSlots& slots = state.probes;
    std::array<ProbeRequest, MAXIMUM_PROBES_PER_CHARACTER> requests{};
    std::array<ProbeResult, MAXIMUM_PROBES_PER_CHARACTER> results{};
    std::array<std::uint32_t, MAXIMUM_PROBES_PER_CHARACTER> slot_of{};
    std::uint32_t count = 0;
    for (std::uint32_t slot = 0; slot < slots.count; ++slot)
    {
        if (slots.fresh[slot])
        {
            requests[count] = slots.requests[slot];
            slot_of[count++] = slot;
        }
    }
    if (probe != nullptr && count > 0)
    {
        probe->cast(std::span{requests}.first(count), std::span{results}.first(count));
    }
    for (std::uint32_t index = 0; index < count; ++index)
    {
        slots.results[slot_of[index]] = probe != nullptr ? results[index] : ProbeResult{};
        slots.cast_from[slot_of[index]] = requests[index];
    }
    state.probes_cast = count;
}

auto
ProceduralPosePipeline::apply(ProceduralState& state,
                              const SkeletonView& skeleton,
                              std::span<SoaJointTransform> local,
                              const Transform& world,
                              const CharacterMotion& motion,
                              float seconds) const noexcept -> ProceduralOutput
{
    ProceduralOutput output;
    const Quaternion to_model = conjugate(world.orientation);
    const auto model_point = [&](Vector3 point) { return rotate(to_model, point - world.position); };
    const std::uint32_t feet = std::min(m_rig.foot_count, MAXIMUM_FEET);
    std::array<std::optional<EffectorTarget>, MAXIMUM_FEET> targets{};
    float largest_drop = 0.0F;
    Vector3 normal_sum{};

    // Feet: the animated ankle moved by the ground's height relative to the character's base (swing heights kept), planted
    // feet locked in world space until the animation moves them away.
    for (std::uint32_t foot = 0; foot < feet && m_settings.place_feet; ++foot)
    {
        const FootDescription& leg = m_rig.feet[foot];
        FootState& footing = state.feet[foot];
        const JointTransform ankle_model = model_transform(skeleton, local, leg.foot);
        const Vector3 ankle = world.position + rotate(world.orientation, ankle_model.translation);
        const float speed = footing.has_last && seconds > 0.0F ? length(ankle - footing.last_animated) / seconds : std::numeric_limits<float>::max();
        footing.last_animated = ankle;
        footing.has_last = true;
        const ProbeResult& ground = state.probes.results[foot];
        if (foot >= state.probes.count || !ground.hit)
        {
            footing.planted = false;
            continue;
        }
        footing.ground_point = ground.point;
        footing.ground_normal = normalized(ground.normal);
        footing.has_ground = true;
        ++output.feet_on_ground;
        const float ground_height = plane_height(ground.point, footing.ground_normal, ankle.x, ankle.z);
        const float delta = std::clamp(ground_height - world.position.y, -m_settings.maximum_step_down, m_settings.maximum_step_up);
        Vector3 target = ankle + UP * delta;
        if (speed < m_settings.planted_speed)
        {
            if (!footing.planted || length(target - footing.locked) > m_settings.release_distance)
            {
                footing.planted = true;
                footing.locked = target;
            }
            target = footing.locked;
            ++output.feet_planted;
        }
        else
        {
            footing.planted = false;
        }
        // The pelvis must come down by what this leg lacks to reach its target within its firm reach (the soft reach eases the
        // last LEG_SOFTNESS meters: a leg at full stretch would stop short of the ground).
        {
            const Vector3 hip = model_transform(skeleton, local, leg.thigh).translation;
            const Vector3 knee = model_transform(skeleton, local, leg.calf).translation;
            const float reach = length(knee - hip) + length(ankle_model.translation - knee) - LEG_SOFTNESS;
            largest_drop = std::max(largest_drop, length(model_point(target) - hip) - reach);
        }
        normal_sum = normal_sum + footing.ground_normal;

        // The foot turned to the ground, its tilt limited.
        EffectorTarget effector{.position = model_point(target)};
        if (m_settings.align_to_slopes)
        {
            const float tilt = std::min(std::acos(std::clamp(dot(UP, footing.ground_normal), -1.0F, 1.0F)), m_settings.maximum_foot_tilt);
            const Vector3 axis = cross(UP, footing.ground_normal);
            const Quaternion turn = length(axis) > 1.0e-6F ? Quaternion::from_axis_angle(normalized(axis), tilt) : Quaternion{};
            const Quaternion foot_world = normalized(world.orientation * ankle_model.rotation);
            effector.orientation = normalized(to_model * (turn * foot_world));
            effector.orientation_weight = 1.0F;
        }
        targets[foot] = effector;
    }

    // The pelvis: lowered by the largest drop (limited, smoothed), shifted toward the support when the capture point leaves it.
    spring(state.pelvis_offset, state.pelvis_velocity, -std::min(largest_drop, m_settings.maximum_pelvis_drop), m_settings.pelvis_half_life, seconds);
    Vector3 balance_goal{};
    if (m_settings.keep_balance && output.feet_planted > 0)
    {
        std::array<Vector2, MAXIMUM_FEET * 4> corners{};
        std::size_t corner_count = 0;
        for (std::uint32_t foot = 0; foot < feet; ++foot)
        {
            if (!state.feet[foot].planted)
            {
                continue;
            }
            const FootDescription& leg = m_rig.feet[foot];
            const Vector3 sole = model_point(state.feet[foot].locked);
            for (const auto& [along, across] : {std::pair{1.0F, 1.0F}, std::pair{1.0F, -1.0F}, std::pair{-1.0F, 1.0F}, std::pair{-1.0F, -1.0F}})
            {
                corners[corner_count++] = {.x = sole.x + across * leg.sole_width * 0.5F, .y = sole.z + along * leg.sole_length * 0.5F};
            }
        }
        std::array<Vector2, MAXIMUM_FEET * 4 + 1> hull{};
        const std::size_t hull_size = convex_hull(std::span{corners}.first(corner_count), hull);
        const Vector3 pelvis = model_transform(skeleton, local, m_rig.pelvis).translation;
        const float height = std::max(pelvis.y, 0.1F);
        const float frequency = std::sqrt(m_settings.gravity / height);
        const Vector3 velocity = rotate(to_model, motion.velocity);
        const Vector2 capture{.x = pelvis.x + velocity.x / frequency, .y = pelvis.z + velocity.z / frequency};
        const Vector2 nearest = nearest_in_polygon(std::span{hull}.first(hull_size), capture, m_settings.balance_margin);
        Vector3 shift{.x = nearest.x - capture.x, .z = nearest.y - capture.y};
        if (length(shift) > m_settings.maximum_balance_shift)
        {
            shift = normalized(shift) * m_settings.maximum_balance_shift;
        }
        balance_goal = shift;
    }
    spring(state.balance_shift, state.balance_velocity, balance_goal, m_settings.pelvis_half_life * 2.0F, seconds);
    {
        // Applied to the pelvis in its parent's frame.
        JointTransform pelvis = pose_joint(local, m_rig.pelvis);
        const JointIndex parent = skeleton.parents()[m_rig.pelvis];
        const Quaternion parent_rotation = parent == NO_PARENT_JOINT ? Quaternion{} : model_transform(skeleton, local, parent).rotation;
        const Vector3 offset = rotate(conjugate(parent_rotation), UP * state.pelvis_offset + state.balance_shift);
        pelvis.translation = pelvis.translation + offset;
        set_pose_joint(local, m_rig.pelvis, pelvis);
    }

    // The lean joint turned along the slope.
    if (m_settings.align_to_slopes && m_rig.lean != NO_PARENT_JOINT && output.feet_on_ground > 0)
    {
        const Vector3 normal = rotate(to_model, normalized(normal_sum));
        const Vector3 axis = cross(UP, normal);
        if (length(axis) > 1.0e-6F)
        {
            const float angle = std::min(std::acos(std::clamp(dot(UP, normal), -1.0F, 1.0F)) * m_settings.slope_lean, m_settings.maximum_lean);
            const JointTransform model = model_transform(skeleton, local, m_rig.lean);
            const JointIndex parent = skeleton.parents()[m_rig.lean];
            const Quaternion parent_rotation = parent == NO_PARENT_JOINT ? Quaternion{} : model_transform(skeleton, local, parent).rotation;
            JointTransform lean = pose_joint(local, m_rig.lean);
            lean.rotation = normalized(conjugate(parent_rotation) * (Quaternion::from_axis_angle(normalized(axis), angle) * model.rotation));
            set_pose_joint(local, m_rig.lean, lean);
        }
    }

    // The legs: two-bone IK toward the targets, the knee kept in its plane.
    for (std::uint32_t foot = 0; foot < feet; ++foot)
    {
        if (!targets[foot])
        {
            continue;
        }
        const FootDescription& leg = m_rig.feet[foot];
        const Vector3 hip = model_transform(skeleton, local, leg.thigh).translation;
        const Vector3 knee = model_transform(skeleton, local, leg.calf).translation;
        const Vector3 ankle = model_transform(skeleton, local, leg.foot).translation;
        const Vector3 line = ankle - hip;
        const Vector3 off_line = (knee - hip) - (length(line) > 1.0e-6F ? normalized(line) * dot(knee - hip, normalized(line)) : Vector3{});
        const Vector3 pole = knee + (length(off_line) > 1.0e-4F ? normalized(off_line) : Vector3{.z = 1.0F}) * 0.5F;
        const TwoBoneSolver solver{{.root = leg.thigh, .middle = leg.calf, .end = leg.foot, .pole = pole, .softness = LEG_SOFTNESS}};
        static_cast<void>(solver.solve(skeleton, local, std::span{&*targets[foot], 1}, 1.0F));
    }

    // Stairs: a riser ahead and a tread at a step's height.
    state.stair = StairState::NONE;
    if (m_settings.adapt_to_stairs && state.probes.count >= feet + 2)
    {
        const ProbeResult& riser = state.probes.results[feet];
        const ProbeResult& tread = state.probes.results[feet + 1];
        if (tread.hit)
        {
            const float height = tread.point.y - world.position.y;
            if (std::abs(height) >= m_settings.minimum_step_height && std::abs(height) <= m_settings.maximum_step_height && (riser.hit || height < 0.0F))
            {
                state.stair = height > 0.0F ? StairState::UP : StairState::DOWN;
                state.step_height = height;
            }
        }
    }
    output.pelvis_offset = state.pelvis_offset;
    output.balance_shift = state.balance_shift;
    output.stair = state.stair;
    output.step_height = state.step_height;
    return output;
}

// ================================================================================================= Ragdoll blending

RagdollBlendController::RagdollBlendController(float to_ragdoll,
                                               float to_animation) noexcept
    : m_to_ragdoll{std::max(to_ragdoll, 0.0F)}
    , m_to_animation{std::max(to_animation, 0.0F)}
{
    m_joint_weights.fill(1.0F);
}

void
RagdollBlendController::activate(std::optional<float> seconds) noexcept
{
    if (m_state == RagdollState::RAGDOLL || m_state == RagdollState::BLENDING_TO_RAGDOLL)
    {
        return;
    }
    m_state = RagdollState::BLENDING_TO_RAGDOLL;
    m_start = m_progress;
    m_elapsed = 0.0F;
    m_duration = std::max(seconds.value_or(m_to_ragdoll), 0.0F) * (1.0F - m_start);
    update(0.0F);
}

void
RagdollBlendController::deactivate(std::optional<float> seconds) noexcept
{
    if (m_state == RagdollState::ANIMATION || m_state == RagdollState::BLENDING_TO_ANIMATION)
    {
        return;
    }
    m_state = RagdollState::BLENDING_TO_ANIMATION;
    m_start = m_progress;
    m_elapsed = 0.0F;
    m_duration = std::max(seconds.value_or(m_to_animation), 0.0F) * m_start;
    update(0.0F);
}

void
RagdollBlendController::update(float seconds) noexcept
{
    // The linear weight moves from where the blend started to its end over the blend's time.
    m_elapsed += std::max(seconds, 0.0F);
    const float fraction = m_duration > 0.0F ? std::min(m_elapsed / m_duration, 1.0F) : 1.0F;
    if (m_state == RagdollState::BLENDING_TO_RAGDOLL)
    {
        m_progress = m_start + (1.0F - m_start) * fraction;
        if (fraction >= 1.0F)
        {
            m_state = RagdollState::RAGDOLL;
            m_progress = 1.0F;
        }
    }
    else if (m_state == RagdollState::BLENDING_TO_ANIMATION)
    {
        m_progress = m_start * (1.0F - fraction);
        if (fraction >= 1.0F)
        {
            m_state = RagdollState::ANIMATION;
            m_progress = 0.0F;
        }
    }
}

auto
RagdollBlendController::weight() const noexcept -> float
{
    // Eased (smoothstep): no jump in speed at either end of a blend.
    return m_progress * m_progress * (3.0F - 2.0F * m_progress);
}

auto
RagdollBlendController::joint_weight(JointIndex joint) const noexcept -> float
{
    return joint < m_joint_weights.size() ? m_joint_weights[joint] : 0.0F;
}

void
RagdollBlendController::set_joint_weight(JointIndex joint,
                                         float weight) noexcept
{
    if (joint < m_joint_weights.size())
    {
        m_joint_weights[joint] = std::clamp(weight, 0.0F, 1.0F);
    }
}

void
RagdollBlendController::set_joint_weights(float weight) noexcept
{
    m_joint_weights.fill(std::clamp(weight, 0.0F, 1.0F));
}

void
RagdollBlendController::blend(const SkeletonView& skeleton,
                              std::span<const SoaJointTransform> animated,
                              std::span<const SoaJointTransform> ragdoll,
                              std::span<SoaJointTransform> output) const noexcept
{
    const float blend_weight = weight();
    for (std::uint32_t joint = 0; joint < skeleton.joint_count(); ++joint)
    {
        const auto index = static_cast<JointIndex>(joint);
        const float amount = blend_weight * m_joint_weights[joint];
        const JointTransform from = pose_joint(animated, index);
        if (amount <= 0.0F)
        {
            set_pose_joint(output, index, from);
            continue;
        }
        const JointTransform to = pose_joint(ragdoll, index);
        set_pose_joint(output, index,
                       {.translation = from.translation + (to.translation - from.translation) * amount,
                        .rotation = interpolate(from.rotation, to.rotation, amount),
                        .scale = from.scale + (to.scale - from.scale) * amount});
    }
}

} // namespace gfx::animation
