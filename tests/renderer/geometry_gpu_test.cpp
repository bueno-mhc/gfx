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

} // namespace
