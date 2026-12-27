/// @file enums.cppm
/// @brief Every enumeration and constant of the gfx water library (one file for all: no other file of the library defines
///        either); the enumeration machinery (traits, verification, bitmask operators, spelling and parsing) comes from
///        gfx.core.enums, which this module re-exports. Design: docs/water-design.md.
///
/// Conventions: enumerators and constants use SCREAMING_SNAKE_CASE and full words; names that platform headers define as macros
/// are avoided, which a CTest test checks.
export module gfx.water.enums;

import std;
export import gfx.core.enums;

export namespace gfx::water
{

// The bitmask operators and helpers of gfx, found by argument-dependent lookup for the bitmask enumerations of this
// namespace too.
using gfx::operator|;
using gfx::operator&;
using gfx::operator^;
using gfx::operator~;
using gfx::operator|=;
using gfx::operator&=;
using gfx::operator^=;
using gfx::has_all;
using gfx::has_any;
using gfx::is_empty;
using gfx::to_string;

// =================================================================================================
// Enumerations
// =================================================================================================

/// @brief A part of the water libraries: errors name it ("[gfx::water::SIMULATION] ...").
enum class WaterSubsystem : std::uint8_t
{
    SIMULATION, ///< Waters and what steps them.
    DRAWING,    ///< Their drawing.
};

/// @brief What moves the water of a region (WaterRegionDescription).
enum class WaterRegionMode : std::uint8_t
{
    LAKE,  ///< Gravity, the bed's friction and the wind.
    RIVER, ///< Pulled too toward a velocity: its flow map's, else the one its slope gives it.
};

/// @brief What a boundary of a water does along its segment (WaterBoundaryDescription).
enum class WaterBoundaryKind : std::uint8_t
{
    INFLOW_DISCHARGE, ///< Gives a discharge (an inlet on the domain's edge, a spring inside it).
    INFLOW_LEVEL,     ///< Water outside at a level, running in at a velocity; inside the domain: the water held at the level.
    OUTFLOW_LEVEL,    ///< Water outside at a level; inside the domain: a drain of what is above the level.
    OUTFLOW_FREE,     ///< What reaches it leaves (a fall at the domain's edge, a hole inside it).
    WEIR,             ///< A wall the water passes over, by the discharge of a weir.
};

/// @brief How a water computes what passes between two cells.
enum class WaterFlux : std::uint8_t
{
    HLL,     ///< Harten, Lax and van Leer's two waves with Einfeldt's speeds.
    RUSANOV, ///< One wave of the fastest speed both ways: more diffusive (comparisons, debugging).
};

/// @brief What a water shows of itself (Water::set_debug_view()): heatmaps over its surface (one at a
///        time: the first in this order), lines, figures. None changes the simulation.
enum class WaterDebugView : std::uint64_t
{
    NONE = 0, ///< No bit.
    QUADTREE = 1ULL << 0, ///< Lines: the edges of the tiles, a color per level (dry tiles: darker).
    LOD_LEVELS = 1ULL << 1, ///< Heatmap: the tiles' levels.
    LOD_SEAMS = 1ULL << 2, ///< Lines: the edges of tiles beside coarser ones.
    LOD_REFINEMENT_TRIGGERS = 1ULL << 3, ///< Lines: what asks for finer tiles: moving bodies' ways, obstacles, the tiles at the water's edge.
    TILE_ACTIVITY = 1ULL << 4, ///< Lines: the tiles that came (green) and went (red) in the last moments, those that are still (gray).
    OBSTACLE_FLAGS = 1ULL << 5, ///< Heatmap: what the cells are (WaterCellClass).
    POROSITY = 1ULL << 6, ///< Heatmap: the share of the cells open to water.
    FORM_DRAG = 1ULL << 7, ///< Heatmap: the speed posts take from the water, in m/s per second.
    VERTICAL_OVERLAP = 1ULL << 8, ///< Lines: obstacles and moving bodies above the surface (gray), through it (orange), under it (blue).
    FLOOD_ENVELOPE = 1ULL << 9, ///< Lines: the ground water may rise to, whose tiles stay while dry.
    HEIGHT = 1ULL << 10, ///< Heatmap: the water's depth.
    SURFACE = 1ULL << 11, ///< Heatmap: the surface's height.
    VELOCITY = 1ULL << 12, ///< Lines (made on the GPU): the water's velocity, an arrow per 4 x 4 cells.
    FROUDE = 1ULL << 13, ///< Heatmap: the water's speed over that of its waves (above 1 it shoots).
    WET_DRY = 1ULL << 14, ///< Heatmap: wet cells (1), films (one half), dry ones (0).
    BOUNDARY_CONDITIONS = 1ULL << 15, ///< Lines: the boundaries (inflow green, outflow red, weir yellow) and their sponges.
    CFL = 1ULL << 16, ///< Heatmap: the share of a cell water and waves cross in an update.
    BUOYANCY_FORCES = 1ULL << 17, ///< Lines: what lifts each body (green), drags it (red), both together (white).
    SUBMERGED_VOLUME = 1ULL << 18, ///< Lines: balls of each body's volume and of its volume under the surface.
    BODY_SOURCES = 1ULL << 19, ///< Heatmap: the height bodies take up in the cells' water.
    ADDED_MASS = 1ULL << 20, ///< Lines: a ball of the water moving with each body.
    MASS_CONSERVATION = 1ULL << 21, ///< Figures: the water's volume and what each step changes of it (WaterStatistics).
    LEVEL_SEAM_FLUX = 1ULL << 22, ///< Lines (made on the GPU): what passes the seams between levels, red where their sides differ.
    WELL_BALANCED_RESIDUAL = 1ULL << 23, ///< Heatmap: how fast the depth of water at rest changes: 0, or the solver is at fault.
    NAN_OVERLAY = 1ULL << 24, ///< Heatmap: the cells whose state is not a number.
    RIPPLES = 1ULL << 25, ///< Heatmap: how fast the surface rises or falls (the waves; 0 over water that only flows). Lines: a box around each body in the water, the brighter the faster it moves through it, and an arrow along that motion.
};

/// @brief How WaterRenderer colors a debug heatmap (values its shaders share).
enum class WaterHeatColors : std::uint32_t
{
    SCALE = 0,   ///< A palette over its range.
    LEVELS = 1,  ///< A color a level.
    CLASSES = 2, ///< A color a class of cell.
    WET = 3,     ///< Dry, a film, wet.
    FAULT = 4,   ///< Magenta where it is not 0.
    BOTH = 5,    ///< Dark in the middle of its range, warm above, cold below.
};

/// @brief The triangles of a NearWater shown as lines, to see what is drawn and how the GPU cuts it.
enum class NearWaterMesh : std::uint8_t
{
    HIDDEN,
    DRAWN,     ///< Over the water: the window's, colored by how finely they are cut, and the simulation's tiles beyond it.
    ALONE,     ///< The same without the water.
    SIMULATED, ///< Over the water: the simulation's cells, two triangles each, inside the window too.
};

/// @brief What a piece of a body is to the ripples of a NearWater (values its shaders share).
enum class NearWaterBodyForm : std::uint8_t
{
    SPHERE = 0,
    CAPSULE = 1,
    CYLINDER = 2,
    BOX = 3,
    HULL = 4,
};

/// @brief What a cell of water is (WaterDebugView::OBSTACLE_FLAGS).
enum class WaterCellClass : std::uint8_t
{
    DRY, ///< Ground above the water.
    WET, ///< Water over the bed.
    SUBMERGED, ///< Water over an obstacle.
    PIERCED, ///< An obstacle that stands out of the water.
    NARROWED, ///< Posts, a gate or an underside leave a part of it open.
};

// =================================================================================================
// Constants
// =================================================================================================

/// @brief Cells along a side of a tile of a water, whatever its level.
inline constexpr std::uint32_t WATER_TILE_CELLS = 32;

/// @brief Ghost cells beyond each side of a water tile (what a second-order flux through its last face reads).
inline constexpr std::uint32_t WATER_HALO_CELLS = 2;

/// @brief Invocations of a workgroup of the water's passes (a quarter of a tile's cells); devices without workgroups this
///        large cannot run water.
inline constexpr std::uint32_t WATER_WORKGROUP_SIZE = 256;

/// @brief The coarsest level of a water's tiles at most (cells 2^7 times the finest).
inline constexpr std::uint32_t WATER_MAXIMUM_LEVEL = 7;

/// @brief Tiles of a water's pool at most (its largest buffer within WATER_STORAGE_BUFFER_RANGE).
inline constexpr std::uint32_t WATER_MAXIMUM_TILES = 6144;

/// @brief Depth, in meters, up to which a water cell is dry by default: its water does not flow.
inline constexpr float WATER_DEFAULT_DRY_DEPTH = 0.001F;

/// @brief What a water's bed and fills are rounded to, in meters (2^-12): depth = level - bed and back are then exact, so a
///        lake filled at rest stays at rest to the last bit.
inline constexpr float WATER_BED_QUANTUM = 1.0F / 4096.0F;

/// @brief The CFL number a water's updates are planned for: the share of a cell the fastest water and waves cross in an
///        update, summed over both axes (up to one half, no cell gives more water than it has).
inline constexpr float WATER_PLANNED_CFL = 0.45F;

/// @brief How much faster than in the last step water may get before its plan is too coarse.
inline constexpr float WATER_CFL_GROWTH = 1.25F;

/// @brief The CFL number above which a step is replayed with more water updates.
inline constexpr float WATER_MAXIMUM_CFL = 0.9F;

/// @brief Water updates in a substep at most (beyond: WaterError; cells far too small for the depth).
inline constexpr std::uint32_t WATER_MAXIMUM_UPDATES = 32;

/// @brief Tiles of the finest level a water's domain holds at most (the CPU's quadtree lists them all).
inline constexpr std::uint32_t WATER_MAXIMUM_FINEST_TILES = 1U << 22U;

/// @brief Cells beside a tile's edge in which water counts as running toward the ground beyond: that ground gets a tile at
///        the next step (at 30 m/s water crosses two cells of 0.25 m in a step of 1/60 s).
inline constexpr std::uint32_t WATER_FRONT_CELLS = 4;

/// @brief Regions of a water at most.
inline constexpr std::uint32_t WATER_MAXIMUM_REGIONS = 255;

/// @brief Boundaries of a water at most (weirs included).
inline constexpr std::uint32_t WATER_MAXIMUM_BOUNDARIES = 255;

/// @brief The discharge coefficient of a broad crest, (2/3)^(3/2): a weir passes C √g H^(3/2) m³/s per meter, H the head
///        above its crest (a sharp crest: about 0.6).
inline constexpr float WATER_WEIR_COEFFICIENT = 0.544F;

/// @brief What posts in a cell of water leave open of its width at least, short of closing it.
inline constexpr float WATER_MINIMUM_OPEN_SHARE = 0.05F;

/// @brief How far above the water a kinematic obstacle raises the bed at most, in meters: the water it takes the place of is
///        pushed out around it, not lifted over it.
inline constexpr float WATER_OBSTACLE_FREEBOARD = 0.5F;

/// @brief The density of fresh water, in kg/m³.
inline constexpr float WATER_DENSITY = 1000.0F;

/// @brief The speed of a rising or falling surface, in m/s, at which the range of WaterDebugView::RIPPLES ends (so that a
///        waterfall does not hide the small waves beside it).
inline constexpr float WATER_RIPPLE_SPEED = 0.1F;

/// @brief The length, in cells of the tile it is in, of the ripple WaterParameters::ripple_reach is about: shorter ones
///        fade sooner (with the square of their length), longer ones later.
inline constexpr std::uint32_t WATER_RIPPLE_CELLS = 16;

/// @brief The speed, in m/s, below which a body's drag in water falls no more: what floats comes to rest.
inline constexpr float WATER_SLOW_DRAG_SPEED = 0.1F;

/// @brief How much of the critical damping the bobbing and rolling of what floats has by default, beside the waves it makes.
inline constexpr float WATER_BOB_DAMPING = 0.2F;

/// @brief How far, in meters, a body may stray in a step from where its velocity takes it: the cells around it that much
///        farther still give it its place in the water.
inline constexpr float WATER_BODY_MARGIN = 0.25F;

/// @brief The speed, in m/s, under which a tile of water counts as still (WaterDescription::still_speed): that of a
///        ripple half a millimeter high in three meters of water,
inline constexpr float WATER_STILL_SPEED = 0.001F;
/// @brief and the seconds after which still tiles among still tiles are no longer simulated.
inline constexpr float WATER_STILL_SECONDS = 0.5F;

/// @brief The speed, in m/s, at which a body that falls into a water or leaps out of it has the finest cells around it however
///        far from the water's viewers it is (Water::set_viewers()): what falls 12 cm. What floats or drifts is slower.
inline constexpr float WATER_PLUNGE_SPEED = 1.5F;

/// @brief The change of the acceleration water gives a sleeping body, in m/s², that wakes it (half a centimeter of water for a
///        body a quarter of a meter deep in it),
inline constexpr float WATER_WAKE_ACCELERATION = 0.2F;
/// @brief and of the angular acceleration, in rad/s².
inline constexpr float WATER_WAKE_ANGULAR_ACCELERATION = 0.5F;

/// @brief Words of what a water gives a renderer (gfx/water/water.glsl): a tile, a vertex of its surface,
inline constexpr std::uint32_t WATER_RENDER_TILE_WORDS = 8;
inline constexpr std::uint32_t WATER_VERTEX_WORDS = 5;
/// @brief a curtain (water falling over an edge one cell wide; the pieces it is drawn in), a vertex of the debug lines.
inline constexpr std::uint32_t WATER_CURTAIN_WORDS = 12;
inline constexpr std::uint32_t WATER_CURTAIN_SEGMENTS = 8;
inline constexpr std::uint32_t WATER_LINE_WORDS = 4;

/// @brief Curtains a water draws at most (the others are left out).
inline constexpr std::uint32_t WATER_MAXIMUM_CURTAINS = 16384;

/// @brief Places a water's query batch, or the samples a step answers, hold at most.
inline constexpr std::uint32_t WATER_MAXIMUM_QUERIES = 16384;

/// @brief Bytes of a water query batch's header (its request count, then padding), of a request and of a result.
inline constexpr std::uint32_t WATER_QUERY_HEADER_BYTES = 16;
inline constexpr std::uint32_t WATER_QUERY_REQUEST_BYTES = 16;
inline constexpr std::uint32_t WATER_QUERY_RESULT_BYTES = 32;

/// @brief Bindless storage buffers a water needs free in its device's table.
inline constexpr std::uint32_t WATER_STORAGE_BUFFERS = 48;

/// @brief Bytes a storage buffer of a water has at most: what every device can address (Vulkan's minimum of
///        maxStorageBufferRange).
inline constexpr std::uint64_t WATER_STORAGE_BUFFER_RANGE = std::uint64_t{1} << 27U;

/// @brief Bytes of shared memory the water's passes use at most.
inline constexpr std::uint32_t WATER_SHARED_MEMORY_SIZE = 16384;

/// @brief Substeps of a step of WaterSimulation by default (those of a physics world: SolverDescription::sub_steps).
inline constexpr std::uint32_t WATER_DEFAULT_SUBSTEPS = 4;

/// @brief GPU scopes of a step WaterSimulation times at most.
inline constexpr std::uint32_t WATER_TIMED_SCOPES = 1024;

} // namespace gfx::water

export namespace gfx
{

template<>
struct EnumerationTraits<water::WaterSubsystem>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::string_view BACKEND_LIBRARY = "gfx::water"; ///< Errors print "gfx::water::SIMULATION".
    static constexpr std::array NAMES{
        EnumeratorName{water::WaterSubsystem::SIMULATION, "SIMULATION"},
        EnumeratorName{water::WaterSubsystem::DRAWING, "DRAWING"},
    };
};

template<>
struct EnumerationTraits<water::WaterRegionMode>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{water::WaterRegionMode::LAKE, "LAKE"},
        EnumeratorName{water::WaterRegionMode::RIVER, "RIVER"},
    };
};

template<>
struct EnumerationTraits<water::WaterBoundaryKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{water::WaterBoundaryKind::INFLOW_DISCHARGE, "INFLOW_DISCHARGE"},
        EnumeratorName{water::WaterBoundaryKind::INFLOW_LEVEL, "INFLOW_LEVEL"},
        EnumeratorName{water::WaterBoundaryKind::OUTFLOW_LEVEL, "OUTFLOW_LEVEL"},
        EnumeratorName{water::WaterBoundaryKind::OUTFLOW_FREE, "OUTFLOW_FREE"},
        EnumeratorName{water::WaterBoundaryKind::WEIR, "WEIR"},
    };
};

template<>
struct EnumerationTraits<water::WaterFlux>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{water::WaterFlux::HLL, "HLL"},
        EnumeratorName{water::WaterFlux::RUSANOV, "RUSANOV"},
    };
};

template<>
struct EnumerationTraits<water::WaterDebugView>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{water::WaterDebugView::QUADTREE, "QUADTREE"},
        EnumeratorName{water::WaterDebugView::LOD_LEVELS, "LOD_LEVELS"},
        EnumeratorName{water::WaterDebugView::LOD_SEAMS, "LOD_SEAMS"},
        EnumeratorName{water::WaterDebugView::LOD_REFINEMENT_TRIGGERS, "LOD_REFINEMENT_TRIGGERS"},
        EnumeratorName{water::WaterDebugView::TILE_ACTIVITY, "TILE_ACTIVITY"},
        EnumeratorName{water::WaterDebugView::OBSTACLE_FLAGS, "OBSTACLE_FLAGS"},
        EnumeratorName{water::WaterDebugView::POROSITY, "POROSITY"},
        EnumeratorName{water::WaterDebugView::FORM_DRAG, "FORM_DRAG"},
        EnumeratorName{water::WaterDebugView::VERTICAL_OVERLAP, "VERTICAL_OVERLAP"},
        EnumeratorName{water::WaterDebugView::FLOOD_ENVELOPE, "FLOOD_ENVELOPE"},
        EnumeratorName{water::WaterDebugView::HEIGHT, "HEIGHT"},
        EnumeratorName{water::WaterDebugView::SURFACE, "SURFACE"},
        EnumeratorName{water::WaterDebugView::VELOCITY, "VELOCITY"},
        EnumeratorName{water::WaterDebugView::FROUDE, "FROUDE"},
        EnumeratorName{water::WaterDebugView::WET_DRY, "WET_DRY"},
        EnumeratorName{water::WaterDebugView::BOUNDARY_CONDITIONS, "BOUNDARY_CONDITIONS"},
        EnumeratorName{water::WaterDebugView::CFL, "CFL"},
        EnumeratorName{water::WaterDebugView::BUOYANCY_FORCES, "BUOYANCY_FORCES"},
        EnumeratorName{water::WaterDebugView::SUBMERGED_VOLUME, "SUBMERGED_VOLUME"},
        EnumeratorName{water::WaterDebugView::BODY_SOURCES, "BODY_SOURCES"},
        EnumeratorName{water::WaterDebugView::ADDED_MASS, "ADDED_MASS"},
        EnumeratorName{water::WaterDebugView::MASS_CONSERVATION, "MASS_CONSERVATION"},
        EnumeratorName{water::WaterDebugView::LEVEL_SEAM_FLUX, "LEVEL_SEAM_FLUX"},
        EnumeratorName{water::WaterDebugView::WELL_BALANCED_RESIDUAL, "WELL_BALANCED_RESIDUAL"},
        EnumeratorName{water::WaterDebugView::NAN_OVERLAY, "NAN_OVERLAY"},
        EnumeratorName{water::WaterDebugView::RIPPLES, "RIPPLES"},
    };
};

template<>
struct EnumerationTraits<water::WaterHeatColors>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{water::WaterHeatColors::SCALE, "SCALE"},
        EnumeratorName{water::WaterHeatColors::LEVELS, "LEVELS"},
        EnumeratorName{water::WaterHeatColors::CLASSES, "CLASSES"},
        EnumeratorName{water::WaterHeatColors::WET, "WET"},
        EnumeratorName{water::WaterHeatColors::FAULT, "FAULT"},
        EnumeratorName{water::WaterHeatColors::BOTH, "BOTH"},
    };
};

template<>
struct EnumerationTraits<water::NearWaterMesh>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{water::NearWaterMesh::HIDDEN, "HIDDEN"},
        EnumeratorName{water::NearWaterMesh::DRAWN, "DRAWN"},
        EnumeratorName{water::NearWaterMesh::ALONE, "ALONE"},
        EnumeratorName{water::NearWaterMesh::SIMULATED, "SIMULATED"},
    };
};

template<>
struct EnumerationTraits<water::NearWaterBodyForm>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{water::NearWaterBodyForm::SPHERE, "SPHERE"},
        EnumeratorName{water::NearWaterBodyForm::CAPSULE, "CAPSULE"},
        EnumeratorName{water::NearWaterBodyForm::CYLINDER, "CYLINDER"},
        EnumeratorName{water::NearWaterBodyForm::BOX, "BOX"},
        EnumeratorName{water::NearWaterBodyForm::HULL, "HULL"},
    };
};

template<>
struct EnumerationTraits<water::WaterCellClass>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{water::WaterCellClass::DRY, "DRY"},
        EnumeratorName{water::WaterCellClass::WET, "WET"},
        EnumeratorName{water::WaterCellClass::SUBMERGED, "SUBMERGED"},
        EnumeratorName{water::WaterCellClass::PIERCED, "PIERCED"},
        EnumeratorName{water::WaterCellClass::NARROWED, "NARROWED"},
    };
};

} // namespace gfx

namespace gfx::enumeration_verification
{

static_assert(verify<water::WaterSubsystem>(), "EnumerationTraits<water::WaterSubsystem>::NAMES is out of sync with the enumeration");
static_assert(verify<water::WaterRegionMode>(), "EnumerationTraits<water::WaterRegionMode>::NAMES is out of sync with the enumeration");
static_assert(verify<water::WaterBoundaryKind>(), "EnumerationTraits<water::WaterBoundaryKind>::NAMES is out of sync with the enumeration");
static_assert(verify<water::WaterFlux>(), "EnumerationTraits<water::WaterFlux>::NAMES is out of sync with the enumeration");
static_assert(verify<water::WaterDebugView>(), "EnumerationTraits<water::WaterDebugView>::NAMES is out of sync with the enumeration");
static_assert(verify<water::WaterCellClass>(), "EnumerationTraits<water::WaterCellClass>::NAMES is out of sync with the enumeration");
static_assert(verify<water::WaterHeatColors>(), "EnumerationTraits<water::WaterHeatColors>::NAMES is out of sync with the enumeration");
static_assert(verify<water::NearWaterMesh>(), "EnumerationTraits<water::NearWaterMesh>::NAMES is out of sync with the enumeration");
static_assert(verify<water::NearWaterBodyForm>(), "EnumerationTraits<water::NearWaterBodyForm>::NAMES is out of sync with the enumeration");

} // namespace gfx::enumeration_verification
