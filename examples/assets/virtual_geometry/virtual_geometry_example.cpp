/// @file virtual_geometry_example.cpp
/// @brief gfx_virtual_geometry_example: a field of high-polygon meshes drawn as clusters chosen on the GPU each frame, their
///        pages streamed by a GeometryPageProvider.
///
/// On its first run the example makes two meshes — a rock (a sphere displaced by noise, 1 048 576 triangles by default) and a
/// knot (a bumpy tube along a torus knot, 524 288 triangles) — and cooks each into virtualized geometry (cook_geometry():
/// clusters, groups simplified level by level, pages of whole groups, a hierarchy over them) written into a pack, the heads
/// compressed, the page data stored as it is. The AssetManager loads the heads; a GeometryPageProvider streams pages into a pool
/// of slots on the GPU with a page table. Each frame a compute traversal (gfx/assets/geometry.glsl, the CPU's decisions operation
/// for operation) walks every instance's hierarchy from the camera brought into the instance's coordinates, skips what the
/// frustum leaves out, reports the pages it wants as feedback, and lists the clusters to draw — from resident pages only: a group
/// whose page is missing is drawn from its coarser version, so there is never a hole — then one indirect draw pulls their
/// triangles from the pool. The feedback is read back two frames later and turned into loads on jobs. The HUD shows the clusters
/// and triangles drawn against the meshes' own, the residency, the feedback, the level-of-detail bias; views color clusters,
/// levels or pages; the level of detail and culling can be frozen to see them from elsewhere; a GPU budget puts the provider
/// under pressure (it evicts and coarsens the cut).
///
///   gfx_virtual_geometry_example [common options: see asset_examples.application] [--detail <4..9>] [--pixel-error <pixels>]
///
/// --script: the field from afar, then close to a rock, then a budget, then the budget lifted; checks that the pages wanted become
/// resident, that the triangles drawn stay a small share of the meshes' and grow close up, and that pressure coarsens the cut.
import std;
import asset_examples.application;
import asset_examples.content;
import asset_examples.font;
import asset_examples.clusters;
import gfx.core.jobs;

namespace
{

namespace assets = gfx::assets;
using namespace gfx::assets::literals;
using asset_examples::ExampleFrame;

/// Written into the content's stamp with the detail: content of another version is cooked again.
constexpr std::string_view CONTENT_VERSION = "virtual geometry 1";

constexpr assets::AssetGuid ROCK_GUID = "4e2a9c71-0b3d-4f58-a6e1-9d8c7b6a5f01"_guid;
constexpr assets::AssetGuid KNOT_GUID = "4e2a9c71-0b3d-4f58-a6e1-9d8c7b6a5f02"_guid;
constexpr std::array GEOMETRY_GUIDS{ROCK_GUID, KNOT_GUID};
constexpr std::array<std::string_view, 2> GEOMETRY_NAMES{"rock", "knot"};

/// The field: instances on a grid of this many a side, this far apart.
constexpr std::uint32_t FIELD_SIDE = 9;
constexpr float FIELD_SPACING = 14.0F;

/// Feedback entries a frame's traversal writes at most (each page once a frame).
constexpr std::uint32_t FEEDBACK_CAPACITY = 1U << 16U;

// ================================================================================================= The meshes

/// A mesh to cook.
using SourceMesh = asset_examples::GeneratedMesh;
using asset_examples::compute_normals;

/// A knot: a bumpy tube of @p around segments along a (2, 3) torus knot, @p sides around the tube (closed both ways).
auto
knot_mesh(std::uint32_t around,
          std::uint32_t sides) -> SourceMesh
{
    SourceMesh mesh;
    const auto curve = [](float t) {
        const float r = 2.0F + std::cos(3.0F * t);
        return std::array{r * std::cos(2.0F * t), std::sin(3.0F * t), r * std::sin(2.0F * t)};
    };
    for (std::uint32_t step = 0; step < around; ++step)
    {
        const float t = 2.0F * std::numbers::pi_v<float> * static_cast<float>(step) / static_cast<float>(around);
        const float h = 1e-3F;
        const auto p = curve(t);
        const auto ahead = curve(t + h);
        const auto behind = curve(t - h);
        std::array<float, 3> tangent{ahead[0] - behind[0], ahead[1] - behind[1], ahead[2] - behind[2]};
        std::array<float, 3> bend{ahead[0] - 2.0F * p[0] + behind[0], ahead[1] - 2.0F * p[1] + behind[1], ahead[2] - 2.0F * p[2] + behind[2]};
        const auto normalize = [](std::array<float, 3>& v) {
            const float length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            for (float& component : v)
            {
                component /= length;
            }
        };
        normalize(tangent);
        // The Frenet frame (the knot's curvature never vanishes): normal toward the bend, binormal across.
        const float along = bend[0] * tangent[0] + bend[1] * tangent[1] + bend[2] * tangent[2];
        std::array<float, 3> normal{bend[0] - along * tangent[0], bend[1] - along * tangent[1], bend[2] - along * tangent[2]};
        normalize(normal);
        const std::array<float, 3> binormal{tangent[1] * normal[2] - tangent[2] * normal[1], tangent[2] * normal[0] - tangent[0] * normal[2],
                                            tangent[0] * normal[1] - tangent[1] * normal[0]};
        for (std::uint32_t side = 0; side < sides; ++side)
        {
            const float angle = 2.0F * std::numbers::pi_v<float> * static_cast<float>(side) / static_cast<float>(sides);
            const float radius = 0.42F * (1.0F + 0.12F * std::sin(9.0F * angle) * std::sin(60.0F * t) + 0.05F * std::sin(240.0F * t + 3.0F * angle));
            const float c = std::cos(angle) * radius;
            const float s = std::sin(angle) * radius;
            mesh.positions.push_back({p[0] + c * normal[0] + s * binormal[0], p[1] + c * normal[1] + s * binormal[1], p[2] + c * normal[2] + s * binormal[2]});
            mesh.uvs.push_back({static_cast<float>(step) / static_cast<float>(around), static_cast<float>(side) / static_cast<float>(sides)});
        }
    }
    for (std::uint32_t step = 0; step < around; ++step)
    {
        for (std::uint32_t side = 0; side < sides; ++side)
        {
            const std::uint32_t a = step * sides + side;
            const std::uint32_t b = step * sides + (side + 1) % sides;
            const std::uint32_t c = ((step + 1) % around) * sides + side;
            const std::uint32_t d = ((step + 1) % around) * sides + (side + 1) % sides;
            mesh.indices.insert(mesh.indices.end(), {a, c, b, b, c, d});
        }
    }
    compute_normals(mesh);
    return mesh;
}

// ================================================================================================= The content

/// What the content holds and what cooking it did.
struct GeometryContent
{
    std::uint32_t detail = 9;                                  ///< The meshes' detail (triangles × 4 a step).
    std::array<std::uint64_t, 2> triangles{};                  ///< Each mesh's triangles.
    std::array<assets::GeometryCookStatistics, 2> statistics{}; ///< Each cook's (when cooked now).
    double seconds = 0.0;                                      ///< Cooking took (0: cooked by an earlier run).
    std::uint64_t pack_bytes = 0;
};

auto
content_key(const GeometryContent& content) -> std::string
{
    return std::format("{}, detail {}", CONTENT_VERSION, content.detail);
}

/// The rock and the knot of @p detail: the rock 2^(detail+1) × 2^detail quads, the knot 2^(detail+1) × 2^(detail-1).
auto
make_meshes(std::uint32_t detail) -> std::array<SourceMesh, 2>
{
    return {asset_examples::rock_mesh("rock", 2U << detail, 1U << detail), knot_mesh(2U << detail, 1U << (detail - 1))};
}

/// The pack of the two geometries, cooked when missing or of another detail (or when asked).
auto
prepare_content(const std::filesystem::path& root,
                GeometryContent content,
                bool regenerate,
                gfx::JobScheduler& jobs) -> GeometryContent
{
    const std::filesystem::path pack = root / "geometry.gfxpack";
    const std::filesystem::path stamp = root / "content_version.txt";
    std::string written{};
    std::string numbers{};
    if (std::ifstream file{stamp}; file)
    {
        std::getline(file, written);
        std::getline(file, numbers);
    }
    if (!regenerate && written == content_key(content) && std::filesystem::exists(pack))
    {
        std::istringstream line{numbers};
        line >> content.triangles[0] >> content.triangles[1];
        content.pack_bytes = std::filesystem::file_size(pack);
        std::println("geometry.gfxpack holds the meshes ({} bytes)", content.pack_bytes);
        return content;
    }
    std::println("making and cooking the meshes (detail {}) into {}", content.detail, asset_examples::path_text(pack));
    const auto start = std::chrono::steady_clock::now();
    std::filesystem::create_directories(root);
    assets::PackWriter writer{pack};
    std::array<SourceMesh, 2> meshes = make_meshes(content.detail);
    for (std::size_t index = 0; index < meshes.size(); ++index)
    {
        const SourceMesh& mesh = meshes[index];
        content.triangles[index] = mesh.indices.size() / 3;
        const std::array sources{assets::GeometryMeshSource{.positions = mesh.positions, .normals = mesh.normals, .uvs = mesh.uvs, .indices = mesh.indices}};
        const assets::AssetGuid pages_guid = assets::derive_asset_guid(GEOMETRY_GUIDS[index], assets::GEOMETRY_PAGES_KEY);
        std::expected<assets::CookedGeometry, assets::ImportError> cooked =
            assets::cook_geometry(sources, {}, assets::AssetKey{.guid = pages_guid}, &jobs, &content.statistics[index]);
        if (!cooked)
        {
            throw std::runtime_error{std::format("the {} did not cook: {}", GEOMETRY_NAMES[index], cooked.error().message)};
        }
        std::println("  {}: {} triangles, {} clusters in {} levels, {} pages", GEOMETRY_NAMES[index], content.triangles[index],
                     content.statistics[index].clusters, content.statistics[index].levels, content.statistics[index].pages);
        // The head compressed whole; the page data stored as it is (the provider reads pages by ranges).
        writer.add(assets::PackEntryDescription{.guid = GEOMETRY_GUIDS[index],
                                                .type = assets::AssetTypeId::from_name(assets::GEOMETRY_ASSET_TYPE_NAME),
                                                .version = assets::GEOMETRY_FORMAT_VERSION,
                                                .path = GEOMETRY_NAMES[index],
                                                .bytes = cooked->head});
        writer.add(assets::PackEntryDescription{.guid = pages_guid,
                                                .type = assets::AssetTypeId::from_name(assets::GEOMETRY_PAGES_TYPE_NAME),
                                                .version = assets::GEOMETRY_FORMAT_VERSION,
                                                .compression = assets::CompressionKind::NONE,
                                                .bytes = cooked->pages});
    }
    static_cast<void>(writer.finish());
    content.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    content.pack_bytes = std::filesystem::file_size(pack);
    asset_examples::write_file(stamp, std::format("{}\n{} {}\n", content_key(content), content.triangles[0], content.triangles[1]));
    std::println("cooked in {:.2f} s ({} bytes)", content.seconds, content.pack_bytes);
    return content;
}

// ================================================================================================= The example

enum class Phase : std::uint8_t
{
    LOADING,   ///< Until both geometries are READY (their root pages resident in every copy).
    AFAR,      ///< The field from afar: until every page wanted is resident.
    CLOSE,     ///< Close to a rock: until every page wanted is resident.
    PRESSURE,  ///< A GPU budget half of what is resident: until the bias went up and the pool holds less.
    RELAX,     ///< The budget lifted: until the bias is 0 and every page wanted is resident again.
    DONE,
};

struct Example
{
    asset_examples::ExampleApplication& app;
    GeometryContent content;
    float pixel_error;
    gfx::ThreadJobScheduler jobs;
    asset_examples::MountedPack pack;
    assets::AssetManager manager;
    assets::GraphicsGpuSink sink;
    assets::ResidencyGovernor governor;
    assets::VirtualTextureFeedbackReadback feedback;
    std::optional<assets::GeometryPageProvider> provider{};

    std::array<assets::AssetReference<assets::GeometryAsset>, 2> heads{};
    std::array<assets::GeometryHandle, 2> geometries{};
    std::array<std::uint32_t, 2> geometry_indices{};
    asset_examples::ClusterRenderer renderer;

    std::uint64_t pumps = 0;
    std::optional<std::uint64_t> first_frame{};
    double ready_at = -1.0;
    asset_examples::TraversalCounts counts{};
    std::uint64_t source_triangles = 0;
    std::deque<float> triangles_history{};

    // Controls.
    std::size_t view_mode = 0;
    bool cull = true;
    bool frozen = false;
    bool budgeted = false;
    float budget_mebibytes = 8.0F;

    // The script.
    Phase phase = Phase::LOADING;
    double phase_started = 0.0;
    std::uint64_t phase_frame = 0;
    double afar_mean_level = 0.0;
    double close_mean_level = 0.0;
    gfx::Vector3 close_target{};
    float close_distance = 10.0F;
    std::uint64_t budget_bytes = 0;
    std::uint64_t usage_before_budget = 0;
    std::uint64_t done_frames = 0;

    Example(asset_examples::ExampleApplication& application,
            const std::filesystem::path& root,
            GeometryContent cooked,
            float error_pixels)
        : app{application}
        , content{cooked}
        , pixel_error{error_pixels}
        , jobs{std::clamp(std::thread::hardware_concurrency() / 2, 2U, 8U)}
        , pack{root / "geometry.gfxpack"}
        , manager{{.source = &pack.source(), .jobs = &jobs}}
        , sink{{.device = &application.device(), .queue_type = gfx::QueueType::TRANSFER, .frames_in_flight = asset_examples::FRAMES_IN_FLIGHT, .debug_name = "virtual geometry"}}
        , governor{assets::ResidencyGovernorDescription{}}
        , feedback{{.device = &application.device(), .capacity = FEEDBACK_CAPACITY, .frames_in_flight = asset_examples::FRAMES_IN_FLIGHT, .debug_name = "geometry feedback"}}
        , renderer{application.device(), application.color_format()}
    {
        source_triangles = 0;
        manager.register_type<assets::GeometryAsset>();
        for (std::size_t index = 0; index < heads.size(); ++index)
        {
            heads[index] = manager.request<assets::GeometryAsset>(GEOMETRY_GUIDS[index], {.priority = assets::RequestPriority::HIGH});
        }
    }

    /// The provider, once both heads are READY: a pool of slots as large as the largest decoded page, both geometries added,
    /// the field's instances and the feedback marks.
    void start_streaming()
    {
        std::uint32_t slot_bytes = 0;
        std::uint32_t pages = 0;
        std::uint32_t hierarchy_depth = 0;
        std::uint32_t cluster_triangles = 0;
        for (const auto& head : heads)
        {
            const assets::GeometryView& view = manager.get(head).view;
            slot_bytes = std::max(slot_bytes, view.page_bytes());
            pages += view.page_count();
            hierarchy_depth = std::max(hierarchy_depth, view.hierarchy_depth());
            cluster_triangles = std::max(cluster_triangles, view.maximum_cluster_triangles());
        }
        provider.emplace(assets::GeometryPageProviderDescription{.filesystem = &pack.filesystem(),
                                                                 .sink = &sink,
                                                                 .scheduler = &jobs,
                                                                 .slot_bytes = slot_bytes,
                                                                 .slots = 2048,
                                                                 .maximum_geometries = 4,
                                                                 .page_table_entries = pages + 64,
                                                                 .loads_per_frame = 32});
        governor.add(*provider);
        for (std::size_t index = 0; index < heads.size(); ++index)
        {
            const std::expected<assets::GeometryHandle, assets::AssetError> added = provider->add_geometry(manager.get(heads[index]).view);
            if (!added)
            {
                throw std::runtime_error{std::format("the {} cannot stream: {}", GEOMETRY_NAMES[index], added.error().message)};
            }
            geometries[index] = *added;
            geometry_indices[index] = provider->information(*added)->index;
        }

        // The field: rocks and knots in turn, turned, scaled and colored by a seeded generator.
        std::mt19937 generator{20261206};
        std::uniform_real_distribution<float> unit{0.0F, 1.0F};
        std::vector<asset_examples::ClusterInstance> field;
        std::vector<asset_examples::ClusterRequest> mesh_requests;
        constexpr std::array<std::array<float, 3>, 2> COLORS{std::array{0.55F, 0.50F, 0.44F}, std::array{0.80F, 0.45F, 0.20F}};
        for (std::uint32_t z = 0; z < FIELD_SIDE; ++z)
        {
            for (std::uint32_t x = 0; x < FIELD_SIDE; ++x)
            {
                const std::uint32_t kind = (x + z) % 2;
                const float scale = kind == 0 ? 2.5F + 3.0F * unit(generator) : 1.2F + 0.8F * unit(generator);
                const gfx::Quaternion rotation = gfx::Quaternion::from_axis_angle(
                    gfx::normalized(gfx::Vector3{.x = unit(generator) - 0.5F, .y = 1.0F, .z = unit(generator) - 0.5F}), 6.28F * unit(generator));
                const float offset = (static_cast<float>(FIELD_SIDE) - 1.0F) * 0.5F;
                const float shade = 0.8F + 0.4F * unit(generator);
                const auto channel = [&](float value) { return static_cast<std::uint32_t>(std::clamp(value * shade, 0.0F, 1.0F) * 255.0F + 0.5F); };
                const std::uint32_t color = channel(COLORS[kind][0]) | (channel(COLORS[kind][1]) << 8U) | (channel(COLORS[kind][2]) << 16U) | (255U << 24U);
                const std::uint32_t meshes = manager.get(heads[kind]).view.mesh_count();
                field.push_back({.position_scale = {(static_cast<float>(x) - offset) * FIELD_SPACING, scale * 0.9F, (static_cast<float>(z) - offset) * FIELD_SPACING, scale},
                                 .rotation = {rotation.x, rotation.y, rotation.z, rotation.w},
                                 .geometry = {geometry_indices[kind], meshes, color, 0}});
                for (std::uint32_t mesh = 0; mesh < meshes; ++mesh)
                {
                    mesh_requests.push_back({static_cast<std::uint32_t>(field.size() - 1), mesh});
                }
                if (x == FIELD_SIDE / 2 && z == FIELD_SIDE / 2)
                {
                    close_target = {.x = field.back().position_scale[0], .y = field.back().position_scale[1], .z = field.back().position_scale[2]};
                    close_distance = 3.0F * scale;
                }
                source_triangles += content.triangles[kind];
            }
        }
        renderer.set_provider(*provider);
        renderer.set_instances(field, mesh_requests, hierarchy_depth, cluster_triangles);
    }

    /// Whether both geometries are READY.
    [[nodiscard]] auto streaming() const -> bool
    {
        return provider && std::ranges::all_of(geometries, [&](assets::GeometryHandle geometry) { return provider->state(geometry) == assets::GeometryState::READY; });
    }

    auto update(const ExampleFrame& frame,
                gfx::ui::UiFrame& ui) -> bool
    {
        manager.pump(++pumps);
        manager.pump(++pumps);
        if (!provider && std::ranges::all_of(heads, [&](const auto& head) { return manager.state(head) == assets::AssetState::READY; }))
        {
            start_streaming();
        }
        if (ready_at < 0.0 && streaming())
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

    /// Before the scene's pass: the counts and feedback of the frame FRAMES_IN_FLIGHT ago, the provider's update, then the
    /// traversal's passes.
    void prepare(gfx::GraphicsRecorder& recorder,
                 const ExampleFrame& frame)
    {
        if (!provider)
        {
            return;
        }
        if (renderer.read_counts(frame.gpu_frame))
        {
            counts = renderer.counts();
            provider->submit_feedback(feedback.geometry_entries(frame.gpu_frame - asset_examples::FRAMES_IN_FLIGHT));
            triangles_history.push_back(static_cast<float>(counts.triangles));
            if (triangles_history.size() > 240)
            {
                triangles_history.pop_front();
            }
        }
        static_cast<void>(governor.update());
        provider->update(frame.gpu_frame);
        feedback.record_reset(recorder, frame.gpu_frame);
        renderer.record_traversal(recorder, frame.gpu_frame, sink.shader_index(provider->current_page_table()), feedback.shader_index(frame.gpu_frame),
                                  app.camera(), frame.extent, {.pixel_error = pixel_error, .cull = cull, .frozen = frozen});
    }

    void draw(gfx::RenderingCommands& commands,
              const ExampleFrame& frame)
    {
        if (provider)
        {
            renderer.draw(commands, frame.gpu_frame, sink.shader_index(provider->current_page_table()), static_cast<asset_examples::ClusterView>(view_mode));
        }
    }

    void finish(gfx::GraphicsRecorder& recorder,
                const ExampleFrame& frame)
    {
        if (provider)
        {
            feedback.record_readback(recorder, frame.gpu_frame);
            renderer.record_counts(recorder, frame.gpu_frame);
        }
    }

    void advance_script(const ExampleFrame& frame);
    void interface(gfx::ui::UiFrame& ui);
};

void
Example::advance_script(const ExampleFrame& frame)
{
    asset_examples::ScriptChecks& checks = app.checks();
    const double elapsed = frame.time - phase_started;
    const std::uint64_t frames_in_phase = frame.index - phase_frame;
    const auto next = [&](Phase phase_now) {
        phase = phase_now;
        phase_started = frame.time;
        phase_frame = frame.index;
    };
    if (!provider)
    {
        if (elapsed > 120.0)
        {
            checks.check(false, "the geometries' heads load");
            next(Phase::DONE);
        }
        return;
    }
    const assets::GeometryStreamingStatistics& statistics = provider->statistics();
    const bool settled = frames_in_phase > 8 && statistics.unique_pages > 0 && statistics.misses == 0 && statistics.loads_in_flight == 0;
    switch (phase)
    {
        case Phase::LOADING:
            if (streaming() || elapsed > 120.0)
            {
                checks.check(streaming(), std::format("both geometries are READY, their root pages in every copy ({:.0f} ms)", elapsed * 1000.0));
                app.aim({.x = 0.0F, .y = 0.0F, .z = 0.0F}, 150.0F, 0.7F, -0.55F);
                next(Phase::AFAR);
            }
            break;
        case Phase::AFAR:
            if (settled || elapsed > 60.0)
            {
                checks.check(settled, std::format("from afar every page the traversal wants is resident ({} pages fed back)", statistics.unique_pages));
                checks.check(!counts.overflowed && counts.clusters > 0 && counts.triangles < source_triangles / 2,
                             std::format("{} clusters, {} triangles drawn of the field's {}", counts.clusters, counts.triangles, source_triangles));
                checks.check(counts.finest_share() < 0.5, std::format("from afar most triangles come from coarser levels ({:.1f} % from the finest, mean level {:.2f})",
                                                                      counts.finest_share() * 100.0, counts.mean_level()));
                afar_mean_level = counts.mean_level();
                // Close to the rock in the middle of the field, three of its scales away.
                app.aim(close_target, close_distance, 0.4F, -0.2F);
                next(Phase::CLOSE);
            }
            break;
        case Phase::CLOSE:
            if (settled || elapsed > 60.0)
            {
                checks.check(settled, std::format("close up every page the traversal wants is resident ({} pages fed back)", statistics.unique_pages));
                checks.check(!counts.overflowed && counts.triangles > 0 && counts.mean_level() + 1.0 < afar_mean_level,
                             std::format("close up the rock is drawn from finer levels (mean level {:.2f}, {:.2f} from afar; {:.1f} % from the finest)",
                                         counts.mean_level(), afar_mean_level, counts.finest_share() * 100.0));
                close_mean_level = counts.mean_level();
                // A budget half of what is resident (the pinned root pages and heads may hold more: the provider then evicts what
                // it can and raises its bias).
                usage_before_budget = provider->usage(assets::MemoryTier::GPU);
                budget_bytes = usage_before_budget / 2;
                budgeted = true;
                budget_mebibytes = static_cast<float>(budget_bytes) / (1024.0F * 1024.0F);
                governor.set_budget(assets::MemoryTier::GPU, budget_bytes);
                next(Phase::PRESSURE);
            }
            break;
        case Phase::PRESSURE:
        {
            const std::uint64_t held = provider->usage(assets::MemoryTier::GPU);
            const bool shrunk = statistics.total_evicted > 0 && held < usage_before_budget;
            if ((statistics.lod_bias > 0 && shrunk && frames_in_phase > 8) || elapsed > 60.0)
            {
                checks.check(statistics.lod_bias > 0, std::format("under a budget of {:.2f} MiB the level-of-detail bias went up to {}", budget_mebibytes, statistics.lod_bias));
                checks.check(shrunk, std::format("pages were evicted ({}): {:.2f} MiB held, {:.2f} MiB before", statistics.total_evicted,
                                                 static_cast<double>(held) / (1024.0 * 1024.0),
                                                 static_cast<double>(usage_before_budget) / (1024.0 * 1024.0)));
                checks.check(counts.mean_level() > close_mean_level,
                             std::format("the cut is coarser: mean level {:.2f} (was {:.2f})", counts.mean_level(), close_mean_level));
                budgeted = false;
                governor.set_budget(assets::MemoryTier::GPU, 0);
                next(Phase::RELAX);
            }
            break;
        }
        case Phase::RELAX:
            if ((statistics.lod_bias == 0 && settled) || elapsed > 300.0)
            {
                checks.check(statistics.lod_bias == 0, std::format("the budget lifted, the bias is back to 0 after {} frames", frames_in_phase));
                checks.check(settled, "every page wanted is resident again");
                checks.check(statistics.total_failures == 0 && statistics.quarantined_pages == 0, "no page failed to load");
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
    ui.set_next_window_position({.x = 12.0F, .y = 12.0F}, gfx::ui::UiCondition::ONCE);
    ui.set_next_window_background_alpha(0.85F);
    if (ui.begin_window("Virtual geometry", gfx::ui::UiWindowFlag::ALWAYS_AUTO_RESIZE))
    {
        ui.text("Rock {} triangles, knot {}; {} instances on a {} x {} field", content.triangles[0], content.triangles[1], FIELD_SIDE * FIELD_SIDE, FIELD_SIDE, FIELD_SIDE);
        ui.text("Pack: {:.1f} MiB{}", static_cast<double>(content.pack_bytes) / (1024.0 * 1024.0),
                content.seconds > 0.0 ? std::format(", cooked in {:.1f} s", content.seconds) : std::string{" (cooked by an earlier run)"});
        if (!provider)
        {
            ui.text("Loading the heads: {}, {}", manager.state(heads[0]), manager.state(heads[1]));
        }
        else
        {
            const assets::GeometryStreamingStatistics& statistics = provider->statistics();
            ui.text("{}{}", streaming() ? "READY" : "LOADING", ready_at >= 0.0 ? std::format(" after {:.0f} ms", ready_at * 1000.0) : std::string{});
            if (ui.collapsing_header("Drawn", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                ui.text("{} clusters, {} triangles ({:.3f} % of the field's {})", counts.clusters, counts.triangles,
                        100.0 * static_cast<double>(counts.triangles) / static_cast<double>(std::max<std::uint64_t>(source_triangles, 1)), source_triangles);
                ui.text("Visited: {} nodes, {} groups{}", counts.nodes, counts.groups, counts.overflowed ? " (a list overflowed)" : "");
                std::array<float, asset_examples::CLUSTER_COUNTED_LEVELS> levels{};
                std::ranges::transform(counts.level_triangles, levels.begin(), [](std::uint32_t value) { return static_cast<float>(value); });
                ui.plot_histogram("triangles per level (finest first)", levels, {.minimum = 0.0F});
                const std::vector<float> triangles{triangles_history.begin(), triangles_history.end()};
                ui.plot_lines("triangles drawn", triangles, {.minimum = 0.0F});
            }
            if (ui.collapsing_header("Residency", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                ui.progress_bar(statistics.capacity_pages == 0 ? 0.0F : static_cast<float>(statistics.resident_pages) / static_cast<float>(statistics.capacity_pages),
                                {.x = 360.0F},
                                std::format("{} of {} slots, {:.1f} MiB", statistics.resident_pages, statistics.capacity_pages,
                                            static_cast<double>(statistics.resident_bytes) / (1024.0 * 1024.0)));
                ui.text("Feedback: {} pages wanted, {} resident, {} missing (drawn coarser)", statistics.unique_pages, statistics.hits, statistics.misses);
                ui.text("This frame: {} uploaded, {} evicted; in all {} uploaded, {} evicted, {} failed", statistics.pages_uploaded, statistics.pages_evicted,
                        statistics.total_uploaded, statistics.total_evicted, statistics.total_failures);
                ui.text("{} reads running, {} pages waiting; level-of-detail bias {}", statistics.loads_in_flight, statistics.requests, statistics.lod_bias);
            }
            if (ui.collapsing_header("Controls", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                ui.combo("View", view_mode, asset_examples::CLUSTER_VIEW_NAMES);
                ui.slider("Pixel error", pixel_error, 0.5F, 16.0F, "{:.1f}");
                ui.checkbox("Frustum culling", cull);
                ui.checkbox("Freeze the level of detail and culling", frozen);
                if (ui.checkbox("GPU budget", budgeted))
                {
                    governor.set_budget(assets::MemoryTier::GPU, budgeted ? static_cast<std::uint64_t>(budget_mebibytes * 1024.0F * 1024.0F) : 0);
                }
                if (ui.slider("MiB", budget_mebibytes, 0.25F, 64.0F, "{:.2f}") && budgeted)
                {
                    governor.set_budget(assets::MemoryTier::GPU, static_cast<std::uint64_t>(budget_mebibytes * 1024.0F * 1024.0F));
                }
                ui.text_wrapped("Right drag turns, middle drag pans, the wheel zooms; F flies (W A S D, Q E).");
            }
        }
    }
    ui.end_window();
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
        GeometryContent content{};
        if (const std::optional<std::string> text = asset_examples::take_option(options->extra, "--detail"))
        {
            const auto parsed = std::from_chars(text->data(), text->data() + text->size(), content.detail);
            if (parsed.ec != std::errc{} || content.detail < 4 || content.detail > 9)
            {
                std::println(std::cerr, "--detail takes 4 to 9, not '{}'", *text);
                return 2;
            }
        }
        float pixel_error = 1.5F;
        if (const std::optional<std::string> text = asset_examples::take_option(options->extra, "--pixel-error"))
        {
            const auto parsed = std::from_chars(text->data(), text->data() + text->size(), pixel_error);
            if (parsed.ec != std::errc{} || !(pixel_error >= 0.25F && pixel_error <= 64.0F))
            {
                std::println(std::cerr, "--pixel-error takes 0.25 to 64 pixels, not '{}'", *text);
                return 2;
            }
        }
        if (!options->extra.empty())
        {
            std::println(std::cerr, "unknown option '{}'", options->extra.front());
            return 2;
        }
        const std::filesystem::path root = options->content;
        {
            gfx::ThreadJobScheduler cook_jobs{std::clamp(std::thread::hardware_concurrency() / 2, 2U, 8U)};
            content = prepare_content(root, content, options->regenerate, cook_jobs);
        }
        asset_examples::ExampleApplication app{{.title = "gfx virtual geometry",
                                                .font = asset_examples::example_font,
                                                .font_size = 13.0F,
                                                .orbit = {.target = {.x = 0.0F, .y = 0.0F, .z = 0.0F},
                                                          .distance = 90.0F,
                                                          .yaw = 0.7F,
                                                          .pitch = -0.45F,
                                                          .minimum_distance = 1.0F,
                                                          .maximum_distance = 1000.0F},
                                                .fly_speed = 20.0F},
                                               std::move(*options)};
        Example example{app, root, content, pixel_error};
        return app.run({.update = [&](const ExampleFrame& frame, gfx::ui::UiFrame& ui) { return example.update(frame, ui); },
                        .prepare = [&](gfx::GraphicsRecorder& recorder, const ExampleFrame& frame) { example.prepare(recorder, frame); },
                        .draw = [&](gfx::RenderingCommands& commands, const ExampleFrame& frame) { example.draw(commands, frame); },
                        .finish = [&](gfx::GraphicsRecorder& recorder, const ExampleFrame& frame) { example.finish(recorder, frame); },
                        .synchronize = [&](const ExampleFrame&, std::vector<gfx::TimelineSemaphoreWait>& waits, std::vector<gfx::TimelineSemaphoreSignal>&)
                        { waits.push_back(example.sink.submissions_wait()); },
                        .summary = [&] {
                            asset_examples::print_resolve_latency("pages", example.provider->statistics(), app.options().frame_rate.value_or(0.0));
                        }});
    }
    catch (const asset_examples::ExampleSkipped& skipped)
    {
        std::println("{}", skipped.what());
        return 77;
    }
    catch (const std::exception& error)
    {
        std::println(std::cerr, "gfx_virtual_geometry_example: {}", error.what());
        return 1;
    }
}
