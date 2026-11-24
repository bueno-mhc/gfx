// Probes through a physics world's queries: a ray as ray_cast(), a sphere as shape_cast() of a sphere of the request's radius
// moved along its direction.
module gfx.animation.physics;

import std;
import gfx.core.math;
import gfx.animation;
import gfx.physics.interface;

namespace gfx::animation
{

void
PhysicsGroundProbe::cast(std::span<const ProbeRequest> requests,
                         std::span<ProbeResult> results) const noexcept
{
    for (std::size_t index = 0; index < requests.size() && index < results.size(); ++index)
    {
        const ProbeRequest& request = requests[index];
        const physics::QueryOptions options{.filter = {.category = physics::ALL_LAYERS,
                                                       .mask = static_cast<physics::LayerMask>(request.filter & m_description.layers)},
                                            .engine = m_description.engine};
        results[index] = {};
        if (request.kind == ProbeKind::RAY || request.radius <= 0.0F)
        {
            const physics::QueryResult<physics::RayHit> hit = m_world->ray_cast({.origin = request.origin, .direction = request.direction}, request.length, options);
            if (hit)
            {
                results[index] = {.hit = true, .point = hit->point, .normal = hit->normal, .distance = hit->distance};
            }
            else if (hit.error().kind != physics::QueryFailureKind::NO_HIT)
            {
                m_refused.fetch_add(1, std::memory_order_relaxed);
            }
            continue;
        }
        try
        {
            // A sphere's shape holds no storage of its own: nothing allocated here.
            const physics::Shape sphere{physics::SphereShape{.radius = request.radius}};
            const physics::QueryResult<physics::ShapeCastHit> hit =
                m_world->shape_cast(sphere, {.position = request.origin}, request.direction * request.length, options);
            if (hit)
            {
                // The sphere's contact; the normal points back toward the probe.
                results[index] = {.hit = true, .point = hit->point, .normal = hit->normal * -1.0F, .distance = hit->fraction * request.length};
            }
            else if (hit.error().kind != physics::QueryFailureKind::NO_HIT)
            {
                m_refused.fetch_add(1, std::memory_order_relaxed);
            }
        }
        catch (...)
        {
            m_refused.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

} // namespace gfx::animation
