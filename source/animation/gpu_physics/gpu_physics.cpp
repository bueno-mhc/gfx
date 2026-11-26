// GpuGroundProbes: the resolver's probe buffers registered as a GPU world's query batch, its filter given to the resolver.
module gfx.animation.gpu_physics;

import std;
import gfx.handles;
import gfx.interface;
import gfx.animation;
import gfx.animation.gpu;
import gfx.animation.physics;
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

// ===================================================================================================== GpuRagdollFeed

GpuRagdollFeed::GpuRagdollFeed(GpuAnimationResolver& resolver,
                               physics::PhysicsWorld& world)
    : m_resolver{&resolver}
    , m_services{physics::gpu_xpbd::gpu_world_services(world)}
{
    // A GPU XPBD world and a resolver with a feed: the feed's buffers become the world's body feed.
    std::vector<std::string> problems;
    if (m_services == nullptr)
    {
        problems.emplace_back("the world is not a GPU XPBD world (gfx::physics::gpu_xpbd::create_physics_world())");
    }
    const GpuFeedBuffers buffers = resolver.feed_buffers();
    if (buffers.entries == nullptr)
    {
        problems.emplace_back("the resolver holds no ragdoll parts (GpuAnimationResolverDescription::ragdoll_parts)");
    }
    if (!problems.empty())
    {
        throw AnimationError({.subsystem = AnimationSubsystem::RAGDOLL,
                              .operation = "GpuRagdollFeed::GpuRagdollFeed",
                              .problems = std::move(problems),
                              .suggestion = "make the world on the resolver's device with gpu_xpbd::create_physics_world(description, device)"});
    }
    m_services->set_body_feed({.entries = buffers.entries, .states = buffers.states, .capacity = buffers.capacity});
}

GpuRagdollFeed::~GpuRagdollFeed()
{
    try
    {
        m_services->set_body_feed({});
    }
    catch (...)
    {
        // A feed of no body is always accepted.
    }
}

auto
GpuRagdollFeed::add(CharacterHandle character,
                    const RagdollInstance& ragdoll) -> bool
{
    // Each part's joint, its body's slot in the world, its center of mass as a dynamic body.
    std::array<GpuRagdollPart, MAXIMUM_RAGDOLL_PARTS> parts{};
    const std::uint32_t count = std::min(ragdoll.part_count(), MAXIMUM_RAGDOLL_PARTS);
    for (std::uint32_t part = 0; part < count; ++part)
    {
        parts[part] = {.joint = ragdoll.skeleton_joint(part),
                       .body_slot = m_services->body_slot(ragdoll.body(part).handle()),
                       .center_of_mass = ragdoll.part_center_of_mass(part)};
    }
    if (!m_resolver->register_ragdoll(character, std::span{parts}.first(count)))
    {
        return false;
    }
    m_resolver->set_ragdoll_simulated(character, ragdoll.simulated());
    return true;
}

void
GpuRagdollFeed::remove(CharacterHandle character) noexcept
{
    m_resolver->release_ragdoll(character);
}

void
GpuRagdollFeed::activate(CharacterHandle character,
                         RagdollInstance& ragdoll)
{
    ragdoll.activate_in_place();
    m_resolver->set_ragdoll_simulated(character, true);
}

void
GpuRagdollFeed::deactivate(CharacterHandle character,
                           RagdollInstance& ragdoll)
{
    ragdoll.deactivate();
    m_resolver->set_ragdoll_simulated(character, false);
}

void
GpuRagdollFeed::set_blend(CharacterHandle character,
                          const RagdollInstance& ragdoll,
                          const RagdollBlendController& blend) noexcept
{
    std::array<float, MAXIMUM_RAGDOLL_PARTS> weights{};
    const std::uint32_t count = std::min(ragdoll.part_count(), MAXIMUM_RAGDOLL_PARTS);
    for (std::uint32_t part = 0; part < count; ++part)
    {
        weights[part] = blend.joint_weight(ragdoll.skeleton_joint(part));
    }
    m_resolver->set_ragdoll_blend(character, blend.weight(), std::span{weights}.first(count));
}

void
GpuRagdollFeed::before_step(TimelineSemaphoreHandle semaphore,
                            std::uint64_t value) noexcept
{
    m_services->wait_before_next_step(semaphore, value);
}

auto
GpuRagdollFeed::results_ready() const noexcept -> TimelineSemaphoreWait
{
    return m_services->step_signal();
}

} // namespace gfx::animation
