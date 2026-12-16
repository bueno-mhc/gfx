// World streaming: the policy (wanted cells and their keys), the cells' states, time-sliced activation and deactivation, fast
// travel, the memory guard, the metrics. Profiler scopes "World: ...".
module;

#define GFX_PROFILE_CATEGORY ::gfx::profiler::ProfilerCategory::ASSETS
#include <gfx/profiler.hpp>

module gfx.assets.world;

import std;
import gfx.core;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.foundation;
import gfx.assets.core;
import gfx.assets.types;
import gfx.profiler;

namespace gfx::assets
{

namespace
{

constexpr std::uint32_t NO_RECORD = 0xFFFFFFFFU;
constexpr float NOT_WANTED = std::numeric_limits<float>::infinity();

/// A cell's square in meters, relative to a source's cell corner (X and Z).
struct Square
{
    double minimum_x = 0.0;
    double minimum_z = 0.0;
    double maximum_x = 0.0;
    double maximum_z = 0.0;
};

/// Meters from (@p x, @p z) to @p square (0 inside).
[[nodiscard]] auto
point_distance(double x,
               double z,
               const Square& square) noexcept -> double
{
    const double dx = std::max({square.minimum_x - x, 0.0, x - square.maximum_x});
    const double dz = std::max({square.minimum_z - z, 0.0, z - square.maximum_z});
    return std::sqrt(dx * dx + dz * dz);
}

/// Meters from the segment (@p ax, @p az) → (@p bx, @p bz) to @p square, and where along the segment (0 to 1) it comes nearest.
[[nodiscard]] auto
segment_distance(double ax,
                 double az,
                 double bx,
                 double bz,
                 const Square& square) noexcept -> std::pair<double, double>
{
    // Crossing the square: clipped (Liang–Barsky), distance 0 where it enters.
    const double dx = bx - ax;
    const double dz = bz - az;
    double enter = 0.0;
    double leave = 1.0;
    const auto clip = [&](double p, double q) {
        if (p == 0.0)
        {
            return q >= 0.0;
        }
        const double t = q / p;
        if (p < 0.0)
        {
            enter = std::max(enter, t);
        }
        else
        {
            leave = std::min(leave, t);
        }
        return enter <= leave;
    };
    if (clip(-dx, ax - square.minimum_x) && clip(dx, square.maximum_x - ax) && clip(-dz, az - square.minimum_z) && clip(dz, square.maximum_z - az))
    {
        return {0.0, enter};
    }
    // Else the nearest of the endpoints to the square and the square's corners to the segment.
    const double length = dx * dx + dz * dz;
    std::pair best{point_distance(ax, az, square), 0.0};
    if (const double end = point_distance(bx, bz, square); end < best.first)
    {
        best = {end, 1.0};
    }
    for (const auto& [x, z] : {std::pair{square.minimum_x, square.minimum_z}, std::pair{square.maximum_x, square.minimum_z},
                               std::pair{square.minimum_x, square.maximum_z}, std::pair{square.maximum_x, square.maximum_z}})
    {
        const double t = length > 0.0 ? std::clamp(((x - ax) * dx + (z - az) * dz) / length, 0.0, 1.0) : 0.0;
        const double px = ax + t * dx - x;
        const double pz = az + t * dz - z;
        if (const double distance = std::sqrt(px * px + pz * pz); distance < best.first)
        {
            best = {distance, t};
        }
    }
    return best;
}

/// Whether @p first is more urgent than @p second.
[[nodiscard]] constexpr auto
more_urgent(RequestPriority first,
            RequestPriority second) noexcept -> bool
{
    return std::to_underlying(first) < std::to_underlying(second);
}

/// Whether a reload of @p manifest runs (its failure is not final yet).
[[nodiscard]] auto
is_reloading(const AssetManager& manager,
             const AssetReference<WorldCellAsset>& manifest) -> bool
{
    const std::optional<AssetInformation> information = manager.information(manifest.untyped().handle());
    return information && information->reloading;
}

} // namespace

auto
ActivationBudget::remaining() const noexcept -> std::chrono::nanoseconds
{
    if (m_deadline == std::chrono::steady_clock::time_point::max())
    {
        return std::chrono::nanoseconds::max();
    }
    return std::max(std::chrono::nanoseconds{0}, std::chrono::duration_cast<std::chrono::nanoseconds>(m_deadline - std::chrono::steady_clock::now()));
}

/// A cell the streamer holds (any state but UNLOADED).
struct CellRecord
{
    std::uint32_t cell = 0;
    WorldCellState state = WorldCellState::UNLOADED;
    AssetReference<WorldCellAsset> manifest{};
    std::vector<Bundle> bundles{};                 ///< One per variant the manifest lists (those after bundle_count: empty, kept).
    std::uint32_t bundle_count = 0;                ///< Bundles in use.
    std::vector<UntypedAssetReference> assets{};   ///< In the manifest's order.
    RequestPriority priority = RequestPriority::PREFETCH;
    std::uint32_t activator = 0;                   ///< Activators done (activating) or left (deactivating).
    bool partial = false;                          ///< Activating: the activator after those done was called, not done yet.
    bool reactivate = false;                       ///< Deactivating, but wanted again.
    bool prefetched = false;                       ///< Requested for a predicted path alone.
    bool prefetch_hit = false;                     ///< Prefetched, then within a source's load radius.
    bool retrying = false;                         ///< Its manifest failed before and is being reloaded.
    std::chrono::steady_clock::time_point requested_at{};
    // This update's policy.
    float key = NOT_WANTED;
    bool wanted = false;
    bool keep = false;
    bool critical = false;
    bool predicted_only = true;
};

/// A source the streamer follows.
struct SourceRecord
{
    StreamingSource source{};
    std::uint8_t generation = 1;
    bool live = false;
    bool placed = false;      ///< Whether its cell is known (entries are counted from the second cell on).
    std::int64_t cell_x = 0;
    std::int64_t cell_z = 0;
};

/// A cell whose manifest failed: requested again (reloaded) from @p update on, while a source wants it.
struct Retry
{
    std::uint32_t cell = 0;
    std::uint64_t update = 0;
    AssetReference<WorldCellAsset> manifest{}; ///< The failed manifest (cached LOAD_FAILED: requesting it again gives it back).
};

/// A cell wanted by the policy without a record yet.
struct Candidate
{
    std::uint32_t cell = 0;
    float key = NOT_WANTED;
    bool wanted = false;
    bool critical = false;
    bool predicted_only = true;
};

struct WorldStreamer::State
{
    WorldStreamerDescription description{};
    std::vector<std::byte> world_bytes{};
    WorldView world{};
    double cell_size = 0.0;
    std::vector<std::array<std::int64_t, 4>> lookup{}; ///< (layer, x, z, cell), sorted.
    std::vector<std::uint8_t> layer_enabled{};
    std::vector<SourceRecord> sources{};
    std::vector<CellRecord> records{};
    std::vector<std::uint32_t> free_records{};
    std::vector<std::uint32_t> record_of_cell{};
    std::vector<Retry> retries{};                  ///< Cells whose manifest failed.
    std::vector<Candidate> candidates{};
    std::vector<std::uint32_t> order{};
    std::vector<std::uint32_t> variants{};         ///< Scratch: the variants a manifest lists.
    std::vector<AssetGuid> guids{};                ///< Scratch: the GUIDs of one variant.
    std::uint32_t maximum_cell_assets = 0;         ///< The most assets a cell's manifest lists (the world says): records' room.
    std::uint64_t updates = 0;
    bool travelling = false;
    std::uint32_t travel_source = 0;
    std::vector<std::uint32_t> minimal{};
    float factor = 1.0F;
    std::uint32_t quiet = 0;
    WorldStreamerStatistics statistics{};
    LatencyHistogram to_loaded{};
    LatencyHistogram to_active{};

    [[nodiscard]] auto find(std::uint32_t layer,
                            std::int64_t x,
                            std::int64_t z) const noexcept -> std::optional<std::uint32_t>
    {
        const std::array<std::int64_t, 4> key{layer, x, z, std::numeric_limits<std::int64_t>::min()};
        const auto found = std::ranges::lower_bound(lookup, key);
        if (found == lookup.end() || (*found)[0] != layer || (*found)[1] != x || (*found)[2] != z)
        {
            return std::nullopt;
        }
        return static_cast<std::uint32_t>((*found)[3]);
    }

    [[nodiscard]] auto record(std::uint32_t cell) noexcept -> CellRecord*
    {
        const std::uint32_t index = record_of_cell[cell];
        return index == NO_RECORD ? nullptr : &records[index];
    }

    [[nodiscard]] auto streamed(const CellRecord& record) const noexcept -> StreamedCell
    {
        const WorldCell cell = world.cell(record.cell);
        return StreamedCell{.index = record.cell,
                            .coordinates = cell.coordinates,
                            .layer = cell.layer,
                            .corner = WorldPosition{.cell = {cell.coordinates.x, 0, cell.coordinates.z}},
                            .manifest = record.manifest.is_valid() ? &description.manager->get(record.manifest).view : nullptr,
                            .assets = record.assets};
    }

    [[nodiscard]] auto source(StreamingSourceHandle handle,
                              std::string_view operation) -> SourceRecord&
    {
        const std::uint32_t index = handle ? handle.index(handle_key_of()) : NO_RECORD;
        if (index >= sources.size() || !sources[index].live || sources[index].generation != handle.generation(handle_key_of()))
        {
            throw AssetManagerError({.subsystem = AssetSubsystem::WORLD,
                                     .operation = std::string{operation},
                                     .problems = {std::format("{} is not a source of this streamer (removed, or given by another)", handle)},
                                     .suggestion = "use the handle add_source() returned, until remove_source()"});
        }
        return sources[index];
    }

    static auto handle_key_of() noexcept -> HandleKey;

    /// Each record's key, wanted, kept and critical from every source; cells without records wanted as candidates.
    void policy();
    /// The priority of a cell with key @p key.
    [[nodiscard]] auto priority_of(float key,
                                   bool critical,
                                   bool predicted_only) const noexcept -> RequestPriority;
    /// Requests the assets @p record's manifest lists: LOADING.
    void request_assets(CellRecord& record,
                        RequestPriority priority);
    /// Requests the candidates' manifests, smallest keys first, while fewer than the limit load.
    void request_candidates(std::uint32_t loading,
                            std::chrono::steady_clock::time_point now);
    /// Activations then deactivations within the budget.
    void activate_and_deactivate();
    /// Counts sources that entered a cell not ACTIVE.
    void count_entries();
    /// Cells per state.
    void count_cells();
    /// Whether cell @p index is within a source's unload radius.
    [[nodiscard]] auto within_unload_radius(std::uint32_t index) const noexcept -> bool;

    /// A new record at the end of records, with room for the largest manifest (one variant; its bundle can be asked again).
    auto make_record() -> std::uint32_t
    {
        const auto index = static_cast<std::uint32_t>(records.size());
        CellRecord& record = records.emplace_back();
        record.assets.reserve(maximum_cell_assets);
        record.bundles.emplace_back().reserve(2 * std::size_t{maximum_cell_assets});
        if (order.capacity() < records.size())
        {
            order.reserve(records.capacity()); // every record may be activated or deactivated in one update
        }
        return index;
    }

    /// Releases @p record's references: the cell is UNLOADED.
    void release(CellRecord& record)
    {
        record.manifest.reset();
        for (Bundle& bundle : record.bundles)
        {
            bundle.clear();
        }
        record.bundle_count = 0;
        record.assets.clear();
        record.state = WorldCellState::UNLOADED;
        record.activator = 0;
        record.partial = false;
        record.reactivate = false;
        record.prefetched = false;
        record.prefetch_hit = false;
        record.retrying = false;
        const std::uint32_t index = record_of_cell[record.cell];
        record_of_cell[record.cell] = NO_RECORD;
        free_records.push_back(index);
    }

    /// The radii of @p source now.
    [[nodiscard]] auto radii(const StreamingSource& source) const noexcept -> std::pair<double, double>
    {
        const double scale = static_cast<double>(std::max(source.radius_scale, 0.0F)) * static_cast<double>(factor);
        return {static_cast<double>(description.load_radius) * scale, static_cast<double>(description.unload_radius) * scale};
    }

    /// Calls @p visit(cell, square) for the cells of enabled layers within @p reach of the segment of @p source.
    template<class Visit>
    void for_each_cell_near(const StreamingSource& source,
                            double reach,
                            double prediction,
                            Visit&& visit) const
    {
        const double ax = static_cast<double>(source.position.offset[0]);
        const double az = static_cast<double>(source.position.offset[2]);
        const double bx = ax + static_cast<double>(source.velocity[0]) * prediction;
        const double bz = az + static_cast<double>(source.velocity[2]) * prediction;
        const auto first_x = static_cast<std::int64_t>(std::floor((std::min(ax, bx) - reach) / cell_size));
        const auto last_x = static_cast<std::int64_t>(std::floor((std::max(ax, bx) + reach) / cell_size));
        const auto first_z = static_cast<std::int64_t>(std::floor((std::min(az, bz) - reach) / cell_size));
        const auto last_z = static_cast<std::int64_t>(std::floor((std::max(az, bz) + reach) / cell_size));
        // Only the world's range (the source's cell may be anywhere: saturate before adding).
        const auto absolute = [](std::int64_t cell, std::int64_t relative) {
            return relative > 0 && cell > std::numeric_limits<std::int64_t>::max() - relative   ? std::numeric_limits<std::int64_t>::max()
                   : relative < 0 && cell < std::numeric_limits<std::int64_t>::min() - relative ? std::numeric_limits<std::int64_t>::min()
                                                                                                : cell + relative;
        };
        const std::int64_t minimum_x = std::max(absolute(source.position.cell[0], first_x), world.minimum_cell().x);
        const std::int64_t maximum_x = std::min(absolute(source.position.cell[0], last_x), world.maximum_cell().x);
        const std::int64_t minimum_z = std::max(absolute(source.position.cell[2], first_z), world.minimum_cell().z);
        const std::int64_t maximum_z = std::min(absolute(source.position.cell[2], last_z), world.maximum_cell().z);
        for (std::int64_t x = minimum_x; x <= maximum_x; ++x)
        {
            for (std::int64_t z = minimum_z; z <= maximum_z; ++z)
            {
                const double left = static_cast<double>(x - source.position.cell[0]) * cell_size;
                const double near = static_cast<double>(z - source.position.cell[2]) * cell_size;
                const Square square{.minimum_x = left, .minimum_z = near, .maximum_x = left + cell_size, .maximum_z = near + cell_size};
                for (std::uint32_t layer = 0; layer < layer_enabled.size(); ++layer)
                {
                    if (layer_enabled[layer] == 0)
                    {
                        continue;
                    }
                    if (const std::optional<std::uint32_t> cell = find(layer, x, z))
                    {
                        visit(*cell, square, ax, az, bx, bz);
                    }
                }
            }
        }
    }
};

auto
WorldStreamer::State::handle_key_of() noexcept -> HandleKey
{
    return WorldStreamer::handle_key();
}

void
WorldStreamer::State::policy()
{
    // Each record's key, wanted, kept and critical from every source; cells without records wanted as candidates.
    PROFILE_SCOPE("World: policy");
    for (CellRecord& record : records)
    {
        record.key = NOT_WANTED;
        record.wanted = false;
        record.keep = false;
        record.critical = false;
        record.predicted_only = true;
    }
    candidates.clear();
    const double prediction = static_cast<double>(description.prediction_seconds);
    for (std::uint32_t index = 0; index < sources.size(); ++index)
    {
        const SourceRecord& source = sources[index];
        if (!source.live)
        {
            continue;
        }
        const auto [load, unload] = radii(source.source);
        const std::array<float, 3>& view = source.source.view_direction;
        const bool looks = view[0] != 0.0F || view[2] != 0.0F;
        const double importance = std::max(static_cast<double>(source.source.importance), 1.0e-3);
        const bool travelling_source = travelling && index == travel_source;
        const double minimal_radius = static_cast<double>(description.fast_travel_radius);
        for_each_cell_near(source.source, unload, prediction, [&](std::uint32_t cell, const Square& square, double ax, double az, double bx, double bz) {
            const double distance = point_distance(ax, az, square);
            const auto [segment, along] = segment_distance(ax, az, bx, bz, square);
            if (distance > unload && segment > unload)
            {
                return;
            }
            // Cells the source is in or near first; predicted ones a share of the way further, those behind it later.
            const bool predicted_only = distance > load;
            const double travel = std::sqrt((bx - ax) * (bx - ax) + (bz - az) * (bz - az));
            double key = predicted_only ? segment + WORLD_PREDICTION_KEY_SHARE * along * travel : distance;
            if (looks && distance > 0.0)
            {
                const double cx = 0.5 * (square.minimum_x + square.maximum_x) - ax;
                const double cz = 0.5 * (square.minimum_z + square.maximum_z) - az;
                if (cx * static_cast<double>(view[0]) + cz * static_cast<double>(view[2]) < 0.0)
                {
                    key += WORLD_BEHIND_VIEW_PENALTY * cell_size;
                }
            }
            key /= importance;
            const bool wanted = distance <= load || segment <= load;
            const bool critical = distance == 0.0 || (travelling_source && distance <= minimal_radius);
            const float stored = critical ? 0.0F : static_cast<float>(key);
            if (CellRecord* found = record(cell))
            {
                if (found->prefetched && !found->prefetch_hit && !predicted_only)
                {
                    found->prefetch_hit = true;
                    ++statistics.prefetch_hits;
                }
                found->keep = true;
                found->key = std::min(found->key, stored);
                found->wanted = found->wanted || wanted;
                found->critical = found->critical || critical;
                found->predicted_only = found->predicted_only && predicted_only;
            }
            else if (wanted)
            {
                candidates.push_back(Candidate{.cell = cell, .key = stored, .wanted = true, .critical = critical, .predicted_only = predicted_only});
            }
        });
    }
}

auto
WorldStreamer::State::priority_of(float key,
                                  bool critical,
                                  bool predicted_only) const noexcept -> RequestPriority
{
    return critical                                     ? RequestPriority::CRITICAL
           : predicted_only                             ? RequestPriority::LOW
           : static_cast<double>(key) < cell_size       ? RequestPriority::HIGH
                                                        : RequestPriority::NORMAL;
}

void
WorldStreamer::State::request_assets(CellRecord& record,
                                     RequestPriority priority)
{
    // The manifest's assets, a bundle per variant, references in the manifest's order (asked again at a more urgent priority:
    // the bundles take the same assets again, then release the old references). Records and their bundles are reused: their
    // storage only grows (a record meeting more variants or assets than before).
    AssetManager& manager = *description.manager;
    const WorldCellView& view = manager.get(record.manifest).view;
    variants.clear();
    for (std::uint32_t asset = 0; asset < view.asset_count(); ++asset)
    {
        if (std::ranges::find(variants, view.asset(asset).variant) == variants.end())
        {
            variants.push_back(view.asset(asset).variant);
        }
    }
    record.assets.resize(view.asset_count());
    for (std::uint32_t used = static_cast<std::uint32_t>(variants.size()); used < record.bundle_count; ++used)
    {
        record.bundles[used].clear();
    }
    record.bundle_count = static_cast<std::uint32_t>(variants.size());
    while (record.bundles.size() < variants.size())
    {
        record.bundles.emplace_back().reserve(2 * std::size_t{maximum_cell_assets}); // asked again: old and new members at once
    }
    for (std::uint32_t at = 0; at < variants.size(); ++at)
    {
        const std::uint32_t variant = variants[at];
        guids.clear();
        for (std::uint32_t asset = 0; asset < view.asset_count(); ++asset)
        {
            if (view.asset(asset).variant == variant)
            {
                guids.push_back(view.asset(asset).guid);
            }
        }
        Bundle& bundle = record.bundles[at];
        manager.request_bundle(guids, bundle, priority, variant);
        std::uint32_t member = 0;
        for (std::uint32_t asset = 0; asset < view.asset_count(); ++asset)
        {
            if (view.asset(asset).variant == variant)
            {
                record.assets[asset] = bundle.references()[member++];
            }
        }
    }
    record.priority = priority;
    record.state = WorldCellState::LOADING;
}

void
WorldStreamer::State::request_candidates(std::uint32_t loading,
                                         std::chrono::steady_clock::time_point now)
{
    // Duplicates (several sources, layers) merged, then the smallest keys first while fewer cells load than allowed.
    PROFILE_SCOPE("World: requests");
    std::ranges::sort(candidates, [](const Candidate& first, const Candidate& second) { return std::tie(first.cell, first.key) < std::tie(second.cell, second.key); });
    std::size_t kept = 0;
    for (std::size_t index = 0; index < candidates.size(); ++index)
    {
        if (kept > 0 && candidates[kept - 1].cell == candidates[index].cell)
        {
            Candidate& target = candidates[kept - 1];
            target.key = std::min(target.key, candidates[index].key);
            target.critical = target.critical || candidates[index].critical;
            target.predicted_only = target.predicted_only && candidates[index].predicted_only;
            continue;
        }
        candidates[kept++] = candidates[index];
    }
    candidates.resize(kept);
    std::ranges::sort(candidates, [](const Candidate& first, const Candidate& second) {
        return std::tuple{!first.critical, first.key, first.cell} < std::tuple{!second.critical, second.key, second.cell};
    });
    // Failed manifests no source wants within its unload radius are let go.
    std::erase_if(retries, [&](const Retry& retry) { return !within_unload_radius(retry.cell); });
    for (const Candidate& candidate : candidates)
    {
        if (loading >= description.maximum_loading_cells)
        {
            break;
        }
        const auto retry = std::ranges::find(retries, candidate.cell, &Retry::cell);
        if (retry != retries.end() && retry->update > updates)
        {
            continue;
        }
        std::uint32_t index = 0;
        if (free_records.empty())
        {
            index = make_record();
            free_records.reserve(records.size());
        }
        else
        {
            index = free_records.back();
            free_records.pop_back();
        }
        CellRecord& record = records[index];
        record_of_cell[candidate.cell] = index;
        record.cell = candidate.cell;
        record.priority = priority_of(candidate.key, candidate.critical, candidate.predicted_only);
        if (retry != retries.end())
        {
            // The failed manifest loaded again (a new request would give the cached failure back).
            record.manifest = std::move(retry->manifest);
            retries.erase(retry);
            record.retrying = description.manager->reload(record.manifest);
        }
        if (!record.retrying)
        {
            record.manifest = description.manager->request<WorldCellAsset>(world.cell(candidate.cell).manifest, RequestOptions{.priority = record.priority});
        }
        record.state = WorldCellState::REQUESTED;
        record.requested_at = now;
        record.key = candidate.key;
        record.wanted = true;
        record.keep = true;
        record.critical = candidate.critical;
        record.predicted_only = candidate.predicted_only;
        record.prefetched = candidate.predicted_only;
        statistics.prefetched += candidate.predicted_only ? 1U : 0U;
        ++statistics.requested;
        ++loading;
    }
}

void
WorldStreamer::State::activate_and_deactivate()
{
    // Activations nearest first, then deactivations farthest first, within one budget (none during a blocking fast travel);
    // each kind makes progress every update even when the budget is spent.
    PROFILE_SCOPE("World: activation");
    const bool blocking = travelling && description.blocking_fast_travel;
    const auto started = std::chrono::steady_clock::now();
    const ActivationBudget budget{blocking ? std::chrono::steady_clock::time_point::max() : started + description.activation_budget};
    const std::vector<CellActivator*>& activators = description.activators;
    order.clear();
    for (std::uint32_t index = 0; index < records.size(); ++index)
    {
        if (records[index].state == WorldCellState::LOADED && records[index].keep)
        {
            order.push_back(index);
        }
    }
    std::ranges::sort(order, [&](std::uint32_t first, std::uint32_t second) {
        return std::tuple{!records[first].critical, records[first].key, records[first].cell}
               < std::tuple{!records[second].critical, records[second].key, records[second].cell};
    });
    bool called = false;
    for (const std::uint32_t index : order)
    {
        if (called && budget.expired())
        {
            break;
        }
        CellRecord& record = records[index];
        const StreamedCell cell = streamed(record);
        while (record.activator < activators.size())
        {
            called = true;
            if (!activators[record.activator]->activate(cell, budget))
            {
                record.partial = true;
                break;
            }
            record.partial = false;
            ++record.activator;
            if (budget.expired())
            {
                break;
            }
        }
        if (record.activator == activators.size())
        {
            record.state = WorldCellState::ACTIVE;
            ++statistics.activated;
            to_active.record(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - record.requested_at));
            if (description.state != nullptr)
            {
                description.state->cell_activated(cell);
            }
        }
    }
    order.clear();
    for (std::uint32_t index = 0; index < records.size(); ++index)
    {
        if (records[index].state == WorldCellState::DEACTIVATING)
        {
            order.push_back(index);
        }
    }
    std::ranges::sort(order, [&](std::uint32_t first, std::uint32_t second) {
        return std::tuple{records[first].key, records[first].cell} > std::tuple{records[second].key, records[second].cell};
    });
    called = false;
    for (const std::uint32_t index : order)
    {
        if (called && budget.expired())
        {
            break;
        }
        CellRecord& record = records[index];
        const StreamedCell cell = streamed(record);
        while (record.activator > 0)
        {
            called = true;
            if (!activators[record.activator - 1]->deactivate(cell, budget))
            {
                break;
            }
            --record.activator;
            if (budget.expired())
            {
                break;
            }
        }
        if (record.activator == 0)
        {
            ++statistics.deactivated;
            if (record.reactivate)
            {
                // Wanted again while it went: activated again without loading anything.
                record.state = WorldCellState::LOADED;
                record.reactivate = false;
            }
            else
            {
                release(record);
            }
        }
    }
    statistics.activation_time = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started);
    if (!blocking)
    {
        statistics.maximum_activation_time = std::max(statistics.maximum_activation_time, statistics.activation_time);
    }
}

void
WorldStreamer::State::count_entries()
{
    // A source that moved into a cell (of an enabled layer) that is not ACTIVE: not counted for its first cell, nor while it
    // fast-travels.
    for (std::uint32_t index = 0; index < sources.size(); ++index)
    {
        SourceRecord& source = sources[index];
        const bool travelling_source = travelling && index == travel_source;
        if (!source.live || travelling_source)
        {
            continue;
        }
        const std::int64_t x = source.source.position.cell[0];
        const std::int64_t z = source.source.position.cell[2];
        if (source.placed && (x != source.cell_x || z != source.cell_z))
        {
            for (std::uint32_t layer = 0; layer < layer_enabled.size(); ++layer)
            {
                const std::optional<std::uint32_t> cell = layer_enabled[layer] != 0 ? find(layer, x, z) : std::nullopt;
                if (cell && record_of_cell[*cell] != NO_RECORD && records[record_of_cell[*cell]].state == WorldCellState::ACTIVE)
                {
                    continue;
                }
                if (cell)
                {
                    ++statistics.entered_not_ready;
                    break;
                }
            }
        }
        source.placed = true;
        source.cell_x = x;
        source.cell_z = z;
    }
}

void
WorldStreamer::State::count_cells()
{
    statistics.cells = {};
    std::uint32_t held = 0;
    for (const CellRecord& record : records)
    {
        if (record.state != WorldCellState::UNLOADED)
        {
            ++statistics.cells[std::to_underlying(record.state)];
            ++held;
        }
    }
    statistics.cells[std::to_underlying(WorldCellState::UNLOADED)] = world.cell_count() - held;
}

auto
WorldStreamer::State::within_unload_radius(std::uint32_t index) const noexcept -> bool
{
    const WorldCell cell = world.cell(index);
    for (const SourceRecord& source : sources)
    {
        if (!source.live)
        {
            continue;
        }
        const double left = static_cast<double>(cell.coordinates.x - source.source.position.cell[0]) * cell_size;
        const double near = static_cast<double>(cell.coordinates.z - source.source.position.cell[2]) * cell_size;
        const Square square{.minimum_x = left, .minimum_z = near, .maximum_x = left + cell_size, .maximum_z = near + cell_size};
        if (point_distance(static_cast<double>(source.source.position.offset[0]), static_cast<double>(source.source.position.offset[2]), square)
            <= radii(source.source).second)
        {
            return true;
        }
    }
    return false;
}

WorldStreamer::WorldStreamer(WorldStreamerDescription description)
    : m_state{std::make_unique<State>()}
{
    // Every problem at once.
    std::vector<std::string> problems;
    const WorldStreamerDescription& given = description;
    if (given.manager == nullptr)
    {
        problems.emplace_back("no manager");
    }
    else
    {
        if (!given.manager->is_registered<WorldCellAsset>())
        {
            problems.emplace_back("WorldCellAsset is not registered with the manager (register_type<WorldCellAsset>())");
        }
        if (!given.world.is_valid() || given.manager->state(given.world) != AssetState::READY)
        {
            problems.emplace_back("the world is not READY (request it and pump the manager until it is)");
        }
    }
    if (std::ranges::find(given.activators, nullptr) != given.activators.end())
    {
        problems.emplace_back("an activator is null");
    }
    if (!std::isfinite(given.load_radius) || given.load_radius <= 0.0F || !std::isfinite(given.unload_radius) || given.unload_radius < given.load_radius)
    {
        problems.push_back(std::format("radii load {} and unload {}: positive, finite, unload at least load", given.load_radius, given.unload_radius));
    }
    if (!std::isfinite(given.prediction_seconds) || given.prediction_seconds < 0.0F || !std::isfinite(given.fast_travel_radius)
        || given.fast_travel_radius < 0.0F)
    {
        problems.emplace_back("the prediction time and the fast-travel radius must be finite and not negative");
    }
    if (given.maximum_loading_cells == 0 || given.activation_budget <= std::chrono::nanoseconds{0})
    {
        problems.emplace_back("at least one loading cell and a positive activation budget");
    }
    if (!(given.minimum_radius_factor > 0.0F && given.minimum_radius_factor <= 1.0F))
    {
        problems.emplace_back("the minimum radius factor must be in (0, 1]");
    }
    State& state = *m_state;
    if (given.manager != nullptr && given.world.is_valid() && given.manager->state(given.world) == AssetState::READY)
    {
        // The world copied (a reload of the asset does not pull it from under the streamer).
        const WorldAsset& world = given.manager->get(given.world);
        state.world_bytes.assign(world.bytes.begin(), world.bytes.end());
        const std::expected<WorldView, AssetError> view = WorldView::parse(state.world_bytes);
        if (!view)
        {
            problems.emplace_back("the world cannot be read");
        }
        else
        {
            state.world = *view;
            state.layer_enabled.assign(view->layer_count(), given.layers.empty() ? 1 : 0);
            for (const std::string& layer : given.layers)
            {
                if (const std::optional<std::uint32_t> found = view->find_layer(layer))
                {
                    state.layer_enabled[*found] = 1;
                }
                else
                {
                    problems.push_back(std::format("the world has no layer '{}'", layer));
                }
            }
        }
    }
    if (!problems.empty())
    {
        throw AssetManagerError({.subsystem = AssetSubsystem::WORLD,
                                 .operation = "WorldStreamer::WorldStreamer",
                                 .problems = std::move(problems),
                                 .suggestion = "see WorldStreamerDescription"});
    }
    state.description = std::move(description);
    state.cell_size = static_cast<double>(state.world.cell_size());
    state.lookup.reserve(state.world.cell_count());
    for (std::uint32_t cell = 0; cell < state.world.cell_count(); ++cell)
    {
        const WorldCell record = state.world.cell(cell);
        state.lookup.push_back({record.layer, record.coordinates.x, record.coordinates.z, cell});
        state.maximum_cell_assets = std::max(state.maximum_cell_assets, record.assets);
    }
    std::ranges::sort(state.lookup);
    state.record_of_cell.assign(state.world.cell_count(), NO_RECORD);

    // The records of the cells it may hold at once, made now (their storage is reused cell after cell).
    std::uint32_t reserved = state.description.reserved_cells;
    if (reserved == 0)
    {
        const auto side = static_cast<std::uint32_t>(std::ceil(2.0 * static_cast<double>(state.description.unload_radius) / state.cell_size)) + 2;
        reserved = std::min(side * side, state.world.cell_count());
    }
    state.records.reserve(reserved);
    state.free_records.reserve(reserved);
    // The scratch lists of an update, at the most they hold with the cells reserved (one source): an update allocates only
    // when the records grow past them (more sources, larger radii).
    state.order.reserve(reserved);
    state.candidates.reserve(reserved);
    state.variants.reserve(state.maximum_cell_assets);
    state.guids.reserve(state.maximum_cell_assets);
    // A fast travel's minimal set: the cells of every layer within its radius of any destination.
    const auto travel_side = static_cast<std::uint32_t>(std::ceil(2.0 * static_cast<double>(state.description.fast_travel_radius) / state.cell_size)) + 2;
    state.minimal.reserve(std::min<std::size_t>(std::size_t{travel_side} * travel_side * state.layer_enabled.size(), state.world.cell_count()));
    for (std::uint32_t made = 0; made < reserved; ++made)
    {
        state.free_records.push_back(state.make_record());
    }
    std::ranges::reverse(state.free_records); // the first made taken first
    state.statistics.cells[std::to_underlying(WorldCellState::UNLOADED)] = state.world.cell_count();
}

WorldStreamer::~WorldStreamer() = default;

auto
WorldStreamer::add_source(const StreamingSource& source) -> StreamingSourceHandle
{
    State& state = *m_state;
    std::uint32_t index = 0;
    while (index < state.sources.size() && state.sources[index].live)
    {
        ++index;
    }
    if (index == state.sources.size())
    {
        state.sources.emplace_back();
    }
    SourceRecord& record = state.sources[index];
    record.source = source;
    record.source.position = normalized_position(source.position, state.world.cell_size());
    record.live = true;
    record.placed = false;
    return StreamingSourceHandle::create(handle_key(), index, record.generation);
}

void
WorldStreamer::update_source(StreamingSourceHandle handle,
                             const StreamingSource& source)
{
    SourceRecord& record = m_state->source(handle, "WorldStreamer::update_source");
    record.source = source;
    record.source.position = normalized_position(source.position, m_state->world.cell_size());
}

void
WorldStreamer::remove_source(StreamingSourceHandle handle)
{
    State& state = *m_state;
    SourceRecord& record = state.source(handle, "WorldStreamer::remove_source");
    record.live = false;
    record.generation = static_cast<std::uint8_t>(record.generation == 255 ? 1 : record.generation + 1);
    if (state.travelling && &record == &state.sources[state.travel_source])
    {
        state.travelling = false;
        state.minimal.clear();
    }
}

auto
WorldStreamer::set_layer_enabled(std::string_view layer,
                                 bool enabled) -> bool
{
    const std::optional<std::uint32_t> found = m_state->world.find_layer(layer);
    if (!found)
    {
        return false;
    }
    m_state->layer_enabled[*found] = enabled ? 1 : 0;
    return true;
}

void
WorldStreamer::fast_travel(StreamingSourceHandle handle,
                           const WorldPosition& destination)
{
    State& state = *m_state;
    SourceRecord& record = state.source(handle, "WorldStreamer::fast_travel");
    record.source.position = normalized_position(destination, state.world.cell_size());
    record.source.velocity = {};
    record.placed = false;
    state.travelling = true;
    state.travel_source = static_cast<std::uint32_t>(&record - state.sources.data());
    // The minimal set: the cells (of enabled layers) within the fast-travel radius of the destination.
    const double radius = static_cast<double>(state.description.fast_travel_radius);
    state.minimal.clear();
    state.for_each_cell_near(record.source, radius, 0.0, [&](std::uint32_t cell, const Square& square, double ax, double az, double, double) {
        if (point_distance(ax, az, square) <= radius)
        {
            state.minimal.push_back(cell);
        }
    });
}

auto
WorldStreamer::fast_travel_progress() const noexcept -> FastTravelProgress
{
    const State& state = *m_state;
    FastTravelProgress progress{.total = static_cast<std::uint32_t>(state.minimal.size()), .travelling = state.travelling};
    for (const std::uint32_t cell : state.minimal)
    {
        progress.active += cell_state(cell) == WorldCellState::ACTIVE ? 1U : 0U;
    }
    return progress;
}

void
WorldStreamer::update([[maybe_unused]] std::uint64_t frame)
{
    PROFILE_SCOPE("World: update");
    State& state = *m_state;
    AssetManager& manager = *state.description.manager;
    ++state.updates;
    const auto now = std::chrono::steady_clock::now();
    state.policy();

    // The records' states.
    std::uint32_t loading = 0;
    PROFILE_NAMED_SCOPE(records_scope, "World: cell states");
    for (CellRecord& record : state.records)
    {
        if (record.state == WorldCellState::UNLOADED)
        {
            continue;
        }
        const RequestPriority priority = state.priority_of(record.key, record.critical, record.predicted_only);
        switch (record.state)
        {
            case WorldCellState::REQUESTED:
            case WorldCellState::LOADING:
                if (!record.keep)
                {
                    // No longer wanted: dropped before it loaded (requests not started yet are cancelled).
                    ++state.statistics.cancelled;
                    state.release(record);
                    continue;
                }
                break;
            case WorldCellState::LOADED:
                if (!record.keep)
                {
                    if (record.activator == 0 && !record.partial)
                    {
                        state.release(record);
                        continue;
                    }
                    // Its activation under way: undone by the activators called so far (the one in the middle too).
                    record.activator += record.partial ? 1U : 0U;
                    record.partial = false;
                    record.state = WorldCellState::DEACTIVATING;
                }
                break;
            case WorldCellState::ACTIVE:
                if (!record.keep)
                {
                    // Leaving: its state saved, then deactivated a slice at a time.
                    if (state.description.state != nullptr)
                    {
                        state.description.state->cell_deactivating(state.streamed(record));
                    }
                    record.state = WorldCellState::DEACTIVATING;
                    record.activator = static_cast<std::uint32_t>(state.description.activators.size());
                }
                break;
            case WorldCellState::DEACTIVATING:
                if (record.keep && !record.reactivate)
                {
                    ++state.statistics.reversed;
                }
                record.reactivate = record.keep;
                break;
            case WorldCellState::UNLOADED:
                break;
        }
        if (record.state == WorldCellState::REQUESTED)
        {
            // A more urgent priority asks again (a duplicate request raises it).
            if (more_urgent(priority, record.priority))
            {
                record.manifest = manager.request<WorldCellAsset>(state.world.cell(record.cell).manifest, RequestOptions{.priority = priority});
                record.priority = priority;
            }
            const AssetState manifest = record.manifest.is_valid() ? manager.state(record.manifest) : AssetState::LOAD_FAILED;
            const bool reloading = manifest == AssetState::LOAD_FAILED && record.retrying && is_reloading(manager, record.manifest);
            if (manifest == AssetState::LOAD_FAILED && !reloading)
            {
                // Requested again after retry_updates, while a source still wants it.
                ++state.statistics.failed_manifests;
                state.retries.push_back(Retry{.cell = record.cell, .update = state.updates + state.description.retry_updates, .manifest = std::move(record.manifest)});
                state.release(record);
                continue;
            }
            if (manifest == AssetState::READY)
            {
                state.request_assets(record, priority);
            }
        }
        else if (record.state == WorldCellState::LOADING && more_urgent(priority, record.priority))
        {
            state.request_assets(record, priority);
        }
        if (record.state == WorldCellState::LOADING
            && std::ranges::all_of(std::span{record.bundles}.first(record.bundle_count), [&](const Bundle& bundle) { return manager.progress(bundle).complete(); }))
        {
            record.state = WorldCellState::LOADED;
            record.activator = 0;
            ++state.statistics.loaded;
            state.to_loaded.record(std::chrono::duration_cast<std::chrono::nanoseconds>(now - record.requested_at));
        }
        loading += record.state == WorldCellState::REQUESTED || record.state == WorldCellState::LOADING ? 1U : 0U;
    }
    records_scope.end();
    state.request_candidates(loading, now);
    state.activate_and_deactivate();
    state.count_entries();

    // The fast travel ends once its minimal set is ACTIVE; the memory guard relaxes after quiet updates.
    if (state.travelling)
    {
        const FastTravelProgress progress = fast_travel_progress();
        if (progress.active == progress.total)
        {
            state.travelling = false;
        }
    }
    if (state.factor < 1.0F && ++state.quiet >= state.description.relax_updates)
    {
        state.factor = std::min(1.0F, state.factor + WORLD_RADIUS_RELAX_STEP);
        state.quiet = 0;
    }
    state.count_cells();
    PROFILE_COUNTER("World: cells loading",
                    state.statistics.cells[std::to_underlying(WorldCellState::REQUESTED)] + state.statistics.cells[std::to_underlying(WorldCellState::LOADING)]);
    PROFILE_COUNTER("World: cells active", state.statistics.cells[std::to_underlying(WorldCellState::ACTIVE)]);
}

void
WorldStreamer::deactivate_all()
{
    State& state = *m_state;
    const ActivationBudget unlimited{std::chrono::steady_clock::time_point::max()};
    for (CellRecord& record : state.records)
    {
        if (record.state == WorldCellState::LOADED)
        {
            // An activation under way is undone by the activators called so far.
            record.activator += record.partial ? 1U : 0U;
            record.partial = false;
        }
        const bool touched = record.state == WorldCellState::ACTIVE || record.state == WorldCellState::DEACTIVATING
                             || (record.state == WorldCellState::LOADED && record.activator > 0);
        if (touched)
        {
            const StreamedCell cell = state.streamed(record);
            if (record.state == WorldCellState::ACTIVE)
            {
                if (state.description.state != nullptr)
                {
                    state.description.state->cell_deactivating(cell);
                }
                record.activator = static_cast<std::uint32_t>(state.description.activators.size());
            }
            while (record.activator > 0)
            {
                if (state.description.activators[record.activator - 1]->deactivate(cell, unlimited))
                {
                    --record.activator;
                }
            }
            ++state.statistics.deactivated;
        }
        if (record.state != WorldCellState::UNLOADED)
        {
            state.release(record);
        }
    }
    state.travelling = false;
    state.minimal.clear();
    state.count_cells();
}

auto
WorldStreamer::cell_state(std::uint32_t index) const noexcept -> WorldCellState
{
    if (index >= m_state->record_of_cell.size() || m_state->record_of_cell[index] == NO_RECORD)
    {
        return WorldCellState::UNLOADED;
    }
    return m_state->records[m_state->record_of_cell[index]].state;
}

auto
WorldStreamer::find_cell(std::uint32_t layer,
                         WorldCellCoordinates coordinates) const noexcept -> std::optional<std::uint32_t>
{
    return m_state->find(layer, coordinates.x, coordinates.z);
}

auto
WorldStreamer::streamed_cell(std::uint32_t index) const noexcept -> std::optional<StreamedCell>
{
    const WorldCellState state = cell_state(index);
    if (state != WorldCellState::LOADED && state != WorldCellState::ACTIVE && state != WorldCellState::DEACTIVATING)
    {
        return std::nullopt;
    }
    return m_state->streamed(m_state->records[m_state->record_of_cell[index]]);
}

auto
WorldStreamer::world() const noexcept -> const WorldView&
{
    return m_state->world;
}

auto
WorldStreamer::statistics() const noexcept -> WorldStreamerStatistics
{
    WorldStreamerStatistics result = m_state->statistics;
    result.radius_factor = m_state->factor;
    result.to_loaded = m_state->to_loaded.summary();
    result.to_active = m_state->to_active.summary();
    return result;
}

void
WorldStreamer::clear_latencies() noexcept
{
    m_state->to_loaded.clear();
    m_state->to_active.clear();
}

auto
WorldStreamer::residency_name() const noexcept -> std::string_view
{
    return "world streamer";
}

auto
WorldStreamer::usage([[maybe_unused]] MemoryTier tier) const noexcept -> std::uint64_t
{
    return 0;
}

auto
WorldStreamer::shrink([[maybe_unused]] MemoryTier tier,
                      [[maybe_unused]] std::uint64_t bytes,
                      ResidencyPressure pressure) noexcept -> std::uint64_t
{
    // The radii lowered, far cells first: what the cells beyond every source's new unload radius hold goes at the next update.
    State& state = *m_state;
    if (pressure == ResidencyPressure::NORMAL)
    {
        return 0;
    }
    state.factor = std::max(state.description.minimum_radius_factor,
                            state.factor * (pressure == ResidencyPressure::CRITICAL ? WORLD_RADIUS_SHRINK_CRITICAL : WORLD_RADIUS_SHRINK_HIGH));
    state.quiet = 0;
    std::uint64_t freed = 0;
    for (const CellRecord& record : state.records)
    {
        if ((record.state == WorldCellState::LOADED || record.state == WorldCellState::ACTIVE) && !state.within_unload_radius(record.cell))
        {
            for (const Bundle& bundle : std::span{record.bundles}.first(record.bundle_count))
            {
                freed += state.description.manager->progress(bundle).bytes_ready;
            }
        }
    }
    return freed;
}

} // namespace gfx::assets
