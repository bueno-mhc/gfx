/// @file gpu_xpbd_settings.cppm
/// @brief The GPU backend's settings and what it finds on a device (exported by gfx.physics.gpu_xpbd).
export module gfx.physics.gpu_xpbd:settings;

import std;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.physics.enums;
import gfx.physics.handles;
import :water;

export namespace gfx::physics::gpu_xpbd
{

/// @brief How the backend chooses the variant of the passes that can use an optional GPU feature.
struct GpuXpbdVariants
{
    GpuVariantChoice subgroups = GpuVariantChoice::AUTOMATIC;         ///< Scans, reductions and sorts with subgroup arithmetic.
    GpuVariantChoice integer64_atomics = GpuVariantChoice::AUTOMATIC; ///< 64-bit atomics on the factory's device when the GPU has
                                                                      ///< them. Reported only: no pass uses them (queries pick their
                                                                      ///< nearest hit on the CPU).
};

/// @brief Rays and sphere casts a GPU world answers at the end of each of its steps (GpuWorldServices::set_query_batch()):
///        requests written before the step — by the application's GPU passes (the animation's ground probes) or its CPU —,
///        results read after it, with no CPU work and no readback. Each result is the nearest hit as the backend's own
///        queries (QueryEngine::BACKEND) find it, ties to the smaller collider slot.
struct GpuQueryBatchDescription
{
    const Buffer* requests = nullptr; ///< At requests_offset: the request count (a word; GPU_XPBD_BATCH_HEADER_BYTES), then
                                      ///< GPU_XPBD_BATCH_REQUEST_BYTES per request: origin (3 floats), length; unit direction
                                      ///< (3 floats), radius (0: a ray, else a sphere cast); the filter's category and mask (64
                                      ///< bits each, low words first); its group (int), flags (bit 0: answered), 2 unused words.
    std::uint64_t requests_offset = 0; ///< 16-byte aligned.
    const Buffer* results = nullptr;  ///< At results_offset: GPU_XPBD_BATCH_RESULT_BYTES per request: hit (a word: 0 or 1), the
                                      ///< collider's slot (its handle's index), the distance along the direction (float bits),
                                      ///< the sub-shape; the point (3 floats, 0); the surface's normal (3 floats, 0).
    std::uint64_t results_offset = 0; ///< 16-byte aligned.
    std::uint32_t capacity = 0;       ///< Requests at most (GPU_XPBD_MAXIMUM_BATCH at most; 0: no batch).
};

/// @brief Bodies of a GPU world other GPU passes drive and read (GpuWorldServices::set_body_feed(): ragdolls following an
///        animation evaluated on the GPU, muscles): entries written before a step, states exported at its end.
struct GpuBodyFeedDescription
{
    const Buffer* entries = nullptr; ///< At entries_offset: the entry count (a word; GPU_XPBD_FEED_HEADER_BYTES), then
                                     ///< GPU_XPBD_FEED_ENTRY_BYTES per entry: the body's slot (its handle's index), flags (1: a
                                     ///< kinematic target, 2: a force and a torque, 4: an angular velocity, 8: a linear velocity,
                                     ///< 16: a pose), 2 unused words; the body's center of mass in its frame (3 floats, 0); the
                                     ///< target's (or pose's) position (3 floats, 0) and orientation (4); the force at the center
                                     ///< (3 floats, 0) and the torque (3 floats, 0), world space, added to the step's; the linear
                                     ///< velocity of the frame's origin (3 floats, 0) and the angular velocity (3 floats, 0) set.
                                     ///< In that order: a pose (a teleport at rest), velocities, a target (the velocities that
                                     ///< bring the body there over the step, as move_kinematic(): for kinematic bodies), forces.
                                     ///< Every fed body is kept awake.
    std::uint64_t entries_offset = 0; ///< 16-byte aligned.
    const Buffer* states = nullptr;  ///< At states_offset: GPU_XPBD_FEED_STATE_BYTES per entry, written at the step's end: the
                                     ///< position of the body's frame (3 floats, 0), its orientation (4), the velocity of its
                                     ///< frame's origin (3 floats, 0), its angular velocity (3 floats, 0).
    std::uint64_t states_offset = 0; ///< 16-byte aligned.
    std::uint32_t capacity = 0;      ///< Entries at most (GPU_XPBD_MAXIMUM_FEED at most; 0: no feed).
};

/// @brief What a GPU world offers the other users of its device (gpu_world_services()): backend-specific, between steps.
class GpuWorldServices
{
public:
    virtual ~GpuWorldServices() = default;

    /// @brief Answers @p batch's requests at the end of every step from now on (a capacity of 0: no more). Its buffers must be
    ///        storage buffers of the world's device that outlive the batch, made with SharingMode::CONCURRENT when a queue of
    ///        another family than the world's writes or reads them. Call between steps.
    /// @throws PhysicsError for a capacity past GPU_XPBD_MAXIMUM_BATCH, a missing buffer or an offset not 16-byte aligned.
    virtual void set_query_batch(const GpuQueryBatchDescription& batch) = 0;

    /// @brief Feeds @p feed's bodies at the start of every step and exports their states at its end from now on (a capacity of
    ///        0: no more); its buffers as set_query_batch()'s. A world with a feed takes no resting step. Call between steps.
    /// @throws PhysicsError for a capacity past GPU_XPBD_MAXIMUM_FEED, a missing buffer or an offset not 16-byte aligned.
    virtual void set_body_feed(const GpuBodyFeedDescription& feed) = 0;

    /// @brief The slot of @p body (a body of this world) in the world's body arrays: what a body feed's entries name.
    [[nodiscard]] virtual auto body_slot(RigidBodyHandle body) const noexcept -> std::uint32_t = 0;

    /// @brief The next step's GPU work (its first submission) waits for @p semaphore to reach @p value — the submission that
    ///        wrote the batch's requests. Call between steps.
    virtual void wait_before_next_step(TimelineSemaphoreHandle semaphore,
                                       std::uint64_t value) noexcept = 0;

    /// @brief The world's timeline semaphore and the value its last step signaled: work reading the batch's results waits
    ///        for it.
    [[nodiscard]] virtual auto step_signal() const noexcept -> TimelineSemaphoreWait = 0;

    /// @brief A water that moves with the world's steps until it is destroyed (gpu_xpbd::create_water()). Call between steps.
    /// @throws PhysicsError if @p description is invalid (every problem named).
    /// @throws BackendCapabilityError if the device lacks what the water needs beyond the world's (workgroups of
    ///         WATER_WORKGROUP_SIZE invocations, WATER_STORAGE_BUFFERS free bindless storage buffers).
    [[nodiscard]] virtual auto create_water(const WaterDescription& description) -> std::unique_ptr<Water> = 0;
};

/// @brief The backend's own settings (those PhysicsWorldDescription has no place for); worlds made by the factory use
///        the defaults.
struct GpuXpbdDescription
{
    GpuXpbdVariants variants{};                               ///< Which variants the passes use.
    GpuSolverMode solver_mode = GpuSolverMode::GRAPH_COLORING; ///< How contact constraints are projected.
    GpuBvhLayout bvh_layout = GpuBvhLayout::FOUR_WIDE;        ///< The collider trees' traversal layout (four-wide: G2's
                                                              ///< measurements, 38 to 59 % fewer pair-search steps).
    GpuOptimization optimizations = DEFAULT_GPU_OPTIMIZATIONS; ///< Which optimizations run (each: GpuOptimization; NONE: the
                                                              ///< baseline, as the backend was before them).
    std::filesystem::path pipeline_cache_path{};              ///< With SHARED_PIPELINES: the file the device's pipeline cache
                                                              ///< is read from and written to (empty: none; a file another
                                                              ///< driver wrote is ignored). The first world of a device
                                                              ///< names it for the device's later worlds.
};

/// @brief What the GPU worlds of a device share with SHARED_PIPELINES (shared_pipeline_statistics()).
struct SharedPipelineStatistics
{
    std::uint32_t worlds = 0;       ///< Worlds holding the device's pipelines (0: none, the rest is zero too).
    std::uint32_t pipelines = 0;    ///< Compute pipelines made.
    bool cache_file_loaded = false; ///< The cache file was read and its driver accepted it.
    std::uint32_t cache_writes = 0; ///< Times the cache file was written (after pipelines were made).
};

/// @brief What the backend found on a device and chose to run there.
struct GpuXpbdCapabilities
{
    std::string device_name{};                                       ///< The physical device.
    QueueType queue_type = QueueType::COMPUTE;                       ///< The queue the steps are submitted to.
    std::uint32_t queue_family = 0;                                  ///< Its family.
    std::uint32_t maximum_workgroup_invocations = 0;                 ///< Invocations of a workgroup at most.
    std::uint32_t maximum_compute_shared_memory_size = 0;            ///< Bytes of shared memory of a workgroup.
    std::uint64_t maximum_storage_buffer_range = 0;                  ///< Bytes of a storage buffer a shader addresses.
    std::uint32_t minimum_subgroup_size = 0;                         ///< Smallest subgroup.
    std::uint32_t maximum_subgroup_size = 0;                         ///< Largest subgroup.
    SubgroupOperation subgroup_operations = SubgroupOperation::NONE; ///< Subgroup operations of compute shaders.
    std::uint32_t free_storage_buffers = 0;                          ///< Storage buffers the bindless table still holds.
    bool subgroups = false;                                          ///< The subgroup variant runs (else shared memory): subgroup
                                                                     ///< arithmetic, subgroups of GPU_XPBD_MINIMUM_SUBGROUP_SIZE at least.
    bool integer64_atomics = false;                                  ///< 64-bit atomics enabled on the device and allowed by the
                                                                     ///< variants (reported only: no pass uses them).
    bool timestamps = false;                                         ///< Its queue writes timestamps (phases timed on the GPU).
    bool float16 = false;                                            ///< 16-bit floating point (reported only: contacts need 32 bits).
    bool storage_images = false;                                     ///< Bindless storage images (reported only: no pass is image-shaped).
    GpuOptimization optimizations = GpuOptimization::NONE;           ///< The optimizations in effect (those asked for that the
                                                                     ///< device allows).
};

} // namespace gfx::physics::gpu_xpbd
