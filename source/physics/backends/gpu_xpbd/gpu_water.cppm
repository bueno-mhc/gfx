/// @file gpu_water.cppm
/// @brief The GPU backend's water (exported by gfx.physics.gpu_xpbd; docs/water-design.md): rivers and lakes as
///        depth-averaged shallow water on square tiles of cells, advanced by compute passes inside a GPU world's steps.
/// @code
/// auto world = gpu_xpbd::create_physics_world({}, device);
/// auto water = gpu_xpbd::create_water(*world, {.domain = {.minimum_x = -64, .minimum_z = -64, .size_x = 128, .size_z = 128}});
/// water->set_bathymetry(valley);        // the bed's heights
/// water->fill({.level = 3.0F});         // a lake
/// water->add_region({.mode = WaterRegionMode::RIVER, .area = banks});
/// water->add_boundary({.kind = WaterBoundaryKind::INFLOW_DISCHARGE, .first = {-64, 10}, .second = {-64, 20}, .discharge = 25});
/// water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = {64, -5}, .second = {64, 5}, .level = 1.5F});
/// // The world's static and kinematic colliders stand in it: rocks, piers, gates, fences (their bodies' layers:
/// // WaterDescription::obstacle_layers). Its terrain becomes the bed: set_bathymetry(bake_bathymetry(*world, {...})).
/// // Its dynamic bodies float or sink in it by their density, push it aside and drift with it (WaterDescription::coupling).
/// world->step(1.0F / 60.0F);            // the water moves with the world
/// const WaterStatistics now = water->statistics();
/// @endcode
export module gfx.physics.gpu_xpbd:water;

import std;
import gfx.core.math;
import gfx.physics.enums;
import gfx.physics.handles;

namespace gfx::physics::gpu_xpbd
{

/// What a Water and its world share (gpu_water_state.cppm).
class GpuWater;

} // namespace gfx::physics::gpu_xpbd

export namespace gfx::physics::gpu_xpbd
{

/// @brief A point of the horizontal plane (y is up), world space, in meters.
struct WaterPoint
{
    float x = 0.0F; ///< Along the world's x axis.
    float z = 0.0F; ///< Along the world's z axis.

    constexpr bool operator==(const WaterPoint&) const = default;
};

/// @brief The rectangle a water covers. It is grown along +x and +z to an even number of cells of the coarsest level
///        (Water::domain()); its edges are walls, but where a boundary lies on them.
struct WaterDomain
{
    float minimum_x = 0.0F; ///< Its smallest x.
    float minimum_z = 0.0F; ///< Its smallest z.
    float size_x = 0.0F;    ///< Its extent along x.
    float size_z = 0.0F;    ///< Its extent along z.

    constexpr bool operator==(const WaterDomain&) const = default;
};

/// @brief How water flows over its bed, under the wind and down a river.
struct WaterParameters
{
    float manning_coefficient = 0.03F; ///< The bed's roughness n, in s/m^(1/3): 0 none, 0.01 glass, 0.03 a clean river, 0.1
                                       ///< one full of weeds.
    WaterPoint wind_stress{};          ///< The wind's drag on the surface, in N/m² along x and z (a strong wind: about 1).
    float relaxation_time = 0.5F;      ///< A river's: the seconds in which its water takes its target velocity.
    float form_drag_coefficient = 1.0F; ///< The drag of posts thinner than a cell: they take ½ C s / (1 - s) u² per meter of
                                        ///< water and unit of mass, s the share of the width they block.
};

/// @brief Velocities of a river on a grid: `velocities[z * count_x + x]` at (minimum_x + x spacing, minimum_z + z spacing),
///        interpolated between them, the nearest one's beyond them.
struct WaterFlowMap
{
    float minimum_x = 0.0F;               ///< Of the first column.
    float minimum_z = 0.0F;               ///< Of the first row.
    float spacing = 1.0F;                 ///< Meters between neighboring velocities.
    std::uint32_t count_x = 0;            ///< Velocities of a row (0: no flow map).
    std::uint32_t count_z = 0;            ///< Rows.
    std::vector<WaterPoint> velocities{}; ///< In m/s along x and z, row by row (a row along x).
};

/// @brief An area whose water has its own parameters. A cell belongs to the last region added whose area holds its center
///        (none: WaterDescription::parameters, a lake).
struct WaterRegionDescription
{
    WaterRegionMode mode = WaterRegionMode::LAKE; ///< What moves the water.
    std::vector<WaterPoint> area{};               ///< A polygon (its corners in order); empty: the whole domain.
    WaterParameters parameters{};                 ///< Roughness, wind, a river's relaxation time.
    std::optional<std::uint32_t> level{};         ///< Its water has cells of this level or finer (0: the finest); none: as fine
                                                  ///< as the water's own rules ask.
    std::optional<float> flood_level{};           ///< The height water may rise to there: the ground below it keeps its tiles, dry
                                                  ///< or not (none: dry ground gets a tile when water runs toward it).
    WaterFlowMap flow_map{};                      ///< A river's target velocities; none: those at which the slope of its
                                                  ///< surface and its friction balance (Manning), pulled to no harder than
                                                  ///< gravity pulls down that slope.
};

/// @brief Water running in or out along a segment, or a weir across it. On the domain's edge (both ends within a cell of
///        it) an inflow or outflow opens the wall there; inside the domain it acts on the cells it crosses.
struct WaterBoundaryDescription
{
    WaterBoundaryKind kind = WaterBoundaryKind::INFLOW_DISCHARGE; ///< What it does.
    WaterPoint first{};                  ///< The segment's ends (the same point: a spring or a drain of one cell).
    WaterPoint second{};
    float discharge = 0.0F;              ///< INFLOW_DISCHARGE: in m³/s.
    float level = 0.0F;                  ///< INFLOW_LEVEL, OUTFLOW_LEVEL: the height of the surface outside; WEIR: of the crest.
    std::optional<WaterPoint> velocity{}; ///< Of the water running in or standing outside, in m/s; without one, a discharge runs
                                          ///< straight in from the edge at the speed its depth gives (a spring inside the domain:
                                          ///< still), and the water outside a level runs as the water inside does (a river's
                                          ///< outlet: waves partly come back. Waves leave toward water whose velocity is given:
                                          ///< a lake open to a wider one has {0, 0}).
    float sponge_width = 0.0F;           ///< INFLOW_LEVEL, OUTFLOW_LEVEL: meters over which the surface is pulled to the level (and
                                         ///< the velocity to the one given), the more the nearer, so that waves fade before they
                                         ///< meet the edge. Without a velocity, only waves shorter than it do.
    float weir_coefficient = WATER_WEIR_COEFFICIENT; ///< WEIR: C in C √g H^(3/2), H the head above the crest.
};

/// @brief What the world's dynamic bodies and the water do to each other. Their colliders' spheres, capsules, cylinders, cones,
///        boxes, hulls and compounds of them count, each by its own volume.
struct WaterCoupling
{
    LayerMask layers = ALL_LAYERS;  ///< The colliders of these layers (a category in it) are in the water; none: no body is.
    float density = WATER_DENSITY;  ///< The water's, in kg/m³: a body lighter than its volume of it floats.
    float buoyancy = 1.0F;          ///< Scales what lifts a body,
    float drag = 1.0F;              ///< what slows it down in the water (and carries it with a current),
    float added_mass = 1.0F;        ///< and the mass of the water that moves with it.
    float damping = WATER_BOB_DAMPING; ///< How soon what floats stops bobbing and rolling, beside the waves it makes: a share of the
                                    ///< damping at which it would no longer swing.
};

/// @brief What create_water() makes.
struct WaterDescription
{
    WaterDomain domain{};                         ///< Where the water may be.
    float finest_cell_size = 0.25F;               ///< Meters of a side of a cell of level 0.
    std::uint32_t coarsest_level = 4;             ///< The level of the largest tiles: their cells are 2^level times the finest
                                                  ///< (WATER_MAXIMUM_LEVEL at most). 0: one grid of the finest cells.
    std::uint32_t shoreline_level = 0;            ///< The level of the cells where the water ends: shorelines, obstacles above the
                                                  ///< surface, boundaries and weirs.
    std::uint32_t body_level = 0;                 ///< The level around moving bodies in the water,
    std::uint32_t influence_cells = 8;            ///< this many finest cells around them,
    float look_ahead = 0.5F;                      ///< and over the way they go in this many seconds.
    float coarsen_delay = 1.0F;                   ///< Seconds after which tiles nothing needs as fine are joined, and dry ones
                                                  ///< dropped.
    LayerMask obstacle_layers = ALL_LAYERS;       ///< The static and kinematic colliders of these layers (a category in it) stand
                                                  ///< in the water: spheres, capsules, cylinders, cones, boxes, hulls and
                                                  ///< compounds of them. Meshes and height fields are ground:
                                                  ///< bake_bathymetry().
    float obstacle_clearance = 0.1F;              ///< Meters under an obstacle's underside up to which it stands on the bed (and
                                                  ///< water passes beside it only).
    WaterCoupling coupling{};                     ///< The dynamic bodies in the water.
    std::uint32_t maximum_tiles = 1024;           ///< Tiles the water holds at most (its memory, allocated once: about 125 KiB
                                                  ///< each; WATER_MAXIMUM_TILES at most).
    float bed = 0.0F;                             ///< The bed's height where no bathymetry is set.
    float dry_depth = WATER_DEFAULT_DRY_DEPTH;    ///< Shallower water does not flow.
    float maximum_speed = 30.0F;                  ///< Faster water is slowed to it, in m/s (thin sheets down a fall).
    WaterFlux flux = WaterFlux::HLL;              ///< What passes between two cells.
    WaterParameters parameters{};                 ///< Roughness and wind where no region is (a lake).
    std::string debug_name{};                     ///< Names its GPU objects.
};

/// @brief Heights of the bed on a grid: `heights[z * count_x + x]` at (minimum_x + x spacing, minimum_z + z spacing),
///        interpolated between them. It covers its points and half a spacing around them; a later bathymetry lies over the
///        earlier ones. Heights are rounded to WATER_BED_QUANTUM.
struct Bathymetry
{
    float minimum_x = 0.0F;       ///< Of the first column.
    float minimum_z = 0.0F;       ///< Of the first row.
    float spacing = 1.0F;         ///< Meters between neighboring heights.
    std::uint32_t count_x = 0;    ///< Heights of a row.
    std::uint32_t count_z = 0;    ///< Rows.
    std::vector<float> heights{}; ///< Row by row (a row along x).
};

/// @brief Water put into an area at once: the cells whose centers are in it get the depth that brings their surface to
///        `level` (none where the bed is higher), whatever they held.
struct WaterFillDescription
{
    std::vector<WaterPoint> area{}; ///< A polygon (its corners in order); empty: the whole domain.
    float level = 0.0F;             ///< The surface's height (rounded to WATER_BED_QUANTUM).
    WaterPoint velocity{};          ///< The water's velocity, in m/s along x and z.
};

/// @brief A water as the last completed step left it.
struct WaterStatistics
{
    std::uint64_t step = 0;               ///< Steps the water took.
    std::uint32_t active_tiles = 0;       ///< Tiles simulated.
    std::uint32_t wet_cells = 0;          ///< Cells deeper than the dry depth.
    double volume = 0.0;                  ///< Cubic meters of water (the dry cells' films included).
    double volume_change = 0.0;           ///< What the last step added (negative: removed).
    double boundary_volume = 0.0;         ///< Of it, what the boundaries gave (the rest: this step's fills, the films of the
                                          ///< dropped tiles, or rounding).
    float minimum_surface = 0.0F;         ///< The lowest surface of the wet cells (0 when none is wet).
    float maximum_surface = 0.0F;         ///< The highest.
    float maximum_speed = 0.0F;           ///< The fastest water, in m/s.
    float cfl = 0.0F;                     ///< The CFL number of the step's updates (WATER_PLANNED_CFL).
    std::uint32_t updates_per_substep = 0; ///< Water updates in each substep of the world.
    float update_seconds = 0.0F;          ///< Duration of an update.
    std::uint32_t replays = 0;            ///< Times the step was run again with more updates (the water got faster than planned).
    std::array<std::uint32_t, WATER_MAXIMUM_LEVEL + 1> level_tiles{}; ///< Active tiles of each level.
    std::uint32_t activated_tiles = 0;    ///< In the last step: tiles given to dry ground,
    std::uint32_t split_tiles = 0;        ///< tiles split into four finer ones,
    std::uint32_t joined_tiles = 0;       ///< tiles made of four finer ones,
    std::uint32_t dropped_tiles = 0;      ///< and dry tiles dropped,
    double dropped_volume = 0.0;          ///< with the film left on them (in m³).
    std::uint32_t refused_tiles = 0;      ///< Tiles the pool had no room for (WaterDescription::maximum_tiles).
    std::uint32_t obstacles = 0;          ///< Obstacles over its tiles (a compound: each child),
    std::uint32_t obstacle_tiles = 0;     ///< and the tiles with one over them.
    std::uint32_t bodies = 0;             ///< Dynamic bodies in it,
    double displaced_volume = 0.0;        ///< and their volume under its surface.
    std::uint32_t clamped_cells = 0;      ///< Cells that would have given more water than they had (their depth set to zero adds
                                          ///< water: 0 while the CFL number stays under one half).
    std::uint32_t non_finite_cells = 0;   ///< Cells whose state is not a number (0, or the simulation failed).
};

/// @brief A tile of a water read back (Water::read_tiles()): WATER_TILE_CELLS² values per list, row by row (a row along x).
struct WaterTileContents
{
    std::uint32_t level = 0;         ///< Its level.
    float minimum_x = 0.0F;          ///< Its smallest x.
    float minimum_z = 0.0F;          ///< Its smallest z.
    float cell_size = 0.0F;          ///< Meters of a side of its cells.
    std::uint32_t cells_x = 0;       ///< Its cells inside the domain, along x
    std::uint32_t cells_z = 0;       ///< and z (the others, beyond the domain's high edges, are dry).
    std::vector<float> beds{};       ///< The bed's heights.
    std::vector<float> floors{};     ///< What the water stands on: the bed, raised by the obstacles on it.
    std::vector<float> displacements{}; ///< What the dynamic bodies in the water take of its height over them (between the floor and
                                     ///< the depth's water: the surface is at floor + displacement + depth).
    std::vector<float> open_x{};     ///< The share of the cells' width open to water running along x (posts, gates, undersides
    std::vector<float> open_z{};     ///< of bridges in the water), and along z.
    std::vector<float> depths{};     ///< The water's depths.
    std::vector<float> momenta_x{};  ///< Depth times velocity along x.
    std::vector<float> momenta_z{};  ///< Depth times velocity along z.

    constexpr bool operator==(const WaterTileContents&) const = default;
};

/// @brief A dynamic body in the water, as the last completed step's last substep found it.
struct WaterBodyState
{
    RigidBodyHandle body{};         ///< Which.
    float submerged_volume = 0.0F;  ///< Its volume under the surface, in m³,
    float submerged_share = 0.0F;   ///< and as a share of its whole.
    float surface = 0.0F;           ///< The height of the surface around it, at its center of mass.
    WaterPoint water_velocity{};    ///< The water's velocity around it.
    Vector3 force{};                ///< What lifts it and drags it, in N,
    Vector3 torque{};               ///< and turns it about its center of mass, in N m.
    float added_mass = 0.0F;        ///< The mass of the water moving with it, in kg.

    constexpr bool operator==(const WaterBodyState&) const = default;
};

/// @brief A water of a GPU world (create_water()): it moves inside the world's steps, and stops existing when destroyed.
///        Its edits may be made from any thread at any time and take effect at the start of the world's next step; what it
///        reports is the last completed step's. Once its world is destroyed, its operations throw a PhysicsError.
class Water final
{
public:
    /// @brief Made by create_water().
    explicit Water(std::shared_ptr<GpuWater> water) noexcept;

    /// @brief Takes the water out of its world (at the world's next step) and releases its GPU memory.
    ~Water();

    Water(const Water&) = delete;
    Water(Water&&) = delete;
    auto operator=(const Water&) -> Water& = delete;
    auto operator=(Water&&) -> Water& = delete;

    /// @brief What it was made from.
    [[nodiscard]] auto description() const noexcept -> const WaterDescription&;

    /// @brief The rectangle it covers: the description's domain, grown to an even number of cells of the coarsest level.
    [[nodiscard]] auto domain() const noexcept -> WaterDomain;

    /// @brief Lays @p bathymetry over the bed. The water above a changed bed keeps its depth: its surface moves with the bed.
    /// @throws PhysicsError if the grid is empty, its spacing not positive, the heights not count_x × count_z finite numbers.
    void set_bathymetry(const Bathymetry& bathymetry);

    /// @brief Fills an area to a level.
    /// @throws PhysicsError if the area has one or two corners, or a value is not finite.
    void fill(const WaterFillDescription& fill);

    /// @brief Gives an area its own parameters, over the regions added before.
    /// @throws PhysicsError if the area has one or two corners, a parameter is invalid, the flow map is not count_x × count_z
    ///         finite velocities or not a river's, or the water has WATER_MAXIMUM_REGIONS regions.
    auto add_region(const WaterRegionDescription& region) -> WaterRegionHandle;

    /// @brief Changes a region (its place in the order stays).
    /// @throws PhysicsError as add_region(), and if @p handle names no region of this water.
    void update_region(WaterRegionHandle handle,
                       const WaterRegionDescription& region);

    /// @brief Removes a region.
    /// @throws PhysicsError if @p handle names no region of this water.
    void remove_region(WaterRegionHandle handle);

    /// @brief Opens the water along a segment, or puts a weir across it. Where boundaries meet, the last one added acts.
    /// @throws PhysicsError if a value is not finite or negative where it may not be, the segment does not touch the domain,
    ///         a weir or an edge's boundary has no length, or the water has WATER_MAXIMUM_BOUNDARIES boundaries.
    auto add_boundary(const WaterBoundaryDescription& boundary) -> WaterBoundaryHandle;

    /// @brief Changes a boundary (a discharge that swells, a gate's level).
    /// @throws PhysicsError as add_boundary(), and if @p handle names no boundary of this water.
    void update_boundary(WaterBoundaryHandle handle,
                         const WaterBoundaryDescription& boundary);

    /// @brief Removes a boundary (the domain's edge is a wall again there).
    /// @throws PhysicsError if @p handle names no boundary of this water.
    void remove_boundary(WaterBoundaryHandle handle);

    /// @brief The last completed step's figures.
    [[nodiscard]] auto statistics() const -> WaterStatistics;

    /// @brief The dynamic bodies in the water after the last completed step, in the order of their slots in the world.
    [[nodiscard]] auto bodies() const -> std::vector<WaterBodyState>;

    /// @brief Every active tile's cells, read back from the GPU (waits for it: to save a water, to test or inspect it — not
    ///        every frame). Call between steps.
    /// @throws PhysicsError when the world is destroyed; the graphics library's errors when the GPU fails.
    [[nodiscard]] auto read_tiles() const -> std::vector<WaterTileContents>;

private:
    std::shared_ptr<GpuWater> m_water;
};

} // namespace gfx::physics::gpu_xpbd
