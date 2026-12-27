// WorldWaters: the world's own waters when it has some (a GPU world), else a WaterSimulation driven by a Fluid of the world: in
// each step, the bodies and colliders the world lists, told to the simulation (what changed of them), and its forces, given back.
module;

#include <gfx/profiler.hpp>

module gfx.water.physics;

import std;
import gfx.core.math;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.physics.enums;
import gfx.physics.handles;
import gfx.physics.interface;
import gfx.physics.shapes;
import gfx.physics.world;
import gfx.profiler;
import gfx.water;

namespace gfx::water
{

using physics::BodyKind;
using physics::ColliderHandle;
using physics::CompoundChild;
using physics::CompoundShape;
using physics::FluidBody;
using physics::FluidCollider;
using physics::FluidLoad;
using physics::FluidStep;
using physics::LayerMask;
using physics::MotionLock;
using physics::PhysicsWorld;
using physics::RigidBodyHandle;
using physics::Shape;

namespace
{

/// A convex shape, or a compound of them only.
[[nodiscard]] auto
is_solid(const Shape& shape) -> bool
{
    if (const auto* compound = shape.get_if<CompoundShape>())
    {
        return std::ranges::all_of(compound->children(), [](const CompoundChild& child) { return is_solid(*child.shape); });
    }
    return shape.is_convex();
}

/// Appends @p shape at @p pose to @p parts, or what is solid of it: triangle meshes and height fields enclose no volume.
void
append_solids(const std::shared_ptr<const Shape>& shape,
              const Transform& pose,
              LayerMask layers,
              std::vector<WaterBodyPart>& parts)
{
    if (is_solid(*shape))
    {
        parts.push_back({.shape = shape, .pose = pose, .layers = layers});
        return;
    }
    if (const auto* compound = shape->get_if<CompoundShape>())
    {
        for (const CompoundChild& child : compound->children())
        {
            append_solids(child.shape, pose * child.pose, layers, parts);
        }
    }
}

[[nodiscard]] auto
same_part(const WaterBodyPart& first,
          const WaterBodyPart& second) noexcept -> bool
{
    return first.shape == second.shape && first.pose == second.pose && first.layers == second.layers;
}

/// Whether two bodies are the same but for how they move.
[[nodiscard]] auto
same_body(const WaterBodyDescription& first,
          const WaterBodyDescription& second) noexcept -> bool
{
    return first.body == second.body && std::ranges::equal(first.parts, second.parts, same_part) && first.mass.mass == second.mass.mass &&
           first.mass.center_of_mass == second.mass.center_of_mass && first.mass.inertia == second.mass.inertia && first.gravity_scale == second.gravity_scale &&
           first.locks == second.locks;
}

/// The waters of a world without its own.
class WorldFluid final : public physics::Fluid
{
public:
    WorldFluid(Device& device,
               const WorldWatersDescription& description)
        : m_simulation{device, {.substeps = description.substeps, .pipeline_cache_path = description.pipeline_cache_path, .debug_name = description.debug_name}}
    {
    }

    [[nodiscard]] auto simulation() noexcept -> WaterSimulation&
    {
        return m_simulation;
    }

    void act(const FluidStep& step,
             std::vector<FluidLoad>& loads) override
    {
        m_acted = m_simulation.water_count() > 0;
        if (!m_acted)
        {
            return;
        }
        if (step.layout != m_layout)
        {
            PROFILE_SCOPE("Water: list the world's bodies");
            m_layout = 0; // (until it is done: a body refused is met again in the next step)
            list_bodies(step);
            list_obstacles(step);
            m_layout = step.layout;
        }

        // The water knows a gravity that pulls down; what is left of the world's is a force on each body.
        const float down = std::max(-step.gravity.y, 0.0F);
        const Vector3 aside = step.gravity + Vector3{0.0F, down, 0.0F};
        m_simulation.set_gravity(down);
        for (const Floating& floating : m_floating)
        {
            const FluidBody& body = step.bodies[floating.place];
            m_simulation.move_body(floating.handle, {.state = body.state, .force = body.force + body.mass.mass * body.gravity_scale * aside, .torque = body.torque});
        }
        for (Standing& standing : m_standing)
        {
            // (What stands still may have been put elsewhere.)
            const FluidBody& body = step.bodies[standing.place];
            const Transform pose = body.state.pose * standing.part.pose;
            if (standing.kinematic || pose != standing.pose)
            {
                const Vector3 velocity = body.state.linear_velocity + cross(body.state.angular_velocity, pose.position - body.state.pose.position);
                m_simulation.move_obstacle(standing.handle, pose, velocity);
                standing.pose = pose;
            }
        }

        m_simulation.step(step.seconds);
        for (const Floating& floating : m_floating)
        {
            const WaterBodyLoad load = m_simulation.body_load(floating.handle);
            if (load.wake || load.added_mass > 0.0F || load.force != Vector3{} || load.torque != Vector3{})
            {
                // The water that moves with it is the world's to move: the force without its reaction (as the body answered what it was
                // told of), and its mass.
                const FluidBody& body = step.bodies[floating.place];
                const float share = load.added_mass / body.mass.mass;
                loads.push_back({.body = floating.description.body,
                                 .force = (1.0F + share) * load.force + share * (body.force + (body.mass.mass * body.gravity_scale) * step.gravity),
                                 .torque = (1.0F + share) * load.torque + share * body.torque,
                                 .added_mass = load.added_mass,
                                 .wake = load.wake});
            }
        }
    }

    [[nodiscard]] auto gpu_seconds() const noexcept -> double
    {
        return m_acted ? m_simulation.gpu_seconds() : 0.0;
    }

private:
    /// A dynamic body in the simulation.
    struct Floating
    {
        WaterBodyDescription description{};
        WaterBodyHandle handle{};
        std::size_t place = 0; ///< Among FluidStep::bodies.
    };

    /// A solid part of a static or kinematic collider in the simulation.
    struct Standing
    {
        ColliderHandle collider{};
        WaterBodyPart part{}; ///< (In its body's frame.)
        bool kinematic = false;
        WaterObstacleHandle handle{};
        std::size_t place = 0; ///< Of its body, among FluidStep::bodies.
        Transform pose{};      ///< Where the simulation has it.
    };

    /// The colliders of @p step whose body is dynamic, or not, with the place of that body.
    template<class Visitor>
    void visit_colliders(const FluidStep& step,
                         bool dynamic,
                         Visitor&& visitor)
    {
        m_places.clear();
        for (std::size_t place = 0; place < step.bodies.size(); ++place)
        {
            m_places.emplace(step.bodies[place].body, place);
        }
        for (const FluidCollider& collider : step.colliders)
        {
            const auto place = m_places.find(collider.body);
            if (place != m_places.end() && collider.shape != nullptr && (step.bodies[place->second].kind == BodyKind::DYNAMIC) == dynamic)
            {
                visitor(collider, place->second);
            }
        }
    }

    void list_bodies(const FluidStep& step)
    {
        // The bodies there are, in slot order.
        std::map<std::size_t, WaterBodyDescription> found;
        visit_colliders(step, true, [&](const FluidCollider& collider, std::size_t place) { append_solids(collider.shape, collider.pose, collider.layers, found[place].parts); });
        std::unordered_map<RigidBodyHandle, Floating> known;
        for (Floating& floating : m_floating)
        {
            known.emplace(floating.description.body, std::move(floating));
        }
        m_floating.clear();
        for (auto& [place, description] : found)
        {
            const FluidBody& body = step.bodies[place];
            if (description.parts.empty() || body.mass.mass <= 0.0F)
            {
                continue;
            }
            description.mass = body.mass;
            description.gravity_scale = body.gravity_scale;
            description.locks = body.locks;
            description.body = body.body;
            if (determinant(body.mass.inertia) < std::numeric_limits<float>::min())
            {
                // (Nothing turns it.)
                description.mass.inertia = Matrix3::identity() * body.mass.mass;
                description.locks = description.locks | MotionLock::ANGULAR_X | MotionLock::ANGULAR_Y | MotionLock::ANGULAR_Z;
            }

            // Those that are what they were stay (asleep, they are known by what the water did to them); the others are made anew.
            const auto before = known.find(body.body);
            if (before != known.end() && same_body(before->second.description, description))
            {
                m_floating.push_back(std::move(before->second));
                m_floating.back().place = place;
                known.erase(before);
                continue;
            }
            m_floating.push_back({.description = std::move(description), .place = place});
        }
        for (const auto& [body, floating] : known)
        {
            if (floating.handle)
            {
                m_simulation.remove_body(floating.handle);
            }
        }
        for (Floating& floating : m_floating)
        {
            if (!floating.handle)
            {
                WaterBodyDescription description = floating.description;
                description.state = step.bodies[floating.place].state;
                floating.handle = m_simulation.add_body(description);
            }
        }
    }

    void list_obstacles(const FluidStep& step)
    {
        std::vector<Standing> found;
        std::vector<WaterBodyPart> parts;
        visit_colliders(step, false, [&](const FluidCollider& collider, std::size_t place) {
            parts.clear();
            append_solids(collider.shape, collider.pose, collider.layers, parts);
            for (const WaterBodyPart& part : parts)
            {
                found.push_back({.collider = collider.collider, .part = part, .kinematic = step.bodies[place].kind == BodyKind::KINEMATIC, .place = place});
            }
        });

        // Those that are what they were stay (both lists are in the colliders' order, a collider's parts in the shape's).
        std::unordered_multimap<ColliderHandle, std::size_t> known;
        for (std::size_t standing = 0; standing < m_standing.size(); ++standing)
        {
            known.emplace(m_standing[standing].collider, standing);
        }
        for (Standing& standing : found)
        {
            const auto [first, last] = known.equal_range(standing.collider);
            const auto before = std::ranges::find_if(first, last, [&](const auto& entry) {
                const Standing& other = m_standing[entry.second];
                return other.kinematic == standing.kinematic && same_part(other.part, standing.part);
            });
            if (before != last)
            {
                standing.handle = std::exchange(m_standing[before->second].handle, {});
                standing.pose = m_standing[before->second].pose;
                known.erase(before);
            }
        }
        for (const Standing& standing : m_standing)
        {
            if (standing.handle)
            {
                m_simulation.remove_obstacle(standing.handle);
            }
        }
        m_standing = std::move(found);
        for (Standing& standing : m_standing)
        {
            if (!standing.handle)
            {
                standing.pose = step.bodies[standing.place].state.pose * standing.part.pose;
                standing.handle = m_simulation.add_obstacle({.shape = standing.part.shape, .pose = standing.pose, .kinematic = standing.kinematic, .layers = standing.part.layers});
            }
        }
    }

    WaterSimulation m_simulation;
    std::uint64_t m_layout = 0;                                  ///< The FluidStep::layout the lists are of (0: none).
    std::vector<Floating> m_floating{};                          ///< In the bodies' order.
    std::vector<Standing> m_standing{};                          ///< In the colliders' order.
    std::unordered_map<RigidBodyHandle, std::size_t> m_places{}; ///< Of the step's bodies.
    bool m_acted = false;                                        ///< In the last step.
};

/// The waters of @p world's own backend, or null.
[[nodiscard]] auto
own_waters(PhysicsWorld& world) noexcept -> WaterHost*
{
    if (auto* host = dynamic_cast<WaterHost*>(&world))
    {
        return host;
    }
    auto* stepped = dynamic_cast<physics::SteppedWorld*>(&world);
    return stepped != nullptr ? dynamic_cast<WaterHost*>(&stepped->world_backend()) : nullptr;
}

} // namespace

struct WorldWaters::State
{
    PhysicsWorld& world;
    WaterHost* own = nullptr;             ///< The world's, or null:
    std::shared_ptr<WorldFluid> fluid{};  ///< this then.
};

WorldWaters::WorldWaters(PhysicsWorld& world,
                         Device& device,
                         const WorldWatersDescription& description)
    : m_state{std::make_unique<State>(State{.world = world, .own = own_waters(world)})}
{
    if (m_state->own == nullptr)
    {
        m_state->fluid = std::make_shared<WorldFluid>(device, description);
        world.add_fluid(m_state->fluid);
    }
}

WorldWaters::~WorldWaters() = default;

auto
WorldWaters::create_water(const WaterDescription& description) -> std::unique_ptr<Water>
{
    return m_state->own != nullptr ? m_state->own->create_water(description) : m_state->fluid->simulation().create_water(description);
}

void
WorldWaters::wait_before_next_step(TimelineSemaphoreHandle semaphore,
                                   std::uint64_t value) noexcept
{
    WaterHost& host = m_state->own != nullptr ? *m_state->own : m_state->fluid->simulation();
    host.wait_before_next_step(semaphore, value);
}

auto
WorldWaters::step_signal() const noexcept -> TimelineSemaphoreWait
{
    const WaterHost& host = m_state->own != nullptr ? *m_state->own : m_state->fluid->simulation();
    return host.step_signal();
}

auto
WorldWaters::gpu_seconds() const -> double
{
    return m_state->own != nullptr ? m_state->world.statistics().phase_seconds[std::to_underlying(physics::StepPhase::WATER)] : m_state->fluid->gpu_seconds();
}

} // namespace gfx::water
