/// @file gpu_water.cppm
/// @brief The GPU backend's water (exported by gfx.physics.gpu_xpbd; docs/water-design.md): rivers and lakes as
///        depth-averaged shallow water on square tiles of cells, advanced by compute passes inside a GPU world's steps.
/// @code
/// auto world = gpu_xpbd::create_physics_world({}, device);
/// auto water = gpu_xpbd::create_water(*world, {.domain = {.minimum_x = -64, .minimum_z = -64, .size_x = 128, .size_z = 128}});
/// water->set_bathymetry(valley);        // the bed's heights
/// water->fill({.level = 3.0F});         // a lake
/// world->step(1.0F / 60.0F);            // the water moves with the world
/// const WaterStatistics now = water->statistics();
/// @endcode
export module gfx.physics.gpu_xpbd:water;

import std;
import gfx.core.types;
import gfx.physics.enums;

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

/// @brief The rectangle a water covers. It is grown along +x and +z to whole tiles of the coarsest level; its edges are walls.
struct WaterDomain
{
    float minimum_x = 0.0F; ///< Its smallest x.
    float minimum_z = 0.0F; ///< Its smallest z.
    float size_x = 0.0F;    ///< Its extent along x.
    float size_z = 0.0F;    ///< Its extent along z.

    constexpr bool operator==(const WaterDomain&) const = default;
};

/// @brief How water flows over its bed and under the wind.
struct WaterParameters
{
    float manning_coefficient = 0.03F; ///< The bed's roughness n, in s/m^(1/3): 0 none, 0.01 glass, 0.03 a clean river, 0.1
                                       ///< one full of weeds.
    WaterPoint wind_stress{};          ///< The wind's drag on the surface, in N/m² along x and z (a strong wind: about 1).
};

/// @brief What create_water() makes.
struct WaterDescription
{
    WaterDomain domain{};                         ///< Where the water may be.
    float finest_cell_size = 0.25F;               ///< Meters of a side of a cell of level 0.
    std::uint32_t coarsest_level = 4;             ///< The level of the largest tiles: their cells are 2^level times the finest
                                                  ///< (WATER_MAXIMUM_LEVEL at most). 0: one grid of the finest cells.
    std::uint32_t maximum_tiles = 1024;           ///< Tiles the water holds at most (its memory, allocated once: about 75 KiB
                                                  ///< each; WATER_MAXIMUM_TILES at most).
    float bed = 0.0F;                             ///< The bed's height where no bathymetry is set.
    float dry_depth = WATER_DEFAULT_DRY_DEPTH;    ///< Shallower water does not flow.
    float maximum_speed = 30.0F;                  ///< Faster water is slowed to it, in m/s (thin sheets down a fall).
    WaterFlux flux = WaterFlux::HLL;              ///< What passes between two cells.
    WaterParameters parameters{};                 ///< Roughness and wind.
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
    float minimum_surface = 0.0F;         ///< The lowest surface of the wet cells (0 when none is wet).
    float maximum_surface = 0.0F;         ///< The highest.
    float maximum_speed = 0.0F;           ///< The fastest water, in m/s.
    float cfl = 0.0F;                     ///< The CFL number of the step's updates (WATER_PLANNED_CFL).
    std::uint32_t updates_per_substep = 0; ///< Water updates in each substep of the world.
    float update_seconds = 0.0F;          ///< Duration of an update.
    std::uint32_t replays = 0;            ///< Times the step was run again with more updates (the water got faster than planned).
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
    std::vector<float> beds{};       ///< The bed's heights.
    std::vector<float> depths{};     ///< The water's depths.
    std::vector<float> momenta_x{};  ///< Depth times velocity along x.
    std::vector<float> momenta_z{};  ///< Depth times velocity along z.

    constexpr bool operator==(const WaterTileContents&) const = default;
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

    /// @brief Lays @p bathymetry over the bed. The water above a changed bed keeps its depth: its surface moves with the bed.
    /// @throws PhysicsError if the grid is empty, its spacing not positive, the heights not count_x × count_z finite numbers.
    void set_bathymetry(const Bathymetry& bathymetry);

    /// @brief Fills an area to a level.
    /// @throws PhysicsError if the area has one or two corners, or a value is not finite.
    void fill(const WaterFillDescription& fill);

    /// @brief The last completed step's figures.
    [[nodiscard]] auto statistics() const -> WaterStatistics;

    /// @brief Every active tile's cells, read back from the GPU (waits for it: to save a water, to test or inspect it — not
    ///        every frame). Call between steps.
    /// @throws PhysicsError when the world is destroyed; the graphics library's errors when the GPU fails.
    [[nodiscard]] auto read_tiles() const -> std::vector<WaterTileContents>;

private:
    std::shared_ptr<GpuWater> m_water;
};

} // namespace gfx::physics::gpu_xpbd
