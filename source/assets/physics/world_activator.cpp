// PhysicsCellActivator: world cells' collision shapes as static bodies and colliders in a physics world (see physics.cppm).
module gfx.assets.physics;

import std;
import gfx.core.errors;

namespace gfx::assets
{

namespace
{

/// Whether @p scale is 1 on every axis (within what cooking and quantization leave).
[[nodiscard]] auto
unit_scale(const std::array<float, 3>& scale) noexcept -> bool
{
    return std::ranges::all_of(scale, [](float value) { return std::abs(value - 1.0F) <= 1.0e-4F; });
}

} // namespace

/// A cell's body and colliders.
struct CellBodies
{
    WorldPosition corner{};
    std::unique_ptr<physics::RigidBody> body{};
    std::vector<std::unique_ptr<physics::Collider>> colliders{};
    std::vector<std::uint32_t> instances{}; ///< Each collider's instance.
    std::uint32_t next_instance = 0;        ///< The next instance to visit while activating.
};

struct PhysicsCellActivator::State
{
    PhysicsCellActivatorDescription description{};
    std::unordered_map<std::uint32_t, CellBodies> cells{};
    std::unordered_map<physics::RigidBodyHandle, std::uint32_t> body_cells{}; ///< Each body's cell.
    PhysicsCellActivatorStatistics statistics{};

    /// The body's pose for a cell at @p corner.
    [[nodiscard]] auto body_pose(const WorldPosition& corner) const noexcept -> Transform
    {
        return Transform{.position = relative_position(corner, description.origin, description.cell_size)};
    }
};

PhysicsCellActivator::PhysicsCellActivator(PhysicsCellActivatorDescription description)
    : m_state{std::make_unique<State>()}
{
    // Every problem at once.
    std::vector<std::string> problems;
    if (description.manager == nullptr)
    {
        problems.emplace_back("no manager");
    }
    if (description.world == nullptr)
    {
        problems.emplace_back("no physics world");
    }
    if (!std::isfinite(description.cell_size) || description.cell_size <= 0.0F)
    {
        problems.push_back(std::format("the cell size {} is not positive and finite", description.cell_size));
    }
    if (!problems.empty())
    {
        throw AssetManagerError({.subsystem = AssetSubsystem::PHYSICS,
                                 .operation = "PhysicsCellActivator::PhysicsCellActivator",
                                 .problems = std::move(problems),
                                 .suggestion = "give the manager, the physics world and the streamed world's cell size"});
    }
    description.origin = normalized_position(description.origin, description.cell_size);
    m_state->description = std::move(description);
}

PhysicsCellActivator::~PhysicsCellActivator()
{
    // Colliders before their bodies.
    for (auto& [index, bodies] : m_state->cells)
    {
        bodies.colliders.clear();
        bodies.body.reset();
    }
}

auto
PhysicsCellActivator::activate(const StreamedCell& cell,
                               const ActivationBudget& budget) -> bool
{
    State& state = *m_state;
    const PhysicsCellActivatorDescription& description = state.description;
    CellBodies& bodies = state.cells[cell.index];
    if (!bodies.body)
    {
        // The cell's static body at its corner (its colliders are placed from it).
        bodies.corner = cell.corner;
        bodies.body = description.world->create_rigid_body(
            physics::RigidBodyDescription{.kind = physics::BodyKind::STATIC, .pose = state.body_pose(cell.corner), .user_data = cell.index});
        state.body_cells.emplace(bodies.body->handle(), cell.index);
        ++state.statistics.cells;
    }
    if (cell.manifest == nullptr)
    {
        return true;
    }
    const WorldCellView& manifest = *cell.manifest;
    while (bodies.next_instance < manifest.instance_count())
    {
        // One instance a unit of work: its collider, if it has a usable collision shape.
        const std::uint32_t index = bodies.next_instance++;
        const WorldInstance instance = manifest.instance(index);
        if (instance.collision != WORLD_NO_ASSET)
        {
            const AssetHandle<PhysicsAsset> handle =
                instance.collision < cell.assets.size() ? description.manager->handle_as<PhysicsAsset>(cell.assets[instance.collision].handle()) : AssetHandle<PhysicsAsset>{};
            const PhysicsAsset* asset = handle ? &description.manager->get(handle) : nullptr;
            if (!unit_scale(instance.scale))
            {
                ++state.statistics.scaled;
            }
            else if (asset == nullptr || !asset->shape)
            {
                ++state.statistics.missing_shapes;
            }
            else
            {
                const Transform pose{
                    .position = Vector3{.x = instance.translation[0], .y = instance.translation[1], .z = instance.translation[2]},
                    .orientation = Quaternion{.x = instance.rotation[0], .y = instance.rotation[1], .z = instance.rotation[2], .w = instance.rotation[3]}};
                bodies.colliders.push_back(bodies.body->add_collider(physics::ColliderDescription{.shape = asset->shape,
                                                                                                  .pose = pose,
                                                                                                  .material = description.material,
                                                                                                  .filter = description.filter,
                                                                                                  .contact_events = description.contact_events,
                                                                                                  .user_data = world_instance_user_data(cell.index, index)}));
                bodies.instances.push_back(index);
                ++state.statistics.created;
                ++state.statistics.colliders;
            }
        }
        if (budget.expired())
        {
            break;
        }
    }
    return bodies.next_instance >= manifest.instance_count();
}

auto
PhysicsCellActivator::deactivate(const StreamedCell& cell,
                                 const ActivationBudget& budget) -> bool
{
    State& state = *m_state;
    const auto found = state.cells.find(cell.index);
    if (found == state.cells.end())
    {
        return true;
    }
    CellBodies& bodies = found->second;
    while (!bodies.colliders.empty())
    {
        // One collider a unit of work, the last made first.
        bodies.colliders.pop_back();
        bodies.instances.pop_back();
        ++state.statistics.destroyed;
        --state.statistics.colliders;
        if (budget.expired() && !bodies.colliders.empty())
        {
            return false;
        }
    }
    if (bodies.body)
    {
        state.body_cells.erase(bodies.body->handle());
        bodies.body.reset();
    }
    --state.statistics.cells;
    state.cells.erase(found);
    return true;
}

void
PhysicsCellActivator::rebase(const WorldPosition& origin)
{
    State& state = *m_state;
    state.description.origin = normalized_position(origin, state.description.cell_size);
    for (auto& [index, bodies] : state.cells)
    {
        if (bodies.body)
        {
            bodies.body->set_pose(state.body_pose(bodies.corner));
        }
    }
}

auto
PhysicsCellActivator::origin() const noexcept -> const WorldPosition&
{
    return m_state->description.origin;
}

auto
PhysicsCellActivator::cell_body(std::uint32_t index) const noexcept -> physics::RigidBodyHandle
{
    const auto found = m_state->cells.find(index);
    return found == m_state->cells.end() || !found->second.body ? physics::RigidBodyHandle{} : found->second.body->handle();
}

auto
PhysicsCellActivator::instance_of(physics::RigidBodyHandle body,
                                  physics::ColliderHandle collider) const -> std::optional<CellInstance>
{
    // The body's cell, then the collider among the cell's.
    const auto cell = m_state->body_cells.find(body);
    if (cell == m_state->body_cells.end())
    {
        return std::nullopt;
    }
    const CellBodies& bodies = m_state->cells.at(cell->second);
    for (std::size_t index = 0; index < bodies.colliders.size(); ++index)
    {
        if (bodies.colliders[index]->handle() == collider)
        {
            return CellInstance{.cell = cell->second, .instance = bodies.instances[index]};
        }
    }
    return std::nullopt;
}

void
PhysicsCellActivator::visit_colliders(const std::function<void(std::uint32_t, const physics::RigidBody&, const physics::Collider&)>& visitor) const
{
    for (const auto& [cell, bodies] : m_state->cells)
    {
        if (bodies.body == nullptr)
        {
            continue;
        }
        for (const std::unique_ptr<physics::Collider>& collider : bodies.colliders)
        {
            visitor(cell, *bodies.body, *collider);
        }
    }
}

auto
PhysicsCellActivator::statistics() const noexcept -> PhysicsCellActivatorStatistics
{
    return m_state->statistics;
}

} // namespace gfx::assets
