// World streaming (AM8.2): a WorldStreamer over a synthetic world in a MemoryAssetSource (cells of 32 m, each listing two
// numbers of its own and one shared by its 2 x 2 block) — sources walking at every speed never enter a cell before it is ACTIVE,
// nearest cells and those ahead first, activation sliced within its budget, cancel and reverse, fast travel's minimal set,
// data layers, the memory guard, the persistence hook, failed manifests reloaded, worlds far from the origin, several sources.
#include <gtest/gtest.h>

import std;
import gfx.assets;
import gfx.tests.assets_support;

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::guid;
using gfx::tests::number_bytes;
using gfx::tests::TestNumber;

constexpr float CELL_SIZE = 32.0F;
constexpr std::uint64_t WORLD_SERIES = 100;
constexpr std::uint64_t MANIFEST_SERIES = 200;
constexpr std::uint64_t OWN_SERIES = 300;
constexpr std::uint64_t SHARED_SERIES = 400;
constexpr double FRAME_SECONDS = 1.0 / 60.0;

/// A rectangle of cells in each data layer.
struct TestWorldDescription
{
    WorldCellCoordinates first{};
    std::uint32_t columns = 8;
    std::uint32_t rows = 8;
    std::vector<std::string> layers{"ground"};
};

/// What make_test_world() added.
struct TestWorld
{
    AssetGuid guid{};
    std::vector<AssetGuid> manifests{}; ///< By cell index (layer after layer, row after row).
};

/// Adds a world, its cells' manifests and their numbers to @p source.
auto
make_test_world(MemoryAssetSource& source,
                const TestWorldDescription& description) -> TestWorld
{
    TestWorld result{.guid = guid(0, WORLD_SERIES)};
    WorldDescription world{.cell_size = CELL_SIZE, .layers = description.layers};
    std::set<std::uint64_t> shared;
    std::uint64_t index = 0;
    for (std::uint32_t layer = 0; layer < description.layers.size(); ++layer)
    {
        for (std::uint32_t row = 0; row < description.rows; ++row)
        {
            for (std::uint32_t column = 0; column < description.columns; ++column, ++index)
            {
                const WorldCellCoordinates coordinates{.x = description.first.x + std::int64_t{column}, .z = description.first.z + std::int64_t{row}};
                const AssetGuid manifest = guid(index, MANIFEST_SERIES);
                const std::uint64_t block = (std::uint64_t{layer} * 1'000'000U) + (std::uint64_t{row / 2} * 1000U) + (column / 2U);
                const WorldBounds bounds{.minimum = {0.0F, 0.0F, 0.0F}, .maximum = {CELL_SIZE, 4.0F, CELL_SIZE}};
                const WorldCellDescription cell{
                    .coordinates = coordinates,
                    .layer = layer,
                    .cell_size = CELL_SIZE,
                    .bounds = bounds,
                    .assets = {{.guid = guid(index * 2, OWN_SERIES)},
                               {.guid = guid((index * 2) + 1, OWN_SERIES)},
                               {.guid = guid(block, SHARED_SERIES), .flags = WorldCellAssetFlag::SHARED}},
                    .instances = {{.asset = 0, .translation = {8.0F, 0.0F, 8.0F}},
                                  {.asset = 1, .translation = {24.0F, 0.0F, 24.0F}},
                                  {.asset = 2, .translation = {16.0F, 0.0F, 16.0F}}}};
                const std::expected<std::vector<std::byte>, AssetError> bytes = write_world_cell(cell);
                EXPECT_TRUE(bytes) << bytes.error().message;
                source.add<WorldCellAsset>({.guid = manifest}, *bytes);
                source.add<TestNumber>({.guid = guid(index * 2, OWN_SERIES)}, number_bytes(index * 2));
                source.add<TestNumber>({.guid = guid((index * 2) + 1, OWN_SERIES)}, number_bytes((index * 2) + 1));
                if (shared.insert(block).second)
                {
                    source.add<TestNumber>({.guid = guid(block, SHARED_SERIES)}, number_bytes(block));
                }
                world.cells.push_back(WorldCell{.coordinates = coordinates, .layer = layer, .manifest = manifest, .bounds = bounds, .assets = 3, .instances = 3});
                result.manifests.push_back(manifest);
            }
        }
    }
    const std::expected<std::vector<std::byte>, AssetError> bytes = write_world(world);
    EXPECT_TRUE(bytes) << bytes.error().message;
    source.add<WorldAsset>({.guid = result.guid}, *bytes);
    return result;
}

/// A manager with the world's types registered.
auto
start_manager(MemoryAssetSource& source,
              AssetManagerConfiguration configuration = {}) -> std::unique_ptr<AssetManager>
{
    auto manager = std::make_unique<AssetManager>(AssetManagerDescription{.configuration = configuration, .source = &source});
    manager->register_type<WorldAsset>();
    manager->register_type<WorldCellAsset>();
    manager->register_type<TestNumber>();
    return manager;
}

/// The world, READY.
auto
load_world(AssetManager& manager,
           AssetGuid world,
           std::uint64_t& frame) -> AssetReference<WorldAsset>
{
    // Waited for by time: an asynchronous source's reads take its latency.
    AssetReference<WorldAsset> reference = manager.request<WorldAsset>(world);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (manager.state(reference) != AssetState::READY && std::chrono::steady_clock::now() < deadline)
    {
        manager.pump(++frame);
        std::this_thread::yield();
    }
    EXPECT_EQ(manager.state(reference), AssetState::READY);
    return reference;
}

/// Spins for @p duration (MinGW's short sleeps return at once or take 15.6 ms).
void
spin(std::chrono::microseconds duration)
{
    if (duration.count() == 0)
    {
        return;
    }
    const auto end = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < end)
    {
    }
}

/// Activates cells in slices, checking what it is given; records what it holds and in which order cells came.
class RecordingActivator final : public CellActivator
{
public:
    explicit RecordingActivator(const AssetManager& manager,
                                std::vector<std::string>* log = nullptr)
        : m_manager{&manager}
        , m_log{log}
    {
    }

    auto activate(const StreamedCell& cell,
                  const ActivationBudget& budget) -> bool override
    {
        ++calls;
        check(cell);
        if (active.contains(cell.index))
        {
            problems.push_back(std::format("cell {} activated while active", cell.index));
        }
        if (budget.remaining() < std::chrono::nanoseconds{0})
        {
            problems.emplace_back("a negative remaining time");
        }
        spin(work);
        std::uint32_t& done = m_activating[cell.index];
        ++done;
        m_updates[cell.index].insert(update);
        if (done < activation_slices)
        {
            return false;
        }
        m_activating.erase(cell.index);
        if (m_updates[cell.index].size() > 1)
        {
            ++spread;
        }
        m_updates.erase(cell.index);
        active.insert(cell.index);
        order.push_back(cell.index);
        ++activations;
        if (m_log != nullptr)
        {
            m_log->push_back(std::format("A{}", cell.index));
        }
        return true;
    }

    auto deactivate(const StreamedCell& cell,
                    const ActivationBudget&) -> bool override
    {
        ++calls;
        check(cell);
        const bool partial = m_activating.contains(cell.index);
        if (!active.contains(cell.index) && !partial)
        {
            problems.push_back(std::format("cell {} deactivated while neither active nor activating", cell.index));
        }
        spin(work);
        if (partial)
        {
            // A cell dropped during its activation: undone at once.
            m_activating.erase(cell.index);
            m_updates.erase(cell.index);
            ++undone;
            return true;
        }
        std::uint32_t& done = m_deactivating[cell.index];
        if (++done < deactivation_slices)
        {
            return false;
        }
        m_deactivating.erase(cell.index);
        active.erase(cell.index);
        ++deactivations;
        if (m_log != nullptr)
        {
            m_log->push_back(std::format("D{}", cell.index));
        }
        return true;
    }

    std::uint32_t activation_slices = 1;
    std::uint32_t deactivation_slices = 1;
    std::chrono::microseconds work{0};
    std::uint64_t update = 0;        ///< The update the test runs (set before each).
    std::set<std::uint32_t> active{};
    std::vector<std::uint32_t> order{};
    std::vector<std::string> problems{};
    std::uint64_t calls = 0;
    std::uint64_t activations = 0;
    std::uint64_t deactivations = 0;
    std::uint64_t undone = 0;        ///< Activations undone before they ended.
    std::uint64_t spread = 0;        ///< Activations spread over several updates.

private:
    void check(const StreamedCell& cell)
    {
        if (cell.manifest == nullptr)
        {
            problems.push_back(std::format("cell {} without its manifest", cell.index));
            return;
        }
        if (cell.manifest->coordinates() != cell.coordinates || cell.manifest->layer() != cell.layer || cell.assets.size() != cell.manifest->asset_count())
        {
            problems.push_back(std::format("cell {}'s manifest does not match it", cell.index));
        }
        if (cell.corner.cell[0] != cell.coordinates.x || cell.corner.cell[2] != cell.coordinates.z)
        {
            problems.push_back(std::format("cell {}'s corner is elsewhere", cell.index));
        }
        for (const UntypedAssetReference& asset : cell.assets)
        {
            const AssetState state = m_manager->state(asset);
            if (state != AssetState::READY && state != AssetState::LOAD_FAILED)
            {
                problems.push_back(std::format("cell {} given with an asset {}", cell.index, state));
            }
        }
    }

    const AssetManager* m_manager = nullptr;
    std::vector<std::string>* m_log = nullptr;
    std::map<std::uint32_t, std::uint32_t> m_activating{};
    std::map<std::uint32_t, std::uint32_t> m_deactivating{};
    std::map<std::uint32_t, std::set<std::uint64_t>> m_updates{};
};

/// A source following straight lines at a constant speed.
class Walker
{
public:
    Walker(std::vector<std::array<double, 2>> points,
           double speed)
        : m_points{std::move(points)}
        , m_speed{speed}
        , m_position{m_points.front()}
    {
        aim();
    }

    /// Moves @p seconds along: false once at the end.
    auto step(double seconds) -> bool
    {
        double left = m_speed * seconds;
        while (left > 0.0 && m_next < m_points.size())
        {
            const double dx = m_points[m_next][0] - m_position[0];
            const double dz = m_points[m_next][1] - m_position[1];
            const double length = std::hypot(dx, dz);
            if (length <= left)
            {
                m_position = m_points[m_next++];
                left -= length;
                aim();
                continue;
            }
            m_position = {m_position[0] + (dx / length * left), m_position[1] + (dz / length * left)};
            left = 0.0;
        }
        return m_next < m_points.size();
    }

    [[nodiscard]] auto source() const -> StreamingSource
    {
        return StreamingSource{.position = world_position({m_position[0], 1.7, m_position[1]}, CELL_SIZE),
                               .velocity = {static_cast<float>(m_direction[0] * m_speed), 0.0F, static_cast<float>(m_direction[1] * m_speed)},
                               .view_direction = {static_cast<float>(m_direction[0]), 0.0F, static_cast<float>(m_direction[1])}};
    }

    [[nodiscard]] auto position() const -> std::array<double, 2>
    {
        return m_position;
    }

private:
    void aim()
    {
        if (m_next == 0)
        {
            m_next = 1;
        }
        if (m_next < m_points.size())
        {
            const double dx = m_points[m_next][0] - m_position[0];
            const double dz = m_points[m_next][1] - m_position[1];
            const double length = std::hypot(dx, dz);
            if (length > 0.0)
            {
                m_direction = {dx / length, dz / length};
            }
        }
    }

    std::vector<std::array<double, 2>> m_points{};
    double m_speed = 0.0;
    std::array<double, 2> m_position{};
    std::array<double, 2> m_direction{1.0, 0.0};
    std::size_t m_next = 0;
};

/// A source standing at (@p x, @p z) meters.
auto
standing_at(double x,
            double z) -> StreamingSource
{
    return StreamingSource{.position = world_position({x, 1.7, z}, CELL_SIZE)};
}

/// Meters from (@p x, @p z) to the square of @p cell.
auto
distance_to(const WorldCell& cell,
            double x,
            double z) -> double
{
    const double left = static_cast<double>(cell.coordinates.x) * CELL_SIZE;
    const double near = static_cast<double>(cell.coordinates.z) * CELL_SIZE;
    const double dx = std::max({left - x, 0.0, x - (left + CELL_SIZE)});
    const double dz = std::max({near - z, 0.0, z - (near + CELL_SIZE)});
    return std::hypot(dx, dz);
}

/// Cells in @p state.
auto
count(const WorldStreamer& streamer,
      WorldCellState state) -> std::uint32_t
{
    return streamer.statistics().cells[std::to_underlying(state)];
}

/// One frame: the manager pumped, then the streamer updated.
void
advance(AssetManager& manager,
        WorldStreamer& streamer,
        RecordingActivator& activator,
        std::uint64_t& frame)
{
    manager.pump(++frame);
    activator.update = frame;
    streamer.update(frame);
}

/// Frames until no cell is REQUESTED, LOADING, LOADED or DEACTIVATING (at most @p frames).
auto
settle(AssetManager& manager,
       WorldStreamer& streamer,
       RecordingActivator& activator,
       std::uint64_t& frame,
       std::uint32_t frames = 5000) -> bool
{
    for (std::uint32_t done = 0; done < frames; ++done)
    {
        advance(manager, streamer, activator, frame);
        const WorldStreamerStatistics statistics = streamer.statistics();
        if (statistics.cells[std::to_underlying(WorldCellState::REQUESTED)] + statistics.cells[std::to_underlying(WorldCellState::LOADING)]
                + statistics.cells[std::to_underlying(WorldCellState::LOADED)] + statistics.cells[std::to_underlying(WorldCellState::DEACTIVATING)]
            == 0)
        {
            return true;
        }
    }
    return false;
}

/// The cells of the world within @p radius meters of (@p x, @p z), in layer @p layer.
auto
cells_within(const WorldStreamer& streamer,
             double x,
             double z,
             double radius,
             std::uint32_t layer = 0) -> std::set<std::uint32_t>
{
    std::set<std::uint32_t> cells;
    for (std::uint32_t index = 0; index < streamer.world().cell_count(); ++index)
    {
        const WorldCell cell = streamer.world().cell(index);
        if (cell.layer == layer && distance_to(cell, x, z) <= radius)
        {
            cells.insert(index);
        }
    }
    return cells;
}

/// The ACTIVE cells.
auto
active_cells(const WorldStreamer& streamer) -> std::set<std::uint32_t>
{
    std::set<std::uint32_t> cells;
    for (std::uint32_t index = 0; index < streamer.world().cell_count(); ++index)
    {
        if (streamer.cell_state(index) == WorldCellState::ACTIVE)
        {
            cells.insert(index);
        }
    }
    return cells;
}

/// What a walk saw.
struct WalkReport
{
    std::uint32_t frames = 0;
    std::uint32_t most_loading = 0;
    std::vector<std::string> problems{};
};

/// Walks @p walker through the world one frame at a time, checking the streamer after every update: at most the loading limit
/// REQUESTED or LOADING, every ACTIVE cell held by the activator and within the unload radius plus the prediction's reach.
auto
walk(AssetManager& manager,
     WorldStreamer& streamer,
     RecordingActivator& activator,
     StreamingSourceHandle source,
     Walker& walker,
     const WorldStreamerDescription& description,
     double speed,
     std::uint64_t& frame,
     std::chrono::microseconds frame_time = std::chrono::microseconds{0}) -> WalkReport
{
    WalkReport report;
    const double reach = static_cast<double>(description.unload_radius) + (speed * static_cast<double>(description.prediction_seconds)) + 1.0e-3;
    auto next = std::chrono::steady_clock::now();
    bool moving = true;
    while (moving)
    {
        moving = walker.step(FRAME_SECONDS);
        streamer.update_source(source, walker.source());
        advance(manager, streamer, activator, frame);
        ++report.frames;
        const WorldStreamerStatistics statistics = streamer.statistics();
        const std::uint32_t loading = statistics.cells[std::to_underlying(WorldCellState::REQUESTED)] + statistics.cells[std::to_underlying(WorldCellState::LOADING)];
        report.most_loading = std::max(report.most_loading, loading);
        const auto [x, z] = walker.position();
        for (std::uint32_t index = 0; index < streamer.world().cell_count(); ++index)
        {
            if (streamer.cell_state(index) != WorldCellState::ACTIVE)
            {
                continue;
            }
            if (!activator.active.contains(index))
            {
                report.problems.push_back(std::format("frame {}: cell {} ACTIVE but not activated", frame, index));
            }
            if (distance_to(streamer.world().cell(index), x, z) > reach)
            {
                report.problems.push_back(std::format("frame {}: cell {} ACTIVE {} m away", frame, index, distance_to(streamer.world().cell(index), x, z)));
            }
        }
        if (frame_time.count() > 0)
        {
            next += frame_time;
            while (std::chrono::steady_clock::now() < next)
            {
                std::this_thread::yield();
            }
        }
    }
    return report;
}

TEST(WorldStreamerTest, SourcesWalkingAtEverySpeedNeverEnterACellBeforeItIsActive)
{
    // A 24 x 24 world of 32 m cells; a source walks two sides of a square at 3, 12, 48 and 150 m/s, 60 frames a second.
    for (const double speed : {3.0, 12.0, 48.0, 150.0})
    {
        SCOPED_TRACE(std::format("{} m/s", speed));
        MemoryAssetSource source;
        const TestWorld test_world = make_test_world(source, {.columns = 24, .rows = 24});
        std::unique_ptr<AssetManager> manager = start_manager(source);
        std::uint64_t frame = 0;
        RecordingActivator activator{*manager};
        const WorldStreamerDescription description{.manager = manager.get(),
                                                   .world = load_world(*manager, test_world.guid, frame),
                                                   .activators = {&activator},
                                                   .load_radius = 96.0F,
                                                   .unload_radius = 128.0F};
        WorldStreamer streamer{description};
        Walker walker{{{48.0, 48.0}, {720.0, 48.0}, {720.0, 560.0}}, speed};
        const StreamingSourceHandle handle = streamer.add_source(walker.source());
        const WalkReport report = walk(*manager, streamer, activator, handle, walker, description, speed, frame);

        const WorldStreamerStatistics statistics = streamer.statistics();
        EXPECT_EQ(statistics.entered_not_ready, 0U);
        EXPECT_TRUE(report.problems.empty()) << report.problems.front();
        EXPECT_TRUE(activator.problems.empty()) << activator.problems.front();
        EXPECT_LE(report.most_loading, description.maximum_loading_cells);
        EXPECT_GT(statistics.activated, 60U);
        EXPECT_GT(statistics.deactivated, 30U) << "the cells left behind";
        EXPECT_EQ(statistics.activated, activator.activations);
        EXPECT_EQ(statistics.deactivated, activator.deactivations);
        EXPECT_EQ(statistics.to_active.count, statistics.activated);
        EXPECT_EQ(statistics.reversed, 0U);
        const auto [x, z] = walker.position();
        const std::optional<std::uint32_t> here = streamer.find_cell(0, {.x = static_cast<std::int64_t>(x / CELL_SIZE), .z = static_cast<std::int64_t>(z / CELL_SIZE)});
        ASSERT_TRUE(here);
        EXPECT_EQ(streamer.cell_state(*here), WorldCellState::ACTIVE);
        if (speed > 100.0)
        {
            // Fast enough to reach cells by prediction alone before they are within the load radius.
            EXPECT_GT(statistics.prefetched, 0U);
            EXPECT_GT(statistics.prefetch_hits, 0U);
            EXPECT_LE(statistics.prefetch_hits, statistics.prefetched);
        }

        // Everything released, the activators told.
        streamer.deactivate_all();
        EXPECT_TRUE(activator.active.empty());
        EXPECT_EQ(count(streamer, WorldCellState::UNLOADED), streamer.world().cell_count());
        EXPECT_TRUE(activator.problems.empty()) << activator.problems.front();
    }
}

TEST(WorldStreamerTest, AsynchronousReadsKeepUpWithASourceMovingInRealTime)
{
    // Reads taking 300 µs on the manager's IO thread; frames of 4 ms of wall time.
    MemoryAssetSource source;
    const TestWorld test_world = make_test_world(source, {.columns = 12, .rows = 12});
    source.set_asynchronous(true, std::chrono::microseconds{300});
    std::unique_ptr<AssetManager> manager = start_manager(source);
    std::uint64_t frame = 0;
    RecordingActivator activator{*manager};
    const WorldStreamerDescription description{.manager = manager.get(),
                                               .world = load_world(*manager, test_world.guid, frame),
                                               .activators = {&activator},
                                               .load_radius = 96.0F,
                                               .unload_radius = 128.0F};
    WorldStreamer streamer{description};
    Walker walker{{{48.0, 48.0}, {120.0, 120.0}}, 12.0};
    const StreamingSourceHandle handle = streamer.add_source(walker.source());
    const WalkReport report = walk(*manager, streamer, activator, handle, walker, description, 12.0, frame, std::chrono::microseconds{4000});
    EXPECT_GT(report.frames, 300U);
    EXPECT_EQ(streamer.statistics().entered_not_ready, 0U);
    EXPECT_TRUE(report.problems.empty()) << report.problems.front();
    EXPECT_TRUE(activator.problems.empty()) << activator.problems.front();
    // Standing at the end: every cell within the load radius, and those the walk loaded still within the unload radius
    // (hysteresis).
    streamer.update_source(handle, standing_at(120.0, 120.0));
    ASSERT_TRUE(settle(*manager, streamer, activator, frame));
    const std::set<std::uint32_t> active = active_cells(streamer);
    EXPECT_TRUE(std::ranges::includes(active, cells_within(streamer, 120.0, 120.0, 96.0)));
    EXPECT_TRUE(std::ranges::includes(cells_within(streamer, 120.0, 120.0, 128.0), active));
    EXPECT_GT(active.size(), cells_within(streamer, 120.0, 120.0, 96.0).size()) << "the start's corner cells stay";
    streamer.deactivate_all();
}

TEST(WorldStreamerTest, CellsLoadNearestFirstAndThoseAheadBeforeThoseBehind)
{
    // One cell loading at a time: cells come in the order of their keys — distance, and half a cell more behind the view.
    MemoryAssetSource source;
    const TestWorld test_world = make_test_world(source, {.columns = 10, .rows = 10});
    std::unique_ptr<AssetManager> manager = start_manager(source);
    std::uint64_t frame = 0;
    RecordingActivator activator{*manager};
    WorldStreamer streamer{{.manager = manager.get(),
                            .world = load_world(*manager, test_world.guid, frame),
                            .activators = {&activator},
                            .load_radius = 80.0F,
                            .unload_radius = 100.0F,
                            .maximum_loading_cells = 1}};
    StreamingSource standing = standing_at(150.0, 150.0);
    standing.view_direction = {1.0F, 0.0F, 0.0F};
    std::ignore = streamer.add_source(standing);
    ASSERT_TRUE(settle(*manager, streamer, activator, frame));
    const std::set<std::uint32_t> wanted = cells_within(streamer, 150.0, 150.0, 80.0);
    ASSERT_EQ(std::set<std::uint32_t>(activator.order.begin(), activator.order.end()), wanted);
    ASSERT_EQ(activator.order.size(), wanted.size());
    const auto key = [&](std::uint32_t index) {
        const WorldCell cell = streamer.world().cell(index);
        const double distance = distance_to(cell, 150.0, 150.0);
        const double center = (static_cast<double>(cell.coordinates.x) + 0.5) * CELL_SIZE;
        return distance + (distance > 0.0 && center < 150.0 ? 0.5 * CELL_SIZE : 0.0);
    };
    EXPECT_EQ(streamer.world().cell(activator.order.front()).coordinates, (WorldCellCoordinates{.x = 4, .z = 4})) << "its own cell first";
    for (std::size_t index = 1; index < activator.order.size(); ++index)
    {
        EXPECT_LE(key(activator.order[index - 1]), key(activator.order[index]) + 1.0e-3) << index;
    }
    streamer.deactivate_all();
}

TEST(WorldStreamerTest, ActivationIsSlicedWithinItsBudgetAndProgressesEveryUpdate)
{
    MemoryAssetSource source;
    const TestWorld test_world = make_test_world(source, {.columns = 6, .rows = 6});
    std::unique_ptr<AssetManager> manager = start_manager(source);
    std::uint64_t frame = 0;
    const AssetReference<WorldAsset> world = load_world(*manager, test_world.guid, frame);

    // Ten units of 200 µs a cell, 1 ms an update: at most 4 units an update (after the fourth, a fifth as long as the longest
    // so far would end at the deadline: the budget counts as expired), every cell over several updates; the latencies start
    // again when cleared.
    {
        RecordingActivator activator{*manager};
        activator.activation_slices = 10;
        activator.work = std::chrono::microseconds{200};
        WorldStreamer streamer{{.manager = manager.get(),
                                .world = world,
                                .activators = {&activator},
                                .load_radius = 64.0F,
                                .unload_radius = 80.0F,
                                .activation_budget = std::chrono::milliseconds{1}}};
        std::ignore = streamer.add_source(standing_at(96.0, 96.0));
        std::uint64_t most_calls = 0;
        bool stalled = false;
        for (std::uint32_t update = 0; update < 2000 && (update < 3 || count(streamer, WorldCellState::ACTIVE) < cells_within(streamer, 96.0, 96.0, 64.0).size()); ++update)
        {
            const bool waiting = count(streamer, WorldCellState::LOADED) > 0;
            activator.calls = 0;
            advance(*manager, streamer, activator, frame);
            most_calls = std::max(most_calls, activator.calls);
            stalled = stalled || (waiting && activator.calls == 0);
        }
        EXPECT_EQ(active_cells(streamer), cells_within(streamer, 96.0, 96.0, 64.0));
        EXPECT_LE(most_calls, 4U) << "a unit started that would cross the deadline";
        EXPECT_FALSE(stalled) << "an update with LOADED cells and no activation";
        EXPECT_EQ(activator.spread, activator.activations) << "a cell activated within one update";
        EXPECT_GE(streamer.statistics().maximum_activation_time, std::chrono::microseconds{200});
        EXPECT_TRUE(activator.problems.empty()) << activator.problems.front();
        EXPECT_GT(streamer.statistics().to_loaded.count, 0U);
        EXPECT_GT(streamer.statistics().to_active.count, 0U);
        streamer.clear_latencies();
        EXPECT_EQ(streamer.statistics().to_loaded.count, 0U);
        EXPECT_EQ(streamer.statistics().to_active.count, 0U);
        streamer.deactivate_all();
    }

    // A budget of 1 ns: still one call an update (never stuck), never more.
    {
        RecordingActivator activator{*manager};
        activator.activation_slices = 3;
        WorldStreamer streamer{{.manager = manager.get(),
                                .world = world,
                                .activators = {&activator},
                                .load_radius = 64.0F,
                                .unload_radius = 80.0F,
                                .activation_budget = std::chrono::nanoseconds{1}}};
        std::ignore = streamer.add_source(standing_at(96.0, 96.0));
        const std::size_t wanted = cells_within(streamer, 96.0, 96.0, 64.0).size();
        std::uint32_t updates = 0;
        for (; updates < 2000 && count(streamer, WorldCellState::ACTIVE) < wanted; ++updates)
        {
            const bool waiting = count(streamer, WorldCellState::LOADED) > 0;
            activator.calls = 0;
            advance(*manager, streamer, activator, frame);
            // One call when a cell waited (a cell becoming LOADED in this update may take it otherwise).
            EXPECT_LE(activator.calls, 1U) << "update " << updates;
            EXPECT_TRUE(!waiting || activator.calls == 1) << "update " << updates;
        }
        EXPECT_EQ(activator.activations, wanted);
        EXPECT_GE(updates, wanted * 3);
        streamer.deactivate_all();
    }
}

TEST(WorldStreamerTest, CellsNoLongerWantedAreCancelledBeforeTheyLoad)
{
    // One load started a pump: cells pile up REQUESTED and LOADING; the source leaves the world and they are dropped, their
    // queued loads cancelled before they started.
    MemoryAssetSource source;
    const TestWorld test_world = make_test_world(source, {.columns = 12, .rows = 12});
    std::unique_ptr<AssetManager> manager = start_manager(source, {.dispatches_per_frame = 1});
    std::uint64_t frame = 0;
    RecordingActivator activator{*manager};
    WorldStreamer streamer{{.manager = manager.get(),
                            .world = load_world(*manager, test_world.guid, frame),
                            .activators = {&activator},
                            .load_radius = 96.0F,
                            .unload_radius = 128.0F}};
    const StreamingSourceHandle handle = streamer.add_source(standing_at(48.0, 48.0));
    for (std::uint32_t update = 0; update < 6; ++update)
    {
        advance(*manager, streamer, activator, frame);
    }
    const std::uint32_t pending = count(streamer, WorldCellState::REQUESTED) + count(streamer, WorldCellState::LOADING);
    EXPECT_GT(pending, 8U);
    streamer.update_source(handle, standing_at(-5000.0, -5000.0));
    advance(*manager, streamer, activator, frame);
    EXPECT_EQ(count(streamer, WorldCellState::REQUESTED) + count(streamer, WorldCellState::LOADING), 0U);
    EXPECT_GE(streamer.statistics().cancelled, pending);
    manager->pump(++frame);
    EXPECT_GT(manager->statistics().cancelled, 0U);

    // Elsewhere, the cells around the source come in. Moved there without a fast travel: entering a cell not loaded is counted
    // (outside the world it was in no cell).
    EXPECT_EQ(streamer.statistics().entered_not_ready, 0U);
    streamer.update_source(handle, standing_at(300.0, 300.0));
    ASSERT_TRUE(settle(*manager, streamer, activator, frame));
    EXPECT_EQ(streamer.statistics().entered_not_ready, 1U);
    EXPECT_EQ(active_cells(streamer), cells_within(streamer, 300.0, 300.0, 96.0));
    EXPECT_TRUE(activator.problems.empty()) << activator.problems.front();
    streamer.deactivate_all();
}

TEST(WorldStreamerTest, DeactivatingCellsWantedAgainComeBackWithoutLoading)
{
    MemoryAssetSource source;
    const TestWorld test_world = make_test_world(source, {.columns = 8, .rows = 8});
    std::unique_ptr<AssetManager> manager = start_manager(source);
    std::uint64_t frame = 0;
    RecordingActivator activator{*manager};
    activator.deactivation_slices = 4;
    WorldStreamer streamer{{.manager = manager.get(),
                            .world = load_world(*manager, test_world.guid, frame),
                            .activators = {&activator},
                            .load_radius = 64.0F,
                            .unload_radius = 80.0F,
                            .activation_budget = std::chrono::nanoseconds{1}}};
    const StreamingSourceHandle handle = streamer.add_source(standing_at(128.0, 128.0));
    ASSERT_TRUE(settle(*manager, streamer, activator, frame));
    const std::set<std::uint32_t> before = activator.active;
    ASSERT_EQ(before, cells_within(streamer, 128.0, 128.0, 64.0));
    const std::uint64_t started = manager->statistics().started;

    // Away for three updates (one deactivation call an update, four a cell: none finishes), then back.
    streamer.update_source(handle, standing_at(-5000.0, -5000.0));
    for (std::uint32_t update = 0; update < 3; ++update)
    {
        advance(*manager, streamer, activator, frame);
    }
    EXPECT_EQ(count(streamer, WorldCellState::DEACTIVATING), before.size());
    streamer.update_source(handle, standing_at(128.0, 128.0));
    ASSERT_TRUE(settle(*manager, streamer, activator, frame));
    const WorldStreamerStatistics statistics = streamer.statistics();
    EXPECT_EQ(statistics.reversed, before.size());
    EXPECT_EQ(activator.active, before);
    EXPECT_EQ(activator.deactivations, before.size()) << "each finished its deactivation once";
    EXPECT_EQ(activator.activations, 2 * before.size());
    EXPECT_EQ(manager->statistics().started, started) << "nothing loaded again";
    EXPECT_TRUE(activator.problems.empty()) << activator.problems.front();
    streamer.deactivate_all();
}

TEST(WorldStreamerTest, CellsDroppedDuringTheirActivationAreUndone)
{
    // Activations of five slices, one call an update: the source leaves while cells are half activated — each activator
    // called is told to deactivate, and nothing is left activating.
    MemoryAssetSource source;
    const TestWorld test_world = make_test_world(source, {.columns = 6, .rows = 6});
    std::unique_ptr<AssetManager> manager = start_manager(source);
    std::uint64_t frame = 0;
    RecordingActivator first{*manager};
    RecordingActivator second{*manager};
    second.activation_slices = 5;
    WorldStreamer streamer{{.manager = manager.get(),
                            .world = load_world(*manager, test_world.guid, frame),
                            .activators = {&first, &second},
                            .load_radius = 64.0F,
                            .unload_radius = 80.0F,
                            .activation_budget = std::chrono::nanoseconds{1}}};
    const StreamingSourceHandle handle = streamer.add_source(standing_at(96.0, 96.0));
    for (std::uint32_t update = 0; update < 6; ++update)
    {
        advance(*manager, streamer, first, frame);
    }
    EXPECT_GT(first.activations, 0U);
    EXPECT_EQ(second.activations, 0U);
    streamer.update_source(handle, standing_at(-5000.0, -5000.0));
    ASSERT_TRUE(settle(*manager, streamer, first, frame));
    EXPECT_TRUE(first.active.empty());
    EXPECT_EQ(first.deactivations, first.activations);
    EXPECT_GT(second.undone, 0U);
    EXPECT_EQ(count(streamer, WorldCellState::UNLOADED), streamer.world().cell_count());
    EXPECT_TRUE(first.problems.empty()) << first.problems.front();
    EXPECT_TRUE(second.problems.empty()) << second.problems.front();

    // deactivate_all() undoes them too.
    streamer.update_source(handle, standing_at(96.0, 96.0));
    for (std::uint32_t update = 0; update < 4; ++update)
    {
        advance(*manager, streamer, first, frame);
    }
    const std::uint64_t undone = second.undone;
    streamer.deactivate_all();
    EXPECT_GT(second.undone, undone);
    EXPECT_TRUE(first.active.empty());
    EXPECT_TRUE(first.problems.empty()) << first.problems.front();
    EXPECT_TRUE(second.problems.empty()) << second.problems.front();
}

TEST(WorldStreamerTest, FastTravelActivatesTheDestinationsMinimalSetFirst)
{
    MemoryAssetSource source;
    const TestWorld test_world = make_test_world(source, {.columns = 20, .rows = 20});
    std::unique_ptr<AssetManager> manager = start_manager(source);
    std::uint64_t frame = 0;
    RecordingActivator activator{*manager};
    const WorldStreamerDescription description{.manager = manager.get(),
                                               .world = load_world(*manager, test_world.guid, frame),
                                               .activators = {&activator},
                                               .load_radius = 96.0F,
                                               .unload_radius = 128.0F,
                                               .fast_travel_radius = 40.0F};
    WorldStreamer streamer{description};
    const StreamingSourceHandle handle = streamer.add_source(standing_at(48.0, 48.0));
    ASSERT_TRUE(settle(*manager, streamer, activator, frame));
    EXPECT_FALSE(streamer.fast_travel_progress().travelling);

    // To (560, 560): the 3 x 3 cells within 40 m of it are the minimal set, activated before any other cell there.
    streamer.fast_travel(handle, world_position({560.0, 1.7, 560.0}, CELL_SIZE));
    const FastTravelProgress started = streamer.fast_travel_progress();
    EXPECT_TRUE(started.travelling);
    EXPECT_EQ(started.total, 9U);
    EXPECT_EQ(started.active, 0U);
    const std::size_t first = activator.order.size();
    std::uint32_t updates = 0;
    while (streamer.fast_travel_progress().travelling && updates < 100)
    {
        advance(*manager, streamer, activator, frame);
        ++updates;
    }
    EXPECT_FALSE(streamer.fast_travel_progress().travelling);
    EXPECT_LE(updates, 4U) << "the minimal set loads first and activates without a budget";
    ASSERT_GE(activator.order.size(), first + 9);
    const std::set<std::uint32_t> minimal(activator.order.begin() + static_cast<std::ptrdiff_t>(first), activator.order.begin() + static_cast<std::ptrdiff_t>(first + 9));
    EXPECT_EQ(minimal, cells_within(streamer, 560.0, 560.0, 40.0));

    // Then the rest; the old place released; walking on enters nothing before it is ACTIVE.
    ASSERT_TRUE(settle(*manager, streamer, activator, frame));
    EXPECT_EQ(active_cells(streamer), cells_within(streamer, 560.0, 560.0, 96.0));
    Walker walker{{{560.0, 560.0}, {560.0, 400.0}}, 20.0};
    const WalkReport report = walk(*manager, streamer, activator, handle, walker, description, 20.0, frame);
    EXPECT_EQ(streamer.statistics().entered_not_ready, 0U);
    EXPECT_TRUE(report.problems.empty()) << report.problems.front();
    EXPECT_TRUE(activator.problems.empty()) << activator.problems.front();
    streamer.deactivate_all();
}

TEST(WorldStreamerTest, DataLayersStreamOnlyWhileEnabled)
{
    MemoryAssetSource source;
    const TestWorld test_world = make_test_world(source, {.columns = 6, .rows = 6, .layers = {"ground", "props"}});
    std::unique_ptr<AssetManager> manager = start_manager(source);
    std::uint64_t frame = 0;
    RecordingActivator activator{*manager};
    WorldStreamer streamer{{.manager = manager.get(),
                            .world = load_world(*manager, test_world.guid, frame),
                            .activators = {&activator},
                            .layers = {"ground"},
                            .load_radius = 64.0F,
                            .unload_radius = 80.0F}};
    std::ignore = streamer.add_source(standing_at(96.0, 96.0));
    ASSERT_TRUE(settle(*manager, streamer, activator, frame));
    const std::set<std::uint32_t> ground = cells_within(streamer, 96.0, 96.0, 64.0, 0);
    const std::set<std::uint32_t> props = cells_within(streamer, 96.0, 96.0, 64.0, 1);
    EXPECT_EQ(active_cells(streamer), ground);

    EXPECT_TRUE(streamer.set_layer_enabled("props", true));
    ASSERT_TRUE(settle(*manager, streamer, activator, frame));
    std::set<std::uint32_t> both = ground;
    both.insert(props.begin(), props.end());
    EXPECT_EQ(active_cells(streamer), both);

    EXPECT_TRUE(streamer.set_layer_enabled("ground", false));
    ASSERT_TRUE(settle(*manager, streamer, activator, frame));
    EXPECT_EQ(active_cells(streamer), props);
    EXPECT_FALSE(streamer.set_layer_enabled("roads", true));
    EXPECT_TRUE(activator.problems.empty()) << activator.problems.front();
    streamer.deactivate_all();
}

TEST(WorldStreamerTest, TheMemoryGuardShrinksTheRadiiFarCellsFirstAndRelaxes)
{
    MemoryAssetSource source;
    const TestWorld test_world = make_test_world(source, {.columns = 12, .rows = 12});
    std::unique_ptr<AssetManager> manager = start_manager(source);
    std::uint64_t frame = 0;
    RecordingActivator activator{*manager};
    WorldStreamer streamer{{.manager = manager.get(),
                            .world = load_world(*manager, test_world.guid, frame),
                            .activators = {&activator},
                            .load_radius = 96.0F,
                            .unload_radius = 128.0F,
                            .relax_updates = 10}};
    std::ignore = streamer.add_source(standing_at(192.0, 192.0));
    ASSERT_TRUE(settle(*manager, streamer, activator, frame));
    const std::set<std::uint32_t> full = active_cells(streamer);
    EXPECT_EQ(full, cells_within(streamer, 192.0, 192.0, 96.0));
    EXPECT_EQ(streamer.usage(MemoryTier::CPU), 0U) << "the manager accounts the cells' assets";

    // Normal pressure: nothing. Critical: the radii × 0.7 — what the cells beyond 89.6 m hold is given back at the next update.
    EXPECT_EQ(streamer.shrink(MemoryTier::CPU, 1U << 20U, ResidencyPressure::NORMAL), 0U);
    const std::uint64_t freed = streamer.shrink(MemoryTier::CPU, 1U << 20U, ResidencyPressure::CRITICAL);
    EXPECT_GT(freed, 0U);
    EXPECT_FLOAT_EQ(streamer.statistics().radius_factor, 0.7F);
    for (std::uint32_t update = 0; update < 5; ++update)
    {
        advance(*manager, streamer, activator, frame);
    }
    const std::set<std::uint32_t> kept = active_cells(streamer);
    EXPECT_LT(kept.size(), full.size());
    for (const std::uint32_t cell : kept)
    {
        EXPECT_LE(distance_to(streamer.world().cell(cell), 192.0, 192.0), 89.6 + 1.0e-3);
    }
    EXPECT_TRUE(std::ranges::includes(kept, cells_within(streamer, 192.0, 192.0, 60.0))) << "near cells stay";

    // Never below the minimum factor; quiet updates bring every cell back.
    for (std::uint32_t shrink = 0; shrink < 5; ++shrink)
    {
        std::ignore = streamer.shrink(MemoryTier::CPU, 1U << 20U, ResidencyPressure::HIGH);
    }
    EXPECT_FLOAT_EQ(streamer.statistics().radius_factor, WORLD_MINIMUM_RADIUS_FACTOR);
    for (std::uint32_t update = 0; update < 80; ++update)
    {
        advance(*manager, streamer, activator, frame);
    }
    EXPECT_FLOAT_EQ(streamer.statistics().radius_factor, 1.0F);
    ASSERT_TRUE(settle(*manager, streamer, activator, frame));
    EXPECT_EQ(active_cells(streamer), full);
    EXPECT_TRUE(activator.problems.empty()) << activator.problems.front();
    streamer.deactivate_all();
}

/// Logs what it hears.
class LoggingStateProvider final : public WorldStateProvider
{
public:
    explicit LoggingStateProvider(std::vector<std::string>& log)
        : m_log{&log}
    {
    }

    void cell_activated(const StreamedCell& cell) override
    {
        m_log->push_back(std::format("R{}", cell.index));
    }

    void cell_deactivating(const StreamedCell& cell) override
    {
        m_log->push_back(std::format("S{}", cell.index));
    }

private:
    std::vector<std::string>* m_log = nullptr;
};

TEST(WorldStreamerTest, TheStateProviderHearsOfActivationsAfterAndDeactivationsBefore)
{
    // Per cell, the log repeats: activated (A), restore (R), save (S), deactivated (D).
    MemoryAssetSource source;
    const TestWorld test_world = make_test_world(source, {.columns = 16, .rows = 16});
    std::unique_ptr<AssetManager> manager = start_manager(source);
    std::uint64_t frame = 0;
    std::vector<std::string> log;
    RecordingActivator activator{*manager, &log};
    LoggingStateProvider provider{log};
    const WorldStreamerDescription description{.manager = manager.get(),
                                               .world = load_world(*manager, test_world.guid, frame),
                                               .activators = {&activator},
                                               .state = &provider,
                                               .load_radius = 64.0F,
                                               .unload_radius = 80.0F};
    WorldStreamer streamer{description};
    Walker walker{{{48.0, 48.0}, {460.0, 48.0}, {460.0, 300.0}}, 20.0};
    const StreamingSourceHandle handle = streamer.add_source(walker.source());
    const WalkReport report = walk(*manager, streamer, activator, handle, walker, description, 20.0, frame);
    EXPECT_TRUE(report.problems.empty()) << report.problems.front();
    streamer.deactivate_all();

    std::map<std::uint32_t, std::string> sequences;
    for (const std::string& entry : log)
    {
        sequences[static_cast<std::uint32_t>(std::stoul(entry.substr(1)))] += entry[0];
    }
    EXPECT_GT(sequences.size(), 30U);
    for (const auto& [cell, sequence] : sequences)
    {
        EXPECT_EQ(sequence.size() % 4, 0U) << cell << ": " << sequence;
        for (std::size_t at = 0; at < sequence.size(); ++at)
        {
            EXPECT_EQ(sequence[at], "ARSD"[at % 4]) << cell << ": " << sequence;
        }
    }
    EXPECT_TRUE(activator.problems.empty()) << activator.problems.front();
}

TEST(WorldStreamerTest, ManifestsThatFailAreReloadedWhileTheCellIsWanted)
{
    // The source's own cell's manifest fails once: the cell is requested again after retry_updates (its cached failure
    // reloaded), and becomes ACTIVE.
    MemoryAssetSource source;
    const TestWorld test_world = make_test_world(source, {.columns = 6, .rows = 6});
    const std::uint32_t here = (3 * 6) + 3;
    source.fail_reads({.guid = test_world.manifests[here]}, 1);
    std::unique_ptr<AssetManager> manager = start_manager(source);
    std::uint64_t frame = 0;
    RecordingActivator activator{*manager};
    WorldStreamer streamer{{.manager = manager.get(),
                            .world = load_world(*manager, test_world.guid, frame),
                            .activators = {&activator},
                            .load_radius = 40.0F,
                            .unload_radius = 60.0F,
                            .retry_updates = 5}};
    std::ignore = streamer.add_source(standing_at(112.0, 112.0));
    std::uint32_t failed_at = 0;
    std::uint32_t active_at = 0;
    for (std::uint32_t update = 1; update <= 200 && active_at == 0; ++update)
    {
        advance(*manager, streamer, activator, frame);
        if (failed_at == 0 && streamer.statistics().failed_manifests > 0)
        {
            failed_at = update;
        }
        if (streamer.cell_state(here) == WorldCellState::ACTIVE)
        {
            active_at = update;
        }
    }
    EXPECT_EQ(streamer.statistics().failed_manifests, 1U);
    ASSERT_GT(failed_at, 0U);
    ASSERT_GT(active_at, 0U);
    EXPECT_GE(active_at, failed_at + 5);
    EXPECT_EQ(manager->statistics().reloads, 1U);
    EXPECT_TRUE(activator.problems.empty()) << activator.problems.front();
    streamer.deactivate_all();
}

TEST(WorldStreamerTest, WorldsFarFromTheOriginStreamAsNearIt)
{
    // The same walk in a world near the origin and in one a million cells (32 000 km) away: the same cells activated, in the
    // same order.
    std::vector<std::vector<std::uint32_t>> orders;
    for (const std::int64_t offset : {std::int64_t{0}, std::int64_t{1'000'000}})
    {
        MemoryAssetSource source;
        const TestWorld test_world = make_test_world(source, {.first = {.x = offset, .z = -offset}, .columns = 12, .rows = 12});
        std::unique_ptr<AssetManager> manager = start_manager(source);
        std::uint64_t frame = 0;
        RecordingActivator activator{*manager};
        WorldStreamer streamer{{.manager = manager.get(),
                                .world = load_world(*manager, test_world.guid, frame),
                                .activators = {&activator},
                                .load_radius = 64.0F,
                                .unload_radius = 80.0F}};
        const WorldPosition corner = world_position(WorldCellCoordinates{.x = offset, .z = -offset}, {0.0F, 0.0F, 0.0F}, CELL_SIZE);
        const StreamingSourceHandle handle = streamer.add_source({.position = translated_position(corner, {40.0, 1.7, 40.0}, CELL_SIZE)});
        for (std::uint32_t step = 0; step < 300; ++step)
        {
            StreamingSource moving{.position = translated_position(corner, {40.0 + step, 1.7, 40.0 + (0.5 * step)}, CELL_SIZE), .velocity = {60.0F, 0.0F, 30.0F}};
            streamer.update_source(handle, moving);
            advance(*manager, streamer, activator, frame);
        }
        EXPECT_EQ(streamer.statistics().entered_not_ready, 0U);
        EXPECT_TRUE(activator.problems.empty()) << activator.problems.front();
        orders.push_back(activator.order);
        streamer.deactivate_all();
    }
    EXPECT_GT(orders[0].size(), 20U);
    EXPECT_EQ(orders[0], orders[1]);
}

TEST(WorldStreamerTest, SeveralSourcesStreamTheirOwnSurroundings)
{
    // Split screen: two sources far apart; removing one releases its cells, the other's stay.
    MemoryAssetSource source;
    const TestWorld test_world = make_test_world(source, {.columns = 16, .rows = 16});
    std::unique_ptr<AssetManager> manager = start_manager(source);
    std::uint64_t frame = 0;
    RecordingActivator activator{*manager};
    WorldStreamer streamer{{.manager = manager.get(),
                            .world = load_world(*manager, test_world.guid, frame),
                            .activators = {&activator},
                            .load_radius = 64.0F,
                            .unload_radius = 80.0F}};
    const StreamingSourceHandle first = streamer.add_source(standing_at(64.0, 64.0));
    const StreamingSourceHandle second = streamer.add_source(standing_at(440.0, 440.0));
    ASSERT_TRUE(settle(*manager, streamer, activator, frame));
    std::set<std::uint32_t> both = cells_within(streamer, 64.0, 64.0, 64.0);
    const std::set<std::uint32_t> far = cells_within(streamer, 440.0, 440.0, 64.0);
    both.insert(far.begin(), far.end());
    EXPECT_EQ(active_cells(streamer), both);
    streamer.remove_source(first);
    ASSERT_TRUE(settle(*manager, streamer, activator, frame));
    EXPECT_EQ(active_cells(streamer), far);
    EXPECT_THROW(streamer.update_source(first, standing_at(0.0, 0.0)), AssetManagerError) << "removed";
    EXPECT_THROW(streamer.remove_source(StreamingSourceHandle{}), AssetManagerError) << "null";
    streamer.update_source(second, standing_at(450.0, 450.0));
    EXPECT_TRUE(activator.problems.empty()) << activator.problems.front();
    streamer.deactivate_all();
}

TEST(WorldStreamerTest, DescriptionsThatCannotWorkAreRefusedNamingEveryProblem)
{
    MemoryAssetSource source;
    const TestWorld test_world = make_test_world(source, {.columns = 2, .rows = 2});
    std::unique_ptr<AssetManager> manager = start_manager(source);
    std::uint64_t frame = 0;
    const AssetReference<WorldAsset> world = load_world(*manager, test_world.guid, frame);
    const auto problems = [](const WorldStreamerDescription& description) {
        try
        {
            WorldStreamer streamer{description};
        }
        catch (const AssetManagerError& error)
        {
            EXPECT_EQ(error.subsystem(), AssetSubsystem::WORLD);
            return error.problems().size();
        }
        return std::size_t{0};
    };
    EXPECT_EQ(problems({.world = world}), 1U) << "no manager";
    EXPECT_EQ(problems({.manager = manager.get(), .world = world}), 0U);
    EXPECT_EQ(problems({.manager = manager.get(),
                        .world = world,
                        .activators = {nullptr},
                        .layers = {"ground", "sky"},
                        .load_radius = 100.0F,
                        .unload_radius = 50.0F,
                        .prediction_seconds = -1.0F,
                        .maximum_loading_cells = 0,
                        .minimum_radius_factor = 2.0F}),
              6U)
        << "a null activator, an unknown layer, radii, times, loading cells, the factor";
    EXPECT_EQ(problems({.manager = manager.get()}), 1U) << "no world";

    // A manager without the cells' type.
    MemoryAssetSource other_source;
    std::ignore = make_test_world(other_source, {.columns = 2, .rows = 2});
    auto bare = std::make_unique<AssetManager>(AssetManagerDescription{.source = &other_source});
    bare->register_type<WorldAsset>();
    const AssetReference<WorldAsset> bare_world = load_world(*bare, test_world.guid, frame);
    EXPECT_EQ(problems({.manager = bare.get(), .world = bare_world}), 1U);
}

} // namespace
