/// @file basics_example.cpp
/// @brief gfx_asset_basics_example: the asset manager's basics in a window.
///
/// On its first run the example writes its sources — a glTF scene of four meshes and four materials (two textured), a
/// texture of its own, a JSON settings file — each with its `.meta` sidecar, and cooks them through a derived-data cache into
/// a pack (later runs find every asset in the cache). It mounts the pack, and an AssetManager loads from it on jobs and
/// uploads through a GraphicsGpuSink on the transfer queue: typed requests (the scene's meshes by the GUIDs derived from the
/// scene's, the texture, the settings), and a bundle of every asset whose progress the HUD shows. The meshes are drawn from
/// the buffers the manager uploaded; a material's texture once it is READY. An AssetHotReloader watches the sources: edit one
/// (a PNG, the scene, settings.json) and it is cooked again, the new version replacing the old one behind the same handles.
///
///   gfx_asset_basics_example [common options: see asset_examples.application]
///
/// --script loads everything, then repaints the crate's texture and changes the settings' spin from the example itself,
/// checks that each is cooked and reloaded behind the same handle, and puts them back.
import std;
import asset_examples.application;
import asset_examples.content;
import asset_examples.mesh_renderer;
import asset_examples.font;
import gfx.core.jobs;
import gfx.core.binary;

namespace
{

namespace assets = gfx::assets;
using namespace gfx::assets::literals;
using asset_examples::DrawnMaterial;
using asset_examples::ExampleFrame;

/// Written into the content's stamp: content of another version is written again.
constexpr std::string_view CONTENT_VERSION = "asset basics 1";

constexpr assets::AssetGuid SCENE_GUID = "5b0f3a8e-7c21-4d6a-9e14-0a7b2c9d4e01"_guid;
constexpr assets::AssetGuid LOGO_GUID = "5b0f3a8e-7c21-4d6a-9e14-0a7b2c9d4e02"_guid;
constexpr assets::AssetGuid SETTINGS_GUID = "5b0f3a8e-7c21-4d6a-9e14-0a7b2c9d4e03"_guid;

/// The scene's meshes (its glTF's order) and where they are drawn.
constexpr std::array<std::string_view, 4> MESH_NAMES{"ground", "crate", "ball", "ring"};
constexpr std::uint32_t GROUND = 0;
constexpr std::uint32_t CRATE = 1;
constexpr std::uint32_t BALL = 2;
constexpr std::uint32_t RING = 3;
/// The crate's image is the scene's second (images are numbered in the order materials first name them).
constexpr std::string_view CRATE_TEXTURE_KEY = "texture/1/COLOR";
constexpr std::string_view CHECKER_TEXTURE_KEY = "texture/0/COLOR";

/// The sources, relative to the source directory.
const std::array<std::string, 3> SOURCES{"scene.gltf", "textures/logo.png", "settings.json"};

/// The text of settings.json with @p spin.
auto
settings_text(double spin) -> std::string
{
    return std::format("{{\n  \"title\": \"Asset basics\",\n  \"spin\": {},\n  \"bounce\": 0.35\n}}\n", spin);
}

/// RGBA texels of a @p size² checkerboard of @p cells² squares in @p first and @p second.
auto
checker_image(std::uint32_t size,
              std::uint32_t cells,
              std::array<std::uint8_t, 3> first,
              std::array<std::uint8_t, 3> second) -> std::vector<std::byte>
{
    std::vector<std::byte> texels(std::size_t{size} * size * 4);
    for (std::uint32_t y = 0; y < size; ++y)
    {
        for (std::uint32_t x = 0; x < size; ++x)
        {
            const bool odd = ((x * cells / size) + (y * cells / size)) % 2 != 0;
            const auto& color = odd ? second : first;
            const std::size_t at = (std::size_t{y} * size + x) * 4;
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                texels[at + channel] = std::byte{color[channel]};
            }
            texels[at + 3] = std::byte{255};
        }
    }
    return texels;
}

/// RGBA texels of planks: @p repainted gives them another color (the script's hot reload).
auto
crate_image(bool repainted) -> std::vector<std::byte>
{
    constexpr std::uint32_t SIZE = 256;
    const std::array<float, 3> wood = repainted ? std::array{0.20F, 0.45F, 0.85F} : std::array{0.62F, 0.42F, 0.22F};
    std::vector<std::byte> texels(std::size_t{SIZE} * SIZE * 4);
    for (std::uint32_t y = 0; y < SIZE; ++y)
    {
        for (std::uint32_t x = 0; x < SIZE; ++x)
        {
            // Four planks with grain, a dark frame around the face.
            const float grain = 0.85F + 0.15F * std::sin(static_cast<float>(x) * 0.21F + std::sin(static_cast<float>(y) * 0.05F) * 3.0F);
            const bool seam = y % 64 < 3;
            const bool frame = x < 18 || x >= SIZE - 18 || y < 18 || y >= SIZE - 18;
            const float shade = frame ? 0.55F : seam ? 0.35F : grain;
            const std::size_t at = (std::size_t{y} * SIZE + x) * 4;
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                texels[at + channel] = std::byte{static_cast<std::uint8_t>(std::clamp(wood[channel] * shade, 0.0F, 1.0F) * 255.0F + 0.5F)};
            }
            texels[at + 3] = std::byte{255};
        }
    }
    return texels;
}

/// RGBA texels of the standalone texture: rings of colors.
auto
logo_image() -> std::vector<std::byte>
{
    constexpr std::uint32_t SIZE = 128;
    std::vector<std::byte> texels(std::size_t{SIZE} * SIZE * 4);
    for (std::uint32_t y = 0; y < SIZE; ++y)
    {
        for (std::uint32_t x = 0; x < SIZE; ++x)
        {
            const float dx = static_cast<float>(x) - 63.5F;
            const float dy = static_cast<float>(y) - 63.5F;
            const float radius = std::sqrt(dx * dx + dy * dy) / 64.0F;
            const float angle = std::atan2(dy, dx);
            const std::size_t at = (std::size_t{y} * SIZE + x) * 4;
            const float ring = 0.5F + 0.5F * std::cos(radius * 18.0F);
            texels[at + 0] = std::byte{static_cast<std::uint8_t>(255.0F * (0.5F + 0.5F * std::cos(angle)) * ring)};
            texels[at + 1] = std::byte{static_cast<std::uint8_t>(255.0F * (0.5F + 0.5F * std::sin(angle * 2.0F)) * ring)};
            texels[at + 2] = std::byte{static_cast<std::uint8_t>(255.0F * (1.0F - radius * 0.7F))};
            texels[at + 3] = std::byte{255};
        }
    }
    return texels;
}

/// How the examples' textures cook: BC7, quickly (the hot reload's cooks too).
constexpr assets::TextureCookSettings TEXTURE_COOK{.encoding = assets::TextureEncoding::BC7, .quality = assets::BlockCompressionQuality::FAST};

/// Writes every source and sidecar into @p directory.
void
generate_sources(const std::filesystem::path& directory)
{
    using asset_examples::encode_png;
    using asset_examples::write_file;
    using asset_examples::write_sidecar;
    write_file(directory / "textures" / "checker.png", encode_png(256, 256, 4, checker_image(256, 8, {214, 210, 200}, {120, 128, 136})));
    write_file(directory / "textures" / "crate.png", encode_png(256, 256, 4, crate_image(false)));
    write_file(directory / "textures" / "logo.png", encode_png(128, 128, 4, logo_image()));
    write_sidecar(directory / "textures" / "logo.png", {.guid = LOGO_GUID, .cook = TEXTURE_COOK});

    const std::array meshes{asset_examples::plane_mesh("ground", 30.0F, 1, 12.0F),
                            asset_examples::box_mesh("crate", {0.7F, 0.7F, 0.7F}, 0.71F),
                            asset_examples::sphere_mesh("ball", 0.75F, 40, 20),
                            asset_examples::torus_mesh("ring", 0.9F, 0.22F, 64, 20)};
    std::array<asset_examples::GeneratedMesh, 4> placed = meshes;
    for (std::uint32_t index = 0; index < placed.size(); ++index)
    {
        placed[index].material = static_cast<std::int32_t>(index);
    }
    const std::array materials{
        asset_examples::GeneratedMaterial{.name = "ground", .base_color_image = "textures/checker.png", .roughness = 0.9F},
        asset_examples::GeneratedMaterial{.name = "crate", .base_color_image = "textures/crate.png", .roughness = 0.7F},
        asset_examples::GeneratedMaterial{.name = "ball", .base_color = {0.80F, 0.12F, 0.08F, 1.0F}, .metallic = 0.1F, .roughness = 0.35F},
        asset_examples::GeneratedMaterial{.name = "ring", .base_color = {0.95F, 0.68F, 0.22F, 1.0F}, .metallic = 1.0F, .roughness = 0.3F}};
    write_file(directory / "scene.gltf", asset_examples::gltf_text(placed, materials));
    write_sidecar(directory / "scene.gltf", {.guid = SCENE_GUID, .cook = TEXTURE_COOK});

    write_file(directory / "settings.json", settings_text(0.6));
    write_sidecar(directory / "settings.json", {.guid = SETTINGS_GUID});
}

/// The number after `"name":` in @p blob (canonical JSON), or @p fallback.
auto
json_number(const assets::BlobAsset& blob,
            std::string_view name,
            double fallback) -> double
{
    const std::string_view text{reinterpret_cast<const char*>(blob.bytes.data()), blob.bytes.size()};
    const std::string key = std::format("\"{}\":", name);
    const std::size_t at = text.find(key);
    if (at == std::string_view::npos)
    {
        return fallback;
    }
    std::size_t first = at + key.size();
    while (first < text.size() && text[first] == ' ')
    {
        ++first;
    }
    double value = fallback;
    const auto parsed = std::from_chars(text.data() + first, text.data() + text.size(), value);
    return parsed.ec == std::errc{} ? value : fallback;
}

/// A short hash of @p texture's cooked texels (does a reload change them?).
auto
texel_hash(const assets::TextureAsset& texture) -> std::uint64_t
{
    return gfx::xxhash64(texture.texels);
}

/// The scripted run's phases.
enum class Phase : std::uint8_t
{
    LOADING,          ///< Until every asset is READY.
    WAITING_COOKER,   ///< Until the hot reloader's first cook ended.
    REPAINTED,        ///< The crate's image repainted: until its texture is reloaded.
    RESTORED,         ///< The image put back: until it is reloaded again.
    SPIN_CHANGED,     ///< settings.json changed: until the blob is reloaded.
    SPIN_RESTORED,    ///< Put back: until reloaded again.
    DONE,             ///< A few more frames.
};

/// Everything the example runs.
struct Example
{
    asset_examples::ExampleApplication& app;
    std::filesystem::path sources;
    asset_examples::CookReport cooked;
    gfx::ThreadJobScheduler jobs;
    assets::GraphicsGpuSink sink;
    asset_examples::MountedPack pack;
    assets::AssetManager manager;
    assets::DerivedDataCache cache;
    std::optional<assets::AssetHotReloader> reloader{};
    asset_examples::MeshRenderer renderer;

    std::array<assets::AssetReference<assets::MeshAsset>, 4> meshes{};
    assets::AssetReference<assets::TextureAsset> logo{};
    assets::AssetReference<assets::TextureAsset> crate_texture{};
    assets::AssetReference<assets::BlobAsset> settings{};
    assets::Bundle bundle{};
    std::vector<assets::AssetGuid> bundle_guids{};

    std::uint64_t pumps = 0;
    std::deque<std::string> reload_log{};
    std::vector<assets::AssetReload> reloads{};
    assets::HotReloadStatistics reload_statistics{};
    std::vector<DrawnMaterial> materials{};
    double spin = 0.6;
    double angle = 0.0;
    double loaded_at = -1.0;

    Phase phase = Phase::LOADING;
    double phase_started = 0.0;
    std::uint64_t original_crate_hash = 0;
    std::uint64_t done_frames = 0;

    Example(asset_examples::ExampleApplication& application,
            const std::filesystem::path& root,
            asset_examples::CookReport report)
        : app{application}
        , sources{root / "source"}
        , cooked{report}
        , jobs{std::clamp(std::thread::hardware_concurrency() / 2, 2U, 8U)}
        , sink{{.device = &application.device(), .queue_type = gfx::QueueType::TRANSFER, .debug_name = "basics"}}
        , pack{root / "basics.gfxpack"}
        // Two pumps a frame: memory reused only after the GPU finished every frame in flight (FRAMES_IN_FLIGHT + 1 frames).
        , manager{{.configuration = {.reclamation_frames = 2 * (asset_examples::FRAMES_IN_FLIGHT + 1)},
                   .source = &pack.source(),
                   .jobs = &jobs,
                   .gpu = &sink}}
        , cache{asset_examples::path_text(root / "cache")}
        , renderer{application.device(), application.color_format(), sink}
    {
        manager.register_type<assets::MeshAsset>();
        manager.register_type<assets::MaterialAsset>();
        manager.register_type<assets::TextureAsset>();
        manager.register_type<assets::BlobAsset>();

        // Typed requests: the scene's meshes by their derived GUIDs (their materials and textures follow as dependencies),
        // the standalone texture, the crate's texture (shared with its material), the settings.
        for (std::uint32_t index = 0; index < meshes.size(); ++index)
        {
            meshes[index] = manager.request<assets::MeshAsset>(assets::derive_asset_guid(SCENE_GUID, std::format("mesh/{}", index)),
                                                               {.priority = assets::RequestPriority::HIGH});
        }
        logo = manager.request<assets::TextureAsset>(LOGO_GUID);
        crate_texture = manager.request<assets::TextureAsset>(assets::derive_asset_guid(SCENE_GUID, CRATE_TEXTURE_KEY));
        settings = manager.request<assets::BlobAsset>(SETTINGS_GUID);

        // A bundle of every asset (whatever their types, located through the pack): its progress is the HUD's bar.
        bundle_guids.push_back(SCENE_GUID);
        for (std::uint32_t index = 0; index < meshes.size(); ++index)
        {
            bundle_guids.push_back(assets::derive_asset_guid(SCENE_GUID, std::format("mesh/{}", index)));
            bundle_guids.push_back(assets::derive_asset_guid(SCENE_GUID, std::format("material/{}", index)));
        }
        bundle_guids.push_back(assets::derive_asset_guid(SCENE_GUID, CHECKER_TEXTURE_KEY));
        bundle_guids.push_back(assets::derive_asset_guid(SCENE_GUID, CRATE_TEXTURE_KEY));
        bundle_guids.push_back(LOGO_GUID);
        bundle_guids.push_back(SETTINGS_GUID);
        bundle = manager.request_bundle(bundle_guids);

        // Hot reload of the sources: cooked on the reloader's thread through the same cache, patches mounted above the pack.
        reloader.emplace(assets::HotReloadDescription{.cooker = {.cache = &cache, .root = asset_examples::path_text(sources)},
                                                      .filesystem = &pack.filesystem(),
                                                      .manager = &manager,
                                                      .sources = {asset_examples::path_text(sources)},
                                                      .patch_directory = asset_examples::path_text(root / "patches")});
    }

    /// One pump, its reload events kept.
    void pump()
    {
        manager.pump(++pumps);
        for (const assets::AssetReload& reload : manager.reloads())
        {
            reloads.push_back(reload);
            reload_log.push_front(std::format("{} v{} {}", reload.guid, reload.version,
                                              reload.error.code == assets::AssetErrorCode::NONE ? "replaced" : "refused"));
            if (reload_log.size() > 6)
            {
                reload_log.pop_back();
            }
        }
    }

    /// Whether a reload of @p guid replaced it (in this frame's events).
    [[nodiscard]] auto reloaded(assets::AssetGuid guid) const -> std::optional<assets::AssetReload>
    {
        for (const assets::AssetReload& reload : reloads)
        {
            if (reload.guid == guid)
            {
                return reload;
            }
        }
        return std::nullopt;
    }

    /// Whether every typed request and the bundle are READY.
    [[nodiscard]] auto everything_ready() const -> bool
    {
        const bool meshes_ready = std::ranges::all_of(meshes, [&](const auto& mesh) { return manager.state(mesh) == assets::AssetState::READY; });
        return meshes_ready && manager.state(logo) == assets::AssetState::READY && manager.state(crate_texture) == assets::AssetState::READY &&
               manager.state(settings) == assets::AssetState::READY && manager.progress(bundle).ready == bundle.size();
    }

    void advance_script(const ExampleFrame& frame);
    void interface(gfx::ui::UiFrame& ui);

    /// The frame: pump, hot reload, pump, then the scene's motion and the script.
    auto update(const ExampleFrame& frame,
                gfx::ui::UiFrame& ui) -> bool
    {
        reloads.clear();
        pump();
        const assets::HotReloadReport report = reloader->poll();
        for (const assets::HotReloadFailure& failure : report.failures)
        {
            reload_log.push_front(std::format("{} did not cook: {}", failure.source, failure.error.message));
        }
        reload_statistics = reloader->statistics();
        pump();

        if (manager.state(settings) == assets::AssetState::READY)
        {
            spin = json_number(manager.get(settings), "spin", 0.6);
        }
        angle += spin * frame.seconds;
        if (loaded_at < 0.0 && everything_ready())
        {
            loaded_at = frame.time;
        }
        if (app.options().script)
        {
            advance_script(frame);
        }
        interface(ui);
        return phase != Phase::DONE || done_frames++ < 30;
    }

    /// Draws the scene from the manager's assets (placeholders are skipped until their buffers exist).
    void draw(gfx::RenderingCommands& commands)
    {
        renderer.begin(app.camera().view_projection());
        const auto draw_mesh = [&](std::uint32_t index, const gfx::Transform& pose, std::optional<DrawnMaterial> override_material = {})
        {
            const assets::MeshAsset& mesh = manager.get(meshes[index]);
            asset_examples::drawn_materials(manager, sink, mesh, materials);
            if (override_material)
            {
                std::ranges::fill(materials, *override_material);
                if (materials.empty())
                {
                    materials.push_back(*override_material);
                }
            }
            renderer.draw(commands, mesh, materials, pose);
        };
        const auto at = [](float x, float y, float z, gfx::Quaternion orientation = {}) { return gfx::Transform{.position = {.x = x, .y = y, .z = z}, .orientation = orientation}; };
        const auto turn = [](float angle_radians, gfx::Vector3 axis) { return gfx::Quaternion::from_axis_angle(gfx::normalized(axis), angle_radians); };
        const auto a = static_cast<float>(angle);
        draw_mesh(GROUND, at(0.0F, 0.0F, 0.0F));
        draw_mesh(CRATE, at(-2.4F, 0.7F, 0.0F, turn(0.3F, {.y = 1.0F})));
        // The standalone texture on a second crate: a typed TextureAsset drawn with a material made here.
        DrawnMaterial logo_material{};
        if (manager.state(logo) == assets::AssetState::READY && manager.get(logo).texture.is_valid())
        {
            logo_material.texture = sink.shader_index(manager.get(logo).texture);
        }
        draw_mesh(CRATE, at(0.0F, 0.7F, -2.6F, turn(-0.2F, {.y = 1.0F})), logo_material);
        draw_mesh(BALL, at(2.4F, 0.75F + 0.35F * std::abs(std::sin(a * 2.0F)), 0.0F));
        draw_mesh(RING, at(1.0F, 1.6F, -1.2F, turn(a, {.y = 1.0F}) * turn(1.2F, {.x = 1.0F})));
    }
};

void
Example::advance_script(const ExampleFrame& frame)
{
    // Each phase waits for what it expects, within a time limit; a phase that times out fails its check and moves on.
    asset_examples::ScriptChecks& checks = app.checks();
    const double elapsed = frame.time - phase_started;
    const auto next = [&](Phase phase_now) {
        // A phase that timed out says what the hot reloader and the manager did meanwhile.
        if (elapsed > 59.0)
        {
            const assets::AssetManagerStatistics statistics = manager.statistics();
            std::println("phase {} timed out: {} files changed, {} sources cooked, {} failures, {} assets changed, {} patches, {} reloads asked; "
                         "manager: {} reloads started, {} replaced, {} failed, {} reloading",
                         std::to_underlying(phase), reload_statistics.files_changed, reload_statistics.sources_cooked, reload_statistics.failures,
                         reload_statistics.assets_changed, reload_statistics.patches, reload_statistics.reloads, statistics.reloads_started,
                         statistics.reloads, statistics.reload_failures, statistics.reloading);
        }
        phase = phase_now;
        phase_started = frame.time;
    };
    const assets::AssetGuid crate_guid = assets::derive_asset_guid(SCENE_GUID, CRATE_TEXTURE_KEY);
    switch (phase)
    {
        case Phase::LOADING:
            if (everything_ready() || elapsed > 60.0)
            {
                const assets::BundleProgress progress = manager.progress(bundle);
                checks.check(everything_ready(), std::format("every asset READY ({} of the bundle's {}, {:.0f} ms)", progress.ready, progress.total, frame.time * 1000.0));
                checks.check(progress.failed == 0 && progress.total == bundle_guids.size(), "the bundle has no failed member");
                checks.check(std::ranges::all_of(meshes, [&](const auto& mesh) { return manager.get(mesh).vertex_buffer.is_valid() && manager.get(mesh).index_buffer.is_valid(); }),
                             "every mesh has its buffers on the GPU");
                checks.check(manager.get(meshes[CRATE]).materials.size() == 1 && manager.get(crate_texture).texture.is_valid(),
                             "the crate's material and texture came with it");
                checks.check(std::abs(spin - 0.6) < 1e-9, std::format("the settings' spin is read: {}", spin));
                original_crate_hash = texel_hash(manager.get(crate_texture));
                next(Phase::WAITING_COOKER);
            }
            break;
        case Phase::WAITING_COOKER:
            if (reloader->ready() || elapsed > 120.0)
            {
                checks.check(reloader->ready(), std::format("the hot reloader cooked its {} sources", reload_statistics.sources));
                asset_examples::write_file(sources / "textures" / "crate.png", asset_examples::encode_png(256, 256, 4, crate_image(true)));
                next(Phase::REPAINTED);
            }
            break;
        case Phase::REPAINTED:
            if (const std::optional<assets::AssetReload> reload = reloaded(crate_guid); reload || elapsed > 60.0)
            {
                checks.check(reload && reload->error.code == assets::AssetErrorCode::NONE && reload->version == 1,
                             std::format("the repainted crate texture replaced the old one behind its handle ({:.0f} ms)", elapsed * 1000.0));
                checks.check(reload && reload->handle == crate_texture.untyped().handle(), "the same handle");
                checks.check(texel_hash(manager.get(crate_texture)) != original_crate_hash, "its texels changed");
                asset_examples::write_file(sources / "textures" / "crate.png", asset_examples::encode_png(256, 256, 4, crate_image(false)));
                next(Phase::RESTORED);
            }
            break;
        case Phase::RESTORED:
            if (const std::optional<assets::AssetReload> reload = reloaded(crate_guid); reload || elapsed > 60.0)
            {
                checks.check(reload && reload->version == 2, "the image put back is reloaded too");
                checks.check(texel_hash(manager.get(crate_texture)) == original_crate_hash, "its texels are the first version's again");
                asset_examples::write_file(sources / "settings.json", settings_text(2.5));
                next(Phase::SPIN_CHANGED);
            }
            break;
        case Phase::SPIN_CHANGED:
            if (const std::optional<assets::AssetReload> reload = reloaded(SETTINGS_GUID); reload || elapsed > 60.0)
            {
                checks.check(reload && reload->error.code == assets::AssetErrorCode::NONE, "the changed settings were reloaded");
                checks.check(std::abs(spin - 2.5) < 1e-9, std::format("the spin follows them: {}", spin));
                asset_examples::write_file(sources / "settings.json", settings_text(0.6));
                next(Phase::SPIN_RESTORED);
            }
            break;
        case Phase::SPIN_RESTORED:
            if (const std::optional<assets::AssetReload> reload = reloaded(SETTINGS_GUID); reload || elapsed > 60.0)
            {
                checks.check(reload.has_value() && std::abs(spin - 0.6) < 1e-9, "the settings put back are reloaded");
                const assets::AssetManagerStatistics statistics = manager.statistics();
                checks.check(statistics.failed == 0 && statistics.reload_failures == 0,
                             std::format("no load or reload failed ({} reloads)", statistics.reloads));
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
    // The HUD: the pack, the bundle's progress, each typed request, the manager, the sink, the hot reloader.
    ui.set_next_window_position({.x = 12.0F, .y = 12.0F}, gfx::ui::UiCondition::ONCE);
    ui.set_next_window_background_alpha(0.85F);
    if (ui.begin_window("Asset basics", gfx::ui::UiWindowFlag::ALWAYS_AUTO_RESIZE))
    {
        ui.text("Pack: {} assets, {:.1f} KiB ({} cooked, {} from the cache, {:.2f} s)", cooked.assets, static_cast<double>(cooked.bytes) / 1024.0,
                cooked.cooked, cooked.cached, cooked.seconds);
        const assets::BundleProgress progress = manager.progress(bundle);
        ui.progress_bar(progress.total == 0 ? 0.0F : static_cast<float>(progress.ready) / static_cast<float>(progress.total), {.x = 320.0F},
                        std::format("bundle: {} / {} ready", progress.ready, progress.total));
        if (loaded_at >= 0.0)
        {
            ui.text("Everything READY after {:.0f} ms", loaded_at * 1000.0);
        }
        if (ui.collapsing_header("Typed requests", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
        {
            for (std::uint32_t index = 0; index < meshes.size(); ++index)
            {
                const assets::MeshAsset& mesh = manager.get(meshes[index]);
                ui.text("Mesh '{}': {}, {} vertices, {} triangles", MESH_NAMES[index], manager.state(meshes[index]), mesh.vertex_count, mesh.index_count() / 3);
            }
            const auto version = [&](const assets::UntypedAssetReference& reference) {
                const std::optional<assets::AssetInformation> information = manager.information(reference.handle());
                return information ? information->version : 0U;
            };
            ui.text("Texture 'logo': {}, {}x{} {}", manager.state(logo), manager.get(logo).width, manager.get(logo).height, manager.get(logo).format);
            ui.text("Texture 'crate': {}, version {}", manager.state(crate_texture), version(crate_texture.untyped()));
            ui.text("Blob 'settings': {}, version {}, spin {}", manager.state(settings), version(settings.untyped()), spin);
            if (ui.button("Reload the crate's texture"))
            {
                static_cast<void>(manager.reload(crate_texture));
            }
        }
        if (ui.collapsing_header("Manager"))
        {
            const assets::AssetManagerStatistics statistics = manager.statistics();
            ui.text("{} live, {} ready, {} failed; {} requests ({} deduplicated)", statistics.live_assets, statistics.ready, statistics.failed,
                    statistics.requests, statistics.deduplicated);
            ui.text("{} queued, {} in flight, {} reloads ({} failed)", statistics.queued, statistics.in_flight, statistics.reloads, statistics.reload_failures);
            const assets::GpuSinkStatistics gpu = sink.statistics();
            ui.text("GPU: {} buffers, {} textures, {:.1f} KiB copied in {} submissions", gpu.live_buffers, gpu.live_textures,
                    static_cast<double>(gpu.bytes_copied) / 1024.0, gpu.submissions);
        }
        if (ui.collapsing_header("Hot reload", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
        {
            ui.text_wrapped("Edit a file in {}: it is cooked again and replaces the old version behind the same handles.", asset_examples::path_text(sources));
            ui.text("{} sources, {} cooked after a change, {} assets changed, {} patch packs", reload_statistics.sources, reload_statistics.sources_cooked,
                    reload_statistics.assets_changed, reload_statistics.patches);
            for (const std::string& line : reload_log)
            {
                ui.bullet_text("{}", line);
            }
        }
    }
    ui.end_window();
}

/// Writes @p bytes into @p path unless it holds them already.
void
restore_file(const std::filesystem::path& path,
             std::span<const std::byte> bytes)
{
    std::ifstream file{path, std::ios::binary};
    const std::vector<char> held{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    if (!std::ranges::equal(std::as_bytes(std::span{held}), bytes))
    {
        std::println("putting back the first version of {}", asset_examples::path_text(path));
        asset_examples::write_file(path, bytes);
    }
}

/// The content: sources written when missing (or of another version, or asked), then cooked into the pack. A scripted run
/// starts from the first versions of the files its script edits: a run stopped midway leaves them edited, and repainting an
/// image already repainted changes no asset.
auto
prepare_content(const std::filesystem::path& root,
                bool regenerate,
                bool scripted,
                gfx::JobScheduler& jobs) -> asset_examples::CookReport
{
    const std::filesystem::path stamp = root / "content_version.txt";
    std::string written{};
    if (std::ifstream file{stamp}; file)
    {
        std::getline(file, written);
    }
    if (regenerate || written != CONTENT_VERSION)
    {
        std::println("writing the sources into {}", asset_examples::path_text(root / "source"));
        std::filesystem::remove_all(root / "source");
        generate_sources(root / "source");
        asset_examples::write_file(stamp, std::format("{}\n", CONTENT_VERSION));
    }
    else if (scripted)
    {
        const std::string settings = settings_text(0.6);
        restore_file(root / "source" / "textures" / "crate.png", asset_examples::encode_png(256, 256, 4, crate_image(false)));
        restore_file(root / "source" / "settings.json", std::as_bytes(std::span{settings}));
    }
    const asset_examples::CookReport report = asset_examples::cook_pack(root / "source", SOURCES, root / "basics.gfxpack", root / "cache", &jobs);
    std::println("cooked {} assets into basics.gfxpack ({} bytes): {} cooked, {} from the cache, {:.2f} s", report.assets, report.bytes, report.cooked,
                 report.cached, report.seconds);
    return report;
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
        if (!options->extra.empty())
        {
            std::println(std::cerr, "unknown option '{}'", options->extra.front());
            return 2;
        }
        const std::filesystem::path root = options->content;
        asset_examples::CookReport report{};
        {
            gfx::ThreadJobScheduler cook_jobs{std::clamp(std::thread::hardware_concurrency() / 2, 2U, 8U)};
            report = prepare_content(root, options->regenerate, options->script, cook_jobs);
        }

        asset_examples::ExampleApplication app{{.title = "gfx asset basics",
                                                .font = asset_examples::example_font,
                                                .font_size = 13.0F,
                                                .orbit = {.target = {.x = -1.2F, .y = 0.8F, .z = 0.6F}, .distance = 9.0F, .yaw = 0.5F, .pitch = -0.45F}},
                                               std::move(*options)};
        Example example{app, root, report};
        return app.run({.update = [&](const ExampleFrame& frame, gfx::ui::UiFrame& ui) { return example.update(frame, ui); },
                        .draw = [&](gfx::RenderingCommands& commands, const ExampleFrame&) { example.draw(commands); },
                        .synchronize = [&](const ExampleFrame&, std::vector<gfx::TimelineSemaphoreWait>& waits, std::vector<gfx::TimelineSemaphoreSignal>&)
                        { waits.push_back(example.sink.uploads_wait()); }});
    }
    catch (const asset_examples::ExampleSkipped& skipped)
    {
        std::println("{}", skipped.what());
        return 77;
    }
    catch (const std::exception& error)
    {
        std::println(std::cerr, "gfx_asset_basics_example: {}", error.what());
        return 1;
    }
}
