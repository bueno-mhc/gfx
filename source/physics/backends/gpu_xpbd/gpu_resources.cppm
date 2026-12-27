// The GPU backend's internal partition of GPU resources: the layouts the CPU and the shaders share (each checked here by
// size and offset; shaders/step.glsl declares the same), the compute pipelines of the passes, and the GPU timing of the step's
// phases. Arrays, host buffers, the passes' scopes and barriers are gfx.physics.gpu_common's.
module;

#include <stddef.h>

module gfx.physics.gpu_xpbd:resources;

import std;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.profiler.graphics;
import gfx.physics.enums;
import gfx.physics.shapes;
import gfx.physics.gpu_common;
import :settings;

namespace gfx::physics::gpu_xpbd
{

// What the backend takes from gfx.physics.gpu_common.
using gpu_common::BEFORE_PASSES;
using gpu_common::COMPUTE_TO_COMPUTE;
using gpu_common::COMPUTE_TO_INDIRECT;
using gpu_common::COMPUTE_TO_TRANSFER;
using gpu_common::GpuArray;
using gpu_common::GpuPipelineLibrary;
using gpu_common::GpuShapeTable;
using gpu_common::GpuVector;
using gpu_common::HostBuffer;
using gpu_common::PassTimer;
using gpu_common::PipelineLibraryScope;
using gpu_common::TRANSFER_TO_HOST;
using gpu_common::TRANSFER_TO_TRANSFER;
using gpu_common::record_pass;

// ===================================================================================================== shared layouts

/// What every pass of a step reads (one storage buffer written by the CPU before each step; StepParameters in step.glsl).
struct GpuStepParameters
{
    GpuVector gravity{};                           ///< xyz: the world's gravity; w: the substep's duration.
    std::uint32_t body_count = 0;                  ///< Body slots on the GPU.
    std::uint32_t patch_count = 0;                 ///< Body patches of this step.
    std::uint32_t substeps = 1;                    ///< Substeps of this step.
    std::uint32_t particle_count = 0;              ///< Soft-body particles on the GPU (constraint nodes body_count + p).
    std::uint32_t body_centers = 0;                ///< Bindless indices of the body arrays: centers of mass (w: inverse mass),
    std::uint32_t body_orientations = 0;           ///< orientations,
    std::uint32_t body_linear_velocities = 0;      ///< linear velocities of the centers (w: linear damping),
    std::uint32_t body_angular_velocities = 0;     ///< angular velocities (w: angular damping),
    std::uint32_t body_inverse_inertias = 0;       ///< inverse inertias in the body frame (two vectors each),
    std::uint32_t body_inertias = 0;               ///< inertias in the body frame (two vectors each),
    std::uint32_t body_forces = 0;                 ///< forces of this step,
    std::uint32_t body_torques = 0;                ///< torques of this step,
    std::uint32_t body_displacements = 0;          ///< displacements of the centers in the substep,
    std::uint32_t body_rotations = 0;              ///< rotation vectors of the substep,
    std::uint32_t body_flags = 0;                  ///< flags (GpuBodyFlag, then the motion locks),
    std::uint32_t body_patches = 0;                ///< of this step's patches,
    std::uint32_t body_previous_linear = 0;        ///< the linear velocities at the substep's start,
    std::uint32_t body_previous_angular = 0;       ///< the angular velocities at the substep's start,
    std::uint32_t sleep_timers = 0;                ///< the seconds each body stayed slow;
    std::uint32_t particle_positions = 0;          ///< the particles' positions,
    std::uint32_t particle_velocities = 0;         ///< velocities,
    std::uint32_t particle_displacements = 0;      ///< displacements in the substep,
    std::uint32_t particle_previous_velocities = 0; ///< velocities at the substep's start,
    std::uint32_t particles = 0;                   ///< what changes only with edits (GpuParticle),
    std::uint32_t soft_bodies = 0;                 ///< and the soft bodies' settings (GpuSoftBody).
    std::uint32_t water_forces = INVALID_BINDLESS_INDEX; ///< What the water does to the bodies in the substep (invalid: no water),
    std::uint32_t water_torques = INVALID_BINDLESS_INDEX; ///< and its torques.
    std::uint32_t water_answers = INVALID_BINDLESS_INDEX; ///< And how much less each body answers its contacts and joints for the
                                                   ///< water that moves with it (a float each: 1 outside the water).
};
static_assert(sizeof(GpuStepParameters) == 128 && offsetof(GpuStepParameters, body_count) == 16 && offsetof(GpuStepParameters, body_centers) == 32 &&
              offsetof(GpuStepParameters, body_patches) == 76 && offsetof(GpuStepParameters, sleep_timers) == 88 &&
              offsetof(GpuStepParameters, soft_bodies) == 112);

/// A body written whole by the patch pass (BodyPatch in step.glsl): created, edited, woken or put to sleep, given
/// forces or impulses.
struct GpuBodyPatch
{
    std::uint32_t slot = 0;               ///< The body's slot.
    std::uint32_t flags = 0;              ///< Its flags (0: the slot is freed).
    std::array<std::uint32_t, 2> reserved{}; ///< (Alignment.)
    GpuVector center{};                   ///< Center of mass; w: inverse mass (0 unless dynamic).
    GpuVector orientation{};              ///< Quaternion x, y, z, w.
    GpuVector linear_velocity{};          ///< Of the center; w: linear damping.
    GpuVector angular_velocity{};         ///< w: angular damping.
    GpuVector inverse_inertia_diagonal{}; ///< Body frame: xx, yy, zz; w: gravity scale.
    GpuVector inverse_inertia_off{};      ///< Body frame: xy, xz, yz.
    GpuVector inertia_diagonal{};         ///< Body frame: xx, yy, zz.
    GpuVector inertia_off{};              ///< Body frame: xy, xz, yz.
    GpuVector force{};                    ///< This step's force (world space, at the center).
    GpuVector torque{};                   ///< This step's torque.
};
static_assert(sizeof(GpuBodyPatch) == 176 && offsetof(GpuBodyPatch, center) == 16 && offsetof(GpuBodyPatch, torque) == 160);

/// The push constants of the readback compaction (readback_compact.comp).
struct ReadbackPush
{
    std::uint32_t parameters = 0;  ///< The step's parameters.
    std::uint32_t mode = 0;        ///< 0 flag the bodies, 1 flag the patched ones, 2 write the listed ones.
    std::uint32_t start_flags = 0; ///< The flags when the step began.
    std::uint32_t listed = 0;      ///< A word per body.
    std::uint32_t positions = 0;   ///< The listed bodies' slots.
    std::uint32_t count = 0;       ///< Their count (word 0).
    std::uint32_t bodies = 0;      ///< Five vectors per listed body.
};

/// What the step reads back of a body (one array each, in this order in the readback buffer).
struct GpuBodyReadback
{
    GpuVector center{};           ///< w: inverse mass.
    GpuVector orientation{};
    GpuVector linear_velocity{};  ///< w: linear damping.
    GpuVector angular_velocity{}; ///< w: angular damping.
};

/// The specialization constants of the passes (ids as shaders/common.glsl and shaders/narrow_phase.glsl declare them;
/// floats by their bits), after those of the shared includes: the workgroup size, the body flags, the elements per
/// invocation, the radix bits; the BVHs' leaf bit, stack size, treelet leaves, node costs, Morton bits and overflow flag;
/// the narrow phase's contact algorithms, limits (face vertices, GJK iterations, EPA storage), the absent sub-shape, the
/// convex shapes' alignment thresholds and round faces, the geometric tolerance, the clipped polygons' capacity; the
/// triangle pairs' algorithm, the static hierarchies' stack, the compounds descended at once, the triangles' edge-on
/// tolerance; the solver's sleeping flag and colors; the joint part
/// kinds, the absent body (the world), the joint flags; the pin part, the soft-body constraint kinds; the touching slop; the
/// Jacobi gather's chunk; EPA's origin shift, weight tolerance and coplanar cosine; the hit check's advancement steps.
inline constexpr auto SPECIALIZATION_CONSTANTS = gpu_common::with_shared_constants(std::to_array<gpu_common::SpecializationValue>({
    {0, GPU_XPBD_WORKGROUP_SIZE},
    {1, std::to_underlying(GpuBodyFlag::SIMULATED)},
    {2, std::to_underlying(GpuBodyFlag::DYNAMIC)},
    {3, std::to_underlying(GpuBodyFlag::KINEMATIC)},
    {4, std::to_underlying(GpuBodyFlag::AWAKE)},
    {5, GPU_XPBD_BODY_LOCK_SHIFT},
    {7, GPU_XPBD_ITEMS_PER_INVOCATION},
    {8, GPU_XPBD_RADIX_BITS},
    {9, GPU_XPBD_BVH_LEAF_FLAG},
    {10, GPU_XPBD_BVH_STACK_SIZE},
    {11, GPU_XPBD_TREELET_LEAVES},
    {12, std::bit_cast<std::uint32_t>(GPU_XPBD_BVH_INTERNAL_COST)},
    {13, std::bit_cast<std::uint32_t>(GPU_XPBD_BVH_LEAF_COST)},
    {14, GPU_XPBD_MORTON_BITS},
    {15, std::to_underlying(GpuBvhFlag::STACK_OVERFLOW)},
    {22, std::to_underlying(ContactAlgorithm::SPHERE_SPHERE)},
    {23, std::to_underlying(ContactAlgorithm::SPHERE_CAPSULE)},
    {24, std::to_underlying(ContactAlgorithm::CAPSULE_CAPSULE)},
    {25, std::to_underlying(ContactAlgorithm::SPHERE_BOX)},
    {26, std::to_underlying(ContactAlgorithm::BOX_BOX)},
    {27, std::to_underlying(ContactAlgorithm::GJK)},
    {28, std::to_underlying(ContactAlgorithm::EPA)},
    {29, MAXIMUM_FACE_VERTICES},
    {30, MAXIMUM_GJK_ITERATIONS},
    {31, MAXIMUM_EPA_VERTICES},
    {32, MAXIMUM_EPA_FACES},
    {33, NO_SUB_SHAPE},
    {34, std::bit_cast<std::uint32_t>(shape_detail::FACE_ALIGNMENT)},
    {35, std::bit_cast<std::uint32_t>(shape_detail::SIDE_ALIGNMENT)},
    {36, shape_detail::ROUND_FACE_VERTICES},
    {37, std::bit_cast<std::uint32_t>(GEOMETRIC_TOLERANCE)},
    {38, 2 * MAXIMUM_FACE_VERTICES},
    {42, std::to_underlying(ContactAlgorithm::TRIANGLE_TRIANGLE)},
    {43, static_cast<std::uint32_t>(StaticBvh::MAXIMUM_DEPTH)},
    {44, 2 * GPU_XPBD_COMPOUND_DEPTH},
    {45, std::bit_cast<std::uint32_t>(TRIANGLE_FACE_TOLERANCE)},
    {46, std::to_underlying(GpuBodyFlag::SLEEPS)},
    {47, MAXIMUM_GPU_XPBD_COLORS},
    {48, std::to_underlying(GpuJointPartKind::ANCHORS)},
    {49, std::to_underlying(GpuJointPartKind::DISTANCE)},
    {50, std::to_underlying(GpuJointPartKind::ALIGNED_AXIS)},
    {51, std::to_underlying(GpuJointPartKind::ORIENTATION)},
    {52, std::to_underlying(GpuJointPartKind::ANGLE)},
    {53, std::to_underlying(GpuJointPartKind::SWING)},
    {54, std::to_underlying(GpuJointPartKind::LINEAR_MOTOR)},
    {55, std::to_underlying(GpuJointPartKind::ANGULAR_MOTOR)},
    {56, NO_SOLVER_BODY},
    {57, std::to_underlying(GpuJointFlag::ACTIVE)},
    {58, std::to_underlying(GpuJointFlag::SOLVED)},
    {59, std::to_underlying(GpuJointFlag::BROKEN)},
    {60, std::to_underlying(GpuJointPartKind::PIN)},
    {61, std::to_underlying(SoftBodyConstraintKind::STRETCH)},
    {62, std::to_underlying(SoftBodyConstraintKind::SHEAR)},
    {63, std::to_underlying(SoftBodyConstraintKind::BENDING)},
    {64, std::to_underlying(SoftBodyConstraintKind::VOLUME)},
    {65, std::to_underlying(SoftBodyConstraintKind::DIHEDRAL)},
    {66, std::to_underlying(SoftBodyConstraintKind::TETHER)},
    {67, std::bit_cast<std::uint32_t>(LINEAR_SLOP)},
    {68, GPU_XPBD_GATHER_CHUNK},
    {69, std::bit_cast<std::uint32_t>(EPA_ORIGIN_SHIFT)},
    {70, std::bit_cast<std::uint32_t>(EPA_WEIGHT_TOLERANCE)},
    {71, std::bit_cast<std::uint32_t>(EPA_COPLANAR_COSINE)},
    {72, GPU_XPBD_ADVANCEMENT_STEPS},
}));
static_assert(MAXIMUM_EPA_VERTICES <= 256 && MAXIMUM_FACE_VERTICES <= 32,
              "the GPU's EPA packs a face's corners in 8 bits each; contact features keep 5 bits of a face's vertices");

/// Workgroups covering @p count invocations.
[[nodiscard]] constexpr auto
workgroups(std::uint32_t count) noexcept -> std::uint32_t
{
    return (count + GPU_XPBD_WORKGROUP_SIZE - 1) / GPU_XPBD_WORKGROUP_SIZE;
}

// ===================================================================================================== GPU timing

/// The sites of a step's phases as GPU scopes (by StepPhase; EDITS is the framework's, on the CPU).
inline constexpr std::array<profiler::ProfileSite, ENUMERATOR_COUNT<StepPhase>> PHASE_SITES{
    profiler::ProfileSite{"GPU XPBD: edits", profiler::ProfilerCategory::GPU},
    profiler::ProfileSite{"GPU XPBD: broad phase", profiler::ProfilerCategory::GPU},
    profiler::ProfileSite{"GPU XPBD: narrow phase", profiler::ProfilerCategory::GPU},
    profiler::ProfileSite{"GPU XPBD: solver", profiler::ProfilerCategory::GPU},
    profiler::ProfileSite{"GPU XPBD: soft bodies", profiler::ProfilerCategory::GPU},
    profiler::ProfileSite{"GPU XPBD: events", profiler::ProfilerCategory::GPU},
    profiler::ProfileSite{"GPU XPBD: water", profiler::ProfilerCategory::GPU},
};

/// The phases of a step (StepStatistics::phase_seconds) as GPU scopes of the step's GpuTimer, timed in every build when
/// the queue writes timestamps; the passes' scopes nest in them. Each mark ends the phase begun at the mark before and
/// begins another; after the step (GpuTimer::finish_frame()), the phases' scopes summed.
class PhaseTimer
{
public:
    /// @param timer The step's timer (it outlives this).
    explicit PhaseTimer(profiler::GpuTimer& timer) noexcept;

    /// Whether the queue writes timestamps (else the phases are not timed on the GPU).
    [[nodiscard]] auto enabled() const noexcept -> bool;

    /// Begins @p phase, ending the one begun before (nothing when @p phase is the one begun).
    void mark(ComputeRecorder& recorder,
              StepPhase phase);

    /// Ends the phase begun last.
    void end(ComputeRecorder& recorder);

    /// After the timer read the step's frame: the seconds of each phase marked into @p seconds (the others untouched).
    void read(std::span<double, ENUMERATOR_COUNT<StepPhase>> seconds);

private:
    profiler::GpuTimer* m_timer;
    std::optional<StepPhase> m_phase{};
    profiler::GpuScopeToken m_token{};
    std::vector<profiler::GpuScopeRecord> m_scopes{}; ///< Read back (scratch).
};

// ===================================================================================================== pipelines

/// gpu_common::make_pipeline() with the backend's constants.
[[nodiscard]] inline auto
make_pipeline(Device& device,
              const ShaderModuleDescription& description,
              std::vector<std::unique_ptr<ShaderModule>>& modules) -> std::shared_ptr<ComputePipeline>
{
    return gpu_common::make_pipeline(device, description, SPECIALIZATION_CONSTANTS, modules);
}

/// The compute pipelines of a step's passes.
class GpuPipelines
{
public:
    explicit GpuPipelines(Device& device);

    [[nodiscard]] auto patch_bodies() const noexcept -> ComputePipelineHandle;
    [[nodiscard]] auto integrate() const noexcept -> ComputePipelineHandle;
    [[nodiscard]] auto update_velocities() const noexcept -> ComputePipelineHandle;
    /// The pipelines of passes only some worlds run (COMPACT_READBACK, KERNEL_FUSION): made at their first use (through
    /// the device's library when the constructor had one), so the others never make them.
    [[nodiscard]] auto readback_compact() -> ComputePipelineHandle;
    [[nodiscard]] auto body_feed() -> ComputePipelineHandle;
    [[nodiscard]] auto update_velocities_fused() -> ComputePipelineHandle;

private:
    /// The pipeline of @p description's shader, from the library when there is one.
    [[nodiscard]] auto make(const ShaderModuleDescription& description) -> std::shared_ptr<ComputePipeline>;

    Device* m_device;
    GpuPipelineLibrary* m_library; ///< The library open when it was made (it outlives this), else null.
    std::vector<std::unique_ptr<ShaderModule>> m_modules{};
    std::shared_ptr<ComputePipeline> m_patch_bodies{};
    std::shared_ptr<ComputePipeline> m_integrate{};
    std::shared_ptr<ComputePipeline> m_update_velocities{};
    std::shared_ptr<ComputePipeline> m_readback_compact{};
    std::shared_ptr<ComputePipeline> m_body_feed{};
    std::shared_ptr<ComputePipeline> m_update_velocities_fused{};
};

} // namespace gfx::physics::gpu_xpbd
