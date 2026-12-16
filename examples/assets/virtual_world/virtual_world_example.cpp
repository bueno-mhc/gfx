/// @file virtual_world_example.cpp
/// @brief gfx_virtual_world_example: a world streamed in cells whose every piece of geometry is virtualized — the ground too —
///        and whose ground is colored by a virtual texture: no level-of-detail system of its own.
///
/// The world (asset_examples.virtual_world, cooked on the first run into `<content>/world.gfxpack` and `terrain.gfxpack`): cells
/// of 64 m, each with its terrain patch of a meter's grid and its relief (8192 triangles), rocks, trees and the village's walls,
/// every mesh virtualized geometry in pages of 16 KiB. The patches meet exactly at their borders at every level (the cooker
/// locks a mesh's open border). At run time a WorldStreamer loads the cells around the camera; activating a cell adds the
/// geometries it uses to a GeometryPageProvider (once: the shared rocks, trees and walls are added by the first cell using them,
/// removed with the last), and the cell is ACTIVE once they are drawable. Each frame a compute traversal chooses, over every
/// active instance, the clusters whose error is under a pixel and a half on screen from the pages resident, and asks for the
/// pages it lacks; the terrain's fragments sample the virtual texture and ask for its tiles. A far cell costs a few clusters and
/// its root pages, a near one the detail the screen shows — the cut is the level of detail, everywhere. A ResidencyGovernor
/// holds the streamer, both providers and the manager under one GPU budget.
///
///   gfx_virtual_world_example [common options: see asset_examples.application] [--cells <4..32>] [--detail <5..9>]
///                             [--texture-size <1024..32768>] [--speed <m/s>]
///
/// --script (frames of 1/60 s): loads around the village, looks at its walls from close up (the finest clusters drawn) and the
/// valley from high above (coarser clusters, far fewer triangles than the instances hold at full detail), flies a lap around the
/// world (no cell entered before it was active; geometries added and removed as cells come and go), puts the GPU under a budget
/// of half what it holds (the providers and the streamer give memory back) and lifts it, and checks that nothing failed.
import std;
import asset_examples.application;
import asset_examples.virtual_world;
import asset_examples.font;
import gfx.core.jobs;

namespace
{

namespace assets = gfx::assets;
using asset_examples::ExampleFrame;
using asset_examples::WorldView;

/// The flight: meters above the highest ground ahead, the camera's pitch, the turn's length at the loop's corners.
constexpr float FLIGHT_CLEARANCE = 26.0F;
constexpr float FLIGHT_PITCH = -0.20F;
constexpr float TURN_LENGTH = 80.0F;

/// Under --script, a frame's simulated seconds (the flight and the phases count frames).
constexpr double SCRIPT_FRAME_SECONDS = 1.0 / 60.0;

/// A closed path around the world's middle (a square with rounded corners), followed at a speed.
class LoopPath
{
public:
    explicit LoopPath(float extent)
    {
        const float reach = extent * 0.30F;
        m_points = {{-reach, -reach}, {reach, -reach}, {reach, reach}, {-reach, reach}};
        for (std::size_t index = 0; index < m_points.size(); ++index)
        {
            const auto& [ax, az] = m_points[index];
            const auto& [bx, bz] = m_points[(index + 1) % m_points.size()];
            m_lengths.push_back(std::hypot(bx - ax, bz - az));
        }
        m_length = std::accumulate(m_lengths.begin(), m_lengths.end(), 0.0F);
    }

    [[nodiscard]] auto length() const noexcept -> float
    {
        return m_length;
    }

    /// Where it is @p along meters from its start (on the ground plane) and its direction there (blended near the corners).
    [[nodiscard]] auto at(double along) const -> std::pair<gfx::Vector3, gfx::Vector3>
    {
        double left = std::fmod(along, static_cast<double>(m_length));
        for (std::size_t index = 0;; index = (index + 1) % m_points.size())
        {
            if (left <= m_lengths[index])
            {
                const auto& [ax, az] = m_points[index];
                const auto& [bx, bz] = m_points[(index + 1) % m_points.size()];
                const auto& [cx, cz] = m_points[(index + 2) % m_points.size()];
                const float t = static_cast<float>(left) / m_lengths[index];
                const gfx::Vector3 here{.x = ax + (bx - ax) * t, .z = az + (bz - az) * t};
                const gfx::Vector3 direction = gfx::normalized(gfx::Vector3{.x = bx - ax, .z = bz - az});
                const gfx::Vector3 next = gfx::normalized(gfx::Vector3{.x = cx - bx, .z = cz - bz});
                const float turn = std::clamp((static_cast<float>(left) - (m_lengths[index] - TURN_LENGTH)) / TURN_LENGTH, 0.0F, 1.0F) * 0.5F;
                return {here, gfx::normalized(direction * (1.0F - turn) + next * turn)};
            }
            left -= m_lengths[index];
        }
    }

private:
    std::vector<std::array<float, 2>> m_points{};
    std::vector<float> m_lengths{};
    float m_length = 0.0F;
};

/// The yaw that looks along @p direction (forward is -Z at yaw 0).
auto
yaw_of(gfx::Vector3 direction) -> float
{
    return std::atan2(-direction.x, -direction.z);
}

auto
mib(std::uint64_t bytes) -> double
{
    return static_cast<double>(bytes) / (1024.0 * 1024.0);
}

enum class Phase : std::uint8_t
{
    LOADING, ///< Until the village's cells are active and the texture READY.
    CLOSE,   ///< Looking at the alley's wall from a few meters.
    HIGH,    ///< Looking down on the valley from high above.
    LAP,     ///< Flying around the world.
    BUDGET,  ///< Under a GPU budget of half what is held.
    RELEASE, ///< The budget lifted.
    DONE,
};

struct Example
{
    asset_examples::ExampleApplication& app;
    asset_examples::VirtualWorldContent content;
    gfx::ThreadJobScheduler jobs;
    asset_examples::VirtualWorld world;
    LoopPath loop;

    // The flight and the HUD's controls.
    bool flying = false;
    float speed = 40.0F;
    double along = 0.0;
    float height = 0.0F; ///< The flight's height, eased.
    gfx::Vector3 last_eye{};
    std::size_t view = 0;
    float pixel_error = 1.5F;
    bool frozen = false;
    bool budgeted = false;
    float budget_mebibytes = 96.0F;
    std::deque<float> triangle_history{};

    // The script.
    Phase phase = Phase::LOADING;
    std::uint64_t phase_frame = 0;
    std::uint64_t frames = 0;
    double close_level = 0.0;
    double lap_along = 0.0;
    std::uint64_t activated_before = 0;
    std::uint64_t deactivated_before = 0;
    std::uint64_t added_before = 0;
    std::uint64_t removed_before = 0;
    std::uint64_t held_before = 0;
    std::uint64_t done_frames = 0;

    Example(asset_examples::ExampleApplication& application,
            const std::filesystem::path& root,
            asset_examples::VirtualWorldContent prepared,
            float flight_speed)
        : app{application}
        , content{std::move(prepared)}
        , jobs{std::clamp(std::thread::hardware_concurrency() / 2, 2U, 8U)}
        , world{{.device = &application.device(), .color_format = application.color_format(), .content = root, .prepared = &content, .jobs = &jobs}}
        , loop{content.plan.extent}
        , speed{flight_speed}
    {
        // Start looking at the village from its plaza's side.
        const gfx::Vector3 village = content.plan.village;
        app.aim(village + gfx::Vector3{.y = 2.0F}, 60.0F, 0.6F, -0.35F);
        last_eye = app.camera().position();
    }

    /// The highest ground under the next stretch of the flight (the camera stays above it).
    [[nodiscard]] auto ground_ahead(double at) const -> float
    {
        float highest = asset_examples::WATER_LEVEL;
        for (const double ahead : {0.0, 40.0, 90.0, 150.0})
        {
            const auto [point, direction] = loop.at(at + ahead);
            static_cast<void>(direction);
            highest = std::max(highest, asset_examples::ground_height(point.x, point.z));
        }
        return highest;
    }

    auto update(const ExampleFrame& frame,
                gfx::ui::UiFrame& ui) -> bool
    {
        const bool script = app.options().script;
        const double step = script ? SCRIPT_FRAME_SECONDS : static_cast<double>(frame.seconds);
        if (flying)
        {
            along += speed * step;
            const auto [ground, direction] = loop.at(along);
            const float wanted = ground_ahead(along) + FLIGHT_CLEARANCE;
            height = height == 0.0F ? wanted : height + (wanted - height) * std::min(1.0F, static_cast<float>(step) * 1.5F);
            app.place(gfx::Vector3{.x = ground.x, .y = height, .z = ground.z}, yaw_of(direction), FLIGHT_PITCH);
        }
        const gfx::Vector3 eye = app.camera().position();
        const gfx::Vector3 velocity = (eye - last_eye) * static_cast<float>(1.0 / std::max(step, 1.0e-3));
        last_eye = eye;
        world.update(frame.index, eye, velocity, app.camera().forward());
        if (script)
        {
            advance_script();
        }
        interface(ui);
        ++frames;
        return phase != Phase::DONE || done_frames++ < 30;
    }

    void advance_script();
    void interface(gfx::ui::UiFrame& ui);

    void enter(Phase next)
    {
        phase = next;
        phase_frame = frames;
    }

    [[nodiscard]] auto in_phase() const noexcept -> std::uint64_t
    {
        return frames - phase_frame;
    }

    [[nodiscard]] auto held() const -> std::uint64_t
    {
        const assets::VirtualTextureProvider* textures = world.textures();
        return world.geometry().statistics().resident_bytes + (textures != nullptr ? textures->statistics().resident_bytes : 0);
    }
};

void
Example::advance_script()
{
    asset_examples::ScriptChecks& checks = app.checks();
    const assets::WorldStreamer* streamer = world.streamer();
    const asset_examples::TraversalCounts& counts = world.clusters().counts();
    const asset_examples::VirtualWorldStatistics statistics = world.statistics();
    const gfx::Vector3 village = content.plan.village;
    switch (phase)
    {
        case Phase::LOADING:
            if (world.ready() && world.active_at(village) && in_phase() > 30)
            {
                checks.check(true, std::format("the world loaded around the village in {} frames: {} cells active, {} geometries streamed", in_phase(),
                                               streamer->statistics().cells[std::to_underlying(assets::WorldCellState::ACTIVE)], statistics.geometries));
                // A few meters from the alley's north wall, looking at it.
                const gfx::Vector3 wall = content.plan.alley_start + gfx::Vector3{.x = 10.0F, .z = 0.0F};
                app.place(gfx::Vector3{.x = wall.x, .y = asset_examples::ground_height(wall.x, wall.z) + 1.7F, .z = wall.z}, 0.0F, 0.0F);
                enter(Phase::CLOSE);
            }
            else if (in_phase() > 1800)
            {
                checks.check(false, "the world loaded around the village within 1800 frames");
                enter(Phase::DONE);
            }
            break;
        case Phase::CLOSE:
            if (in_phase() == 150)
            {
                close_level = counts.mean_level();
                checks.check(counts.level_triangles[0] > 0 && !counts.overflowed,
                             std::format("close to the wall the finest clusters are drawn: {} triangles of level 0 of {} ({:.2f} on average)", counts.level_triangles[0],
                                         counts.triangles, close_level));
                // High above the village, looking down the valley.
                app.place(village + gfx::Vector3{.y = 420.0F}, 0.8F, -1.0F);
                enter(Phase::HIGH);
            }
            break;
        case Phase::HIGH:
            if (in_phase() == 180)
            {
                const double level = counts.mean_level();
                checks.check(level > close_level + 0.5, std::format("from high above coarser clusters are drawn: level {:.2f} on average, {:.2f} close up", level, close_level));
                checks.check(counts.triangles > 0 && static_cast<double>(counts.triangles) < 0.25 * static_cast<double>(statistics.full_triangles),
                             std::format("{} triangles drawn for {} instances holding {} at full detail ({:.1f} %)", counts.triangles, statistics.instances,
                                         statistics.full_triangles, 100.0 * static_cast<double>(counts.triangles) / static_cast<double>(std::max<std::uint64_t>(statistics.full_triangles, 1))));
                activated_before = streamer->statistics().activated;
                deactivated_before = streamer->statistics().deactivated;
                added_before = statistics.geometries_added;
                removed_before = statistics.geometries_removed;
                speed = 120.0F;
                along = 0.0;
                height = 0.0F;
                flying = true;
                lap_along = 0.0;
                const auto [start, direction] = loop.at(0.0);
                world.fast_travel(start + gfx::Vector3{.y = ground_ahead(0.0) + FLIGHT_CLEARANCE});
                enter(Phase::LAP);
            }
            break;
        case Phase::LAP:
            if (along >= loop.length())
            {
                const assets::WorldStreamerStatistics streamed = streamer->statistics();
                checks.check(streamed.entered_not_ready == 0, std::format("no cell was entered before it was active ({} entries)", streamed.entered_not_ready));
                checks.check(streamed.activated > activated_before && streamed.deactivated > deactivated_before,
                             std::format("cells came and went around the lap: {} activated, {} deactivated", streamed.activated - activated_before,
                                         streamed.deactivated - deactivated_before));
                checks.check(statistics.geometries_added > added_before && statistics.geometries_removed > removed_before,
                             std::format("geometries were added and removed as cells came and went: {} added, {} removed, {} streamed now",
                                         statistics.geometries_added - added_before, statistics.geometries_removed - removed_before, statistics.geometries));
                checks.check(!counts.overflowed, "the traversal's lists held every cut");
                flying = false;
                held_before = held();
                world.governor().set_budget(assets::MemoryTier::GPU, held_before / 2);
                enter(Phase::BUDGET);
            }
            else if (in_phase() > 20000)
            {
                checks.check(false, "the lap ended within 20000 frames");
                enter(Phase::DONE);
            }
            break;
        case Phase::BUDGET:
            if (in_phase() == 300)
            {
                const assets::VirtualTextureProvider* textures = world.textures();
                const std::uint32_t lod_bias = world.geometry().statistics().lod_bias;
                const std::uint32_t mip_bias = textures != nullptr ? textures->statistics().mip_bias : 0;
                checks.check(held() < held_before,
                             std::format("under a budget of {:.1f} MiB the providers hold {:.1f} MiB ({:.1f} before; geometry bias {}, texture bias {}, radii {:.2f})",
                                         mib(held_before / 2), mib(held()), mib(held_before), lod_bias, mip_bias, streamer->statistics().radius_factor));
                world.governor().set_budget(assets::MemoryTier::GPU, 0);
                enter(Phase::RELEASE);
            }
            break;
        case Phase::RELEASE:
        {
            const assets::VirtualTextureProvider* textures = world.textures();
            const bool relaxed = world.geometry().statistics().lod_bias == 0 && (textures == nullptr || textures->statistics().mip_bias == 0);
            if (relaxed && in_phase() > 30)
            {
                checks.check(true, std::format("with the budget lifted the biases came back to 0 in {} frames", in_phase()));
                const std::uint64_t failures = world.geometry().statistics().total_failures + (textures != nullptr ? textures->statistics().total_failures : 0);
                checks.check(failures == 0 && world.manager().statistics().failed == 0, std::format("nothing failed to load ({} reads failed)", failures));
                enter(Phase::DONE);
            }
            else if (in_phase() > 1500)
            {
                checks.check(false, "the biases came back to 0 within 1500 frames of the budget's lifting");
                enter(Phase::DONE);
            }
            break;
        }
        case Phase::DONE:
            break;
    }
}

void
Example::interface(gfx::ui::UiFrame& ui)
{
    ui.set_next_window_position({.x = 12.0F, .y = 12.0F}, gfx::ui::UiCondition::ONCE);
    ui.set_next_window_background_alpha(0.85F);
    if (ui.begin_window("Virtual world", gfx::ui::UiWindowFlag::ALWAYS_AUTO_RESIZE))
    {
        const asset_examples::WorldPlan& plan = content.plan;
        ui.text("{0} x {0} cells of {1:.0f} m, {2} instances, {3:.1f} M triangles", plan.cells, asset_examples::WORLD_CELL_SIZE, content.instances,
                static_cast<double>(content.triangles) / 1.0e6);
        ui.text("({} rocks, {} trees, {} walls); pack {:.1f} MiB", plan.rocks, plan.trees, plan.walls, mib(content.world.bytes));
        const assets::WorldStreamer* streamer = world.streamer();
        if (streamer == nullptr)
        {
            ui.text("Loading the world...");
        }
        else
        {
            const asset_examples::VirtualWorldStatistics statistics = world.statistics();
            const asset_examples::TraversalCounts& counts = world.clusters().counts();
            if (ui.collapsing_header("Cells", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                asset_examples::draw_cell_map(ui, world, app.camera().position(), app.camera().forward(), 168.0F);
                const assets::WorldStreamerStatistics streamed = streamer->statistics();
                ui.text("Entered early: {}; to ACTIVE {:.0f} ms", streamed.entered_not_ready, std::chrono::duration<double, std::milli>(streamed.to_active.p50).count());
            }
            if (ui.collapsing_header("Clusters", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                ui.text("{} instances: {} patches, {} rocks, {} trees, {} walls", statistics.instances, statistics.pieces[0], statistics.pieces[1],
                        statistics.pieces[3], statistics.pieces[4]);
                ui.text("{} clusters, {:.2f} M of {:.1f} M triangles ({:.1f} %)", counts.clusters, static_cast<double>(counts.triangles) / 1.0e6,
                        static_cast<double>(statistics.full_triangles) / 1.0e6,
                        100.0 * static_cast<double>(counts.triangles) / static_cast<double>(std::max<std::uint64_t>(statistics.full_triangles, 1)));
                ui.text("Mean level {:.2f}; {} nodes, {} groups{}", counts.mean_level(), counts.nodes, counts.groups, counts.overflowed ? " (lists full!)" : "");
                triangle_history.push_back(static_cast<float>(counts.triangles) / 1.0e6F);
                if (triangle_history.size() > 240)
                {
                    triangle_history.pop_front();
                }
                const std::vector<float> history{triangle_history.begin(), triangle_history.end()};
                ui.plot_lines("M triangles", history, {.minimum = 0.0F});
            }
            if (ui.collapsing_header("Streaming"))
            {
                const assets::GeometryStreamingStatistics geometry = world.geometry().statistics();
                ui.text("Geometries: {} ({} added, {} removed)", statistics.geometries, statistics.geometries_added, statistics.geometries_removed);
                ui.text("Pages: {} ({:.1f} MiB), heads {:.1f} MiB", geometry.resident_pages, mib(geometry.resident_bytes), mib(geometry.head_bytes));
                ui.text("  {} missing, {} loading, bias {}, hits {:.1f} %", geometry.misses, geometry.loads_in_flight, geometry.lod_bias, 100.0 * geometry.hit_rate());
                if (const assets::VirtualTextureProvider* textures = world.textures(); textures != nullptr)
                {
                    const assets::VirtualTextureStatistics texture = textures->statistics();
                    ui.text("Tiles: {} ({:.1f} MiB), {} missing, bias {}, hits {:.1f} %", texture.resident_tiles, mib(texture.resident_bytes), texture.misses,
                            texture.mip_bias, 100.0 * texture.hit_rate());
                }
                ui.text("Manager: {:.1f} MiB GPU, {} assets", mib(world.manager().usage(assets::MemoryTier::GPU)), world.manager().statistics().live_assets);
            }
            if (ui.collapsing_header("Controls", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                ui.combo("View", view, asset_examples::WORLD_VIEW_NAMES);
                ui.slider("Pixel error", pixel_error, 0.5F, 16.0F, "{:.1f}");
                ui.checkbox("Freeze the cut", frozen);
                if (ui.checkbox("Fly around the world", flying) && flying)
                {
                    height = 0.0F;
                }
                ui.slider("Speed (m/s)", speed, 5.0F, 400.0F, "{:.0f}");
                const assets::FastTravelProgress travel = streamer->fast_travel_progress();
                if (travel.travelling)
                {
                    ui.progress_bar(travel.total == 0 ? 0.0F : static_cast<float>(travel.active) / static_cast<float>(travel.total), {.x = 300.0F},
                                    std::format("fast travel: {} / {} cells", travel.active, travel.total));
                }
                else if (ui.button("Fast travel to the village"))
                {
                    flying = false;
                    world.fast_travel(content.plan.village);
                    app.aim(content.plan.village + gfx::Vector3{.y = 2.0F}, 60.0F, 0.6F, -0.35F);
                }
                if (ui.checkbox("GPU budget", budgeted))
                {
                    world.governor().set_budget(assets::MemoryTier::GPU, budgeted ? static_cast<std::uint64_t>(budget_mebibytes * 1024.0F * 1024.0F) : 0);
                }
                if (ui.slider("MiB", budget_mebibytes, 8.0F, 512.0F, "{:.0f}") && budgeted)
                {
                    world.governor().set_budget(assets::MemoryTier::GPU, static_cast<std::uint64_t>(budget_mebibytes * 1024.0F * 1024.0F));
                }
                ui.text("Right drag turns, middle pans, wheel zooms;");
                ui.text("F flies (W A S D, Q E).");
            }
        }
    }
    ui.end_window();
}

/// --name <value> as a number within [low, high] (fallback when absent).
auto
number_option(std::vector<std::string>& extra,
              std::string_view name,
              std::uint32_t fallback,
              std::uint32_t low,
              std::uint32_t high) -> std::uint32_t
{
    if (const std::optional<std::string> text = asset_examples::take_option(extra, name))
    {
        std::uint32_t value = 0;
        const auto [end, error] = std::from_chars(text->data(), text->data() + text->size(), value);
        if (error != std::errc{} || end != text->data() + text->size() || value < low || value > high)
        {
            throw std::invalid_argument{std::format("{} takes a number from {} to {}", name, low, high)};
        }
        return value;
    }
    return fallback;
}

} // namespace

auto
main(int argc,
     char** argv) -> int
{
    try
    {
        const std::expected<asset_examples::ExampleOptions, std::string> options =
            asset_examples::parse_example_options(std::span{argv, static_cast<std::size_t>(argc)}, GFX_ASSET_EXAMPLE_CONTENT);
        if (!options)
        {
            std::println(std::cerr, "{}", options.error());
            return 2;
        }
        asset_examples::ExampleOptions parsed = *options;
        asset_examples::VirtualWorldSettings settings{.regenerate = parsed.regenerate};
        settings.cells = number_option(parsed.extra, "--cells", 16, 4, 32);
        settings.detail = number_option(parsed.extra, "--detail", 7, 5, 9);
        settings.texture_size = number_option(parsed.extra, "--texture-size", 8192, 1024, 32768);
        const float speed = static_cast<float>(number_option(parsed.extra, "--speed", 40, 1, 1000));
        if (!parsed.extra.empty())
        {
            std::println(std::cerr, "unknown argument '{}'", parsed.extra.front());
            return 2;
        }
        const std::filesystem::path root = parsed.content;
        gfx::ThreadJobScheduler cook_jobs{std::max(std::thread::hardware_concurrency(), 2U)};
        asset_examples::VirtualWorldContent content = asset_examples::prepare_virtual_world(root, settings, cook_jobs);

        asset_examples::ExampleApplication app{{.title = "gfx virtual world",
                                                .font = asset_examples::example_font,
                                                .font_size = 13.0F,
                                                .orbit = {.distance = 60.0F, .maximum_distance = 2000.0F},
                                                .fly_speed = 30.0F,
                                                .background = {0.50F, 0.60F, 0.72F, 1.0F}},
                                               std::move(parsed)};
        Example example{app, root, std::move(content), speed};
        return app.run({.update = [&](const ExampleFrame& frame, gfx::ui::UiFrame& ui) { return example.update(frame, ui); },
                        .prepare = [&](gfx::GraphicsRecorder& recorder, const ExampleFrame& frame) {
                            example.world.prepare(recorder, frame, app.camera(), {.pixel_error = example.pixel_error, .frozen = example.frozen});
                        },
                        .draw = [&](gfx::RenderingCommands& commands, const ExampleFrame& frame) {
                            example.world.draw(commands, frame, static_cast<WorldView>(example.view));
                        },
                        .finish = [&](gfx::GraphicsRecorder& recorder, const ExampleFrame& frame) { example.world.finish(recorder, frame); },
                        .synchronize = [&](const ExampleFrame&, std::vector<gfx::TimelineSemaphoreWait>& waits, std::vector<gfx::TimelineSemaphoreSignal>&) {
                            example.world.synchronize(waits);
                        },
                        .summary = [&] {
                            const double rate = app.options().frame_rate.value_or(0.0);
                            asset_examples::print_resolve_latency("geometry pages", example.world.geometry().statistics(), rate);
                            if (example.world.textures() != nullptr)
                            {
                                asset_examples::print_resolve_latency("texture tiles", example.world.textures()->statistics(), rate);
                            }
                        }});
    }
    catch (const asset_examples::ExampleSkipped& skipped)
    {
        std::println(std::cerr, "skipped: {}", skipped.what());
        return 77;
    }
    catch (const std::exception& error)
    {
        std::println(std::cerr, "error: {}", error.what());
        return 1;
    }
}
