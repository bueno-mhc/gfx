// Water: the application's object, and GpuWater: the tile pool on the GPU, the edits' passes, a step's updates (ghost
// cells, then the fused update of water_update.comp), the tiles' summaries and what they decide: whether the updates were
// short enough (else the step is run again with more) and how many the next step takes.
module;

#include <gfx/profiler.hpp>
#include <stddef.h>

module gfx.physics.gpu_xpbd;

import gfx.profiler;
import gfx.profiler.graphics;

import std;
import gfx.core.handles;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.physics.enums;
import gfx.physics.errors;
import gfx.physics.handles;
import gfx.physics.gpu_xpbd.shaders;
import :settings;
import :probing;
import :resources;
import :water;
import :water_state;

namespace gfx::physics::gpu_xpbd
{

namespace
{

// ===================================================================================================== shared layouts

/// Values of a plane of a tile: its cells and their ghosts.
constexpr std::uint32_t TILE_ROW = WATER_TILE_CELLS + 2 * WATER_HALO_CELLS;
constexpr std::uint32_t TILE_VALUES = TILE_ROW * TILE_ROW;
constexpr std::uint64_t PLANE_BYTES = std::uint64_t{TILE_VALUES} * sizeof(float);
/// Planes of the water's state (depth, momentum along x and z) and of what it flows over (bed, bed raised by obstacles,
/// the bodies' displacement, the open share), and of what regions and boundaries make of its cells (marks, the flow map's
/// velocity, the boundary's share).
constexpr std::uint64_t STATE_TILE_BYTES = 3 * PLANE_BYTES;
constexpr std::uint64_t FIELD_TILE_BYTES = 4 * PLANE_BYTES;
constexpr std::uint64_t MARK_TILE_BYTES = 4 * PLANE_BYTES;
static_assert(WATER_MAXIMUM_TILES * std::max(FIELD_TILE_BYTES, MARK_TILE_BYTES) <= GPU_XPBD_STORAGE_BUFFER_RANGE, "a water's buffers must be addressable on every device");

/// What every pass of a water reads (WaterParameters in water.glsl).
struct GpuWaterParameters
{
    float minimum_x = 0.0F;        ///< The domain's corner.
    float minimum_z = 0.0F;
    float finest_cell_size = 0.0F; ///< Of level 0.
    float gravity = 0.0F;          ///< Downward, positive.
    float update_seconds = 0.0F;   ///< Of an update.
    float dry_depth = 0.0F;
    float maximum_speed = 0.0F;
    float default_bed = 0.0F;      ///< Where no bathymetry covers.
    std::uint32_t flux = 0;        ///< WaterFlux.
    std::uint32_t finest_cells_x = 0; ///< The domain in cells of level 0.
    std::uint32_t finest_cells_z = 0;
    std::uint32_t active_count = 0;   ///< Active tiles.
    std::uint32_t region_count = 0;   ///< Regions (the first: the description's parameters).
    std::uint32_t boundary_count = 0;
    std::uint32_t tiles = 0;          ///< Bindless indices: the headers,
    std::uint32_t active_tiles = 0;   ///< the active slots,
    std::uint32_t fields = 0;         ///< the fields,
    std::uint32_t marks = 0;          ///< the marks,
    std::uint32_t summaries = 0;      ///< the summaries,
    std::uint32_t bathymetries = 0;   ///< the bathymetries' records,
    std::uint32_t heights = 0;        ///< and heights,
    std::uint32_t regions = 0;        ///< the regions' records,
    std::uint32_t points = 0;         ///< their corners and flow velocities,
    std::uint32_t boundaries = 0;     ///< the boundaries' records.
    std::array<std::uint32_t, 8> reserved{};
};
static_assert(sizeof(GpuWaterParameters) == 128 && offsetof(GpuWaterParameters, tiles) == 56);

/// What lies beyond a side of a tile (WaterTile.sides, 8 bits per side: low x, high x, low z, high z).
enum class Beyond : std::uint32_t
{
    WALL = 0,       ///< The domain's edge.
    SAME_LEVEL = 1, ///< A tile of its level.
};

/// A tile's header (WaterTile in water.glsl).
struct GpuWaterTile
{
    std::uint32_t x = 0;                      ///< Its place among the tiles of its level.
    std::uint32_t z = 0;
    std::uint32_t level = 0;                  ///< Its level.
    std::uint32_t sides = 0;                  ///< Beyond each side.
    std::array<std::uint32_t, 8> neighbors{}; ///< Two slots per side.
    std::uint32_t cells_x = WATER_TILE_CELLS; ///< Its cells inside the domain.
    std::uint32_t cells_z = WATER_TILE_CELLS;
    std::uint32_t flags = 0;                  ///< TILE_HAS_BOUNDARY.
    std::uint32_t reserved = 0;
};
static_assert(sizeof(GpuWaterTile) == 64);

/// GpuWaterTile::flags: a boundary (or its sponge) may reach the tile.
constexpr std::uint32_t TILE_HAS_BOUNDARY = 1;

/// A region's record (WaterRegion in water.glsl).
struct GpuWaterRegion
{
    std::uint32_t mode = 0;           ///< WaterRegionMode.
    float manning = 0.0F;             ///< Roughness.
    float wind_x = 0.0F;              ///< Wind stress over the density.
    float wind_z = 0.0F;
    float form_drag = 0.0F;           ///< The posts' drag coefficient.
    float relaxation_rate = 0.0F;     ///< A river's, per second (a lake: 0).
    std::uint32_t first_corner = 0;   ///< Its polygon, among the points.
    std::uint32_t corner_count = 0;
    float flow_minimum_x = 0.0F;      ///< Its flow map.
    float flow_minimum_z = 0.0F;
    float flow_spacing = 1.0F;
    std::uint32_t flow_count_x = 0;
    std::uint32_t flow_count_z = 0;
    std::uint32_t first_velocity = 0; ///< Among the points.
    std::array<std::uint32_t, 2> reserved{};
};
static_assert(sizeof(GpuWaterRegion) == 64);

/// A boundary's record (WaterBoundary in water.glsl).
struct GpuWaterBoundary
{
    std::uint32_t kind = 0;           ///< WaterBoundaryKind.
    std::uint32_t edge = 0;           ///< The side of the domain it lies on + 1 (0: inside).
    WaterPoint first{};               ///< Its segment inside the domain.
    WaterPoint second{};
    float level = 0.0F;               ///< Rounded as beds are.
    float discharge = 0.0F;           ///< m³/s; a weir: its C, less what the steps of its faces add to its length.
    float unit_discharge = 0.0F;      ///< m²/s.
    WaterPoint velocity{};            ///< Given, or the direction into the domain.
    std::uint32_t velocity_given = 0;
    float sponge_width = 0.0F;
    float inverse_length = 0.0F;      ///< 0 for a point.
    std::array<std::uint32_t, 2> reserved{};
};
static_assert(sizeof(GpuWaterBoundary) == 64);

/// A bathymetry's record (water_tiles.comp).
struct GpuBathymetry
{
    float minimum_x = 0.0F;
    float minimum_z = 0.0F;
    float spacing = 0.0F;
    std::uint32_t count_x = 0;
    std::uint32_t count_z = 0;
    std::uint32_t first = 0; ///< Its first height.
    std::array<std::uint32_t, 2> reserved{};
};
static_assert(sizeof(GpuBathymetry) == 32);

/// A tile's summary (SUMMARY_* in water.glsl).
struct GpuWaterSummary
{
    std::uint32_t wet_cells = 0;
    std::uint32_t non_finite_cells = 0;
    float minimum_surface = 0.0F;
    float maximum_surface = 0.0F;
    float depth_sum = 0.0F;
    float maximum_speed = 0.0F;
    float first_rate = 0.0F;   ///< The largest share of a cell crossed per second, in the step's first update,
    float maximum_rate = 0.0F; ///< in all of them.
    std::uint32_t clamped_cells = 0;
    std::array<float, 4> exchanged{}; ///< The depth the boundaries gave the cells of each quarter.
    std::array<std::uint32_t, 3> reserved{};
};
static_assert(sizeof(GpuWaterSummary) == 64);

/// The push constants of the water's passes (water.glsl).
struct WaterPush
{
    std::uint32_t parameters = 0; ///< Bindless indices: the parameters,
    std::uint32_t source = 0;     ///< the state read,
    std::uint32_t target = 0;     ///< the state written;
    std::uint32_t mode = 0;       ///< the pass's mode;
    std::uint32_t list = 0;       ///< a list of tiles or corners,
    std::uint32_t first = 0;      ///< its first entry used,
    std::uint32_t count = 0;      ///< how many (corners, or bathymetries laid).
    float level = 0.0F;           ///< A fill's surface
    float velocity_x = 0.0F;      ///< and velocity.
    float velocity_z = 0.0F;
};

/// The modes of water_tiles.comp.
enum class TilePass : std::uint32_t
{
    ACTIVATE = 0,
    SAMPLE_BED = 1,
    FILL = 2,
};

// ===================================================================================================== checks

constexpr std::string_view CREATE_WATER = "gpu_xpbd::create_water";

/// The place of a tile: its level and its place among that level's tiles.
struct TilePlace
{
    std::uint32_t level = 0;
    std::uint32_t x = 0;
    std::uint32_t z = 0;
};

/// Throws a PhysicsError naming every problem of @p problems (nothing when there is none).
void
throw_problems(std::string_view operation,
               std::span<const std::string> problems,
               std::string_view suggestion)
{
    if (problems.empty())
    {
        return;
    }
    std::string text;
    for (const std::string& problem : problems)
    {
        text += text.empty() ? problem : "; " + problem;
    }
    throw PhysicsError({.backend = PhysicsBackendKind::GPU_XPBD, .operation = std::string{operation}, .problem = std::move(text), .suggestion = std::string{suggestion}});
}

/// The cells of the coarsest level along an extent of @p size meters: an even number (a tile's ghost cells beyond the
/// domain's edge mirror two of its own).
[[nodiscard]] auto
coarsest_cells(float size,
               const WaterDescription& description) noexcept -> double
{
    const double cell = static_cast<double>(description.finest_cell_size) * static_cast<double>(1U << description.coarsest_level);
    return 2.0 * std::ceil(static_cast<double>(size) / (2.0 * cell) - 1e-6);
}

/// The tiles of the coarsest level along an extent of @p size meters.
[[nodiscard]] auto
coarsest_tiles(float size,
               const WaterDescription& description) noexcept -> double
{
    return std::ceil(coarsest_cells(size, description) / WATER_TILE_CELLS);
}

/// What is wrong with @p parameters.
[[nodiscard]] auto
parameter_problems(const WaterParameters& parameters,
                   WaterRegionMode mode) -> std::vector<std::string>
{
    std::vector<std::string> problems;
    if (!std::isfinite(parameters.manning_coefficient) || parameters.manning_coefficient < 0.0F)
    {
        problems.push_back(std::format("a Manning coefficient of {}", parameters.manning_coefficient));
    }
    if (!std::isfinite(parameters.wind_stress.x) || !std::isfinite(parameters.wind_stress.z))
    {
        problems.emplace_back("a wind stress that is not finite");
    }
    if (mode == WaterRegionMode::RIVER && (!std::isfinite(parameters.relaxation_time) || parameters.relaxation_time <= 0.0F))
    {
        problems.push_back(std::format("a relaxation time of {} s", parameters.relaxation_time));
    }
    return problems;
}

/// What is wrong with a polygon of @p corners (none: everywhere).
[[nodiscard]] auto
area_problems(std::span<const WaterPoint> corners) -> std::vector<std::string>
{
    std::vector<std::string> problems;
    if (!corners.empty() && corners.size() < 3)
    {
        problems.push_back(std::format("an area of {} corners", corners.size()));
    }
    if (!std::ranges::all_of(corners, [](const WaterPoint& corner) { return std::isfinite(corner.x) && std::isfinite(corner.z); }))
    {
        problems.emplace_back("a corner that is not finite");
    }
    return problems;
}

/// @p description, checked.
[[nodiscard]] auto
checked(const WaterDescription& description) -> const WaterDescription&
{
    std::vector<std::string> problems;
    const auto require = [&problems](bool holds, std::string problem) {
        if (!holds)
        {
            problems.push_back(std::move(problem));
        }
    };
    const WaterDomain& domain = description.domain;
    const bool sized = std::isfinite(domain.minimum_x) && std::isfinite(domain.minimum_z) && std::isfinite(domain.size_x) && std::isfinite(domain.size_z) &&
                       domain.size_x > 0.0F && domain.size_z > 0.0F;
    require(sized, std::format("a domain of {} m x {} m at ({}, {})", domain.size_x, domain.size_z, domain.minimum_x, domain.minimum_z));
    const bool celled = std::isfinite(description.finest_cell_size) && description.finest_cell_size > 0.0F;
    require(celled, std::format("a finest cell of {} m", description.finest_cell_size));
    const bool leveled = description.coarsest_level <= WATER_MAXIMUM_LEVEL;
    require(leveled, std::format("a coarsest level of {} (at most {})", description.coarsest_level, WATER_MAXIMUM_LEVEL));
    require(description.maximum_tiles > 0 && description.maximum_tiles <= WATER_MAXIMUM_TILES,
            std::format("{} tiles (1 to {})", description.maximum_tiles, WATER_MAXIMUM_TILES));
    if (sized && celled && leveled)
    {
        const double tiles = coarsest_tiles(domain.size_x, description) * coarsest_tiles(domain.size_z, description);
        require(tiles <= static_cast<double>(description.maximum_tiles),
                std::format("the domain needs {:.0f} tiles of level {}, the pool holds {}", tiles, description.coarsest_level, description.maximum_tiles));
    }
    require(std::isfinite(description.bed), "a bed that is not a finite height");
    require(std::isfinite(description.dry_depth) && description.dry_depth > 0.0F, std::format("a dry depth of {} m", description.dry_depth));
    require(std::isfinite(description.maximum_speed) && description.maximum_speed > 0.0F, std::format("a maximum speed of {} m/s", description.maximum_speed));
    problems.append_range(parameter_problems(description.parameters, WaterRegionMode::LAKE));
    throw_problems(CREATE_WATER, problems, "give a domain and cells of a positive size, a pool that holds the domain's coarsest tiles, and finite values");
    return description;
}

/// @p device, checked for what the water's passes need beyond the world's.
[[nodiscard]] auto
checked(Device& device,
        const GpuXpbdCapabilities& capabilities) -> Device&
{
    const DeviceLimits& limits = device.physical_device().properties().limits;
    const BindlessTableUsage bindless = device.bindless_usage();
    const std::uint32_t capacity = bindless.capacity[static_cast<std::size_t>(std::to_underlying(BindlessResourceKind::STORAGE_BUFFER))];
    const std::uint32_t used = bindless.used_by(BindlessResourceKind::STORAGE_BUFFER);
    const std::uint32_t free = capacity > used ? capacity - used : 0;
    const std::uint32_t invocations = std::min(limits.maximum_compute_workgroup_invocations, limits.maximum_compute_workgroup_size[0]);
    std::vector<MissingCapability> missing;
    if (invocations < WATER_WORKGROUP_SIZE)
    {
        missing.push_back({.name = "compute workgroup invocations (water)", .required = std::to_string(WATER_WORKGROUP_SIZE), .reported = std::to_string(invocations)});
    }
    if (free < WATER_STORAGE_BUFFERS)
    {
        missing.push_back({.name = "free bindless storage buffers (water)", .required = std::to_string(WATER_STORAGE_BUFFERS), .reported = std::to_string(free)});
    }
    if (!missing.empty())
    {
        throw_missing(CREATE_WATER, capabilities.device_name, missing);
    }
    return device;
}

/// @p height rounded to WATER_BED_QUANTUM (as water_tiles.comp rounds beds).
[[nodiscard]] auto
rounded_height(float height) noexcept -> float
{
    return std::floor(height / WATER_BED_QUANTUM + 0.5F) * WATER_BED_QUANTUM;
}

/// Whether @p newer covers @p older whole (each reaches half a spacing beyond its points).
[[nodiscard]] auto
covers(const Bathymetry& newer,
       const Bathymetry& older) noexcept -> bool
{
    const auto within = [&](float older_minimum, std::uint32_t older_count, float newer_minimum, std::uint32_t newer_count) {
        const float older_maximum = older_minimum + older.spacing * static_cast<float>(older_count - 1);
        const float newer_maximum = newer_minimum + newer.spacing * static_cast<float>(newer_count - 1);
        return older_minimum - 0.5F * older.spacing >= newer_minimum - 0.5F * newer.spacing && older_maximum + 0.5F * older.spacing <= newer_maximum + 0.5F * newer.spacing;
    };
    return within(older.minimum_x, older.count_x, newer.minimum_x, newer.count_x) && within(older.minimum_z, older.count_z, newer.minimum_z, newer.count_z);
}

/// @p region, checked.
[[nodiscard]] auto
checked(std::string_view operation,
        const WaterRegionDescription& region) -> const WaterRegionDescription&
{
    std::vector<std::string> problems = area_problems(region.area);
    problems.append_range(parameter_problems(region.parameters, region.mode));
    const WaterFlowMap& map = region.flow_map;
    if (map.count_x > 0 || map.count_z > 0 || !map.velocities.empty())
    {
        if (region.mode != WaterRegionMode::RIVER)
        {
            problems.emplace_back("a flow map in a lake");
        }
        if (map.velocities.empty() || map.velocities.size() != std::size_t{map.count_x} * map.count_z)
        {
            problems.push_back(std::format("{} velocities for a flow map of {} x {}", map.velocities.size(), map.count_x, map.count_z));
        }
        if (!(map.spacing > 0.0F) || !std::isfinite(map.spacing) || !std::isfinite(map.minimum_x) || !std::isfinite(map.minimum_z) ||
            !std::ranges::all_of(map.velocities, [](const WaterPoint& velocity) { return std::isfinite(velocity.x) && std::isfinite(velocity.z); }))
        {
            problems.emplace_back("a flow map whose place, spacing or velocities are not finite");
        }
    }
    throw_problems(operation, problems, "give three corners at least (or none: the whole domain), finite parameters, and a flow map to rivers only");
    return region;
}

/// The regions, or the boundaries, of a water: in the order they were added, each named by a handle.
template<class Description, class Tag>
class Described : private HandleIssuer
{
public:
    /// Adds @p description, last.
    auto add(const Description& description) -> Handle<Tag>
    {
        std::uint32_t slot = 0;
        if (m_free.empty())
        {
            slot = static_cast<std::uint32_t>(m_generations.size());
            m_generations.push_back(1);
        }
        else
        {
            slot = m_free.front();
            m_free.pop_front();
        }
        const auto handle = Handle<Tag>::create(handle_key(), slot, m_generations[slot]);
        m_entries.push_back({.handle = handle, .description = description});
        return handle;
    }

    /// The description @p handle names, or null.
    [[nodiscard]] auto find(Handle<Tag> handle) noexcept -> Description*
    {
        const auto found = std::ranges::find(m_entries, handle, &Entry::handle);
        return found != m_entries.end() ? &found->description : nullptr;
    }

    /// Removes what @p handle names (it names nothing afterwards).
    void remove(Handle<Tag> handle)
    {
        const std::uint32_t slot = handle.index(handle_key());
        std::erase_if(m_entries, [handle](const Entry& entry) { return entry.handle == handle; });
        m_generations[slot] = m_generations[slot] % MAXIMUM_HANDLE_GENERATION + 1;
        m_free.push_back(slot);
    }

    [[nodiscard]] auto count() const noexcept -> std::size_t
    {
        return m_entries.size();
    }

    /// The descriptions, in order.
    [[nodiscard]] auto descriptions() const -> std::vector<Description>
    {
        return m_entries | std::views::transform(&Entry::description) | std::ranges::to<std::vector>();
    }

private:
    struct Entry
    {
        Handle<Tag> handle{};
        Description description{};
    };
    std::vector<Entry> m_entries{};
    std::vector<std::uint32_t> m_generations{}; ///< By slot.
    std::deque<std::uint32_t> m_free{};         ///< Slots to reuse, the one freed longest ago first.
};

} // namespace

// ===================================================================================================== GpuWater::State

struct GpuWater::State
{
    using Edit = std::variant<Bathymetry, WaterFillDescription>;

    State(Device& target_device,
          const GpuXpbdCapabilities& capabilities,
          const WaterDescription& described,
          BetweenSteps run)
        : description{checked(described)}
        , device{&checked(target_device, capabilities)}
        , between_steps{std::move(run)}
        , tiles_pass{make_pipeline(target_device, shaders::water_tiles_comp, modules)}
        , marks_pass{make_pipeline(target_device, shaders::water_marks_comp, modules)}
        , ghosts_pass{make_pipeline(target_device, shaders::water_ghosts_comp, modules)}
        , update_pass{make_pipeline(target_device, shaders::water_update_comp, modules)}
        , summaries_pass{make_pipeline(target_device, shaders::water_summaries_comp, modules)}
    {
    }

    // ------------------------------------------------------------------------------------------------ the application's side
    const WaterDescription description;
    mutable std::mutex mutex{};         ///< Protects the edits, the published figures and `gone`.
    std::vector<Edit> edits{};          ///< In the order they were made.
    Described<WaterRegionDescription, WaterRegionTag> regions{};
    Described<WaterBoundaryDescription, WaterBoundaryTag> boundaries{};
    bool layout_edited = true;          ///< Regions or boundaries changed since the last step began.
    WaterStatistics published{};        ///< Of the last completed step.
    bool gone = false;                  ///< The world was destroyed.
    std::atomic<bool> released{false};  ///< The application's object was destroyed.

    // ------------------------------------------------------------------------------------------------ the GPU objects
    Device* device;
    BetweenSteps between_steps;
    std::vector<std::unique_ptr<ShaderModule>> modules{};
    std::shared_ptr<ComputePipeline> tiles_pass{};
    std::shared_ptr<ComputePipeline> marks_pass{};
    std::shared_ptr<ComputePipeline> ghosts_pass{};
    std::shared_ptr<ComputePipeline> update_pass{};
    std::shared_ptr<ComputePipeline> summaries_pass{};
    std::array<std::unique_ptr<Buffer>, 3> states{}; ///< The water: one is the step's start, the updates alternate on the others.
    std::unique_ptr<Buffer> fields{};
    std::unique_ptr<Buffer> marks{};
    std::unique_ptr<Buffer> tile_headers{};
    std::unique_ptr<Buffer> active_slots{};          ///< The active slots, then the activated ones.
    std::unique_ptr<Buffer> summaries{};
    GpuArray bathymetries{"GPU physics: water bathymetries", sizeof(GpuBathymetry)};
    GpuArray heights{"GPU physics: water bathymetry heights", sizeof(float)};
    GpuArray region_records{"GPU physics: water regions", sizeof(GpuWaterRegion)};
    GpuArray region_points{"GPU physics: water region corners and flows", sizeof(WaterPoint)};
    GpuArray boundary_records{"GPU physics: water boundaries", sizeof(GpuWaterBoundary)};
    HostBuffer parameters{"GPU physics: water parameters", MemoryLocation::HOST_UPLOAD, BufferUsage::STORAGE};
    HostBuffer corners{"GPU physics: water fill corners", MemoryLocation::HOST_UPLOAD, BufferUsage::STORAGE};
    HostBuffer upload{"GPU physics: water upload", MemoryLocation::HOST_UPLOAD, BufferUsage::TRANSFER_SOURCE};
    HostBuffer readback{"GPU physics: water summaries readback", MemoryLocation::HOST_READBACK, BufferUsage::TRANSFER_DESTINATION};
    PassTimer passes{};

    // ------------------------------------------------------------------------------------------------ the step's side
    std::array<std::uint32_t, 2> finest_cells{}; ///< The domain in cells of level 0.
    std::vector<TilePlace> tiles{};              ///< By slot.
    std::vector<std::uint32_t> active{};         ///< Active slots, in order.
    std::vector<std::uint32_t> activated{};      ///< Slots the next step's passes start.
    bool tiles_changed = true;                   ///< The headers and the active list must be uploaded.
    std::vector<Bathymetry> laid{};              ///< The bathymetries, oldest first.
    std::vector<std::uint32_t> first_heights{};  ///< Where each one's heights begin.
    std::uint32_t uploaded_bathymetries = 0;     ///< Of `laid`, on the GPU,
    std::uint32_t uploaded_heights = 0;          ///< and their heights.
    bool marks_changed = true;                   ///< The regions and boundaries must be uploaded, the marks made again.
    std::vector<GpuWaterRegion> region_data{};   ///< This step's regions (the first: the description's parameters),
    std::vector<WaterPoint> point_data{};        ///< their corners and flow velocities,
    std::vector<GpuWaterBoundary> boundary_data{}; ///< and boundaries.
    std::vector<Edit> step_edits{};              ///< This step's.
    std::uint32_t start = 0;                     ///< The state the step starts from,
    std::uint32_t source = 0;                    ///< the one the next update reads,
    std::uint32_t target = 0;                    ///< and the one it writes.
    std::uint32_t recorded_updates = 0;          ///< Of this attempt.
    std::uint32_t updates = 1;                   ///< Per substep of the world.
    float substep_seconds = 0.0F;
    float gravity = 0.0F;
    float rate = 0.0F;                           ///< The largest of the last step: cells crossed per second.
    std::uint32_t replays = 0;                   ///< Of this step.
    std::vector<GpuWaterSummary> read{};         ///< By slot (scratch).
    WaterStatistics statistics{};                ///< The accepted attempt's, published when the step completes.
    double volume = 0.0;                         ///< After the last step.
    std::uint64_t steps = 0;                     ///< Completed (0: the GPU holds no state yet).

    [[nodiscard]] auto slot_count() const noexcept -> std::uint32_t
    {
        return static_cast<std::uint32_t>(tiles.size());
    }

    [[nodiscard]] auto active_count() const noexcept -> std::uint32_t
    {
        return static_cast<std::uint32_t>(active.size());
    }

    [[nodiscard]] auto cell_size(std::uint32_t level) const noexcept -> float
    {
        return description.finest_cell_size * static_cast<float>(1U << level);
    }

    [[nodiscard]] auto update_seconds() const noexcept -> float
    {
        return substep_seconds / static_cast<float>(updates);
    }

    /// Throws when the world is gone. `mutex` is held.
    void require_world(std::string_view operation) const
    {
        if (gone)
        {
            throw PhysicsError({.backend = PhysicsBackendKind::GPU_XPBD,
                                .operation = std::string{operation},
                                .problem = std::format("the world of the water '{}' was destroyed", description.debug_name),
                                .suggestion = "destroy waters before their world"});
        }
    }

    /// Every push of a pass names the parameters and the state it reads and writes.
    [[nodiscard]] auto push(std::uint32_t mode) -> WaterPush
    {
        return {.parameters = parameters.index(),
                .source = states[source]->bindless_index().value(),
                .target = states[target]->bindless_index().value(),
                .mode = mode};
    }

    /// The updates a substep needs for the water to cross WATER_PLANNED_CFL of a cell in each at most, when it gets
    /// WATER_CFL_GROWTH times faster than @p fastest_rate.
    [[nodiscard]] auto planned_updates(float fastest_rate) const noexcept -> std::uint32_t
    {
        const float needed = std::ceil(fastest_rate * WATER_CFL_GROWTH * substep_seconds / WATER_PLANNED_CFL);
        return static_cast<std::uint32_t>(std::clamp(needed, 1.0F, static_cast<float>(WATER_MAXIMUM_UPDATES)));
    }

    /// The rectangle the water covers.
    [[nodiscard]] auto domain() const noexcept -> WaterDomain
    {
        return {.minimum_x = description.domain.minimum_x,
                .minimum_z = description.domain.minimum_z,
                .size_x = static_cast<float>(finest_cells[0]) * description.finest_cell_size,
                .size_z = static_cast<float>(finest_cells[1]) * description.finest_cell_size};
    }

    /// The record of @p boundary: its segment clipped to the domain, the edge it lies on.
    /// @throws PhysicsError of @p operation when it cannot be.
    [[nodiscard]] auto boundary_record(std::string_view operation,
                                       const WaterBoundaryDescription& boundary) const -> GpuWaterBoundary;

    /// Takes the regions and boundaries of the application (`mutex` held).
    void take_layout();

    /// Lays the domain out in tiles and makes the pool.
    void make_tiles();

    /// The headers of the active tiles, by slot: their places and neighbors.
    void write_headers(std::span<GpuWaterTile> headers) const;

    void write_parameters();

    /// This step's bathymetries join the others (those a new one covers are dropped).
    void lay_bathymetries();

    /// The headers, lists, bathymetries and corners that changed.
    void record_uploads(ComputeRecorder& recorder,
                        std::vector<std::unique_ptr<Buffer>>& retired);

    /// The passes starting the activated tiles, then the edits, in the order they were made.
    void record_edits(ComputeRecorder& recorder);
};

void
GpuWater::State::make_tiles()
{
    // The domain in cells, and in tiles of the coarsest level, all active.
    finest_cells = {static_cast<std::uint32_t>(coarsest_cells(description.domain.size_x, description)) << description.coarsest_level,
                    static_cast<std::uint32_t>(coarsest_cells(description.domain.size_z, description)) << description.coarsest_level};
    const auto count_x = static_cast<std::uint32_t>(coarsest_tiles(description.domain.size_x, description));
    const auto count_z = static_cast<std::uint32_t>(coarsest_tiles(description.domain.size_z, description));
    for (std::uint32_t z = 0; z < count_z; ++z)
    {
        for (std::uint32_t x = 0; x < count_x; ++x)
        {
            const std::uint32_t slot = slot_count();
            tiles.push_back({.level = description.coarsest_level, .x = x, .z = z});
            active.push_back(slot);
            activated.push_back(slot);
        }
    }

    // The pool: allocated whole, once.
    const auto buffer = [this](std::string_view what, std::uint64_t size) {
        return device->create_buffer({.size = size,
                                      .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE | BufferUsage::TRANSFER_DESTINATION,
                                      .debug_name = std::format("GPU physics: water '{}' {}", description.debug_name, what)});
    };
    const std::uint64_t pool = description.maximum_tiles;
    for (std::unique_ptr<Buffer>& state : states)
    {
        state = buffer("state", pool * STATE_TILE_BYTES);
    }
    fields = buffer("fields", pool * FIELD_TILE_BYTES);
    marks = buffer("marks", pool * MARK_TILE_BYTES);
    tile_headers = buffer("tiles", pool * sizeof(GpuWaterTile));
    active_slots = buffer("active tiles", std::max<std::uint64_t>(2 * pool * sizeof(std::uint32_t), 64));
    summaries = buffer("summaries", pool * sizeof(GpuWaterSummary));
    std::vector<std::unique_ptr<Buffer>> none;
    parameters.reserve(*device, sizeof(GpuWaterParameters), none);
    corners.reserve(*device, 256, none);
    readback.reserve(*device, pool * sizeof(GpuWaterSummary), none);
}

void
GpuWater::State::write_headers(std::span<GpuWaterTile> headers) const
{
    std::unordered_map<std::uint64_t, std::uint32_t> slots;
    const auto key = [](std::uint32_t x, std::uint32_t z) { return (std::uint64_t{z} << 32U) | x; };
    for (const std::uint32_t slot : active)
    {
        slots.emplace(key(tiles[slot].x, tiles[slot].z), slot);
    }
    for (const std::uint32_t slot : active)
    {
        const TilePlace& place = tiles[slot];
        GpuWaterTile header{.x = place.x, .z = place.z, .level = place.level};
        header.neighbors.fill(INVALID_BINDLESS_INDEX);
        const std::array beside{key(place.x - 1, place.z), key(place.x + 1, place.z), key(place.x, place.z - 1), key(place.x, place.z + 1)};
        for (std::uint32_t side = 0; side < beside.size(); ++side)
        {
            if (const auto found = slots.find(beside[side]); found != slots.end())
            {
                header.neighbors[2 * side] = found->second;
                header.sides |= std::to_underlying(Beyond::SAME_LEVEL) << (8 * side);
            }
        }
        header.cells_x = std::min(WATER_TILE_CELLS, (finest_cells[0] >> place.level) - place.x * WATER_TILE_CELLS);
        header.cells_z = std::min(WATER_TILE_CELLS, (finest_cells[1] >> place.level) - place.z * WATER_TILE_CELLS);

        // Whether a boundary may reach it: the box of its segment, grown by its sponge and a cell, meets the tile.
        const float cell = cell_size(place.level);
        const float size = cell * WATER_TILE_CELLS;
        const float minimum_x = description.domain.minimum_x + static_cast<float>(place.x) * size;
        const float minimum_z = description.domain.minimum_z + static_cast<float>(place.z) * size;
        const bool reached = std::ranges::any_of(boundary_data, [&](const GpuWaterBoundary& boundary) {
            const float reach = boundary.sponge_width + cell;
            return std::min(boundary.first.x, boundary.second.x) - reach <= minimum_x + size && std::max(boundary.first.x, boundary.second.x) + reach >= minimum_x &&
                   std::min(boundary.first.z, boundary.second.z) - reach <= minimum_z + size && std::max(boundary.first.z, boundary.second.z) + reach >= minimum_z;
        });
        header.flags = reached ? TILE_HAS_BOUNDARY : 0U;
        headers[slot] = header;
    }
}

void
GpuWater::State::write_parameters()
{
    const GpuWaterParameters values{
        .minimum_x = description.domain.minimum_x,
        .minimum_z = description.domain.minimum_z,
        .finest_cell_size = description.finest_cell_size,
        .gravity = gravity,
        .update_seconds = update_seconds(),
        .dry_depth = description.dry_depth,
        .maximum_speed = description.maximum_speed,
        .default_bed = description.bed,
        .flux = std::to_underlying(description.flux),
        .finest_cells_x = finest_cells[0],
        .finest_cells_z = finest_cells[1],
        .active_count = active_count(),
        .region_count = static_cast<std::uint32_t>(region_data.size()),
        .boundary_count = static_cast<std::uint32_t>(boundary_data.size()),
        .tiles = tile_headers->bindless_index().value(),
        .active_tiles = active_slots->bindless_index().value(),
        .fields = fields->bindless_index().value(),
        .marks = marks->bindless_index().value(),
        .summaries = summaries->bindless_index().value(),
        .bathymetries = bathymetries.index(),
        .heights = heights.index(),
        .regions = region_records.index(),
        .points = region_points.index(),
        .boundaries = boundary_records.index(),
    };
    std::memcpy(parameters.bytes().data(), &values, sizeof(values));
    parameters.buffer().flush_mapped_range();
}

auto
GpuWater::State::boundary_record(std::string_view operation,
                                 const WaterBoundaryDescription& boundary) const -> GpuWaterBoundary
{
    // Its figures.
    std::vector<std::string> problems;
    const auto require = [&problems](bool holds, std::string problem) {
        if (!holds)
        {
            problems.push_back(std::move(problem));
        }
    };
    const bool leveled = boundary.kind != WaterBoundaryKind::INFLOW_DISCHARGE && boundary.kind != WaterBoundaryKind::OUTFLOW_FREE;
    const bool sponged = boundary.kind == WaterBoundaryKind::INFLOW_LEVEL || boundary.kind == WaterBoundaryKind::OUTFLOW_LEVEL;
    const bool placed = std::isfinite(boundary.first.x) && std::isfinite(boundary.first.z) && std::isfinite(boundary.second.x) && std::isfinite(boundary.second.z);
    require(placed, "a segment whose ends are not finite");
    require(boundary.kind != WaterBoundaryKind::INFLOW_DISCHARGE || (std::isfinite(boundary.discharge) && boundary.discharge >= 0.0F),
            std::format("a discharge of {} m³/s", boundary.discharge));
    require(!leveled || std::isfinite(boundary.level), "a level that is not finite");
    require(std::isfinite(boundary.sponge_width) && boundary.sponge_width >= 0.0F && (sponged || boundary.sponge_width == 0.0F),
            std::format("a sponge of {} m on a boundary {}", boundary.sponge_width, sponged ? "with a level" : "without a level outside"));
    require(boundary.kind != WaterBoundaryKind::WEIR || (std::isfinite(boundary.weir_coefficient) && boundary.weir_coefficient > 0.0F),
            std::format("a weir coefficient of {}", boundary.weir_coefficient));
    require(!boundary.velocity || (std::isfinite(boundary.velocity->x) && std::isfinite(boundary.velocity->z)), "a velocity that is not finite");
    constexpr std::string_view SUGGESTION = "give a segment in the domain or on its edge, and finite figures of its kind";
    throw_problems(operation, problems, SUGGESTION);

    // The edge it lies on: both ends within a finest cell of it (of the one described, or of the one the domain is grown to),
    // moved onto it.
    const WaterDomain whole = domain();
    const float cell = description.finest_cell_size;
    const float maximum_x = whole.minimum_x + whole.size_x;
    const float maximum_z = whole.minimum_z + whole.size_z;
    const std::array nearest{whole.minimum_x - cell, whole.minimum_x + description.domain.size_x - cell, whole.minimum_z - cell,
                             whole.minimum_z + description.domain.size_z - cell};
    const std::array farthest{whole.minimum_x + cell, maximum_x + cell, whole.minimum_z + cell, maximum_z + cell};
    GpuWaterBoundary record{.kind = std::to_underlying(boundary.kind),
                            .first = boundary.first,
                            .second = boundary.second,
                            .level = rounded_height(boundary.level),
                            .discharge = boundary.discharge,
                            .velocity = boundary.velocity.value_or(WaterPoint{}),
                            .velocity_given = boundary.velocity ? 1U : 0U,
                            .sponge_width = boundary.sponge_width};
    const bool opens = boundary.kind != WaterBoundaryKind::WEIR && !(boundary.first == boundary.second);
    const float inside = 0.25F * cell; // an inflow's cells are those its segment crosses: just inside the edge
    const std::array edges{whole.minimum_x + inside, maximum_x - inside, whole.minimum_z + inside, maximum_z - inside};
    constexpr std::array<WaterPoint, 4> INTO{{{.x = 1.0F}, {.x = -1.0F}, {.z = 1.0F}, {.z = -1.0F}}};
    for (std::uint32_t side = 0; side < edges.size() && opens && record.edge == 0; ++side)
    {
        const bool across_x = side < 2;
        const float from = across_x ? boundary.first.x : boundary.first.z;
        const float to = across_x ? boundary.second.x : boundary.second.z;
        if (std::min(from, to) >= nearest[side] && std::max(from, to) <= farthest[side])
        {
            record.edge = side + 1;
            (across_x ? record.first.x : record.first.z) = edges[side];
            (across_x ? record.second.x : record.second.z) = edges[side];
            record.velocity = boundary.velocity.value_or(INTO[side]);
        }
    }

    // Its part in the domain (Liang and Barsky).
    float enters = 0.0F;
    float leaves = 1.0F;
    const WaterPoint along{.x = record.second.x - record.first.x, .z = record.second.z - record.first.z};
    for (const auto& [from, step, minimum, maximum] : {std::tuple{record.first.x, along.x, whole.minimum_x, maximum_x}, std::tuple{record.first.z, along.z, whole.minimum_z, maximum_z}})
    {
        if (step == 0.0F)
        {
            leaves = from >= minimum && from < maximum ? leaves : -1.0F;
            continue;
        }
        const float at_minimum = (minimum - from) / step;
        const float at_maximum = (maximum - from) / step;
        enters = std::max(enters, std::min(at_minimum, at_maximum));
        leaves = std::min(leaves, std::max(at_minimum, at_maximum));
    }
    const bool point = along == WaterPoint{};
    require(leaves > enters || (point && leaves >= enters),
            std::format("a segment from ({}, {}) to ({}, {}) outside the domain", boundary.first.x, boundary.first.z, boundary.second.x, boundary.second.z));
    require(boundary.kind != WaterBoundaryKind::WEIR || !point, "a weir of no length");
    require(record.edge == 0 || !point, "a segment across the domain's edge, within a cell of it");
    throw_problems(operation, problems, SUGGESTION);
    const WaterPoint from = record.first;
    record.first = {.x = from.x + enters * along.x, .z = from.z + enters * along.z};
    record.second = leaves >= 1.0F ? record.second : WaterPoint{.x = from.x + leaves * along.x, .z = from.z + leaves * along.z};
    const float length_x = std::abs(record.second.x - record.first.x);
    const float length_z = std::abs(record.second.z - record.first.z);
    const float length = std::hypot(length_x, length_z);
    record.inverse_length = length > 0.0F ? 1.0F / length : 0.0F;
    record.unit_discharge = length > 0.0F ? boundary.discharge / length : 0.0F;
    if (boundary.kind == WaterBoundaryKind::WEIR)
    {
        // The faces it crosses go around it in steps: longer than it by (|dx| + |dz|) / length.
        record.discharge = boundary.weir_coefficient * length / (length_x + length_z);
    }
    return record;
}

void
GpuWater::State::take_layout()
{
    // The description's parameters first: they hold where no region is.
    region_data.clear();
    point_data.clear();
    const auto add = [this](const WaterRegionDescription& region) {
        const WaterParameters& flow = region.parameters;
        GpuWaterRegion record{.mode = std::to_underlying(region.mode),
                              .manning = flow.manning_coefficient,
                              .wind_x = flow.wind_stress.x / WATER_DENSITY,
                              .wind_z = flow.wind_stress.z / WATER_DENSITY,
                              .relaxation_rate = region.mode == WaterRegionMode::RIVER ? 1.0F / flow.relaxation_time : 0.0F,
                              .first_corner = static_cast<std::uint32_t>(point_data.size()),
                              .corner_count = static_cast<std::uint32_t>(region.area.size()),
                              .flow_minimum_x = region.flow_map.minimum_x,
                              .flow_minimum_z = region.flow_map.minimum_z,
                              .flow_spacing = region.flow_map.spacing,
                              .flow_count_x = region.flow_map.count_x,
                              .flow_count_z = region.flow_map.count_z};
        point_data.append_range(region.area);
        record.first_velocity = static_cast<std::uint32_t>(point_data.size());
        point_data.append_range(region.flow_map.velocities);
        region_data.push_back(record);
    };
    add({.parameters = description.parameters});
    for (const WaterRegionDescription& region : regions.descriptions())
    {
        add(region);
    }
    boundary_data.clear();
    for (const WaterBoundaryDescription& boundary : boundaries.descriptions())
    {
        boundary_data.push_back(boundary_record("PhysicsWorld::step", boundary));
    }
    layout_edited = false;
    marks_changed = true;
}

void
GpuWater::State::lay_bathymetries()
{
    const std::size_t before = laid.size();
    for (const Edit& edit : step_edits)
    {
        if (const auto* added = std::get_if<Bathymetry>(&edit))
        {
            laid.push_back(*added);
        }
    }

    // Those the newest covers whole are never sampled again: dropped, the others uploaded again — unless a fill comes
    // between this step's edits (it sees the bed as it was then).
    const bool filled = std::ranges::any_of(step_edits, [](const Edit& edit) { return std::holds_alternative<WaterFillDescription>(edit); });
    if (laid.size() > before && !filled)
    {
        const Bathymetry newest = std::move(laid.back());
        laid.pop_back();
        if (std::erase_if(laid, [&newest](const Bathymetry& older) { return covers(newest, older); }) > 0)
        {
            uploaded_bathymetries = 0;
            uploaded_heights = 0;
            first_heights.clear();
        }
        laid.push_back(newest);
    }
}

void
GpuWater::State::record_uploads(ComputeRecorder& recorder,
                                std::vector<std::unique_ptr<Buffer>>& retired)
{
    // The bathymetries' arrays hold them all (what is there stays).
    lay_bathymetries();
    std::uint32_t height_count = uploaded_heights;
    for (std::size_t index = uploaded_bathymetries; index < laid.size(); ++index)
    {
        first_heights.push_back(height_count);
        height_count += static_cast<std::uint32_t>(laid[index].heights.size());
    }
    (void)bathymetries.reserve(*device, recorder, std::max(static_cast<std::uint32_t>(laid.size()), 1U), uploaded_bathymetries, retired);
    (void)heights.reserve(*device, recorder, std::max(height_count, 1U), uploaded_heights, retired);
    const auto reserve = [&](GpuArray& array, std::size_t count) {
        (void)array.reserve(*device, recorder, std::max(static_cast<std::uint32_t>(count), 1U), 0, retired);
    };
    reserve(region_records, region_data.size());
    reserve(region_points, point_data.size());
    reserve(boundary_records, boundary_data.size());
    recorder.barrier({.memory_barriers = std::span{&TRANSFER_TO_TRANSFER, 1}});

    // What changed, through one staging buffer: the headers, the active slots then the activated ones, the new
    // bathymetries' records and heights, the regions and the boundaries.
    const bool headers_changed = tiles_changed || marks_changed;
    std::vector<GpuWaterTile> headers(headers_changed ? slot_count() : 0);
    if (headers_changed)
    {
        write_headers(headers);
    }
    const std::uint64_t layout_bytes = marks_changed ? region_data.size() * sizeof(GpuWaterRegion) + point_data.size() * sizeof(WaterPoint) +
                                                           boundary_data.size() * sizeof(GpuWaterBoundary)
                                                     : 0;
    const std::uint64_t list_bytes = tiles_changed ? (active.size() + activated.size()) * sizeof(std::uint32_t) : 0;
    const std::uint64_t total = headers.size() * sizeof(GpuWaterTile) + list_bytes + (laid.size() - uploaded_bathymetries) * sizeof(GpuBathymetry) +
                                std::uint64_t{height_count - uploaded_heights} * sizeof(float) + layout_bytes;
    if (total > 0)
    {
        upload.reserve(*device, total, retired);
        const std::span<std::byte> mapped = upload.bytes();
        std::uint64_t offset = 0;
        const auto copy = [&](std::span<const std::byte> bytes, const Buffer& into, std::uint64_t at) {
            if (bytes.empty())
            {
                return;
            }
            std::memcpy(mapped.data() + offset, bytes.data(), bytes.size());
            const std::array copied{BufferCopyRegion{.source_offset = offset, .destination_offset = at, .size = bytes.size()}};
            recorder.copy_buffer(upload.buffer().handle(), into.handle(), copied);
            offset += bytes.size();
        };
        copy(std::as_bytes(std::span{headers}), *tile_headers, 0);
        if (marks_changed)
        {
            copy(std::as_bytes(std::span{region_data}), region_records.buffer(), 0);
            copy(std::as_bytes(std::span{point_data}), region_points.buffer(), 0);
            copy(std::as_bytes(std::span{boundary_data}), boundary_records.buffer(), 0);
        }
        if (tiles_changed)
        {
            copy(std::as_bytes(std::span{active}), *active_slots, 0);
            copy(std::as_bytes(std::span{activated}), *active_slots, active.size() * sizeof(std::uint32_t));
        }
        for (std::size_t index = uploaded_bathymetries; index < laid.size(); ++index)
        {
            const Bathymetry& bathymetry = laid[index];
            const GpuBathymetry record{.minimum_x = bathymetry.minimum_x,
                                       .minimum_z = bathymetry.minimum_z,
                                       .spacing = bathymetry.spacing,
                                       .count_x = bathymetry.count_x,
                                       .count_z = bathymetry.count_z,
                                       .first = first_heights[index]};
            copy(std::as_bytes(std::span{&record, 1}), bathymetries.buffer(), index * sizeof(GpuBathymetry));
            copy(std::as_bytes(std::span{bathymetry.heights}), heights.buffer(), std::uint64_t{first_heights[index]} * sizeof(float));
        }
        upload.buffer().flush_mapped_range();
    }
    uploaded_bathymetries = static_cast<std::uint32_t>(laid.size());
    uploaded_heights = height_count;

    // The fills' corners, read where they are.
    std::vector<WaterPoint> step_corners;
    for (const Edit& edit : step_edits)
    {
        if (const auto* filled = std::get_if<WaterFillDescription>(&edit))
        {
            step_corners.append_range(filled->area);
        }
    }
    if (!step_corners.empty())
    {
        corners.reserve(*device, step_corners.size() * sizeof(WaterPoint), retired);
        std::memcpy(corners.bytes().data(), step_corners.data(), step_corners.size() * sizeof(WaterPoint));
        corners.buffer().flush_mapped_range();
    }
}

void
GpuWater::State::record_edits(ComputeRecorder& recorder)
{
    // The bathymetries laid when the step's first edit was made (all of them are on the GPU: a pass names how many it sees).
    const auto laid_now = static_cast<std::uint32_t>(laid.size());
    const auto added = static_cast<std::uint32_t>(std::ranges::count_if(step_edits, [](const Edit& edit) { return std::holds_alternative<Bathymetry>(edit); }));
    std::uint32_t seen = laid_now > added ? laid_now - added : 0;
    if (!activated.empty())
    {
        PROFILE_GPU_SCOPE("water_tiles (activate)", recorder, passes);
        WaterPush activate = push(std::to_underlying(TilePass::ACTIVATE));
        activate.list = active_slots->bindless_index().value();
        activate.first = active_count();
        activate.count = seen;
        record_pass(recorder, *tiles_pass, activate, static_cast<std::uint32_t>(activated.size()));
    }
    if (marks_changed || !activated.empty())
    {
        // What the regions and boundaries make of the cells: everywhere when one changed, else in the new tiles.
        PROFILE_GPU_SCOPE("water_marks", recorder, passes);
        WaterPush mark = push(0);
        mark.list = active_slots->bindless_index().value();
        mark.first = marks_changed ? 0U : active_count();
        record_pass(recorder, *marks_pass, mark, marks_changed ? active_count() : static_cast<std::uint32_t>(activated.size()));
        marks_changed = false;
        activated.clear();
    }
    std::uint32_t corner = 0;
    for (std::size_t index = 0; index < step_edits.size(); ++index)
    {
        if (std::holds_alternative<Bathymetry>(step_edits[index]))
        {
            // Bathymetries one after another are sampled once.
            seen = std::min(seen + 1, laid_now);
            if (index + 1 < step_edits.size() && std::holds_alternative<Bathymetry>(step_edits[index + 1]))
            {
                continue;
            }
            PROFILE_GPU_SCOPE("water_tiles (bed)", recorder, passes);
            WaterPush sample = push(std::to_underlying(TilePass::SAMPLE_BED));
            sample.list = active_slots->bindless_index().value();
            sample.count = index + 1 == step_edits.size() ? laid_now : seen;
            record_pass(recorder, *tiles_pass, sample, active_count());
            continue;
        }
        const auto& filled = std::get<WaterFillDescription>(step_edits[index]);
        const auto filled_corners = static_cast<std::uint32_t>(filled.area.size());
        PROFILE_GPU_SCOPE("water_tiles (fill)", recorder, passes);
        WaterPush area = push(std::to_underlying(TilePass::FILL));
        area.list = corners.index();
        area.first = corner;
        area.count = filled_corners;
        area.level = rounded_height(filled.level);
        area.velocity_x = filled.velocity.x;
        area.velocity_z = filled.velocity.z;
        record_pass(recorder, *tiles_pass, area, active_count());
        corner += filled_corners;
    }
    step_edits.clear();
}

// ===================================================================================================== GpuWater

GpuWater::GpuWater(Device& device,
                   const GpuXpbdCapabilities& capabilities,
                   const WaterDescription& description,
                   BetweenSteps between_steps)
    : m_state{std::make_unique<State>(device, capabilities, description, std::move(between_steps))}
{
    m_state->make_tiles();
}

GpuWater::~GpuWater() = default;

auto
GpuWater::description() const noexcept -> const WaterDescription&
{
    return m_state->description;
}

void
GpuWater::set_bathymetry(const Bathymetry& bathymetry)
{
    std::vector<std::string> problems;
    if (bathymetry.count_x == 0 || bathymetry.count_z == 0 || !(bathymetry.spacing > 0.0F) || !std::isfinite(bathymetry.spacing) ||
        !std::isfinite(bathymetry.minimum_x) || !std::isfinite(bathymetry.minimum_z))
    {
        problems.push_back(std::format("a grid of {} x {} heights {} m apart at ({}, {})", bathymetry.count_x, bathymetry.count_z, bathymetry.spacing,
                                       bathymetry.minimum_x, bathymetry.minimum_z));
    }
    if (bathymetry.heights.size() != std::size_t{bathymetry.count_x} * bathymetry.count_z)
    {
        problems.push_back(std::format("{} heights for a grid of {} x {}", bathymetry.heights.size(), bathymetry.count_x, bathymetry.count_z));
    }
    if (const auto bad = std::ranges::find_if_not(bathymetry.heights, [](float height) { return std::isfinite(height); }); bad != bathymetry.heights.end())
    {
        problems.push_back(std::format("height {} is not finite", std::distance(bathymetry.heights.begin(), bad)));
    }
    throw_problems("Water::set_bathymetry", problems, "give count_x * count_z finite heights, row by row, a positive spacing apart");
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world("Water::set_bathymetry");
    m_state->edits.emplace_back(bathymetry);
}

void
GpuWater::fill(const WaterFillDescription& fill)
{
    std::vector<std::string> problems = area_problems(fill.area);
    if (!std::isfinite(fill.level) || !std::isfinite(fill.velocity.x) || !std::isfinite(fill.velocity.z))
    {
        problems.push_back(std::format("a level of {} m, a velocity of ({}, {}) m/s", fill.level, fill.velocity.x, fill.velocity.z));
    }
    throw_problems("Water::fill", problems, "give three corners at least (or none: the whole domain) and finite values");
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world("Water::fill");
    m_state->edits.emplace_back(fill);
}

auto
GpuWater::domain() const noexcept -> WaterDomain
{
    return m_state->domain();
}

namespace
{

/// Throws the PhysicsError of @p operation on a @p kind a water does not have.
[[noreturn]] void
throw_unknown(std::string_view operation,
              std::string_view kind,
              std::string_view name)
{
    throw PhysicsError({.backend = PhysicsBackendKind::GPU_XPBD,
                        .operation = std::string{operation},
                        .problem = std::format("the water '{}' has no such {}", name, kind),
                        .suggestion = "use the handle the water returned when it was added, until it is removed"});
}

/// Throws the PhysicsError of @p operation when a water already has @p maximum of @p kind.
void
require_room(std::string_view operation,
             std::string_view kind,
             std::size_t count,
             std::uint32_t maximum)
{
    if (count >= maximum)
    {
        throw PhysicsError({.backend = PhysicsBackendKind::GPU_XPBD,
                            .operation = std::string{operation},
                            .problem = std::format("the water already has {} {}", count, kind),
                            .suggestion = std::format("remove one, or use several waters ({} at most each)", maximum)});
    }
}

} // namespace

auto
GpuWater::add_region(const WaterRegionDescription& region) -> WaterRegionHandle
{
    constexpr std::string_view OPERATION = "Water::add_region";
    (void)checked(OPERATION, region);
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world(OPERATION);
    require_room(OPERATION, "regions", m_state->regions.count(), WATER_MAXIMUM_REGIONS);
    m_state->layout_edited = true;
    return m_state->regions.add(region);
}

void
GpuWater::update_region(WaterRegionHandle handle,
                        const WaterRegionDescription& region)
{
    constexpr std::string_view OPERATION = "Water::update_region";
    (void)checked(OPERATION, region);
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world(OPERATION);
    WaterRegionDescription* found = m_state->regions.find(handle);
    if (found == nullptr)
    {
        throw_unknown(OPERATION, "region", m_state->description.debug_name);
    }
    *found = region;
    m_state->layout_edited = true;
}

void
GpuWater::remove_region(WaterRegionHandle handle)
{
    constexpr std::string_view OPERATION = "Water::remove_region";
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world(OPERATION);
    if (m_state->regions.find(handle) == nullptr)
    {
        throw_unknown(OPERATION, "region", m_state->description.debug_name);
    }
    m_state->regions.remove(handle);
    m_state->layout_edited = true;
}

auto
GpuWater::add_boundary(const WaterBoundaryDescription& boundary) -> WaterBoundaryHandle
{
    constexpr std::string_view OPERATION = "Water::add_boundary";
    (void)m_state->boundary_record(OPERATION, boundary);
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world(OPERATION);
    require_room(OPERATION, "boundaries", m_state->boundaries.count(), WATER_MAXIMUM_BOUNDARIES);
    m_state->layout_edited = true;
    return m_state->boundaries.add(boundary);
}

void
GpuWater::update_boundary(WaterBoundaryHandle handle,
                          const WaterBoundaryDescription& boundary)
{
    constexpr std::string_view OPERATION = "Water::update_boundary";
    (void)m_state->boundary_record(OPERATION, boundary);
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world(OPERATION);
    WaterBoundaryDescription* found = m_state->boundaries.find(handle);
    if (found == nullptr)
    {
        throw_unknown(OPERATION, "boundary", m_state->description.debug_name);
    }
    *found = boundary;
    m_state->layout_edited = true;
}

void
GpuWater::remove_boundary(WaterBoundaryHandle handle)
{
    constexpr std::string_view OPERATION = "Water::remove_boundary";
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world(OPERATION);
    if (m_state->boundaries.find(handle) == nullptr)
    {
        throw_unknown(OPERATION, "boundary", m_state->description.debug_name);
    }
    m_state->boundaries.remove(handle);
    m_state->layout_edited = true;
}

auto
GpuWater::statistics() const -> WaterStatistics
{
    const std::scoped_lock lock{m_state->mutex};
    m_state->require_world("Water::statistics");
    return m_state->published;
}

auto
GpuWater::read_tiles() -> std::vector<WaterTileContents>
{
    State& state = *m_state;
    const std::scoped_lock lock{state.mutex};
    state.require_world("Water::read_tiles");
    std::vector<WaterTileContents> contents;
    if (state.steps == 0)
    {
        return contents;
    }

    // The state and the fields of the slots in use, copied into a buffer of their own.
    const std::uint64_t state_bytes = state.slot_count() * STATE_TILE_BYTES;
    const std::uint64_t field_bytes = state.slot_count() * FIELD_TILE_BYTES;
    std::vector<std::unique_ptr<Buffer>> none;
    HostBuffer copied{"GPU physics: water tiles read back", MemoryLocation::HOST_READBACK, BufferUsage::TRANSFER_DESTINATION};
    copied.reserve(*state.device, state_bytes + field_bytes, none);
    state.between_steps([&](ComputeRecorder& recorder) {
        recorder.barrier({.memory_barriers = std::span{&COMPUTE_TO_TRANSFER, 1}});
        const std::array state_region{BufferCopyRegion{.size = state_bytes}};
        recorder.copy_buffer(state.states[state.start]->handle(), copied.buffer().handle(), state_region);
        const std::array field_region{BufferCopyRegion{.destination_offset = state_bytes, .size = field_bytes}};
        recorder.copy_buffer(state.fields->handle(), copied.buffer().handle(), field_region);
        recorder.barrier({.memory_barriers = std::span{&TRANSFER_TO_HOST, 1}});
    });
    copied.buffer().invalidate_mapped_range();

    // Each active tile's own cells (no ghosts), plane by plane.
    const std::span<const std::byte> bytes = copied.bytes();
    const auto plane = [&bytes](std::uint64_t first) {
        std::vector<float> values(std::size_t{WATER_TILE_CELLS} * WATER_TILE_CELLS);
        for (std::uint32_t z = 0; z < WATER_TILE_CELLS; ++z)
        {
            const std::uint64_t row = first + ((z + WATER_HALO_CELLS) * TILE_ROW + WATER_HALO_CELLS) * sizeof(float);
            std::memcpy(values.data() + std::size_t{z} * WATER_TILE_CELLS, bytes.data() + row, WATER_TILE_CELLS * sizeof(float));
        }
        return values;
    };
    for (const std::uint32_t slot : state.active)
    {
        const TilePlace& place = state.tiles[slot];
        const float cell_size = state.cell_size(place.level);
        const std::uint64_t first = slot * STATE_TILE_BYTES;
        contents.push_back({.level = place.level,
                            .minimum_x = state.description.domain.minimum_x + static_cast<float>(place.x * WATER_TILE_CELLS) * cell_size,
                            .minimum_z = state.description.domain.minimum_z + static_cast<float>(place.z * WATER_TILE_CELLS) * cell_size,
                            .cell_size = cell_size,
                            .cells_x = std::min(WATER_TILE_CELLS, (state.finest_cells[0] >> place.level) - place.x * WATER_TILE_CELLS),
                            .cells_z = std::min(WATER_TILE_CELLS, (state.finest_cells[1] >> place.level) - place.z * WATER_TILE_CELLS),
                            .beds = plane(state_bytes + slot * FIELD_TILE_BYTES),
                            .depths = plane(first),
                            .momenta_x = plane(first + PLANE_BYTES),
                            .momenta_z = plane(first + 2 * PLANE_BYTES)});
    }
    return contents;
}

void
GpuWater::release() noexcept
{
    m_state->released.store(true, std::memory_order_release);
}

auto
GpuWater::released() const noexcept -> bool
{
    return m_state->released.load(std::memory_order_acquire);
}

void
GpuWater::detach() noexcept
{
    // Everything of the device goes now (the world is being destroyed, its last submission done).
    State& state = *m_state;
    const std::scoped_lock lock{state.mutex};
    state.gone = true;
    state.between_steps = {};
    for (std::unique_ptr<Buffer>* buffer :
         {&state.states[0], &state.states[1], &state.states[2], &state.fields, &state.marks, &state.tile_headers, &state.active_slots, &state.summaries})
    {
        buffer->reset();
    }
    state.bathymetries = GpuArray{{}, sizeof(GpuBathymetry)};
    state.heights = GpuArray{{}, sizeof(float)};
    state.region_records = GpuArray{{}, sizeof(GpuWaterRegion)};
    state.region_points = GpuArray{{}, sizeof(WaterPoint)};
    state.boundary_records = GpuArray{{}, sizeof(GpuWaterBoundary)};
    for (HostBuffer* buffer : {&state.parameters, &state.corners, &state.upload, &state.readback})
    {
        *buffer = HostBuffer{{}, MemoryLocation::HOST_UPLOAD, BufferUsage::STORAGE};
    }
    for (std::shared_ptr<ComputePipeline>* pipeline : {&state.tiles_pass, &state.marks_pass, &state.ghosts_pass, &state.update_pass, &state.summaries_pass})
    {
        pipeline->reset();
    }
    state.modules.clear();
    state.device = nullptr;
}

void
GpuWater::set_timer(profiler::GpuTimer* timer) noexcept
{
    m_state->passes.set(timer);
}

void
GpuWater::begin_step(float substep_seconds,
                     float gravity)
{
    State& state = *m_state;
    state.gravity = std::max(gravity, 0.0F);
    {
        const std::scoped_lock lock{state.mutex};
        state.step_edits.append_range(std::move(state.edits) | std::views::as_rvalue);
        state.edits.clear();
        if (state.layout_edited)
        {
            state.take_layout();
        }
    }
    state.substep_seconds = substep_seconds;
    state.replays = 0;
    state.updates = state.planned_updates(state.rate);
}

void
GpuWater::record_begin(ComputeRecorder& recorder,
                       bool replay,
                       std::vector<std::unique_ptr<Buffer>>& retired)
{
    State& state = *m_state;
    state.source = state.start;
    state.target = (state.start + 1) % 3;
    state.recorded_updates = 0;
    recorder.barrier({.memory_barriers = std::span{&BEFORE_PASSES, 1}});
    if (!replay)
    {
        PROFILE_GPU_SCOPE("water uploads", recorder, state.passes);
        state.record_uploads(recorder, retired);
    }
    state.write_parameters();
    recorder.fill_buffer(state.summaries->handle(), 0, std::uint64_t{state.slot_count()} * sizeof(GpuWaterSummary), 0);
    recorder.barrier({.memory_barriers = std::span{&BEFORE_PASSES, 1}});
    if (!replay)
    {
        state.record_edits(recorder);
        state.tiles_changed = false;
    }
}

void
GpuWater::record_substep(ComputeRecorder& recorder)
{
    State& state = *m_state;
    const std::uint32_t tiles = state.active_count();
    for (std::uint32_t update = 0; update < state.updates && tiles > 0; ++update)
    {
        {
            PROFILE_GPU_SCOPE("water_ghosts", recorder, state.passes);
            record_pass(recorder, *state.ghosts_pass, state.push(0), tiles);
        }
        {
            PROFILE_GPU_SCOPE("water_update", recorder, state.passes);
            record_pass(recorder, *state.update_pass, state.push(state.recorded_updates == 0 ? 0U : 1U), 4 * tiles);
        }
        // The next update reads what this one wrote, and writes the third state.
        const std::uint32_t written = state.target;
        state.target = 3 - state.start - written;
        state.source = written;
        ++state.recorded_updates;
    }
}

void
GpuWater::record_end(ComputeRecorder& recorder)
{
    State& state = *m_state;
    const std::uint32_t tiles = state.active_count();
    if (tiles == 0)
    {
        return;
    }
    {
        PROFILE_GPU_SCOPE("water_summaries", recorder, state.passes);
        record_pass(recorder, *state.summaries_pass, state.push(0), tiles);
    }
    recorder.barrier({.memory_barriers = std::span{&COMPUTE_TO_TRANSFER, 1}});
    const std::array regions{BufferCopyRegion{.size = std::uint64_t{state.slot_count()} * sizeof(GpuWaterSummary)}};
    recorder.copy_buffer(state.summaries->handle(), state.readback.buffer().handle(), regions);
    recorder.barrier({.memory_barriers = std::span{&TRANSFER_TO_HOST, 1}});
}

auto
GpuWater::accept_step() -> bool
{
    State& state = *m_state;
    state.read.resize(state.slot_count());
    state.readback.buffer().invalidate_mapped_range();
    std::memcpy(state.read.data(), state.readback.bytes().data(), state.read.size() * sizeof(GpuWaterSummary));

    // The tiles' figures together.
    WaterStatistics figures{.step = state.steps + 1,
                            .active_tiles = state.active_count(),
                            .minimum_surface = std::numeric_limits<float>::infinity(),
                            .maximum_surface = -std::numeric_limits<float>::infinity(),
                            .updates_per_substep = state.updates,
                            .update_seconds = state.update_seconds(),
                            .replays = state.replays};
    float first_rate = 0.0F;
    float maximum_rate = 0.0F;
    bool finite_rates = true;
    for (const std::uint32_t slot : state.active)
    {
        const GpuWaterSummary& summary = state.read[slot];
        const double cell_size = state.cell_size(state.tiles[slot].level);
        figures.wet_cells += summary.wet_cells;
        figures.volume += static_cast<double>(summary.depth_sum) * cell_size * cell_size;
        for (const float exchanged : summary.exchanged)
        {
            figures.boundary_volume += static_cast<double>(exchanged) * cell_size * cell_size;
        }
        figures.clamped_cells += summary.clamped_cells;
        figures.non_finite_cells += summary.non_finite_cells;
        if (summary.wet_cells > 0)
        {
            figures.minimum_surface = std::min(figures.minimum_surface, summary.minimum_surface);
            figures.maximum_surface = std::max(figures.maximum_surface, summary.maximum_surface);
            figures.maximum_speed = std::max(figures.maximum_speed, summary.maximum_speed);
        }
        first_rate = std::isfinite(summary.first_rate) ? std::max(first_rate, summary.first_rate) : std::numeric_limits<float>::infinity();
        finite_rates = finite_rates && std::isfinite(summary.maximum_rate);
        maximum_rate = std::isfinite(summary.maximum_rate) ? std::max(maximum_rate, summary.maximum_rate) : maximum_rate;
    }
    if (figures.wet_cells == 0)
    {
        figures.minimum_surface = 0.0F;
        figures.maximum_surface = 0.0F;
    }
    const auto fail = [&state](std::string_view problem, std::string_view suggestion) {
        throw PhysicsError({.backend = PhysicsBackendKind::GPU_XPBD,
                            .operation = "PhysicsWorld::step",
                            .problem = std::format("water '{}': {}", state.description.debug_name, problem),
                            .suggestion = std::string{suggestion}});
    };
    if (!std::isfinite(first_rate))
    {
        fail("its state at the step's start is not finite", "fill it again, or make a new one");
    }

    // Short enough updates: no wave crossed more of a cell than it may. (An attempt that went wrong may have measured
    // anything after its first update: the first one's speeds, doubled, then count.)
    figures.cfl = finite_rates ? maximum_rate * state.update_seconds() : std::numeric_limits<float>::infinity();
    if (figures.cfl <= WATER_MAXIMUM_CFL && figures.non_finite_cells == 0)
    {
        state.rate = maximum_rate;
        figures.volume_change = figures.volume - state.volume;
        state.statistics = figures;
        return true;
    }
    if (state.updates == WATER_MAXIMUM_UPDATES)
    {
        fail(std::format("{} updates of {} s a substep are too long for it (CFL number {:.2f}, at most {})", state.updates, state.update_seconds(), figures.cfl,
                         WATER_MAXIMUM_CFL),
             "use larger cells, more substeps (SolverDescription::sub_steps) or a lower maximum speed");
    }
    const std::uint32_t needed = state.planned_updates(finite_rates ? maximum_rate : 2.0F * first_rate);
    state.updates = std::min(std::max(needed, 2 * state.updates), WATER_MAXIMUM_UPDATES);
    ++state.replays;
    return false;
}

void
GpuWater::complete_step()
{
    State& state = *m_state;
    state.start = state.source;
    state.volume = state.statistics.volume;
    const std::scoped_lock lock{state.mutex};
    state.steps = state.statistics.step;
    state.published = state.statistics;
}

// ===================================================================================================== Water

Water::Water(std::shared_ptr<GpuWater> water) noexcept
    : m_water{std::move(water)}
{
}

Water::~Water()
{
    if (m_water != nullptr)
    {
        m_water->release();
    }
}

auto
Water::description() const noexcept -> const WaterDescription&
{
    return m_water->description();
}

auto
Water::domain() const noexcept -> WaterDomain
{
    return m_water->domain();
}

auto
Water::add_region(const WaterRegionDescription& region) -> WaterRegionHandle
{
    return m_water->add_region(region);
}

void
Water::update_region(WaterRegionHandle handle,
                     const WaterRegionDescription& region)
{
    m_water->update_region(handle, region);
}

void
Water::remove_region(WaterRegionHandle handle)
{
    m_water->remove_region(handle);
}

auto
Water::add_boundary(const WaterBoundaryDescription& boundary) -> WaterBoundaryHandle
{
    return m_water->add_boundary(boundary);
}

void
Water::update_boundary(WaterBoundaryHandle handle,
                       const WaterBoundaryDescription& boundary)
{
    m_water->update_boundary(handle, boundary);
}

void
Water::remove_boundary(WaterBoundaryHandle handle)
{
    m_water->remove_boundary(handle);
}

void
Water::set_bathymetry(const Bathymetry& bathymetry)
{
    m_water->set_bathymetry(bathymetry);
}

void
Water::fill(const WaterFillDescription& fill)
{
    m_water->fill(fill);
}

auto
Water::statistics() const -> WaterStatistics
{
    return m_water->statistics();
}

auto
Water::read_tiles() const -> std::vector<WaterTileContents>
{
    return m_water->read_tiles();
}

} // namespace gfx::physics::gpu_xpbd
