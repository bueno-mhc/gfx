// Steady frames of the renderer allocate nothing: this executable counts every operator new while a scene with a moving instance
// and a moving camera is declared and rendered (two views, one with occlusion culling, counters read back each frame), after
// warm-up frames that upload the geometry, make the plans and the frames in flight's resources. (Allocations of the driver and
// the validation layers go through their own modules' allocators: not counted.) The same under a sky whose sun moves, with a
// reflection probe captured again every few frames; while a runtime virtual texture renders tiles and evicts others every frame; and
// while rays are traced through a moving instance (its hierarchies or acceleration structures built again every frame).
#include <gtest/gtest.h>

#include "renderer_test_support.hpp"
#include "runtime_test_support.hpp"
#include "tracing_test_support.hpp"

namespace
{

std::atomic<bool> g_counting{false};
std::atomic<std::uint64_t> g_allocations{0};

/// Counts an allocation (never inlined: a debugger's breakpoint here shows where steady frames allocate).
[[gnu::noinline]] void
counted_allocation() noexcept
{
    g_allocations.fetch_add(1, std::memory_order_relaxed);
}

} // namespace

// Global allocation functions of this executable: counted while g_counting is set.
auto
operator new(std::size_t size) -> void*
{
    if (g_counting.load(std::memory_order_relaxed))
    {
        counted_allocation();
    }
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

// Never inlined: an optimized caller would otherwise see free() release memory from operator new
// (-Wmismatched-new-delete in Release builds).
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

namespace
{

using namespace gfx::tests::renderer_gpu;

constexpr std::uint32_t WARM_UP_FRAMES = 8;
constexpr std::uint32_t COUNTED_FRAMES = 60;

class RendererAllocationTest : public RendererGpuTest
{
protected:
    [[nodiscard]] auto required_features() const -> std::vector<DeviceFeature> override
    {
        return {DeviceFeature::DRAW_INDIRECT_COUNT, DeviceFeature::MULTI_DRAW_INDIRECT, DeviceFeature::DRAW_INDIRECT_FIRST_INSTANCE,
                DeviceFeature::GEOMETRY_SHADER, DeviceFeature::DEPTH_CLAMP, DeviceFeature::SHADER_CLIP_DISTANCE};
    }
};

TEST_P(RendererAllocationTest, SteadyFramesAllocateNothing)
{
    constexpr Extent EXTENT{.width = 160, .height = 90, .depth = 1};
    Renderer renderer{*m_device, renderer_description()};
    TestScene scene{};
    scene.build(renderer.scene());
    const auto view_at = [](std::uint32_t frame, CullingMode culling)
    {
        const auto f = static_cast<float>(frame);
        return ViewDescription{.camera = test_camera({.x = 2.0F * std::sin(0.1F * f), .y = 2.0F, .z = 6.0F}, {.y = 1.2F, .z = -5.0F}, 160.0F / 90.0F),
                               .extent = EXTENT,
                               .culling = culling};
    };
    const ViewHandle culled = renderer.add_view(view_at(0, CullingMode::FRUSTUM_AND_OCCLUSION));
    const ViewHandle frustum = renderer.add_view(view_at(0, CullingMode::FRUSTUM));
    ViewReader culled_reader{*m_device, EXTENT, 256};
    ViewReader frustum_reader{*m_device, EXTENT, 256};
    const std::array reads{std::pair{culled, &culled_reader}, std::pair{frustum, &frustum_reader}};
    FrameRunner runner{*m_device, EXTENT};
    std::uint64_t counted = 0;
    std::uint64_t first_frame = 0;
    std::uint32_t counters_read = 0;
    for (std::uint32_t index = 0; index < WARM_UP_FRAMES + COUNTED_FRAMES; ++index)
    {
        const bool counting = index >= WARM_UP_FRAMES;
        g_allocations.store(0);
        g_counting.store(counting || index == 0);
        renderer.update_view(culled, view_at(index, CullingMode::FRUSTUM_AND_OCCLUSION));
        renderer.update_view(frustum, view_at(index, CullingMode::FRUSTUM));
        renderer.scene().set_transform(scene.mover, TestScene::mover_transform(index));
        const std::uint64_t frame = runner.run(renderer, reads, false);
        // The counters of the frame before last (finished: its frame in flight's slot was waited for).
        counters_read += frame > 2 && renderer.counters(culled, frame - 2).has_value() ? 1U : 0U;
        g_counting.store(false);
        if (counting && g_allocations.load() != 0 && counted == 0)
        {
            ADD_FAILURE() << "frame " << frame << " (counted frame " << index - WARM_UP_FRAMES << ") allocated " << g_allocations.load() << " times";
        }
        counted += counting ? g_allocations.load() : 0;
        first_frame = index == 0 ? g_allocations.load() : first_frame;
    }
    runner.graph().wait_idle();
    EXPECT_GT(first_frame, 0U) << "the first frame makes the plan and the frame in flight's resources: the counter counts";
    EXPECT_EQ(counted, 0U);
    EXPECT_GT(counters_read, COUNTED_FRAMES / 2);
}

TEST_P(RendererAllocationTest, TemporalFramesWhoseRenderScaleChangesEveryFrameAllocateNothing)
{
    // Dynamic resolution (render-design.md R11a): a temporally anti-aliased view with screen-space effects whose render scale changes
    // every frame, beside one at a constant half scale. The images keep the views' extents; only the work's area changes.
    constexpr Extent EXTENT{.width = 160, .height = 90, .depth = 1};
    Renderer renderer{*m_device, renderer_description()};
    TestScene scene{};
    scene.build(renderer.scene());
    constexpr std::array<float, 7> SCALES{1.0F, 0.71F, 0.5F, 0.83F, 0.6F, 0.95F, 0.55F};
    const auto view_at = [](std::uint32_t frame, float scale)
    {
        const auto f = static_cast<float>(frame);
        return ViewDescription{.camera = test_camera({.x = 2.0F * std::sin(0.1F * f), .y = 2.0F, .z = 6.0F}, {.y = 1.2F, .z = -5.0F}, 160.0F / 90.0F),
                               .extent = EXTENT,
                               .culling = CullingMode::FRUSTUM_AND_OCCLUSION,
                               .ambient_occlusion = AmbientOcclusionMethod::SCREEN_SPACE,
                               .reflections = ReflectionMethod::SCREEN_SPACE,
                               .anti_aliasing = AntiAliasingMethod::TEMPORAL,
                               .render_scale = scale};
    };
    const ViewHandle changing = renderer.add_view(view_at(0, SCALES[0]));
    const ViewHandle half = renderer.add_view(view_at(0, 0.5F));
    ViewReader changing_reader{*m_device, EXTENT, 256};
    const std::array reads{std::pair{changing, &changing_reader}};
    FrameRunner runner{*m_device, EXTENT};
    std::uint64_t counted = 0;
    for (std::uint32_t index = 0; index < WARM_UP_FRAMES + COUNTED_FRAMES; ++index)
    {
        const bool counting = index >= WARM_UP_FRAMES;
        g_allocations.store(0);
        g_counting.store(counting);
        renderer.update_view(changing, view_at(index, SCALES[index % SCALES.size()]));
        renderer.update_view(half, view_at(index, 0.5F));
        renderer.scene().set_transform(scene.mover, TestScene::mover_transform(index));
        const std::uint64_t frame = runner.run(renderer, reads, false);
        g_counting.store(false);
        if (counting && g_allocations.load() != 0 && counted == 0)
        {
            ADD_FAILURE() << "frame " << frame << " (counted frame " << index - WARM_UP_FRAMES << ") allocated " << g_allocations.load() << " times";
        }
        counted += counting ? g_allocations.load() : 0;
    }
    runner.graph().wait_idle();
    EXPECT_EQ(counted, 0U);
    EXPECT_EQ(runner.graph().statistics().history_remakes, 0U);
}

TEST_P(RendererAllocationTest, PostProcessedFramesAllocateNothing)
{
    // The post chain (render-design.md R11b, R11c): depth of field, motion blur, automatic exposure, bloom, a grading LUT, vignetting,
    // chromatic aberration and grain on a temporally anti-aliased view whose render scale changes every frame, AgX, its output HDR10; a
    // second view with PBR Neutral on SRGB; transparent surfaces in front (R12a: four layers peeled and composited, the reactive mask
    // read by the temporal pass), coated and sheened and anisotropic and iridescent surfaces among them (R12b: the material extensions of
    // the opaque surfaces and of the layers), a dispersive glass sphere with a tinted volume (R12b2: the opaque picture's levels, the
    // layers' transmission target). The exposure's history and the bloom's chains are kept; nothing compiles or allocates.
    constexpr Extent EXTENT{.width = 160, .height = 90, .depth = 1};
    Renderer renderer{*m_device, renderer_description()};
    TestScene scene{};
    scene.build(renderer.scene());
    MaterialDescription coated_glass{.base_color = {.x = 0.4F, .y = 0.6F, .z = 0.9F, .w = 0.4F}, .alpha_mode = AlphaMode::BLEND};
    coated_glass.clearcoat = {.factor = 1.0F, .roughness = 0.1F};
    const MaterialHandle glass = renderer.scene().add_material(coated_glass);
    MaterialDescription layered{.base_color = {.x = 0.6F, .y = 0.3F, .z = 0.2F, .w = 1.0F}, .metallic = 0.5F, .roughness = 0.4F};
    layered.clearcoat = {.factor = 0.8F, .roughness = 0.05F};
    layered.sheen = {.color = {.x = 0.5F, .y = 0.5F, .z = 0.9F}, .roughness = 0.5F};
    layered.anisotropy = {.strength = 0.6F};
    layered.iridescence = {.factor = 0.5F};
    (void)renderer.scene().add_instance({.mesh = scene.meshes[TestScene::SPHERE],
                                         .material = renderer.scene().add_material(layered),
                                         .transform = {.translation = {.x = 1.5, .y = 0.8, .z = -4.0}}});
    (void)renderer.scene().add_instance({.mesh = scene.meshes[TestScene::SPHERE], .material = glass, .transform = {.translation = {.x = -0.5, .y = 1.0, .z = -2.0}}});
    MaterialDescription dispersive{.roughness = 0.1F};
    dispersive.transmission = 1.0F;
    dispersive.volume = {.thickness = 1.0F, .attenuation_distance = 0.5F, .attenuation_color = {.x = 0.6F, .y = 0.8F, .z = 0.9F}};
    dispersive.dispersion = 2.0F;
    (void)renderer.scene().add_instance({.mesh = scene.meshes[TestScene::SPHERE],
                                         .material = renderer.scene().add_material(dispersive),
                                         .transform = {.translation = {.x = 0.8, .y = 1.0, .z = -2.5}, .scale = {.x = 0.6F, .y = 0.6F, .z = 0.6F}}});
    (void)renderer.scene().add_instance({.mesh = scene.meshes[TestScene::CUBE],
                                         .material = glass,
                                         .transform = {.translation = {.x = 0.5, .y = 1.2, .z = -3.0}, .scale = {.x = 2.0F, .y = 1.5F, .z = 0.02F}}});
    const GradingLutHandle lut = renderer.scene().add_grading_lut(identity_grading_lut(renderer.scene().description().grading_lut_size));
    constexpr std::array<float, 5> SCALES{1.0F, 0.75F, 0.5F, 0.9F, 0.6F};
    const auto view_at = [lut](std::uint32_t frame, float scale, OutputEncoding encoding, Tonemapper tonemapper)
    {
        const auto f = static_cast<float>(frame);
        ViewDescription view{.camera = test_camera({.x = 2.0F * std::sin(0.1F * f), .y = 2.0F, .z = 6.0F}, {.y = 1.2F, .z = -5.0F}, 160.0F / 90.0F),
                             .extent = EXTENT,
                             .culling = CullingMode::FRUSTUM_AND_OCCLUSION,
                             .anti_aliasing = AntiAliasingMethod::TEMPORAL,
                             .render_scale = scale};
        view.exposure_mode = ExposureMode::AUTOMATIC;
        view.tonemapper = tonemapper;
        view.bloom = {.intensity = 0.05F};
        view.lens = {.vignette = 0.2F, .chromatic_aberration = 1.5F, .grain = 0.05F};
        view.grading = lut;
        view.display = {.encoding = encoding};
        view.depth_of_field = {.f_number = 2.0F, .focus_distance = 5.0F};
        view.motion_blur = {.shutter = 0.5F};
        return view;
    };
    const ViewHandle hdr = renderer.add_view(view_at(0, SCALES[0], OutputEncoding::HDR10, Tonemapper::AGX));
    const ViewHandle sdr = renderer.add_view(view_at(0, 1.0F, OutputEncoding::SRGB, Tonemapper::PBR_NEUTRAL));
    ViewReader sdr_reader{*m_device, EXTENT, 256};
    const std::array reads{std::pair{sdr, &sdr_reader}};
    FrameRunner runner{*m_device, EXTENT};
    std::uint64_t counted = 0;
    for (std::uint32_t index = 0; index < WARM_UP_FRAMES + COUNTED_FRAMES; ++index)
    {
        const bool counting = index >= WARM_UP_FRAMES;
        g_allocations.store(0);
        g_counting.store(counting);
        renderer.update_view(hdr, view_at(index, SCALES[index % SCALES.size()], OutputEncoding::HDR10, Tonemapper::AGX));
        renderer.update_view(sdr, view_at(index, 1.0F, OutputEncoding::SRGB, Tonemapper::PBR_NEUTRAL));
        renderer.set_frame_time(1.0F / 60.0F + 0.001F * static_cast<float>(index % 3));
        renderer.scene().set_transform(scene.mover, TestScene::mover_transform(index));
        const std::uint64_t frame = runner.run(renderer, reads, false);
        g_counting.store(false);
        if (counting && g_allocations.load() != 0 && counted == 0)
        {
            ADD_FAILURE() << "frame " << frame << " (counted frame " << index - WARM_UP_FRAMES << ") allocated " << g_allocations.load() << " times";
        }
        counted += counting ? g_allocations.load() : 0;
    }
    runner.graph().wait_idle();
    EXPECT_EQ(counted, 0U);
    EXPECT_EQ(runner.graph().statistics().history_remakes, 0U);
}

TEST_P(RendererAllocationTest, SteadyFramesUnderASkyWithAReflectionProbeAllocateNothing)
{
    // The sky's sun moves every frame (the atmosphere's tables and the environment are made again each frame) and the camera with
    // it, casting four cascades of shadows; the probe is captured again every fourth frame (six capture views, their store, levels
    // and prefilter in those frames); the view's ambient occlusion and reflections are screen space (the color a history).
    constexpr Extent EXTENT{.width = 160, .height = 90, .depth = 1};
    Renderer renderer{*m_device, renderer_description()};
    TestScene scene{};
    scene.build(renderer.scene());
    renderer.scene().set_sky({.enabled = true, .sun = scene.sun});
    const ReflectionProbeHandle probe = renderer.scene().add_reflection_probe({.position = {.y = 1.5, .z = -3.5}});
    const auto sun_at = [&](std::uint32_t frame)
    {
        const float angle = 0.3F + 0.01F * static_cast<float>(frame % 100U);
        LightDescription sun = renderer.scene().light(scene.sun);
        sun.direction = normalized(Vector3{.x = 0.4F, .y = -std::sin(angle), .z = -std::cos(angle)});
        sun.intensity = 100000.0F;
        sun.shadow = {.enabled = true, .resolution = 512};
        return sun;
    };
    const auto view_at = [](std::uint32_t frame)
    {
        const auto f = static_cast<float>(frame);
        return ViewDescription{.camera = test_camera({.x = 2.0F * std::sin(0.1F * f), .y = 2.0F, .z = 6.0F}, {.y = 1.2F, .z = -5.0F}, 160.0F / 90.0F),
                               .extent = EXTENT,
                               .culling = CullingMode::FRUSTUM_AND_OCCLUSION,
                               .exposure = exposure_from_ev100(14.0F),
                               .ambient_occlusion = AmbientOcclusionMethod::SCREEN_SPACE,
                               .reflections = ReflectionMethod::SCREEN_SPACE};
    };
    const ViewHandle view = renderer.add_view(view_at(0));
    ViewReader reader{*m_device, EXTENT, 256};
    const std::array reads{std::pair{view, &reader}};
    FrameRunner runner{*m_device, EXTENT};
    std::uint64_t counted = 0;
    std::uint32_t captures = 0;
    std::uint32_t environments = 0;
    std::uint32_t shadowed = 0;
    for (std::uint32_t index = 0; index < WARM_UP_FRAMES + COUNTED_FRAMES; ++index)
    {
        const bool counting = index >= WARM_UP_FRAMES;
        g_allocations.store(0);
        g_counting.store(counting);
        renderer.update_view(view, view_at(index));
        renderer.scene().update_light(scene.sun, sun_at(index));
        renderer.scene().set_transform(scene.mover, TestScene::mover_transform(index));
        if (index % 4U == 0U)
        {
            renderer.scene().recapture_reflection_probe(probe);
        }
        const std::uint64_t frame = runner.run(renderer, reads, false);
        g_counting.store(false);
        if (counting)
        {
            captures += renderer.statistics().reflection_probe_captured ? 1U : 0U;
            environments += renderer.statistics().environment_captured ? 1U : 0U;
            shadowed += renderer.statistics().shadow_cascades == DEFAULT_SHADOW_CASCADES ? 1U : 0U;
        }
        if (counting && g_allocations.load() != 0 && counted == 0)
        {
            ADD_FAILURE() << "frame " << frame << " (counted frame " << index - WARM_UP_FRAMES << ") allocated " << g_allocations.load() << " times";
        }
        counted += counting ? g_allocations.load() : 0;
    }
    runner.graph().wait_idle();
    EXPECT_EQ(counted, 0U);
    EXPECT_EQ(environments, COUNTED_FRAMES);
    EXPECT_EQ(shadowed, COUNTED_FRAMES);
    EXPECT_GE(captures, COUNTED_FRAMES / 4);
}

TEST_P(RendererAllocationTest, SteadyFramesWithAVirtualShadowMapAllocateNothing)
{
    // A virtual shadow map while the camera moves (its windows scroll), an instance moves (pages under it invalidated every frame) and
    // a reflection probe is captured every fourth frame (its six views ask for pages too).
    constexpr Extent EXTENT{.width = 160, .height = 90, .depth = 1};
    Renderer renderer{*m_device, renderer_description()};
    TestScene scene{};
    scene.build(renderer.scene());
    renderer.scene().set_sky({.enabled = true, .sun = scene.sun});
    const ReflectionProbeHandle probe = renderer.scene().add_reflection_probe({.position = {.y = 1.5, .z = -3.5}});
    LightDescription sun = renderer.scene().light(scene.sun);
    sun.direction = normalized(Vector3{.x = 0.4F, .y = -0.8F, .z = -0.45F});
    sun.intensity = 100000.0F;
    sun.shadow = {.enabled = true, .method = ShadowMethod::VIRTUAL};
    renderer.scene().update_light(scene.sun, sun);
    const auto view_at = [](std::uint32_t frame)
    {
        const auto f = static_cast<float>(frame);
        return ViewDescription{.camera = test_camera({.x = 0.2F * f - 4.0F, .y = 2.0F, .z = 6.0F}, {.x = 0.2F * f - 4.0F, .y = 1.2F, .z = -5.0F}, 160.0F / 90.0F),
                               .extent = EXTENT,
                               .culling = CullingMode::FRUSTUM_AND_OCCLUSION,
                               .exposure = exposure_from_ev100(14.0F)};
    };
    const ViewHandle view = renderer.add_view(view_at(0));
    ViewReader reader{*m_device, EXTENT, 256};
    const std::array reads{std::pair{view, &reader}};
    FrameRunner runner{*m_device, EXTENT};
    std::uint64_t counted = 0;
    std::uint32_t drawn = 0;
    std::uint32_t invalidated = 0;
    for (std::uint32_t index = 0; index < WARM_UP_FRAMES + COUNTED_FRAMES; ++index)
    {
        const bool counting = index >= WARM_UP_FRAMES;
        g_allocations.store(0);
        g_counting.store(counting);
        renderer.update_view(view, view_at(index));
        renderer.scene().set_transform(scene.mover, TestScene::mover_transform(index));
        if (index % 4U == 0U)
        {
            renderer.scene().recapture_reflection_probe(probe);
        }
        const std::uint64_t frame = runner.run(renderer, reads, false);
        const std::optional<VirtualShadowCounters> counters = frame > 2 ? renderer.virtual_shadow_counters(frame - 2) : std::nullopt;
        g_counting.store(false);
        if (counting)
        {
            drawn += renderer.statistics().virtual_shadow_levels == DEFAULT_VIRTUAL_SHADOW_LEVELS ? 1U : 0U;
            invalidated += counters.has_value() && counters->invalidated_pages > 0 ? 1U : 0U;
        }
        if (counting && g_allocations.load() != 0 && counted == 0)
        {
            ADD_FAILURE() << "frame " << frame << " (counted frame " << index - WARM_UP_FRAMES << ") allocated " << g_allocations.load() << " times";
        }
        counted += counting ? g_allocations.load() : 0;
    }
    runner.graph().wait_idle();
    EXPECT_EQ(counted, 0U);
    EXPECT_EQ(drawn, COUNTED_FRAMES);
    EXPECT_GT(invalidated, COUNTED_FRAMES / 2);
}

TEST_P(RendererAllocationTest, SteadyFramesRenderingRuntimeTilesAllocateNothing)
{
    using gfx::tests::renderer_runtime::Content;
    using gfx::tests::renderer_runtime::TestProducer;
    constexpr Extent EXTENT{.width = 160, .height = 90, .depth = 1};
    const Content content{.width = 2048, .height = 2048, .tile_size = 64, .wrap = true, .seed = 61};
    TestProducer producer{*m_device, content};
    Renderer renderer{*m_device, renderer_description()};
    // A pool shorter than what the moving view asks for over the frames: tiles rendered and evicted in the counted frames.
    const RuntimeTextureHandle texture = renderer.add_runtime_texture(
        {.width = 2048, .height = 2048, .tile_size = 64, .wrap = true, .slots = 64, .tiles_per_frame = 8, .producer = &producer, .debug_name = "test: moving"});
    Scene& scene = renderer.scene();
    const std::vector<MeshVertex> vertices{MeshVertex{.position = {.x = -8, .y = -4}, .normal = {.z = 1}, .uv = {.x = 0, .y = 1}},
                                           MeshVertex{.position = {.x = 8, .y = -4}, .normal = {.z = 1}, .uv = {.x = 1, .y = 1}},
                                           MeshVertex{.position = {.x = 8, .y = 4}, .normal = {.z = 1}, .uv = {.x = 1, .y = 0}},
                                           MeshVertex{.position = {.x = -8, .y = 4}, .normal = {.z = 1}, .uv = {.x = 0, .y = 0}}};
    const std::vector<std::uint32_t> indices{0, 1, 2, 0, 2, 3};
    const auto material_at = [&](std::uint32_t frame)
    {
        MaterialDescription material{.shading_model = ShadingModel::UNLIT};
        material.textures[std::to_underlying(TextureSlot::BASE_COLOR)] = renderer.runtime_material_texture(
            texture, {.offset = {.x = 0.004F * static_cast<float>(frame), .y = 0.002F * static_cast<float>(frame)}, .scale = {.x = 0.15F, .y = 0.15F}});
        return material;
    };
    const MaterialHandle material = scene.add_material(material_at(0));
    scene.add_instance({.mesh = scene.add_mesh({.vertices = vertices, .indices = indices, .debug_name = "quad"}), .material = material});
    const ViewHandle view = renderer.add_view(
        {.camera = {.projection = camera::OrthographicProjection{.left = -8.0F, .right = 8.0F, .bottom = -4.5F, .top = 4.5F, .near_plane = 0.1F, .far_plane = 100.0F},
                    .position = {.z = 10.0F}},
         .extent = EXTENT,
         .culling = CullingMode::FRUSTUM});
    ViewReader reader{*m_device, EXTENT, 256};
    const std::array reads{std::pair{view, &reader}};
    FrameRunner runner{*m_device, EXTENT};
    std::uint64_t counted = 0;
    std::uint64_t produced_counted = 0;
    std::uint64_t evicted_counted = 0;
    constexpr std::uint32_t WARM_UP = 3 * WARM_UP_FRAMES;
    for (std::uint32_t index = 0; index < WARM_UP + COUNTED_FRAMES; ++index)
    {
        const bool counting = index >= WARM_UP;
        const RuntimeTextureStatistics before = renderer.runtime_texture_statistics(texture);
        g_allocations.store(0);
        g_counting.store(counting);
        scene.update_material(material, material_at(index));
        const std::uint64_t frame = runner.run(renderer, reads, false);
        g_counting.store(false);
        if (counting && g_allocations.load() != 0 && counted == 0)
        {
            ADD_FAILURE() << "frame " << frame << " (counted frame " << index - WARM_UP << ") allocated " << g_allocations.load() << " times";
        }
        counted += counting ? g_allocations.load() : 0;
        const RuntimeTextureStatistics after = renderer.runtime_texture_statistics(texture);
        produced_counted += counting ? after.total_produced - before.total_produced : 0;
        evicted_counted += counting ? after.total_evicted - before.total_evicted : 0;
    }
    runner.graph().wait_idle();
    std::println("counted frames: {} tiles rendered, {} evicted", produced_counted, evicted_counted);
    EXPECT_EQ(counted, 0U);
    EXPECT_GT(produced_counted, COUNTED_FRAMES / 4) << "the counted frames rendered tiles";
    EXPECT_GT(evicted_counted, 0U) << "the counted frames evicted tiles";
}

/// Ray queries requested where the GPU has them, besides the renderer's features.
class TracingAllocationTest : public RendererAllocationTest
{
protected:
    [[nodiscard]] auto required_features() const -> std::vector<DeviceFeature> override
    {
        std::vector<DeviceFeature> features = RendererAllocationTest::required_features();
        if (m_physical_device->supports(DeviceFeature::RAY_QUERY))
        {
            features.push_back(DeviceFeature::RAY_QUERY);
        }
        return features;
    }
};

TEST_P(TracingAllocationTest, SteadyFramesTracingAMovingInstanceAllocateNothing)
{
    using namespace gfx::tests::renderer_tracing;
    constexpr Extent EXTENT{.width = 160, .height = 90, .depth = 1};
    std::vector<TraceMethod> methods{TraceMethod::SOFTWARE};
    if (m_device->enabled(DeviceFeature::RAY_QUERY))
    {
        methods.push_back(TraceMethod::HARDWARE);
    }
    for (const TraceMethod method : methods)
    {
        SCOPED_TRACE(to_string(method));
        RendererDescription description = renderer_description();
        description.tracing = method;
        description.scene.maximum_trace_words = 1U << 20U;
        Renderer renderer{*m_device, description};
        TestScene scene{};
        scene.build(renderer.scene());
        // The view's shadows (a sun with an angular radius: blurred), ambient occlusion and reflections traced too (render-design.md R10c),
        // a probe volume around the scene, and the view path traced (R10d: started again every frame, the mover moving).
        LightDescription sun = renderer.scene().light(scene.sun);
        sun.radius = 0.02F;
        sun.shadow = {.enabled = true};
        renderer.scene().update_light(scene.sun, sun);
        (void)renderer.scene().add_probe_volume({.origin = {.x = -6.0, .y = 0.25, .z = -10.0}, .spacing = {.x = 1.5F, .y = 1.2F, .z = 1.5F}, .counts = {9, 4, 9}});
        const ViewHandle view = renderer.add_view({.camera = test_camera({.y = 2.0F, .z = 6.0F}, {.y = 1.2F, .z = -5.0F}, 160.0F / 90.0F),
                                                   .extent = EXTENT,
                                                   .culling = CullingMode::FRUSTUM,
                                                   .ambient_occlusion = AmbientOcclusionMethod::RAY_TRACED,
                                                   .reflections = ReflectionMethod::RAY_TRACED,
                                                   .shadows = ShadowSource::RAY_TRACED,
                                                   .path_tracing = true});
        ViewReader reader{*m_device, EXTENT, 256};
        TraceProbe probe{*m_device, method == TraceMethod::HARDWARE};
        // Rays from the camera toward the scene, through where the mover circles.
        std::vector<Ray> rays(256);
        for (std::size_t index = 0; index < rays.size(); ++index)
        {
            const float x = -3.0F + 6.0F * static_cast<float>(index % 16) / 15.0F;
            const float y = 0.5F + 3.5F * static_cast<float>(index / 16) / 15.0F;
            const std::array<float, 3> direction{x, y - 2.0F, -9.5F};
            const float norm = std::hypot(direction[0], direction[1], direction[2]);
            rays[index] = {.origin = {0.0F, 2.0F, 6.0F}, .t_min = 1.0e-3F, .direction = {direction[0] / norm, direction[1] / norm, direction[2] / norm}, .t_max = 1.0e30F};
        }
        probe.set_rays(rays);
        RenderGraph graph{*m_device, {.frames_in_flight = 2, .reference_extent = EXTENT, .debug_name = "tracing allocation graph"}};
        std::uint64_t counted = 0;
        std::uint32_t rebuilt = 0;
        for (std::uint32_t index = 0; index < WARM_UP_FRAMES + COUNTED_FRAMES; ++index)
        {
            const bool counting = index >= WARM_UP_FRAMES;
            g_allocations.store(0);
            g_counting.store(counting);
            renderer.scene().set_transform(scene.mover, TestScene::mover_transform(index));
            graph.begin_frame(index + 1);
            renderer.declare(graph);
            reader.declare(graph, renderer.outputs(view));
            probe.declare(graph, renderer.trace_inputs());
            graph.execute();
            g_counting.store(false);
            const RendererStatistics& statistics = renderer.statistics();
            rebuilt += counting && statistics.trace_scene_built && (method == TraceMethod::SOFTWARE || statistics.top_level_built) ? 1U : 0U;
            if (counting && g_allocations.load() != 0 && counted == 0)
            {
                ADD_FAILURE() << "counted frame " << index - WARM_UP_FRAMES << " allocated " << g_allocations.load() << " times";
            }
            counted += counting ? g_allocations.load() : 0;
        }
        graph.wait_idle();
        EXPECT_EQ(counted, 0U);
        EXPECT_EQ(rebuilt, COUNTED_FRAMES) << "every frame traces the moved instance's new place";
        EXPECT_TRUE(renderer.outputs(view).traced_shadows.is_valid() && renderer.outputs(view).ambient_occlusion.is_valid() &&
                    renderer.outputs(view).reflections.is_valid());
        EXPECT_TRUE(renderer.outputs(view).probe_irradiance.is_valid() && renderer.outputs(view).path_accumulation.is_valid());
        EXPECT_EQ(renderer.statistics().probes_updated, 324U);
        const std::vector<GpuResult> results = probe.results();
        EXPECT_GT(std::ranges::count_if(results, [](const GpuResult& result) { return result.nearest.found; }), 128) << "the rays meet the scene";
    }
}

INSTANTIATE_TEST_SUITE_P(Gpu, RendererAllocationTest, testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });
INSTANTIATE_TEST_SUITE_P(Gpu, TracingAllocationTest, testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

} // namespace
