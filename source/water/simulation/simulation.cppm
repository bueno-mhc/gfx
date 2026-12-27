/// @file simulation.cppm
/// @brief Waters on their own (exported by gfx.water): WaterSimulation steps them on a device's queue, with no physics world.
/// @code
/// water::WaterSimulation simulation{device};          // any device of gfx, whatever its backend
/// auto lake = simulation.create_water({.domain = {.size_x = 64, .size_z = 64}, .bed = -2.0F});
/// lake->fill({.level = 0.0F});
/// const auto gate = simulation.add_obstacle({.shape = physics::make_shape(physics::BoxShape{.half_extents = {4, 2, 0.1F}}),
///                                            .pose = {.position = {32, 0, 32}}, .kinematic = true});
/// simulation.move_obstacle(gate, {.position = {32, 1.5F, 32}});
/// simulation.step(1.0F / 60.0F);                      // records, submits and waits
/// @endcode
export module gfx.water:simulation;

import std;
import gfx.core.math;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.water.enums;
import gfx.water.handles;
import gfx.physics.enums;
import gfx.physics.shapes;
import :water;

export namespace gfx::water
{

/// @brief How a WaterSimulation steps.
struct WaterSimulationDescription
{
    float gravity = physics::STANDARD_GRAVITY;                     ///< Downward, in m/s².
    std::uint32_t substeps = WATER_DEFAULT_SUBSTEPS;      ///< Of a step (at least 1): the water takes one update in each, or more when it
                                                          ///< is fast for its cells.
    std::filesystem::path pipeline_cache_path{};          ///< The file the device's pipeline cache is read from and written to
                                                          ///< (empty: none). What steps first on a device names it.
    std::string debug_name{"water"};                      ///< Names its GPU objects.
};

/// @brief Something solid that stands in the waters of a WaterSimulation: a rock, a pier, a wall, a gate.
struct WaterObstacleDescription
{
    std::shared_ptr<const physics::Shape> shape{};        ///< Convex, or a compound of convex shapes only. (Ground is a bed:
                                                          ///< Water::set_bathymetry().)
    Transform pose{};                                     ///< Where.
    bool kinematic = false;                               ///< It moves through the water (a gate, a ship told where to go): it raises the
                                                          ///< bed to a little above the water at most.
    physics::LayerMask layers = physics::LayerMask::LAYER_1; ///< Its category: it stands in the waters whose obstacle_layers have it.
};

/// @brief Steps waters on their own: the first COMPUTE queue of a device, else its first GRAPHICS queue. Its functions are called
///        by one thread at a time; the waters' own edits come from any thread. Bodies float in the waters of a GPU physics world
///        (physics::gpu_xpbd::create_water()), not in these.
class WaterSimulation final
{
public:
    /// @param device The device (it outlives the simulation).
    /// @throws WaterError if @p description is invalid.
    /// @throws BackendCapabilityError if no queue of @p device computes.
    explicit WaterSimulation(Device& device,
                             const WaterSimulationDescription& description = {});

    /// @brief Waits for the last step. Waters that outlive it throw when they are edited.
    ~WaterSimulation();

    WaterSimulation(const WaterSimulation&) = delete;
    WaterSimulation(WaterSimulation&&) = delete;
    auto operator=(const WaterSimulation&) -> WaterSimulation& = delete;
    auto operator=(WaterSimulation&&) -> WaterSimulation& = delete;

    /// @brief What it was made with.
    [[nodiscard]] auto description() const noexcept -> const WaterSimulationDescription&;

    /// @brief A water that moves with its steps until it is destroyed.
    /// @throws WaterError if @p description is invalid (every problem named).
    /// @throws BackendCapabilityError if the device lacks what water needs (each limit with what is required).
    [[nodiscard]] auto create_water(const WaterDescription& description) -> std::unique_ptr<Water>;

    /// @brief Puts something solid in the waters, from the next step on.
    /// @throws WaterError without a shape, for a triangle mesh or a height field (or a compound with one), or a pose that is not finite.
    auto add_obstacle(const WaterObstacleDescription& obstacle) -> WaterObstacleHandle;

    /// @brief Moves an obstacle.
    /// @param velocity How fast a kinematic one goes, in m/s, in the next step: the water gets finer cells over the way it takes in the
    ///                 next moments (WaterDescription::look_ahead). None: as its move since the last step says.
    /// @throws WaterError if @p handle names no obstacle, or @p pose or @p velocity is not finite.
    void move_obstacle(WaterObstacleHandle handle,
                       const Transform& pose,
                       std::optional<Vector3> velocity = {});

    /// @brief Takes an obstacle out of the waters.
    /// @throws WaterError if @p handle names no obstacle.
    void remove_obstacle(WaterObstacleHandle handle);

    /// @brief Advances every water by @p seconds: records the passes, submits them and waits for the GPU; a step whose water got
    ///        faster than planned is run again with more updates (WaterStatistics::replays).
    /// @throws WaterError if @p seconds is not positive, or a water cannot be advanced (cells far too small for its speed).
    void step(float seconds);

    /// @brief The next step's GPU work waits for @p semaphore to reach @p value: that of a frame that still reads what the waters show,
    ///        or wrote a query batch's requests.
    void wait_before_next_step(TimelineSemaphoreHandle semaphore,
                               std::uint64_t value) noexcept;

    /// @brief The simulation's timeline semaphore and the value its last step signaled: work of another queue reading what the
    ///        waters show waits for it.
    [[nodiscard]] auto step_signal() const noexcept -> TimelineSemaphoreWait;

    /// @brief The GPU time of the last step (every attempt at it), in seconds; 0 when the queue writes no timestamps.
    [[nodiscard]] auto gpu_seconds() const noexcept -> double;

private:
    struct State;
    std::unique_ptr<State> m_state{};
};

} // namespace gfx::water
