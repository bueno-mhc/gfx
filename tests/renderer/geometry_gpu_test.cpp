// Virtualized geometry in the renderer (render-design.md R8) on every GPU of the machine, with the validation layers and
// synchronization validation: toruses cooked by gfx::asset_import, streamed by a GeometryPageProvider into a GraphicsGpuSink and
// drawn through gfx::renderer_assets's GeometryPageSource. The GPU's cut is the CPU's for the residency of each frame's page-table
// copy; a camera inside a closed surface sees no hole while pages stream in and out; culling changes no pixel; the counters count
// what culling drops; pictures against references.
#include <gtest/gtest.h>

#include "renderer_test_support.hpp"
#include "geometry_test_support.hpp"

import render_graph_examples.image;

namespace
{

using namespace gfx::tests::renderer_geometry;
using render_graph_examples::RgbaImage;

/// The CPU's cut of @p cooked for instance slot @p slot at @p translation (unrotated, unscaled) from @p view, with the residency and
/// bias of the page-table copy @p words: what the renderer's lod_scale and near distance give.
void
expect_cut(const Cooked& cooked,
           std::uint32_t slot,
           Vector3 translation,
           const ViewDescription& view,
           std::span<const std::uint32_t> words,
           std::multiset<std::pair<std::uint32_t, std::uint32_t>>& expected)
{
    const auto& projection = std::get<camera::PerspectiveProjection>(view.camera.projection);
    const float cotangent = 1.0F / std::tan(projection.vertical_field_of_view * 0.5F);
    const Vector3 eye = view.camera.position;
    assets::GeometryLodView lod{.camera = {eye.x - translation.x, eye.y - translation.y, eye.z - translation.z},
                                .lod_scale = cotangent * static_cast<float>(view.extent.height) * 0.5F / std::max(view.geometry_pixel_error, 1.0e-3F),
                                .near_distance = std::max(projection.near_plane, 1.0e-3F)};
    lod.lod_scale *= assets::geometry_lod_scale_factor(words);
    std::vector<std::uint64_t> resident((cooked.view.page_count() + 63) / 64);
    ASSERT_TRUE(assets::geometry_page_residency(words, cooked.index, resident));
    std::vector<std::uint32_t> clusters;
    for (std::uint32_t mesh = 0; mesh < cooked.view.mesh_count(); ++mesh)
    {
        clusters.clear();
        assets::select_geometry_clusters(cooked.view, mesh, lod, resident, clusters);
        for (const std::uint32_t cluster : clusters)
        {
            expected.insert({slot, cluster});
        }
    }
}

/// Whether two read-backs show the same colors.
auto
same_output(const ViewReadback& first,
            const ViewReadback& second) -> std::size_t
{
    std::size_t differences = 0;
    for (std::size_t pixel = 0; pixel + 3 < first.output.size(); pixel += 4)
    {
        differences += std::memcmp(first.output.data() + pixel, second.output.data() + pixel, 4) != 0 ? 1U : 0U;
    }
    return differences;
}

/// Checks @p picture against references/@p name.png (and writes it to GFX_TEST_PICTURE_DIRECTORY).
void
expect_reference(const RgbaImage& picture,
                 std::string_view name,
                 std::size_t device)
{
    if (const char* const pictures = std::getenv("GFX_TEST_PICTURE_DIRECTORY"); pictures != nullptr)
    {
        render_graph_examples::write_file(std::filesystem::path{pictures} / std::format("renderer_{}_device{}.png", name, device),
                                          render_graph_examples::encode_png(picture));
    }
    const std::filesystem::path reference_path = std::filesystem::path{GFX_RENDERER_TEST_REFERENCES} / std::format("{}.png", name);
    ASSERT_TRUE(std::filesystem::exists(reference_path)) << "no reference picture " << reference_path;
    const RgbaImage reference = render_graph_examples::decode_png(render_graph_examples::read_file(reference_path));
    ASSERT_EQ(reference.extent.width, picture.extent.width);
    ASSERT_EQ(reference.extent.height, picture.extent.height);
    const render_graph_examples::ImageComparison comparison = render_graph_examples::compare_images(picture, reference);
    std::println("{}: against the reference, CIEDE2000 mean {:.3f}, 99th percentile {:.3f}, largest {:.2f}; SSIM {:.4f}", name, comparison.mean_delta_e,
                 comparison.p99_delta_e, comparison.maximum_delta_e, comparison.mean_ssim);
    constexpr render_graph_examples::ImageTolerance TOLERANCE{.p99_delta_e = 1.5, .mean_ssim = 0.99};
    EXPECT_TRUE(render_graph_examples::within(comparison, TOLERANCE))
        << name << ": CIEDE2000 99th percentile " << comparison.p99_delta_e << ", SSIM " << comparison.mean_ssim;
}

TEST_P(GeometryRendererTest, TheSelectionIsTheCpusCutForEachFramesResidency)
{
    // Three instances of a torus at different distances, streamed into a pool holding about half its pages, the camera swinging
    // from near to far: every frame the candidates are exactly the CPU's clusters for the residency and bias of the page-table copy
    // the frame read, instance by instance. The torus is fine enough for a hierarchy of five levels and more: the traversal's three
    // node lists each serve more than once.
    std::unique_ptr<Cooked> cooked = cook(1, torus(256, 96, 1.0F, 0.35F));
    ASSERT_GE(cooked->view.hierarchy_depth(), 5U);
    const std::array<Cooked*, 1> geometries{cooked.get()};
    const std::uint32_t pages = cooked->view.page_count();
    const std::uint32_t roots = cooked->view.root_page_count();
    stream(geometries, roots + std::max(8U, (pages - roots) / 2));
    m_first = cooked->handle;

    Renderer renderer{*m_device, description()};
    renderer.set_virtual_geometry_source(m_source.get());
    const MaterialHandle material = renderer.scene().add_material({.base_color = {.x = 0.7F, .y = 0.6F, .z = 0.5F, .w = 1.0F}});
    const MeshHandle mesh = renderer.scene().add_virtualized_mesh(m_source->mesh_description(cooked->handle, 0));
    const std::array<Vector3, 3> places{Vector3{.x = 4.0F, .y = 1.0F, .z = 4.0F}, Vector3{.x = 6.5F, .y = 1.0F, .z = 2.0F}, Vector3{.x = 9.0F, .y = 1.5F, .z = 1.0F}};
    for (const Vector3 place : places)
    {
        (void)renderer.scene().add_instance({.mesh = mesh, .material = material, .transform = {.translation = WorldPoint{} + place}});
    }
    const auto eye_at = [](std::uint32_t step)
    {
        const float swing = 0.5F + 0.5F * std::sin(static_cast<float>(step) * 0.15F);
        return Vector3{.x = 4.0F + 0.25F * static_cast<float>(step % 8), .y = 1.5F, .z = 5.5F + 6.0F * swing};
    };
    ViewDescription view = camera_view(eye_at(0), {.x = 5.0F, .y = 1.0F, .z = 2.0F});
    const ViewHandle handle = renderer.add_view(view);
    CandidateReader reader{*m_device, CANDIDATES};
    const std::array candidate_reads{std::pair{handle, &reader}};
    RenderGraph graph{*m_device, {.frames_in_flight = 2, .reference_extent = EXTENT, .debug_name = "test graph"}};

    std::vector<std::uint32_t> words;
    std::size_t fewest = std::numeric_limits<std::size_t>::max();
    std::size_t most = 0;
    std::uint32_t compared = 0;
    for (std::uint32_t step = 0; step < 48; ++step)
    {
        view.camera = camera_view(eye_at(step), {.x = 5.0F, .y = 1.0F, .z = 2.0F}).camera;
        renderer.update_view(handle, view);
        const std::uint64_t ran = frame(graph, renderer, {}, candidate_reads, &words);
        if (m_provider->state(cooked->handle) != assets::GeometryState::READY)
        {
            continue;
        }
        SCOPED_TRACE(std::format("frame {}", ran));
        std::multiset<std::pair<std::uint32_t, std::uint32_t>> expected;
        for (std::uint32_t slot = 0; slot < places.size(); ++slot)
        {
            expect_cut(*cooked, slot, places[slot], view, words, expected);
        }
        const Candidates candidates = reader.read(ran, cooked->index);
        EXPECT_EQ(candidates.count, expected.size());
        EXPECT_TRUE(candidates.clusters == expected) << candidates.clusters.size() << " candidates, the CPU " << expected.size();
        const std::optional<ViewCounters> counters = renderer.counters(handle, ran);
        ASSERT_TRUE(counters.has_value());
        EXPECT_EQ(counters->geometry_candidates, expected.size());
        fewest = std::min(fewest, expected.size());
        most = std::max(most, expected.size());
        ++compared;
        if (HasFailure())
        {
            break;
        }
    }
    EXPECT_GE(compared, 24U);
    EXPECT_GT(most * 2, fewest * 3) << "the camera's swing must change the levels selected";
    EXPECT_GT(m_source->statistics().feedback_pages, 0U);
    EXPECT_GT(m_provider->statistics().total_uploaded, roots);
}

TEST_P(GeometryRendererTest, ACameraInsideAClosedSurfaceSeesNoHoleWhilePagesStream)
{
    // The camera inside the tube of a large double-sided torus, moving along it: from the first frame the geometry is drawable to
    // the last, every pixel shows the torus while pages are loaded and evicted (a pool of a third of its pages) — the cut of any
    // residency is watertight and cluster culling drops nothing that shows.
    std::unique_ptr<Cooked> cooked = cook(2, torus(192, 32, 6.0F, 2.0F));
    const std::array<Cooked*, 1> geometries{cooked.get()};
    const std::uint32_t pages = cooked->view.page_count();
    const std::uint32_t roots = cooked->view.root_page_count();
    stream(geometries, roots + std::max(8U, (pages - roots) / 3));
    m_first = cooked->handle;

    Renderer renderer{*m_device, description()};
    renderer.set_virtual_geometry_source(m_source.get());
    const MaterialHandle material =
        renderer.scene().add_material({.base_color = {.x = 0.6F, .y = 0.6F, .z = 0.65F, .w = 1.0F}, .double_sided = true});
    const MeshHandle mesh = renderer.scene().add_virtualized_mesh(m_source->mesh_description(cooked->handle, 0));
    const Vector3 center{.x = 10.0F, .y = 4.0F, .z = 10.0F};
    (void)renderer.scene().add_instance({.mesh = mesh, .material = material, .transform = {.translation = WorldPoint{} + center}});
    const auto camera_at = [&](std::uint32_t step)
    {
        // Along the tube's center line, looking along it (a quarter turn there and back), a little off the center.
        const float angle = 1.2F * std::sin(static_cast<float>(step) * 0.07F);
        const Vector3 along{.x = std::cos(angle) * 6.0F, .y = 0.3F * std::sin(static_cast<float>(step) * 0.3F), .z = std::sin(angle) * 6.0F};
        const Vector3 ahead{.x = std::cos(angle + 0.5F) * 6.0F, .y = 0.0F, .z = std::sin(angle + 0.5F) * 6.0F};
        return camera_view(center + along, center + ahead, CullingMode::FRUSTUM_AND_OCCLUSION, DebugView::NORMALS);
    };
    const ViewHandle handle = renderer.add_view(camera_at(0));
    ViewReader reader{*m_device, EXTENT, 256};
    const std::array reads{std::pair{handle, &reader}};
    RenderGraph graph{*m_device, {.frames_in_flight = 2, .reference_extent = EXTENT, .debug_name = "test graph"}};

    std::uint32_t checked = 0;
    const auto deadline = std::chrono::steady_clock::now() + STREAMING_TIME_LIMIT;
    for (std::uint32_t step = 0; step < 90 && std::chrono::steady_clock::now() < deadline; ++step)
    {
        renderer.update_view(handle, camera_at(step));
        const bool ready = m_provider->state(cooked->handle) == assets::GeometryState::READY;
        const std::uint64_t ran = frame(graph, renderer, reads);
        if (!ready)
        {
            continue;
        }
        const ViewReadback readback = reader.read(ran);
        std::size_t holes = 0;
        for (std::size_t word = 0; word < readback.visibility.size(); word += 2)
        {
            holes += readback.visibility[word] == 0 ? 1U : 0U;
        }
        EXPECT_EQ(holes, 0U) << "frame " << ran << " (step " << step << ") shows the background through the surface";
        ++checked;
        if (HasFailure())
        {
            break;
        }
    }
    EXPECT_GE(checked, 60U);
    EXPECT_GT(m_provider->statistics().total_evicted, 0U) << "the pool must be too small for every page";
    EXPECT_EQ(m_sink->statistics().misuses, 0U);
}

TEST_P(GeometryRendererTest, CulledClustersShowWhatUnculledClustersShowAndTheCountersCountTheDropped)
{
    // Single-sided toruses in front of each other, some out of view: views with every culling and with none, in the same frames
    // (the same cut), show the same clusters at the same depths, and the culled views' counters count clusters dropped by the
    // frustum, their backface cones and occlusion.
    std::unique_ptr<Cooked> cooked = cook(3, torus(96, 32, 1.0F, 0.4F));
    const std::array<Cooked*, 1> geometries{cooked.get()};
    stream(geometries, cooked->view.page_count() + 8);
    m_first = cooked->handle;

    Renderer renderer{*m_device, description()};
    renderer.set_virtual_geometry_source(m_source.get());
    const MaterialHandle material = renderer.scene().add_material({.base_color = {.x = 0.5F, .y = 0.7F, .z = 0.4F, .w = 1.0F}});
    const MeshHandle mesh = renderer.scene().add_virtualized_mesh(m_source->mesh_description(cooked->handle, 0));
    // A row in front, a row hidden behind it, and a few out of view.
    for (std::uint32_t column = 0; column < 4; ++column)
    {
        const float x = 4.0F + 2.25F * static_cast<float>(column);
        (void)renderer.scene().add_instance({.mesh = mesh, .material = material, .transform = {.translation = {.x = x, .y = 1.5F, .z = 6.0F}, .scale = {.x = 1.0F, .y = 3.0F, .z = 1.0F}}});
        (void)renderer.scene().add_instance({.mesh = mesh, .material = material, .transform = {.translation = {.x = x, .y = 1.5F, .z = 2.0F}}});
        (void)renderer.scene().add_instance({.mesh = mesh, .material = material, .transform = {.translation = {.x = x + 40.0F, .y = 1.5F, .z = 4.0F}}});
    }
    const Vector3 eye{.x = 7.25F, .y = 2.0F, .z = 12.0F};
    const Vector3 target{.x = 7.25F, .y = 1.5F, .z = 4.0F};
    std::array<ViewHandle, 4> views{};
    std::vector<std::unique_ptr<ViewReader>> readers;
    std::vector<std::pair<ViewHandle, ViewReader*>> reads;
    for (std::uint32_t index = 0; index < views.size(); ++index)
    {
        const CullingMode culling = index % 2 == 0 ? CullingMode::NONE : CullingMode::FRUSTUM_AND_OCCLUSION;
        const DebugView debug_view = index < 2 ? DebugView::GEOMETRY_CLUSTERS : DebugView::DEPTH;
        views[index] = renderer.add_view(camera_view(eye, target, culling, debug_view));
        readers.push_back(std::make_unique<ViewReader>(*m_device, EXTENT, 256));
        reads.emplace_back(views[index], readers.back().get());
    }
    RenderGraph graph{*m_device, {.frames_in_flight = 2, .reference_extent = EXTENT, .debug_name = "test graph"}};

    std::uint32_t compared = 0;
    std::uint32_t both_phases = 0;
    ViewCounters culled{};
    const auto deadline = std::chrono::steady_clock::now() + STREAMING_TIME_LIMIT;
    for (std::uint32_t step = 0; step < 40 && std::chrono::steady_clock::now() < deadline; ++step)
    {
        // A small sideways motion: the first phase tests against a pyramid one frame old; every other pair of frames the camera rises,
        // and clusters the front row hid from below are retried and drawn by the second phase after the first phase's.
        const bool high = (step / 2) % 2 == 1;
        const Vector3 moved = eye + Vector3{.x = 0.125F * static_cast<float>(step % 6), .y = high ? 5.0F : 0.0F};
        for (std::uint32_t index = 0; index < views.size(); ++index)
        {
            renderer.update_view(views[index], camera_view(moved, target, index % 2 == 0 ? CullingMode::NONE : CullingMode::FRUSTUM_AND_OCCLUSION,
                                                           index < 2 ? DebugView::GEOMETRY_CLUSTERS : DebugView::DEPTH));
        }
        const std::uint64_t ran = frame(graph, renderer, reads);
        if (m_provider->state(cooked->handle) != assets::GeometryState::READY)
        {
            continue;
        }
        SCOPED_TRACE(std::format("frame {}", ran));
        for (std::uint32_t pair = 0; pair < 2; ++pair)
        {
            const ViewReadback unculled = readers[2 * pair]->read(ran);
            const ViewReadback culled_readback = readers[2 * pair + 1]->read(ran);
            EXPECT_EQ(same_output(unculled, culled_readback), 0U) << (pair == 0 ? "clusters" : "depth") << " differ with culling";
        }
        const std::optional<ViewCounters> counters = renderer.counters(views[1], ran);
        ASSERT_TRUE(counters.has_value());
        culled.geometry_frustum_culled = std::max(culled.geometry_frustum_culled, counters->geometry_frustum_culled);
        culled.geometry_backface_culled = std::max(culled.geometry_backface_culled, counters->geometry_backface_culled);
        culled.geometry_occlusion_culled = std::max(culled.geometry_occlusion_culled, counters->geometry_occlusion_culled);
        culled.geometry_second_phase = std::max(culled.geometry_second_phase, counters->geometry_second_phase);
        both_phases += counters->geometry_first_phase > 0 && counters->geometry_second_phase > 0 ? 1U : 0U;
        EXPECT_EQ(counters->geometry_frustum_culled + counters->geometry_backface_culled + counters->geometry_occlusion_culled +
                      counters->geometry_first_phase + counters->geometry_second_phase,
                  counters->geometry_candidates)
            << "every candidate is drawn once or dropped once";
        const std::optional<ViewCounters> none = renderer.counters(views[0], ran);
        ASSERT_TRUE(none.has_value());
        EXPECT_EQ(none->geometry_first_phase, none->geometry_candidates) << "without culling every candidate is drawn";
        ++compared;
        if (HasFailure())
        {
            break;
        }
    }
    EXPECT_GE(compared, 20U);
    EXPECT_GT(culled.geometry_frustum_culled, 0U);
    EXPECT_GT(culled.geometry_backface_culled, 0U);
    EXPECT_GT(culled.geometry_occlusion_culled, 0U);
    EXPECT_GT(culled.geometry_second_phase, 0U);
    EXPECT_GT(both_phases, 2U) << "frames where both phases draw: the second phase's draws follow the first phase's";
}

TEST_P(GeometryRendererTest, StreamedGeometryMatchesItsReferencePictures)
{
    // Toruses of virtualized geometry on an ordinary ground plane, lit, once every page the view wants is resident: the shaded picture
    // and the levels drawn against references.
    std::unique_ptr<Cooked> cooked = cook(4, torus(160, 48, 1.0F, 0.35F));
    const std::array<Cooked*, 1> geometries{cooked.get()};
    stream(geometries, cooked->view.page_count() + 8);
    m_first = cooked->handle;

    Renderer renderer{*m_device, description()};
    renderer.set_virtual_geometry_source(m_source.get());
    TestScene scene{};
    const MeshHandle plane = renderer.scene().add_mesh({.vertices = scene.data[TestScene::PLANE].vertices, .indices = scene.data[TestScene::PLANE].indices});
    const MaterialHandle ground = renderer.scene().add_material({.base_color = {.x = 0.5F, .y = 0.5F, .z = 0.5F, .w = 1.0F}, .roughness = 0.8F});
    (void)renderer.scene().add_instance({.mesh = plane, .material = ground, .transform = {.translation = {.x = 8.0F, .z = 4.0F}}});
    const MeshHandle mesh = renderer.scene().add_virtualized_mesh(m_source->mesh_description(cooked->handle, 0));
    const std::array<Vector3, 3> colors{Vector3{.x = 0.8F, .y = 0.3F, .z = 0.2F}, Vector3{.x = 0.25F, .y = 0.6F, .z = 0.3F}, Vector3{.x = 0.2F, .y = 0.35F, .z = 0.8F}};
    for (std::uint32_t index = 0; index < 3; ++index)
    {
        const MaterialHandle material = renderer.scene().add_material({.base_color = to_vector4(colors[index], 1.0F), .roughness = 0.35F});
        const Quaternion tilt = normalized(Quaternion{.x = 0.35F * static_cast<float>(index), .y = 0.2F, .w = 1.0F});
        (void)renderer.scene().add_instance({.mesh = mesh,
                                             .material = material,
                                             .transform = {.translation = {.x = 5.5F + 2.5F * static_cast<float>(index), .y = 1.0F, .z = 4.0F - static_cast<float>(index)},
                                                           .rotation = tilt}});
    }
    (void)renderer.scene().add_light({.kind = LightKind::DIRECTIONAL,
                                      .direction = normalized(Vector3{.x = 0.4F, .y = -0.8F, .z = -0.45F}),
                                      .color = {.x = 1.0F, .y = 0.96F, .z = 0.9F},
                                      .intensity = 2.5F});
    const Vector3 eye{.x = 8.0F, .y = 3.0F, .z = 10.0F};
    const Vector3 target{.x = 8.0F, .y = 1.0F, .z = 3.0F};
    const ViewHandle shaded = renderer.add_view(camera_view(eye, target));
    const ViewHandle levels = renderer.add_view(camera_view(eye, target, CullingMode::FRUSTUM_AND_OCCLUSION, DebugView::GEOMETRY_LEVELS));
    ViewReader shaded_reader{*m_device, EXTENT, 256};
    ViewReader levels_reader{*m_device, EXTENT, 256};
    const std::array reads{std::pair{shaded, &shaded_reader}, std::pair{levels, &levels_reader}};
    RenderGraph graph{*m_device, {.frames_in_flight = 2, .reference_extent = EXTENT, .debug_name = "test graph"}};

    // Until the pages the views want are resident and the page tables hold them (a few frames in a row).
    std::uint64_t ran = 0;
    std::uint32_t quiet = 0;
    const auto deadline = std::chrono::steady_clock::now() + STREAMING_TIME_LIMIT;
    while (quiet < 4 && std::chrono::steady_clock::now() < deadline)
    {
        ran = frame(graph, renderer, reads);
        quiet = settled() ? quiet + 1 : 0;
    }
    ASSERT_EQ(quiet, 4U) << "the view's pages were not streamed in within " << STREAMING_TIME_LIMIT;
    expect_reference({.extent = EXTENT, .rgba = shaded_reader.read(ran).output}, "virtual_geometry_shaded", GetParam());
    expect_reference({.extent = EXTENT, .rgba = levels_reader.read(ran).output}, "virtual_geometry_levels", GetParam());
}

/// @p text in lower case (ASCII).
auto
to_lower(std::string text) -> std::string
{
    std::ranges::transform(text, text.begin(), [](char character) { return character >= 'A' && character <= 'Z' ? static_cast<char>(character - 'A' + 'a') : character; });
    return text;
}

/// @p mesh as an ordinary mesh's vertices (tangents generated by the scene).
auto
mesh_vertices(const SourceMesh& mesh) -> std::vector<MeshVertex>
{
    std::vector<MeshVertex> vertices(mesh.positions.size());
    for (std::size_t index = 0; index < vertices.size(); ++index)
    {
        vertices[index] = {.position = {.x = mesh.positions[index][0], .y = mesh.positions[index][1], .z = mesh.positions[index][2]},
                           .normal = {.x = mesh.normals[index][0], .y = mesh.normals[index][1], .z = mesh.normals[index][2]},
                           .uv = {.x = mesh.uvs[index][0], .y = mesh.uvs[index][1]}};
    }
    return vertices;
}

TEST_P(GeometryRendererTest, VirtualizedCastersShadowAsTheirMeshesDo)
{
    // One scene twice: toruses as ordinary meshes in one renderer, as virtualized geometry (every page resident, its finest level
    // drawn) in another, over the same ordinary ground under a sun with cascaded then virtual shadow maps. The shadow factors (the
    // ground's, and each torus's own) agree but for the edges' texels; the torus marked casting no shadow casts none in either.
    const SourceMesh source = torus(160, 48, 1.0F, 0.35F);
    std::unique_ptr<Cooked> cooked = cook(6, source);
    const std::array<Cooked*, 1> geometries{cooked.get()};
    stream(geometries, cooked->view.page_count() + 8);
    m_first = cooked->handle;
    const std::vector<MeshVertex> vertices = mesh_vertices(source);

    TestScene scene{};
    LightShadow shadow{.enabled = true, .resolution = 2048, .distance = 18.0F, .contact_shadows = false};
    const auto populate = [&](Renderer& renderer, MeshHandle mesh)
    {
        const MeshHandle plane = renderer.scene().add_mesh({.vertices = scene.data[TestScene::PLANE].vertices, .indices = scene.data[TestScene::PLANE].indices});
        const MaterialHandle ground = renderer.scene().add_material({.base_color = {.x = 0.5F, .y = 0.5F, .z = 0.5F, .w = 1.0F}, .roughness = 0.8F});
        const MaterialHandle material = renderer.scene().add_material({.base_color = {.x = 0.8F, .y = 0.3F, .z = 0.2F, .w = 1.0F}, .roughness = 0.4F});
        (void)renderer.scene().add_instance({.mesh = plane, .material = ground, .transform = {.translation = {.x = 8.0F, .z = 4.0F}}});
        for (std::uint32_t index = 0; index < 3; ++index)
        {
            const Quaternion tilt = normalized(Quaternion{.x = 0.35F * static_cast<float>(index), .y = 0.2F, .w = 1.0F});
            // The second torus stretched upward: the clusters' reach in the shadow maps scales with it.
            const float stretch = index == 1 ? 3.0F : 1.0F;
            (void)renderer.scene().add_instance({.mesh = mesh,
                                                 .material = material,
                                                 .transform = {.translation = {.x = 5.5F + 2.5F * static_cast<float>(index), .y = 1.25F, .z = 4.0F - static_cast<float>(index)},
                                                               .rotation = tilt,
                                                               .scale = {.x = 1.0F, .y = stretch, .z = 1.0F}},
                                                 .flags = index == 2 ? InstanceFlag::CASTS_NO_SHADOW : InstanceFlag::NONE});
        }
        return renderer.scene().add_light({.kind = LightKind::DIRECTIONAL,
                                           .direction = normalized(Vector3{.x = 0.4F, .y = -0.8F, .z = -0.45F}),
                                           .intensity = 50000.0F,
                                           .shadow = shadow});
    };
    Renderer meshes{*m_device, description()};
    const LightHandle meshes_sun = populate(meshes, meshes.scene().add_mesh({.vertices = vertices, .indices = source.indices}));
    Renderer clusters{*m_device, description()};
    clusters.set_virtual_geometry_source(m_source.get());
    const LightHandle clusters_sun = populate(clusters, clusters.scene().add_virtualized_mesh(m_source->mesh_description(cooked->handle, 0)));

    const Vector3 eye{.x = 8.0F, .y = 5.0F, .z = 11.0F};
    const Vector3 target{.x = 8.0F, .y = 0.5F, .z = 2.5F};
    const ViewDescription view = camera_view(eye, target, CullingMode::FRUSTUM_AND_OCCLUSION, DebugView::SHADOW_FACTOR, 0.05F);
    const ViewHandle meshes_view = meshes.add_view(view);
    const ViewHandle clusters_view = clusters.add_view(view);
    ViewReader meshes_reader{*m_device, EXTENT, 256};
    ViewReader clusters_reader{*m_device, EXTENT, 256};
    const std::array meshes_reads{std::pair{meshes_view, &meshes_reader}};
    const std::array clusters_reads{std::pair{clusters_view, &clusters_reader}};
    RenderGraph meshes_graph{*m_device, {.frames_in_flight = 2, .reference_extent = EXTENT, .debug_name = "meshes graph"}};
    RenderGraph clusters_graph{*m_device, {.frames_in_flight = 2, .reference_extent = EXTENT, .debug_name = "clusters graph"}};

    for (const ShadowMethod method : {ShadowMethod::CASCADES, ShadowMethod::VIRTUAL})
    {
        SCOPED_TRACE(std::format("{}", method));
        shadow.method = method;
        for (const auto& [renderer, sun] : {std::pair{&meshes, meshes_sun}, std::pair{&clusters, clusters_sun}})
        {
            LightDescription light = renderer->scene().light(sun);
            light.shadow = shadow;
            renderer->scene().update_light(sun, light);
        }
        // Until every page the view wants is resident and the page tables hold it, a few frames after the method changed (the
        // virtual shadow map's pages are drawn by its first frames).
        std::uint64_t meshes_ran = 0;
        std::uint64_t clusters_ran = 0;
        std::uint32_t quiet = 0;
        std::uint32_t frames = 0;
        const auto deadline = std::chrono::steady_clock::now() + STREAMING_TIME_LIMIT;
        while ((quiet < 4 || frames < 4) && std::chrono::steady_clock::now() < deadline)
        {
            meshes_ran = frame(meshes_graph, meshes, meshes_reads);
            clusters_ran = frame(clusters_graph, clusters, clusters_reads);
            quiet = settled() ? quiet + 1 : 0;
            ++frames;
        }
        ASSERT_GE(quiet, 4U) << "the view's pages were not streamed in within " << STREAMING_TIME_LIMIT;
        const std::vector<std::byte> expected = meshes_reader.read(meshes_ran).output;
        const std::vector<std::byte> drawn = clusters_reader.read(clusters_ran).output;
        ASSERT_EQ(expected.size(), drawn.size());

        // The shadow factor (gray, the red channel): shadowed pixels in either picture, and those whose factors differ by more than a
        // quarter — only along the shadows' edges.
        std::uint32_t shadowed = 0;
        std::uint32_t lit = 0;
        std::uint32_t differing = 0;
        for (std::size_t pixel = 0; pixel < expected.size() / 4; ++pixel)
        {
            const int a = std::to_integer<int>(expected[pixel * 4]);
            const int b = std::to_integer<int>(drawn[pixel * 4]);
            shadowed += a < 128 ? 1U : 0U;
            lit += a >= 128 ? 1U : 0U;
            differing += std::abs(a - b) > 64 ? 1U : 0U;
        }
        const std::uint32_t pixels = EXTENT.width * EXTENT.height;
        std::println("{}: {} pixels shadowed, {} lit, {} differing", method, shadowed, lit, differing);
        EXPECT_GT(shadowed, pixels / 50) << "the toruses cast shadows";
        EXPECT_GT(lit, pixels / 4);
        EXPECT_LE(differing * 100, shadowed) << "pixels whose shadow factors differ: at most 1 % of the shadowed ones";
        if (const char* const pictures = std::getenv("GFX_TEST_PICTURE_DIRECTORY"); pictures != nullptr)
        {
            render_graph_examples::write_file(std::filesystem::path{pictures} / std::format("renderer_shadows_of_meshes_{}_device{}.png", method, GetParam()),
                                              render_graph_examples::encode_png(RgbaImage{.extent = EXTENT, .rgba = expected}));
        }
        expect_reference(RgbaImage{.extent = EXTENT, .rgba = drawn}, std::format("virtual_geometry_shadows_{}", to_lower(std::format("{}", method))), GetParam());
    }
    EXPECT_GT(clusters.statistics().virtual_shadow_levels, 0U);
}

TEST_P(GeometryRendererTest, TransparentMaterialsAreRefusedOnVirtualizedGeometry)
{
    // Transparency draws ordinary meshes only (render-design.md R12a): a BLEND material is refused for an instance of virtualized
    // geometry by add_instance, set_material and update_material alike, and the scene keeps what it had.
    std::unique_ptr<Cooked> cooked = cook(1, torus(64, 24, 1.0F, 0.35F));
    const std::array<Cooked*, 1> geometries{cooked.get()};
    stream(geometries, cooked->view.page_count());
    m_first = cooked->handle;

    Renderer renderer{*m_device, description()};
    renderer.set_virtual_geometry_source(m_source.get());
    const MaterialHandle solid = renderer.scene().add_material({.base_color = {.x = 0.6F, .y = 0.6F, .z = 0.65F, .w = 1.0F}});
    const MaterialHandle glass =
        renderer.scene().add_material({.base_color = {.x = 0.6F, .y = 0.7F, .z = 0.9F, .w = 0.4F}, .alpha_mode = AlphaMode::BLEND});
    const MeshHandle mesh = renderer.scene().add_virtualized_mesh(m_source->mesh_description(cooked->handle, 0));
    EXPECT_THROW((void)renderer.scene().add_instance({.mesh = mesh, .material = glass}), InvalidUsageError);
    EXPECT_EQ(renderer.scene().statistics().instances, 0U);
    const InstanceHandle instance = renderer.scene().add_instance({.mesh = mesh, .material = solid});
    EXPECT_THROW(renderer.scene().set_material(instance, glass), InvalidUsageError);
    EXPECT_THROW(renderer.scene().update_material(solid, {.base_color = {.x = 0.6F, .y = 0.6F, .z = 0.65F, .w = 0.5F}, .alpha_mode = AlphaMode::BLEND}),
                 InvalidUsageError);
    // The material is still SOLID and still the instance's: it can be removed only with the instance gone, glass at once.
    EXPECT_THROW(renderer.scene().remove_material(solid), InvalidUsageError);
    renderer.scene().remove_material(glass);
    EXPECT_EQ(renderer.scene().statistics().instances, 1U);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(GeometryRendererTest, ProxiesAreClosedMeshesNearTheSurfaceWithinTheirBudgets)
{
    // A torus's ray-tracing proxies: within budgets with its pages read from the pack (and the same from memory), and of the root
    // pages alone without a reader. Each at most its budget (or the coarsest level), closed (every directed edge has its opposite
    // once: the welded clusters of a level), every vertex within the level's error of the torus; a smaller budget a coarser level.
    // The scene links a virtualized mesh to its proxy, refuses a virtualized proxy and keeps a proxy while it stands for a mesh.
    constexpr float MAJOR = 1.0F;
    constexpr float MINOR = 0.35F;
    std::unique_ptr<Cooked> cooked = cook(10, torus(160, 48, MAJOR, MINOR));
    const std::array<Cooked*, 1> geometries{cooked.get()};
    stream(geometries, cooked->view.page_count() + 8);
    m_first = cooked->handle;
    assets::FilesystemGeometryPageReader packed{m_filesystem, cooked->view}; // the fixture maps its pack
    assets::MemoryGeometryPageReader in_memory{cooked->pages};
    assets::VirtualFilesystem unbuffered{m_io};                              // the same pack read unbuffered
    ASSERT_TRUE(unbuffered.mount({.path = utf8(m_scratch->path() / "geometry.gfxpack"), .access = assets::MountAccess::READ, .unbuffered = true}));
    assets::FilesystemGeometryPageReader read{unbuffered, cooked->view};
    std::uint32_t previous_level = 0;
    std::uint32_t coarsest = 0;
    for (std::uint32_t group = 0; group < cooked->view.group_count(); ++group)
    {
        coarsest = std::max(coarsest, cooked->view.group(group).level);
    }
    for (const std::uint32_t budget : {4096U, 512U, 0U})
    {
        SCOPED_TRACE(budget == 0 ? std::string{"the root pages alone"} : std::format("at most {} triangles", budget));
        const std::expected<renderer_assets::GeometryProxy, assets::AssetError> proxy =
            budget == 0 ? m_source->proxy_mesh(cooked->handle, 0, 4096) : m_source->proxy_mesh(cooked->handle, 0, budget, &packed);
        ASSERT_TRUE(proxy.has_value()) << proxy.error().message;
        const std::size_t triangles = proxy->indices.size() / 3;
        std::println("{} triangles at level {} of {} (error {:.4f} m), {} vertices", triangles, proxy->level, coarsest, proxy->error, proxy->vertices.size());
        EXPECT_GT(triangles, 0U);
        if (budget != 0)
        {
            EXPECT_LE(triangles, budget);
            EXPECT_LT(proxy->level, coarsest) << "a level finer than the coarsest fits the budget";
            for (assets::GeometryPageReader* other : std::initializer_list<assets::GeometryPageReader*>{&in_memory, &read})
            {
                const std::expected<renderer_assets::GeometryProxy, assets::AssetError> same = m_source->proxy_mesh(cooked->handle, 0, budget, other);
                ASSERT_TRUE(same.has_value()) << same.error().message;
                EXPECT_EQ(same->indices, proxy->indices) << "page data mapped, in memory or read unbuffered";
            }
        }
        EXPECT_GT(proxy->level, 0U) << "the finest level has more triangles than any budget";
        EXPECT_GT(proxy->error, 0.0F);
        EXPECT_GT(proxy->level, previous_level) << "a smaller budget (or the root pages alone), a coarser level";
        previous_level = proxy->level;
        std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> edges;
        for (std::size_t triangle = 0; triangle < triangles; ++triangle)
        {
            for (std::size_t corner = 0; corner < 3; ++corner)
            {
                ++edges[{proxy->indices[triangle * 3 + corner], proxy->indices[triangle * 3 + (corner + 1) % 3]}];
            }
        }
        std::size_t open = 0;
        for (const auto& [edge, count] : edges)
        {
            const auto opposite = edges.find({edge.second, edge.first});
            open += count != 1 || opposite == edges.end() || opposite->second != 1 ? 1U : 0U;
        }
        EXPECT_EQ(open, 0U) << "directed edges without their single opposite";
        float farthest = 0.0F;
        for (const MeshVertex& vertex : proxy->vertices)
        {
            const float ring = std::hypot(vertex.position.x, vertex.position.z) - MAJOR;
            farthest = std::max(farthest, std::abs(std::hypot(ring, vertex.position.y) - MINOR));
        }
        EXPECT_LE(farthest, proxy->error + 1.0e-3F) << "every vertex within the level's error of the torus (and the position grid)";
    }

    // The scene's link.
    Renderer renderer{*m_device, description()};
    const std::expected<renderer_assets::GeometryProxy, assets::AssetError> proxy = m_source->proxy_mesh(cooked->handle, 0);
    ASSERT_TRUE(proxy.has_value());
    const MeshHandle ordinary = renderer.scene().add_mesh({.vertices = proxy->vertices, .indices = proxy->indices, .debug_name = "proxy"});
    VirtualizedMeshDescription described = m_source->mesh_description(cooked->handle, 0);
    described.proxy = ordinary;
    const MeshHandle virtualized = renderer.scene().add_virtualized_mesh(described);
    EXPECT_EQ(renderer.scene().ray_tracing_mesh(virtualized), ordinary);
    EXPECT_EQ(renderer.scene().ray_tracing_mesh(ordinary), ordinary);
    const MeshHandle bare = renderer.scene().add_virtualized_mesh(m_source->mesh_description(cooked->handle, 0));
    EXPECT_FALSE(renderer.scene().ray_tracing_mesh(bare).is_valid());
    VirtualizedMeshDescription virtualized_proxy = m_source->mesh_description(cooked->handle, 0);
    virtualized_proxy.proxy = bare;
    EXPECT_THROW((void)renderer.scene().add_virtualized_mesh(virtualized_proxy), InvalidUsageError);
    EXPECT_THROW(renderer.scene().remove_mesh(ordinary), InvalidUsageError) << "the proxy stands for a virtualized mesh";
    renderer.scene().remove_mesh(virtualized);
    renderer.scene().remove_mesh(ordinary);
    renderer.scene().remove_mesh(bare);
    EXPECT_EQ(renderer.scene().statistics().meshes, 0U);
}

/// One scene drawn by renderers of different rasterization settings: toruses of virtualized geometry near and far (the far ones'
/// clusters a few pixels across) over an ordinary ground, every page resident; each renderer's settled pictures.
class RasterizationTest : public GeometryRendererTest
{
protected:
    static constexpr std::array<DebugView, 3> VIEWS{DebugView::GEOMETRY_CLUSTERS, DebugView::DEPTH, DebugView::SHADED};

    struct Drawn
    {
        std::array<std::vector<std::byte>, VIEWS.size()> outputs{};
        std::array<std::vector<std::uint32_t>, VIEWS.size()> visibility{};
        ViewCounters counters{};
        RendererStatistics statistics{};
    };

    void SetUp() override
    {
        GeometryRendererTest::SetUp();
        if (IsSkipped() || HasFatalFailure())
        {
            return;
        }
        m_cooked = cook(7, torus(160, 48, 1.0F, 0.35F));
        const std::array<Cooked*, 1> geometries{m_cooked.get()};
        stream(geometries, m_cooked->view.page_count() + 8);
        m_first = m_cooked->handle;
    }

    void release_device_objects() override
    {
        m_cooked.reset();
        GeometryRendererTest::release_device_objects();
    }

    /// The scene drawn by a renderer of @p description until every page its views want is resident (a few frames in a row); with
    /// @p path, the camera first walks it, a frame a point, settled at its first. The views have @p extent (the aspect ratio of
    /// EXTENT) and @p render_scale.
    auto draw_settled(const RendererDescription& description,
                      std::span<const Vector3> path = {},
                      Extent extent = EXTENT,
                      float render_scale = 1.0F) -> Drawn
    {
        const auto view_of = [&](Vector3 eye, Vector3 target, DebugView debug_view)
        {
            ViewDescription view = camera_view(eye, target, CullingMode::FRUSTUM_AND_OCCLUSION, debug_view);
            view.extent = extent;
            view.render_scale = render_scale;
            return view;
        };
        Renderer renderer{*m_device, description};
        renderer.set_virtual_geometry_source(m_source.get());
        TestScene scene{};
        const MeshHandle plane = renderer.scene().add_mesh({.vertices = scene.data[TestScene::PLANE].vertices, .indices = scene.data[TestScene::PLANE].indices});
        const MaterialHandle ground = renderer.scene().add_material({.base_color = {.x = 0.5F, .y = 0.5F, .z = 0.5F, .w = 1.0F}, .roughness = 0.8F});
        (void)renderer.scene().add_instance({.mesh = plane, .material = ground, .transform = {.translation = {.x = 8.0F, .z = 4.0F}}});
        const MeshHandle mesh = renderer.scene().add_virtualized_mesh(m_source->mesh_description(m_cooked->handle, 0));
        const MaterialHandle solid = renderer.scene().add_material({.base_color = {.x = 0.8F, .y = 0.3F, .z = 0.2F, .w = 1.0F}, .roughness = 0.4F});
        const MaterialHandle sided = renderer.scene().add_material({.base_color = {.x = 0.2F, .y = 0.5F, .z = 0.8F, .w = 1.0F}, .double_sided = true});
        for (std::uint32_t index = 0; index < 12; ++index)
        {
            // Three near, nine far (two rows); every other one double-sided.
            const bool near = index < 3;
            const float x = near ? 5.5F + 2.5F * static_cast<float>(index) : 2.0F + 2.0F * static_cast<float>((index - 3) % 6);
            const float z = near ? 4.0F - static_cast<float>(index) : -14.0F - 10.0F * static_cast<float>((index - 3) / 6);
            const Quaternion tilt = normalized(Quaternion{.x = 0.3F * static_cast<float>(index % 4), .y = 0.2F * static_cast<float>(index % 3), .w = 1.0F});
            (void)renderer.scene().add_instance({.mesh = mesh,
                                                 .material = index % 2 == 0 ? solid : sided,
                                                 .transform = {.translation = {.x = x, .y = 1.25F, .z = z}, .rotation = tilt}});
        }
        (void)renderer.scene().add_light({.kind = LightKind::DIRECTIONAL,
                                          .direction = normalized(Vector3{.x = 0.4F, .y = -0.8F, .z = -0.45F}),
                                          .color = {.x = 1.0F, .y = 0.96F, .z = 0.9F},
                                          .intensity = 2.5F});
        const Vector3 eye{.x = 8.0F, .y = 3.0F, .z = 11.0F};
        const Vector3 target{.x = 8.0F, .y = 1.0F, .z = 0.0F};
        std::vector<ViewHandle> views;
        std::vector<std::unique_ptr<ViewReader>> readers;
        std::vector<std::pair<ViewHandle, ViewReader*>> reads;
        for (const DebugView debug_view : VIEWS)
        {
            views.push_back(renderer.add_view(view_of(path.empty() ? eye : path.front(), target, debug_view)));
            readers.push_back(std::make_unique<ViewReader>(*m_device, extent, 256));
            reads.emplace_back(views.back(), readers.back().get());
        }
        RenderGraph graph{*m_device, {.frames_in_flight = 2, .reference_extent = extent, .debug_name = "test graph"}};
        std::uint64_t ran = 0;
        const auto settle = [&]
        {
            std::uint32_t quiet = 0;
            const auto deadline = std::chrono::steady_clock::now() + STREAMING_TIME_LIMIT;
            while (quiet < 4 && std::chrono::steady_clock::now() < deadline)
            {
                ran = frame(graph, renderer, reads);
                quiet = settled() ? quiet + 1 : 0;
            }
            EXPECT_EQ(quiet, 4U) << "the views' pages were not streamed in within " << STREAMING_TIME_LIMIT;
        };
        if (!path.empty())
        {
            settle();
            for (const Vector3 point : path)
            {
                for (std::size_t view = 0; view < VIEWS.size(); ++view)
                {
                    renderer.update_view(views[view], view_of(point, target, VIEWS[view]));
                }
                ran = frame(graph, renderer, reads);
            }
            for (std::size_t view = 0; view < VIEWS.size(); ++view)
            {
                renderer.update_view(views[view], view_of(eye, target, VIEWS[view]));
            }
        }
        settle();
        Drawn drawn{.statistics = renderer.statistics()};
        for (std::size_t view = 0; view < VIEWS.size(); ++view)
        {
            ViewReadback readback = readers[view]->read(ran);
            drawn.outputs[view] = std::move(readback.output);
            drawn.visibility[view] = std::move(readback.visibility);
        }
        drawn.counters = renderer.counters(views[0], ran).value_or(ViewCounters{});
        return drawn;
    }

    std::unique_ptr<Cooked> m_cooked{};
};

/// Pixels of @p first and @p second whose channels differ by more than @p tolerance.
auto
differing_pixels(std::span<const std::byte> first,
                 std::span<const std::byte> second,
                 int tolerance) -> std::uint32_t
{
    std::uint32_t differing = 0;
    for (std::size_t pixel = 0; pixel < first.size() / 4; ++pixel)
    {
        bool differs = false;
        for (std::size_t channel = 0; channel < 3; ++channel)
        {
            differs = differs || std::abs(std::to_integer<int>(first[pixel * 4 + channel]) - std::to_integer<int>(second[pixel * 4 + channel])) > tolerance;
        }
        differing += differs ? 1U : 0U;
    }
    return differing;
}

TEST_P(RasterizationTest, SmallClustersRasterizedInSoftwareShowWhatTheHardwareDraws)
{
    // The same scene with the hardware drawing every cluster and with the software rasterizer drawing the small ones (32-bit atomics):
    // the clusters' colors, the depths and the shaded pictures are the same (the hardware's rasterization rules followed: vertices
    // snapped to 1/256 pixel, pixel centers, the top-left rule — both GPUs here match it to the pixel; a few pixels are allowed for a
    // GPU whose arithmetic rounds a snapped vertex the other way), the software rasterizer drew most clusters, the hardware path none.
    RendererDescription hardware = description();
    hardware.software_rasterization_pixels = 0;
    RendererDescription software = description();
    software.software_rasterization_pixels = 64;
    software.wide_software_rasterization = false;
    const Drawn expected = draw_settled(hardware);
    const Drawn drawn = draw_settled(software);
    EXPECT_EQ(expected.counters.geometry_software, 0U);
    const std::uint32_t clusters = drawn.counters.geometry_first_phase + drawn.counters.geometry_second_phase;
    std::println("software: {} of {} clusters drawn in software", drawn.counters.geometry_software, clusters);
    EXPECT_GT(drawn.counters.geometry_software * 2, clusters) << "most clusters are small on the view";
    for (std::size_t view = 0; view < VIEWS.size(); ++view)
    {
        SCOPED_TRACE(std::format("{}", VIEWS[view]));
        const std::uint32_t differing = differing_pixels(expected.outputs[view], drawn.outputs[view], VIEWS[view] == DebugView::SHADED ? 8 : 1);
        std::println("{}: {} pixels differ", VIEWS[view], differing);
        EXPECT_LE(differing, 4U);
        if (const char* const pictures = std::getenv("GFX_TEST_PICTURE_DIRECTORY"); pictures != nullptr)
        {
            for (const auto& [name, output] : {std::pair{"hardware", &expected.outputs[view]}, std::pair{"software", &drawn.outputs[view]}})
            {
                render_graph_examples::write_file(std::filesystem::path{pictures} / std::format("renderer_rasterization_{}_{}_device{}.png", name, to_lower(std::format("{}", VIEWS[view])), GetParam()),
                                                  render_graph_examples::encode_png(RgbaImage{.extent = EXTENT, .rgba = *output}));
            }
        }
    }
}

TEST_P(GeometryRendererTest, EdgesThroughPixelCentersFollowTheHardwaresFillRule)
{
    // A grid of 1 m squares (random heights) whose vertices land exactly on pixel centers of orthographic views along it: every edge
    // crosses pixel centers, so only the fill rule decides which triangle covers them; and the same grid moved by three quarters of a
    // subpixel (1/1024 m here), where snapping to the nearest subpixel rather than down moves every edge across pixel centers. Seen
    // from the front, the software rasterizer covers exactly the pixels the hardware covers, with the same triangles; seen from behind
    // without culling (no backface cones), it draws no back face of the single-sided grid.
    constexpr std::uint32_t COLUMNS = 64;
    constexpr std::uint32_t ROWS = 32;
    const auto make_grid = [](float offset) -> SourceMesh
    {
        SourceMesh grid;
        for (std::uint32_t row = 0; row <= ROWS; ++row)
        {
            for (std::uint32_t column = 0; column <= COLUMNS; ++column)
            {
                const std::uint32_t hashed = (column * 73856093U) ^ (row * 19349663U);
                const float height = static_cast<float>(hashed % 1024U) / 4096.0F; // up to a quarter meter, on the cooking's grid
                grid.positions.push_back({-29.875F + offset + static_cast<float>(column), -15.25F + offset + static_cast<float>(row), height});
                grid.normals.push_back({0.0F, 0.0F, 1.0F});
                grid.uvs.push_back({static_cast<float>(column) / COLUMNS, static_cast<float>(row) / ROWS});
            }
        }
        for (std::uint32_t row = 0; row < ROWS; ++row)
        {
            for (std::uint32_t column = 0; column < COLUMNS; ++column)
            {
                const std::uint32_t a = row * (COLUMNS + 1) + column;
                const std::uint32_t b = a + 1;
                const std::uint32_t c = a + COLUMNS + 1;
                const std::uint32_t d = c + 1;
                grid.indices.insert(grid.indices.end(), {a, b, d, a, d, c}); // counter-clockwise seen from +z
            }
        }
        return grid;
    };
    std::unique_ptr<Cooked> aligned = cook(8, make_grid(0.0F));
    std::unique_ptr<Cooked> moved = cook(9, make_grid(3.0F / 4096.0F)); // a subpixel is 1/1024 m: three quarters of one
    const std::array<Cooked*, 2> geometries{aligned.get(), moved.get()};
    stream(geometries, aligned->view.page_count() + moved->view.page_count() + 8);

    // Orthographic views of 0.25 m pixels: from +z looking down -z (identity orientation), and from -z (half a turn about y).
    const auto orthographic = [](Vector3 position, Quaternion orientation) -> ViewDescription
    {
        return {.camera = {.projection = camera::OrthographicProjection{.left = -30.0F, .right = 30.0F, .bottom = -16.875F, .top = 16.875F, .near_plane = 0.1F, .far_plane = 100.0F},
                           .position = position,
                           .orientation = orientation},
                .extent = EXTENT,
                .debug_view = DebugView::GEOMETRY_CLUSTERS,
                .culling = CullingMode::NONE,
                .geometry_pixel_error = 0.05F,
                .debug_name = "test view"};
    };
    struct Drawn
    {
        std::array<ViewReadback, 2> views{};
        std::uint32_t software = 0;
    };
    const auto draw = [&](const Cooked& cooked, std::uint32_t software_pixels) -> Drawn
    {
        m_first = cooked.handle;
        RendererDescription settings = description();
        settings.software_rasterization_pixels = software_pixels;
        settings.wide_software_rasterization = false;
        Renderer renderer{*m_device, settings};
        renderer.set_virtual_geometry_source(m_source.get());
        const MeshHandle mesh = renderer.scene().add_virtualized_mesh(m_source->mesh_description(cooked.handle, 0));
        const MaterialHandle material = renderer.scene().add_material({.base_color = {.x = 0.6F, .y = 0.6F, .z = 0.6F, .w = 1.0F}});
        (void)renderer.scene().add_instance({.mesh = mesh, .material = material});
        const ViewHandle front = renderer.add_view(orthographic({.z = 10.0F}, Quaternion{}));
        const ViewHandle back = renderer.add_view(orthographic({.z = -10.0F}, Quaternion{.y = 1.0F, .w = 0.0F}));
        ViewReader front_reader{*m_device, EXTENT, 256};
        ViewReader back_reader{*m_device, EXTENT, 256};
        const std::array reads{std::pair{front, &front_reader}, std::pair{back, &back_reader}};
        RenderGraph graph{*m_device, {.frames_in_flight = 2, .reference_extent = EXTENT, .debug_name = "test graph"}};
        std::uint64_t ran = 0;
        std::uint32_t quiet = 0;
        const auto deadline = std::chrono::steady_clock::now() + STREAMING_TIME_LIMIT;
        while (quiet < 4 && std::chrono::steady_clock::now() < deadline)
        {
            ran = frame(graph, renderer, reads);
            quiet = settled() ? quiet + 1 : 0;
        }
        EXPECT_EQ(quiet, 4U) << "the views' pages were not streamed in within " << STREAMING_TIME_LIMIT;
        return {.views = {front_reader.read(ran), back_reader.read(ran)},
                .software = renderer.counters(front, ran).value_or(ViewCounters{}).geometry_software +
                            renderer.counters(back, ran).value_or(ViewCounters{}).geometry_software};
    };
    for (const Cooked* cooked : geometries)
    {
        SCOPED_TRACE(cooked == aligned.get() ? "vertices on pixel centers" : "vertices three quarters of a subpixel off");
        const Drawn hardware = draw(*cooked, 0);
        const Drawn software = draw(*cooked, 64);
        EXPECT_EQ(hardware.software, 0U);
        EXPECT_GT(software.software, 0U) << "the grid's clusters are small on the views";
        for (std::size_t view = 0; view < 2; ++view)
        {
            SCOPED_TRACE(view == 0 ? "from the front" : "from behind");
            std::uint32_t covered = 0;
            std::uint32_t coverage_differs = 0;
            std::uint32_t triangle_differs = 0;
            const std::vector<std::uint32_t>& expected = hardware.views[view].visibility;
            const std::vector<std::uint32_t>& drawn = software.views[view].visibility;
            for (std::size_t pixel = 0; pixel < expected.size() / 2; ++pixel)
            {
                covered += expected[pixel * 2] != 0 ? 1U : 0U;
                coverage_differs += (expected[pixel * 2] != 0) != (drawn[pixel * 2] != 0) ? 1U : 0U;
                triangle_differs += expected[pixel * 2] != 0 && drawn[pixel * 2] != 0 && expected[pixel * 2 + 1] != drawn[pixel * 2 + 1] ? 1U : 0U;
            }
            std::println("{} pixels covered, coverage differs on {}, the triangle on {}", covered, coverage_differs, triangle_differs);
            if (view == 0)
            {
                EXPECT_GT(covered, EXTENT.width * EXTENT.height / 2);
            }
            else
            {
                EXPECT_EQ(covered, 0U) << "the hardware draws no back face";
            }
            EXPECT_EQ(coverage_differs, 0U);
            EXPECT_EQ(triangle_differs, 0U);
            EXPECT_EQ(differing_pixels(hardware.views[view].output, software.views[view].output, 0), 0U) << "the clusters' colors";
        }
    }
}

TEST_P(RasterizationTest, AtARenderScaleTheCornerHoldsWhatASmallerViewDraws)
{
    // Dynamic resolution (render-design.md R11a): views of 240 × 135 at render scale 0.6 render the pixel grid views of 144 × 81 render
    // (the same projection): with the software rasterizer drawing the small clusters (its buffer sized for the view's extent and laid
    // out by the render extent, its merge confined to the render extent) and the clusters' levels chosen in render pixels, the
    // visibility of the corner is the smaller views' to the bit.
    constexpr Extent SMALL{.width = 144, .height = 81, .depth = 1};
    RendererDescription software = description();
    software.software_rasterization_pixels = 64;
    software.wide_software_rasterization = false;
    const Drawn scaled = draw_settled(software, {}, EXTENT, 0.6F);
    const Drawn small = draw_settled(software, {}, SMALL, 1.0F);
    EXPECT_GT(scaled.counters.geometry_software, 0U);
    EXPECT_EQ(scaled.counters.geometry_software, small.counters.geometry_software);
    for (std::size_t view = 0; view < VIEWS.size(); ++view)
    {
        std::uint32_t differing = 0;
        std::uint32_t covered = 0;
        for (std::uint32_t y = 0; y < SMALL.height; ++y)
        {
            for (std::uint32_t x = 0; x < SMALL.width; ++x)
            {
                const std::size_t corner = (std::size_t{y} * EXTENT.width + x) * 2;
                const std::size_t whole = (std::size_t{y} * SMALL.width + x) * 2;
                differing += scaled.visibility[view][corner] != small.visibility[view][whole] ||
                                     scaled.visibility[view][corner + 1] != small.visibility[view][whole + 1]
                                 ? 1U
                                 : 0U;
                covered += small.visibility[view][whole] != 0 ? 1U : 0U;
            }
        }
        std::println("{}: {} of the corner's pixels differ ({} covered)", to_string(VIEWS[view]), differing, covered);
        EXPECT_EQ(differing, 0U) << to_string(VIEWS[view]);
        EXPECT_GT(covered, SMALL.width * SMALL.height / 4);
    }
}

TEST_P(RasterizationTest, SoftwareRasterizedPixelsLastOneFrame)
{
    // The view's raster buffer is kept from frame to frame, cleared by each frame's merge: the camera walks past the field (the small
    // clusters' pixels landing elsewhere every frame), then back; the pictures are the hardware's drawn from the last place directly.
    RendererDescription hardware_description = description();
    hardware_description.software_rasterization_pixels = 0;
    const Drawn hardware = draw_settled(hardware_description);
    RendererDescription software_description = description();
    software_description.software_rasterization_pixels = 64;
    software_description.wide_software_rasterization = false;
    std::vector<Vector3> path;
    for (std::uint32_t step = 0; step < 24; ++step)
    {
        path.push_back({.x = 4.0F + 0.5F * static_cast<float>(step), .y = 3.0F + 0.1F * static_cast<float>(step % 5), .z = 13.0F - 0.2F * static_cast<float>(step)});
    }
    const Drawn software = draw_settled(software_description, path);
    EXPECT_GT(software.counters.geometry_software, 0U);
    for (std::size_t view = 0; view < VIEWS.size(); ++view)
    {
        const std::uint32_t differing = differing_pixels(hardware.outputs[view], software.outputs[view], 2);
        std::println("{}: {} pixels differ", to_string(VIEWS[view]), differing);
        EXPECT_LE(differing, 4U);
    }
}

/// RasterizationTest on devices with mesh shaders (enabled).
class MeshShadingTest : public RasterizationTest
{
protected:
    [[nodiscard]] auto required_features() const -> std::vector<DeviceFeature> override
    {
        return {DeviceFeature::MESH_SHADER};
    }
};

TEST_P(MeshShadingTest, MeshShadedClustersAreTheVertexPulledOnesToTheBit)
{
    // The same scene drawn by vertex pulling and by mesh shading (the software rasterizer off in both): every picture the same.
    RendererDescription pulled = description();
    pulled.software_rasterization_pixels = 0;
    pulled.geometry_mesh_shading = false;
    RendererDescription meshes = pulled;
    meshes.geometry_mesh_shading = true;
    const Drawn expected = draw_settled(pulled);
    const Drawn drawn = draw_settled(meshes);
    EXPECT_FALSE(expected.statistics.geometry_mesh_shading);
    EXPECT_TRUE(drawn.statistics.geometry_mesh_shading);
    EXPECT_GT(drawn.counters.geometry_triangles, 0U);
    for (std::size_t view = 0; view < VIEWS.size(); ++view)
    {
        SCOPED_TRACE(std::format("{}", VIEWS[view]));
        EXPECT_EQ(differing_pixels(expected.outputs[view], drawn.outputs[view], 0), 0U);
    }
}

/// RasterizationTest on devices with 64-bit atomics (enabled).
class WideRasterizationTest : public RasterizationTest
{
protected:
    [[nodiscard]] auto required_features() const -> std::vector<DeviceFeature> override
    {
        return {DeviceFeature::SHADER_INTEGER64_ATOMICS};
    }
};

TEST_P(WideRasterizationTest, OneWideAtomicKeepsWhatTwoNarrowOnesKeep)
{
    // The software rasterizer's two passes of 32-bit atomics (the depth, then the largest payload at it) and its one pass of 64-bit
    // atomics (the largest depth and payload together) keep the same fragment: every picture the same.
    RendererDescription narrow = description();
    narrow.software_rasterization_pixels = 64;
    narrow.wide_software_rasterization = false;
    RendererDescription wide = narrow;
    wide.wide_software_rasterization = true;
    const Drawn expected = draw_settled(narrow);
    const Drawn drawn = draw_settled(wide);
    EXPECT_FALSE(expected.statistics.wide_software_rasterization);
    EXPECT_TRUE(drawn.statistics.wide_software_rasterization);
    EXPECT_GT(drawn.counters.geometry_software, 0U);
    for (std::size_t view = 0; view < VIEWS.size(); ++view)
    {
        SCOPED_TRACE(std::format("{}", VIEWS[view]));
        EXPECT_EQ(differing_pixels(expected.outputs[view], drawn.outputs[view], 0), 0U);
    }
}

/// RasterizationTest with mesh shaders and 64-bit atomics enabled where the device offers them (measurements of every path it has).
class MeasuredRasterizationTest : public RasterizationTest
{
protected:
    [[nodiscard]] auto required_features() const -> std::vector<DeviceFeature> override
    {
        std::vector<DeviceFeature> features;
        for (const DeviceFeature feature : {DeviceFeature::MESH_SHADER, DeviceFeature::SHADER_INTEGER64_ATOMICS})
        {
            if (m_physical_device->supports(feature))
            {
                features.push_back(feature);
            }
        }
        return features;
    }
};

TEST_P(MeasuredRasterizationTest, TheRasterizationPassesAreMeasured)
{
    // A field of 400 toruses (15 360 triangles each at the finest level) from 4 m to 80 m at 1920 × 1080, one pixel of error: the GPU
    // time of the visibility passes and of the software rasterizer's, drawn by vertex pulling alone, with the software rasterizer
    // (two narrow passes, one wide pass) and by mesh shading where the device offers it.
    constexpr Extent LARGE{.width = 1920, .height = 1080, .depth = 1};
    struct Setting
    {
        std::string_view name;
        std::uint32_t software_pixels;
        bool wide;
        bool mesh;
    };
    const std::array settings{Setting{"vertex pulling", 0, false, false}, Setting{"software rasterizer, narrow", 32, false, false},
                              Setting{"software rasterizer, wide", 32, true, false}, Setting{"mesh shading", 0, false, true},
                              Setting{"mesh shading + software, wide", 32, true, true}};
    std::println("{}: GPU time of each pass", m_physical_device->properties().name);
    for (const Setting& setting : settings)
    {
        RendererDescription settings_description = description();
        settings_description.maximum_geometry_candidates = DEFAULT_MAXIMUM_GEOMETRY_CANDIDATES;
        settings_description.scene.maximum_instances = 1024;
        settings_description.software_rasterization_pixels = setting.software_pixels;
        settings_description.wide_software_rasterization = setting.wide;
        settings_description.geometry_mesh_shading = setting.mesh;
        Renderer renderer{*m_device, settings_description};
        if (setting.mesh && !renderer.statistics().geometry_mesh_shading)
        {
            std::println("  {:<36} (no mesh shaders)", setting.name);
            continue;
        }
        if (setting.wide && !renderer.statistics().wide_software_rasterization)
        {
            std::println("  {:<36} (no 64-bit atomics: two narrow passes)", setting.name);
        }
        renderer.set_virtual_geometry_source(m_source.get());
        const MeshHandle mesh = renderer.scene().add_virtualized_mesh(m_source->mesh_description(m_cooked->handle, 0));
        const MaterialHandle solid = renderer.scene().add_material({.base_color = {.x = 0.8F, .y = 0.3F, .z = 0.2F, .w = 1.0F}, .roughness = 0.4F});
        for (std::uint32_t index = 0; index < 400; ++index)
        {
            const float column = static_cast<float>(index % 20) - 9.5F;
            const float row = static_cast<float>(index / 20);
            const Quaternion tilt = normalized(Quaternion{.x = 0.3F * static_cast<float>(index % 4), .y = 0.2F * static_cast<float>(index % 3), .w = 1.0F});
            (void)renderer.scene().add_instance({.mesh = mesh,
                                                 .material = solid,
                                                 .transform = {.translation = {.x = column * (1.0F + 0.25F * row), .y = 1.25F, .z = -4.0F * row}, .rotation = tilt}});
        }
        (void)renderer.scene().add_light({.kind = LightKind::DIRECTIONAL, .direction = normalized(Vector3{.x = 0.4F, .y = -0.8F, .z = -0.45F}), .intensity = 2.5F});
        ViewDescription measured{.camera = test_camera({.y = 4.0F, .z = 6.0F}, {.y = 1.0F, .z = -20.0F}, static_cast<float>(LARGE.width) / static_cast<float>(LARGE.height)),
                                 .extent = LARGE,
                                 .debug_view = DebugView::SHADED,
                                 .culling = CullingMode::FRUSTUM_AND_OCCLUSION,
                                 .geometry_pixel_error = 1.0F,
                                 .debug_name = "measured view"};
        const ViewHandle view = renderer.add_view(measured);
        RenderGraph graph{*m_device, {.frames_in_flight = 2, .reference_extent = LARGE, .debug_name = "test graph"}};
        std::map<std::string, double> totals{};
        std::uint32_t timed = 0;
        std::uint32_t quiet = 0;
        ViewCounters counters{};
        const auto deadline = std::chrono::steady_clock::now() + STREAMING_TIME_LIMIT;
        while (timed < 10 && std::chrono::steady_clock::now() < deadline)
        {
            const std::uint64_t ran = frame(graph, renderer, {});
            quiet = settled() ? quiet + 1 : 0;
            counters = renderer.counters(view, ran).value_or(ViewCounters{});
            const std::span<const PassTiming> timings = graph.pass_timings();
            if (quiet >= 4 && !timings.empty())
            {
                ++timed;
                for (const PassTiming& timing : timings)
                {
                    totals[std::string{timing.name}] += timing.milliseconds;
                }
            }
        }
        ASSERT_GT(timed, 0U) << "the field's pages were not streamed in within " << STREAMING_TIME_LIMIT;
        double visibility = 0.0;
        double software = 0.0;
        double culling = 0.0;
        for (const auto& [name, milliseconds] : totals)
        {
            if (name.find("visibility") != std::string::npos)
            {
                visibility += milliseconds / timed;
            }
            else if (name.find("software") != std::string::npos)
            {
                software += milliseconds / timed;
            }
            else if (name.find("cluster") != std::string::npos || name.find("geometry cull") != std::string::npos)
            {
                culling += milliseconds / timed;
            }
        }
        std::println("  {:<36} visibility {:7.3f} ms, software {:7.3f} ms, culling {:7.3f} ms; {} clusters drawn, {} in software, {} triangles",
                     setting.name, visibility, software, culling, counters.geometry_first_phase + counters.geometry_second_phase, counters.geometry_software, counters.geometry_triangles);
        if (&setting == &settings[1])
        {
            for (const auto& [name, milliseconds] : totals)
            {
                std::println("    {:<56} {:8.3f} ms", name, milliseconds / timed);
            }
        }
        EXPECT_EQ(counters.geometry_software > 0, setting.software_pixels > 0);
    }
    EXPECT_TRUE(take_validation_messages().empty());
}


auto
devices() -> std::vector<std::size_t>
{
    return gfx::tests::usable_physical_devices();
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         GeometryRendererTest,
                         testing::ValuesIn(devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(GeometryRendererTest);
INSTANTIATE_TEST_SUITE_P(Gpu,
                         RasterizationTest,
                         testing::ValuesIn(devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(RasterizationTest);
INSTANTIATE_TEST_SUITE_P(Gpu,
                         MeshShadingTest,
                         testing::ValuesIn(devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(MeshShadingTest);
INSTANTIATE_TEST_SUITE_P(Gpu,
                         WideRasterizationTest,
                         testing::ValuesIn(devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

INSTANTIATE_TEST_SUITE_P(Gpu,
                         MeasuredRasterizationTest,
                         testing::ValuesIn(devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(WideRasterizationTest);

} // namespace
