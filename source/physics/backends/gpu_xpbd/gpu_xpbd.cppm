/// @file gpu_xpbd.cppm
/// @brief `import gfx.physics.gpu_xpbd;`: the GPU backend (docs/gpu-xpbd-design.md) — extended position-based dynamics
///        run entirely by compute shaders of the graphics library (storage buffers, compute pipelines, dispatches,
///        barriers; no vendor extension). The factory makes its worlds on a device of their own
///        (create_physics_world(description, PhysicsBackendKind::GPU_XPBD)); this module also makes them on the
///        application's device (shared with its renderer), with the backend's own settings.
///
/// Built with the CMake option GFX_PHYSICS_BACKEND_GPU_XPBD (target gfx::physics_gpu_xpbd), the only part of the physics
/// library that depends on graphics.
///
/// Its worlds simulate what the interface describes — rigid bodies with every shape kind, joints of every kind (limits,
/// motors, springs, breaking), soft bodies coupled both ways with the rigid bodies, triggers, events, the BACKEND queries
/// — with the same results for the same inputs on the same device, driver and variants. Refused with a
/// BackendCapabilityError when recorded: user constraints (their rows are C++ code, which the GPU cannot run) and
/// replacing a component (CUSTOM_BROAD_PHASE, CUSTOM_NARROW_PHASE, CUSTOM_SOLVER, CUSTOM_INTEGRATOR). The building blocks
/// a step uses are exported too: GpuPrimitives (scans, reductions, sorts, compactions), GpuBvh (Karras trees of boxes,
/// treelets, four-wide nodes, pairs, rays) and GpuNarrowPhase (the shape table, instance boxes, contact manifolds as
/// physics::collide() makes them, the contact cache).
///
/// Its worlds may hold water too (docs/water-design.md): create_water() makes rivers and lakes — shallow water on a grid
/// of cells — that move with the world's steps.
export module gfx.physics.gpu_xpbd;

import std;
import gfx.enums;
import gfx.interface;
import gfx.physics.enums;
import gfx.physics.interface;
import gfx.profiler;
export import :settings;
export import :primitives;
export import :bvh;
export import :narrow_phase;
export import :water;

export namespace gfx::physics::gpu_xpbd
{

/// @brief What the backend needs of @p device and the variants it would choose there with @p variants.
/// @throws BackendCapabilityError naming every required capability @p device lacks, each with the value required and
///         the value reported (a queue with COMPUTE capability, workgroup sizes, shared memory, storage-buffer range, the
///         shader memory model, bindless storage buffers).
[[nodiscard]] auto capabilities(Device& device,
                                const GpuXpbdVariants& variants = {}) -> GpuXpbdCapabilities;

/// @brief @p capabilities as lines of text (device, queue, limits, chosen variants, optional features).
[[nodiscard]] auto to_string(const GpuXpbdCapabilities& capabilities) -> std::string;

/// @brief Why the factory cannot make a world of the backend here (empty: it can): no Vulkan backend, or no physical
///        device with the required capabilities (each one's missing capabilities listed).
[[nodiscard]] auto unavailable_reason() -> std::string;

/// @brief A world on a device of its own: a Vulkan instance (without validation layers) and a device on the most
///        capable physical device that has what the backend needs, with one compute queue and 64-bit atomics when the
///        physical device has them. What PhysicsBackendKind::GPU_XPBD makes.
/// @throws BackendCapabilityError if no physical device can run the backend (unavailable_reason()).
/// @throws PhysicsError if @p description is invalid.
[[nodiscard]] auto create_physics_world(const PhysicsWorldDescription& description,
                                        const GpuXpbdDescription& settings = {}) -> std::unique_ptr<PhysicsWorld>;

/// @brief A world on @p device (shared with the application: its renderer may read the same GPU). The steps are
///        submitted to its first COMPUTE queue, or its first GRAPHICS queue when it has none. @p device must outlive
///        the world.
/// @throws BackendCapabilityError naming every required capability @p device lacks (capabilities()).
/// @throws PhysicsError if @p description is invalid.
[[nodiscard]] auto create_physics_world(const PhysicsWorldDescription& description,
                                        Device& device,
                                        const GpuXpbdDescription& settings = {}) -> std::unique_ptr<PhysicsWorld>;

/// @brief The stages of a step (docs/profiler-performance-design.md section A5: those a GPU XPBD step is made of) and how
///        a profiler trace of a world of this backend shows each: the site of its scope (CPU: the framework's
///        "World: ..." and the backend's "GPU XPBD: ..."; GPU: the backend's GpuTimer, added to the current profiler at
///        each step), the scope it runs inside, or why the backend does not do it. profiler::missing_stages() checks a
///        trace against it (a trace of a world with rigid bodies, joints, a soft body and a trigger, stepped twice at
///        least, has them all).
[[nodiscard]] auto stage_coverage() noexcept -> std::span<const profiler::StageCoverage>;

/// @brief The GPU world services of @p world (a world of this backend), or null for another backend's world.
[[nodiscard]] auto gpu_world_services(PhysicsWorld& world) noexcept -> GpuWorldServices*;

/// @brief A water in @p world: rivers and lakes as shallow water on a grid of cells (docs/water-design.md), moving inside
///        the world's steps until the returned object is destroyed. Call between steps.
/// @throws PhysicsError if @p description is invalid (every problem named).
/// @throws BackendCapabilityError if @p world is not a GPU world, or its device lacks what the water needs beyond the
///         world's (GpuWorldServices::create_water()).
[[nodiscard]] auto create_water(PhysicsWorld& world,
                                const WaterDescription& description) -> std::unique_ptr<Water>;

/// @brief What bake_bathymetry() samples.
struct BathymetryBakeDescription
{
    WaterDomain area{};              ///< Where.
    float spacing = 0.5F;            ///< Meters between neighboring heights.
    LayerMask layers = ALL_LAYERS;   ///< The ground: colliders of these layers (a category in it).
    float highest = 1000.0F;         ///< The ground lies between these heights.
    float lowest = -1000.0F;
    float missing = 0.0F;            ///< The height where there is none.
};

/// @brief The ground of @p world (its last completed step) as a water's bed (Water::set_bathymetry()): the highest collider of
///        the layers at each point of a grid over the area, so that the bed and what bodies collide with agree. Call between
///        steps; a ray is cast for each point, on the calling thread.
/// @throws PhysicsError if the area, the spacing or the heights are not finite or the area is empty.
[[nodiscard]] auto bake_bathymetry(const PhysicsWorld& world,
                                   const BathymetryBakeDescription& description) -> Bathymetry;

/// @brief What the GPU worlds made on @p device with GpuOptimization::SHARED_PIPELINES share now: how many hold the
///        device's pipelines, how many pipelines were made, whether they came from a cache file.
[[nodiscard]] auto shared_pipeline_statistics(const Device& device) -> SharedPipelineStatistics;

} // namespace gfx::physics::gpu_xpbd
