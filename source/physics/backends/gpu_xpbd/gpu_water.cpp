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
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.physics.enums;
import gfx.physics.errors;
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
/// the bodies' displacement, the open share).
constexpr std::uint64_t STATE_TILE_BYTES = 3 * PLANE_BYTES;
constexpr std::uint64_t FIELD_TILE_BYTES = 4 * PLANE_BYTES;
static_assert(WATER_MAXIMUM_TILES * FIELD_TILE_BYTES <= GPU_XPBD_STORAGE_BUFFER_RANGE, "a water's buffers must be addressable on every device");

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
    float manning = 0.0F;          ///< Roughness.
    float wind_x = 0.0F;           ///< Wind stress over the density.
    float wind_z = 0.0F;
    std::uint32_t flux = 0;        ///< WaterFlux.
    std::uint32_t finest_cells_x = 0; ///< The domain in cells of level 0.
    std::uint32_t finest_cells_z = 0;
    std::uint32_t active_count = 0;   ///< Active tiles.
    std::uint32_t tiles = 0;          ///< Bindless indices: the headers,
    std::uint32_t active_tiles = 0;   ///< the active slots,
    std::uint32_t fields = 0;         ///< the fields,
    std::uint32_t summaries = 0;      ///< the summaries,
    std::uint32_t bathymetries = 0;   ///< the bathymetries' records,
    std::uint32_t heights = 0;        ///< and heights.
    std::array<std::uint32_t, 11> reserved{};
};
static_assert(sizeof(GpuWaterParameters) == 128 && offsetof(GpuWaterParameters, tiles) == 60);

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
    std::array<std::uint32_t, 4> reserved{};
};
static_assert(sizeof(GpuWaterTile) == 64);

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
    std::array<std::uint32_t, 7> reserved{};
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

/// The coarsest tiles along an extent of @p size meters.
[[nodiscard]] auto
coarsest_tiles(float size,
               const WaterDescription& description) noexcept -> double
{
    const double tile = static_cast<double>(description.finest_cell_size) * WATER_TILE_CELLS * static_cast<double>(1U << description.coarsest_level);
    return std::ceil(static_cast<double>(size) / tile - 1e-6);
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
    const WaterParameters& parameters = description.parameters;
    require(std::isfinite(parameters.manning_coefficient) && parameters.manning_coefficient >= 0.0F,
            std::format("a Manning coefficient of {}", parameters.manning_coefficient));
    require(std::isfinite(parameters.wind_stress.x) && std::isfinite(parameters.wind_stress.z), "a wind stress that is not finite");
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
        , ghosts_pass{make_pipeline(target_device, shaders::water_ghosts_comp, modules)}
        , update_pass{make_pipeline(target_device, shaders::water_update_comp, modules)}
        , summaries_pass{make_pipeline(target_device, shaders::water_summaries_comp, modules)}
    {
    }

    // ------------------------------------------------------------------------------------------------ the application's side
    const WaterDescription description;
    mutable std::mutex mutex{};         ///< Protects the edits, the published figures and `gone`.
    std::vector<Edit> edits{};          ///< In the order they were made.
    WaterStatistics published{};        ///< Of the last completed step.
    bool gone = false;                  ///< The world was destroyed.
    std::atomic<bool> released{false};  ///< The application's object was destroyed.

    // ------------------------------------------------------------------------------------------------ the GPU objects
    Device* device;
    BetweenSteps between_steps;
    std::vector<std::unique_ptr<ShaderModule>> modules{};
    std::shared_ptr<ComputePipeline> tiles_pass{};
    std::shared_ptr<ComputePipeline> ghosts_pass{};
    std::shared_ptr<ComputePipeline> update_pass{};
    std::shared_ptr<ComputePipeline> summaries_pass{};
    std::array<std::unique_ptr<Buffer>, 3> states{}; ///< The water: one is the step's start, the updates alternate on the others.
    std::unique_ptr<Buffer> fields{};
    std::unique_ptr<Buffer> tile_headers{};
    std::unique_ptr<Buffer> active_slots{};          ///< The active slots, then the activated ones.
    std::unique_ptr<Buffer> summaries{};
    GpuArray bathymetries{"GPU physics: water bathymetries", sizeof(GpuBathymetry)};
    GpuArray heights{"GPU physics: water bathymetry heights", sizeof(float)};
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
    // The domain in whole tiles of the coarsest level, all active.
    const auto count_x = static_cast<std::uint32_t>(coarsest_tiles(description.domain.size_x, description));
    const auto count_z = static_cast<std::uint32_t>(coarsest_tiles(description.domain.size_z, description));
    finest_cells = {(count_x * WATER_TILE_CELLS) << description.coarsest_level, (count_z * WATER_TILE_CELLS) << description.coarsest_level};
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
        headers[slot] = header;
    }
}

void
GpuWater::State::write_parameters()
{
    const WaterParameters& flow = description.parameters;
    const GpuWaterParameters values{
        .minimum_x = description.domain.minimum_x,
        .minimum_z = description.domain.minimum_z,
        .finest_cell_size = description.finest_cell_size,
        .gravity = gravity,
        .update_seconds = update_seconds(),
        .dry_depth = description.dry_depth,
        .maximum_speed = description.maximum_speed,
        .default_bed = description.bed,
        .manning = flow.manning_coefficient,
        .wind_x = flow.wind_stress.x / WATER_DENSITY,
        .wind_z = flow.wind_stress.z / WATER_DENSITY,
        .flux = std::to_underlying(description.flux),
        .finest_cells_x = finest_cells[0],
        .finest_cells_z = finest_cells[1],
        .active_count = active_count(),
        .tiles = tile_headers->bindless_index().value(),
        .active_tiles = active_slots->bindless_index().value(),
        .fields = fields->bindless_index().value(),
        .summaries = summaries->bindless_index().value(),
        .bathymetries = bathymetries.index(),
        .heights = heights.index(),
    };
    std::memcpy(parameters.bytes().data(), &values, sizeof(values));
    parameters.buffer().flush_mapped_range();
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
    recorder.barrier({.memory_barriers = std::span{&TRANSFER_TO_TRANSFER, 1}});

    // What changed, through one staging buffer: the headers, the active slots then the activated ones, the new
    // bathymetries' records and heights.
    std::vector<GpuWaterTile> headers(tiles_changed ? slot_count() : 0);
    if (tiles_changed)
    {
        write_headers(headers);
    }
    const std::uint64_t list_bytes = tiles_changed ? (active.size() + activated.size()) * sizeof(std::uint32_t) : 0;
    const std::uint64_t total = headers.size() * sizeof(GpuWaterTile) + list_bytes + (laid.size() - uploaded_bathymetries) * sizeof(GpuBathymetry) +
                                std::uint64_t{height_count - uploaded_heights} * sizeof(float);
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
            const std::array regions{BufferCopyRegion{.source_offset = offset, .destination_offset = at, .size = bytes.size()}};
            recorder.copy_buffer(upload.buffer().handle(), into.handle(), regions);
            offset += bytes.size();
        };
        if (tiles_changed)
        {
            copy(std::as_bytes(std::span{headers}), *tile_headers, 0);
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
    std::vector<std::string> problems;
    if (!fill.area.empty() && fill.area.size() < 3)
    {
        problems.push_back(std::format("an area of {} corners", fill.area.size()));
    }
    if (!std::ranges::all_of(fill.area, [](const WaterPoint& corner) { return std::isfinite(corner.x) && std::isfinite(corner.z); }))
    {
        problems.emplace_back("a corner that is not finite");
    }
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
         {&state.states[0], &state.states[1], &state.states[2], &state.fields, &state.tile_headers, &state.active_slots, &state.summaries})
    {
        buffer->reset();
    }
    state.bathymetries = GpuArray{{}, sizeof(GpuBathymetry)};
    state.heights = GpuArray{{}, sizeof(float)};
    for (HostBuffer* buffer : {&state.parameters, &state.corners, &state.upload, &state.readback})
    {
        *buffer = HostBuffer{{}, MemoryLocation::HOST_UPLOAD, BufferUsage::STORAGE};
    }
    for (std::shared_ptr<ComputePipeline>* pipeline : {&state.tiles_pass, &state.ghosts_pass, &state.update_pass, &state.summaries_pass})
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
    {
        const std::scoped_lock lock{state.mutex};
        state.step_edits.append_range(std::move(state.edits) | std::views::as_rvalue);
        state.edits.clear();
    }
    state.substep_seconds = substep_seconds;
    state.gravity = std::max(gravity, 0.0F);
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
