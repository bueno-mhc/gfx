/// @file solver.cppm
/// @brief What steps a water (exported by gfx.water): WaterSolver, for whoever owns the steps — WaterSimulation, a GPU physics
///        world, an application's own engine. Applications that only want water use Water and WaterSimulation.
///
/// A Water and the steps share its solver. The application's side (edits, figures) is called from any thread; the steps' side by
/// the stepping thread only:
///   begin_step() takes the edits and plans the updates, then for each attempt at the step record_begin(), record_substep() in
///   each substep, record_end(), and once the GPU ran, accept_step() (false: the water got too fast for the updates planned; the
///   step is run again with more), and complete_step() at the end.
/// The step's start is never overwritten: the water's state is kept in three buffers, the updates read one and write another,
/// and a replay starts from the first again.
export module gfx.water:solver;

import std;
import gfx.enums;
import gfx.interface;
import gfx.profiler.graphics;
import gfx.core.math;
import gfx.water.enums;
import gfx.water.handles;
import gfx.physics.enums;
import gfx.physics.handles;
import gfx.physics.debug_draw;
import gfx.physics.primitives;
import gfx.physics.shapes;
import gfx.physics.gpu_common;
import :water;

export namespace gfx::water
{

/// @brief Records commands between steps and runs them on the steps' queue, waiting for them.
using BetweenSteps = std::function<void(const std::function<void(ComputeRecorder&)>&)>;

/// @brief Where a moving body may go in the next moments (its box, over its way): water there is refined ahead of it.
struct WaterTrigger
{
    Vector3 minimum{};
    Vector3 maximum{};
    bool plunges = false; ///< It falls into the water or leaps out of it (WATER_PLUNGE_SPEED): its waves start there.
};

/// @brief How far @p shape reaches from its own origin.
[[nodiscard]] auto reach_of(const physics::Shape& shape) noexcept -> float;

/// @brief The way of what is at @p position now, reaches @p radius from there and goes at @p velocity, over the next @p ahead seconds
///        (WaterDescription::look_ahead), falling at @p fall_acceleration (0: held).
[[nodiscard]] auto way_of(Vector3 position,
                          Vector3 velocity,
                          float radius,
                          float ahead,
                          float fall_acceleration = 0.0F) noexcept -> WaterTrigger;

/// @brief A convex piece of a static or kinematic collider: what stands in the water.
struct WaterObstacle
{
    Transform pose{};             ///< In the world, at the step's start.
    std::uint32_t shape = 0;      ///< In the shape table (physics::gpu_common::GpuShapeTable).
    Vector3 minimum{};            ///< Its box.
    Vector3 maximum{};
    float width = 0.0F;           ///< Its least horizontal width.
    bool kinematic = false;
    physics::LayerMask layers = physics::LayerMask::NONE; ///< Its collider's category.
};

/// @brief A convex piece of a dynamic body's colliders.
struct WaterPiece
{
    Transform pose{};             ///< About its body's center of mass, in its frame.
    std::uint32_t shape = 0;      ///< In the shape table (physics::gpu_common::GpuShapeTable).
    physics::ShapeKind kind = physics::ShapeKind::SPHERE;
    float volume = 0.0F;
    float reach = 0.0F;           ///< How far it reaches from its own origin.
    physics::Aabb bounds{};                ///< The box around it, in its body's frame.
    physics::LayerMask layers = physics::LayerMask::NONE; ///< Its collider's category.
};

/// @brief Lists the convex pieces of a collider that stands still or moves as told: its @p shape (@p index in @p shapes) at @p pose.
///        Triangle meshes and height fields are ground, not obstacles (bake_bathymetry()): they give none.
void append_obstacles(const physics::gpu_common::GpuShapeTable& shapes,
                      const physics::Shape& shape,
                      std::uint32_t index,
                      const Transform& pose,
                      bool kinematic,
                      physics::LayerMask layers,
                      std::vector<WaterObstacle>& obstacles);

/// @brief Lists the convex pieces of a dynamic body's collider: its @p shape (@p index in @p shapes) at @p pose about the body's
///        center of mass.
void append_pieces(const physics::gpu_common::GpuShapeTable& shapes,
                   const physics::Shape& shape,
                   std::uint32_t index,
                   const Transform& pose,
                   physics::LayerMask layers,
                   std::vector<WaterPiece>& pieces);

/// @brief A dynamic body that may be in the water, at the step's start.
struct WaterBody
{
    physics::RigidBodyHandle body{}; ///< What WaterBodyState names it by: a physics world's handle,
    WaterBodyHandle floating{};      ///< a WaterSimulation's (null: none).
    std::uint32_t slot = 0;        ///< In the arrays of WaterBodyArrays.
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

/// @brief What is around waters at a step's start.
struct WaterSurroundings
{
    std::span<const WaterTrigger> triggers{};   ///< Where its moving bodies go.
    std::span<const WaterObstacle> obstacles{}; ///< What stands still or moves as told.
    std::span<const WaterBody> bodies{};        ///< Its dynamic bodies, in slot order,
    std::span<const WaterPiece> pieces{};       ///< and their pieces.
    std::uint32_t shape_tables = 0;             ///< The bindless index of their shapes' table (GpuShapeTable::index()), uploaded
                                                ///< before the step's passes run.
    bool several_waters = false;                ///< The bodies' water forces are the sum of several waters' (cleared before
                                                ///< each substep's passes).
};

/// @brief Where the water's passes read the bodies of WaterSurroundings::bodies and write what the water does to them: bindless
///        indices of storage buffers of vec4, an element per body slot (WaterBody::slot). Given with each attempt at a step
///        (record_begin()); not read when the step has no body in the water.
struct WaterBodyArrays
{
    std::uint32_t centers = INVALID_BINDLESS_INDEX;            ///< Centers of mass (w: the inverse mass).
    std::uint32_t orientations = INVALID_BINDLESS_INDEX;       ///< Unit quaternions (x, y, z, w).
    std::uint32_t linear_velocities = INVALID_BINDLESS_INDEX;  ///< Of the centers of mass.
    std::uint32_t angular_velocities = INVALID_BINDLESS_INDEX;
    std::uint32_t inverse_inertias = INVALID_BINDLESS_INDEX;   ///< Two per slot, in the body's frame: the diagonal (w: the body's
                                                               ///< gravity scale), then the products xy, xz, yz.
    std::uint32_t forces = INVALID_BINDLESS_INDEX;             ///< What else acts on the bodies in the step (but gravity),
    std::uint32_t torques = INVALID_BINDLESS_INDEX;            ///< at their centers.
    std::uint32_t water_forces = INVALID_BINDLESS_INDEX;       ///< Written: what the water does to them in a substep, to be added to
    std::uint32_t water_torques = INVALID_BINDLESS_INDEX;      ///< their forces when they are moved. (Cleared before each step.)
    Vector3 gravity{};                                         ///< The gravity that pulls them.
};

/// @brief A water and its passes.
class WaterSolver
{
public:
    /// Checks @p description, makes the pipelines, the tile pool and the tiles.
    /// @param device        The device (it outlives the water's GPU objects: detach()).
    /// @param between_steps Runs commands between steps.
    /// @throws WaterError if the description is invalid (every problem named).
    /// @throws BackendCapabilityError if the device lacks what the water needs.
    WaterSolver(Device& device,
                const WaterDescription& description,
                BetweenSteps between_steps);
    ~WaterSolver();

    WaterSolver(const WaterSolver&) = delete;
    auto operator=(const WaterSolver&) -> WaterSolver& = delete;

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
    [[nodiscard]] auto debug_lines() const -> physics::DebugLines;
    void set_query_batch(const WaterQueryBatchDescription& batch);
    [[nodiscard]] auto request_samples(std::span<const WaterPoint> points) -> WaterSampleTicket;
    [[nodiscard]] auto samples(WaterSampleTicket ticket) -> std::optional<std::vector<WaterSample>>;

    /// The application's object is gone: whoever steps it drops the water at the next step.
    void release() noexcept;

    // ------------------------------------------------------------------------------------------------ the step's side

    [[nodiscard]] auto released() const noexcept -> bool;

    /// What steps it is gone (its last submission completed): the GPU objects are released, later calls of the application throw.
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

    /// The mass of this water that moved with @p body in the last completed step, in kg (0: it was not in it).
    [[nodiscard]] auto moving_water(const WaterBody& body) const noexcept -> float;

    /// The uploads and the edits' passes, the summaries cleared (@p replay: the edits were made by the first attempt); its
    /// bodies are in @p arrays.
    void record_begin(ComputeRecorder& recorder,
                      bool replay,
                      const WaterBodyArrays& arrays,
                      std::vector<std::unique_ptr<Buffer>>& retired);

    /// What the water and the bodies do to each other at the start of a substep (the @p first's: recorded by record_begin()),
    /// and the substep's water updates.
    void record_substep(ComputeRecorder& recorder,
                        bool first);

    /// The tiles' summaries, what the water shows (views.cppm), and their copies into the readback buffers.
    void record_end(ComputeRecorder& recorder,
                    std::vector<std::unique_ptr<Buffer>>& retired);

    /// Reads the summaries of the attempt the GPU completed: whether its updates were short enough (else more are planned
    /// and the step must be run again).
    /// @throws WaterError when WATER_MAXIMUM_UPDATES updates a substep are too few, or the water's state is not finite.
    [[nodiscard]] auto accept_step() -> bool;

    /// The accepted attempt becomes the water's state; its figures are published.
    void complete_step();

    /// What only the implementation touches.
    struct State;

private:
    std::unique_ptr<State> m_state{};
};

} // namespace gfx::water
