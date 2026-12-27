/// @file water_object.cppm
/// @brief A water and what describes it (exported by gfx.water; docs/water-design.md): rivers and lakes as depth-averaged
///        shallow water on square tiles of cells, advanced by compute passes on any device of the graphics library.
/// @code
/// // On its own (WaterSimulation), or in a physics world of any backend, moving inside its steps, its bodies floating in it:
/// // water::WorldWaters waters{*world, device};    // gfx.water.physics
/// // auto water = waters.create_water({...});
/// water::WaterSimulation simulation{device};
/// auto water = simulation.create_water({.domain = {.minimum_x = -64, .minimum_z = -64, .size_x = 128, .size_z = 128}});
/// water->set_bathymetry(valley);        // the bed's heights (bake_bathymetry(): a physics world's ground)
/// water->fill({.level = 3.0F});         // a lake
/// water->add_region({.mode = WaterRegionMode::RIVER, .area = banks});
/// water->add_boundary({.kind = WaterBoundaryKind::INFLOW_DISCHARGE, .first = {-64, 10}, .second = {-64, 20}, .discharge = 25});
/// water->add_boundary({.kind = WaterBoundaryKind::OUTFLOW_LEVEL, .first = {64, -5}, .second = {64, 5}, .level = 1.5F});
/// (void)simulation.add_obstacle({.shape = rock, .pose = {.position = {3, 1, 0}}}); // (a world: its colliders)
/// simulation.step(1.0F / 60.0F);
/// const WaterStatistics now = water->statistics();
/// water->set_rendering(true);           // from the next step on, its surface as tiles of vertices: render_data()
/// @endcode
export module gfx.water:water;

import std;
import gfx.core.math;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.water.enums;
import gfx.water.handles;
import gfx.physics.enums;
import gfx.physics.handles;
import gfx.physics.debug_draw;

export namespace gfx::water
{

// What a Water and what steps it share (solver.cppm).
class WaterSolver;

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
    float ripple_reach = 0.0F;         ///< The meters in which a ripple WATER_RIPPLE_CELLS cells long fades to about a third of its
                                       ///< height (0: it fades by friction only, and crosses a lake). Shorter ones fade sooner,
                                       ///< longer ones later — and the cells of coarser tiles, away from what moves, are larger: they
                                       ///< take the longer ones too. Currents, and water at rest, stay as they are.

    constexpr bool operator==(const WaterParameters&) const = default;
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
    physics::LayerMask layers = physics::ALL_LAYERS;  ///< The colliders of these layers (a category in it) are in the water; none: no body is.
    float density = WATER_DENSITY;  ///< The water's, in kg/m³: a body lighter than its volume of it floats.
    float buoyancy = 1.0F;          ///< Scales what lifts a body,
    float drag = 1.0F;              ///< what slows it down in the water (and carries it with a current),
    float added_mass = 1.0F;        ///< and the mass of the water that moves with it.
    float damping = WATER_BOB_DAMPING; ///< How soon what floats stops bobbing and rolling, beside the waves it makes: a share of the
                                    ///< damping at which it would no longer swing.

    constexpr bool operator==(const WaterCoupling&) const = default;
};

/// @brief Where a water is seen from, or a player is in it (Water::set_viewers()): its cells are finest there and grow with the
///        distance, twice as large each time it doubles.
struct WaterViewer
{
    WaterPoint position{};   ///< Where.
    float radius = 12.0F;    ///< In m: the water within it has cells of `level`, from there to twice as far of the next level,
                             ///< to four times as far of the one after it, and so on.
    std::uint32_t level = 0; ///< The level of the cells around it.

    constexpr bool operator==(const WaterViewer&) const = default;
};

/// @brief What a water is made from.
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
    std::uint32_t far_shoreline_level = 1;        ///< Away from the viewers (Water::set_viewers()) shorelines, obstacles above the
                                                  ///< surface, boundaries and weirs may have cells up to this level: a river
                                                  ///< needs a few across,
    std::uint32_t far_body_level = 2;             ///< and what surrounds the bodies up to this one — but for those that plunge
                                                  ///< (WATER_PLUNGE_SPEED), whose splash starts in cells of `body_level` anywhere.
    float coarsen_delay = 1.0F;                   ///< Seconds after which tiles nothing needs as fine are joined, and dry ones
                                                  ///< dropped.
    physics::LayerMask obstacle_layers = physics::ALL_LAYERS;       ///< The static and kinematic colliders of these layers (a category in it) stand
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
    float still_speed = WATER_STILL_SPEED;        ///< Tiles whose water, and that of the tiles around them, has been slower for
                                                  ///< WATER_STILL_SECONDS are not simulated until something comes: a wave, a body, an
                                                  ///< edit (0: every tile always is). With ripples that fade
                                                  ///< (WaterParameters::ripple_reach), what is far from everything costs next to nothing.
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
    std::uint32_t active_tiles = 0;       ///< Tiles that hold water, or may,
    std::uint32_t still_tiles = 0;        ///< and those of them too still to be simulated (WaterDescription::still_speed).
    std::uint32_t wet_cells = 0;          ///< Cells deeper than the dry depth.
    double volume = 0.0;                  ///< Cubic meters of water (the dry cells' films included).
    double volume_change = 0.0;           ///< What the last step added (negative: removed).
    double boundary_volume = 0.0;         ///< Of it, what the boundaries gave (the rest: this step's fills, the films of the
                                          ///< dropped tiles, or rounding).
    float minimum_surface = 0.0F;         ///< The lowest surface of the wet cells (0 when none is wet).
    float maximum_surface = 0.0F;         ///< The highest.
    float maximum_speed = 0.0F;           ///< The fastest water, in m/s.
    float cfl = 0.0F;                     ///< The CFL number of the step's updates (WATER_PLANNED_CFL).
    std::uint32_t updates_per_substep = 0; ///< Water updates in each substep.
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
    bool still = false;              ///< It was not simulated in the last step (WaterDescription::still_speed).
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
    physics::RigidBodyHandle body{};         ///< Which: a physics world's (WaterBodyDescription::body in a WaterSimulation),
    WaterBodyHandle floating{};     ///< and a WaterSimulation's (null in a GPU physics world, which floats its own).
    float submerged_volume = 0.0F;  ///< Its volume under the surface, in m³,
    float submerged_share = 0.0F;   ///< and as a share of its whole.
    float surface = 0.0F;           ///< The height of the surface around it, at its center of mass.
    WaterPoint water_velocity{};    ///< The water's velocity around it.
    Vector3 force{};                ///< What lifts it and drags it, in N,
    Vector3 torque{};               ///< and turns it about its center of mass, in N m.
    float added_mass = 0.0F;        ///< The mass of the water moving with it, in kg.

    constexpr bool operator==(const WaterBodyState&) const = default;
};

/// @brief A buffer of what a water shows.
struct WaterBuffer
{
    BufferHandle buffer{};                        ///< Null: nothing is there.
    std::uint32_t index = INVALID_BINDLESS_INDEX; ///< Among the device's bindless storage buffers.
};

/// @brief What a renderer draws of a water (Water::set_rendering()), as a completed step left it; shaders read it through
///        `gfx/water/water.glsl` (the CMake variable GFX_WATER_SHADER_INCLUDE_DIRECTORY names its directory). Two copies take
///        turns: this one stays as it is while the next step runs; the one after writes it again — it waits for the frames that
///        read it when told so (GpuWorldServices::wait_before_next_step()). Submissions that read it wait for
///        GpuWorldServices::step_signal().
struct WaterRenderData
{
    std::uint64_t step = 0;          ///< The water's step it shows (0: none yet, or rendering is off).
    std::uint32_t copy = 0;          ///< Which of the two copies (0 or 1).
    std::uint32_t tile_count = 0;    ///< Tiles to draw: instances of a grid of water_grid_indices().
    WaterBuffer tiles{};             ///< WATER_RENDER_TILE_WORDS each (GfxWaterTile).
    WaterBuffer vertices{};          ///< (WATER_TILE_CELLS + 1)² of WATER_VERTEX_WORDS a tile (GfxWaterVertex).
    WaterBuffer curtains{};          ///< The water falling over weirs and drops: WATER_CURTAIN_WORDS each (GfxWaterCurtain).
    WaterBuffer curtain_arguments{}; ///< The arguments of their draw_indirect(): an instance each.
};

/// @brief What the debug views found on the GPU in a completed step (Water::set_debug_view()).
struct WaterDebugData
{
    std::uint64_t step = 0;                        ///< The water's step (0: the views are off).
    WaterDebugView views = WaterDebugView::NONE;   ///< Those shown.
    WaterDebugView heatmap = WaterDebugView::NONE; ///< The one the heatmap shows: the first of them that is one.
    WaterBuffer heat{};                            ///< Its value in each cell of the render data's tiles (gfx_water_heat()).
    float heat_minimum = 0.0F;                     ///< The range its colors span.
    float heat_maximum = 1.0F;
    WaterBuffer lines{};                           ///< The lines made on the GPU (gfx_water_line_vertex()),
    std::uint32_t line_vertices = 0;               ///< two vertices each; those made on the CPU: Water::debug_lines().
    float rest_residual = 0.0F;                    ///< WELL_BALANCED_RESIDUAL: the fastest change of the depth of water at rest,
                                                   ///< in m/s.
    float seam_imbalance = 0.0F;                   ///< LEVEL_SEAM_FLUX: the largest difference between what left the finer cells of
                                                   ///< a seam and what entered the coarser ones, in m²/s.
};

/// @brief Places whose water is asked for at the end of every step, in buffers (Water::set_query_batch()): the application's
///        passes or the CPU write the requests, its passes read the results.
struct WaterQueryBatchDescription
{
    const Buffer* requests = nullptr;  ///< At requests_offset: the request count (a word; WATER_QUERY_HEADER_BYTES), then
                                       ///< WATER_QUERY_REQUEST_BYTES per request: x, z (floats), 2 unused words.
    std::uint64_t requests_offset = 0; ///< 16-byte aligned.
    const Buffer* results = nullptr;   ///< At results_offset: WATER_QUERY_RESULT_BYTES per request: the surface's height, the
                                       ///< depth, the velocity along x and z, the ground's height (floats), the cells' level, flags
                                       ///< (bit 0: in a tile, bit 1: wet, bits 8 to 15: the region), an unused word.
    std::uint64_t results_offset = 0;  ///< 16-byte aligned.
    std::uint32_t capacity = 0;        ///< Requests at most (WATER_MAXIMUM_QUERIES at most; 0: no batch).
};

/// @brief Names the places of a Water::request_samples() call.
struct WaterSampleTicket
{
    std::uint64_t value = 0; ///< (0: none.)

    constexpr bool operator==(const WaterSampleTicket&) const = default;
};

/// @brief The water at a place.
struct WaterSample
{
    float surface = 0.0F;     ///< The surface's height (the ground's where it is dry).
    float depth = 0.0F;       ///< In meters.
    WaterPoint velocity{};    ///< In m/s.
    float ground = 0.0F;      ///< The bed's height, raised by the obstacles on it.
    std::uint32_t level = 0;  ///< Of the cells there.
    std::uint32_t region = 0; ///< The region there, counted from 1 in the order they were added (0: none).
    bool covered = false;     ///< Whether a tile of the water is there (dry ground far from water has none).
    bool wet = false;         ///< Whether there is water.

    constexpr bool operator==(const WaterSample&) const = default;
};

/// @brief The triangles of a tile's grid of (WATER_TILE_CELLS + 1)² vertices, counterclockwise seen from above: the index
///        buffer a water's surface is drawn with, an instance per tile (WaterRenderData::tile_count).
[[nodiscard]] constexpr auto
water_grid_indices() noexcept -> std::array<std::uint16_t, std::size_t{WATER_TILE_CELLS} * WATER_TILE_CELLS * 6>
{
    std::array<std::uint16_t, std::size_t{WATER_TILE_CELLS} * WATER_TILE_CELLS * 6> indices{};
    std::size_t next = 0;
    for (std::uint32_t z = 0; z < WATER_TILE_CELLS; ++z)
    {
        for (std::uint32_t x = 0; x < WATER_TILE_CELLS; ++x)
        {
            const std::uint32_t corner = z * (WATER_TILE_CELLS + 1) + x;
            const std::uint32_t after = corner + WATER_TILE_CELLS + 1;
            for (const std::uint32_t index : {corner, after, corner + 1, corner + 1, after, after + 1})
            {
                indices[next++] = static_cast<std::uint16_t>(index);
            }
        }
    }
    return indices;
}

/// @brief A water: it moves with the steps of what made it — a WaterSimulation, or a GPU physics world
///        (physics::gpu_xpbd::create_water()) — and stops existing when destroyed. Its edits may be made from any thread at any time
///        and take effect at the start of the next step; what it reports is the last completed step's. Once what steps it is
///        destroyed, its operations throw a WaterError.
class Water final
{
public:
    /// @brief Made by what steps it (WaterSimulation::create_water(), physics::gpu_xpbd::create_water()).
    explicit Water(std::shared_ptr<WaterSolver> water) noexcept;

    /// @brief Takes the water out of what steps it (at the next step) and releases its GPU memory.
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
    /// @throws WaterError if the grid is empty, its spacing not positive, the heights not count_x × count_z finite numbers.
    void set_bathymetry(const Bathymetry& bathymetry);

    /// @brief Fills an area to a level.
    /// @throws WaterError if the area has one or two corners, or a value is not finite.
    void fill(const WaterFillDescription& fill);

    /// @brief Gives an area its own parameters, over the regions added before.
    /// @throws WaterError if the area has one or two corners, a parameter is invalid, the flow map is not count_x × count_z
    ///         finite velocities or not a river's, or the water has WATER_MAXIMUM_REGIONS regions.
    auto add_region(const WaterRegionDescription& region) -> WaterRegionHandle;

    /// @brief Changes a region (its place in the order stays).
    /// @throws WaterError as add_region(), and if @p handle names no region of this water.
    void update_region(WaterRegionHandle handle,
                       const WaterRegionDescription& region);

    /// @brief Removes a region.
    /// @throws WaterError if @p handle names no region of this water.
    void remove_region(WaterRegionHandle handle);

    /// @brief Opens the water along a segment, or puts a weir across it. Where boundaries meet, the last one added acts.
    /// @throws WaterError if a value is not finite or negative where it may not be, the segment does not touch the domain,
    ///         a weir or an edge's boundary has no length, or the water has WATER_MAXIMUM_BOUNDARIES boundaries.
    auto add_boundary(const WaterBoundaryDescription& boundary) -> WaterBoundaryHandle;

    /// @brief Changes a boundary (a discharge that swells, a gate's level).
    /// @throws WaterError as add_boundary(), and if @p handle names no boundary of this water.
    void update_boundary(WaterBoundaryHandle handle,
                         const WaterBoundaryDescription& boundary);

    /// @brief Removes a boundary (the domain's edge is a wall again there).
    /// @throws WaterError if @p handle names no boundary of this water.
    void remove_boundary(WaterBoundaryHandle handle);

    /// @brief Changes what the bodies and the water do to each other (WaterDescription::coupling at first).
    /// @throws WaterError for a density that is not positive, a scale that is negative or not finite.
    void set_coupling(const WaterCoupling& coupling);

    /// @brief What the bodies and the water do to each other, as last asked for.
    [[nodiscard]] auto coupling() const -> WaterCoupling;

    /// @brief Names the places the water's cells grow with the distance from (WaterViewer; the nearest one counts), from the next
    ///        step on, instead of those named before. Every tile that holds water then has the level its distance gives it;
    ///        shorelines and bodies far away no longer ask for the finest cells (WaterDescription::far_shoreline_level,
    ///        far_body_level), regions that name a level still have it. Without viewers the cells are as fine as the water's own rules
    ///        ask, wherever something happens. Tiles split a level a step where a viewer comes, and are joined
    ///        WaterDescription::coarsen_delay after it left. Every update of the water is as short as its finest cells ask, whatever
    ///        their number: cells half as large around a player take twice the updates everywhere.
    /// @throws WaterError for a place that is not finite, a radius that is not positive or not finite, a level above the coarsest.
    void set_viewers(std::span<const WaterViewer> viewers);

    /// @brief The last completed step's figures.
    [[nodiscard]] auto statistics() const -> WaterStatistics;

    /// @brief The dynamic bodies in the water after the last completed step, in the order of their slots.
    [[nodiscard]] auto bodies() const -> std::vector<WaterBodyState>;

    /// @brief Every active tile's cells, read back from the GPU (waits for it: to save a water, to test or inspect it — not
    ///        every frame). Call between steps.
    /// @throws WaterError when what steps it is destroyed; the graphics library's errors when the GPU fails.
    [[nodiscard]] auto read_tiles() const -> std::vector<WaterTileContents>;

    // What it shows. Passes of their own at the end of a step read the water and write buffers of their own: the simulation is
    // the same, to the last bit, whatever is shown, and what is off records nothing.

    /// @brief Whether the steps from the next one on write what a renderer draws (off at first).
    /// @throws WaterError when what steps it is destroyed (as everything below).
    void set_rendering(bool enabled);

    /// @brief What a renderer draws, of the last completed step.
    [[nodiscard]] auto render_data() const -> WaterRenderData;

    /// @brief The switch of every debug view (off at first: none runs, whatever set_debug_view() asks).
    void set_debug_enabled(bool enabled);

    /// @brief Shows or hides debug views (each bit of @p views one; none is shown at first), from the next step on.
    void set_debug_view(WaterDebugView views,
                        bool shown);

    /// @brief The views set_debug_view() asks for.
    [[nodiscard]] auto debug_views() const -> WaterDebugView;

    /// @brief What the views' passes found in the last completed step.
    [[nodiscard]] auto debug_data() const -> WaterDebugData;

    /// @brief The lines of the views the CPU draws, as of the last completed step.
    [[nodiscard]] auto debug_lines() const -> physics::DebugLines;

    /// @brief Answers @p batch's requests at the end of every step from now on (a capacity of 0: no more). Its buffers are
    ///        storage buffers of its device that outlive the batch, made with SharingMode::CONCURRENT when a queue of another
    ///        family than the steps' writes or reads them.
    /// @throws WaterError for a capacity past WATER_MAXIMUM_QUERIES, a missing or too small buffer, an offset not 16-byte
    ///         aligned.
    void set_query_batch(const WaterQueryBatchDescription& batch);

    /// @brief Asks for the water at @p points at the end of the next step (a float, a footstep): samples() gives it then.
    /// @throws WaterError for more than WATER_MAXIMUM_QUERIES points.
    [[nodiscard]] auto request_samples(std::span<const WaterPoint> points) -> WaterSampleTicket;

    /// @brief What was found at the points of @p ticket, in their order — once: it is given away (none: not answered yet, or
    ///        given before; the oldest answers nobody took are dropped past 256 tickets).
    [[nodiscard]] auto samples(WaterSampleTicket ticket) -> std::optional<std::vector<WaterSample>>;

private:
    std::shared_ptr<WaterSolver> m_water;
};

/// @brief What makes waters and moves them: a WaterSimulation, a GPU physics world (physics::gpu_xpbd::GpuWorldServices), the
///        waters of a world of any backend (WorldWaters, of gfx.water.physics). What draws or reads waters needs no more of it.
class WaterHost
{
public:
    virtual ~WaterHost() = default;

    /// @brief A water that moves with the host's steps until it is destroyed. Call between steps.
    /// @throws WaterError if @p description is invalid (every problem named).
    /// @throws BackendCapabilityError if the device lacks what the water needs (each limit with what is required).
    [[nodiscard]] virtual auto create_water(const WaterDescription& description) -> std::unique_ptr<Water> = 0;

    /// @brief The next step's GPU work waits for @p semaphore to reach @p value: that of a frame that still reads what the waters show,
    ///        or wrote a query batch's requests. Call between steps.
    virtual void wait_before_next_step(TimelineSemaphoreHandle semaphore,
                                       std::uint64_t value) noexcept = 0;

    /// @brief The timeline semaphore of the steps and the value the last one signaled: work of another queue reading what the
    ///        waters show waits for it.
    [[nodiscard]] virtual auto step_signal() const noexcept -> TimelineSemaphoreWait = 0;

protected:
    WaterHost() = default;
    WaterHost(const WaterHost&) = default;
    auto operator=(const WaterHost&) -> WaterHost& = default;
};

} // namespace gfx::water
