// GpuGroundProbes: the resolver's probe buffers registered as a GPU world's query batch, its filter given to the resolver.
module gfx.animation.gpu_physics;

import std;
import gfx.handles;
import gfx.interface;
import gfx.animation;
import gfx.animation.gpu;
import gfx.physics.interface;
import gfx.physics.gpu_xpbd;

namespace gfx::animation
{

GpuGroundProbes::GpuGroundProbes(GpuAnimationResolver& resolver,
                                 physics::PhysicsWorld& world,
                                 const GpuGroundProbeDescription& description)
    : m_resolver{&resolver}
    , m_services{physics::gpu_xpbd::gpu_world_services(world)}
{
    // A GPU XPBD world and a resolver with probe buffers; the filter as the CPU's probes make it (every category, the layers as
    // the mask).
    std::vector<std::string> problems;
    if (m_services == nullptr)
    {
        problems.emplace_back("the world is not a GPU XPBD world (gfx::physics::gpu_xpbd::create_physics_world())");
    }
    const GpuProbeBuffers buffers = resolver.probe_buffers();
    if (buffers.requests == nullptr)
    {
        problems.emplace_back("the resolver holds no adaptive characters (GpuAnimationResolverDescription::adaptive_characters)");
    }
    if (!problems.empty())
    {
        throw AnimationError({.subsystem = AnimationSubsystem::ADAPTIVE_MOVEMENT,
                              .operation = "GpuGroundProbes::GpuGroundProbes",
                              .problems = std::move(problems),
                              .suggestion = "make the world on the resolver's device with gpu_xpbd::create_physics_world(description, device)"});
    }
    m_services->set_query_batch({.requests = buffers.requests, .results = buffers.results, .capacity = buffers.capacity});
    resolver.connect_probes({0xFFFFFFFFU, 0xFFFFFFFFU, static_cast<std::uint32_t>(description.layers), static_cast<std::uint32_t>(description.layers >> 32U)}, 0);
}

GpuGroundProbes::~GpuGroundProbes()
{
    m_resolver->disconnect_probes();
    try
    {
        m_services->set_query_batch({});
    }
    catch (...)
    {
        // A batch of no request is always accepted.
    }
}

void
GpuGroundProbes::before_step(TimelineSemaphoreHandle semaphore,
                             std::uint64_t value) noexcept
{
    m_services->wait_before_next_step(semaphore, value);
}

auto
GpuGroundProbes::results_ready() const noexcept -> TimelineSemaphoreWait
{
    return m_services->step_signal();
}

} // namespace gfx::animation
