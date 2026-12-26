// The GPU backend's internal partition of water: GpuWater, what an application's Water and the world that steps it share.
// The application's side (edits, figures) is called from any thread; the step's side by the world's stepping thread only:
//   begin_step() takes the edits and plans the updates, then for each attempt at the step record_begin(), record_substep()
//   in each substep, record_end(), and once the GPU ran, accept_step() (false: the water got too fast for the updates
//   planned; the step is run again with more), and complete_step() at the end.
// The step's start is never overwritten: the water's state is kept in three buffers, the updates read one and write
// another, and a replay starts from the first again.
module gfx.physics.gpu_xpbd:water_state;

import std;
import gfx.enums;
import gfx.interface;
import gfx.profiler.graphics;
import gfx.core.math;
import gfx.physics.enums;
import gfx.physics.handles;
import gfx.physics.debug_draw;
import :settings;
import :resources;
import :water;

namespace gfx::physics::gpu_xpbd
{

/// Records commands between steps and runs them on the world's queue, waiting for them (GpuXpbdBackend::run_between_steps()).
using BetweenSteps = std::function<void(const std::function<void(ComputeRecorder&)>&)>;

/// Where a moving body may go in the next moments (its box, over its way): water there is refined ahead of it.
struct WaterTrigger
{
    Vector3 minimum{};
    Vector3 maximum{};
    bool plunges = false; ///< It falls into the water or leaps out of it (WATER_PLUNGE_SPEED): its waves start there.
};

/// A convex piece of a static or kinematic collider: what stands in the water.
struct WaterObstacle
{
    Transform pose{};             ///< In the world, at the step's start.
    std::uint32_t shape = 0;      ///< In the narrow phase's shape table.
    Vector3 minimum{};            ///< Its box.
    Vector3 maximum{};
    float width = 0.0F;           ///< Its least horizontal width.
    bool kinematic = false;
    LayerMask layers = LayerMask::NONE; ///< Its collider's category.
};

/// A convex piece of a dynamic body's colliders.
struct WaterPiece
{
    Transform pose{};             ///< About its body's center of mass, in its frame.
    std::uint32_t shape = 0;      ///< In the narrow phase's shape table.
    ShapeKind kind = ShapeKind::SPHERE;
    float volume = 0.0F;
    float reach = 0.0F;           ///< How far it reaches from its own origin.
    Aabb bounds{};                ///< The box around it, in its body's frame.
    LayerMask layers = LayerMask::NONE; ///< Its collider's category.
};

/// A dynamic body that may be in the water, at the step's start.
struct WaterBody
{
    RigidBodyHandle body{};
    std::uint32_t slot = 0;        ///< In the world's arrays.
    std::uint32_t first_piece = 0; ///< Its pieces among the world's.
    std::uint32_t piece_count = 0;
    float inverse_mass = 0.0F;
    float inverse_inertia = 0.0F;  ///< The sum of the principal ones.
    bool awake = true;
    Vector3 center{};              ///< Of mass.
    Quaternion orientation{};
    Vector3 linear_velocity{};
    Vector3 angular_velocity{};
};

/// What is around a world's waters at a step's start.
struct WaterSurroundings
{
    std::span<const WaterTrigger> triggers{};   ///< Where its moving bodies go.
    std::span<const WaterObstacle> obstacles{}; ///< What stands still or moves as told.
    std::span<const WaterBody> bodies{};        ///< Its dynamic bodies, in slot order,
    std::span<const WaterPiece> pieces{};       ///< and their pieces.
    std::uint32_t shape_tables = 0;             ///< Bindless indices: the narrow phase's shape table, on the GPU when the step's passes
                                                ///< run,
    std::uint32_t step_parameters = 0;          ///< and the step's parameters (GpuStepParameters).
    bool several_waters = false;                ///< The bodies' water forces are the sum of several waters' (cleared by the world before
                                                ///< each substep's passes).
};

/// A water of a GPU world.
class GpuWater
{
public:
    /// Checks @p description, makes the pipelines, the tile pool and the tiles.
    /// @param device        The world's device (it outlives the water's GPU objects: detach()).
    /// @param capabilities  What the world found on it.
    /// @param between_steps Runs commands between steps.
    /// @throws PhysicsError if the description is invalid (every problem named).
    /// @throws BackendCapabilityError if the device lacks what the water needs.
    GpuWater(Device& device,
             const GpuXpbdCapabilities& capabilities,
             const WaterDescription& description,
             BetweenSteps between_steps);
    ~GpuWater();

    GpuWater(const GpuWater&) = delete;
    auto operator=(const GpuWater&) -> GpuWater& = delete;

    // ------------------------------------------------------------------------------------------------ the application's side

    [[nodiscard]] auto description() const noexcept -> const WaterDescription&;
    void set_bathymetry(const Bathymetry& bathymetry);
    void fill(const WaterFillDescription& fill);
    [[nodiscard]] auto domain() const noexcept -> WaterDomain;
    auto add_region(const WaterRegionDescription& region) -> WaterRegionHandle;
    void update_region(WaterRegionHandle handle,
                       const WaterRegionDescription& region);
    void remove_region(WaterRegionHandle handle);
    auto add_boundary(const WaterBoundaryDescription& boundary) -> WaterBoundaryHandle;
    void update_boundary(WaterBoundaryHandle handle,
                         const WaterBoundaryDescription& boundary);
    void remove_boundary(WaterBoundaryHandle handle);
    [[nodiscard]] auto statistics() const -> WaterStatistics;
    [[nodiscard]] auto bodies() const -> std::vector<WaterBodyState>;
    [[nodiscard]] auto read_tiles() -> std::vector<WaterTileContents>;
    void set_coupling(const WaterCoupling& coupling);
    [[nodiscard]] auto coupling() const -> WaterCoupling;
    void set_viewers(std::span<const WaterViewer> viewers);
    void set_rendering(bool enabled);
    [[nodiscard]] auto render_data() const -> WaterRenderData;
    void set_debug_enabled(bool enabled);
    void set_debug_view(WaterDebugView views,
                        bool shown);
    [[nodiscard]] auto debug_views() const -> WaterDebugView;
    [[nodiscard]] auto debug_data() const -> WaterDebugData;
    [[nodiscard]] auto debug_lines() const -> DebugLines;
    void set_query_batch(const WaterQueryBatchDescription& batch);
    [[nodiscard]] auto request_samples(std::span<const WaterPoint> points) -> WaterSampleTicket;
    [[nodiscard]] auto samples(WaterSampleTicket ticket) -> std::optional<std::vector<WaterSample>>;

    /// The application's object is gone: the world drops the water at its next step.
    void release() noexcept;

    // ------------------------------------------------------------------------------------------------ the step's side

    [[nodiscard]] auto released() const noexcept -> bool;

    /// The world is gone (its last submission completed): the GPU objects are released, later calls of the application throw.
    void detach() noexcept;

    /// Times its passes through @p timer.
    void set_timer(profiler::GpuTimer* timer) noexcept;

    /// Takes the edits made since the last step, decides the tiles of this one (what the last left in them, what is @p around),
    /// what the obstacles do to them and which bodies are in them, and plans the updates of its @p substeps of
    /// @p substep_seconds each, under @p gravity (downward, positive).
    void begin_step(float substep_seconds,
                    std::uint32_t substeps,
                    float gravity,
                    const WaterSurroundings& around);

    /// The slots of the sleeping bodies whose water changed since they fell asleep (after begin_step()).
    [[nodiscard]] auto wakes() const noexcept -> std::span<const std::uint32_t>;

    /// The slots of the bodies the last completed step had in the water (a water that goes wakes them).
    [[nodiscard]] auto coupled_bodies() const -> std::vector<std::uint32_t>;

    /// The uploads and the edits' passes, the summaries cleared (@p replay: the edits were made by the first attempt).
    void record_begin(ComputeRecorder& recorder,
                      bool replay,
                      std::vector<std::unique_ptr<Buffer>>& retired);

    /// What the water and the bodies do to each other at the start of a substep (the @p first's: recorded by record_begin()),
    /// and the substep's water updates.
    void record_substep(ComputeRecorder& recorder,
                        bool first);

    /// The tiles' summaries, what the water shows (gpu_water_views.cppm), and their copies into the readback buffers.
    void record_end(ComputeRecorder& recorder,
                    std::vector<std::unique_ptr<Buffer>>& retired);

    /// Reads the summaries of the attempt the GPU completed: whether its updates were short enough (else more are planned
    /// and the step must be run again).
    /// @throws PhysicsError when WATER_MAXIMUM_UPDATES updates a substep are too few, or the water's state is not finite.
    [[nodiscard]] auto accept_step() -> bool;

    /// The accepted attempt becomes the water's state; its figures are published.
    void complete_step();

    /// What only the implementation touches.
    struct State;

private:
    std::unique_ptr<State> m_state{};
};

} // namespace gfx::physics::gpu_xpbd
