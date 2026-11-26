/// @file gpu_physics.cppm
/// @brief The animation's GPU resolver and the GPU physics backend together (`import gfx.animation.gpu_physics;`, target
///        gfx::animation_gpu_physics): the one place both meet (docs/animation-gpu-design.md D8). GpuGroundProbes connects
///        the resolver's ground probes to a GPU XPBD world's query batch, so that GPU_EVALUATION characters with adaptive
///        layers are adapted on the GPU — their probes written by the evaluation pass from their final poses, answered by the
///        world at the end of its next step, read by the next evaluation pass —, with no CPU work and no readback.
/// @code
/// gfx::animation::GpuAnimationResolver gpu{device, library, {.adaptive_characters = 64}};
/// system.attach_gpu_resolver(&gpu);
/// auto world = gfx::physics::gpu_xpbd::create_physics_world({.asynchronous_stepping = true}, device);
/// gfx::animation::GpuGroundProbes probes{gpu, *world, {.layers = ~RAGDOLL_LAYER}};
/// // each frame:
/// world->wait_step();
/// system.update(frame);                                  // adaptive characters' ADAPT commands
/// gpu.prepare(recorder); gpu.record(recorder);           // their probes written, last step's results read
/// queue.submit({... .timeline_waits = {probes.results_ready()}, .timeline_signals = {{frames, value}}});
/// probes.before_step(frames->handle(), value);           // the next step waits for this frame's requests
/// world->begin_step(seconds);
/// @endcode
export module gfx.animation.gpu_physics;

import std;
import gfx.handles;
import gfx.interface;
import gfx.animation;
import gfx.animation.gpu;
import gfx.physics.interface;
import gfx.physics.gpu_xpbd;

export namespace gfx::animation
{

/// @brief What GPU ground probes hit.
struct GpuGroundProbeDescription
{
    std::uint64_t layers = ~std::uint64_t{0}; ///< The layers probes may hit (as PhysicsGroundProbeDescription::layers: leave the
                                              ///< characters' ragdoll layers out).
};

/// @brief The resolver's ground probes answered by a GPU XPBD world's query batch (both on one device) while it lives.
class GpuGroundProbes
{
public:
    /// @brief Connects @p resolver's probes to @p world (both must outlive it).
    /// @throws AnimationError when @p world is not a GPU XPBD world or @p resolver holds no adaptive characters.
    GpuGroundProbes(GpuAnimationResolver& resolver,
                    physics::PhysicsWorld& world,
                    const GpuGroundProbeDescription& description = {});

    /// @brief Disconnects them (adaptive characters are evaluated on the CPU again). Between steps.
    ~GpuGroundProbes();

    GpuGroundProbes(const GpuGroundProbes&) = delete;
    auto operator=(const GpuGroundProbes&) -> GpuGroundProbes& = delete;

    /// @brief The world's next step waits for @p semaphore to reach @p value: the submission of the frame whose evaluation
    ///        pass wrote the probes. Call between steps, after that submission.
    void before_step(TimelineSemaphoreHandle semaphore,
                     std::uint64_t value) noexcept;

    /// @brief What a frame reading the probes' results waits for (the world's last step): add it to its submission's waits.
    [[nodiscard]] auto results_ready() const noexcept -> TimelineSemaphoreWait;

private:
    GpuAnimationResolver* m_resolver = nullptr;
    physics::gpu_xpbd::GpuWorldServices* m_services = nullptr;
};

} // namespace gfx::animation
