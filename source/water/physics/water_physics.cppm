/// @file water_physics.cppm
/// @brief The bridge between gfx's water and physics libraries (`import gfx.water.physics;`): WorldWaters puts waters in a physics
///        world of any backend — Box3D, the reference backend, the GPU's, an application's own.
/// @code
/// auto world = physics::create_physics_world({}, physics::PhysicsBackendKind::BOX3D);
/// water::WorldWaters waters{*world, device};
/// auto lake = waters.create_water({.domain = {.minimum_x = -32, .minimum_z = -32, .size_x = 64, .size_z = 64}, .bed = -3.0F});
/// lake->fill({.level = 0.0F});
/// // Every step: what stands in the lake is in its way, the world's dynamic bodies float, sink, drift and make waves.
/// world->step(1.0F / 60.0F);
/// @endcode
export module gfx.water.physics;

import std;
export import gfx.physics.interface;
export import gfx.water;
import gfx.enums;
import gfx.handles;
import gfx.interface;

export namespace gfx::water
{

/// @brief How WorldWaters steps the waters of a world that has none of its own (a GPU world's move in its substeps).
struct WorldWatersDescription
{
    std::uint32_t substeps = WATER_DEFAULT_SUBSTEPS; ///< Of a step (at least 1): how often the waters and the bodies find each other
                                                     ///< again within it.
    std::filesystem::path pipeline_cache_path{};     ///< The file the device's pipeline cache is read from and written to (empty: none).
    std::string debug_name{"water"};                 ///< Names its GPU objects.
};

/// @brief The waters of a physics world: they move inside its steps, whatever simulates it. Its static and kinematic colliders stand in
///        them (WaterDescription::obstacle_layers), its dynamic bodies float in them (WaterCoupling::layers). Triangle meshes and
///        height fields are ground, not in the water's way: bake_bathymetry() makes a bed of them.
///
/// In a GPU world the waters are the world's own (physics::gpu_xpbd::create_water()), on the world's device. In any other they are a
/// Fluid of the world: each of its steps gives the waters its bodies, steps them on the device's first COMPUTE queue (else its
/// first GRAPHICS queue), waits for the GPU, and gives the bodies the forces of the waters. PhysicsWorldDescription::
/// asynchronous_stepping keeps that wait off the application's threads.
///
/// Its functions, and its destructor, are called between steps.
class WorldWaters final : public WaterHost
{
public:
    /// @param world  The world (it outlives this).
    /// @param device The waters' device; a GPU world's (it outlives this).
    /// @throws WaterError if @p description is invalid.
    /// @throws BackendCapabilityError if no queue of @p device computes, or @p world takes no fluid (the null backend's).
    WorldWaters(physics::PhysicsWorld& world,
                Device& device,
                const WorldWatersDescription& description = {});

    /// @brief Takes the waters out of the world; the bodies asleep in them wake. Waters that outlive it throw when they are edited (a GPU
    ///        world's own go on).
    ~WorldWaters() override;

    WorldWaters(const WorldWaters&) = delete;
    WorldWaters(WorldWaters&&) = delete;
    auto operator=(const WorldWaters&) -> WorldWaters& = delete;
    auto operator=(WorldWaters&&) -> WorldWaters& = delete;

    /// @brief A water that moves with the world's steps until it is destroyed.
    /// @throws WaterError if @p description is invalid (every problem named).
    /// @throws BackendCapabilityError if the device lacks what the water needs (each limit with what is required).
    [[nodiscard]] auto create_water(const WaterDescription& description) -> std::unique_ptr<Water> override;

    /// @copydoc WaterHost::wait_before_next_step
    void wait_before_next_step(TimelineSemaphoreHandle semaphore,
                               std::uint64_t value) noexcept override;

    /// @copydoc WaterHost::step_signal
    [[nodiscard]] auto step_signal() const noexcept -> TimelineSemaphoreWait override;

    /// @brief The GPU time the waters took in the world's last step, in seconds; 0 when the queue writes no timestamps. (The time
    ///        the step took for them, waiting included: StepStatistics::phase_seconds of StepPhase::WATER.)
    [[nodiscard]] auto gpu_seconds() const -> double;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace gfx::water
