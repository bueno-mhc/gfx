// Steady frames drawing virtualized geometry allocate nothing (render-design.md R8): this executable counts every operator new while
// a camera swings around streamed toruses — gfx::renderer_assets's selection on the GPU, its feedback read back and handed to the
// GeometryPageProvider, pages loaded and evicted (a pool of half the pages) — after warm-up frames that make the plans and the
// frames in flight's resources. (Allocations of the driver and the validation layers go through their own modules' allocators: not
// counted.)
#include <gtest/gtest.h>

#include "renderer_test_support.hpp"
#include "geometry_test_support.hpp"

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

// Global allocation functions of this executable: counted while g_counting is set. Never inlined either: an optimized caller seeing
// malloc() behind operator new pairs it with the sized operator delete (-Wmismatched-new-delete in Release builds).
[[gnu::noinline]] auto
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

[[gnu::noinline]] auto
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

using namespace gfx::tests::renderer_geometry;

constexpr std::uint32_t WARM_UP_FRAMES = 24;
constexpr std::uint32_t COUNTED_FRAMES = 60;

class GeometryAllocationTest : public GeometryRendererTest
{
protected:
    void release_device_objects() override
    {
        m_texture_source = nullptr;
        m_textures.reset();
        m_texture_provider.reset();
        GeometryRendererTest::release_device_objects();
        m_feedback.reset();
    }

    /// Steady frames of a camera swinging around streamed toruses (casting shadows by @p shadows when set; with a streamed virtual
    /// texture, both streamed through one feedback buffer, when @p textures) allocate nothing.
    void steady_frames(std::optional<ShadowMethod> shadows,
                       bool textures = false);

    std::unique_ptr<gfx::renderer_assets::StreamingFeedback> m_feedback{};
    std::unique_ptr<assets::VirtualTextureProvider> m_texture_provider{};
    std::unique_ptr<gfx::renderer_assets::TexturePageSource> m_textures{};
};

TEST_P(GeometryAllocationTest, SteadyFramesDrawingStreamedGeometryAllocateNothing)
{
    steady_frames(std::nullopt);
}

TEST_P(GeometryAllocationTest, SteadyFramesDrawingStreamedGeometryWithCascadedShadowsAllocateNothing)
{
    steady_frames(ShadowMethod::CASCADES);
}

TEST_P(GeometryAllocationTest, SteadyFramesDrawingStreamedGeometryWithVirtualShadowsAllocateNothing)
{
    steady_frames(ShadowMethod::VIRTUAL);
}

TEST_P(GeometryAllocationTest, SteadyFramesStreamingGeometryAndATextureThroughOneFeedbackAllocateNothing)
{
    steady_frames(std::nullopt, true);
}

void
GeometryAllocationTest::steady_frames(std::optional<ShadowMethod> shadows,
                                      bool textures)
{
    std::unique_ptr<Cooked> cooked = cook(5, torus(128, 48, 1.0F, 0.35F));
    const std::array<Cooked*, 1> geometries{cooked.get()};
    const std::uint32_t pages = cooked->view.page_count();
    const std::uint32_t roots = cooked->view.root_page_count();
    if (textures)
    {
        m_feedback = std::make_unique<gfx::renderer_assets::StreamingFeedback>(*m_device, gfx::renderer_assets::StreamingFeedbackDescription{.frames_in_flight = 2});
    }
    stream(geometries, roots + std::max(8U, (pages - roots) / 2), m_feedback.get());
    m_first = cooked->handle;

    Renderer renderer{*m_device, description()};
    renderer.set_virtual_geometry_source(m_source.get());
    MaterialDescription material_description{.base_color = {.x = 0.7F, .y = 0.6F, .z = 0.5F, .w = 1.0F}};
    assets::VirtualTextureView texture_view{};
    const gfx::tests::TestVirtualTexture texture = gfx::tests::make_test_virtual_texture(9, 2048, 1024, 64, {assets::TextureFormat::R8G8B8A8_UNORM});
    if (textures)
    {
        // A texture of 512 tiles at level 0 in a pool of 128 slots: the swinging camera's tiles stream in and out.
        const std::filesystem::path path = m_scratch->path() / "textures.gfxpack";
        gfx::tests::write_virtual_texture_pack(path, std::span{&texture, 1});
        ASSERT_TRUE(m_filesystem.mount({.path = utf8(path), .access = assets::MountAccess::MAPPED}));
        m_texture_provider = std::make_unique<assets::VirtualTextureProvider>(assets::VirtualTextureProviderDescription{
            .filesystem = &m_filesystem,
            .sink = m_sink.get(),
            .pools = {assets::VirtualTexturePoolDescription{.tile_size = 64, .formats = {assets::TextureFormat::R8G8B8A8_UNORM}, .slots_across = 8, .slots_down = 8, .array_layers = 2}},
            .maximum_textures = 4,
            .page_table_entries = 4096,
            .name = "test textures"});
        m_textures = std::make_unique<gfx::renderer_assets::TexturePageSource>(
            *m_device, gfx::renderer_assets::TexturePageSourceDescription{.provider = m_texture_provider.get(), .sink = m_sink.get(), .frames_in_flight = 2,
                                                                          .feedback = m_feedback.get()});
        texture_view = *assets::VirtualTextureView::parse(texture.head);
        const std::expected<assets::VirtualTextureHandle, assets::AssetError> handle = m_textures->add_texture(texture_view);
        ASSERT_TRUE(handle) << handle.error().message;
        material_description.textures[std::to_underlying(TextureSlot::BASE_COLOR)] = m_textures->material_texture(*handle, 0, {.scale = {.x = 6.0F, .y = 2.0F}});
        m_texture_source = m_textures.get();
        renderer.set_virtual_texture_source(m_textures.get());
    }
    const MaterialHandle material = renderer.scene().add_material(material_description);
    const MeshHandle mesh = renderer.scene().add_virtualized_mesh(m_source->mesh_description(cooked->handle, 0));
    for (std::uint32_t index = 0; index < 3; ++index)
    {
        (void)renderer.scene().add_instance(
            {.mesh = mesh, .material = material, .transform = {.translation = {.x = 4.0 + 2.5 * index, .y = 1.0, .z = 4.0 - 1.5 * index}}});
    }
    if (shadows)
    {
        // A ground under a sun: the toruses' clusters cast its shadows.
        TestScene scene{};
        const MeshHandle plane = renderer.scene().add_mesh({.vertices = scene.data[TestScene::PLANE].vertices, .indices = scene.data[TestScene::PLANE].indices});
        (void)renderer.scene().add_instance({.mesh = plane, .material = material, .transform = {.translation = {.x = 6.0F, .z = 3.0F}}});
        (void)renderer.scene().add_light({.kind = LightKind::DIRECTIONAL,
                                          .direction = normalized(Vector3{.x = 0.4F, .y = -0.8F, .z = -0.45F}),
                                          .intensity = 50000.0F,
                                          .shadow = {.enabled = true, .method = *shadows, .resolution = 1024, .distance = 16.0F}});
    }
    const auto view_at = [](std::uint32_t frame, CullingMode culling)
    {
        const float swing = 0.5F + 0.5F * std::sin(static_cast<float>(frame) * 0.15F);
        return camera_view({.x = 4.0F + 0.25F * static_cast<float>(frame % 8), .y = 1.5F, .z = 5.5F + 6.0F * swing}, {.x = 6.0F, .y = 1.0F, .z = 2.0F}, culling);
    };
    const ViewHandle culled = renderer.add_view(view_at(0, CullingMode::FRUSTUM_AND_OCCLUSION));
    const ViewHandle frustum = renderer.add_view(view_at(0, CullingMode::FRUSTUM));
    ViewReader culled_reader{*m_device, EXTENT, 256};
    ViewReader frustum_reader{*m_device, EXTENT, 256};
    const std::array reads{std::pair{culled, &culled_reader}, std::pair{frustum, &frustum_reader}};
    RenderGraph graph{*m_device, {.frames_in_flight = 2, .reference_extent = EXTENT, .debug_name = "test graph"}};

    std::uint64_t counted = 0;
    std::uint64_t first_frame = 0;
    std::uint64_t uploaded_at_start = 0;
    std::uint64_t tiles_at_start = 0;
    for (std::uint32_t index = 0; index < WARM_UP_FRAMES + COUNTED_FRAMES; ++index)
    {
        const bool counting = index >= WARM_UP_FRAMES;
        if (index == WARM_UP_FRAMES)
        {
            uploaded_at_start = m_provider->statistics().total_uploaded;
            tiles_at_start = textures ? m_texture_provider->statistics().total_uploaded : 0;
        }
        renderer.update_view(culled, view_at(index, CullingMode::FRUSTUM_AND_OCCLUSION));
        renderer.update_view(frustum, view_at(index, CullingMode::FRUSTUM));
        g_allocations.store(0);
        g_counting.store(counting || index == 0);
        const std::uint64_t ran = frame(graph, renderer, reads);
        g_counting.store(false);
        if (counting && g_allocations.load() != 0 && counted == 0)
        {
            ADD_FAILURE() << "frame " << ran << " (counted frame " << index - WARM_UP_FRAMES << ") allocated " << g_allocations.load() << " times";
        }
        counted += counting ? g_allocations.load() : 0;
        first_frame = index == 0 ? g_allocations.load() : first_frame;
    }
    EXPECT_GT(first_frame, 0U) << "the first frame makes the plan and the frame in flight's resources: the counter counts";
    EXPECT_EQ(counted, 0U);
    EXPECT_GT(m_provider->statistics().total_uploaded, uploaded_at_start) << "pages were streamed during the counted frames";
    EXPECT_GT(m_source->statistics().feedback_pages, 0U);
    if (textures)
    {
        EXPECT_GT(m_texture_provider->statistics().total_uploaded, tiles_at_start) << "tiles were streamed during the counted frames";
        EXPECT_GT(m_feedback->statistics().texture_tiles, 0U);
        EXPECT_GT(m_feedback->statistics().geometry_pages, 0U);
    }
    if (shadows)
    {
        EXPECT_GT(renderer.statistics().shadow_cascades + renderer.statistics().virtual_shadow_levels, 0U) << "the frames drew shadows";
    }
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         GeometryAllocationTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(GeometryAllocationTest);

} // namespace
