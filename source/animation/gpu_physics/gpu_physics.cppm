/// @file gpu_physics.cppm
/// @brief The animation's GPU resolver and the GPU physics backend together (`import gfx.animation.gpu_physics;`, target
///        gfx::animation_gpu_physics): the one place both meet (docs/animation-gpu-design.md D8). GpuGroundProbes connects
///        the resolver's ground probes to a GPU XPBD world's query batch, so that GPU_EVALUATION characters with adaptive
///        layers are adapted on the GPU — their probes written by the evaluation pass from their final poses, answered by the
///        world at the end of its next step, read by the next evaluation pass —, with no CPU work and no readback.
///        GpuRagdollFeed connects the resolver's ragdoll feed to the world's body feed (AG5): the evaluation pass writes each
///        ragdoll's kinematic targets from its character's evaluated pose, the world drives the bodies at the start of its next
///        step and exports their states at its end, the next pass blends them into the shown pose — no CPU ragdoll work per
///        frame; activating a ragdoll makes its bodies dynamic where they are. GpuActiveRagdoll makes one active (AG6): the
///        evaluation pass runs ActiveRagdollController's muscles, root assist, guards and fall from the bodies' states and writes
///        their forces, torques, clamps and resets into the feed — the hits' weakening and recovery stay here (a few floats a
///        frame).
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
import gfx.animation.physics;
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

/// @brief The resolver's GPU ragdolls driven through a GPU XPBD world's body feed (both on one device) while it lives: each
///        added ragdoll's kinematic bodies follow its character's GPU-evaluated pose (RagdollInstance::follow() on the GPU), its
///        bodies' states, exported at the end of every step, are blended into the shown pose (read_pose() and
///        RagdollBlendController::blend() on the GPU). Frames as GpuGroundProbes' (the same waits: one call of before_step() on
///        either names the frame).
class GpuRagdollFeed
{
public:
    /// @brief Connects @p resolver's ragdoll feed to @p world (both must outlive it).
    /// @throws AnimationError when @p world is not a GPU XPBD world or @p resolver holds no ragdoll parts.
    GpuRagdollFeed(GpuAnimationResolver& resolver,
                   physics::PhysicsWorld& world);

    /// @brief Disconnects them (the ragdolls stay where they are). Between steps.
    ~GpuRagdollFeed();

    GpuRagdollFeed(const GpuRagdollFeed&) = delete;
    auto operator=(const GpuRagdollFeed&) -> GpuRagdollFeed& = delete;

    /// @brief GPU_EVALUATION @p character drives @p ragdoll (built in this feed's world, kinematic) from its next update on.
    ///        @return false when the resolver's feed has no room for its parts.
    /// @throws AnimationError when @p character is not GPU-evaluable or the ragdoll's joints are not its skeleton's.
    auto add(CharacterHandle character,
             const RagdollInstance& ragdoll) -> bool;

    /// @brief @p character no longer drives a ragdoll (its bodies stay as they are).
    void remove(CharacterHandle character) noexcept;

    /// @brief Makes @p character's @p ragdoll dynamic where its bodies are, moving as they moved following the animation
    ///        (RagdollInstance::activate_in_place()); its entries then only name its bodies. Between steps.
    void activate(CharacterHandle character,
                  RagdollInstance& ragdoll);

    /// @brief Makes @p character's @p ragdoll kinematic again, following its pose. Between steps.
    void deactivate(CharacterHandle character,
                    RagdollInstance& ragdoll);

    /// @brief @p character's shown pose moves toward its ragdoll's bodies by @p blend's weight × each part joint's weight.
    void set_blend(CharacterHandle character,
                   const RagdollInstance& ragdoll,
                   const RagdollBlendController& blend) noexcept;

    /// @brief The world's next step waits for @p semaphore to reach @p value: the submission of the frame whose evaluation
    ///        pass wrote the feed's entries. Call between steps, after that submission.
    void before_step(TimelineSemaphoreHandle semaphore,
                     std::uint64_t value) noexcept;

    /// @brief What a frame reading the bodies' states waits for (the world's last step): add it to its submission's waits.
    [[nodiscard]] auto results_ready() const noexcept -> TimelineSemaphoreWait;

    /// @brief The resolver it feeds.
    [[nodiscard]] auto resolver() const noexcept -> GpuAnimationResolver&
    {
        return *m_resolver;
    }

private:
    GpuAnimationResolver* m_resolver = nullptr;
    physics::gpu_xpbd::GpuWorldServices* m_services = nullptr;
};

/// @brief An active ragdoll on the GPU (ActiveRagdollController's counterpart): its muscles, root assist, guards and fall run
///        by the evaluation pass while its bodies are simulated; the hits' weakening and recovery and the game's mode here.
class GpuActiveRagdoll
{
public:
    /// @brief @p character's @p ragdoll (added to @p feed) with the muscles of @p description, for @p skeleton (all must outlive
    ///        it).
    GpuActiveRagdoll(GpuRagdollFeed& feed,
                     CharacterHandle character,
                     RagdollInstance& ragdoll,
                     const SkeletonView& skeleton,
                     const ActiveRagdollDescription& description = {});

    /// @brief Passive again (its muscles no longer sent).
    ~GpuActiveRagdoll();

    GpuActiveRagdoll(const GpuActiveRagdoll&) = delete;
    auto operator=(const GpuActiveRagdoll&) -> GpuActiveRagdoll& = delete;

    /// @brief Before the system's update of a frame whose step lasts @p seconds: the strengths recover (while simulated) and the
    ///        muscles' settings go to the resolver.
    void update(float seconds);

    /// @brief A hit: the impulse on @p part at @p point, the part and its neighbours weakened (recovering over the recovery
    ///        time), as ActiveRagdollController::hit().
    auto hit(std::uint32_t part,
             Vector3 point,
             Vector3 impulse) -> RagdollHit;

    /// @brief The strength multiplier of @p part now (1: full).
    [[nodiscard]] auto strength(std::uint32_t part) const noexcept -> float;

    /// @brief Muscles on (ACTIVE) or limp (PASSIVE).
    void set_mode(RagdollMode mode) noexcept;

    /// @brief PASSIVE once set so or once the GPU reported a fall.
    [[nodiscard]] auto mode() const noexcept -> RagdollMode;

    /// @brief Gets up from a fall: ACTIVE, full strength, the fall forgotten on the GPU.
    void recover() noexcept;

    /// @brief What the GPU's last read-back frame of its muscles did.
    [[nodiscard]] auto report() const noexcept -> GpuRagdollReport;

private:
    GpuRagdollFeed* m_feed = nullptr;
    CharacterHandle m_character{};
    RagdollInstance* m_ragdoll = nullptr;
    ActiveRagdollDescription m_description{};
    std::vector<GpuMusclePart> m_parts{};    ///< Mass properties, parents, muscles (strengths at full).
    std::vector<GpuMusclePart> m_sent{};     ///< The parts as sent (strengths weakened).
    std::vector<std::uint32_t> m_parents{};
    std::vector<float> m_strength{};
    RagdollMode m_mode = RagdollMode::ACTIVE;
    bool m_recover = false;
};

} // namespace gfx::animation
