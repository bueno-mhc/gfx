// The bodies of a WaterSimulation: their records, their arrays on the GPU (written again for each attempt at a step), the pass
// that carries them through its substeps.
module;

#include <gfx/profiler.hpp>

module gfx.water;

import gfx.profiler;
import gfx.profiler.graphics;

import std;
import gfx.core.handles;
import gfx.core.math;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.physics.enums;
import gfx.physics.gpu_common;
import gfx.physics.interface;
import gfx.physics.shapes;
import gfx.water.enums;
import gfx.water.handles;
import gfx.water.shaders;
import :floating;
import :simulation;
import :solver;
import :water;

namespace gfx::water
{

using namespace physics::gpu_common;
using physics::MassProperties;
using physics::MotionLock;

namespace
{

/// The push constants of water_carry.comp.
struct CarryPush
{
    std::uint32_t centers = 0;
    std::uint32_t orientations = 0;
    std::uint32_t linear_velocities = 0;
    std::uint32_t angular_velocities = 0;
    std::uint32_t inverse_inertias = 0;
    std::uint32_t forces = 0;
    std::uint32_t torques = 0;
    std::uint32_t water_forces = 0;
    std::uint32_t water_torques = 0;
    std::uint32_t impulses = 0;
    std::uint32_t body_count = 0;
    float seconds = 0.0F;
    float gravity = 0.0F;
};

/// Bodies a workgroup of the pass moves.
constexpr std::uint32_t CARRY_GROUP = 64;

/// CARRY_AWAKE and CARRY_LOCK_SHIFT of water_carry.comp.
constexpr std::uint32_t CARRY_AWAKE = 1;
constexpr std::uint32_t CARRY_LOCK_SHIFT = 1;

/// What is written of a body before each attempt, a list per array: vectors per slot.
enum class Written : std::uint8_t
{
    CENTERS,
    ORIENTATIONS,
    LINEAR_VELOCITIES,
    ANGULAR_VELOCITIES,
    INVERSE_INERTIAS, ///< (Two per slot.)
    FORCES,
    TORQUES,
};
constexpr std::array<std::uint32_t, 7> VECTORS_WRITTEN{1, 1, 1, 1, 2, 1, 1};
constexpr std::uint32_t ALL_VECTORS_WRITTEN = 8;

/// What is read back: the centers, orientations, velocities, then the impulses (two per slot).
constexpr std::uint32_t ALL_VECTORS_READ = 6;

/// A body of a slot.
struct Floating
{
    WaterBodyHandle handle{};           ///< Null: a free slot.
    WaterBodyDescription description{}; ///< Its state: where it is now.
    std::vector<std::uint32_t> shapes{};
    Vector3 force{};                    ///< What else acts on it in the next step.
    Vector3 torque{};
    WaterBodyLoad load{};               ///< What the last step did to it.
    float radius = 0.0F;                ///< How far it reaches from its center of mass.
    float inverse_mass = 0.0F;
    Matrix3 inverse_inertia{};
    float middle_inverse_inertia = 0.0F; ///< Of the middle one of its principal moments (a long body's swing, not its roll).
};

[[nodiscard]] auto
as_vector(Vector3 vector,
          float last = 0.0F) noexcept -> GpuVector
{
    return {vector.x, vector.y, vector.z, last};
}

[[nodiscard]] auto
from_vector(const GpuVector& vector) noexcept -> Vector3
{
    return {.x = vector[0], .y = vector[1], .z = vector[2]};
}

/// The arm of the center of mass of @p body from its frame's origin, in the world's axes.
[[nodiscard]] auto
center_arm(const Floating& body) noexcept -> Vector3
{
    return rotate(body.description.state.pose.orientation, body.description.mass.center_of_mass);
}

} // namespace

struct FloatingBodies::State
{
    State(Device& target,
          std::string_view name)
        : device{target}
        , uploads{std::format("{}: bodies uploads", name), MemoryLocation::HOST_UPLOAD, BufferUsage::TRANSFER_SOURCE}
        , readback{std::format("{}: bodies readback", name), MemoryLocation::HOST_READBACK, BufferUsage::TRANSFER_DESTINATION}
    {
    }

    [[nodiscard]] auto slots() const noexcept -> std::uint32_t
    {
        return static_cast<std::uint32_t>(table.size());
    }

    Device& device;
    std::vector<std::unique_ptr<ShaderModule>> modules{};
    std::shared_ptr<ComputePipeline> carry{};       ///< Made with the first body.
    std::vector<Floating> table{};                  ///< By slot.
    std::vector<std::uint32_t> generations{};       ///< By slot.
    std::deque<std::uint32_t> free{};               ///< Slots to reuse, the one freed longest ago first.
    std::size_t live = 0;
    bool pieces_changed = true;                     ///< A body came or went since they were listed.
    std::vector<WaterBody> bodies{};                ///< In slot order,
    std::vector<WaterPiece> pieces{};               ///< and their pieces.
    HostBuffer uploads;
    HostBuffer readback;
    std::array<GpuArray, 7> written{GpuArray{"Water: bodies' centers", sizeof(GpuVector)},
                                    GpuArray{"Water: bodies' orientations", sizeof(GpuVector)},
                                    GpuArray{"Water: bodies' velocities", sizeof(GpuVector)},
                                    GpuArray{"Water: bodies' angular velocities", sizeof(GpuVector)},
                                    GpuArray{"Water: bodies' inverse inertias", sizeof(GpuVector)},
                                    GpuArray{"Water: bodies' other forces", sizeof(GpuVector)},
                                    GpuArray{"Water: bodies' other torques", sizeof(GpuVector)}};
    GpuArray water_forces{"Water: forces on the bodies", sizeof(GpuVector)};
    GpuArray water_torques{"Water: torques on the bodies", sizeof(GpuVector)};
    GpuArray impulses{"Water: impulses of the bodies", sizeof(GpuVector)};
};

FloatingBodies::FloatingBodies(Device& device,
                               std::string_view name)
    : m_state{std::make_unique<State>(device, name)}
{
}

FloatingBodies::~FloatingBodies() = default;

auto
FloatingBodies::add(const WaterBodyDescription& description,
                    std::vector<std::uint32_t> shapes) -> WaterBodyHandle
{
    State& state = *m_state;
    if (state.carry == nullptr)
    {
        state.carry = make_pipeline(state.device, shaders::water_carry_comp, SHARED_CONSTANTS, state.modules);
    }
    std::uint32_t slot = 0;
    if (state.free.empty())
    {
        slot = state.slots();
        state.table.emplace_back();
        state.generations.push_back(1);
    }
    else
    {
        slot = state.free.front();
        state.free.pop_front();
    }
    const auto handle = WaterBodyHandle::create(handle_key(), slot, state.generations[slot]);
    const MassProperties& mass = description.mass;
    const Vector3 moments = physics::principal_axes(mass.inertia).moments;
    const float middle = std::max(std::min(moments.x, moments.y), std::min(std::max(moments.x, moments.y), moments.z));
    float radius = 0.0F;
    for (const WaterBodyPart& part : description.parts)
    {
        radius = std::max(radius, length(part.pose.position - mass.center_of_mass) + reach_of(*part.shape));
    }
    state.table[slot] = {.handle = handle,
                         .description = description,
                         .shapes = std::move(shapes),
                         .radius = radius,
                         .inverse_mass = 1.0F / mass.mass,
                         .inverse_inertia = inverse(mass.inertia),
                         .middle_inverse_inertia = middle > 0.0F ? 1.0F / middle : 0.0F};
    ++state.live;
    state.pieces_changed = true;
    return handle;
}

auto
FloatingBodies::holds(WaterBodyHandle handle) const noexcept -> bool
{
    return handle && handle.index(handle_key()) < m_state->table.size() && m_state->table[handle.index(handle_key())].handle == handle;
}

auto
FloatingBodies::description(WaterBodyHandle handle) const noexcept -> const WaterBodyDescription&
{
    return m_state->table[handle.index(handle_key())].description;
}

auto
FloatingBodies::load(WaterBodyHandle handle) const noexcept -> WaterBodyLoad
{
    return m_state->table[handle.index(handle_key())].load;
}

void
FloatingBodies::move(WaterBodyHandle handle,
                     const WaterBodyMotion& motion)
{
    Floating& body = m_state->table[handle.index(handle_key())];
    body.description.state = motion.state;
    body.force = motion.force;
    body.torque = motion.torque;
}

void
FloatingBodies::remove(WaterBodyHandle handle)
{
    State& state = *m_state;
    const std::uint32_t slot = handle.index(handle_key());
    state.table[slot] = {};
    state.generations[slot] = state.generations[slot] % MAXIMUM_HANDLE_GENERATION + 1;
    state.free.push_back(slot);
    --state.live;
    state.pieces_changed = true;
}

auto
FloatingBodies::count() const noexcept -> std::size_t
{
    return m_state->live;
}

void
FloatingBodies::begin_step(const GpuShapeTable& shapes)
{
    State& state = *m_state;
    if (state.pieces_changed)
    {
        state.bodies.clear();
        state.pieces.clear();
        for (std::uint32_t slot = 0; slot < state.slots(); ++slot)
        {
            const Floating& body = state.table[slot];
            if (!body.handle)
            {
                continue;
            }
            const auto first = static_cast<std::uint32_t>(state.pieces.size());
            for (std::size_t part = 0; part < body.shapes.size(); ++part)
            {
                const WaterBodyPart& described = body.description.parts[part];
                append_pieces(shapes, *described.shape, body.shapes[part],
                              {.position = described.pose.position - body.description.mass.center_of_mass, .orientation = described.pose.orientation}, described.layers,
                              state.pieces);
            }
            state.bodies.push_back({.body = body.description.body,
                                    .floating = body.handle,
                                    .slot = slot,
                                    .first_piece = first,
                                    .piece_count = static_cast<std::uint32_t>(state.pieces.size()) - first,
                                    .inverse_mass = body.inverse_mass,
                                    .inverse_inertia = body.middle_inverse_inertia});
        }
        state.pieces_changed = false;
    }
    for (WaterBody& listed : state.bodies)
    {
        Floating& body = state.table[listed.slot];
        const physics::RigidBodyState& now = body.description.state;
        const Vector3 arm = center_arm(body);
        listed.awake = now.awake;
        listed.center = now.pose.position + arm;
        listed.orientation = now.pose.orientation;
        listed.linear_velocity = now.linear_velocity + cross(now.angular_velocity, arm);
        listed.angular_velocity = now.angular_velocity;
        body.load = {};
    }
}

void
FloatingBodies::wake(std::span<const std::uint32_t> slots) noexcept
{
    for (const std::uint32_t slot : slots)
    {
        // (Listed in slot order; a slot of a body that went since is another's, or nobody's.)
        const auto body = std::ranges::lower_bound(m_state->bodies, slot, {}, &WaterBody::slot);
        if (body != m_state->bodies.end() && body->slot == slot && !body->awake)
        {
            body->awake = true;
            m_state->table[slot].load.wake = true;
        }
    }
}

auto
FloatingBodies::bodies() const noexcept -> std::span<const WaterBody>
{
    return m_state->bodies;
}

auto
FloatingBodies::pieces() const noexcept -> std::span<const WaterPiece>
{
    return m_state->pieces;
}

void
FloatingBodies::append_ways(float ahead,
                            float gravity,
                            std::vector<WaterTrigger>& ways) const
{
    for (const WaterBody& body : m_state->bodies)
    {
        const Floating& floating = m_state->table[body.slot];
        ways.push_back(way_of(body.center, body.linear_velocity, floating.radius, ahead, body.awake ? gravity * floating.description.gravity_scale : 0.0F));
    }
}

auto
FloatingBodies::arrays(float gravity) const noexcept -> WaterBodyArrays
{
    const State& state = *m_state;
    const auto index = [&state](Written array) { return state.written[std::to_underlying(array)].index(); };
    return {.centers = index(Written::CENTERS),
            .orientations = index(Written::ORIENTATIONS),
            .linear_velocities = index(Written::LINEAR_VELOCITIES),
            .angular_velocities = index(Written::ANGULAR_VELOCITIES),
            .inverse_inertias = index(Written::INVERSE_INERTIAS),
            .forces = index(Written::FORCES),
            .torques = index(Written::TORQUES),
            .water_forces = state.water_forces.index(),
            .water_torques = state.water_torques.index(),
            .gravity = {.x = 0.0F, .y = -gravity, .z = 0.0F}};
}

void
FloatingBodies::record_start(ComputeRecorder& recorder,
                             std::vector<std::unique_ptr<Buffer>>& retired)
{
    State& state = *m_state;
    const std::uint32_t slots = state.slots();
    const std::uint64_t row = std::uint64_t{slots} * sizeof(GpuVector);

    // The lists, one after the other.
    state.uploads.reserve(state.device, row * ALL_VECTORS_WRITTEN, retired);
    state.readback.reserve(state.device, row * ALL_VECTORS_READ, retired);
    const std::span<GpuVector> vectors{reinterpret_cast<GpuVector*>(state.uploads.bytes().data()), std::size_t{slots} * ALL_VECTORS_WRITTEN};
    std::ranges::fill(vectors, GpuVector{});
    const auto list = [&](Written array) {
        std::uint32_t before = 0;
        for (std::size_t earlier = 0; earlier < std::to_underlying(array); ++earlier)
        {
            before += VECTORS_WRITTEN[earlier];
        }
        return vectors.subspan(std::size_t{slots} * before, std::size_t{slots} * VECTORS_WRITTEN[std::to_underlying(array)]);
    };
    for (const WaterBody& body : state.bodies)
    {
        const Floating& floating = state.table[body.slot];
        const std::uint32_t flags = (body.awake ? CARRY_AWAKE : 0U) | std::uint32_t{std::to_underlying(floating.description.locks)} << CARRY_LOCK_SHIFT;
        const Matrix3& inertia = floating.inverse_inertia;
        list(Written::CENTERS)[body.slot] = as_vector(body.center, body.inverse_mass);
        list(Written::ORIENTATIONS)[body.slot] = {body.orientation.x, body.orientation.y, body.orientation.z, body.orientation.w};
        list(Written::LINEAR_VELOCITIES)[body.slot] = as_vector(body.linear_velocity, static_cast<float>(flags));
        list(Written::ANGULAR_VELOCITIES)[body.slot] = as_vector(body.angular_velocity);
        list(Written::INVERSE_INERTIAS)[2 * std::size_t{body.slot}] =
            as_vector({.x = inertia.columns[0].x, .y = inertia.columns[1].y, .z = inertia.columns[2].z}, floating.description.gravity_scale);
        list(Written::INVERSE_INERTIAS)[2 * std::size_t{body.slot} + 1] = as_vector({.x = inertia.columns[1].x, .y = inertia.columns[2].x, .z = inertia.columns[2].y});
        list(Written::FORCES)[body.slot] = as_vector(floating.force);
        list(Written::TORQUES)[body.slot] = as_vector(floating.torque);
    }

    state.uploads.buffer().flush_mapped_range();

    // To their arrays; nothing done to them yet.
    for (std::size_t array = 0; array < state.written.size(); ++array)
    {
        (void)state.written[array].reserve(state.device, recorder, slots * VECTORS_WRITTEN[array], 0, retired);
    }
    (void)state.water_forces.reserve(state.device, recorder, slots, 0, retired);
    (void)state.water_torques.reserve(state.device, recorder, slots, 0, retired);
    (void)state.impulses.reserve(state.device, recorder, 2 * slots, 0, retired);
    recorder.barrier({.memory_barriers = std::span{&BEFORE_PASSES, 1}});
    std::uint64_t offset = 0;
    for (std::size_t array = 0; array < state.written.size(); ++array)
    {
        const std::array copies{BufferCopyRegion{.source_offset = offset, .size = row * VECTORS_WRITTEN[array]}};
        recorder.copy_buffer(state.uploads.buffer().handle(), state.written[array].buffer().handle(), copies);
        offset += row * VECTORS_WRITTEN[array];
    }
    recorder.fill_buffer(state.water_forces.buffer().handle(), 0, row, 0);
    recorder.fill_buffer(state.water_torques.buffer().handle(), 0, row, 0);
    recorder.fill_buffer(state.impulses.buffer().handle(), 0, 2 * row, 0);
    recorder.barrier({.memory_barriers = std::span{&BEFORE_PASSES, 1}});
}

void
FloatingBodies::record_clear(ComputeRecorder& recorder) const
{
    const State& state = *m_state;
    const std::uint64_t row = std::uint64_t{state.slots()} * sizeof(GpuVector);
    recorder.barrier({.memory_barriers = std::span{&COMPUTE_TO_TRANSFER, 1}});
    recorder.fill_buffer(state.water_forces.buffer().handle(), 0, row, 0);
    recorder.fill_buffer(state.water_torques.buffer().handle(), 0, row, 0);
    recorder.barrier({.memory_barriers = std::span{&BEFORE_PASSES, 1}});
}

void
FloatingBodies::record_carry(ComputeRecorder& recorder,
                             float seconds,
                             float gravity,
                             [[maybe_unused]] const PassTimer& passes) const
{
    const State& state = *m_state;
    PROFILE_GPU_SCOPE("water_carry", recorder, passes);
    const WaterBodyArrays found = arrays(gravity);
    record_pass(recorder, *state.carry,
                CarryPush{.centers = found.centers,
                          .orientations = found.orientations,
                          .linear_velocities = found.linear_velocities,
                          .angular_velocities = found.angular_velocities,
                          .inverse_inertias = found.inverse_inertias,
                          .forces = found.forces,
                          .torques = found.torques,
                          .water_forces = found.water_forces,
                          .water_torques = found.water_torques,
                          .impulses = state.impulses.index(),
                          .body_count = state.slots(),
                          .seconds = seconds,
                          .gravity = gravity},
                (state.slots() + CARRY_GROUP - 1) / CARRY_GROUP);
}

void
FloatingBodies::record_end(ComputeRecorder& recorder) const
{
    State& state = *m_state;
    const std::uint64_t row = std::uint64_t{state.slots()} * sizeof(GpuVector);
    recorder.barrier({.memory_barriers = std::span{&COMPUTE_TO_TRANSFER, 1}});
    std::uint64_t offset = 0;
    const auto copy = [&](const GpuArray& array, std::uint64_t size) {
        const std::array copies{BufferCopyRegion{.destination_offset = offset, .size = size}};
        recorder.copy_buffer(array.buffer().handle(), state.readback.buffer().handle(), copies);
        offset += size;
    };
    for (const Written array : {Written::CENTERS, Written::ORIENTATIONS, Written::LINEAR_VELOCITIES, Written::ANGULAR_VELOCITIES})
    {
        copy(state.written[std::to_underlying(array)], row);
    }
    copy(state.impulses, 2 * row);
    recorder.barrier({.memory_barriers = std::span{&TRANSFER_TO_HOST, 1}});
}

void
FloatingBodies::end_step(float seconds)
{
    State& state = *m_state;
    const std::size_t slots = state.slots();
    state.readback.buffer().invalidate_mapped_range();
    const std::span<const GpuVector> read{reinterpret_cast<const GpuVector*>(state.readback.bytes().data()), slots * ALL_VECTORS_READ};
    for (const WaterBody& listed : state.bodies)
    {
        Floating& body = state.table[listed.slot];
        body.force = {};
        body.torque = {};
        if (!listed.awake)
        {
            continue;
        }
        const std::size_t slot = listed.slot;
        const GpuVector& turn = read[slots + slot];
        physics::RigidBodyState& now = body.description.state;
        now.awake = true;
        now.pose.orientation = {.x = turn[0], .y = turn[1], .z = turn[2], .w = turn[3]};
        const Vector3 arm = center_arm(body);
        now.pose.position = from_vector(read[slot]) - arm;
        now.angular_velocity = from_vector(read[3 * slots + slot]);
        now.linear_velocity = from_vector(read[2 * slots + slot]) - cross(now.angular_velocity, arm);
        body.load.force = from_vector(read[4 * slots + 2 * slot]) / seconds;
        body.load.torque = from_vector(read[4 * slots + 2 * slot + 1]) / seconds;
    }
}

void
FloatingBodies::add_moving_water(std::span<const WaterBodyState> states) noexcept
{
    for (const WaterBodyState& found : states)
    {
        if (holds(found.floating) && description(found.floating).state.awake)
        {
            m_state->table[found.floating.index(handle_key())].load.added_mass += found.added_mass;
        }
    }
}

} // namespace gfx::water
