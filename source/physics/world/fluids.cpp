// The fluids of a SteppedWorld (PhysicsWorld::add_fluid()): what they see of a step, their forces and the mass of them that moves
// with a body as edits like the application's — so every backend's bodies float, since every backend applies edits —, and what the
// contacts and joints did to the bodies in them, which the next step tells the fluids.
module;

#include <gfx/profiler.hpp>

module gfx.physics.world;

import std;
import gfx.core.errors;
import gfx.core.math;
import gfx.physics.enums;
import gfx.physics.errors;
import gfx.physics.handles;
import gfx.physics.interface;
import gfx.profiler;
import :edits;
import :snapshot;
import :state;
import :stepped_world;

namespace gfx::physics
{

namespace
{

/// The slot of @p handle.
template<class Tag>
[[nodiscard]] auto
slot_in(Handle<Tag> handle) noexcept -> std::size_t
{
    return handle.index(WorldShared::key());
}

/// 1 along the axes @p locks leaves free, 0 along the others (linear: the first three bits; angular: the last three).
[[nodiscard]] auto
freedom(MotionLock locks,
        std::uint32_t first) noexcept -> Vector3
{
    const std::uint32_t bits = std::to_underlying(locks) >> first;
    return {.x = (bits & 1U) == 0U ? 1.0F : 0.0F, .y = (bits & 2U) == 0U ? 1.0F : 0.0F, .z = (bits & 4U) == 0U ? 1.0F : 0.0F};
}

[[nodiscard]] auto
along(Vector3 vector,
      Vector3 axes) noexcept -> Vector3
{
    return {.x = vector.x * axes.x, .y = vector.y * axes.y, .z = vector.z * axes.z};
}

/// @p tensor of a body of orientation @p orientation, in world axes.
[[nodiscard]] auto
in_world(const Matrix3& tensor,
         const Quaternion& orientation) noexcept -> Matrix3
{
    const Matrix3 rotation = Matrix3::from_rotation(orientation);
    return rotation * tensor * transpose(rotation);
}

/// The velocity of the center of mass of a body.
[[nodiscard]] auto
center_velocity(const RigidBodyState& state,
                const MassProperties& mass) noexcept -> Vector3
{
    return state.linear_velocity + cross(state.angular_velocity, rotate(state.pose.orientation, mass.center_of_mass));
}

/// What two steps in a row had in common, axis by axis: the smaller of the two, none where they differ in sign.
[[nodiscard]] auto
lasting(Vector3 first,
        Vector3 second) noexcept -> Vector3
{
    const auto common = [](float one, float other) { return one * other > 0.0F ? (std::abs(one) < std::abs(other) ? one : other) : 0.0F; };
    return {.x = common(first.x, second.x), .y = common(first.y, second.y), .z = common(first.z, second.z)};
}

/// Whether @p edit changes what FluidStep::layout stands for: which bodies and colliders there are, and what they are.
[[nodiscard]] auto
changes_layout(const WorldEdit& edit) noexcept -> bool
{
    return std::visit(
        []<class Edit>(const Edit&) {
            return std::is_same_v<Edit, edits::CreateRigidBody> || std::is_same_v<Edit, edits::DestroyRigidBody> || std::is_same_v<Edit, edits::SetBodyKind> ||
                   std::is_same_v<Edit, edits::SetBodyMassProperties> || std::is_same_v<Edit, edits::SetBodyGravityScale> || std::is_same_v<Edit, edits::SetBodyMotionLocks> ||
                   std::is_same_v<Edit, edits::CreateCollider> || std::is_same_v<Edit, edits::DestroyCollider> || std::is_same_v<Edit, edits::SetColliderPose> ||
                   std::is_same_v<Edit, edits::SetColliderDensity> || std::is_same_v<Edit, edits::SetColliderFilter>;
        },
        edit);
}

[[nodiscard]] auto
is_zero(Vector3 vector) noexcept -> bool
{
    return vector.x == 0.0F && vector.y == 0.0F && vector.z == 0.0F;
}

} // namespace

void
SteppedWorld::Implementation::list_for_fluids()
{
    PROFILE_SCOPE("World: list the bodies for the fluids");
    // The bodies; those of the last step's list keep what is known of them.
    fluid_bodies.clear();
    fluid_places.assign(pending.rigid_bodies.size(), NO_FLUID_PLACE);
    fluid_records.resize(pending.rigid_bodies.size());
    for (std::size_t slot = 0; slot < pending.rigid_bodies.size(); ++slot)
    {
        const RigidBodyRecord& record = pending.rigid_bodies[slot];
        if (!record.handle)
        {
            continue;
        }
        FluidRecord& known = fluid_records[slot];
        if (known.body != record.handle)
        {
            known = {.body = record.handle};
        }
        fluid_places[slot] = static_cast<std::uint32_t>(fluid_bodies.size());
        fluid_bodies.push_back({.body = record.handle,
                                .kind = record.configuration.kind,
                                .state = record.state,
                                .mass = record.mass,
                                .gravity_scale = record.configuration.gravity_scale,
                                .locks = record.configuration.locks,
                                .force = lasting(known.force, known.force_before),
                                .torque = lasting(known.torque, known.torque_before)});
    }

    // The forces and impulses recorded for this step (the backends' alone otherwise); what moves a body wakes it.
    const auto pushed = [&](RigidBodyHandle body) -> FluidBody* {
        const std::size_t slot = slot_in(body);
        FluidBody* found = slot < fluid_places.size() && fluid_places[slot] != NO_FLUID_PLACE ? &fluid_bodies[fluid_places[slot]] : nullptr;
        if (found == nullptr || found->body != body || found->kind != BodyKind::DYNAMIC || found->mass.mass <= 0.0F)
        {
            return nullptr;
        }
        found->state.awake = true;
        return found;
    };
    const auto arm_of = [](const FluidBody& body, const std::optional<Vector3>& point) {
        return point ? *point - transform_point(body.state.pose, body.mass.center_of_mass) : Vector3{};
    };
    const auto push = [&](FluidBody& body, Vector3 impulse, Vector3 angular_impulse) {
        // (Heavier as in the last step: how much it is in this one, the fluids will say.)
        const float heavier = 1.0F + fluid_records[slot_in(body.body)].added_mass / body.mass.mass;
        const Matrix3 inertia = in_world(body.mass.inertia, body.state.pose.orientation) * heavier;
        const Vector3 spin = determinant(inertia) > std::numeric_limits<float>::min() ? inverse(inertia) * angular_impulse : Vector3{};
        const Vector3 center = center_velocity(body.state, body.mass) + along(impulse / (body.mass.mass * heavier), freedom(body.locks, 0));
        body.state.angular_velocity += along(spin, freedom(body.locks, 3));
        body.state.linear_velocity = center - cross(body.state.angular_velocity, rotate(body.state.pose.orientation, body.mass.center_of_mass));
    };
    for (const WorldEdit& edit : stepping_edits)
    {
        if (const auto* force = std::get_if<edits::ApplyForce>(&edit))
        {
            if (FluidBody* body = pushed(force->body))
            {
                body->force += force->force;
                body->torque += cross(arm_of(*body, force->point), force->force);
            }
        }
        else if (const auto* torque = std::get_if<edits::ApplyTorque>(&edit))
        {
            if (FluidBody* body = pushed(torque->body))
            {
                body->torque += torque->torque;
            }
        }
        else if (const auto* impulse = std::get_if<edits::ApplyLinearImpulse>(&edit))
        {
            if (FluidBody* body = pushed(impulse->body))
            {
                push(*body, impulse->impulse, cross(arm_of(*body, impulse->point), impulse->impulse));
            }
        }
        else if (const auto* turn = std::get_if<edits::ApplyAngularImpulse>(&edit))
        {
            if (FluidBody* body = pushed(turn->body))
            {
                push(*body, {}, turn->impulse);
            }
        }
    }

    // The colliders, when one changed since they were listed.
    if (listed_layout != fluid_layout)
    {
        fluid_colliders.clear();
        for (const ColliderRecord& record : pending.colliders)
        {
            if (record.handle)
            {
                fluid_colliders.push_back({.collider = record.handle,
                                           .body = record.body,
                                           .shape = record.configuration.shape,
                                           .pose = record.configuration.pose,
                                           .layers = record.configuration.filter.category});
            }
        }
        listed_layout = fluid_layout;
    }
}

void
SteppedWorld::Implementation::act_fluids(WorldShared& shared,
                                         float seconds)
{
    // Those added since the last step join; those let go leave, and what slept in them wakes.
    acting_fluids.clear();
    bool left = false;
    {
        const std::scoped_lock lock{shared.mutex};
        std::erase_if(shared.fluids, [&](const std::weak_ptr<Fluid>& fluid) {
            std::shared_ptr<Fluid> alive = fluid.lock();
            const bool gone = alive == nullptr;
            left = left || gone;
            if (!gone)
            {
                acting_fluids.push_back(std::move(alive));
            }
            return gone;
        });
    }
    fluid_loads.clear();
    if (left)
    {
        for (const RigidBodyRecord& record : pending.rigid_bodies)
        {
            if (record.handle && record.configuration.kind == BodyKind::DYNAMIC && !record.state.awake)
            {
                fluid_loads.push_back({.body = record.handle, .wake = true});
            }
        }
    }
    if (acting_fluids.empty() && fluid_loads.empty())
    {
        give_masses_back(true);
        fluid_records.clear();
        fluid_colliders.clear();
        listed_layout = 0;
        return;
    }

    // What they do. (The layout is another when an edit changed it, or when no fluid watched: what changed meanwhile is not known.)
    if (fluid_records.empty() || std::ranges::any_of(stepping_edits, changes_layout))
    {
        ++fluid_layout;
    }
    list_for_fluids();
    for (const std::shared_ptr<Fluid>& fluid : acting_fluids)
    {
        PROFILE_SCOPE("World: a fluid acts");
        fluid->act({.seconds = seconds, .gravity = pending.configuration.gravity, .bodies = fluid_bodies, .colliders = fluid_colliders, .layout = fluid_layout},
                   fluid_loads);
    }

    for (const FluidLoad& load : fluid_loads)
    {
        if (!std::isfinite(dot(load.force, load.force)) || !std::isfinite(dot(load.torque, load.torque)) || !std::isfinite(load.added_mass) || load.added_mass < 0.0F)
        {
            throw PhysicsError({.backend = backend->identity(),
                                .operation = "PhysicsWorld::step",
                                .problem = "a fluid gave a force or a torque that is not finite, or an added mass that is not finite or is negative",
                                .suggestion = "check what its act() computes",
                                .context = {.rigid_body = load.body}});
        }
    }

    // As edits, after the application's: first the bodies they wake (a body two of them wake, once).
    for (const FluidLoad& load : fluid_loads)
    {
        const RigidBodyRecord* record = load.wake ? find(pending, load.body) : nullptr;
        if (record != nullptr && record->configuration.kind == BodyKind::DYNAMIC && !record->state.awake)
        {
            stepping_edits.push_back(edits::SetBodyAwake{.body = load.body, .awake = true});
            apply_to_records(std::span{stepping_edits}.last(1));
            fluid_bodies[fluid_places[slot_in(load.body)]].state.awake = true;
        }
    }

    // Then what they do to each body together.
    for (const FluidLoad& load : fluid_loads)
    {
        const std::size_t slot = slot_in(load.body);
        const RigidBodyRecord* record = find(pending, load.body);
        if (record == nullptr || record->configuration.kind != BodyKind::DYNAMIC || record->mass.mass <= 0.0F ||
            (is_zero(load.force) && is_zero(load.torque) && load.added_mass == 0.0F) || !fluid_bodies[fluid_places[slot]].state.awake)
        {
            continue;
        }
        FluidRecord& known = fluid_records[slot];
        if (!std::exchange(known.loaded, true))
        {
            // (What acts on it in this step, but for its contacts and joints: measure_constraints().)
            const FluidBody& body = fluid_bodies[fluid_places[slot]];
            known.applied_force = body.force - lasting(known.force, known.force_before);
            known.applied_torque = body.torque - lasting(known.torque, known.torque_before);
            known.fluid_force = {};
            known.fluid_torque = {};
            known.added_mass = 0.0F;
        }
        known.fluid_force += load.force;
        known.fluid_torque += load.torque;
        known.added_mass += load.added_mass;
    }
    for (FluidRecord& known : fluid_records)
    {
        if (!known.loaded)
        {
            continue;
        }
        known.applied_force += known.fluid_force;
        known.applied_torque += known.fluid_torque;
        if (known.added_mass > 0.0F)
        {
            // Heavier for the backend by what moves with it, not for the gravity: contacts and joints push that too. (Told of it as a
            // force instead, from what they did in the last step, a load ten times as heavy as its raft made it bob ever higher.)
            RigidBodyRecord& record = *find(pending, known.body);
            const float heavier = 1.0F + known.added_mass / record.mass.mass;
            known.fluid_force -= (known.added_mass * record.configuration.gravity_scale) * pending.configuration.gravity;
            known.mass = record.mass;
            known.described_mass = record.configuration.mass_properties;
            known.heavier = true;
            known.masked = true;
            record.mass.mass *= heavier;
            record.mass.inertia = record.mass.inertia * heavier;
            record.configuration.mass_properties = record.mass;
            stepping_edits.push_back(edits::SetBodyMassProperties{.body = known.body, .properties = record.mass});
        }
        if (!is_zero(known.fluid_force))
        {
            stepping_edits.push_back(edits::ApplyForce{.body = known.body, .force = known.fluid_force, .point = {}});
        }
        if (!is_zero(known.fluid_torque))
        {
            stepping_edits.push_back(edits::ApplyTorque{.body = known.body, .torque = known.fluid_torque});
        }
    }
    give_masses_back(false);
}

void
SteppedWorld::Implementation::give_masses_back(bool all)
{
    for (FluidRecord& known : fluid_records)
    {
        // (One asleep keeps what it had: nothing moves it, and an edit could wake it.)
        const RigidBodyRecord* record = known.heavier && !known.masked ? find(pending, known.body) : nullptr;
        if (record != nullptr && (all || record->state.awake))
        {
            stepping_edits.push_back(edits::SetBodyMassProperties{.body = known.body, .properties = record->configuration.mass_properties});
            known.heavier = false;
            known.added_mass = 0.0F;
        }
    }
}

void
SteppedWorld::Implementation::restore_masses() noexcept
{
    for (FluidRecord& known : fluid_records)
    {
        if (std::exchange(known.masked, false))
        {
            if (RigidBodyRecord* record = find(pending, known.body))
            {
                record->mass = known.mass;
                record->configuration.mass_properties = known.described_mass;
            }
        }
    }
}

void
SteppedWorld::Implementation::forget_constraints()
{
    for (FluidRecord& known : fluid_records)
    {
        known = {.body = known.body, .added_mass = known.added_mass, .heavier = known.heavier};
    }
}

void
SteppedWorld::Implementation::measure_constraints(float seconds)
{
    // What the step changed in a body's momentum that neither the gravity nor what was applied to it explains: its contacts'
    // and joints' doing (its damping's too). Known for the bodies a fluid acted on, as heavy as the step had them.
    for (std::size_t slot = 0; slot < fluid_records.size(); ++slot)
    {
        FluidRecord& known = fluid_records[slot];
        const RigidBodyRecord* record = known.loaded ? find(pending, known.body) : nullptr;
        known.force_before = std::exchange(known.force, {});
        known.torque_before = std::exchange(known.torque, {});
        known.loaded = false;
        if (record == nullptr || !record->state.awake || record->mass.mass <= 0.0F)
        {
            continue;
        }
        const FluidBody& start = fluid_bodies[fluid_places[slot]];
        const MassProperties& mass = record->mass;
        const Vector3 change = center_velocity(record->state, mass) - center_velocity(start.state, mass);
        known.force = (mass.mass / seconds) * change - (start.mass.mass * start.gravity_scale) * pending.configuration.gravity - known.applied_force;
        const Vector3 spun = in_world(mass.inertia, record->state.pose.orientation) * record->state.angular_velocity -
                             in_world(mass.inertia, start.state.pose.orientation) * start.state.angular_velocity;
        known.torque = spun / seconds - known.applied_torque;
    }
}

} // namespace gfx::physics
