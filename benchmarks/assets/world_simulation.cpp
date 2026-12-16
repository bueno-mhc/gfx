// gfx_world_simulation (AM8.3): world streaming end to end, measured. A seeded world (cells, each listing assets of its own and
// some shared with its 4 x 4 block, instances with collision shapes) is written into a pack on disk in the cooker's order — the
// world, then each cell's manifest and own assets along a Hilbert curve, then the shared assets — and streamed back through
// unbuffered reads, an AssetManager on worker threads and a WorldStreamer, while a source walks a closed path at each speed and
// then fast-travels around the world, 60 frames a second in real time. Activators: a drawing stand-in doing a few microseconds
// of work per instance, and (--physics, when gfx::assets_physics is built) the PhysicsCellActivator over a reference physics
// world. Reported per scenario: entries into cells not yet ACTIVE (the gate: zero at every speed), frames, hitches (a frame's
// pump + update above the threshold), update times, activation time, request → LOADED and → ACTIVE latencies, cells and bytes
// a second, prefetch hits; fast travels: time to the minimal set. Exit 1 when a source entered a cell before it was ACTIVE.
// --pumps 2 pumps the manager again after the streamer's update, so the requests an update makes start in the same frame
// (each step of a cell — manifest, then its assets — then takes one frame instead of two).
// Also reported (AM10.2): the manager's own time a frame (its pumps, timed apart from the streamer's update) and the frames it
// stalled (above --stall-ms, 1 ms), and the heap allocations of the steady state — after --warm-up frames of each scenario
// (120), the main thread's within a frame's streaming work (source updates, pumps, the streamer's update and its activators)
// and every other thread's (IO, decoding jobs). --check-allocations: exit 1 when the main thread allocated in such a frame
// (without --physics: the physics world allocates its colliders; a breakpoint on counted_allocation() shows each one).
// --trace <dir> (builds with the profiler: the profile preset) records each scenario's frames with the profiler — the manager's
// "Assets: ..." and the streamer's "World: ..." scopes, on every thread — writes them as Chrome traces into <dir> and adds the
// longest stages to the report (the profiler's rings, made on each thread's first scope, count as other threads' allocations).
//
//   gfx_world_simulation [--seed <n>] [--cells <side>] [--cell-size <m>] [--assets <per cell>] [--instances <per asset>]
//                        [--asset-kib <n>] [--speeds 2,6,30,120] [--seconds <per scenario>] [--fast-travels <n>]
//                        [--load-radius <m>] [--unload-radius <m>] [--budget-ms <n>] [--instance-us <n>] [--threads <n>]
//                        [--hitch-ms <n>] [--stall-ms <n>] [--warm-up <frames>] [--check-allocations] [--pumps 1|2]
//                        [--physics] [--directory <dir>] [--report <file.md>] [--trace <dir>]
#if defined(GFX_WORLD_SIMULATION_PHYSICS)
import gfx.assets.physics;
import gfx.physics;
#endif
import std;
import gfx.assets;
import gfx.profiler;

// ================================================================================================= Allocations

namespace
{

/// Whether the steady state's allocations are counted now (after the warm-up of a scenario).
std::atomic<bool> g_counting{false};

/// The main thread's allocations within a frame's streaming work, and every other thread's, while g_counting.
std::atomic<std::uint64_t> g_frame_allocations{0};
std::atomic<std::uint64_t> g_background_allocations{0};

/// Whether this thread is the main thread, and whether it is within a frame's streaming work.
thread_local bool t_main = false;
thread_local bool t_in_frame = false;

/// Called for each allocation counted: a breakpoint here shows where it comes from.
[[gnu::noinline]] void
counted_allocation(std::atomic<std::uint64_t>& counter) noexcept
{
    counter.fetch_add(1, std::memory_order_relaxed);
}

/// Counts an allocation of this thread when it is counted now.
void
count_allocation() noexcept
{
    if (g_counting.load(std::memory_order_relaxed))
    {
        if (!t_main)
        {
            counted_allocation(g_background_allocations);
        }
        else if (t_in_frame)
        {
            counted_allocation(g_frame_allocations);
        }
    }
}

} // namespace

// The program's global allocation functions: counted while g_counting.
auto
operator new(std::size_t size) -> void*
{
    count_allocation();
    if (void* memory = std::malloc(size == 0 ? 1 : size); memory != nullptr)
    {
        return memory;
    }
    throw std::bad_alloc{};
}

auto
operator new[](std::size_t size) -> void*
{
    return operator new(size);
}

[[gnu::noinline]] void
operator delete(void* memory) noexcept
{
    std::free(memory);
}

[[gnu::noinline]] void
operator delete[](void* memory) noexcept
{
    std::free(memory);
}

[[gnu::noinline]] void
operator delete(void* memory,
                std::size_t) noexcept
{
    std::free(memory);
}

[[gnu::noinline]] void
operator delete[](void* memory,
                  std::size_t) noexcept
{
    std::free(memory);
}

// The aligned forms (over-aligned types: the manager's payload chunks, aligned buffers), counted alike: the block from malloc()
// is kept just before the aligned address.
namespace
{

auto
aligned_allocation(std::size_t size,
                   std::align_val_t alignment) -> void*
{
    count_allocation();
    const auto align = std::max(static_cast<std::size_t>(alignment), sizeof(void*));
    void* block = std::malloc(size + align + sizeof(void*));
    if (block == nullptr)
    {
        throw std::bad_alloc{};
    }
    const std::uintptr_t address = (reinterpret_cast<std::uintptr_t>(block) + sizeof(void*) + align - 1) & ~(std::uintptr_t{align} - 1);
    reinterpret_cast<void**>(address)[-1] = block;
    return reinterpret_cast<void*>(address);
}

void
aligned_release(void* memory) noexcept
{
    if (memory != nullptr)
    {
        std::free(static_cast<void**>(memory)[-1]);
    }
}

} // namespace

auto
operator new(std::size_t size,
             std::align_val_t alignment) -> void*
{
    return aligned_allocation(size, alignment);
}

auto
operator new[](std::size_t size,
               std::align_val_t alignment) -> void*
{
    return aligned_allocation(size, alignment);
}

[[gnu::noinline]] void
operator delete(void* memory,
                std::align_val_t) noexcept
{
    aligned_release(memory);
}

[[gnu::noinline]] void
operator delete[](void* memory,
                  std::align_val_t) noexcept
{
    aligned_release(memory);
}

[[gnu::noinline]] void
operator delete(void* memory,
                std::size_t,
                std::align_val_t) noexcept
{
    aligned_release(memory);
}

[[gnu::noinline]] void
operator delete[](void* memory,
                  std::size_t,
                  std::align_val_t) noexcept
{
    aligned_release(memory);
}

namespace
{

using namespace gfx;
using namespace gfx::assets;

/// The main thread's frame work, for the allocation hook, while it lives.
class FrameWork
{
public:
    FrameWork() noexcept
    {
        t_in_frame = true;
    }

    FrameWork(const FrameWork&) = delete;
    auto operator=(const FrameWork&) -> FrameWork& = delete;

    ~FrameWork()
    {
        t_in_frame = false;
    }
};

constexpr std::uint64_t WORLD_SERIES = 0x57534D0000000001ULL;
constexpr std::uint64_t MANIFEST_SERIES = 0x57534D0000000002ULL;
constexpr std::uint64_t OWN_SERIES = 0x57534D0000000003ULL;
constexpr std::uint64_t SHARED_SERIES = 0x57534D0000000004ULL;
constexpr std::uint64_t PHYSICS_SERIES = 0x57534D0000000005ULL;
constexpr std::uint32_t SHARED_PER_BLOCK = 2;
constexpr std::uint32_t BLOCK_CELLS = 4;

/// What the simulation streams: cooked bytes a decoder reads through (a checksum: the decoder's work).
struct SimulatedAsset
{
    static constexpr std::string_view ASSET_TYPE_NAME = "WorldSimulationAsset";

    std::uint64_t size = 0;
    std::uint64_t checksum = 0;

    static auto decode(const DecodeInput& input) -> std::expected<SimulatedAsset, AssetError>
    {
        std::uint64_t checksum = 0xCBF29CE484222325ULL;
        for (const std::byte value : input.bytes)
        {
            checksum = (checksum ^ std::to_integer<std::uint64_t>(value)) * 0x100000001B3ULL;
        }
        return SimulatedAsset{.size = input.bytes.size(), .checksum = checksum};
    }

    static auto placeholder() -> SimulatedAsset
    {
        return SimulatedAsset{};
    }
};

struct Options
{
    std::uint64_t seed = 1;
    std::uint32_t cells = 48;
    float cell_size = 64.0F;
    std::uint32_t assets = 6;
    std::uint32_t instances = 4;
    std::uint32_t asset_kib = 24;
    std::vector<double> speeds{2.0, 6.0, 30.0, 120.0};
    double seconds = 15.0;
    std::uint32_t fast_travels = 4;
    float load_radius = 256.0F;
    float unload_radius = 320.0F;
    double budget_ms = 1.0;
    double instance_us = 4.0;
    std::uint32_t threads = 4;
    double hitch_ms = 4.0;
    double stall_ms = 1.0;         ///< A frame whose pumps took longer: stalled by the manager.
    std::uint32_t warm_up = 120;   ///< Frames of a scenario before its allocations are counted.
    bool check_allocations = false; ///< Exit 1 when the main thread allocated in a steady-state frame.
    std::uint32_t pumps = 1; ///< The manager's pumps a frame: 1 (pump, update) or 2 (pump, update, pump).
    bool physics = false;
    std::filesystem::path directory{"world_simulation_data"};
    std::filesystem::path report{};
    std::filesystem::path trace{}; ///< Where the scenarios' Chrome traces go (empty: no profiler session).
};

/// The options from the command line (an error message for what it cannot read).
auto
parse_options(std::span<char*> arguments) -> std::expected<Options, std::string>
{
    Options options;
    const auto number = [](std::string_view text) -> std::optional<double> {
        double value = 0.0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        return error == std::errc{} && end == text.data() + text.size() ? std::optional{value} : std::nullopt;
    };
    for (std::size_t index = 1; index < arguments.size(); ++index)
    {
        const std::string_view name = arguments[index];
        if (name == "--physics")
        {
            options.physics = true;
            continue;
        }
        if (name == "--check-allocations")
        {
            options.check_allocations = true;
            continue;
        }
        if (index + 1 >= arguments.size())
        {
            return std::unexpected(std::format("{} needs a value", name));
        }
        const std::string_view text = arguments[++index];
        if (name == "--directory")
        {
            options.directory = std::filesystem::path{std::u8string{text.begin(), text.end()}};
            continue;
        }
        if (name == "--report")
        {
            options.report = std::filesystem::path{std::u8string{text.begin(), text.end()}};
            continue;
        }
        if (name == "--trace")
        {
            if constexpr (!profiler::PROFILER_ENABLED)
            {
                return std::unexpected(std::string{"--trace: this build has no profiler (configure with -DGFX_PROFILER=ON, as the profile preset does)"});
            }
            options.trace = std::filesystem::path{std::u8string{text.begin(), text.end()}};
            continue;
        }
        if (name == "--speeds")
        {
            options.speeds.clear();
            for (const auto part : std::views::split(text, ','))
            {
                const std::optional<double> speed = number(std::string_view{part.begin(), part.end()});
                if (!speed || *speed <= 0.0)
                {
                    return std::unexpected(std::format("--speeds: '{}' is not a positive number", std::string_view{part.begin(), part.end()}));
                }
                options.speeds.push_back(*speed);
            }
            continue;
        }
        const std::optional<double> value = number(text);
        if (!value || *value < 0.0)
        {
            return std::unexpected(std::format("{}: '{}' is not a number at least 0", name, text));
        }
        if (name == "--seed")
        {
            options.seed = static_cast<std::uint64_t>(*value);
        }
        else if (name == "--cells")
        {
            options.cells = std::max(2U, static_cast<std::uint32_t>(*value));
        }
        else if (name == "--cell-size")
        {
            options.cell_size = std::max(8.0F, static_cast<float>(*value));
        }
        else if (name == "--assets")
        {
            options.assets = std::max(1U, static_cast<std::uint32_t>(*value));
        }
        else if (name == "--instances")
        {
            options.instances = std::max(1U, static_cast<std::uint32_t>(*value));
        }
        else if (name == "--asset-kib")
        {
            options.asset_kib = std::max(1U, static_cast<std::uint32_t>(*value));
        }
        else if (name == "--seconds")
        {
            options.seconds = std::max(0.1, *value);
        }
        else if (name == "--fast-travels")
        {
            options.fast_travels = static_cast<std::uint32_t>(*value);
        }
        else if (name == "--load-radius")
        {
            options.load_radius = std::max(1.0F, static_cast<float>(*value));
        }
        else if (name == "--unload-radius")
        {
            options.unload_radius = static_cast<float>(*value);
        }
        else if (name == "--budget-ms")
        {
            options.budget_ms = std::max(0.001, *value);
        }
        else if (name == "--instance-us")
        {
            options.instance_us = *value;
        }
        else if (name == "--threads")
        {
            options.threads = std::max(1U, static_cast<std::uint32_t>(*value));
        }
        else if (name == "--hitch-ms")
        {
            options.hitch_ms = *value;
        }
        else if (name == "--stall-ms")
        {
            options.stall_ms = *value;
        }
        else if (name == "--warm-up")
        {
            options.warm_up = static_cast<std::uint32_t>(*value);
        }
        else if (name == "--pumps")
        {
            options.pumps = std::clamp(static_cast<std::uint32_t>(*value), 1U, 2U);
        }
        else
        {
            return std::unexpected(std::format("unknown option {}", name));
        }
    }
    options.unload_radius = std::max(options.unload_radius, options.load_radius);
    return options;
}

/// @p count bytes a compressor halves (runs and a small alphabet), from @p random.
auto
content(std::mt19937_64& random,
        std::size_t count) -> std::vector<std::byte>
{
    std::vector<std::byte> bytes(count);
    std::size_t at = 0;
    while (at < count)
    {
        const std::uint64_t word = random();
        const std::size_t run = 1 + (word & 7U);
        const auto value = static_cast<std::byte>((word >> 8U) & 0x3FU);
        for (std::size_t index = 0; index < run && at < count; ++index)
        {
            bytes[at++] = value;
        }
    }
    return bytes;
}

/// What write_world_pack() made.
struct GeneratedWorld
{
    AssetGuid world{};
    std::uint32_t cells = 0;
    std::uint32_t assets = 0;
    std::uint32_t instances = 0;
    std::uint64_t bytes = 0; ///< Cooked bytes of every asset.
};

/// Writes the seeded world into a pack at @p path (see the file's description).
auto
write_world_pack(const Options& options,
                 const std::filesystem::path& path) -> GeneratedWorld
{
    std::mt19937_64 random{options.seed};
    GeneratedWorld generated{.world = AssetGuid{WORLD_SERIES, 1}};
    const std::uint32_t side = options.cells;
    const auto cell_index = [&](std::uint32_t x, std::uint32_t z) { return (z * side) + x; };
    const auto own_guid = [&](std::uint32_t cell, std::uint32_t asset) { return AssetGuid{OWN_SERIES, (std::uint64_t{cell} * options.assets) + asset + 1}; };
    const auto shared_guid = [&](std::uint32_t x, std::uint32_t z, std::uint32_t asset) {
        const std::uint64_t block = ((z / BLOCK_CELLS) * ((side + BLOCK_CELLS - 1) / BLOCK_CELLS)) + (x / BLOCK_CELLS);
        return AssetGuid{SHARED_SERIES, (block * SHARED_PER_BLOCK) + asset + 1};
    };
    const AssetGuid physics_guid{PHYSICS_SERIES, 1};

    // The world: one layer, cells along a Hilbert curve (the pack's order).
    std::vector<std::pair<std::uint64_t, std::uint32_t>> order;
    std::uint32_t curve_order = 0;
    while ((1U << curve_order) < side)
    {
        ++curve_order;
    }
    for (std::uint32_t z = 0; z < side; ++z)
    {
        for (std::uint32_t x = 0; x < side; ++x)
        {
            order.emplace_back(hilbert_index(curve_order, x, z), cell_index(x, z));
        }
    }
    std::ranges::sort(order);
    const WorldBounds bounds{.minimum = {0.0F, 0.0F, 0.0F}, .maximum = {options.cell_size, 8.0F, options.cell_size}};
    WorldDescription world{.cell_size = options.cell_size, .layers = {std::string{WORLD_DEFAULT_LAYER}}};
    std::vector<std::vector<std::byte>> manifests(order.size());
    for (const auto& [curve, cell] : order)
    {
        const std::uint32_t x = cell % side;
        const std::uint32_t z = cell / side;
        WorldCellDescription description{.coordinates = {.x = x, .z = z}, .cell_size = options.cell_size, .bounds = bounds};
        for (std::uint32_t asset = 0; asset < options.assets; ++asset)
        {
            description.assets.push_back({.guid = own_guid(cell, asset)});
        }
        for (std::uint32_t asset = 0; asset < SHARED_PER_BLOCK; ++asset)
        {
            description.assets.push_back({.guid = shared_guid(x, z, asset), .flags = WorldCellAssetFlag::SHARED});
        }
        const std::uint32_t physics_asset = static_cast<std::uint32_t>(description.assets.size());
        description.assets.push_back({.guid = physics_guid, .flags = WorldCellAssetFlag::SHARED});
        std::uniform_real_distribution<float> place{2.0F, options.cell_size - 2.0F};
        for (std::uint32_t asset = 0; asset < physics_asset; ++asset)
        {
            for (std::uint32_t instance = 0; instance < options.instances; ++instance)
            {
                description.instances.push_back(WorldInstance{.asset = asset,
                                                              .collision = instance == 0 ? physics_asset : WORLD_NO_ASSET,
                                                              .translation = {place(random), 1.0F, place(random)}});
            }
        }
        generated.instances += static_cast<std::uint32_t>(description.instances.size());
        const std::expected<std::vector<std::byte>, AssetError> bytes = write_world_cell(description);
        if (!bytes)
        {
            throw std::runtime_error{std::format("a cell's manifest: {}", bytes.error().message)};
        }
        manifests[cell] = *bytes;
        world.cells.push_back(WorldCell{.coordinates = description.coordinates,
                                        .manifest = AssetGuid{MANIFEST_SERIES, std::uint64_t{cell} + 1},
                                        .bounds = bounds,
                                        .assets = static_cast<std::uint32_t>(description.assets.size()),
                                        .instances = static_cast<std::uint32_t>(description.instances.size())});
    }
    const std::expected<std::vector<std::byte>, AssetError> world_bytes = write_world(world);
    if (!world_bytes)
    {
        throw std::runtime_error{std::format("the world: {}", world_bytes.error().message)};
    }

    // The pack: the world, each cell's manifest and own assets in the curve's order, then the shared assets.
    const AssetTypeId asset_type = AssetTypeId::from_name(SimulatedAsset::ASSET_TYPE_NAME);
    PackWriter writer{path};
    writer.add(PackEntryDescription{.guid = generated.world, .type = AssetTypeId::from_name(WORLD_ASSET_TYPE_NAME), .version = WORLD_FORMAT_VERSION, .bytes = *world_bytes});
    std::uniform_int_distribution<std::size_t> size{options.asset_kib * 512ULL, options.asset_kib * 1536ULL};
    for (const auto& [curve, cell] : order)
    {
        writer.add(PackEntryDescription{.guid = AssetGuid{MANIFEST_SERIES, std::uint64_t{cell} + 1},
                                        .type = AssetTypeId::from_name(WORLD_CELL_ASSET_TYPE_NAME),
                                        .version = WORLD_FORMAT_VERSION,
                                        .bytes = manifests[cell]});
        for (std::uint32_t asset = 0; asset < options.assets; ++asset)
        {
            const std::vector<std::byte> bytes = content(random, size(random));
            writer.add(PackEntryDescription{.guid = own_guid(cell, asset), .type = asset_type, .bytes = bytes});
            generated.bytes += bytes.size();
            ++generated.assets;
        }
    }
    const std::uint32_t blocks = (side + BLOCK_CELLS - 1) / BLOCK_CELLS;
    for (std::uint32_t z = 0; z < blocks; ++z)
    {
        for (std::uint32_t x = 0; x < blocks; ++x)
        {
            for (std::uint32_t asset = 0; asset < SHARED_PER_BLOCK; ++asset)
            {
                const std::vector<std::byte> bytes = content(random, size(random));
                writer.add(PackEntryDescription{.guid = shared_guid(x * BLOCK_CELLS, z * BLOCK_CELLS, asset), .type = asset_type, .bytes = bytes});
                generated.bytes += bytes.size();
                ++generated.assets;
            }
        }
    }
    const std::expected<std::vector<std::byte>, AssetError> box =
        write_physics_shape(PhysicsShapeData{.kind = PhysicsShapeKind::BOX, .parameters = {1.0F, 1.0F, 1.0F, 0.0F}});
    if (!box)
    {
        throw std::runtime_error{std::format("the collision shape: {}", box.error().message)};
    }
    writer.add(PackEntryDescription{.guid = physics_guid, .type = AssetTypeId::from_name(PHYSICS_ASSET_TYPE_NAME), .version = PHYSICS_FORMAT_VERSION, .bytes = *box});
    static_cast<void>(writer.finish());
    generated.cells = static_cast<std::uint32_t>(order.size());
    return generated;
}

/// A drawing activator's stand-in: a few microseconds of work per instance (making draw records, uploading transforms).
class DrawingStandIn final : public CellActivator
{
public:
    DrawingStandIn(std::chrono::nanoseconds per_instance,
                   std::uint32_t cells)
        : m_per_instance{per_instance}
        , m_progress(cells, 0)
    {
    }

    auto activate(const StreamedCell& cell,
                  const ActivationBudget& budget) -> bool override
    {
        const std::uint32_t count = cell.manifest != nullptr ? cell.manifest->instance_count() : 0;
        std::uint32_t& next = m_progress[cell.index];
        while (next < count)
        {
            work();
            ++next;
            if (budget.expired())
            {
                break;
            }
        }
        if (next < count)
        {
            return false;
        }
        m_progress[cell.index] = 0;
        return true;
    }

    auto deactivate(const StreamedCell& cell,
                    const ActivationBudget&) -> bool override
    {
        m_progress[cell.index] = 0;
        return true;
    }

private:
    void work() const
    {
        const auto end = std::chrono::steady_clock::now() + m_per_instance;
        while (std::chrono::steady_clock::now() < end)
        {
        }
    }

    std::chrono::nanoseconds m_per_instance{};
    std::vector<std::uint32_t> m_progress{}; // instances drawn, by cell index
};

/// A closed path around the world's middle (a rounded square), followed at a speed.
class LoopPath
{
public:
    LoopPath(double extent,
             double speed)
        : m_speed{speed}
    {
        const double low = extent * 0.15;
        const double high = extent * 0.85;
        m_points = {{low, low}, {high, low}, {high, high}, {low, high}};
        for (std::size_t index = 0; index < m_points.size(); ++index)
        {
            const auto& [ax, az] = m_points[index];
            const auto& [bx, bz] = m_points[(index + 1) % m_points.size()];
            m_lengths.push_back(std::hypot(bx - ax, bz - az));
        }
    }

    /// Where it is and where it goes after @p seconds.
    [[nodiscard]] auto at(double seconds) const -> std::pair<std::array<double, 2>, std::array<double, 2>>
    {
        double along = std::fmod(m_speed * seconds, std::accumulate(m_lengths.begin(), m_lengths.end(), 0.0));
        for (std::size_t index = 0;; index = (index + 1) % m_points.size())
        {
            if (along <= m_lengths[index])
            {
                const auto& [ax, az] = m_points[index];
                const auto& [bx, bz] = m_points[(index + 1) % m_points.size()];
                const double t = along / m_lengths[index];
                return {{ax + ((bx - ax) * t), az + ((bz - az) * t)}, {(bx - ax) / m_lengths[index], (bz - az) / m_lengths[index]}};
            }
            along -= m_lengths[index];
        }
    }

private:
    double m_speed = 0.0;
    std::vector<std::array<double, 2>> m_points{};
    std::vector<double> m_lengths{};
};

/// A percentile of @p values (sorted here).
auto
percentile(std::vector<double>& values,
           double fraction) -> double
{
    if (values.empty())
    {
        return 0.0;
    }
    std::ranges::sort(values);
    return values[std::min(values.size() - 1, static_cast<std::size_t>(fraction * static_cast<double>(values.size())))];
}

auto
milliseconds(std::chrono::nanoseconds duration) -> double
{
    return std::chrono::duration<double, std::milli>(duration).count();
}

/// A scenario's results.
struct ScenarioReport
{
    std::string name{};
    double initial_load_ms = 0.0;
    std::uint32_t frames = 0;
    std::uint32_t late_frames = 0;
    std::uint64_t entered_not_ready = 0;
    std::uint32_t hitches = 0;
    double worst_frame_ms = 0.0;
    double update_p50_ms = 0.0;
    double update_p99_ms = 0.0;
    double pump_p99_ms = 0.0;
    double pump_maximum_ms = 0.0;
    std::uint32_t stalls = 0;
    std::uint32_t counted_frames = 0;
    std::uint32_t allocating_frames = 0;
    std::uint64_t frame_allocations = 0;
    std::uint64_t background_allocations = 0;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> first_allocating{}; // (frame of the scenario, allocations)
    double activation_maximum_ms = 0.0;
    LatencySummary to_loaded{};
    LatencySummary to_active{};
    double cells_per_second = 0.0;
    double megabytes_per_second = 0.0;
    std::uint64_t prefetched = 0;
    std::uint64_t prefetch_hits = 0;
    std::uint64_t colliders = 0;
    double physics_step_p99_ms = 0.0;
    std::vector<double> fast_travel_ms{};
    std::vector<profiler::StageReport> stages{}; ///< With --trace: the longest stages, longest total first.
};

/// The simulation's shared parts: the mounted pack and its source.
struct Mounted
{
    Mounted(const std::filesystem::path& path,
            std::uint32_t threads)
        : io{threads}
        , filesystem{io}
    {
        const std::u8string text = path.generic_u8string();
        if (!filesystem.mount({.path = std::string{text.begin(), text.end()}, .access = MountAccess::READ, .unbuffered = true}))
        {
            throw std::runtime_error{"cannot mount the world's pack"};
        }
    }

    ThreadPoolIoBackend io;
    VirtualFilesystem filesystem;
};

/// Runs one scenario: a walk at @p speed, or fast travels (@p speed 0). Fresh manager and streamer each time (nothing cached).
auto
run_scenario(const Options& options,
             const GeneratedWorld& generated,
             Mounted& mounted,
             double speed) -> ScenarioReport
{
    ScenarioReport report{.name = speed > 0.0 ? std::format("walk {} m/s", speed) : std::format("{} fast travels", options.fast_travels)};
    PackAssetSource source{mounted.filesystem};
    ThreadJobScheduler jobs{options.threads};
    AssetManager manager{AssetManagerDescription{.source = &source, .jobs = &jobs}};
    // Payloads for the whole world made at registration, as an application sizes its pools: otherwise a type's payload storage
    // grows (by chunks of 256) the first time more of its assets live at once than ever before.
    manager.register_type<WorldAsset>();
    manager.register_type<WorldCellAsset>({.initial_capacity = generated.cells});
    manager.register_type<SimulatedAsset>({.initial_capacity = generated.assets});
#if defined(GFX_WORLD_SIMULATION_PHYSICS)
    manager.register_type<PhysicsAsset>();
#endif
    std::uint64_t frame = 0;
    AssetReference<WorldAsset> world = manager.request<WorldAsset>(generated.world);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{30};
    while (manager.state(world) != AssetState::READY && std::chrono::steady_clock::now() < deadline)
    {
        manager.pump(++frame);
        std::this_thread::yield();
    }
    if (manager.state(world) != AssetState::READY)
    {
        throw std::runtime_error{"the world did not load"};
    }

    DrawingStandIn drawing{std::chrono::nanoseconds{static_cast<std::int64_t>(options.instance_us * 1000.0)}, generated.cells};
    std::vector<CellActivator*> activators{&drawing};
#if defined(GFX_WORLD_SIMULATION_PHYSICS)
    std::unique_ptr<physics::PhysicsWorld> physics_world;
    std::unique_ptr<PhysicsCellActivator> physics_activator;
    if (options.physics)
    {
        physics_world = physics::create_physics_world({}, physics::PhysicsBackendKind::REFERENCE);
        physics_activator = std::make_unique<PhysicsCellActivator>(PhysicsCellActivatorDescription{.manager = &manager, .world = physics_world.get(), .cell_size = options.cell_size});
        activators.push_back(physics_activator.get());
    }
#endif
    WorldStreamer streamer{{.manager = &manager,
                            .world = world,
                            .activators = activators,
                            .load_radius = options.load_radius,
                            .unload_radius = options.unload_radius,
                            .activation_budget = std::chrono::nanoseconds{static_cast<std::int64_t>(options.budget_ms * 1.0e6)},
                            .fast_travel_radius = options.cell_size}};
    const double extent = static_cast<double>(options.cell_size) * options.cells;
    const LoopPath path{extent, speed};
    std::mt19937_64 random{options.seed + 17};
    std::uniform_real_distribution<double> anywhere{extent * 0.1, extent * 0.9};
    const auto position = [&](std::array<double, 2> at) { return world_position({at[0], 1.7, at[1]}, options.cell_size); };

    // The loading screen: the start's surroundings, fast-travelled to, until nothing loads.
    std::array<double, 2> here = speed > 0.0 ? path.at(0.0).first : std::array{anywhere(random), anywhere(random)};
    const StreamingSourceHandle handle = streamer.add_source({.position = position(here)});
    const auto start = std::chrono::steady_clock::now();
    streamer.fast_travel(handle, position(here));
    for (std::uint32_t warming = 0; warming < 100000; ++warming)
    {
        manager.pump(++frame);
        streamer.update(frame);
        const WorldStreamerStatistics statistics = streamer.statistics();
        if (!streamer.fast_travel_progress().travelling
            && statistics.cells[std::to_underlying(WorldCellState::REQUESTED)] + statistics.cells[std::to_underlying(WorldCellState::LOADING)]
                       + statistics.cells[std::to_underlying(WorldCellState::LOADED)]
                   == 0)
        {
            break;
        }
        std::this_thread::yield();
    }
    report.initial_load_ms = milliseconds(std::chrono::steady_clock::now() - start);
    streamer.clear_latencies();

    // With --trace: a profiler session over the scenario's frames (each frame's streaming work), every thread recording.
    std::unique_ptr<profiler::Profiler> recorder;
    profiler::SessionHandle session{};
    if (!options.trace.empty())
    {
        recorder = profiler::create_profiler({.ring_capacity = 1U << 18U});
        profiler::set_current_profiler(recorder.get());
        profiler::set_thread_name("simulation");
        session = recorder->create_session({.name = report.name});
    }
    const WorldStreamerStatistics before = streamer.statistics();
    const std::uint64_t bytes_before = manager.statistics().bytes_dispatched;

    // The scenario, 60 frames a second in real time.
    const auto period = std::chrono::nanoseconds{16'666'667};
    const auto frames = static_cast<std::uint32_t>(options.seconds * 60.0);
    std::vector<double> updates;
    std::vector<double> pumps;
    std::vector<double> physics_steps;
    updates.reserve(frames);
    pumps.reserve(frames);
    physics_steps.reserve(frames);
    report.first_allocating.reserve(10);
    const std::uint32_t travel_every = options.fast_travels > 0 ? std::max(1U, frames / options.fast_travels) : frames + 1;
    std::array<double, 2> direction{1.0, 0.0};
    std::optional<std::chrono::steady_clock::time_point> travelling_since;
    const auto began = std::chrono::steady_clock::now();
    auto next = began;
    for (std::uint32_t step = 0; step < frames; ++step)
    {
        const double seconds = static_cast<double>(step) / 60.0;
        const bool counted = step >= options.warm_up;
        if (counted && !g_counting.load(std::memory_order_relaxed))
        {
            g_frame_allocations.store(0);
            g_background_allocations.store(0);
            g_counting.store(true);
        }
        if (recorder)
        {
            recorder->begin_frame(session);
        }
        const std::uint64_t allocations_before = g_frame_allocations.load(std::memory_order_relaxed);
        std::optional<FrameWork> frame_work{std::in_place};
        if (speed > 0.0)
        {
            const auto [at, heading] = path.at(seconds);
            here = at;
            direction = heading;
            streamer.update_source(handle, {.position = position(here),
                                            .velocity = {static_cast<float>(heading[0] * speed), 0.0F, static_cast<float>(heading[1] * speed)},
                                            .view_direction = {static_cast<float>(heading[0]), 0.0F, static_cast<float>(heading[1])}});
        }
        else if (step % travel_every == travel_every / 2)
        {
            here = {anywhere(random), anywhere(random)};
            streamer.fast_travel(handle, position(here));
            travelling_since = std::chrono::steady_clock::now();
        }
        else if (!streamer.fast_travel_progress().travelling)
        {
            // Between travels, walking at 6 m/s.
            here = {here[0] + (direction[0] * 0.1), here[1] + (direction[1] * 0.1)};
            streamer.update_source(handle, {.position = position(here), .velocity = {static_cast<float>(direction[0] * 6.0), 0.0F, static_cast<float>(direction[1] * 6.0)}});
        }
        const auto work = std::chrono::steady_clock::now();
        manager.pump(++frame);
        const auto pumped = std::chrono::steady_clock::now();
        streamer.update(frame);
        const auto updated = std::chrono::steady_clock::now();
        if (options.pumps == 2)
        {
            manager.pump(++frame); // the update's requests start now
        }
        const auto worked = std::chrono::steady_clock::now();
        frame_work.reset();
        if (recorder)
        {
            static_cast<void>(recorder->end_frame(session));
        }
        if (counted)
        {
            ++report.counted_frames;
            const std::uint64_t allocated = g_frame_allocations.load(std::memory_order_relaxed) - allocations_before;
            if (allocated > 0)
            {
                ++report.allocating_frames;
                if (report.first_allocating.size() < 10)
                {
                    report.first_allocating.emplace_back(step, allocated);
                }
            }
        }
        const double pump_ms = milliseconds((pumped - work) + (worked - updated));
        pumps.push_back(pump_ms);
        report.pump_maximum_ms = std::max(report.pump_maximum_ms, pump_ms);
        report.stalls += pump_ms > options.stall_ms ? 1U : 0U;
        const double frame_ms = milliseconds(worked - work);
        updates.push_back(frame_ms);
        report.worst_frame_ms = std::max(report.worst_frame_ms, frame_ms);
        report.hitches += frame_ms > options.hitch_ms && !travelling_since ? 1U : 0U;
        if (travelling_since && !streamer.fast_travel_progress().travelling)
        {
            report.fast_travel_ms.push_back(milliseconds(worked - *travelling_since));
            travelling_since.reset();
        }
#if defined(GFX_WORLD_SIMULATION_PHYSICS)
        if (physics_world)
        {
            const auto stepping = std::chrono::steady_clock::now();
            physics_world->step(1.0F / 60.0F);
            physics_steps.push_back(milliseconds(std::chrono::steady_clock::now() - stepping));
        }
#endif
        next += period;
        if (std::chrono::steady_clock::now() > next)
        {
            ++report.late_frames;
            next = std::chrono::steady_clock::now();
        }
        while (std::chrono::steady_clock::now() < next)
        {
            std::this_thread::yield();
        }
    }
    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    g_counting.store(false);
    if (recorder)
    {
        // The trace written (its name from the scenario's), its longest stages kept for the report.
        const profiler::Trace trace = recorder->finalize_session(session);
        profiler::set_current_profiler(nullptr);
        std::string file_name = report.name;
        std::ranges::replace_if(file_name, [](char character) { return !std::isalnum(static_cast<unsigned char>(character)); }, '_');
        std::filesystem::create_directories(options.trace);
        profiler::export_trace(trace, profiler::TraceFormat::CHROME_JSON, options.trace / std::format("{}.json", file_name));
        profiler::Report profile = profiler::make_report(trace, {.skipped_frames = options.warm_up});
        profile.stages.resize(std::min<std::size_t>(profile.stages.size(), 10));
        report.stages = std::move(profile.stages);
    }
    report.frame_allocations = g_frame_allocations.load();
    report.background_allocations = g_background_allocations.load();
    report.pump_p99_ms = percentile(pumps, 0.99);
    const WorldStreamerStatistics after = streamer.statistics();
    report.frames = frames;
    report.entered_not_ready = after.entered_not_ready - before.entered_not_ready;
    report.update_p50_ms = percentile(updates, 0.5);
    report.update_p99_ms = percentile(updates, 0.99);
    report.activation_maximum_ms = milliseconds(after.maximum_activation_time);
    report.to_loaded = after.to_loaded;
    report.to_active = after.to_active;
    report.cells_per_second = static_cast<double>(after.activated - before.activated) / elapsed;
    report.megabytes_per_second = static_cast<double>(manager.statistics().bytes_dispatched - bytes_before) / elapsed / 1.0e6;
    report.prefetched = after.prefetched - before.prefetched;
    report.prefetch_hits = after.prefetch_hits - before.prefetch_hits;
#if defined(GFX_WORLD_SIMULATION_PHYSICS)
    if (physics_activator)
    {
        report.colliders = physics_activator->statistics().created;
        report.physics_step_p99_ms = percentile(physics_steps, 0.99);
    }
#endif
    streamer.deactivate_all();
    return report;
}

/// The report as Markdown.
auto
format_report(const Options& options,
              const GeneratedWorld& generated,
              std::span<const ScenarioReport> scenarios) -> std::string
{
    std::string text = std::format("# World streaming simulation\n\nSeed {}, {} × {} cells of {} m ({} cells, {} assets, {} instances, {:.1f} MB cooked), "
                                   "load/unload radius {}/{} m, activation budget {} ms, {} µs a drawn instance, {} threads{}; "
                                   "{} s a scenario at 60 frames a second in real time, {} a frame. Latencies are the cells' "
                                   "requested after the loading screen. Allocations counted after the first {} frames of each scenario.\n\n",
                                   options.seed, options.cells, options.cells, options.cell_size, generated.cells, generated.assets,
                                   generated.instances, static_cast<double>(generated.bytes) / 1.0e6, options.load_radius,
                                   options.unload_radius, options.budget_ms, options.instance_us, options.threads,
                                   options.physics ? ", physics colliders (reference backend)" : "", options.seconds,
                                   options.pumps == 2 ? "pump, update, pump" : "pump then update", options.warm_up);
    text += "| Scenario | Entered not ready | Initial load ms | Late frames | Hitches | Worst frame ms | Update p50 / p99 ms | Activation max ms "
            "| Request → LOADED p50 / p99 ms | → ACTIVE p50 / p99 ms | Cells/s | MB/s | Prefetch hits | Colliders | Physics step p99 ms |\n";
    text += "|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|\n";
    for (const ScenarioReport& scenario : scenarios)
    {
        text += std::format("| {} | {} | {:.1f} | {} | {} | {:.2f} | {:.3f} / {:.3f} | {:.3f} | {:.2f} / {:.2f} | {:.2f} / {:.2f} | {:.1f} | {:.1f} | {} of {} | {} | {:.3f} |\n",
                            scenario.name, scenario.entered_not_ready, scenario.initial_load_ms, scenario.late_frames, scenario.hitches,
                            scenario.worst_frame_ms, scenario.update_p50_ms, scenario.update_p99_ms, scenario.activation_maximum_ms,
                            milliseconds(scenario.to_loaded.p50), milliseconds(scenario.to_loaded.p99), milliseconds(scenario.to_active.p50),
                            milliseconds(scenario.to_active.p99), scenario.cells_per_second, scenario.megabytes_per_second,
                            scenario.prefetch_hits, scenario.prefetched, scenario.colliders, scenario.physics_step_p99_ms);
    }
    text += std::format("\n| Scenario | Pumps a frame p99 / worst ms | Frames stalled > {} ms by the manager | Steady-state frames | of them allocating "
                        "(main thread) | Allocations on the main thread / other threads |\n|---|---|---|---|---|---|\n",
                        options.stall_ms);
    for (const ScenarioReport& scenario : scenarios)
    {
        text += std::format("| {} | {:.3f} / {:.3f} | {} | {} | {} | {} / {} |\n", scenario.name, scenario.pump_p99_ms, scenario.pump_maximum_ms,
                            scenario.stalls, scenario.counted_frames, scenario.allocating_frames, scenario.frame_allocations,
                            scenario.background_allocations);
    }
    for (const ScenarioReport& scenario : scenarios)
    {
        if (!scenario.first_allocating.empty())
        {
            text += std::format("\n{}: allocating frames", scenario.name);
            for (const auto& [at, count] : scenario.first_allocating)
            {
                text += std::format(" {} ({})", at, count);
            }
            text += " (break on counted_allocation() to see where).\n";
        }
    }
    if (std::ranges::any_of(scenarios, [](const ScenarioReport& scenario) { return !scenario.stages.empty(); }))
    {
        text += std::format("\nProfiler stages after the first {} frames of each scenario (the ten longest in total; a frame's time on every "
                            "thread, so jobs on worker threads add up):\n\n| Scenario | Stage | Per frame mean / p99 / worst ms | Per call p99 ms | Calls |\n"
                            "|---|---|---|---|---|\n",
                            options.warm_up);
        for (const ScenarioReport& scenario : scenarios)
        {
            for (const profiler::StageReport& stage : scenario.stages)
            {
                text += std::format("| {} | {} | {:.3f} / {:.3f} / {:.3f} | {:.3f} | {} |\n", scenario.name, stage.name, stage.per_frame.mean * 1.0e-6,
                                    stage.per_frame.p99 * 1.0e-6, stage.per_frame.maximum * 1.0e-6, stage.per_call.p99 * 1.0e-6, stage.per_call.samples);
            }
        }
    }
    for (const ScenarioReport& scenario : scenarios)
    {
        if (!scenario.fast_travel_ms.empty())
        {
            std::vector<double> travels = scenario.fast_travel_ms;
            text += std::format("\nFast travel to the minimal set ACTIVE: {} travels, median {:.1f} ms, worst {:.1f} ms (blocking: frames of a loading "
                                "screen, not counted as hitches).\n",
                                travels.size(), percentile(travels, 0.5), travels.back());
        }
    }
    return text;
}

} // namespace

auto
main(int count,
     char** values) -> int
{
    t_main = true;
    try
    {
        const std::expected<Options, std::string> options = parse_options(std::span{values, static_cast<std::size_t>(count)});
        if (!options)
        {
            std::println(std::cerr, "gfx_world_simulation: {}", options.error());
            return 2;
        }
#if !defined(GFX_WORLD_SIMULATION_PHYSICS)
        if (options->physics)
        {
            std::println(std::cerr, "gfx_world_simulation: --physics needs gfx::assets_physics (built with the physics library)");
            return 2;
        }
#endif
        std::filesystem::create_directories(options->directory);
        const std::filesystem::path path = options->directory / std::format("world_{}_{}.gfxpack", options->seed, options->cells);
        const GeneratedWorld generated = write_world_pack(*options, path);
        std::vector<ScenarioReport> scenarios;
        {
            Mounted mounted{path, std::min(options->threads, 4U)};
            for (const double speed : options->speeds)
            {
                scenarios.push_back(run_scenario(*options, generated, mounted, speed));
                std::println("{}: {} entries into cells not ACTIVE, {} hitches", scenarios.back().name, scenarios.back().entered_not_ready, scenarios.back().hitches);
            }
            if (options->fast_travels > 0)
            {
                scenarios.push_back(run_scenario(*options, generated, mounted, 0.0));
                std::println("{}: {} entries into cells not ACTIVE", scenarios.back().name, scenarios.back().entered_not_ready);
            }
        }
        std::filesystem::remove(path);
        const std::string text = format_report(*options, generated, scenarios);
        std::print("\n{}", text);
        if (!options->report.empty())
        {
            std::ofstream file{options->report, std::ios::binary};
            file << text;
        }
        const bool entered = std::ranges::any_of(scenarios, [](const ScenarioReport& scenario) { return scenario.entered_not_ready > 0; });
        if (entered)
        {
            std::println(std::cerr, "gfx_world_simulation: a source entered a cell before it was ACTIVE");
            return 1;
        }
        const bool allocated = std::ranges::any_of(scenarios, [](const ScenarioReport& scenario) { return scenario.allocating_frames > 0; });
        if (options->check_allocations && allocated)
        {
            std::println(std::cerr, "gfx_world_simulation: the main thread allocated in steady-state frames");
            return 1;
        }
        return 0;
    }
    catch (const std::exception& error)
    {
        std::println(std::cerr, "gfx_world_simulation: {}", error.what());
        return 1;
    }
}
