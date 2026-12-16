/// @file virtual_texture_example.cpp
/// @brief gfx_virtual_texture_example: a terrain 2 km across colored by one virtual texture streamed tile by tile.
///
/// On its first run the example cooks a virtual texture (8192 x 8192 texels by default: a quarter meter each) from a tiled
/// image source that makes the terrain's colors row by row — water, sand, grass, rock by slope, snow by height, paths, a survey
/// grid, the hills' shading baked in — straight into a pack (the tile data stored uncompressed, each tile compressed alone);
/// the cooker never holds the image, only a few tile rows of each level. The AssetManager loads the texture's head from the
/// pack, and a VirtualTextureProvider streams its tiles into a pool on the GPU with a page table the terrain's fragment shader
/// reads (gfx/assets/virtual_texture.glsl): a tile not yet resident is sampled from its finest resident ancestor, so nothing
/// waits. One pixel of each 8 x 8 square a frame writes the tile it wanted into a feedback buffer, read back two frames later
/// (VirtualTextureFeedbackReadback) and turned into loads, coarse to fine, on jobs. The HUD shows the residency, the feedback's
/// hits and misses, the uploads and evictions, the page table's copies and the mip bias; a GPU budget on a ResidencyGovernor
/// puts the provider under pressure (it evicts and raises the mip bias, and grows back once the pressure is gone). Views show
/// the level each pixel reads and where it falls back to a coarser one.
///
///   gfx_virtual_texture_example [common options: see asset_examples.application] [--texture-size <texels>] [--grid <cells>]
///                               [--encoding bc1|bc7]
///
/// --script flies over the terrain: the overview, then a low flight, then a budget that forces the mip bias up, then the budget
/// lifted; it checks that every tile the view wants becomes resident each time, that the level the low view wants is the
/// finest, and that the pressure evicts and raises the bias and lifting it brings the bias back to 0.
import std;
import asset_examples.application;
import asset_examples.content;
import asset_examples.font;
import asset_examples.terrain;
import gfx.core.jobs;

namespace
{

namespace assets = gfx::assets;
using namespace gfx::assets::literals;
using asset_examples::ExampleFrame;
using asset_examples::surface_height;
using asset_examples::TERRAIN_GUID;
using asset_examples::TERRAIN_SIZE;
using asset_examples::TerrainContent;
using asset_examples::TerrainRenderer;
using asset_examples::TerrainView;

/// Frames in flight of the feedback buffers (the application's).
constexpr std::uint32_t FEEDBACK_FRAMES = asset_examples::FRAMES_IN_FLIGHT;

/// Feedback entries a frame's shaders write at most (one pixel of each 8 x 8 square: 64 800 at 3840 x 2160).
constexpr std::uint32_t FEEDBACK_CAPACITY = 1U << 16U;

// ================================================================================================= The example

/// The scripted run's phases.
enum class Phase : std::uint8_t
{
    LOADING,   ///< Until the texture is READY (its tail resident in every page-table copy).
    OVERVIEW,  ///< High above: until every tile the view wants is resident.
    FLIGHT,    ///< A low flight across the terrain (a fixed number of frames).
    SETTLE,    ///< Hovering where the flight ended: until every tile the view wants is resident.
    PRESSURE,  ///< A GPU budget a third of what is resident: until the provider evicted and raised the mip bias.
    RELAX,     ///< The budget lifted: until the bias is back to 0 and every tile wanted is resident again.
    DONE,      ///< A few more frames.
};

/// Frames of the low flight.
constexpr std::uint64_t FLIGHT_FRAMES = 360;

/// Values kept for the HUD's plots.
constexpr std::size_t PLOT_HISTORY = 240;

/// Everything the example runs.
struct Example
{
    asset_examples::ExampleApplication& app;
    TerrainContent content;
    std::uint32_t grid;
    gfx::ThreadJobScheduler jobs;
    asset_examples::MountedPack pack;
    assets::AssetManager manager;
    assets::GraphicsGpuSink sink;
    assets::ResidencyGovernor governor;
    assets::VirtualTextureFeedbackReadback feedback;
    std::optional<assets::VirtualTextureProvider> provider{};
    TerrainRenderer renderer;

    assets::AssetReference<assets::VirtualTextureAsset> head{};
    assets::VirtualTextureHandle texture{};
    std::uint32_t texture_index = 0;
    std::uint64_t pumps = 0;
    std::optional<std::uint64_t> first_feedback_frame{};
    double ready_at = -1.0;

    // The HUD's controls.
    std::size_t view = 0;
    bool write_feedback = true;
    bool budgeted = false;
    float budget_mebibytes = 4.0F;

    // What the last frames read back and did.
    std::uint32_t feedback_appended = 0;
    std::uint64_t feedback_overflows = 0;
    std::uint32_t finest_wanted = assets::MAXIMUM_VIRTUAL_TEXTURE_LEVELS;
    std::deque<float> misses_history{};
    std::deque<float> resident_history{};

    // The script.
    Phase phase = Phase::LOADING;
    double phase_started = 0.0;
    std::uint64_t phase_frame = 0;
    std::uint32_t flight_misses = 0;
    std::uint64_t budget_bytes = 0;
    std::uint64_t done_frames = 0;

    Example(asset_examples::ExampleApplication& application,
            const std::filesystem::path& root,
            TerrainContent cooked,
            std::uint32_t cells)
        : app{application}
        , content{cooked}
        , grid{cells}
        , jobs{std::clamp(std::thread::hardware_concurrency() / 2, 2U, 8U)}
        , pack{root / "terrain.gfxpack"}
        , manager{{.source = &pack.source(), .jobs = &jobs}}
        , sink{{.device = &application.device(), .queue_type = gfx::QueueType::TRANSFER, .frames_in_flight = FEEDBACK_FRAMES, .debug_name = "virtual texture"}}
        , governor{assets::ResidencyGovernorDescription{}}
        , feedback{{.device = &application.device(), .capacity = FEEDBACK_CAPACITY, .frames_in_flight = FEEDBACK_FRAMES, .debug_name = "terrain feedback"}}
        , renderer{application.device(), application.color_format()}
    {
        // The head through the asset manager (no GPU part: the provider makes the pools and page tables).
        manager.register_type<assets::VirtualTextureAsset>();
        head = manager.request<assets::VirtualTextureAsset>(TERRAIN_GUID, {.priority = assets::RequestPriority::HIGH});
    }

    /// The provider, once the head is READY: a pool for the texture's tile size and format, the texture added.
    void start_streaming()
    {
        const assets::VirtualTextureView& view_of_head = manager.get(head).view;
        provider.emplace(assets::VirtualTextureProviderDescription{
            .filesystem = &pack.filesystem(),
            .sink = &sink,
            .scheduler = &jobs,
            .pools = {{.tile_size = view_of_head.tile_size(), .formats = {view_of_head.layer(0).format}}},
            .maximum_textures = 4,
            .page_table_entries = std::max(view_of_head.tile_count(), 1024U),
            .name = "terrain"});
        governor.add(*provider);
        const std::expected<assets::VirtualTextureHandle, assets::AssetError> added = provider->add_texture(view_of_head);
        if (!added)
        {
            throw std::runtime_error{std::format("the terrain's texture cannot stream: {}", added.error().message)};
        }
        texture = *added;
        texture_index = provider->information(texture)->index;
    }

    /// The frame before the GPU's: the head's load, the script, the HUD.
    auto update(const ExampleFrame& frame,
                gfx::ui::UiFrame& ui) -> bool
    {
        manager.pump(++pumps);
        manager.pump(++pumps);
        if (!provider && manager.state(head) == assets::AssetState::READY)
        {
            start_streaming();
        }
        if (provider && ready_at < 0.0 && provider->state(texture) == assets::VirtualTextureState::READY)
        {
            ready_at = frame.time;
        }
        if (app.options().script)
        {
            advance_script(frame);
        }
        interface(ui);
        return phase != Phase::DONE || done_frames++ < 30;
    }

    /// Before the scene's pass: the feedback of the frame FRAMES_IN_FLIGHT ago (it completed: the frame timeline waited for
    /// it) given to the provider, the governor's pressure, the provider's update (its loads, uploads and this frame's page-table
    /// copy), this frame's feedback buffer cleared.
    void prepare(gfx::GraphicsRecorder& recorder,
                 const ExampleFrame& frame)
    {
        if (!provider)
        {
            return;
        }
        if (first_feedback_frame && frame.gpu_frame >= *first_feedback_frame + FEEDBACK_FRAMES)
        {
            const std::uint64_t read = frame.gpu_frame - FEEDBACK_FRAMES;
            const std::span<const assets::VirtualTextureFeedback> entries = feedback.entries(read);
            feedback_appended = feedback.appended(read);
            feedback_overflows += feedback_appended > entries.size() ? 1U : 0U;
            finest_wanted = assets::MAXIMUM_VIRTUAL_TEXTURE_LEVELS;
            for (const assets::VirtualTextureFeedback entry : entries)
            {
                finest_wanted = std::min(finest_wanted, assets::virtual_texture_feedback_tile(entry).level);
            }
            provider->submit_feedback(entries);
        }
        static_cast<void>(governor.update());
        provider->update(frame.gpu_frame);
        feedback.record_reset(recorder, frame.gpu_frame);
        first_feedback_frame = first_feedback_frame.value_or(frame.gpu_frame);

        const assets::VirtualTextureStatistics& statistics = provider->statistics();
        const auto keep = [](std::deque<float>& history, float value) {
            history.push_back(value);
            if (history.size() > PLOT_HISTORY)
            {
                history.pop_front();
            }
        };
        keep(misses_history, static_cast<float>(statistics.misses));
        keep(resident_history, static_cast<float>(statistics.resident_tiles));
    }

    /// The terrain, once the provider streams.
    void draw(gfx::RenderingCommands& commands,
              const ExampleFrame& frame)
    {
        if (!provider)
        {
            return;
        }
        renderer.draw(commands, app.camera(),
                      {.table = sink.shader_index(provider->current_page_table()),
                       .texture = texture_index,
                       .feedback = feedback.shader_index(frame.gpu_frame),
                       .frame = frame.gpu_frame,
                       .grid = grid,
                       .view = static_cast<TerrainView>(view),
                       .write_feedback = write_feedback});
    }

    /// After the passes: this frame's feedback copied for the CPU.
    void finish(gfx::GraphicsRecorder& recorder,
                const ExampleFrame& frame)
    {
        if (provider)
        {
            feedback.record_readback(recorder, frame.gpu_frame);
        }
    }

    void advance_script(const ExampleFrame& frame);
    void interface(gfx::ui::UiFrame& ui);
};

/// The flight's camera at @p t in [0, 1]: from the west to the east of the terrain, 40 m above the ground, looking ahead and down.
auto
flight_pose(float t) -> std::pair<gfx::Vector3, float>
{
    const gfx::Vector3 from{.x = -700.0F, .z = -320.0F};
    const gfx::Vector3 to{.x = 520.0F, .z = 380.0F};
    const float x = std::lerp(from.x, to.x, t);
    const float z = std::lerp(from.z, to.z, t);
    // Higher where the ground ahead rises, so the camera never dips into a hill.
    float ground = surface_height(x, z);
    for (const float ahead : {10.0F, 25.0F, 50.0F})
    {
        ground = std::max(ground, surface_height(x + ahead * (to.x - from.x) / 1400.0F, z + ahead * (to.z - from.z) / 1400.0F));
    }
    const float yaw = std::atan2(-(to.x - from.x), -(to.z - from.z));
    return {gfx::Vector3{.x = x, .y = ground + 40.0F, .z = z}, yaw};
}

void
Example::advance_script(const ExampleFrame& frame)
{
    // Each phase waits for what it expects, within a time limit (paced by the window: generous); a phase that times out fails
    // its check and moves on.
    asset_examples::ScriptChecks& checks = app.checks();
    const double elapsed = frame.time - phase_started;
    const std::uint64_t frames = frame.index - phase_frame;
    const auto next = [&](Phase phase_now) {
        phase = phase_now;
        phase_started = frame.time;
        phase_frame = frame.index;
    };
    if (!provider)
    {
        if (elapsed > 120.0)
        {
            checks.check(false, std::format("the texture's head loads (state {})", manager.state(head)));
            next(Phase::DONE);
        }
        return;
    }
    const assets::VirtualTextureStatistics& statistics = provider->statistics();
    // Every tile the last feedback named is resident (in a frame that wrote feedback after a few updates of the phase).
    const bool settled = frames > 8 && statistics.unique_tiles > 0 && statistics.misses == 0;
    switch (phase)
    {
        case Phase::LOADING:
            if (provider->state(texture) == assets::VirtualTextureState::READY || elapsed > 120.0)
            {
                const std::optional<assets::VirtualTextureInformation> information = provider->information(texture);
                const assets::VirtualTextureView& view_of_head = manager.get(head).view;
                checks.check(provider->state(texture) == assets::VirtualTextureState::READY,
                             std::format("the texture is READY, its tail in every page-table copy ({:.0f} ms)", elapsed * 1000.0));
                checks.check(information && information->levels == view_of_head.level_count() && information->tiles == view_of_head.tile_count(),
                             std::format("{} levels, {} tiles, as the head says", view_of_head.level_count(), view_of_head.tile_count()));
                app.aim({.x = 0.0F, .y = 0.0F, .z = 0.0F}, 1700.0F, 0.6F, -0.85F);
                next(Phase::OVERVIEW);
            }
            break;
        case Phase::OVERVIEW:
            if (settled || elapsed > 60.0)
            {
                checks.check(settled, std::format("high above, every tile the view wants is resident after {} frames ({} tiles fed back)", frames,
                                                  statistics.unique_tiles));
                checks.check(statistics.total_uploaded > 1 && finest_wanted > 0,
                             std::format("{} tiles uploaded; the overview wants level {} at the finest, not 0", statistics.total_uploaded, finest_wanted));
                next(Phase::FLIGHT);
            }
            break;
        case Phase::FLIGHT:
        {
            const float t = static_cast<float>(frames) / static_cast<float>(FLIGHT_FRAMES);
            const auto [position, yaw] = flight_pose(std::min(t, 1.0F));
            app.place(position, yaw, -0.32F);
            flight_misses = std::max(flight_misses, statistics.misses);
            if (frames >= FLIGHT_FRAMES)
            {
                checks.check(statistics.total_uploaded > 0, std::format("the low flight streamed tiles in (at most {} tiles missing at a frame)", flight_misses));
                next(Phase::SETTLE);
            }
            break;
        }
        case Phase::SETTLE:
            if (settled || elapsed > 60.0)
            {
                checks.check(settled, std::format("hovering, every tile the view wants is resident after {} frames ({} tiles fed back)", frames,
                                                  statistics.unique_tiles));
                checks.check(finest_wanted == 0, std::format("the low view wants the finest level (level {})", finest_wanted));
                // A budget a third of what is resident: the governor's pressure on the provider.
                budget_bytes = std::max<std::uint64_t>(provider->usage(assets::MemoryTier::GPU) / 3, 1);
                budgeted = true;
                budget_mebibytes = static_cast<float>(budget_bytes) / (1024.0F * 1024.0F);
                governor.set_budget(assets::MemoryTier::GPU, budget_bytes);
                next(Phase::PRESSURE);
            }
            break;
        case Phase::PRESSURE:
        {
            const std::uint64_t held = provider->usage(assets::MemoryTier::GPU);
            if ((statistics.mip_bias > 0 && held <= budget_bytes && frames > 8) || elapsed > 60.0)
            {
                checks.check(statistics.mip_bias > 0, std::format("under a budget of {:.2f} MiB the mip bias went up to {}", budget_mebibytes, statistics.mip_bias));
                checks.check(held <= budget_bytes && statistics.total_evicted > 0,
                             std::format("tiles were evicted ({}): {:.2f} MiB held", statistics.total_evicted, static_cast<double>(held) / (1024.0 * 1024.0)));
                budgeted = false;
                governor.set_budget(assets::MemoryTier::GPU, 0);
                next(Phase::RELAX);
            }
            break;
        }
        case Phase::RELAX:
            if ((statistics.mip_bias == 0 && settled) || elapsed > 300.0)
            {
                checks.check(statistics.mip_bias == 0, std::format("the budget lifted, the mip bias is back to 0 after {} frames", frames));
                checks.check(settled && finest_wanted == 0, "every tile of the finest level the view wants is resident again");
                checks.check(statistics.total_failures == 0, std::format("no tile failed to load ({} uploaded, {} evicted)", statistics.total_uploaded,
                                                                         statistics.total_evicted));
                checks.check(feedback_overflows == 0, "no frame wrote more feedback than its buffer holds");
                next(Phase::DONE);
            }
            break;
        case Phase::DONE:
            break;
    }
}

void
Example::interface(gfx::ui::UiFrame& ui)
{
    // The HUD: the texture, the provider's residency and feedback, the controls.
    ui.set_next_window_position({.x = 12.0F, .y = 12.0F}, gfx::ui::UiCondition::ONCE);
    ui.set_next_window_background_alpha(0.85F);
    if (ui.begin_window("Virtual texture", gfx::ui::UiWindowFlag::ALWAYS_AUTO_RESIZE))
    {
        ui.text("Terrain {:.0f} m across, colored by one {} x {} texture ({:.2f} m a texel)", TERRAIN_SIZE, content.size, content.size,
                TERRAIN_SIZE / static_cast<float>(content.size));
        ui.text("Pack: {:.1f} MiB, {} tiles{}", static_cast<double>(content.pack_bytes) / (1024.0 * 1024.0), content.tiles,
                content.seconds > 0.0 ? std::format(" cooked in {:.1f} s (rows held at most {:.1f} MiB)", content.seconds,
                                                    static_cast<double>(content.peak_row_bytes) / (1024.0 * 1024.0))
                                      : std::string{" (cooked by an earlier run)"});
        if (!provider)
        {
            ui.text("Loading the head: {}", manager.state(head));
        }
        else
        {
            const assets::VirtualTextureView& view_of_head = manager.get(head).view;
            const assets::VirtualTextureStatistics& statistics = provider->statistics();
            ui.text("{} levels of {} texel tiles, {} format; {}{}", view_of_head.level_count(), view_of_head.tile_size(), view_of_head.layer(0).format,
                    provider->state(texture), ready_at >= 0.0 ? std::format(" after {:.0f} ms", ready_at * 1000.0) : std::string{});
            if (ui.collapsing_header("Residency", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                ui.progress_bar(statistics.capacity_tiles == 0 ? 0.0F : static_cast<float>(statistics.resident_tiles) / static_cast<float>(statistics.capacity_tiles),
                                {.x = 360.0F},
                                std::format("{} of {} slots, {:.1f} MiB", statistics.resident_tiles, statistics.capacity_tiles,
                                            static_cast<double>(statistics.resident_bytes) / (1024.0 * 1024.0)));
                ui.text("{} reads running, {} tiles waiting to load", statistics.loads_in_flight, statistics.requests);
                ui.text("This frame: {} uploaded, {} evicted, {} prefetched; in all {} uploaded, {} evicted, {} failed", statistics.tiles_uploaded,
                        statistics.tiles_evicted, statistics.prefetches_started, statistics.total_uploaded, statistics.total_evicted, statistics.total_failures);
                ui.text("Page table: {} copies of {:.1f} KiB, {:.1f} KiB written this frame", provider->copies(),
                        static_cast<double>(provider->page_table_words().size() * 4) / 1024.0, static_cast<double>(statistics.page_table_bytes) / 1024.0);
                ui.text("Mip bias: {}", statistics.mip_bias);
                const std::vector<float> resident{resident_history.begin(), resident_history.end()};
                ui.plot_lines("resident tiles", resident, {.minimum = 0.0F});
            }
            if (ui.collapsing_header("Feedback", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                ui.text("{} entries read back, {} distinct tiles: {} resident, {} missing", feedback_appended, statistics.unique_tiles, statistics.hits,
                        statistics.misses);
                ui.text("Hit rate over the run {:.1f} %; finest level wanted {}", statistics.hit_rate() * 100.0,
                        finest_wanted < assets::MAXIMUM_VIRTUAL_TEXTURE_LEVELS ? std::format("{}", finest_wanted) : std::string{"-"});
                ui.text("Tiles resident within {} updates of their first request (half), {} (95 %)", statistics.resolve_percentile(0.5),
                        statistics.resolve_percentile(0.95));
                const std::vector<float> misses{misses_history.begin(), misses_history.end()};
                ui.plot_lines("tiles missing", misses, {.minimum = 0.0F});
            }
            if (ui.collapsing_header("Controls", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                ui.combo("View", view, asset_examples::TERRAIN_VIEW_NAMES);
                ui.checkbox("Feedback (off: what is resident stays)", write_feedback);
                if (ui.checkbox("GPU budget", budgeted))
                {
                    governor.set_budget(assets::MemoryTier::GPU, budgeted ? static_cast<std::uint64_t>(budget_mebibytes * 1024.0F * 1024.0F) : 0);
                }
                if (ui.slider("MiB", budget_mebibytes, 0.25F, 16.0F, "{:.2f}") && budgeted)
                {
                    governor.set_budget(assets::MemoryTier::GPU, static_cast<std::uint64_t>(budget_mebibytes * 1024.0F * 1024.0F));
                }
                ui.text("Pressure: {}", governor.report().tier(assets::MemoryTier::GPU).pressure);
                ui.text_wrapped("Right drag turns, middle drag pans, the wheel zooms; F flies (W A S D, Q E).");
            }
        }
    }
    ui.end_window();
}

/// The value of --texture-size (a power of two, 1024 to 32768).
auto
texture_size_option(std::vector<std::string>& extra) -> std::uint32_t
{
    const std::optional<std::string> text = asset_examples::take_option(extra, "--texture-size");
    if (!text)
    {
        return 8192;
    }
    std::uint32_t size = 0;
    const auto parsed = std::from_chars(text->data(), text->data() + text->size(), size);
    if (parsed.ec != std::errc{} || !std::has_single_bit(size) || size < 1024 || size > 32768)
    {
        throw std::invalid_argument{std::format("--texture-size takes a power of two from 1024 to 32768, not '{}'", *text)};
    }
    return size;
}

} // namespace

auto
main(int argc,
     char** argv) -> int
{
    try
    {
        std::expected<asset_examples::ExampleOptions, std::string> options =
            asset_examples::parse_example_options(std::span<char* const>{argv, static_cast<std::size_t>(argc)}, GFX_ASSET_EXAMPLE_CONTENT);
        if (!options)
        {
            std::println(std::cerr, "{}", options.error());
            return 2;
        }
        TerrainContent content{.size = texture_size_option(options->extra)};
        std::uint32_t grid = 512;
        if (const std::optional<std::string> text = asset_examples::take_option(options->extra, "--grid"))
        {
            const auto parsed = std::from_chars(text->data(), text->data() + text->size(), grid);
            if (parsed.ec != std::errc{} || grid < 16 || grid > 2048)
            {
                std::println(std::cerr, "--grid takes 16 to 2048 cells, not '{}'", *text);
                return 2;
            }
        }
        if (const std::optional<std::string> encoding = asset_examples::take_option(options->extra, "--encoding"))
        {
            if (*encoding != "bc1" && *encoding != "bc7")
            {
                std::println(std::cerr, "--encoding takes bc1 or bc7, not '{}'", *encoding);
                return 2;
            }
            content.encoding = *encoding == "bc1" ? assets::TextureEncoding::BC1 : assets::TextureEncoding::BC7;
        }
        if (!options->extra.empty())
        {
            std::println(std::cerr, "unknown option '{}'", options->extra.front());
            return 2;
        }
        const std::filesystem::path root = options->content;
        {
            gfx::ThreadJobScheduler cook_jobs{std::clamp(std::thread::hardware_concurrency() / 2, 2U, 8U)};
            content = asset_examples::prepare_terrain_texture(root, content, options->regenerate, cook_jobs);
        }

        asset_examples::ExampleApplication app{{.title = "gfx virtual texture",
                                                .font = asset_examples::example_font,
                                                .font_size = 13.0F,
                                                .orbit = {.target = {.x = 0.0F, .y = 0.0F, .z = 0.0F},
                                                          .distance = 1700.0F,
                                                          .yaw = 0.6F,
                                                          .pitch = -0.85F,
                                                          .minimum_distance = 5.0F,
                                                          .maximum_distance = 6000.0F},
                                                .fly_speed = 60.0F},
                                               std::move(*options)};
        Example example{app, root, content, grid};
        return app.run({.update = [&](const ExampleFrame& frame, gfx::ui::UiFrame& ui) { return example.update(frame, ui); },
                        .prepare = [&](gfx::GraphicsRecorder& recorder, const ExampleFrame& frame) { example.prepare(recorder, frame); },
                        .draw = [&](gfx::RenderingCommands& commands, const ExampleFrame& frame) { example.draw(commands, frame); },
                        .finish = [&](gfx::GraphicsRecorder& recorder, const ExampleFrame& frame) { example.finish(recorder, frame); },
                        .synchronize = [&](const ExampleFrame&, std::vector<gfx::TimelineSemaphoreWait>& waits, std::vector<gfx::TimelineSemaphoreSignal>&)
                        { waits.push_back(example.sink.submissions_wait()); },
                        .summary = [&] {
                            asset_examples::print_resolve_latency("tiles", example.provider->statistics(), app.options().frame_rate.value_or(0.0));
                        }});
    }
    catch (const asset_examples::ExampleSkipped& skipped)
    {
        std::println("{}", skipped.what());
        return 77;
    }
    catch (const std::exception& error)
    {
        std::println(std::cerr, "gfx_virtual_texture_example: {}", error.what());
        return 1;
    }
}
