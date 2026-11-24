/// @file physics.cppm
/// @brief The animation libraries' bridge to the physics libraries (`import gfx.animation.physics;`, target
///        gfx::animation_physics, the only animation target that links physics): PhysicsGroundProbe answers the adaptive
///        layers' probes with a physics world's queries (rays as ray_cast(), spheres as shape_cast() of a sphere), between
///        steps, from any number of threads at once.
/// @code
/// gfx::animation::PhysicsGroundProbe ground{world, {.filter = gfx::physics::LayerMask::LAYER_0}};
/// // after world.finish_step(), before the animation update:
/// system.run_probes(ground);
/// @endcode
export module gfx.animation.physics;

import std;
import gfx.core.math;
import gfx.animation;
import gfx.physics.interface;
export import :ragdoll;
export import :active;

export namespace gfx::animation
{

/// @brief How a PhysicsGroundProbe queries its world.
struct PhysicsGroundProbeDescription
{
    physics::QueryEngine engine = physics::QueryEngine::BACKEND; ///< The backend's queries or the abstraction's.
    std::uint64_t layers = ~std::uint64_t{0};                   ///< The layers probes may hit (and with each request's filter):
                                                                ///< leave the characters' ragdoll layers out (a ray down
                                                                ///< through an ankle hits its own leg first).
};

/// @brief Probes answered by a physics world (which must outlive it). A query refused (a step in progress, a failure)
///        reads as no hit, counted.
class PhysicsGroundProbe final : public GroundProbe
{
public:
    explicit PhysicsGroundProbe(const physics::PhysicsWorld& world,
                                PhysicsGroundProbeDescription description = {}) noexcept
        : m_world{&world}
        , m_description{description}
    {
    }

    void cast(std::span<const ProbeRequest> requests,
              std::span<ProbeResult> results) const noexcept override;

    /// @brief Queries the world refused since it was made (a step in progress, a backend failure).
    [[nodiscard]] auto refused() const noexcept -> std::uint64_t
    {
        return m_refused.load(std::memory_order_relaxed);
    }

private:
    const physics::PhysicsWorld* m_world = nullptr;
    PhysicsGroundProbeDescription m_description{};
    mutable std::atomic<std::uint64_t> m_refused{0};
};

} // namespace gfx::animation
