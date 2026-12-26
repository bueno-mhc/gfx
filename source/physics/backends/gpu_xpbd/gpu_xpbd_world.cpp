// GpuXpbdBackend: the edits become patches of the GPU body arrays, the colliders' data, the joints' data and the soft
// bodies' particles; a step is one command buffer (patches, the step's start backed up, the contacts' detection and the
// coloring of joints and contacts, substeps of prediction, soft-constraint, joint and contact projection and velocity
// update with the contacts' velocity pass, the joints' forces, sleep), submitted and waited for on the stepping thread,
// replayed from its backed-up start when a buffer or the recorded passes overflowed, and read back into the pending
// snapshot (bodies, joint states, broken joints, particles). The step's CPU stages are profiler scopes ("GPU XPBD: ..."),
// its GPU phases and passes GPU scopes of the backend's GpuTimer (added to the current profiler at each step), its sizes
// counters.
module;

#define GFX_PROFILE_CATEGORY ::gfx::profiler::ProfilerCategory::PHYSICS
#include <gfx/profiler.hpp>

module gfx.physics.gpu_xpbd;

import std;
import gfx.profiler;
import gfx.enums;
import gfx.errors;
import gfx.handles;
import gfx.interface;
import gfx.core.errors;
import gfx.core.handles;
import gfx.core.math;
import gfx.physics.enums;
import gfx.physics.errors;
import gfx.physics.handles;
import gfx.physics.interface;
import gfx.physics.shapes;
import gfx.physics.world;
import gfx.physics.gpu_xpbd.shaders;
import :settings;
import :resources;
import :primitives;
import :narrow_phase;
import :solver;
import :backend;

namespace gfx::physics::gpu_xpbd
{

namespace
{

/// Bytes of a query's input: the query, then the shape's record at 256 (gpu_queries.cpp).
constexpr std::uint64_t SHAPE_RECORD_BYTES_END = 512;

/// The mass properties a body moves with: a dynamic body's (a unit mass and inertia when its colliders give none), none
/// for the others (as the reference backend).
[[nodiscard]] auto
effective_mass(const RigidBodyRecord& record) noexcept -> MassProperties
{
    if (record.configuration.kind != BodyKind::DYNAMIC)
    {
        return {};
    }
    if (record.mass.mass > 0.0F)
    {
        return record.mass;
    }
    return {.mass = 1.0F, .center_of_mass = {}, .inertia = Matrix3::identity()};
}

/// 1 along the world axes @p locks leaves free, 0 along the others (linear: the first three bits; angular: the last three).
[[nodiscard]] auto
freedom(MotionLock locks,
        bool angular) noexcept -> Vector3
{
    const auto free = [locks](MotionLock lock) { return has_any(locks, lock) ? 0.0F : 1.0F; };
    return angular ? Vector3{.x = free(MotionLock::ANGULAR_X), .y = free(MotionLock::ANGULAR_Y), .z = free(MotionLock::ANGULAR_Z)}
                   : Vector3{.x = free(MotionLock::LINEAR_X), .y = free(MotionLock::LINEAR_Y), .z = free(MotionLock::LINEAR_Z)};
}

/// The inverse of @p inertia, or zero when it is singular (the body does not turn).
[[nodiscard]] auto
inverse_inertia(const Matrix3& inertia) noexcept -> Matrix3
{
    if (!(std::abs(determinant(inertia)) > std::numeric_limits<float>::min()))
    {
        return Matrix3{.columns = {Vector3{}, Vector3{}, Vector3{}}};
    }
    return inverse(inertia);
}

/// The world inverse inertia of a body of local inverse inertia @p local at @p orientation, 0 about the axes
/// @p angular_freedom locks.
[[nodiscard]] auto
world_inverse_inertia(const Matrix3& local,
                      const Quaternion& orientation,
                      Vector3 angular_freedom) noexcept -> Matrix3
{
    const Matrix3 rotation = Matrix3::from_rotation(orientation);
    const Matrix3 world = rotation * local * transpose(rotation);
    return Matrix3{.columns = {component_multiply(world.columns[0], angular_freedom) * angular_freedom.x,
                               component_multiply(world.columns[1], angular_freedom) * angular_freedom.y,
                               component_multiply(world.columns[2], angular_freedom) * angular_freedom.z}};
}

[[nodiscard]] constexpr auto
vector(Vector3 value,
       float w = 0.0F) noexcept -> GpuVector
{
    return {value.x, value.y, value.z, w};
}

[[nodiscard]] constexpr auto
vector(const Quaternion& value) noexcept -> GpuVector
{
    return {value.x, value.y, value.z, value.w};
}

/// The diagonal (xx, yy, zz) of a symmetric matrix, with @p w.
[[nodiscard]] constexpr auto
diagonal(const Matrix3& matrix,
         float w = 0.0F) noexcept -> GpuVector
{
    return {matrix.columns[0].x, matrix.columns[1].y, matrix.columns[2].z, w};
}

/// The off-diagonal terms (xy, xz, yz) of a symmetric matrix.
[[nodiscard]] constexpr auto
off_diagonal(const Matrix3& matrix) noexcept -> GpuVector
{
    return {matrix.columns[1].x, matrix.columns[2].x, matrix.columns[2].y, 0.0F};
}

/// COMPACT_READBACK: the listed bodies' count heads the readback (a vector's room), then five vectors per listed body.
constexpr std::uint64_t COMPACT_READBACK_HEADER = sizeof(GpuVector);
constexpr std::uint64_t COMPACT_READBACK_BODY = 5 * sizeof(GpuVector);

/// A vector of the readback at @p index of the array starting at @p offset.
[[nodiscard]] auto
read_vector(std::span<const std::byte> bytes,
            std::size_t offset,
            std::size_t index) noexcept -> GpuVector
{
    GpuVector value{};
    std::memcpy(value.data(), bytes.data() + offset + index * sizeof(GpuVector), sizeof(GpuVector));
    return value;
}

[[nodiscard]] constexpr auto
vector3(const GpuVector& value) noexcept -> Vector3
{
    return {.x = value[0], .y = value[1], .z = value[2]};
}

[[nodiscard]] constexpr auto
quaternion(const GpuVector& value) noexcept -> Quaternion
{
    return {.x = value[0], .y = value[1], .z = value[2], .w = value[3]};
}

/// The wall time between two instants, in seconds.
[[nodiscard]] auto
seconds_between(std::chrono::steady_clock::time_point start,
                std::chrono::steady_clock::time_point end) noexcept -> double
{
    return std::chrono::duration<double>(end - start).count();
}

/// The index of @p phase in StepStatistics::phase_seconds.
[[nodiscard]] constexpr auto
phase(StepPhase value) noexcept -> std::size_t
{
    return static_cast<std::size_t>(std::to_underlying(value));
}

/// How far a shape reaches from its frame's origin.
[[nodiscard]] auto
reach(const Shape& shape) noexcept -> float
{
    const Aabb bounds = shape.bounds();
    return length(component_maximum(component_absolute(bounds.minimum), component_absolute(bounds.maximum)));
}

/// What decides the static tree: a static collider's data and its body's pose (no padding: compared as bytes).
struct StaticSignature
{
    GpuCollider collider{};
    GpuVector center{};
    GpuVector orientation{};
};
static_assert(sizeof(StaticSignature) == sizeof(GpuCollider) + 2 * sizeof(GpuVector));

/// The bytes of a span (comparisons of GPU data, which has no padding).
template<class Element>
[[nodiscard]] auto
same_bytes(std::span<const Element> first,
           std::span<const Element> second) noexcept -> bool
{
    return first.size() == second.size() && (first.empty() || std::memcmp(first.data(), second.data(), first.size_bytes()) == 0);
}

} // namespace

// ===================================================================================================== the edits

/// The entry of a soft body made of @p description: its model, its constraints for the GPU color after color — the
/// model's colors, then its tethers' (a tether moves its first particle only: two conflict when they move the same
/// particle or one moves the other's anchor; colored greedily in order, 64 colors at a time, as the model colors the
/// others).
[[nodiscard]] auto
make_soft_body_entry(SoftBodyHandle handle,
                     const SoftBodyDescription& description) -> SoftBodyEntry
{
    SoftBodyEntry entry{.handle = handle, .model = std::make_shared<const SoftBodyModel>(description), .constraints = {}, .color_starts = {}, .first_particle = 0};
    const SoftBodyModel& model = *entry.model;
    const auto converted = [](const SoftBodyModel::Constraint& constraint) {
        return GpuSoftConstraint{.particles = constraint.particles, .kind = std::to_underlying(constraint.kind), .compliance = constraint.compliance, .rest = constraint.rest,
                                 .reserved = 0};
    };
    for (const SoftBodyModel::Constraint& constraint : model.constraints())
    {
        entry.constraints.push_back(converted(constraint));
    }
    entry.color_starts.assign(model.color_starts().begin(), model.color_starts().end());

    // The tethers' colors.
    const std::span<const SoftBodyModel::Constraint> tethers = model.tethers();
    std::vector<std::uint32_t> colors(tethers.size(), 0);
    std::vector<std::uint32_t> remaining(tethers.size());
    std::ranges::iota(remaining, 0U);
    std::vector<std::uint32_t> next;
    std::vector<std::uint64_t> held(model.particle_count(), 0);
    std::vector<std::uint64_t> anchored(model.particle_count(), 0);
    std::uint32_t color_count = 0;
    for (std::uint32_t base = 0; !remaining.empty(); base += 64)
    {
        std::ranges::fill(held, std::uint64_t{0});
        std::ranges::fill(anchored, std::uint64_t{0});
        next.clear();
        for (const std::uint32_t index : remaining)
        {
            const std::uint32_t moved = tethers[index].particles[0];
            const std::uint32_t anchor = tethers[index].particles[1];
            const std::uint64_t taken = held[moved] | anchored[moved] | held[anchor];
            if (taken == ~std::uint64_t{0})
            {
                next.push_back(index);
                continue;
            }
            const auto bit = static_cast<std::uint32_t>(std::countr_one(taken));
            colors[index] = base + bit;
            color_count = std::max(color_count, base + bit + 1);
            held[moved] |= std::uint64_t{1} << bit;
            anchored[anchor] |= std::uint64_t{1} << bit;
        }
        remaining.swap(next);
    }

    // The tethers color after color, in order within each, after the model's colors.
    std::vector<std::uint32_t> starts(color_count + 1, 0);
    for (const std::uint32_t color : colors)
    {
        ++starts[color + 1];
    }
    std::partial_sum(starts.begin(), starts.end(), starts.begin());
    const auto first = static_cast<std::uint32_t>(entry.constraints.size());
    entry.constraints.resize(first + tethers.size());
    std::vector<std::uint32_t> cursor(starts.begin(), starts.end() - 1);
    for (std::size_t index = 0; index < tethers.size(); ++index)
    {
        entry.constraints[first + cursor[colors[index]]++] = converted(tethers[index]);
    }
    for (std::uint32_t color = 0; color < color_count; ++color)
    {
        entry.color_starts.push_back(first + starts[color + 1]);
    }
    return entry;
}

/// Marks what each edit changed of the bodies, colliders and joints (forces and impulses come after: they need the final
/// centers).
/// Whether an edit leaves the colliders', joints' and soft bodies' layouts as they are (what INCREMENTAL_LAYOUTS keeps):
/// the bodies' motion, forces, impulses, damping, gravity scale and sleep, the world's gravity. Any other edit (including
/// edits added later) lays them out again.
/// @p velocity's components with those below 1e-18 (m/s, rad/s) as zero: squaring them gives denormal floats, which the
/// CPU computes about a hundred times slower (step_motion() over a resting cloth of 100 000 particles took 4 ms a step).
[[nodiscard]] auto
without_negligible(Vector3 velocity) noexcept -> Vector3
{
    constexpr float NEGLIGIBLE = 1.0e-18F;
    const auto kept = [](float component) { return std::abs(component) < NEGLIGIBLE ? 0.0F : component; };
    return {.x = kept(velocity.x), .y = kept(velocity.y), .z = kept(velocity.z)};
}

struct KeepsLayouts
{
    auto operator()(const edits::SetGravity& /*change*/) const noexcept -> bool
    {
        return true;
    }

    auto operator()(const edits::SetBodyLinearVelocity& /*change*/) const noexcept -> bool
    {
        return true;
    }

    auto operator()(const edits::SetBodyAngularVelocity& /*change*/) const noexcept -> bool
    {
        return true;
    }

    auto operator()(const edits::MoveKinematicBody& /*change*/) const noexcept -> bool
    {
        return true;
    }

    auto operator()(const edits::ApplyForce& /*change*/) const noexcept -> bool
    {
        return true;
    }

    auto operator()(const edits::ApplyTorque& /*change*/) const noexcept -> bool
    {
        return true;
    }

    auto operator()(const edits::ApplyLinearImpulse& /*change*/) const noexcept -> bool
    {
        return true;
    }

    auto operator()(const edits::ApplyAngularImpulse& /*change*/) const noexcept -> bool
    {
        return true;
    }

    auto operator()(const edits::SetBodyDamping& /*change*/) const noexcept -> bool
    {
        return true;
    }

    auto operator()(const edits::SetBodyGravityScale& /*change*/) const noexcept -> bool
    {
        return true;
    }

    auto operator()(const edits::SetBodySleepAllowed& /*change*/) const noexcept -> bool
    {
        return true;
    }

    auto operator()(const edits::SetBodyAwake& /*change*/) const noexcept -> bool
    {
        return true;
    }

    template<class Change>
    auto operator()(const Change& /*change*/) const noexcept -> bool
    {
        return false;
    }
};

struct ChangeMarker
{
    GpuXpbdBackend& backend;
    WorldSnapshot& pending;

    void operator()(const edits::CreateRigidBody& change) const
    {
        BodyEntry& entry = backend.body_entry(change.body);
        entry = {};
        entry.handle = change.body;
        entry.created = true;
    }

    void operator()(const edits::DestroyRigidBody& change) const
    {
        BodyEntry& entry = backend.body_entry(change.body);
        entry = {};
        entry.destroyed = true;
        backend.colliders_changed(true, true);
    }

    void operator()(const edits::SetBodyPose& change) const
    {
        BodyEntry& entry = backend.body_entry(change.body);
        entry.pose_set = true;
        entry.woken = true;
    }

    void operator()(const edits::SetBodyLinearVelocity& change) const
    {
        set_velocity(change.body);
    }

    void operator()(const edits::SetBodyAngularVelocity& change) const
    {
        set_velocity(change.body);
    }

    void operator()(const edits::MoveKinematicBody& change) const
    {
        set_velocity(change.body);
    }

    void operator()(const edits::SetBodyKind& change) const
    {
        reconfigure(change.body, true);
        backend.colliders_changed(true, true);
    }

    void operator()(const edits::SetBodyMassProperties& change) const
    {
        reconfigure(change.body, true);
        backend.colliders_changed(false, false);
    }

    void operator()(const edits::SetBodyDamping& change) const
    {
        reconfigure(change.body, false);
    }

    void operator()(const edits::SetBodyGravityScale& change) const
    {
        reconfigure(change.body, false);
    }

    void operator()(const edits::SetBodyMotionLocks& change) const
    {
        reconfigure(change.body, false);
    }

    void operator()(const edits::SetBodySleepAllowed& change) const
    {
        reconfigure(change.body, false);
    }

    void operator()(const edits::SetBodyAwake& change) const
    {
        BodyEntry& entry = backend.body_entry(change.body);
        entry.awake_set = true;
        entry.woken = change.awake;
    }

    void operator()(const edits::ApplyForce& change) const
    {
        push(change.body);
    }

    void operator()(const edits::ApplyTorque& change) const
    {
        push(change.body);
    }

    void operator()(const edits::ApplyLinearImpulse& change) const
    {
        push(change.body);
    }

    void operator()(const edits::ApplyAngularImpulse& change) const
    {
        push(change.body);
    }

    // Colliders: their data and lists; a body's mass (center) follows its colliders.
    void operator()(const edits::CreateCollider& change) const
    {
        ColliderEntry& entry = backend.collider_entry(change.collider);
        entry = {.handle = change.collider, .body = change.body, .shape = backend.shape_index(change.description.shape)};
        reconfigure(change.body, true);
        backend.colliders_changed(true, false);
    }

    void operator()(const edits::DestroyCollider& change) const
    {
        backend.forget_collider(change, pending);
        ColliderEntry& entry = backend.collider_entry(change.collider);
        if (entry.body)
        {
            reconfigure(entry.body, true);
        }
        entry = {};
        backend.colliders_changed(true, false);
    }

    void operator()(const edits::SetColliderPose& change) const
    {
        collider_changed(change.collider, true);
    }

    void operator()(const edits::SetColliderDensity& change) const
    {
        collider_changed(change.collider, true);
    }

    void operator()(const edits::SetColliderMaterial& change) const
    {
        collider_changed(change.collider, false);
    }

    void operator()(const edits::SetColliderFilter& change) const
    {
        collider_changed(change.collider, false);
    }

    // Triggers: their shapes in the table; their data comes from the records each step.
    void operator()(const edits::CreateTrigger& change) const
    {
        backend.trigger_entry(change.trigger) = {.handle = change.trigger, .shape = backend.shape_index(change.description.shape), .overlaps = {}};
        backend.colliders_changed(false, false);
    }

    void operator()(const edits::DestroyTrigger& change) const
    {
        backend.trigger_entry(change.trigger) = {};
        backend.colliders_changed(false, false);
    }

    // Joints: their frames, fixed at their creation from their bodies' poses (their parts and states come from the records
    // each step); a joint created, changed or enabled wakes its bodies.
    void operator()(const edits::CreateJoint& change) const
    {
        // From the bodies' poses when the joint was created (see edits::CreateJoint).
        backend.joint_entry(change.joint) = {.handle = change.joint, .frames = joint_frames(change.description, change.first_pose, change.second_pose)};
        wake(change.description);
    }

    void operator()(const edits::DestroyJoint& change) const
    {
        backend.joint_entry(change.joint) = {};
    }

    void operator()(const edits::UpdateJoint& change) const
    {
        wake(change.description);
    }

    void operator()(const edits::SetJointEnabled& change) const
    {
        if (const JointRecord* record = find(pending, change.joint))
        {
            wake(record->configuration);
        }
    }

    // Soft bodies: made or destroyed, their particles are laid out again (their spheres among the moving colliders); a
    // particle moved, their state is uploaded again; pins and settings come from the records each step.
    void operator()(const edits::CreateSoftBody& change) const
    {
        backend.soft_body_entry(change.soft_body) = make_soft_body_entry(change.soft_body, change.description);
        backend.soft_bodies_changed(true);
        backend.colliders_changed(true, false);
    }

    void operator()(const edits::DestroySoftBody& change) const
    {
        backend.soft_body_entry(change.soft_body) = {};
        backend.soft_bodies_changed(true);
        backend.colliders_changed(true, false);
    }

    void operator()(const edits::MoveParticle& /*change*/) const
    {
        backend.soft_bodies_changed(false);
    }

    // The rest: the records are all the backend needs (the world's settings, motion quality, contact events...).
    template<class Change>
    void operator()(const Change& /*change*/) const
    {
    }

private:
    void set_velocity(RigidBodyHandle body) const
    {
        BodyEntry& entry = backend.body_entry(body);
        entry.velocity_set = true;
        entry.woken = true;
    }

    void reconfigure(RigidBodyHandle body,
                     bool wakes) const
    {
        BodyEntry& entry = backend.body_entry(body);
        entry.reconfigured = true;
        entry.woken = entry.woken || wakes;
    }

    void wake(const JointDescription& joint) const
    {
        const auto [first, second] = joint_bodies(joint);
        for (const RigidBodyHandle body : {first, second})
        {
            if (body)
            {
                backend.body_entry(body).woken = true;
            }
        }
    }

    void push(RigidBodyHandle body) const
    {
        BodyEntry& entry = backend.body_entry(body);
        entry.pushed = true;
        entry.woken = true;
    }

    void collider_changed(ColliderHandle collider,
                          bool mass) const
    {
        const ColliderEntry& entry = backend.collider_entry(collider);
        if (mass && entry.body)
        {
            reconfigure(entry.body, true);
        }
        backend.colliders_changed(false, false);
    }
};

/// The center of mass a body's patch will have: from its record when its pose, mass or kind changed, else as the GPU has it.
[[nodiscard]] auto
patched_center(const BodyEntry& entry,
               const RigidBodyRecord& record) noexcept -> Vector3
{
    if (entry.created || entry.pose_set || entry.reconfigured)
    {
        const Transform& pose = record.state.pose;
        return pose.position + rotate(pose.orientation, effective_mass(record).center_of_mass);
    }
    return entry.center;
}

/// Accumulates the forces, torques and impulses of the edits (about the centers the patches will have).
struct PushCollector
{
    GpuXpbdBackend& backend;
    const WorldSnapshot& pending;

    void operator()(const edits::ApplyForce& change) const
    {
        BodyEntry& entry = backend.body_entry(change.body);
        entry.force += change.force;
        if (change.point)
        {
            entry.torque += cross(*change.point - center(change.body, entry), change.force);
        }
    }

    void operator()(const edits::ApplyTorque& change) const
    {
        backend.body_entry(change.body).torque += change.torque;
    }

    void operator()(const edits::ApplyLinearImpulse& change) const
    {
        BodyEntry& entry = backend.body_entry(change.body);
        entry.linear_impulse += change.impulse;
        if (change.point)
        {
            entry.angular_impulse += cross(*change.point - center(change.body, entry), change.impulse);
        }
    }

    void operator()(const edits::ApplyAngularImpulse& change) const
    {
        backend.body_entry(change.body).angular_impulse += change.impulse;
    }

    template<class Change>
    void operator()(const Change& /*change*/) const
    {
    }

private:
    [[nodiscard]] auto center(RigidBodyHandle body,
                              const BodyEntry& entry) const noexcept -> Vector3
    {
        const RigidBodyRecord* record = find(pending, body);
        return record != nullptr ? patched_center(entry, *record) : entry.center;
    }
};

// ===================================================================================================== GpuXpbdBackend

GpuXpbdBackend::GpuXpbdBackend(OwnedDevice owned,
                               Device& device,
                               const GpuXpbdDescription& settings,
                               TaskScheduler* scheduler)
    : m_owned{std::move(owned)}
    , m_device{device}
    , m_scheduler{scheduler}
    , m_capabilities{gpu_xpbd::capabilities(device, settings.variants)}
    , m_queue{&device.queue(m_capabilities.queue_type)}
    , m_command_pool{device.create_command_pool({.queue_type = m_capabilities.queue_type, .debug_name = "GPU physics steps"})}
    , m_command_buffer{m_command_pool->allocate(CommandBufferLevel::PRIMARY, "GPU physics step")}
    , m_timeline{device.create_timeline_semaphore({.initial_value = 0, .debug_name = "GPU physics steps"})}
    , m_pipeline_library{has_all(settings.optimizations, GpuOptimization::SHARED_PIPELINES) ? GpuPipelineLibrary::of(device, settings.pipeline_cache_path) : nullptr}
    , m_library_scope{m_pipeline_library.get()}
    , m_pipelines{device}
    , m_solver{device, m_capabilities, settings}
    , m_soft_bodies{device}
    , m_gpu_timer{device,
                  {.queue = m_capabilities.queue_type,
                   .frames_in_flight = 2,
                   .scopes_per_frame = GPU_XPBD_TIMED_SCOPES,
                   .name = std::format("GPU XPBD: {} {}", m_capabilities.device_name, m_capabilities.queue_type)}}
    , m_phases{m_gpu_timer}
{
    // Every optimization asked for runs on every device that runs the backend.
    m_capabilities.optimizations = settings.optimizations;

    // Every component's passes timed through the step's timer.
    m_solver.set_timer(&m_gpu_timer);
    m_soft_bodies.set_timer(&m_gpu_timer);
    m_passes.set(&m_gpu_timer);

    // The queries' command buffer, pipeline and buffers (made now: a query never allocates), the records their regions and
    // shapes take in the shape table.
    m_query_pool = device.create_command_pool({.queue_type = m_capabilities.queue_type, .debug_name = "GPU physics queries"});
    m_query_commands = m_query_pool->allocate(CommandBufferLevel::PRIMARY, "GPU physics query");
    m_query_pipeline = make_pipeline(device, shaders::query_comp, m_query_modules);

    // Every pipeline made: the scope closed, the device's cache written if it grew.
    m_library_scope.end();
    if (m_pipeline_library != nullptr)
    {
        m_pipeline_library->save();
    }
    m_query_pairs = device.create_buffer({.size = std::uint64_t{GPU_XPBD_QUERY_PAIRS} * sizeof(GpuPair), .usage = BufferUsage::STORAGE, .debug_name = "GPU physics: query pairs"});
    m_query_pieces = device.create_buffer(
        {.size = std::uint64_t{GPU_XPBD_QUERY_PIECES} * sizeof(GpuQueryResult), .usage = BufferUsage::STORAGE, .debug_name = "GPU physics: query pieces"});
    m_query_input.reserve(device, SHAPE_RECORD_BYTES_END, m_retired);
    const std::uint64_t answer_bytes = 2 * sizeof(GpuVector) + std::uint64_t{GPU_XPBD_QUERY_PAIRS} * sizeof(GpuQueryResult);
    m_query_answers = device.create_buffer(
        {.size = answer_bytes, .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE | BufferUsage::TRANSFER_DESTINATION, .debug_name = "GPU physics: query answers"});
    m_query_results.reserve(device, answer_bytes, m_retired);
    const std::shared_ptr<const Shape> placeholder = make_shape(BoxShape{});
    m_query_records = {m_solver.narrow_phase().add_shape(*placeholder), m_solver.narrow_phase().add_shape(*placeholder)};
}

GpuXpbdBackend::~GpuXpbdBackend()
{
    // The last step's buffers stay alive until the GPU is done with them; destructors never throw.
    try
    {
        if (m_timeline != nullptr && m_submitted > 0)
        {
            (void)m_timeline->wait(m_submitted);
        }
    }
    catch (...)
    {
        // A lost device: nothing waits any more.
    }

    // The waters of the world that outlive it hold nothing of its device any more.
    for (const std::shared_ptr<GpuWater>& water : m_waters)
    {
        water->detach();
    }
}

auto
GpuXpbdBackend::pipeline() const noexcept -> PipelineKinds
{
    return {.broad_phase = BroadPhaseKind::BACKEND, .narrow_phase = NarrowPhaseKind::BACKEND, .solver = SolverKind::XPBD, .integrator = IntegratorKind::XPBD};
}

void
GpuXpbdBackend::check(const WorldEdit& edit,
                      const RecordedWorld& /*recorded*/) const
{
    // What later phases bring is refused when recorded, never ignored; user constraints are refused for good. Every joint
    // kind and soft bodies are simulated.
    if (const auto* collider = std::get_if<edits::CreateCollider>(&edit))
    {
        GpuNarrowPhase::check_shape(*collider->description.shape);
    }
    if (const auto* trigger = std::get_if<edits::CreateTrigger>(&edit))
    {
        GpuNarrowPhase::check_shape(*trigger->description.shape);
    }
    if (std::holds_alternative<edits::CreateConstraint>(edit))
    {
        throw_unsupported(identity(), "PhysicsWorld::create_constraint", PhysicsCapability::USER_CONSTRAINTS,
                          "a user constraint's rows are C++ code (UserConstraint::rows()), which the GPU cannot run",
                          "use a joint, or the reference backend (PhysicsBackendKind::REFERENCE)");
    }
}

auto
GpuXpbdBackend::body_entry(RigidBodyHandle body) -> BodyEntry&
{
    const std::uint32_t index = slot(body);
    if (m_bodies.size() <= index)
    {
        m_bodies.resize(index + 1);
    }
    BodyEntry& entry = m_bodies[index];
    if (!entry.touched)
    {
        // Named by this step's edits (an edit that resets the entry may name it twice: the list is made unique).
        entry.touched = true;
        m_touched_bodies.push_back(index);
    }
    return entry;
}

auto
GpuXpbdBackend::collider_entry(ColliderHandle collider) -> ColliderEntry&
{
    const std::uint32_t index = slot(collider);
    if (m_colliders.size() <= index)
    {
        m_colliders.resize(index + 1);
    }
    return m_colliders[index];
}

auto
GpuXpbdBackend::joint_entry(JointHandle joint) -> JointEntry&
{
    const std::uint32_t index = slot(joint);
    if (m_joints.size() <= index)
    {
        m_joints.resize(index + 1);
    }
    return m_joints[index];
}

auto
GpuXpbdBackend::trigger_entry(TriggerHandle trigger) -> TriggerEntry&
{
    const std::uint32_t index = slot(trigger);
    if (m_triggers.size() <= index)
    {
        m_triggers.resize(index + 1);
    }
    return m_triggers[index];
}

auto
GpuXpbdBackend::soft_body_entry(SoftBodyHandle soft_body) -> SoftBodyEntry&
{
    const std::uint32_t index = slot(soft_body);
    if (m_soft_body_entries.size() <= index)
    {
        m_soft_body_entries.resize(index + 1);
    }
    return m_soft_body_entries[index];
}

void
GpuXpbdBackend::soft_bodies_changed(bool layout) noexcept
{
    m_soft_layout_changed = m_soft_layout_changed || layout;
    m_particle_state_dirty = true;
}

auto
GpuXpbdBackend::particle_shape(float radius) -> std::uint32_t
{
    // One sphere per radius (kept alive with the colliders' shapes).
    const auto key = std::bit_cast<std::uint32_t>(radius);
    if (const auto known = m_sphere_shapes.find(key); known != m_sphere_shapes.end())
    {
        return known->second;
    }
    const std::uint32_t index = shape_index(make_shape(SphereShape{.radius = radius}));
    m_sphere_shapes.emplace(key, index);
    return index;
}

void
GpuXpbdBackend::colliders_changed(bool lists,
                                  bool statics) noexcept
{
    m_colliders_dirty = true;
    m_lists_dirty = m_lists_dirty || lists;
    m_statics_dirty = m_statics_dirty || statics;
}

auto
GpuXpbdBackend::shape_index(const std::shared_ptr<const Shape>& shape) -> std::uint32_t
{
    // Each distinct shape once (kept alive: its address is the key); the narrow phase uploads the table before the step.
    if (const auto known = m_shape_indices.find(shape.get()); known != m_shape_indices.end())
    {
        return known->second;
    }
    const std::uint32_t index = m_solver.narrow_phase().add_shape(*shape);
    m_shape_indices.emplace(shape.get(), index);
    m_shapes.push_back(shape);
    return index;
}

void
GpuXpbdBackend::apply(std::span<const WorldEdit> edits,
                      WorldSnapshot& pending)
{
    // What changed first, then the forces and impulses about the centers the patches will have.
    PROFILE_SCOPE("GPU XPBD: apply the edits");
    m_edited = m_edited || !edits.empty();
    const ChangeMarker marker{.backend = *this, .pending = pending};
    const bool incremental = has_all(m_capabilities.optimizations, GpuOptimization::INCREMENTAL_LAYOUTS);
    for (const WorldEdit& edit : edits)
    {
        std::visit(marker, edit);
        m_layouts_dirty = m_layouts_dirty || !incremental || !std::visit(KeepsLayouts{}, edit);
    }
    wake_beside_destroyed(pending);
    m_layouts_dirty = m_layouts_dirty || !incremental;
    const PushCollector collector{.backend = *this, .pending = pending};
    for (const WorldEdit& edit : edits)
    {
        std::visit(collector, edit);
    }

    // The patches of the bodies the edits changed, in slot order (the same edits make the same command buffer): the slots
    // the edits named, not every body.
    const auto body_count = static_cast<std::uint32_t>(pending.rigid_bodies.size());
    if (m_bodies.size() < body_count)
    {
        m_bodies.resize(body_count);
    }
    m_body_patches.clear();
    if (m_body_motions.size() < m_bodies.size())
    {
        m_body_motions.resize(m_bodies.size());
    }
    std::ranges::sort(m_touched_bodies);
    const auto [last, end] = std::ranges::unique(m_touched_bodies);
    m_touched_bodies.erase(last, end);
    for (const std::uint32_t slot : m_touched_bodies)
    {
        BodyEntry& entry = m_bodies[slot];
        entry.touched = false;
        if (slot >= body_count)
        {
            continue;
        }
        if (entry.created || entry.destroyed || entry.pose_set || entry.velocity_set || entry.reconfigured || entry.woken || entry.awake_set || entry.pushed)
        {
            RigidBodyRecord& record = pending.rigid_bodies[slot];
            m_body_patches.push_back(make_patch(slot, record.handle ? &record : nullptr, pending));
            keep_motion(slot, record.handle ? &record : nullptr);
        }
    }
    m_touched_bodies.clear();
}

auto
GpuXpbdBackend::make_patch(std::uint32_t slot,
                           RigidBodyRecord* record,
                           WorldSnapshot& pending) -> GpuBodyPatch
{
    BodyEntry& entry = m_bodies[slot];
    if (record == nullptr)
    {
        // A freed slot.
        entry = {};
        return {.slot = slot};
    }

    // Woken dynamic bodies are awake (WOKE_UP); asleep and static ones have no velocity (in their records too).
    const RigidBodyDescription& configuration = record->configuration;
    RigidBodyState& state = record->state;
    if (entry.woken && configuration.kind == BodyKind::DYNAMIC && !state.awake)
    {
        state.awake = true;
        pending.sleep_events.push_back({.kind = SleepEventKind::WOKE_UP, .body = record->handle});
    }
    const bool dynamic = configuration.kind == BodyKind::DYNAMIC;
    const bool kinematic = configuration.kind == BodyKind::KINEMATIC;
    const bool moves = kinematic || (dynamic && state.awake);

    // The pose: the record's when set, else the GPU's.
    const MassProperties mass = effective_mass(*record);
    const Quaternion orientation = entry.created || entry.pose_set ? state.pose.orientation : entry.orientation;
    const Vector3 center = patched_center(entry, *record);

    // The velocities of the center: the record's when set, else the GPU's; along the free axes; then the impulses.
    const Vector3 linear_freedom = freedom(configuration.locks, false);
    const Vector3 angular_freedom = freedom(configuration.locks, true);
    const Matrix3 local_inverse_inertia = inverse_inertia(mass.inertia);
    const float inverse_mass = dynamic ? 1.0F / mass.mass : 0.0F;
    Vector3 angular_velocity{};
    Vector3 linear_velocity{};
    if (moves)
    {
        const bool from_record = entry.created || entry.velocity_set || entry.reconfigured;
        angular_velocity = from_record ? state.angular_velocity : entry.angular_velocity;
        linear_velocity = from_record ? state.linear_velocity + cross(angular_velocity, center - state.pose.position) : entry.linear_velocity;
        if (dynamic)
        {
            // Along the free axes (kinematic bodies move as told), then the impulses.
            linear_velocity = component_multiply(linear_velocity, linear_freedom) + component_multiply(entry.linear_impulse, linear_freedom) * inverse_mass;
            angular_velocity = component_multiply(angular_velocity, angular_freedom) +
                               world_inverse_inertia(local_inverse_inertia, orientation, angular_freedom) * entry.angular_impulse;
        }
    }
    else
    {
        state.linear_velocity = {};
        state.angular_velocity = {};
    }

    // The flags: kind, awake, may sleep, locks (the patch also restarts the body's sleep timer).
    GpuBodyFlag flags = GpuBodyFlag::SIMULATED;
    flags |= dynamic ? GpuBodyFlag::DYNAMIC : GpuBodyFlag::NONE;
    flags |= kinematic ? GpuBodyFlag::KINEMATIC : GpuBodyFlag::NONE;
    flags |= moves ? GpuBodyFlag::AWAKE : GpuBodyFlag::NONE;
    flags |= configuration.allow_sleep ? GpuBodyFlag::SLEEPS : GpuBodyFlag::NONE;
    const std::uint32_t word = std::to_underlying(flags) | (std::uint32_t{std::to_underlying(configuration.locks)} << GPU_XPBD_BODY_LOCK_SHIFT);
    const bool pushed = dynamic && state.awake;
    const GpuBodyPatch patch{
        .slot = slot,
        .flags = word,
        .center = vector(center, inverse_mass),
        .orientation = vector(orientation),
        .linear_velocity = vector(linear_velocity, configuration.linear_damping),
        .angular_velocity = vector(angular_velocity, configuration.angular_damping),
        .inverse_inertia_diagonal = diagonal(local_inverse_inertia, configuration.gravity_scale),
        .inverse_inertia_off = off_diagonal(local_inverse_inertia),
        .inertia_diagonal = diagonal(dynamic ? mass.inertia : Matrix3{.columns = {Vector3{}, Vector3{}, Vector3{}}}),
        .inertia_off = off_diagonal(dynamic ? mass.inertia : Matrix3{.columns = {Vector3{}, Vector3{}, Vector3{}}}),
        .force = vector(pushed ? entry.force : Vector3{}),
        .torque = vector(pushed ? entry.torque : Vector3{}),
    };

    // The mirror now holds what the GPU will; the changes are consumed.
    const RigidBodyHandle handle = entry.handle ? entry.handle : record->handle;
    entry = {};
    entry.handle = handle;
    entry.center = center;
    entry.orientation = orientation;
    entry.linear_velocity = linear_velocity;
    entry.angular_velocity = angular_velocity;
    return patch;
}

void
GpuXpbdBackend::update_colliders(const WorldSnapshot& pending)
{
    // The colliders' data (poses about their bodies' centers of mass), the moving and static lists, the bodies' radii.
    const auto collider_count = static_cast<std::uint32_t>(pending.colliders.size());
    std::vector<GpuCollider> data(collider_count);
    std::vector<std::uint32_t> moving;
    std::vector<std::uint32_t> statics;
    std::vector<StaticSignature> signature;
    m_body_radii.assign(pending.rigid_bodies.size(), 0.0F);
    if (m_colliders.size() < collider_count)
    {
        m_colliders.resize(collider_count);
    }
    for (std::uint32_t collider = 0; collider < collider_count; ++collider)
    {
        const ColliderRecord& record = pending.colliders[collider];
        m_colliders[collider].contact_events = record.handle && record.configuration.contact_events;
        const RigidBodyRecord* body = record.handle ? find(pending, record.body) : nullptr;
        if (body == nullptr)
        {
            continue;
        }
        const ColliderDescription& configuration = record.configuration;
        const Vector3 position = configuration.pose.position - effective_mass(*body).center_of_mass;
        const auto category = std::to_underlying(configuration.filter.category);
        const auto mask = std::to_underlying(configuration.filter.mask);
        const Friction& friction = configuration.material.friction;
        const std::uint32_t body_slot = slot(record.body);
        data[collider] = {.position = vector(position),
                          .orientation = vector(configuration.pose.orientation),
                          .body = body_slot,
                          .shape = m_colliders[collider].shape,
                          .flags = GPU_COLLIDER_LIVE,
                          .group = configuration.filter.group,
                          .filter = {static_cast<std::uint32_t>(category), static_cast<std::uint32_t>(category >> 32U), static_cast<std::uint32_t>(mask),
                                     static_cast<std::uint32_t>(mask >> 32U)},
                          .material = {friction.static_coefficient, friction.dynamic_coefficient, friction.rolling, configuration.material.restitution}};
        m_body_radii[body_slot] = std::max(m_body_radii[body_slot], length(position) + reach(*configuration.shape));
        if (body->configuration.kind == BodyKind::STATIC)
        {
            statics.push_back(collider);
            const BodyEntry& entry = m_bodies[body_slot];
            signature.push_back({.collider = data[collider], .center = vector(entry.center), .orientation = vector(entry.orientation)});
        }
        else
        {
            moving.push_back(collider);
        }
    }

    // The particles' spheres: moving colliders after the colliders' slots, their nodes after the bodies' slots (soft bodies
    // laid out by update_soft_bodies()).
    const auto body_count = static_cast<std::uint32_t>(pending.rigid_bodies.size());
    for (std::uint32_t soft_slot = 0; soft_slot < m_soft_body_entries.size(); ++soft_slot)
    {
        const SoftBodyEntry& entry = m_soft_body_entries[soft_slot];
        if (!entry.handle)
        {
            continue;
        }
        const SoftBodyDescription& settings = pending.soft_bodies[soft_slot].configuration;
        const std::uint32_t shape = particle_shape(settings.particle_radius);
        const auto category = std::to_underlying(settings.filter.category);
        const auto mask = std::to_underlying(settings.filter.mask);
        for (std::uint32_t particle = 0; particle < entry.model->particle_count(); ++particle)
        {
            moving.push_back(static_cast<std::uint32_t>(data.size()));
            data.push_back({.position = {},
                            .orientation = {0.0F, 0.0F, 0.0F, 1.0F},
                            .body = body_count + entry.first_particle + particle,
                            .shape = shape,
                            .flags = GPU_COLLIDER_LIVE | GPU_COLLIDER_PARTICLE,
                            .group = settings.filter.group,
                            .filter = {static_cast<std::uint32_t>(category), static_cast<std::uint32_t>(category >> 32U), static_cast<std::uint32_t>(mask),
                                       static_cast<std::uint32_t>(mask >> 32U)},
                            .material = {settings.friction, settings.friction, 0.0F, 0.0F}});
        }
    }

    // The triggers' shapes after them: about their bodies' centers of mass, or in the world (no body).
    std::vector<std::uint32_t> triggers;
    m_trigger_slots.clear();
    for (std::uint32_t trigger_slot = 0; trigger_slot < m_triggers.size() && trigger_slot < pending.triggers.size(); ++trigger_slot)
    {
        const TriggerRecord& record = pending.triggers[trigger_slot];
        if (!record.handle || !m_triggers[trigger_slot].handle)
        {
            continue;
        }
        const TriggerDescription& configuration = record.configuration;
        const RigidBodyRecord* body = configuration.body ? find(pending, configuration.body) : nullptr;
        if (configuration.body && body == nullptr)
        {
            continue;
        }
        const Vector3 position = body != nullptr ? configuration.pose.position - effective_mass(*body).center_of_mass : configuration.pose.position;
        const auto category = std::to_underlying(configuration.filter.category);
        const auto mask = std::to_underlying(configuration.filter.mask);
        triggers.push_back(static_cast<std::uint32_t>(data.size()));
        m_trigger_slots.push_back(trigger_slot);
        data.push_back({.position = vector(position),
                        .orientation = vector(configuration.pose.orientation),
                        .body = body != nullptr ? slot(configuration.body) : NO_SOLVER_BODY,
                        .shape = m_triggers[trigger_slot].shape,
                        .flags = GPU_COLLIDER_TRIGGER,
                        .group = configuration.filter.group,
                        .filter = {static_cast<std::uint32_t>(category), static_cast<std::uint32_t>(category >> 32U), static_cast<std::uint32_t>(mask),
                                   static_cast<std::uint32_t>(mask >> 32U)},
                        .material = {}});
    }

    // Uploaded when anything changed; the static tree rebuilt when a static collider or a static body's pose changed.
    const std::span<const std::byte> signature_bytes = std::as_bytes(std::span{signature});
    const bool lists_changed = !same_bytes(std::span<const std::uint32_t>{moving}, std::span<const std::uint32_t>{m_moving_list}) ||
                               !same_bytes(std::span<const std::uint32_t>{statics}, std::span<const std::uint32_t>{m_static_list});
    const bool data_changed = !same_bytes(std::span<const GpuCollider>{data}, std::span<const GpuCollider>{m_collider_data}) ||
                              !same_bytes(std::span<const std::uint32_t>{triggers}, std::span<const std::uint32_t>{m_trigger_list});
    const bool statics_changed = lists_changed || m_statics_dirty || !same_bytes(signature_bytes, std::span<const std::byte>{m_static_signature});
    // (The water's static obstacles: the static colliders and their bodies' poses, which their list and signature hold — not a
    // body that came or went, which marks the statics dirty whatever its kind.)
    const bool static_colliders_changed = !same_bytes(std::span<const std::uint32_t>{statics}, std::span<const std::uint32_t>{m_static_list}) ||
                                          !same_bytes(signature_bytes, std::span<const std::byte>{m_static_signature});
    if (lists_changed || data_changed || statics_changed)
    {
        m_solver.set_colliders(data, moving, statics, triggers, statics_changed);
        m_collider_data = std::move(data);
        m_moving_list = std::move(moving);
        m_static_list = std::move(statics);
        m_trigger_list = std::move(triggers);
        m_static_signature.assign(signature_bytes.begin(), signature_bytes.end());
    }
    m_lists_changed = m_lists_changed || lists_changed;
    m_water_pieces_dirty = true;
    m_water_obstacles_dirty = m_water_obstacles_dirty || static_colliders_changed;
    m_colliders_dirty = false;
    m_lists_dirty = false;
    m_statics_dirty = false;
}

void
GpuXpbdBackend::update_joints(const WorldSnapshot& pending)
{
    // Each joint's bodies, flags (active while enabled), frames about its bodies' centers of mass, breaking thresholds and
    // parts; the bodies joints keep apart (enabled joints between two bodies), sorted.
    const auto joint_count = static_cast<std::uint32_t>(pending.joints.size());
    std::vector<GpuJoint> joints(joint_count);
    std::vector<GpuJointPart> parts;
    std::vector<std::array<std::uint32_t, 2>> joined;
    for (std::uint32_t joint_slot = 0; joint_slot < joint_count; ++joint_slot)
    {
        const JointRecord& record = pending.joints[joint_slot];
        if (!record.handle || joint_slot >= m_joints.size())
        {
            continue;
        }
        const auto [first, second] = joint_bodies(record.configuration);
        const RigidBodyRecord* first_record = find(pending, first);
        const RigidBodyRecord* second_record = second ? find(pending, second) : nullptr;
        if (first_record == nullptr || (second && second_record == nullptr))
        {
            continue;
        }
        const JointFrames& frames = m_joints[joint_slot].frames;
        const Vector3 first_center = effective_mass(*first_record).center_of_mass;
        const Vector3 second_center = second_record != nullptr ? effective_mass(*second_record).center_of_mass : Vector3{};
        const JointBreaking breaking = std::visit([](const auto& description) { return description.breaking; }, record.configuration);
        const auto first_part = static_cast<std::uint32_t>(parts.size());
        append_joint_parts(record.configuration, parts);
        joints[joint_slot] = {.first = slot(first),
                              .second = second ? slot(second) : NO_SOLVER_BODY,
                              .flags = record.state.enabled ? std::to_underlying(GpuJointFlag::ACTIVE) : 0U,
                              .part_count = static_cast<std::uint32_t>(parts.size()) - first_part,
                              .first_part = first_part,
                              .reserved = {},
                              .first_position = vector(frames.first.position - first_center, breaking.force),
                              .first_orientation = vector(frames.first.orientation),
                              .second_position = vector(frames.second.position - second_center, breaking.torque),
                              .second_orientation = vector(frames.second.orientation)};
        if (record.state.enabled && second && keeps_apart(record.configuration))
        {
            const std::uint32_t first_slot = slot(first);
            const std::uint32_t second_slot = slot(second);
            joined.push_back({std::min(first_slot, second_slot), std::max(first_slot, second_slot)});
        }
    }
    std::ranges::sort(joined);
    const auto [duplicates, end] = std::ranges::unique(joined);
    joined.erase(duplicates, end);

    // The pins that share their corrections with a body (a dynamic one with mass) or are compliant: joints of a PIN part
    // from the particle's node to the point of the body (about its center of mass) or of the world, after the joints'
    // slots (rigid pins to the world or to other bodies make their particles kinematic instead).
    const auto body_count = static_cast<std::uint32_t>(pending.rigid_bodies.size());
    constexpr float NEVER = std::numeric_limits<float>::infinity();
    for (std::uint32_t soft_slot = 0; soft_slot < m_soft_body_entries.size(); ++soft_slot)
    {
        const SoftBodyEntry& entry = m_soft_body_entries[soft_slot];
        if (!entry.handle)
        {
            continue;
        }
        for (const ParticlePin& pin : pending.soft_bodies[soft_slot].configuration.pins)
        {
            const RigidBodyRecord* body = pin.body ? find(pending, pin.body) : nullptr;
            if (pin.particle >= entry.model->particle_count() || (pin.body && body == nullptr))
            {
                continue;
            }
            const bool shared = body != nullptr && effective_mass(*body).mass > 0.0F;
            if (!shared && pin.compliance == 0.0F)
            {
                continue;
            }
            const auto first_part = static_cast<std::uint32_t>(parts.size());
            parts.push_back({.kind = std::to_underlying(GpuJointPartKind::PIN), .axis = 0, .reserved = {}, .lower = {0.0F, 0.0F, 0.0F, pin.compliance}, .upper = {}});
            const Vector3 point = body != nullptr ? pin.point - effective_mass(*body).center_of_mass : pin.point;
            joints.push_back({.first = body_count + entry.first_particle + pin.particle,
                              .second = body != nullptr ? slot(pin.body) : NO_SOLVER_BODY,
                              .flags = std::to_underlying(GpuJointFlag::ACTIVE),
                              .part_count = 1,
                              .first_part = first_part,
                              .reserved = {},
                              .first_position = {0.0F, 0.0F, 0.0F, NEVER},
                              .first_orientation = {0.0F, 0.0F, 0.0F, 1.0F},
                              .second_position = vector(point, NEVER),
                              .second_orientation = {0.0F, 0.0F, 0.0F, 1.0F}});
        }
    }

    // Uploaded when anything changed.
    const bool changed = !same_bytes(std::span<const GpuJoint>{joints}, std::span<const GpuJoint>{m_joint_data}) ||
                         !same_bytes(std::span<const GpuJointPart>{parts}, std::span<const GpuJointPart>{m_part_data}) ||
                         !same_bytes(std::span<const std::array<std::uint32_t, 2>>{joined}, std::span<const std::array<std::uint32_t, 2>>{m_joined_data});
    if (changed)
    {
        m_solver.set_joints(joints, parts, joined);
        m_joint_data = std::move(joints);
        m_part_data = std::move(parts);
        m_joined_data = std::move(joined);
    }
}

void
GpuXpbdBackend::update_soft_bodies(const WorldSnapshot& pending)
{
    // Laid out again when soft bodies were made or destroyed: each live one's particles after the previous one's, in slot
    // order; their constraints (particle indices shifted) gathered color by color — a color of every soft body in one
    // pass.
    if (m_soft_layout_changed)
    {
        std::uint32_t first = 0;
        std::size_t colors = 0;
        for (SoftBodyEntry& entry : m_soft_body_entries)
        {
            if (entry.handle)
            {
                entry.first_particle = first;
                first += entry.model->particle_count();
                colors = std::max(colors, entry.color_starts.size() - 1);
            }
        }
        m_particle_count = first;
        std::vector<GpuSoftConstraint> constraints;
        std::vector<std::uint32_t> color_starts{0};
        for (std::size_t color = 0; color < colors; ++color)
        {
            for (const SoftBodyEntry& entry : m_soft_body_entries)
            {
                if (!entry.handle || color + 1 >= entry.color_starts.size())
                {
                    continue;
                }
                for (std::uint32_t index = entry.color_starts[color]; index < entry.color_starts[color + 1]; ++index)
                {
                    GpuSoftConstraint constraint = entry.constraints[index];
                    for (std::uint32_t& particle : constraint.particles)
                    {
                        particle += entry.first_particle;
                    }
                    constraints.push_back(constraint);
                }
            }
            color_starts.push_back(static_cast<std::uint32_t>(constraints.size()));
        }
        m_soft_bodies.set_constraints(constraints, color_starts);
        m_soft_layout_changed = false;
        m_particle_state_dirty = true;
    }

    // Their state from the records, when laid out again or when an edit moved a particle (the records hold what the GPU
    // computed, exactly).
    if (m_particle_state_dirty)
    {
        std::vector<GpuVector> positions(m_particle_count);
        std::vector<GpuVector> velocities(m_particle_count);
        for (std::uint32_t soft_slot = 0; soft_slot < m_soft_body_entries.size(); ++soft_slot)
        {
            const SoftBodyEntry& entry = m_soft_body_entries[soft_slot];
            if (!entry.handle)
            {
                continue;
            }
            const SoftBodyRecord& record = pending.soft_bodies[soft_slot];
            for (std::uint32_t particle = 0; particle < entry.model->particle_count(); ++particle)
            {
                positions[entry.first_particle + particle] = vector(record.positions[particle]);
                velocities[entry.first_particle + particle] = vector(record.velocities[particle]);
            }
        }
        m_soft_bodies.set_state(positions, velocities);
        m_particle_state_dirty = false;
    }

    // The particles (inverse masses, pins) and the soft bodies' settings, uploaded when they changed: a particle pinned
    // rigidly to the world or to a body that takes no correction follows its point (kinematic, as the abstraction's
    // soft-body solver holds it); its soft body's constraints iterate its sub-steps over the world's substeps per substep.
    const std::uint32_t substeps = std::max(pending.configuration.solver.sub_steps, 1U);
    std::vector<GpuParticle> particles(m_particle_count);
    std::vector<GpuSoftBody> soft_bodies;
    std::uint32_t iterations = 0;
    const GpuBodyFlag simulated = GpuBodyFlag::SIMULATED | GpuBodyFlag::AWAKE;
    for (std::uint32_t soft_slot = 0; soft_slot < m_soft_body_entries.size(); ++soft_slot)
    {
        const SoftBodyEntry& entry = m_soft_body_entries[soft_slot];
        if (!entry.handle)
        {
            continue;
        }
        const SoftBodyDescription& settings = pending.soft_bodies[soft_slot].configuration;
        const SoftBodyModel& model = *entry.model;
        const auto index = static_cast<std::uint32_t>(soft_bodies.size());
        const std::uint32_t soft_iterations = (std::max(settings.sub_steps, 1U) + substeps - 1) / substeps;
        iterations = std::max(iterations, soft_iterations);
        soft_bodies.push_back({.gravity_scale = settings.gravity_scale,
                               .damping = settings.damping,
                               .radius = settings.particle_radius,
                               .friction = settings.friction,
                               .iterations = soft_iterations,
                               .flags = settings.self_collision ? GPU_SOFT_BODY_SELF_COLLISION : 0U,
                               .first_particle = entry.first_particle,
                               .particle_count = model.particle_count()});
        for (std::uint32_t particle = 0; particle < model.particle_count(); ++particle)
        {
            const float inverse_mass = model.inverse_masses()[particle];
            particles[entry.first_particle + particle] = {.inverse_mass = inverse_mass,
                                                          .flags = std::to_underlying(simulated | (inverse_mass > 0.0F ? GpuBodyFlag::DYNAMIC : GpuBodyFlag::NONE)),
                                                          .soft_body = index,
                                                          .pin_body = NO_SOLVER_BODY,
                                                          .rest = vector(model.rest_positions()[particle]),
                                                          .pin_point = {}};
        }
        for (const ParticlePin& pin : settings.pins)
        {
            const RigidBodyRecord* body = pin.body ? find(pending, pin.body) : nullptr;
            if (pin.particle >= model.particle_count() || pin.compliance != 0.0F || (pin.body && (body == nullptr || effective_mass(*body).mass > 0.0F)))
            {
                continue;
            }
            GpuParticle& held = particles[entry.first_particle + pin.particle];
            held.inverse_mass = 0.0F;
            held.flags = std::to_underlying(simulated | GpuBodyFlag::KINEMATIC);
            held.pin_body = body != nullptr ? slot(pin.body) : NO_SOLVER_BODY;
            held.pin_point = vector(pin.point);
        }
    }
    m_soft_bodies.set_iterations(iterations);
    if (!same_bytes(std::span<const GpuParticle>{particles}, std::span<const GpuParticle>{m_particle_data}) ||
        !same_bytes(std::span<const GpuSoftBody>{soft_bodies}, std::span<const GpuSoftBody>{m_soft_body_data}))
    {
        m_soft_bodies.set_particles(particles, soft_bodies);
        m_particle_data = std::move(particles);
        m_soft_body_data = std::move(soft_bodies);
    }
}

void
GpuXpbdBackend::keep_motion(std::uint32_t slot,
                            const RigidBodyRecord* record) noexcept
{
    // The speeds of a moving body (kinematic, or dynamic and awake), as step_motion() combines them with its radius.
    if (m_body_motions.size() <= slot)
    {
        m_body_motions.resize(std::size_t{slot} + 1);
    }
    const bool moves = record != nullptr && record->handle &&
                       (record->configuration.kind == BodyKind::KINEMATIC || (record->configuration.kind == BodyKind::DYNAMIC && record->state.awake));
    if (!moves)
    {
        m_body_motions[slot] = {};
        return;
    }
    const BodyEntry& entry = m_bodies[slot];
    m_body_motions[slot] = {.linear = length(without_negligible(entry.linear_velocity)),
                            .angular = length(without_negligible(entry.angular_velocity)),
                            .gravity_scale = record->configuration.kind == BodyKind::DYNAMIC ? std::abs(record->configuration.gravity_scale) : 0.0F};
}

auto
GpuXpbdBackend::step_motion(const WorldSnapshot& pending,
                            float seconds) const -> float
{
    // The farthest a moving body's colliders get in the step (its speed and its turn at its radius, gravity's growth):
    // the margin the boxes and the speculative contacts grow by, so that what a step brings into contact is found. From
    // the kept motions (one pass over three floats a body; a body that does not move gives 0), in slot order: the same
    // float operations as from the records.
    const float gravity = length(pending.configuration.gravity) * seconds * seconds;
    const std::size_t body_count = std::min({m_body_radii.size(), pending.rigid_bodies.size(), m_bodies.size(), m_body_motions.size()});
    float farthest = 0.0F;
    for (std::size_t slot = 0; slot < body_count; ++slot)
    {
        const BodyMotion& motion = m_body_motions[slot];
        const float speed = motion.linear + motion.angular * m_body_radii[slot];
        farthest = std::max(farthest, speed * seconds + gravity * motion.gravity_scale);
    }
    if constexpr (gfx::DEBUG_BUILD)
    {
        // Each body's motion kept: the records give the same.
        const float recorded = recorded_body_motion(pending, seconds);
        if (std::bit_cast<std::uint32_t>(recorded) != std::bit_cast<std::uint32_t>(farthest))
        {
            throw PhysicsError({.backend = identity(),
                                .operation = "PhysicsWorld::step",
                                .problem = std::format("the bodies' kept motions give a farthest motion of {} m, their records {} m", farthest, recorded),
                                .suggestion = "a change of a body's velocity, kind or sleep did not keep its motion (GpuXpbdBackend::keep_motion())"});
        }
    }

    // And the particles: their speed (one square root, of the largest square) and gravity's growth.
    for (const SoftBodyRecord& record : pending.soft_bodies)
    {
        if (!record.handle)
        {
            continue;
        }
        float fastest_squared = 0.0F;
        for (const Vector3 velocity : record.velocities)
        {
            fastest_squared = std::max(fastest_squared, length_squared(without_negligible(velocity)));
        }
        farthest = std::max(farthest, std::sqrt(fastest_squared) * seconds + gravity * std::abs(record.configuration.gravity_scale));
    }
    return farthest;
}

auto
GpuXpbdBackend::recorded_body_motion(const WorldSnapshot& pending,
                                     float seconds) const noexcept -> float
{
    // The bodies on the scheduler's threads: each range's farthest, then the largest of them (non-negative floats order as
    // their bits do: the result does not depend on the ranges).
    const float gravity = length(pending.configuration.gravity) * seconds * seconds;
    const std::size_t body_count = std::min({m_body_radii.size(), pending.rigid_bodies.size(), m_bodies.size()});
    std::atomic<std::uint32_t> farthest_bits{0};
    const auto bodies = [&](std::uint32_t begin, std::uint32_t end) {
        float farthest_here = 0.0F;
        for (std::uint32_t slot = begin; slot < end; ++slot)
        {
            const RigidBodyRecord& record = pending.rigid_bodies[slot];
            const bool moves =
                record.handle && (record.configuration.kind == BodyKind::KINEMATIC || (record.configuration.kind == BodyKind::DYNAMIC && record.state.awake));
            if (!moves)
            {
                continue;
            }
            const BodyEntry& entry = m_bodies[slot];
            const float speed = length(without_negligible(entry.linear_velocity)) + length(without_negligible(entry.angular_velocity)) * m_body_radii[slot];
            const float scale = record.configuration.kind == BodyKind::DYNAMIC ? std::abs(record.configuration.gravity_scale) : 0.0F;
            farthest_here = std::max(farthest_here, speed * seconds + gravity * scale);
        }
        const std::uint32_t bits = std::bit_cast<std::uint32_t>(farthest_here);
        std::uint32_t known = farthest_bits.load(std::memory_order_relaxed);
        while (bits > known && !farthest_bits.compare_exchange_weak(known, bits, std::memory_order_relaxed))
        {
        }
    };
    for_each_range(m_scheduler, body_count, FRAMEWORK_PARALLEL_RANGE, bodies);
    return std::bit_cast<float>(farthest_bits.load(std::memory_order_relaxed));
}

void
GpuXpbdBackend::simulate(float seconds,
                         WorldSnapshot& pending)
{
    // The patches were made by apply() (the framework times it as the EDITS phase).
    using Clock = std::chrono::steady_clock;
    const Clock::time_point start = Clock::now();
    if constexpr (profiler::PROFILER_ENABLED)
    {
        // The current profiler (if any) collects the step's GPU scopes.
        profiler::attach_to_current_profiler(m_gpu_timer);
    }
    const auto body_count = static_cast<std::uint32_t>(pending.rigid_bodies.size());
    const bool soft_bodies = std::ranges::any_of(pending.soft_bodies, [](const SoftBodyRecord& record) { return record.handle.is_valid(); });
    const std::uint32_t substeps = std::max(pending.configuration.solver.sub_steps, 1U);
    std::erase_if(m_waters, [this](const std::shared_ptr<GpuWater>& water) {
        // (Bodies asleep in a water that goes have nothing to float on: they wake.)
        const bool released = water->released();
        m_water_wakes.append_range(released ? water->coupled_bodies() : std::vector<std::uint32_t>{});
        return released;
    });
    if (body_count == 0 && !soft_bodies && m_particle_count == 0)
    {
        // Nothing touches (the list is the backend's to replace: replaces_contacts()).
        m_body_count = 0;
        pending.contacts.clear();
        if (!m_waters.empty())
        {
            begin_waters(pending, seconds, substeps);
            step_water_alone(substeps, pending);
        }
        return;
    }

    // RESTING_STEPS: a world at rest — nothing moved in the last step, no edit since, no particle, no trigger — steps
    // without the GPU: every body stays asleep, every pair is carried over, no event (what a step on the GPU would give).
    const bool woken = wake_in_water(pending);
    const bool edited = std::exchange(m_edited, false) || woken;
    if (has_all(m_capabilities.optimizations, GpuOptimization::RESTING_STEPS) && m_rested && !edited && !m_layouts_dirty && m_body_count == body_count && m_feed.capacity == 0 &&
        m_particle_count == 0 && !soft_bodies && m_waters.empty() && std::ranges::none_of(m_triggers, [](const TriggerEntry& trigger) { return trigger.handle.is_valid(); }))
    {
        PROFILE_SCOPE("GPU XPBD: a resting step");
        if (m_batch.capacity > 0)
        {
            // The query batch still answers (its requests move with the characters).
            m_command_pool->reset();
            {
                ComputeRecorder recorder{*m_command_buffer};
                record_batch(recorder);
            }
            run_commands();
            m_query_tree_current = true;
        }
        pending.statistics.pairs = 0;
        pending.statistics.contacts = pending.configuration.report_contacts ? read_contacts(pending, 0) : 0;
        if (!pending.configuration.report_contacts)
        {
            pending.contacts.clear();
        }
        pending.statistics.phase_seconds[phase(StepPhase::SOLVER)] = seconds_between(start, Clock::now());
        return;
    }

    // Graphics failures (a lost device, memory exhausted when a buffer grows) become a PhysicsError naming the stage,
    // the graphics error nested.
    std::string_view stage = "recording the step";
    try
    {
        // The layouts, unless no edit or step changed what they hold since the last (INCREMENTAL_LAYOUTS).
        if (m_layouts_dirty)
        {
            {
                PROFILE_SCOPE("GPU XPBD: update the soft bodies");
                update_soft_bodies(pending);
            }
            {
                PROFILE_SCOPE("GPU XPBD: update the colliders");
                update_colliders(pending);
            }
            {
                PROFILE_SCOPE("GPU XPBD: update the joints");
                update_joints(pending);
            }
            m_layouts_dirty = false;
        }
        m_substep_seconds = seconds / static_cast<float>(substeps);
        stage = "planning the water's tiles";
        begin_waters(pending, seconds, substeps);

        // The step, replayed from its start while a buffer or the recorded passes overflowed (each time with room for
        // what was counted), or while a water got too fast for its updates (with more of them).
        GpuSolverCounts counts{};
        std::uint32_t overflows = 0;
        for (std::uint32_t attempt = 0;; ++attempt)
        {
            stage = "recording the step";
            {
                PROFILE_SCOPE("GPU XPBD: record the step");
                record_step(body_count, pending, seconds, attempt > 0);
            }
            PROFILE_COUNTER("GPU XPBD: dispatches", m_step_statistics.dispatches);
            PROFILE_COUNTER("GPU XPBD: barriers", m_step_statistics.barriers);
            PROFILE_COUNTER("GPU XPBD: transfers", m_step_statistics.transfers);
            stage = "running the step on the GPU";
            run_commands(m_step_commands);
            m_gpu_timer.finish_frame();
            counts = read_counts();
            const bool overflowed = m_solver.overflowed(counts);
            stage = "advancing the water";
            const bool water_accepted = accept_water();
            if (!overflowed && water_accepted)
            {
                break;
            }
            PROFILE_MARKER("GPU XPBD: replay");
            if (overflowed && overflows++ == GPU_XPBD_MAXIMUM_REPLAYS)
            {
                throw PhysicsError({.backend = identity(),
                                    .operation = "PhysicsWorld::step",
                                    .problem = std::format("the step still overflowed after {} replays ({} pairs, {} manifold slots, {} colors)",
                                                           GPU_XPBD_MAXIMUM_REPLAYS, counts.within_pairs + counts.between_pairs, counts.manifold_slots,
                                                           counts.colors),
                                    .suggestion = "the world's state is that of the last completed step"});
            }
        }
        const Clock::time_point solved = Clock::now();
        if (m_phases.enabled())
        {
            m_phases.read(pending.statistics.phase_seconds);
        }
        else
        {
            pending.statistics.phase_seconds[phase(StepPhase::SOLVER)] = seconds_between(start, solved);
        }
        const double gpu_events = m_phases.enabled() ? pending.statistics.phase_seconds[phase(StepPhase::EVENTS)] : 0.0;

        // The step's sizes, as the GPU counted them.
        PROFILE_COUNTER("GPU XPBD: bodies", body_count);
        PROFILE_COUNTER("GPU XPBD: particles", m_soft_bodies.particle_count());
        PROFILE_COUNTER("GPU XPBD: joints", m_solver.joint_count());
        PROFILE_COUNTER("GPU XPBD: tree pairs", counts.within_pairs + counts.between_pairs);
        PROFILE_COUNTER("GPU XPBD: candidate pairs", counts.candidates);
        PROFILE_COUNTER("GPU XPBD: manifold slots", counts.manifold_slots);
        PROFILE_COUNTER("GPU XPBD: contact constraints", counts.active_constraints);
        PROFILE_COUNTER("GPU XPBD: contact points", counts.contact_points);
        PROFILE_COUNTER("GPU XPBD: constraints", counts.constraints);
        PROFILE_COUNTER("GPU XPBD: colors", counts.colors);
        PROFILE_COUNTER("GPU XPBD: coloring rounds", counts.coloring_rounds);
        PROFILE_COUNTER("GPU XPBD: island rounds", counts.island_rounds);
        PROFILE_COUNTER("GPU XPBD: overflow constraints", counts.overflow_constraints);
        PROFILE_COUNTER("GPU XPBD: gather chunks", counts.gather_chunks);
        PROFILE_COUNTER("GPU XPBD: moving tree refit", m_solver.refitting() ? 1 : 0);
        PROFILE_COUNTER("GPU XPBD: touching contacts", counts.reported);
        PROFILE_COUNTER("GPU XPBD: touching points", counts.touching_points);
        PROFILE_COUNTER("GPU XPBD: trigger overlaps", counts.trigger_overlaps);
        PROFILE_COUNTER("GPU XPBD: substeps", substeps);

        // More touching contacts than the reports had room for: reported again (the step's contacts are still on the GPU).
        if (counts.reported > m_solver.report_capacity())
        {
            PROFILE_SCOPE("GPU XPBD: report the contacts again");
            stage = "reading the contacts back";
            m_command_pool->reset();
            {
                ComputeRecorder recorder{*m_command_buffer};
                m_solver.record_reports_again(recorder, counts.reported, m_retired);
                m_report_readback.reserve(m_device, std::uint64_t{m_solver.report_capacity()} * sizeof(GpuContactReport), m_retired);
                recorder.barrier({.memory_barriers = std::span{&COMPUTE_TO_TRANSFER, 1}});
                const std::array regions{BufferCopyRegion{.size = std::uint64_t{counts.reported} * sizeof(GpuContactReport)}};
                recorder.copy_buffer(m_solver.reports_buffer().handle(), m_report_readback.buffer().handle(), regions);
                recorder.barrier({.memory_barriers = std::span{&TRANSFER_TO_HOST, 1}});
            }
            run_commands();
        }
        else if (counts.reported > m_report_copied)
        {
            // COMPACT_READBACK: more reports than the step copied (the last step's count and a margin): the rest copied.
            PROFILE_SCOPE("GPU XPBD: read the reports again");
            stage = "reading the contacts back";
            m_command_pool->reset();
            {
                ComputeRecorder recorder{*m_command_buffer};
                const std::uint64_t first = std::uint64_t{m_report_copied} * sizeof(GpuContactReport);
                const std::array regions{BufferCopyRegion{.source_offset = first,
                                                          .destination_offset = first,
                                                          .size = std::uint64_t{counts.reported - m_report_copied} * sizeof(GpuContactReport)}};
                recorder.copy_buffer(m_solver.reports_buffer().handle(), m_report_readback.buffer().handle(), regions);
                recorder.barrier({.memory_barriers = std::span{&TRANSFER_TO_HOST, 1}});
            }
            run_commands();
        }
        if (m_compact_readback && body_count > 0)
        {
            // COMPACT_READBACK: more bodies listed than the step copied: the rest copied.
            std::uint32_t listed = 0;
            std::memcpy(&listed, m_readback.bytes().data(), sizeof(listed));
            listed = std::min(listed, body_count);
            if (listed > m_compact_capacity)
            {
                PROFILE_SCOPE("GPU XPBD: read the bodies again");
                stage = "reading the step back";
                m_command_pool->reset();
                {
                    ComputeRecorder recorder{*m_command_buffer};
                    const std::uint64_t first = std::uint64_t{m_compact_capacity} * COMPACT_READBACK_BODY;
                    const std::array regions{BufferCopyRegion{.source_offset = first,
                                                              .destination_offset = COMPACT_READBACK_HEADER + first,
                                                              .size = std::uint64_t{listed - m_compact_capacity} * COMPACT_READBACK_BODY}};
                    recorder.copy_buffer(m_readback_bodies.buffer().handle(), m_readback.buffer().handle(), regions);
                    recorder.barrier({.memory_barriers = std::span{&TRANSFER_TO_HOST, 1}});
                }
                run_commands();
            }
        }
        m_last_reported = counts.reported;
        stage = "reading the step back";
        {
            PROFILE_SCOPE("GPU XPBD: read the bodies back");
            read_back(pending);
        }
        if (m_compact_readback)
        {
            PROFILE_COUNTER("GPU XPBD: bodies listed", m_last_listed);
            PROFILE_COUNTER("GPU XPBD: bodies copied", m_compact_capacity);
        }
        std::uint32_t kept_points = 0;
        if (pending.configuration.report_contacts)
        {
            PROFILE_SCOPE("GPU XPBD: contacts and their events");
            kept_points = read_contacts(pending, counts.reported);
        }
        else
        {
            // No contacts reported: none read back, none kept (the list is the backend's to replace).
            pending.contacts.clear();
        }
        {
            PROFILE_SCOPE("GPU XPBD: trigger events");
            read_triggers(pending, counts.trigger_overlaps);
        }
        m_query_tree_current = m_solver.trigger_capacity() > 0 || m_batch.capacity > 0;
        m_solver.complete_step(counts);
        for (const std::shared_ptr<GpuWater>& water : m_waters)
        {
            water->complete_step();
        }
        m_lists_changed = false;
        pending.statistics.pairs = counts.candidates;
        pending.statistics.contacts = counts.touching_points + kept_points;
        m_retired.clear();
        (void)m_device.deleter().collect();
        pending.statistics.phase_seconds[phase(StepPhase::EVENTS)] = gpu_events + seconds_between(solved, Clock::now());
    }
    catch (const gfx::Error& error)
    {
        std::throw_with_nested(PhysicsError({.backend = identity(),
                                             .operation = "PhysicsWorld::step",
                                             .problem = std::format("the GPU failed while {}: {}", stage, error.what()),
                                             .suggestion = "the world's state is that of the last completed step; a lost device needs a new world"}));
    }
}

namespace
{

/// The least horizontal width of a convex shape turned by @p orientation.
[[nodiscard]] auto
least_width(const Shape& shape,
            Quaternion orientation) -> float
{
    const Quaternion back = conjugate(orientation);
    return std::visit(
        [back]<class Geometry>(const Geometry& geometry) -> float {
            if constexpr (ConvexShape<Geometry>)
            {
                const auto width = [&](float angle) {
                    const Vector3 axis = rotate(back, Vector3{std::cos(angle), 0.0F, std::sin(angle)});
                    return dot(geometry.support(axis) - geometry.support(-axis), axis) + 2.0F * geometry.margin();
                };

                // The narrowest of a few directions, then narrower ones around it (a long wall is thin in one only).
                constexpr std::uint32_t DIRECTIONS = 32;
                constexpr float APART = std::numbers::pi_v<float> / static_cast<float>(DIRECTIONS);
                float best = 0.0F;
                float least = std::numeric_limits<float>::infinity();
                for (std::uint32_t direction = 0; direction < DIRECTIONS; ++direction)
                {
                    const float angle = static_cast<float>(direction) * APART;
                    if (const float found = width(angle); found < least)
                    {
                        least = found;
                        best = angle;
                    }
                }
                float low = best - APART;
                float high = best + APART;
                for (int step = 0; step < 24; ++step)
                {
                    const float third = (high - low) / 3.0F;
                    (width(low + third) < width(high - third) ? high : low) = width(low + third) < width(high - third) ? high - third : low + third;
                }
                return std::min(least, width(0.5F * (low + high)));
            }
            else
            {
                return std::numeric_limits<float>::infinity();
            }
        },
        shape.geometry());
}

/// Lists the convex pieces of a collider (@p index: its shape's in the narrow phase's table). Meshes and height fields are
/// ground, not obstacles.
void
append_obstacles(const GpuNarrowPhase& narrow_phase,
                 const Shape& shape,
                 std::uint32_t index,
                 const Transform& pose,
                 bool kinematic,
                 LayerMask layers,
                 std::vector<WaterObstacle>& obstacles)
{
    if (const auto* compound = shape.get_if<CompoundShape>())
    {
        for (std::uint32_t child = 0; child < compound->children().size(); ++child)
        {
            const CompoundChild& piece = compound->children()[child];
            append_obstacles(narrow_phase, *piece.shape, narrow_phase.child_shape(index, child), pose * piece.pose, kinematic, layers, obstacles);
        }
        return;
    }
    if (!shape.is_convex())
    {
        return;
    }
    const Aabb box = shape.bounds(pose);
    obstacles.push_back({.pose = pose,
                         .shape = index,
                         .minimum = box.minimum,
                         .maximum = box.maximum,
                         .width = least_width(shape, pose.orientation),
                         .kinematic = kinematic,
                         .layers = layers});
}

/// Lists the convex pieces of a dynamic body's collider, posed by @p pose about the body's center of mass.
void
append_pieces(const GpuNarrowPhase& narrow_phase,
              const Shape& shape,
              std::uint32_t index,
              const Transform& pose,
              LayerMask layers,
              std::vector<WaterPiece>& pieces)
{
    if (const auto* compound = shape.get_if<CompoundShape>())
    {
        for (std::uint32_t child = 0; child < compound->children().size(); ++child)
        {
            const CompoundChild& piece = compound->children()[child];
            append_pieces(narrow_phase, *piece.shape, narrow_phase.child_shape(index, child), pose * piece.pose, layers, pieces);
        }
        return;
    }
    if (shape.is_convex())
    {
        const Obb box = Obb::from_aabb(shape.bounds(), pose);
        Aabb bounds = Aabb::empty();
        for (std::size_t corner = 0; corner < 8; ++corner)
        {
            bounds = bounds.merged(box.corner(corner));
        }
        pieces.push_back({.pose = pose, .shape = index, .kind = shape.kind(), .volume = shape.mass_properties(1.0F).mass, .reach = reach(shape), .bounds = bounds, .layers = layers});
    }
}

} // namespace

void
GpuXpbdBackend::update_water_bodies(const WorldSnapshot& pending)
{
    if (m_water_pieces_dirty)
    {
        PROFILE_SCOPE("GPU XPBD: water: list the bodies' pieces");
        // The pieces, body by body.
        std::vector<std::pair<std::uint32_t, WaterPiece>> found;
        std::vector<WaterPiece> pieces;
        const std::size_t collider_count = std::min(m_colliders.size(), pending.colliders.size());
        for (std::size_t collider = 0; collider < collider_count; ++collider)
        {
            const ColliderRecord& record = pending.colliders[collider];
            const RigidBodyRecord* body = record.handle ? find(pending, record.body) : nullptr;
            if (body == nullptr || body->configuration.kind != BodyKind::DYNAMIC || slot(record.body) >= m_bodies.size())
            {
                continue;
            }
            const Transform& pose = record.configuration.pose;
            pieces.clear();
            append_pieces(m_solver.narrow_phase(), *record.configuration.shape, m_colliders[collider].shape,
                          {.position = pose.position - effective_mass(*body).center_of_mass, .orientation = pose.orientation}, record.configuration.filter.category, pieces);
            for (const WaterPiece& piece : pieces)
            {
                found.emplace_back(slot(record.body), piece);
            }
        }
        std::ranges::stable_sort(found, {}, &std::pair<std::uint32_t, WaterPiece>::first);
        m_water_bodies.clear();
        m_water_pieces.clear();
        for (const auto& [body_slot, piece] : found)
        {
            if (m_water_bodies.empty() || m_water_bodies.back().slot != body_slot)
            {
                // (The middle one of its principal moments: that of a long body's swing, not of its roll.)
                const RigidBodyRecord& record = pending.rigid_bodies[body_slot];
                const MassProperties mass = effective_mass(record);
                const Vector3 moments = principal_axes(mass.inertia).moments;
                const float middle = std::max(std::min(moments.x, moments.y), std::min(std::max(moments.x, moments.y), moments.z));
                m_water_bodies.push_back({.body = record.handle,
                                          .slot = body_slot,
                                          .first_piece = static_cast<std::uint32_t>(m_water_pieces.size()),
                                          .inverse_mass = mass.mass > 0.0F ? 1.0F / mass.mass : 0.0F,
                                          .inverse_inertia = middle > 0.0F ? 1.0F / middle : 0.0F});
            }
            m_water_pieces.push_back(piece);
            ++m_water_bodies.back().piece_count;
        }
        m_water_pieces_dirty = false;
    }
    for (WaterBody& body : m_water_bodies)
    {
        const BodyEntry& entry = m_bodies[body.slot];
        body.awake = pending.rigid_bodies[body.slot].state.awake;
        body.center = entry.center;
        body.orientation = entry.orientation;
        body.linear_velocity = entry.linear_velocity;
        body.angular_velocity = entry.angular_velocity;
    }
}

auto
GpuXpbdBackend::wake_in_water(WorldSnapshot& pending) -> bool
{
    bool woken = false;
    std::ranges::sort(m_water_wakes);
    const auto [last, end] = std::ranges::unique(m_water_wakes);
    m_water_wakes.erase(last, end);
    for (const std::uint32_t body_slot : m_water_wakes)
    {
        if (body_slot >= pending.rigid_bodies.size() || body_slot >= m_bodies.size())
        {
            continue;
        }
        RigidBodyRecord& record = pending.rigid_bodies[body_slot];
        if (!record.handle || record.configuration.kind != BodyKind::DYNAMIC || record.state.awake)
        {
            continue;
        }
        m_bodies[body_slot].woken = true;
        const GpuBodyPatch patch = make_patch(body_slot, &record, pending);
        keep_motion(body_slot, &record);
        if (const auto known = std::ranges::find(m_body_patches, body_slot, &GpuBodyPatch::slot); known != m_body_patches.end())
        {
            *known = patch;
        }
        else
        {
            m_body_patches.push_back(patch);
        }
        woken = true;
    }
    m_water_wakes.clear();
    return woken;
}

void
GpuXpbdBackend::update_water_obstacles(const WorldSnapshot& pending)
{
    const std::size_t collider_count = std::min(m_colliders.size(), pending.colliders.size());
    const auto append = [&](BodyKind kind) {
        for (std::size_t collider = 0; collider < collider_count; ++collider)
        {
            const ColliderRecord& record = pending.colliders[collider];
            const RigidBodyRecord* body = record.handle ? find(pending, record.body) : nullptr;
            if (body == nullptr || body->configuration.kind != kind || slot(record.body) >= m_bodies.size())
            {
                continue;
            }
            // (A static or kinematic body's center is its origin.)
            const BodyEntry& entry = m_bodies[slot(record.body)];
            append_obstacles(m_solver.narrow_phase(), *record.configuration.shape, m_colliders[collider].shape,
                             Transform{.position = entry.center, .orientation = entry.orientation} * record.configuration.pose, kind == BodyKind::KINEMATIC,
                             record.configuration.filter.category, m_water_obstacles);
        }
    };
    if (m_water_obstacles_dirty)
    {
        PROFILE_SCOPE("GPU XPBD: water: list the static obstacles");
        m_water_obstacles.clear();
        append(BodyKind::STATIC);
        m_static_water_obstacles = m_water_obstacles.size();
        m_water_obstacles_dirty = false;
    }
    m_water_obstacles.resize(m_static_water_obstacles);
    append(BodyKind::KINEMATIC);
}

void
GpuXpbdBackend::begin_waters(WorldSnapshot& pending,
                             float seconds,
                             std::uint32_t substeps)
{
    if (m_waters.empty())
    {
        return;
    }
    PROFILE_SCOPE("GPU XPBD: begin the water");
    const float gravity = -pending.configuration.gravity.y;
    const std::size_t body_count = std::min({m_body_radii.size(), pending.rigid_bodies.size(), m_bodies.size()});
    update_water_bodies(pending);
    update_water_obstacles(pending);
    m_parameters.reserve(m_device, sizeof(GpuStepParameters), m_retired); // (The waters name it.)
    for (const std::shared_ptr<GpuWater>& water : m_waters)
    {
        // The boxes of the bodies that may move, over the way they go: a falling one's, as it falls.
        const float ahead = water->description().look_ahead;
        PROFILE_SCOPE("GPU XPBD: water: the bodies' ways");
        std::vector<WaterTrigger> triggers;
        for (std::size_t slot = 0; slot < body_count; ++slot)
        {
            const RigidBodyRecord& record = pending.rigid_bodies[slot];
            if (!record.handle || record.configuration.kind == BodyKind::STATIC || m_body_radii[slot] <= 0.0F)
            {
                continue;
            }
            const BodyEntry& entry = m_bodies[slot];
            const bool falls = record.configuration.kind == BodyKind::DYNAMIC && record.state.awake;
            const float fall = falls ? 0.5F * gravity * record.configuration.gravity_scale * ahead * ahead : 0.0F;
            const Vector3 goes_to = entry.center + entry.linear_velocity * ahead - Vector3{0.0F, fall, 0.0F};
            const Vector3 radius{m_body_radii[slot], m_body_radii[slot], m_body_radii[slot]};
            triggers.push_back({.minimum = component_minimum(entry.center, goes_to) - radius,
                                .maximum = component_maximum(entry.center, goes_to) + radius,
                                .plunges = std::abs(entry.linear_velocity.y) > WATER_PLUNGE_SPEED});
        }
        water->begin_step(seconds / static_cast<float>(substeps), substeps, gravity,
                          {.triggers = triggers,
                           .obstacles = m_water_obstacles,
                           .bodies = m_water_bodies,
                           .pieces = m_water_pieces,
                           .shape_tables = m_solver.narrow_phase().table_index(),
                           .step_parameters = m_parameters.index(),
                           .several_waters = m_waters.size() > 1});
        m_water_wakes.append_range(water->wakes());
    }
    (void)wake_in_water(pending);
}

auto
GpuXpbdBackend::accept_water() -> bool
{
    // Every water's figures are read (each may need more updates).
    bool accepted = true;
    for (const std::shared_ptr<GpuWater>& water : m_waters)
    {
        accepted = water->accept_step() && accepted;
    }
    return accepted;
}

void
GpuXpbdBackend::step_water_alone(std::uint32_t substeps,
                                 WorldSnapshot& pending)
{
    PROFILE_SCOPE("GPU XPBD: step the water alone");
    const auto start = std::chrono::steady_clock::now();
    std::string_view stage = "recording the water's step";
    try
    {
        for (bool replay = false;; replay = true)
        {
            stage = "recording the water's step";
            m_command_pool->reset();
            {
                ComputeRecorder recorder{*m_command_buffer};
                m_gpu_timer.begin_frame(recorder);
                m_phases.mark(recorder, StepPhase::WATER);
                for (const std::shared_ptr<GpuWater>& water : m_waters)
                {
                    water->record_begin(recorder, replay, m_retired);
                    for (std::uint32_t substep = 0; substep < substeps; ++substep)
                    {
                        water->record_substep(recorder, substep == 0);
                    }
                    water->record_end(recorder, m_retired);
                }
                m_phases.end(recorder);
            }
            stage = "running the water's step on the GPU";
            run_commands();
            m_gpu_timer.finish_frame();
            stage = "advancing the water";
            if (accept_water())
            {
                break;
            }
            PROFILE_MARKER("GPU XPBD: replay");
        }
        for (const std::shared_ptr<GpuWater>& water : m_waters)
        {
            water->complete_step();
        }
        if (m_phases.enabled())
        {
            m_phases.read(pending.statistics.phase_seconds);
        }
        else
        {
            pending.statistics.phase_seconds[phase(StepPhase::WATER)] = seconds_between(start, std::chrono::steady_clock::now());
        }
        m_retired.clear();
        (void)m_device.deleter().collect();
    }
    catch (const gfx::Error& error)
    {
        std::throw_with_nested(PhysicsError({.backend = identity(),
                                             .operation = "PhysicsWorld::step",
                                             .problem = std::format("the GPU failed while {}: {}", stage, error.what()),
                                             .suggestion = "the world's state is that of the last completed step; a lost device needs a new world"}));
    }
}

void
GpuXpbdBackend::run_between_steps(const std::function<void(ComputeRecorder&)>& record)
{
    const std::scoped_lock lock{m_query_mutex};
    m_query_pool->reset();
    {
        ComputeRecorder recorder{*m_query_commands};
        record(recorder);
    }
    run_commands(m_query_commands.get());
}

auto
GpuXpbdBackend::create_water(const WaterDescription& description) -> std::unique_ptr<Water>
{
    PipelineLibraryScope library{m_pipeline_library.get()};
    auto water = std::make_shared<GpuWater>(m_device, m_capabilities, description,
                                            [this](const std::function<void(ComputeRecorder&)>& record) { run_between_steps(record); });
    library.end();
    if (m_pipeline_library != nullptr)
    {
        m_pipeline_library->save();
    }
    water->set_timer(&m_gpu_timer);
    m_waters.push_back(water);
    return std::make_unique<Water>(std::move(water));
}

void
GpuXpbdBackend::record_step(std::uint32_t body_count,
                            const WorldSnapshot& pending,
                            float seconds,
                            bool replay)
{
    // Host buffers large enough (before recording: their bindless indices go into the parameters).
    PROFILE_NAMED_SCOPE(uploads_scope, "GPU XPBD: record the uploads");
    const auto patch_count = static_cast<std::uint32_t>(m_body_patches.size());
    m_parameters.reserve(m_device, sizeof(GpuStepParameters), m_retired);
    m_patches.reserve(m_device, std::max<std::size_t>(patch_count, 1) * sizeof(GpuBodyPatch), m_retired);
    const std::uint32_t joint_count = m_solver.joint_count();
    const std::uint32_t particle_count = m_soft_bodies.particle_count();
    // COMPACT_READBACK only where it pays: a large world of which the last step changed at most half (listing the bodies
    // costs passes over all of them; reading every body back costs none).
    m_compact_readback = has_all(m_capabilities.optimizations, GpuOptimization::COMPACT_READBACK) && body_count >= GPU_XPBD_COMPACT_READBACK_BODIES &&
                         2 * (std::uint64_t{m_last_listed} + patch_count) <= body_count;
    const std::uint64_t body_bytes = m_compact_readback ? COMPACT_READBACK_HEADER + std::uint64_t{body_count} * COMPACT_READBACK_BODY
                                                        : std::uint64_t{body_count} * (sizeof(GpuBodyReadback) + sizeof(std::uint32_t));
    m_readback.reserve(m_device, body_bytes + sizeof(GpuSolverCounts) + (std::uint64_t{joint_count} + particle_count) * 2 * sizeof(GpuVector), m_retired);
    m_report_readback.reserve(m_device, std::uint64_t{m_solver.report_capacity()} * sizeof(GpuContactReport), m_retired);

    // PARTIAL_SUBMISSIONS: the commands in parts, each submitted once it holds GPU_XPBD_PART_DISPATCHES dispatches and a
    // stage ends (the GPU runs it while the next is recorded); the last one is submitted by run_commands(). One recorder
    // at a time, the reference below naming each part's (the same storage: transparently replaced).
    m_command_pool->reset();
    std::optional<ComputeRecorder> part{std::in_place, *m_command_buffer};
    ComputeRecorder& recorder = *part;
    CommandBuffer* part_commands = m_command_buffer.get();
    std::size_t parts = 0;
    m_step_statistics = {};
    const bool partial = has_all(m_capabilities.optimizations, GpuOptimization::PARTIAL_SUBMISSIONS);
    const auto end_part = [&](std::uint32_t minimum_dispatches) {
        if (!partial || part_commands->statistics().dispatches < minimum_dispatches)
        {
            return;
        }
        m_step_statistics += part_commands->statistics();
        part.reset();
        submit_part(*part_commands);
        if (parts == m_part_command_buffers.size())
        {
            m_part_command_buffers.push_back(m_command_pool->allocate(CommandBufferLevel::PRIMARY, std::format("GPU physics step, part {}", parts + 2)));
        }
        part_commands = m_part_command_buffers[parts++].get();
        part.emplace(*part_commands);
    };
    m_gpu_timer.begin_frame(recorder);

    // The arrays hold every slot (grown ones keep the slots the GPU had); the contacts' arrays and uploads.
    {
        PROFILE_GPU_SCOPE("uploads", recorder, m_passes);
        const std::uint32_t kept = m_body_count;
        for (GpuArray* array : {&m_centers, &m_orientations, &m_linear_velocities, &m_angular_velocities, &m_inverse_inertias, &m_inertias, &m_forces,
                                &m_torques, &m_displacements, &m_rotations, &m_flags, &m_previous_linear, &m_previous_angular, &m_sleep_timers})
        {
            (void)array->reserve(m_device, recorder, body_count, kept, m_retired);
        }
        if (!m_waters.empty())
        {
            (void)m_water_forces.reserve(m_device, recorder, std::max(body_count, 1U), 0, m_retired);
            (void)m_water_torques.reserve(m_device, recorder, std::max(body_count, 1U), 0, m_retired);
        }
        for (GpuArray& backup : m_backups)
        {
            (void)backup.reserve(m_device, recorder, body_count, kept, m_retired);
        }
        if (m_compact_readback)
        {
            for (GpuArray* array : {&m_readback_listed, &m_readback_positions, &m_readback_bodies})
            {
                (void)array->reserve(m_device, recorder, std::max(body_count, 1U), 0, m_retired);
            }
            (void)m_readback_count.reserve(m_device, recorder, 1, 0, m_retired);
        }
        m_body_count = body_count;
        m_solver.record_uploads(recorder, body_count, body_count + particle_count, m_retired);
        m_soft_bodies.record_uploads(recorder, m_retired);
    }

    // The parameters and the patches; this step's forces start from zero (the patches give some).
    const GpuStepParameters parameters{
        .gravity = vector(pending.configuration.gravity, m_substep_seconds),
        .body_count = body_count,
        .patch_count = patch_count,
        .substeps = std::max(pending.configuration.solver.sub_steps, 1U),
        .particle_count = particle_count,
        .body_centers = m_centers.index(),
        .body_orientations = m_orientations.index(),
        .body_linear_velocities = m_linear_velocities.index(),
        .body_angular_velocities = m_angular_velocities.index(),
        .body_inverse_inertias = m_inverse_inertias.index(),
        .body_inertias = m_inertias.index(),
        .body_forces = m_forces.index(),
        .body_torques = m_torques.index(),
        .body_displacements = m_displacements.index(),
        .body_rotations = m_rotations.index(),
        .body_flags = m_flags.index(),
        .body_patches = m_patches.index(),
        .body_previous_linear = m_previous_linear.index(),
        .body_previous_angular = m_previous_angular.index(),
        .sleep_timers = m_sleep_timers.index(),
        .particle_positions = m_soft_bodies.positions().index(),
        .particle_velocities = m_soft_bodies.velocities().index(),
        .particle_displacements = m_soft_bodies.displacements().index(),
        .particle_previous_velocities = m_soft_bodies.previous_velocities().index(),
        .particles = m_soft_bodies.particles().index(),
        .soft_bodies = m_soft_bodies.soft_bodies().index(),
        .water_forces = m_waters.empty() ? INVALID_BINDLESS_INDEX : m_water_forces.index(),
        .water_torques = m_waters.empty() ? INVALID_BINDLESS_INDEX : m_water_torques.index(),
    };
    std::memcpy(m_parameters.bytes().data(), &parameters, sizeof(parameters));
    m_parameters.buffer().flush_mapped_range();
    const std::uint64_t vectors = std::uint64_t{body_count} * sizeof(GpuVector);
    const std::uint64_t words = std::uint64_t{body_count} * sizeof(std::uint32_t);
    if (!replay)
    {
        if (patch_count > 0)
        {
            std::memcpy(m_patches.bytes().data(), m_body_patches.data(), m_body_patches.size() * sizeof(GpuBodyPatch));
            m_patches.buffer().flush_mapped_range();
        }
        if (body_count > 0)
        {
            recorder.fill_buffer(m_forces.buffer().handle(), 0, vectors, 0);
            recorder.fill_buffer(m_torques.buffer().handle(), 0, vectors, 0);
        }
    }
    const auto clear_water_forces = [&] {
        recorder.fill_buffer(m_water_forces.buffer().handle(), 0, vectors, 0);
        recorder.fill_buffer(m_water_torques.buffer().handle(), 0, vectors, 0);
    };
    if (!m_waters.empty() && body_count > 0)
    {
        // (The bodies in no water feel none; those in one: what its last substep wrote.)
        clear_water_forces();
    }
    const std::uint32_t parameters_index = m_parameters.index();
    const auto pass = [&recorder, parameters_index](ComputePipelineHandle pipeline, std::uint32_t count) {
        recorder.bind_pipeline(pipeline);
        recorder.push_constants(parameters_index);
        recorder.dispatch(workgroups(count));
        recorder.barrier({.memory_barriers = std::span{&COMPUTE_TO_COMPUTE, 1}});
    };

    // The step's start: patched and backed up, or (replaying) restored.
    const std::array<const GpuArray*, 6> state_arrays{&m_centers, &m_orientations, &m_linear_velocities, &m_angular_velocities, &m_flags, &m_sleep_timers};
    const auto copy_state = [&](bool restore) {
        m_soft_bodies.record_backup(recorder, restore);
        for (std::size_t array = 0; array < state_arrays.size() && body_count > 0; ++array)
        {
            const Buffer& live = state_arrays[array]->buffer();
            const Buffer& backup = m_backups[array].buffer();
            const std::array regions{BufferCopyRegion{.size = std::uint64_t{body_count} * state_arrays[array]->element_size()}};
            recorder.copy_buffer(restore ? backup.handle() : live.handle(), restore ? live.handle() : backup.handle(), regions);
        }
    };
    recorder.barrier({.memory_barriers = std::span{&BEFORE_PASSES, 1}});
    m_phases.mark(recorder, StepPhase::SOLVER);
    if (!replay)
    {
        if (patch_count > 0)
        {
            PROFILE_GPU_SCOPE("patch_bodies", recorder, m_passes);
            pass(m_pipelines.patch_bodies(), patch_count);
        }
        if (m_feed.capacity > 0 && body_count > 0)
        {
            // The body feed's targets, forces and torques (before the backup: a replay starts from them too).
            PROFILE_GPU_SCOPE("body_feed", recorder, m_passes);
            record_feed(recorder, 0, seconds);
        }
        recorder.barrier({.memory_barriers = std::span{&COMPUTE_TO_TRANSFER, 1}});
        PROFILE_GPU_SCOPE("state backup", recorder, m_passes);
        copy_state(false);
    }
    else
    {
        PROFILE_GPU_SCOPE("state restore", recorder, m_passes);
        copy_state(true);
    }
    recorder.barrier({.memory_barriers = std::span{&BEFORE_PASSES, 1}});
    uploads_scope.end();

    // The contacts, then the substeps: prediction, the position iterations, the velocity update, the velocity
    // iterations; then sleep.
    PROFILE_NAMED_SCOPE(detection_scope, "GPU XPBD: record the detection");
    const SolverDescription& solver = pending.configuration.solver;
    PROFILE_NAMED_SCOPE(motion_scope, "GPU XPBD: the step's farthest motion");
    const float motion = step_motion(pending, seconds);
    motion_scope.end();
    // The uploads and the broad phase go to the GPU as soon as they are recorded (at least GPU_XPBD_FIRST_PART_DISPATCHES:
    // the GPU starts while the narrow phase and the constraints are recorded); each later part once it holds
    // GPU_XPBD_PART_DISPATCHES.
    const auto first_part = [](const void* context) { (*static_cast<const decltype(end_part)*>(context))(GPU_XPBD_FIRST_PART_DISPATCHES); };
    const ContactStep step{.step_parameters = parameters_index,
                           .body_count = body_count,
                           .node_count = body_count + particle_count,
                           .step_seconds = seconds,
                           .speculative_distance = pending.configuration.collision.speculative_distance + motion,
                           .solver = solver,
                           .sleep = pending.configuration.sleep,
                           .collision = pending.configuration.collision,
                           .lists_changed = m_lists_changed,
                           .timer = &m_phases,
                           .after_broad_phase = {.end_part = first_part, .context = &end_part}};
    m_solver.record_detection(recorder, step);
    detection_scope.end();
    end_part(GPU_XPBD_PART_DISPATCHES);
    PROFILE_NAMED_SCOPE(substeps_scope, "GPU XPBD: record the substeps");
    const std::uint32_t position_iterations = std::max(solver.position_iterations, 1U);
    const std::uint32_t iterations = std::max(position_iterations, m_soft_bodies.iterations());
    for (std::uint32_t substep = 0; substep < parameters.substeps; ++substep)
    {
        // The water moves first, over the bodies as the last substep left them.
        if (!m_waters.empty())
        {
            // Each begins with what it and the bodies do to each other (several: their forces on a body are added).
            m_phases.mark(recorder, StepPhase::WATER);
            if (m_waters.size() > 1 && substep > 0 && body_count > 0)
            {
                recorder.barrier({.memory_barriers = std::span{&COMPUTE_TO_TRANSFER, 1}});
                clear_water_forces();
                recorder.barrier({.memory_barriers = std::span{&BEFORE_PASSES, 1}});
            }
            for (const std::shared_ptr<GpuWater>& water : m_waters)
            {
                if (substep == 0)
                {
                    water->record_begin(recorder, replay, m_retired);
                }
                water->record_substep(recorder, substep == 0);
            }
            m_phases.mark(recorder, StepPhase::SOLVER);
        }

        // The bodies' prediction, then the particles' (they may follow a body); each iteration the soft constraints, then
        // the joints and contacts (soft bodies may ask for more iterations than the world's, rigid ones fewer). The soft
        // bodies' passes timed apart.
        const bool particles = particle_count > 0;
        const auto soft = [&](bool begins) {
            if (particles)
            {
                m_phases.mark(recorder, begins ? StepPhase::SOFT_BODIES : StepPhase::SOLVER);
            }
        };
        {
            PROFILE_GPU_SCOPE("xpbd_integrate", recorder, m_passes);
            pass(m_pipelines.integrate(), body_count);
        }
        soft(true);
        m_soft_bodies.record_integrate(recorder, parameters_index);
        for (std::uint32_t iteration = 0; iteration < iterations; ++iteration)
        {
            soft(true);
            m_soft_bodies.record_iteration(recorder, parameters_index, iteration);
            soft(false);
            if (iteration == 0)
            {
                // The contacts' warm start before their first projection.
                m_solver.record_warm_start(recorder);
            }
            if (iteration < position_iterations)
            {
                m_solver.record_positions(recorder, iteration == 0, substep);
            }
        }
        if (particles && has_all(m_capabilities.optimizations, GpuOptimization::KERNEL_FUSION))
        {
            // KERNEL_FUSION: the bodies' and the particles' velocity updates, independent, in one dispatch.
            PROFILE_GPU_SCOPE("velocity_update_fused", recorder, m_passes);
            pass(m_pipelines.update_velocities_fused(), body_count + particle_count);
        }
        else
        {
            {
                PROFILE_GPU_SCOPE("xpbd_velocity_update", recorder, m_passes);
                pass(m_pipelines.update_velocities(), body_count);
            }
            soft(true);
            m_soft_bodies.record_velocity_update(recorder, parameters_index);
            soft(false);
        }
        for (std::uint32_t iteration = 0; iteration < std::max(solver.velocity_iterations, 1U); ++iteration)
        {
            m_solver.record_velocities(recorder, iteration == 0);
        }
        end_part(GPU_XPBD_PART_DISPATCHES);
    }
    substeps_scope.end();
    PROFILE_SCOPE("GPU XPBD: record the events and readback");
    if (!m_waters.empty())
    {
        m_phases.mark(recorder, StepPhase::WATER);
        for (const std::shared_ptr<GpuWater>& water : m_waters)
        {
            water->record_end(recorder, m_retired);
        }
        m_phases.mark(recorder, StepPhase::SOLVER);
    }
    m_solver.record_joint_forces(recorder);
    m_solver.record_sleep(recorder);
    m_phases.mark(recorder, StepPhase::EVENTS);
    m_solver.record_reports(recorder, pending.configuration.report_contacts);
    m_solver.record_triggers(recorder);
    record_batch(recorder);
    if (body_count > 0)
    {
        record_feed(recorder, 1, seconds);
    }

    // COMPACT_READBACK: the bodies whose state may have changed (awake or kinematic now, woken, fallen asleep, patched),
    // listed in slot order and gathered; the step copies the last step's count and a margin of them, the reports the last
    // step wrote and a margin (what more there is, copied after the step).
    if (m_compact_readback)
    {
        m_compact_capacity = std::min(body_count, m_last_listed + m_last_listed / 4 + patch_count + 256);
        m_report_copied = std::min(m_solver.report_capacity(), m_last_reported + m_last_reported / 4 + 256);
        if (body_count > 0)
        {
            PROFILE_GPU_SCOPE("readback list", recorder, m_passes);
            const ReadbackPush listing{.parameters = parameters_index,
                                       .mode = 0,
                                       .start_flags = m_backups[4].index(),
                                       .listed = m_readback_listed.index(),
                                       .positions = m_readback_positions.index(),
                                       .count = m_readback_count.index(),
                                       .bodies = m_readback_bodies.index()};
            const auto readback_pass = [&](std::uint32_t mode, std::uint32_t count) {
                ReadbackPush push = listing;
                push.mode = mode;
                recorder.bind_pipeline(m_pipelines.readback_compact());
                recorder.push_constants(push);
                recorder.dispatch(workgroups(count));
                recorder.barrier({.memory_barriers = std::span{&COMPUTE_TO_COMPUTE, 1}});
            };
            readback_pass(0, body_count);
            if (patch_count > 0)
            {
                readback_pass(1, patch_count);
            }
            m_solver.primitives().compact(recorder, span_of(m_readback_listed.buffer()), {}, span_of(m_readback_positions.buffer()), span_of(m_readback_count.buffer()),
                                          {.maximum = body_count});
            readback_pass(2, body_count);
        }
    }
    else
    {
        m_compact_capacity = body_count;
        m_report_copied = m_solver.report_capacity();
    }
    if (!pending.configuration.report_contacts)
    {
        m_report_copied = 0; // no reports written, none copied
    }

    // The results into the readback buffer: the bodies (their arrays and flags, or the listed ones), the solver's counts,
    // the joints' results, the particles.
    {
        PROFILE_GPU_SCOPE("readback copies", recorder, m_passes);
        recorder.barrier({.memory_barriers = std::span{&COMPUTE_TO_TRANSFER, 1}});
        std::uint64_t offset = 0;
        if (m_compact_readback)
        {
            if (body_count > 0)
            {
                const std::array count_region{BufferCopyRegion{.source_offset = 0, .destination_offset = 0, .size = sizeof(std::uint32_t)}};
                recorder.copy_buffer(m_readback_count.buffer().handle(), m_readback.buffer().handle(), count_region);
                if (m_compact_capacity > 0)
                {
                    const std::array body_region{BufferCopyRegion{.source_offset = 0,
                                                                  .destination_offset = COMPACT_READBACK_HEADER,
                                                                  .size = std::uint64_t{m_compact_capacity} * COMPACT_READBACK_BODY}};
                    recorder.copy_buffer(m_readback_bodies.buffer().handle(), m_readback.buffer().handle(), body_region);
                }
            }
            offset = body_bytes;
        }
        else
        {
            for (const GpuArray* array : {&m_centers, &m_orientations, &m_linear_velocities, &m_angular_velocities})
            {
                if (vectors > 0)
                {
                    const std::array regions{BufferCopyRegion{.source_offset = 0, .destination_offset = offset, .size = vectors}};
                    recorder.copy_buffer(array->buffer().handle(), m_readback.buffer().handle(), regions);
                }
                offset += vectors;
            }
            if (words > 0)
            {
                const std::array flag_regions{BufferCopyRegion{.source_offset = 0, .destination_offset = offset, .size = words}};
                recorder.copy_buffer(m_flags.buffer().handle(), m_readback.buffer().handle(), flag_regions);
            }
            offset += words;
        }
        m_readback_counts_offset = offset;
        const std::array count_regions{BufferCopyRegion{.source_offset = 0, .destination_offset = offset, .size = sizeof(GpuSolverCounts)}};
        recorder.copy_buffer(m_solver.counts_buffer().handle(), m_readback.buffer().handle(), count_regions);
        offset += sizeof(GpuSolverCounts);
        m_readback_joints_offset = offset;
        if (joint_count > 0)
        {
            const std::array joint_regions{
                BufferCopyRegion{.source_offset = 0, .destination_offset = offset, .size = std::uint64_t{joint_count} * 2 * sizeof(GpuVector)}};
            recorder.copy_buffer(m_solver.joint_results_buffer().handle(), m_readback.buffer().handle(), joint_regions);
        }
        offset += std::uint64_t{joint_count} * 2 * sizeof(GpuVector);
        m_readback_particles_offset = offset;
        for (const GpuArray* array : {&m_soft_bodies.positions(), &m_soft_bodies.velocities()})
        {
            if (particle_count > 0)
            {
                const std::array regions{
                    BufferCopyRegion{.source_offset = 0, .destination_offset = offset, .size = std::uint64_t{particle_count} * sizeof(GpuVector)}};
                recorder.copy_buffer(array->buffer().handle(), m_readback.buffer().handle(), regions);
            }
            offset += std::uint64_t{particle_count} * sizeof(GpuVector);
        }
        if (m_report_copied > 0)
        {
            const std::array report_regions{BufferCopyRegion{.size = std::uint64_t{m_report_copied} * sizeof(GpuContactReport)}};
            recorder.copy_buffer(m_solver.reports_buffer().handle(), m_report_readback.buffer().handle(), report_regions);
        }
        if (m_solver.trigger_capacity() > 0)
        {
            const std::uint64_t trigger_bytes = std::uint64_t{m_solver.trigger_capacity()} * sizeof(GpuTriggerOverlap);
            m_trigger_readback.reserve(m_device, trigger_bytes, m_retired);
            const std::array trigger_regions{BufferCopyRegion{.size = trigger_bytes}};
            recorder.copy_buffer(m_solver.trigger_results_buffer().handle(), m_trigger_readback.buffer().handle(), trigger_regions);
        }
    }
    m_phases.end(recorder);
    recorder.barrier({.memory_barriers = std::span{&TRANSFER_TO_HOST, 1}});
    m_step_statistics += part_commands->statistics();
    m_step_commands = part_commands;
}

auto
GpuXpbdBackend::read_counts() -> GpuSolverCounts
{
    m_readback.buffer().invalidate_mapped_range();
    const std::span<const std::byte> bytes = m_readback.bytes();
    GpuSolverCounts counts{};
    std::memcpy(&counts, bytes.data() + m_readback_counts_offset, sizeof(counts));
    return counts;
}

void
GpuXpbdBackend::read_back(WorldSnapshot& pending)
{
    // Arrays of centers, orientations, linear and angular velocities, then flags; sleep changes reported in slot order;
    // after the counts, the joints' results.
    m_readback.buffer().invalidate_mapped_range();
    const std::span<const std::byte> bytes = m_readback.bytes();
    const std::size_t vectors = std::size_t{m_body_count} * sizeof(GpuVector);
    m_body_rests.resize(m_body_count);
    if (m_body_motions.size() < std::max<std::size_t>(m_body_count, m_bodies.size()))
    {
        m_body_motions.resize(std::max<std::size_t>(m_body_count, m_bodies.size()));
    }
    std::atomic<bool> sleep_changed{false};
    std::atomic<bool> moving{false};
    std::atomic<std::uint32_t> changing{0};

    // A body as the GPU left it: its values, exactly, in the mirror; the frame's pose and velocities in the record. Returns
    // BODY_CHANGED when it woke up or fell asleep, BODY_AWAKE when it is awake: each range of bodies gathers them and stores
    // the shared values once (stored per body from every thread, their cache line went from core to core: 50 000 awake
    // bodies took a millisecond more).
    constexpr std::uint32_t BODY_CHANGED = 1;
    constexpr std::uint32_t BODY_AWAKE = 2;
    const auto read_body = [&](std::uint32_t slot,
                               std::uint32_t flags,
                               const GpuVector& center,
                               const GpuVector& orientation,
                               const GpuVector& linear,
                               const GpuVector& angular) -> std::uint32_t {
        RigidBodyRecord& record = pending.rigid_bodies[slot];
        if (!record.handle || record.configuration.kind == BodyKind::STATIC)
        {
            m_body_rests[slot] = record.handle ? 1 : 0;
            m_body_motions[slot] = {};
            return 0;
        }
        const bool awake = (flags & std::to_underlying(GpuBodyFlag::AWAKE)) != 0;
        BodyEntry& entry = m_bodies[slot];
        entry.center = vector3(center);
        entry.orientation = quaternion(orientation);
        entry.linear_velocity = vector3(linear);
        entry.angular_velocity = vector3(angular);
        RigidBodyState& state = record.state;
        state.pose.orientation = entry.orientation;
        state.pose.position = entry.center - rotate(entry.orientation, effective_mass(record).center_of_mass);
        state.linear_velocity = entry.linear_velocity + cross(entry.angular_velocity, state.pose.position - entry.center);
        state.angular_velocity = entry.angular_velocity;
        bool changed = false;
        if (record.configuration.kind == BodyKind::DYNAMIC && awake != state.awake)
        {
            state.awake = awake;
            changed = true;
        }
        m_body_rests[slot] = record.configuration.kind == BodyKind::DYNAMIC && !state.awake ? 1 : 0;
        keep_motion(slot, &record);
        return (changed ? BODY_CHANGED : 0U) | (awake ? BODY_AWAKE : 0U);
    };
    // A range's findings into the shared values (once a range).
    const auto gather = [&](std::uint32_t seen,
                            std::uint32_t counted) {
        if ((seen & BODY_CHANGED) != 0)
        {
            sleep_changed.store(true, std::memory_order_relaxed);
        }
        if ((seen & BODY_AWAKE) != 0)
        {
            moving.store(true, std::memory_order_relaxed);
        }
        changing.fetch_add(counted, std::memory_order_relaxed);
    };
    if (m_compact_readback)
    {
        // The listed bodies only (the others did not move, their flags did not change: their records and rest stand).
        std::uint32_t listed = 0;
        if (m_body_count > 0)
        {
            std::memcpy(&listed, bytes.data(), sizeof(listed));
        }
        listed = std::min(listed, m_body_count);
        m_last_listed = listed;
        m_body_sleep_changed.assign(listed, 0);
        const auto read_listed = [&](std::uint32_t begin, std::uint32_t end) {
            std::uint32_t seen = 0;
            for (std::uint32_t index = begin; index < end; ++index)
            {
                const std::size_t base = COMPACT_READBACK_HEADER + std::size_t{index} * COMPACT_READBACK_BODY;
                std::array<std::uint32_t, 2> words{};
                std::memcpy(words.data(), bytes.data() + base + 4 * sizeof(GpuVector), sizeof(words));
                if (words[0] < m_body_count && words[0] < pending.rigid_bodies.size())
                {
                    const std::uint32_t body = read_body(words[0], words[1], read_vector(bytes, base, 0), read_vector(bytes, base, 1),
                                                         read_vector(bytes, base, 2), read_vector(bytes, base, 3));
                    m_body_sleep_changed[index] = (body & BODY_CHANGED) != 0 ? 1 : 0;
                    seen |= body;
                }
            }
            gather(seen, 0);
        };
        for_each_range(m_scheduler, listed, FRAMEWORK_PARALLEL_RANGE, read_listed);
        if (sleep_changed.load(std::memory_order_relaxed))
        {
            // In slot order (the list is).
            for (std::uint32_t index = 0; index < listed; ++index)
            {
                if (m_body_sleep_changed[index] != 0)
                {
                    std::array<std::uint32_t, 1> slot{};
                    std::memcpy(slot.data(), bytes.data() + COMPACT_READBACK_HEADER + std::size_t{index} * COMPACT_READBACK_BODY + 4 * sizeof(GpuVector),
                                sizeof(slot));
                    const RigidBodyRecord& record = pending.rigid_bodies[slot[0]];
                    pending.sleep_events.push_back({.kind = record.state.awake ? SleepEventKind::WOKE_UP : SleepEventKind::FELL_ASLEEP, .body = record.handle});
                }
            }
        }
    }
    else
    {
        m_body_sleep_changed.assign(m_body_count, 0);
        const auto read_bodies = [&](std::uint32_t begin, std::uint32_t end) {
            std::uint32_t seen = 0;
            std::uint32_t counted = 0;
            for (std::uint32_t slot = begin; slot < end; ++slot)
            {
                std::uint32_t flags = 0;
                std::memcpy(&flags, bytes.data() + 4 * vectors + slot * sizeof(std::uint32_t), sizeof(flags));
                const std::uint32_t body = read_body(slot, flags, read_vector(bytes, 0, slot), read_vector(bytes, vectors, slot), read_vector(bytes, 2 * vectors, slot),
                                                     read_vector(bytes, 3 * vectors, slot));
                m_body_sleep_changed[slot] = (body & BODY_CHANGED) != 0 ? 1 : 0;
                counted += body != 0 ? 1U : 0U;
                seen |= body;
            }
            gather(seen, counted);
        };
        for_each_range(m_scheduler, m_body_count, FRAMEWORK_PARALLEL_RANGE, read_bodies);
        m_last_listed = changing.load(std::memory_order_relaxed);

        // Sleep changes reported in slot order.
        if (sleep_changed.load(std::memory_order_relaxed))
        {
            for (std::uint32_t slot = 0; slot < m_body_count; ++slot)
            {
                if (m_body_sleep_changed[slot] != 0)
                {
                    const RigidBodyRecord& record = pending.rigid_bodies[slot];
                    pending.sleep_events.push_back({.kind = record.state.awake ? SleepEventKind::WOKE_UP : SleepEventKind::FELL_ASLEEP, .body = record.handle});
                }
            }
        }
    }

    m_rested = !moving.load(std::memory_order_relaxed);

    // The joints solved in the step: their force and torque (the step's averages), on the scheduler's threads; those that
    // broke are disabled and reported in slot order (a chain of 7 684 joints took 0.1 ms on one thread).
    PROFILE_NAMED_SCOPE(joints_scope, "GPU XPBD: read the joints back");
    const std::size_t results = m_readback_joints_offset;
    const std::uint32_t joint_count = std::min(m_solver.joint_count(), static_cast<std::uint32_t>(pending.joints.size()));
    m_joint_broke.assign(joint_count, 0);
    std::atomic<bool> broke{false};
    const auto read_joints = [&](std::uint32_t begin, std::uint32_t end) {
        bool broke_here = false;
        for (std::uint32_t joint_slot = begin; joint_slot < end; ++joint_slot)
        {
            JointRecord& record = pending.joints[joint_slot];
            const GpuVector force = read_vector(bytes, results, 2 * std::size_t{joint_slot});
            const auto flags = std::bit_cast<std::uint32_t>(force[3]);
            if (!record.handle || (flags & std::to_underlying(GpuJointFlag::SOLVED)) == 0)
            {
                continue;
            }
            JointState& state = record.state;
            state.force = vector3(force);
            state.torque = vector3(read_vector(bytes, results, 2 * std::size_t{joint_slot} + 1));
            if ((flags & std::to_underlying(GpuJointFlag::BROKEN)) != 0 && state.enabled)
            {
                m_joint_broke[joint_slot] = 1;
                broke_here = true;
            }
        }
        if (broke_here)
        {
            broke.store(true, std::memory_order_relaxed);
        }
    };
    for_each_range(m_scheduler, joint_count, FRAMEWORK_PARALLEL_RANGE, read_joints);
    if (broke.load(std::memory_order_relaxed))
    {
        for (std::uint32_t joint_slot = 0; joint_slot < joint_count; ++joint_slot)
        {
            if (m_joint_broke[joint_slot] == 0)
            {
                continue;
            }
            // Disabled from the next step (the joints' layout holds which are active).
            JointRecord& record = pending.joints[joint_slot];
            JointState& state = record.state;
            state.enabled = false;
            state.broken = true;
            m_layouts_dirty = true;
            pending.joint_events.push_back(
                {.kind = JointEventKind::BROKEN, .joint = record.handle, .force = length(state.force), .torque = length(state.torque), .constraint = {}});
        }
    }
    joints_scope.end();

    // The particles' positions and velocities, after the joints' results.
    const std::size_t particles = m_readback_particles_offset;
    const std::size_t particle_vectors = std::size_t{m_soft_bodies.particle_count()} * sizeof(GpuVector);
    for (std::uint32_t soft_slot = 0; soft_slot < m_soft_body_entries.size() && soft_slot < pending.soft_bodies.size(); ++soft_slot)
    {
        const SoftBodyEntry& entry = m_soft_body_entries[soft_slot];
        SoftBodyRecord& record = pending.soft_bodies[soft_slot];
        if (!entry.handle || !record.handle || record.positions.size() != entry.model->particle_count())
        {
            continue;
        }
        for (std::uint32_t particle = 0; particle < entry.model->particle_count(); ++particle)
        {
            record.positions[particle] = vector3(read_vector(bytes, particles, entry.first_particle + particle));
            record.velocities[particle] = vector3(read_vector(bytes, particles + particle_vectors, entry.first_particle + particle));
        }
    }
}

} // namespace gfx::physics::gpu_xpbd
