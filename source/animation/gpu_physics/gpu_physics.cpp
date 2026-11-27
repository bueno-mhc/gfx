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

// ===================================================================================================== GpuActiveRagdoll

GpuActiveRagdoll::GpuActiveRagdoll(GpuRagdollFeed& feed,
                                   CharacterHandle character,
                                   RagdollInstance& ragdoll,
                                   const SkeletonView& skeleton,
                                   const ActiveRagdollDescription& description)
    : m_feed{&feed}
    , m_character{character}
    , m_ragdoll{&ragdoll}
    , m_description{description}
{
    // Each part's mass properties, parent part (the nearest ancestor joint a part carries) and muscle, as
    // ActiveRagdollController's.
    const std::uint32_t parts = ragdoll.part_count();
    for (std::uint32_t part = 0; part < parts; ++part)
    {
        std::uint32_t parent = NO_RAGDOLL_PART;
        for (JointIndex joint = skeleton.parents()[ragdoll.skeleton_joint(part)]; joint != NO_PARENT_JOINT && parent == NO_RAGDOLL_PART;
             joint = skeleton.parents()[joint])
        {
            parent = ragdoll.part_of(joint);
        }
        m_parents.push_back(parent);
        const MuscleSettings& muscle = part < description.muscles.size() ? description.muscles[part] : description.default_muscle;
        const physics::MassProperties mass = ragdoll.part_mass_properties(part);
        m_parts.push_back({.mass = mass.mass,
                           .center_of_mass = mass.center_of_mass,
                           .inertia = mass.inertia,
                           .parent = parent,
                           .frequency = muscle.frequency,
                           .damping_ratio = muscle.damping_ratio,
                           .strength = muscle.strength});
    }
    m_sent = m_parts;
    m_strength.assign(parts, 1.0F);
    m_description.muscles = {};
}

GpuActiveRagdoll::~GpuActiveRagdoll()
{
    m_feed->resolver().set_ragdoll_muscles(m_character, {});
}

void
GpuActiveRagdoll::update(float seconds)
{
    // The strengths recover toward 1 while simulated (eased: slow at first), as ActiveRagdollController::compute().
    if (m_ragdoll->simulated() && seconds > 0.0F)
    {
        for (float& strength : m_strength)
        {
            if (strength < 1.0F)
            {
                const float step = (1.0F - m_description.impact_strength) * seconds / std::max(m_description.recovery_time, 1.0e-3F);
                strength = std::min(1.0F, strength + step * (0.5F + strength));
            }
        }
    }
    for (std::size_t part = 0; part < m_parts.size(); ++part)
    {
        m_sent[part].strength = m_parts[part].strength * m_strength[part];
    }
    m_feed->resolver().set_ragdoll_muscles(m_character, {.muscles = m_mode == RagdollMode::ACTIVE,
                                                         .recover = m_recover,
                                                         .seconds = seconds,
                                                         .root_assist_force = m_description.root_assist_force,
                                                         .root_assist_torque = m_description.root_assist_torque,
                                                         .root_position_frequency = m_description.root_position_frequency,
                                                         .root_orientation_frequency = m_description.root_orientation_frequency,
                                                         .gravity = m_description.gravity,
                                                         .muscle_frequency_limit = m_description.muscle_frequency_limit,
                                                         .maximum_angular_speed = m_description.maximum_angular_speed,
                                                         .separation_limit = m_description.separation_limit,
                                                         .separation_steps = m_description.separation_steps,
                                                         .fall_tilt = m_description.fall_tilt,
                                                         .fall_height = m_description.fall_height,
                                                         .parts = m_sent});
    m_recover = false;
}

auto
GpuActiveRagdoll::hit(std::uint32_t part,
                      Vector3 point,
                      Vector3 impulse) -> RagdollHit
{
    // The impulse, then the hit part weakened to the impact strength and its neighbours less by their distance in parts.
    m_ragdoll->apply_hit(part, point, impulse);
    const auto parts = static_cast<std::uint32_t>(m_parents.size());
    for (std::uint32_t other = 0; other < parts && part < parts; ++other)
    {
        std::uint32_t distance = 0;
        bool related = false;
        for (std::uint32_t walk = other, steps = 0; walk != NO_RAGDOLL_PART; walk = m_parents[walk], ++steps)
        {
            if (walk == part)
            {
                distance = steps;
                related = true;
                break;
            }
        }
        for (std::uint32_t walk = part, steps = 0; !related && walk != NO_RAGDOLL_PART; walk = m_parents[walk], ++steps)
        {
            if (walk == other)
            {
                distance = steps;
                related = true;
            }
        }
        if (!related)
        {
            continue;
        }
        const float falloff = std::pow(m_description.impact_falloff, static_cast<float>(distance));
        const float weakened = 1.0F - (1.0F - m_description.impact_strength) * falloff;
        m_strength[other] = std::min(m_strength[other], weakened);
    }
    const float size = length(impulse);
    return {.part = part, .direction = size > 0.0F ? impulse * (1.0F / size) : Vector3{}, .impulse = size};
}

auto
GpuActiveRagdoll::strength(std::uint32_t part) const noexcept -> float
{
    return part < m_strength.size() ? m_strength[part] : 0.0F;
}

void
GpuActiveRagdoll::set_mode(RagdollMode mode) noexcept
{
    m_mode = mode;
}

auto
GpuActiveRagdoll::mode() const noexcept -> RagdollMode
{
    return m_mode == RagdollMode::PASSIVE || report().fallen ? RagdollMode::PASSIVE : RagdollMode::ACTIVE;
}

void
GpuActiveRagdoll::recover() noexcept
{
    m_mode = RagdollMode::ACTIVE;
    m_recover = true;
    std::ranges::fill(m_strength, 1.0F);
}

auto
GpuActiveRagdoll::report() const noexcept -> GpuRagdollReport
{
    return m_feed->resolver().ragdoll_report(m_character);
}

} // namespace gfx::animation
