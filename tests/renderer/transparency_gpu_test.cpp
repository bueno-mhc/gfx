// Transparency (render-design.md R12a) on every GPU of the machine, with the validation layers and synchronization validation: the
// peeled layers against ray casts of the scene (the k-th nearest transparent surface in front of the opaque one at each pixel), a
// layer's shading against the same surface shaded opaque (to the bit), the composite and the reactive mask against the CPU's front-to-
// back sums of the read-back layers, transparent surfaces hiding nothing and casting no shadow, intersecting surfaces sorted per pixel,
// the layers' debug view, temporal anti-aliasing under moving transparent surfaces, refusals, a picture and the passes' cost.
#include <gtest/gtest.h>

#include "lit_reader.hpp"

import render_graph_examples.image;

namespace
{

using namespace gfx::tests::renderer_gpu;
using namespace gfx::tests::renderer_lit;
using render_graph_examples::RgbaImage;

class TransparencyGpuTest : public RendererGpuTest
{
protected:
    [[nodiscard]] static auto transparency_description() -> RendererDescription
    {
        RendererDescription description = renderer_description();
        description.scene.maximum_materials = 256;
        description.scene.maximum_instances = std::max(description.scene.maximum_instances, 256U);
        return description;
    }
};

INSTANTIATE_TEST_SUITE_P(Gpu,
                         TransparencyGpuTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

constexpr Extent EXTENT{.width = 192, .height = 128, .depth = 1};
constexpr float HALF_HEIGHT_PER_METER = 0.48305385F; // tan(0.45): the test camera's vertical field of view is 0.9 rad
// The faint bars' bounds, between what they measure with the reactive mask (a trail just behind them of 0.0363 through T, 2.85 times one
// sample a pixel's error) and without it (0.0484, 3.76): render-design.md §E R12a.
constexpr double FAINT_TRAIL_BOUND = 0.042;
constexpr double FAINT_ERROR_BOUND = 3.3;
constexpr std::size_t TRANSPARENCY_PASS_KINDS = 5;
constexpr std::array<std::string_view, TRANSPARENCY_PASS_KINDS> TRANSPARENCY_PASS_NAMES{"prepare", "peel", "resolve", "shade", "accumulate"};

/// A view from the origin down −z: no light, no ambient light, black where nothing is drawn, no tonemapping, no exposure change.
auto
plain_view(Extent extent = EXTENT) -> ViewDescription
{
    ViewDescription view{.camera = test_camera({}, {.z = -1.0F}, static_cast<float>(extent.width) / static_cast<float>(extent.height)),
                         .extent = extent,
                         .culling = CullingMode::FRUSTUM_AND_OCCLUSION,
                         .ambient = {},
                         .background = {},
                         .debug_name = "transparency test view"};
    view.tonemapper = Tonemapper::NONE;
    return view;
}

/// An axis-aligned rectangle facing the camera: its center, size, the depth of its front face (the cube flattened to 1 cm).
struct Rectangle
{
    Vector3 center{};
    float width = 1.0F;
    float height = 1.0F;
    Vector3 color{};
    float alpha = 1.0F; // 1 and opaque: SOLID; else BLEND with this opacity
    bool transparent = false;
    std::uint32_t slot = 0; // its instance slot (the order it was added in a new scene)
    MaterialHandle material{};
};

/// Adds @p rectangle (emissive, black base color) to @p scene; its slot is @p slot.
void
add_rectangle(Scene& scene,
              MeshHandle cube,
              Rectangle& rectangle,
              std::uint32_t slot)
{
    rectangle.material = scene.add_material({.base_color = {.x = 0.0F, .y = 0.0F, .z = 0.0F, .w = rectangle.alpha},
                                             .emissive = rectangle.color,
                                             .roughness = 1.0F,
                                             .alpha_mode = rectangle.transparent ? AlphaMode::BLEND : AlphaMode::SOLID});
    (void)scene.add_instance({.mesh = cube,
                              .material = rectangle.material,
                              .transform = {.translation = {.x = rectangle.center.x, .y = rectangle.center.y, .z = rectangle.center.z},
                                            .scale = {.x = rectangle.width, .y = rectangle.height, .z = 0.01F}}});
    rectangle.slot = slot;
}

/// The distance along the camera's −z at which the ray through the point (@p x, @p y) of @p extent (pixels from its top left corner)
/// meets @p rectangle's front face, or none.
auto
hit(const Rectangle& rectangle,
    float x,
    float y,
    Extent extent) -> std::optional<float>
{
    const float aspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
    const float u = ((x / static_cast<float>(extent.width)) * 2.0F - 1.0F) * HALF_HEIGHT_PER_METER * aspect;
    const float v = (1.0F - (y / static_cast<float>(extent.height)) * 2.0F) * HALF_HEIGHT_PER_METER;
    const float depth = -(rectangle.center.z + 0.005F);
    const float px = u * depth;
    const float py = v * depth;
    if (std::abs(px - rectangle.center.x) <= rectangle.width * 0.5F && std::abs(py - rectangle.center.y) <= rectangle.height * 0.5F)
    {
        return depth;
    }
    return std::nullopt;
}

/// The surfaces at a point: the nearest opaque one's distance, and the transparent ones nearer than it, nearest first.
struct Layers
{
    std::vector<const Rectangle*> transparent{};
    const Rectangle* opaque = nullptr;
};

auto
layers_at(const std::vector<Rectangle>& rectangles,
          float x,
          float y,
          Extent extent) -> Layers
{
    Layers result{};
    float opaque_depth = std::numeric_limits<float>::max();
    for (const Rectangle& rectangle : rectangles)
    {
        if (const auto depth = hit(rectangle, x, y, extent); depth && !rectangle.transparent && *depth < opaque_depth)
        {
            opaque_depth = *depth;
            result.opaque = &rectangle;
        }
    }
    std::vector<std::pair<float, const Rectangle*>> found{};
    for (const Rectangle& rectangle : rectangles)
    {
        if (const auto depth = hit(rectangle, x, y, extent); depth && rectangle.transparent && *depth < opaque_depth)
        {
            found.emplace_back(*depth, &rectangle);
        }
    }
    std::ranges::sort(found, {}, &std::pair<float, const Rectangle*>::first);
    for (const auto& [depth, rectangle] : found)
    {
        result.transparent.push_back(rectangle);
    }
    return result;
}

/// Whether the surfaces at the pixel's center are those a third of a pixel beyond its corners (no edge, nor a box's 1 cm side seen at
/// an angle, crosses the pixel).
auto
interior(const std::vector<Rectangle>& rectangles,
         std::uint32_t x,
         std::uint32_t y,
         Extent extent) -> bool
{
    const Layers center = layers_at(rectangles, static_cast<float>(x) + 0.5F, static_cast<float>(y) + 0.5F, extent);
    for (const auto& [dx, dy] : std::array{std::pair{-0.35F, -0.35F}, std::pair{1.35F, -0.35F}, std::pair{-0.35F, 1.35F}, std::pair{1.35F, 1.35F}})
    {
        const Layers corner = layers_at(rectangles, static_cast<float>(x) + dx, static_cast<float>(y) + dy, extent);
        if (corner.transparent != center.transparent || corner.opaque != center.opaque)
        {
            return false;
        }
    }
    return true;
}

/// The layered scene: an opaque wall at 10 m, an opaque square at 4 m, five transparent rectangles (one behind the wall, one behind
/// the square), overlapping in front of both.
auto
layered_scene() -> std::vector<Rectangle>
{
    return {
        {.center = {.x = 0.0F, .y = 0.0F, .z = -10.0F}, .width = 20.0F, .height = 14.0F, .color = {.x = 0.2F, .y = 0.2F, .z = 0.2F}},
        {.center = {.x = 0.7F, .y = 0.0F, .z = -4.0F}, .width = 1.0F, .height = 1.0F, .color = {.x = 0.0F, .y = 0.6F, .z = 0.6F}},
        {.center = {.x = -0.5F, .y = 0.0F, .z = -3.0F}, .width = 2.0F, .height = 1.6F, .color = {.x = 2.0F, .y = 0.0F, .z = 0.0F}, .alpha = 0.5F, .transparent = true},
        {.center = {.x = 0.5F, .y = 0.2F, .z = -5.0F}, .width = 2.0F, .height = 1.6F, .color = {.x = 0.0F, .y = 2.0F, .z = 0.0F}, .alpha = 0.4F, .transparent = true},
        {.center = {.x = 0.0F, .y = -0.3F, .z = -7.0F}, .width = 2.0F, .height = 1.4F, .color = {.x = 0.0F, .y = 0.0F, .z = 2.0F}, .alpha = 0.7F, .transparent = true},
        {.center = {.x = 0.0F, .y = 0.0F, .z = -12.0F}, .width = 3.0F, .height = 3.0F, .color = {.x = 3.0F, .y = 3.0F, .z = 0.0F}, .alpha = 0.9F, .transparent = true},
        {.center = {.x = 0.8F, .y = 0.0F, .z = -6.0F}, .width = 0.4F, .height = 0.6F, .color = {.x = 3.0F, .y = 0.0F, .z = 3.0F}, .alpha = 0.8F, .transparent = true},
    };
}

/// Builds @p rectangles into @p scene in order.
void
build(Scene& scene,
      std::vector<Rectangle>& rectangles)
{
    const MeshData cube_data = cube_mesh();
    const MeshHandle cube = scene.add_mesh({.vertices = cube_data.vertices, .indices = cube_data.indices});
    for (std::size_t index = 0; index < rectangles.size(); ++index)
    {
        add_rectangle(scene, cube, rectangles[index], static_cast<std::uint32_t>(index));
    }
}

/// The read-back layers of a view.
struct LayerReadback
{
    std::vector<std::vector<std::uint32_t>> visibility{};
    std::vector<std::vector<float>> color{};
    std::vector<std::vector<float>> coverage{};
    std::vector<std::uint32_t> count{};
    std::vector<float> opaque{};
    std::vector<float> composite{};
    std::vector<float> reactive{};
};

/// Runs @p frames frames of @p view and reads its layers back after the last.
auto
read_layers(Device& device,
            Renderer& renderer,
            ViewHandle view,
            std::uint32_t layers,
            std::uint32_t frames = 2) -> LayerReadback
{
    GraphRunner runner{device, EXTENT};
    std::vector<std::unique_ptr<ImageReader>> visibility{};
    std::vector<std::unique_ptr<ImageReader>> color{};
    std::vector<std::unique_ptr<ImageReader>> coverage{};
    for (std::uint32_t layer = 0; layer < layers; ++layer)
    {
        visibility.push_back(std::make_unique<ImageReader>(device, EXTENT, 8));
        color.push_back(std::make_unique<ImageReader>(device, EXTENT, 8));
        coverage.push_back(std::make_unique<ImageReader>(device, EXTENT, 4));
    }
    ImageReader count{device, EXTENT, 4};
    ImageReader opaque{device, EXTENT, 8};
    ImageReader composite{device, EXTENT, 8};
    ImageReader reactive{device, EXTENT, 4};
    for (std::uint32_t frame = 0; frame < frames; ++frame)
    {
        (void)runner.run(renderer,
                         [&](RenderGraph& graph)
                         {
                             const ViewOutputs& outputs = renderer.outputs(view);
                             for (std::uint32_t layer = 0; layer < layers; ++layer)
                             {
                                 visibility[layer]->declare(graph, outputs.layer_visibility[layer]);
                                 color[layer]->declare(graph, outputs.layer_color[layer]);
                                 coverage[layer]->declare(graph, outputs.layer_coverage[layer]);
                             }
                             count.declare(graph, outputs.transparency_layers);
                             opaque.declare(graph, outputs.opaque_color);
                             composite.declare(graph, outputs.color);
                             reactive.declare(graph, outputs.reactive);
                         });
    }
    LayerReadback result{};
    for (std::uint32_t layer = 0; layer < layers; ++layer)
    {
        result.visibility.push_back(visibility[layer]->words());
        result.color.push_back(color[layer]->halves());
        result.coverage.push_back(coverage[layer]->floats());
    }
    result.count = count.words();
    result.opaque = opaque.halves();
    result.composite = composite.halves();
    result.reactive = reactive.floats();
    return result;
}

// ------------------------------------------------------------------------------------------------------------------------- peeling

TEST_P(TransparencyGpuTest, LayersPeelTheNearestTransparentSurfacesInFrontOfTheOpaqueOnes)
{
    // Layer k at a pixel is the k-th nearest transparent surface nearer than the opaque one (the rectangle behind the wall and the one
    // behind the square never show), its coverage the material's opacity; the layer count is how many there are, capped at the layers.
    for (const std::uint32_t layers : {4U, 2U})
    {
        Renderer renderer{*m_device, transparency_description()};
        std::vector<Rectangle> rectangles = layered_scene();
        build(renderer.scene(), rectangles);
        ViewDescription description = plain_view();
        description.transparency.layers = layers;
        const ViewHandle view = renderer.add_view(description);
        const LayerReadback read = read_layers(*m_device, renderer, view, layers);
        std::uint32_t checked = 0;
        std::uint32_t wrong = 0;
        std::array<std::uint32_t, 5> depths{};
        for (std::uint32_t y = 0; y < EXTENT.height; ++y)
        {
            for (std::uint32_t x = 0; x < EXTENT.width; ++x)
            {
                if (!interior(rectangles, x, y, EXTENT))
                {
                    continue;
                }
                const std::size_t pixel = std::size_t{y} * EXTENT.width + x;
                const Layers expected = layers_at(rectangles, static_cast<float>(x) + 0.5F, static_cast<float>(y) + 0.5F, EXTENT);
                const auto seen = std::min<std::size_t>(expected.transparent.size(), layers);
                ++depths[std::min<std::size_t>(expected.transparent.size(), 4)];
                ++checked;
                bool right = read.count[pixel] == seen;
                for (std::uint32_t layer = 0; layer < layers; ++layer)
                {
                    const std::uint32_t want = layer < seen ? expected.transparent[layer]->slot + 1 : 0U;
                    right = right && read.visibility[layer][pixel * 2] == want;
                    const float coverage = layer < seen ? expected.transparent[layer]->alpha : 0.0F;
                    right = right && std::abs(read.coverage[layer][pixel] - coverage) <= 1.0e-6F;
                }
                if (!right && wrong++ < 4)
                {
                    ADD_FAILURE() << std::format("{} layers, pixel ({}, {}): {} surfaces expected, {} counted", layers, x, y, seen, read.count[pixel]);
                }
            }
        }
        std::println("{}: {} layers; {} interior pixels with 0/1/2/3/4+ transparent surfaces in front: {}/{}/{}/{}/{}; {} wrong",
                     m_physical_device->properties().name, layers, checked, depths[0], depths[1], depths[2], depths[3], depths[4], wrong);
        EXPECT_GT(depths[3], 200U);
        EXPECT_EQ(wrong, 0U);
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(TransparencyGpuTest, TheCompositeIsTheLayersFrontToBackOverTheOpaqueColor)
{
    // The composite = Σ_k T_k α_k c_k + T opaque (T_k the product of 1 − α_j over the nearer layers), the reactive mask 1 − T less the
    // first layer's coverage where the motion vectors follow it, from the read-back layers, to the half-float composite's rounding; each
    // layer's color is the rectangle's emission (no light).
    Renderer renderer{*m_device, transparency_description()};
    std::vector<Rectangle> rectangles = layered_scene();
    build(renderer.scene(), rectangles);
    const ViewHandle view = renderer.add_view(plain_view());
    const LayerReadback read = read_layers(*m_device, renderer, view, DEFAULT_TRANSPARENCY_LAYERS);
    std::uint32_t beyond = 0;
    std::uint32_t emission_wrong = 0;
    double largest = 0.0;
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const std::size_t pixel = std::size_t{y} * EXTENT.width + x;
            std::array<double, 3> sum{};
            double through = 1.0;
            for (std::uint32_t layer = 0; layer < DEFAULT_TRANSPARENCY_LAYERS; ++layer)
            {
                const double coverage = read.coverage[layer][pixel];
                if (coverage > 0.0)
                {
                    const std::uint32_t slot = read.visibility[layer][pixel * 2] - 1;
                    for (std::size_t channel = 0; channel < 3; ++channel)
                    {
                        const float color = read.color[layer][pixel * 4 + channel];
                        const float emission = channel == 0 ? rectangles[slot].color.x : channel == 1 ? rectangles[slot].color.y : rectangles[slot].color.z;
                        emission_wrong += std::abs(color - emission) > 1.0e-3F * std::max(emission, 1.0F) ? 1U : 0U;
                        sum[channel] += through * coverage * color;
                    }
                    through *= 1.0 - coverage;
                }
            }
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                const double want = sum[channel] + through * read.opaque[pixel * 4 + channel];
                const double apart = std::abs(read.composite[pixel * 4 + channel] - want);
                largest = std::max(largest, apart / std::max(std::abs(want), 0.05));
                beyond += apart > 2.0e-3 * std::max(std::abs(want), 0.05) ? 1U : 0U;
            }
            // The reactive mask: what the motion vectors do not describe (the first layer's coverage left out where they follow it).
            const double first = read.coverage[0][pixel];
            const double reactive = std::max(1.0 - through - (first >= RENDERER_TRANSPARENCY_MOTION_COVERAGE ? first : 0.0), 0.0);
            beyond += std::abs(read.reactive[pixel] - reactive) > 1.0e-3 ? 1U : 0U;
        }
    }
    std::println("{}: composite within {:.2e} (relative) of the CPU's front-to-back sum", m_physical_device->properties().name, largest);
    EXPECT_EQ(emission_wrong, 0U);
    EXPECT_EQ(beyond, 0U);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(TransparencyGpuTest, ALayerIsShadedAsTheSameSurfaceOpaque)
{
    // The test scene lit by its sun and lamp, with a sphere in front: transparent in one renderer (opacity 0.4), solid in the other.
    // Where the solid sphere is the nearest surface, the transparent sphere's first layer has the solid one's color to the bit (the
    // same resolve and shading pipelines, the same inputs), and the opaque color under it is the other renderer's scene without it.
    std::array<std::vector<float>, 2> layer_or_color{};
    std::vector<std::uint32_t> solid_visibility{};
    std::vector<float> transparent_coverage{};
    std::uint32_t sphere_slot = 0;
    for (const bool transparent : {true, false})
    {
        Renderer renderer{*m_device, transparency_description()};
        TestScene world{};
        world.build(renderer.scene());
        sphere_slot = static_cast<std::uint32_t>(world.instances.size());
        const MaterialHandle glass = renderer.scene().add_material({.base_color = {.x = 0.3F, .y = 0.5F, .z = 0.9F, .w = 0.4F},
                                                                     .roughness = 0.2F,
                                                                     .alpha_mode = transparent ? AlphaMode::BLEND : AlphaMode::SOLID});
        (void)renderer.scene().add_instance({.mesh = world.meshes[TestScene::SPHERE],
                                             .material = glass,
                                             .transform = {.translation = {.x = -0.4F, .y = 1.1F, .z = -2.0F}, .scale = {.x = 1.4F, .y = 1.4F, .z = 1.4F}}});
        ViewDescription description{.camera = test_camera({.x = 0.0F, .y = 1.6F, .z = 2.5F}, {.x = 0.0F, .y = 0.8F, .z = -4.0F},
                                                          static_cast<float>(EXTENT.width) / static_cast<float>(EXTENT.height)),
                                    .extent = EXTENT,
                                    .debug_name = "lit transparency view"};
        const ViewHandle view = renderer.add_view(description);
        GraphRunner runner{*m_device, EXTENT};
        ImageReader color{*m_device, EXTENT, 8};
        ImageReader coverage{*m_device, EXTENT, 4};
        ImageReader visibility{*m_device, EXTENT, 8};
        for (std::uint32_t frame = 0; frame < 3; ++frame)
        {
            (void)runner.run(renderer,
                             [&](RenderGraph& graph)
                             {
                                 const ViewOutputs& outputs = renderer.outputs(view);
                                 color.declare(graph, transparent ? outputs.layer_color[0] : outputs.color);
                                 visibility.declare(graph, outputs.visibility);
                                 if (transparent)
                                 {
                                     coverage.declare(graph, outputs.layer_coverage[0]);
                                 }
                             });
        }
        layer_or_color[transparent ? 0 : 1] = color.halves();
        if (transparent)
        {
            transparent_coverage = coverage.floats();
        }
        else
        {
            solid_visibility = visibility.words();
        }
    }
    std::uint32_t compared = 0;
    std::uint32_t different = 0;
    std::uint32_t coverage_wrong = 0;
    for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
    {
        if (solid_visibility[pixel * 2] != sphere_slot + 1)
        {
            continue;
        }
        ++compared;
        coverage_wrong += transparent_coverage[pixel] != 0.4F ? 1U : 0U;
        for (std::size_t channel = 0; channel < 3; ++channel)
        {
            different += layer_or_color[0][pixel * 4 + channel] != layer_or_color[1][pixel * 4 + channel] ? 1U : 0U;
        }
    }
    std::println("{}: {} sphere pixels; {} channels differ from the solid sphere's shading; {} coverages wrong",
                 m_physical_device->properties().name, compared, different, coverage_wrong);
    EXPECT_GT(compared, 600U);
    EXPECT_EQ(different, 0U);
    EXPECT_EQ(coverage_wrong, 0U);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(TransparencyGpuTest, TransparentSurfacesHideNothingAndCastNoShadow)
{
    // A wide transparent pane in front of the camera and between the sun and the ground: with it the opaque color (shadows from
    // cascades) is the scene's without it to the bit, occlusion culling hides as many instances, the pane is drawn by the transparency
    // and never by the first phase.
    std::array<std::vector<float>, 2> colors{};
    std::array<ViewCounters, 2> counters{};
    for (const bool pane : {true, false})
    {
        Renderer renderer{*m_device, transparency_description()};
        TestScene world{};
        world.build(renderer.scene());
        LightDescription sun = renderer.scene().light(world.sun);
        sun.shadow = {.enabled = true, .method = ShadowMethod::CASCADES};
        renderer.scene().update_light(world.sun, sun);
        if (pane)
        {
            const MaterialHandle glass = renderer.scene().add_material({.base_color = {.x = 0.8F, .y = 0.8F, .z = 0.9F, .w = 0.3F},
                                                                         .roughness = 0.1F,
                                                                         .alpha_mode = AlphaMode::BLEND,
                                                                         .double_sided = true});
            (void)renderer.scene().add_instance({.mesh = world.meshes[TestScene::CUBE],
                                                 .material = glass,
                                                 .transform = {.translation = {.x = 0.0F, .y = 2.2F, .z = -1.5F}, .scale = {.x = 6.0F, .y = 0.02F, .z = 4.0F}}});
        }
        const ViewHandle view = renderer.add_view({.camera = test_camera({.x = 0.0F, .y = 1.6F, .z = 2.5F}, {.x = 0.0F, .y = 0.8F, .z = -4.0F},
                                                                         static_cast<float>(EXTENT.width) / static_cast<float>(EXTENT.height)),
                                                   .extent = EXTENT,
                                                   .debug_name = "pane view"});
        GraphRunner runner{*m_device, EXTENT};
        ImageReader color{*m_device, EXTENT, 8};
        std::uint64_t ran = 0;
        for (std::uint32_t frame = 0; frame < 3; ++frame)
        {
            ran = runner.run(renderer,
                             [&](RenderGraph& graph)
                             {
                                 const ViewOutputs& outputs = renderer.outputs(view);
                                 color.declare(graph, pane ? outputs.opaque_color : outputs.color);
                             });
        }
        colors[pane ? 0 : 1] = color.halves();
        counters[pane ? 0 : 1] = renderer.counters(view, ran).value();
    }
    std::uint32_t different = 0;
    for (std::size_t index = 0; index < colors[0].size(); ++index)
    {
        different += colors[0][index] != colors[1][index] ? 1U : 0U;
    }
    std::println("{}: {} channels differ; visible {} / {}, occlusion culled {} / {}, first phase {} / {}, transparent draws {}",
                 m_physical_device->properties().name, different, counters[0].visible, counters[1].visible, counters[0].occlusion_culled,
                 counters[1].occlusion_culled, counters[0].first_phase_draws, counters[1].first_phase_draws, counters[0].transparent_draws);
    EXPECT_EQ(different, 0U);
    EXPECT_EQ(counters[0].visible, counters[1].visible);
    EXPECT_EQ(counters[0].occlusion_culled, counters[1].occlusion_culled);
    EXPECT_EQ(counters[0].first_phase_draws, counters[1].first_phase_draws);
    EXPECT_EQ(counters[0].transparent_draws, 1U);
    EXPECT_EQ(counters[1].transparent_draws, 0U);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(TransparencyGpuTest, IntersectingSurfacesAreSortedPerPixel)
{
    // Two transparent rectangles crossing: one facing the camera at 5 m, one turned 35° about the vertical through it. Left of the
    // crossing one is nearer, right of it the other: the first layer is the nearer at every pixel (ray casts; pixels whose two
    // distances are within 2 cm, or on an edge, left out).
    Renderer renderer{*m_device, transparency_description()};
    const MeshData cube_data = cube_mesh();
    const MeshHandle cube = renderer.scene().add_mesh({.vertices = cube_data.vertices, .indices = cube_data.indices});
    const auto material = [&](Vector3 color)
    {
        return renderer.scene().add_material({.base_color = {.x = 0.0F, .y = 0.0F, .z = 0.0F, .w = 0.5F}, .emissive = color, .roughness = 1.0F,
                                              .alpha_mode = AlphaMode::BLEND});
    };
    constexpr float ANGLE = 0.6108652F; // 35°
    (void)renderer.scene().add_instance({.mesh = cube, .material = material({.x = 2.0F}),
                                         .transform = {.translation = {.x = 0.0F, .y = 0.0F, .z = -5.0F}, .scale = {.x = 3.0F, .y = 2.0F, .z = 0.001F}}});
    (void)renderer.scene().add_instance({.mesh = cube, .material = material({.z = 2.0F}),
                                         .transform = {.translation = {.x = 0.0F, .y = 0.0F, .z = -5.0F},
                                                       .rotation = {.x = 0.0F, .y = std::sin(ANGLE * 0.5F), .z = 0.0F, .w = std::cos(ANGLE * 0.5F)},
                                                       .scale = {.x = 3.0F, .y = 2.0F, .z = 0.001F}}});
    const ViewHandle view = renderer.add_view(plain_view());
    const LayerReadback read = read_layers(*m_device, renderer, view, 2);
    // The distances along each pixel's ray to both planes (the second through the point (0, 0, −5) with normal (sin a, 0, cos a)).
    const float aspect = static_cast<float>(EXTENT.width) / static_cast<float>(EXTENT.height);
    std::uint32_t checked = 0;
    std::uint32_t wrong = 0;
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const float u = (((static_cast<float>(x) + 0.5F) / static_cast<float>(EXTENT.width)) * 2.0F - 1.0F) * HALF_HEIGHT_PER_METER * aspect;
            const float v = (1.0F - ((static_cast<float>(y) + 0.5F) / static_cast<float>(EXTENT.height)) * 2.0F) * HALF_HEIGHT_PER_METER;
            const Vector3 direction{.x = u, .y = v, .z = -1.0F};
            const float t_facing = 5.0F;
            const Vector3 normal{.x = std::sin(ANGLE), .y = 0.0F, .z = std::cos(ANGLE)};
            const float t_turned = (normal.z * -5.0F) / (normal.x * direction.x + normal.z * direction.z);
            const Vector3 on_facing{.x = u * t_facing, .y = v * t_facing, .z = -t_facing};
            const Vector3 on_turned{.x = u * t_turned, .y = v * t_turned, .z = -t_turned};
            const float along = (on_turned.x * std::cos(ANGLE) - (on_turned.z + 5.0F) * std::sin(ANGLE));
            const bool in_facing = std::abs(on_facing.x) < 1.45F && std::abs(on_facing.y) < 0.95F;
            const bool in_turned = std::abs(along) < 1.45F && std::abs(on_turned.y) < 0.95F;
            if (!in_facing || !in_turned || std::abs(t_facing - t_turned) < 0.02F)
            {
                continue;
            }
            ++checked;
            const std::uint32_t nearer = t_facing < t_turned ? 1U : 2U;
            const std::size_t pixel = std::size_t{y} * EXTENT.width + x;
            if (read.visibility[0][pixel * 2] != nearer || read.visibility[1][pixel * 2] != 3U - nearer)
            {
                ++wrong;
            }
        }
    }
    std::println("{}: {} pixels where both surfaces are; {} sorted wrong", m_physical_device->properties().name, checked, wrong);
    EXPECT_GT(checked, 2000U);
    EXPECT_EQ(wrong, 0U);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(TransparencyGpuTest, DoubleSidedTransparentSurfacesShowTheirBackFaces)
{
    // Two transparent boxes side by side (opacity 0.5): a single-sided one shows its front face alone (one layer where it is), a
    // double-sided one its front and its back faces (two layers).
    Renderer renderer{*m_device, transparency_description()};
    const MeshData cube_data = cube_mesh();
    const MeshHandle cube = renderer.scene().add_mesh({.vertices = cube_data.vertices, .indices = cube_data.indices});
    for (const bool double_sided : {false, true})
    {
        const MaterialHandle glass = renderer.scene().add_material({.base_color = {.x = 0.0F, .y = 0.0F, .z = 0.0F, .w = 0.5F},
                                                                     .emissive = {.x = 1.0F, .y = 1.0F, .z = 1.0F},
                                                                     .roughness = 1.0F,
                                                                     .alpha_mode = AlphaMode::BLEND,
                                                                     .double_sided = double_sided});
        (void)renderer.scene().add_instance({.mesh = cube,
                                             .material = glass,
                                             .transform = {.translation = {.x = double_sided ? 0.8 : -0.8, .y = 0.0, .z = -4.0},
                                                           .scale = {.x = 1.0F, .y = 1.0F, .z = 1.0F}}});
    }
    const ViewHandle view = renderer.add_view(plain_view());
    const LayerReadback read = read_layers(*m_device, renderer, view, 2);
    // The boxes' middles: rows and columns well inside their front faces.
    std::array<std::array<std::uint32_t, 3>, 2> counts{}; // [box][0, 1, 2 layers]
    for (std::uint32_t y = 54; y < 74; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const std::uint32_t box = x >= 55 && x < 80 ? 0U : x >= 112 && x < 137 ? 1U : 2U;
            if (box < 2)
            {
                ++counts[box][std::min(read.count[std::size_t{y} * EXTENT.width + x], 2U)];
            }
        }
    }
    std::println("{}: single-sided box: {} pixels of one layer, {} of two; double-sided: {} of one, {} of two", m_physical_device->properties().name,
                 counts[0][1], counts[0][2], counts[1][1], counts[1][2]);
    EXPECT_EQ(counts[0][0] + counts[0][2], 0U);
    EXPECT_EQ(counts[1][0] + counts[1][1], 0U);
    EXPECT_GT(counts[0][1], 400U);
    EXPECT_GT(counts[1][2], 400U);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(TransparencyGpuTest, TheLayersDebugViewColorsPixelsByTheirLayers)
{
    // The TRANSPARENCY_LAYERS debug view: each pixel's color the layer count's over the opaque color's gray (as the composite pass
    // computes it); the opaque color and the counts those of the shaded view, to the bit (the passes before the composite see the
    // debug view as the shaded one).
    std::vector<Rectangle> rectangles = layered_scene();
    Renderer shaded_renderer{*m_device, transparency_description()};
    build(shaded_renderer.scene(), rectangles);
    const ViewHandle shaded_view = shaded_renderer.add_view(plain_view());
    const LayerReadback shaded = read_layers(*m_device, shaded_renderer, shaded_view, DEFAULT_TRANSPARENCY_LAYERS);
    Renderer renderer{*m_device, transparency_description()};
    build(renderer.scene(), rectangles);
    ViewDescription description = plain_view();
    description.debug_view = DebugView::TRANSPARENCY_LAYERS;
    const ViewHandle view = renderer.add_view(description);
    const LayerReadback read = read_layers(*m_device, renderer, view, DEFAULT_TRANSPARENCY_LAYERS);
    std::size_t opaque_apart = 0;
    for (std::size_t index = 0; index < read.opaque.size(); ++index)
    {
        opaque_apart += std::bit_cast<std::uint32_t>(read.opaque[index]) != std::bit_cast<std::uint32_t>(shaded.opaque[index]) ? 1U : 0U;
    }
    EXPECT_EQ(opaque_apart, 0U);
    EXPECT_EQ(read.count, shaded.count);
    const std::array<Vector3, 6> palette{Vector3{}, Vector3{.x = 0.15F, .y = 0.35F, .z = 1.0F}, Vector3{.x = 0.2F, .y = 0.85F, .z = 0.25F},
                                         Vector3{.x = 1.0F, .y = 0.9F, .z = 0.15F}, Vector3{.x = 1.0F, .y = 0.5F, .z = 0.1F}, Vector3{.x = 1.0F, .y = 0.1F, .z = 0.1F}};
    std::uint32_t beyond = 0;
    std::array<std::uint32_t, 5> counted{};
    for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
    {
        const std::uint32_t count = read.count[pixel];
        ++counted[std::min(count, 4U)];
        const float gray = 0.2126F * read.opaque[pixel * 4] + 0.7152F * read.opaque[pixel * 4 + 1] + 0.0722F * read.opaque[pixel * 4 + 2];
        const Vector3 tint = palette[std::min(count, 5U)];
        const float scale = 0.35F + 0.65F * std::clamp(gray, 0.0F, 1.0F);
        const std::array<float, 3> want = count == 0 ? std::array<float, 3>{gray * 0.3F, gray * 0.3F, gray * 0.3F}
                                                     : std::array<float, 3>{tint.x * scale, tint.y * scale, tint.z * scale};
        for (std::size_t channel = 0; channel < 3; ++channel)
        {
            beyond += std::abs(read.composite[pixel * 4 + channel] - want[channel]) > 2.0e-3F ? 1U : 0U;
        }
    }
    std::println("{}: pixels with 0/1/2/3/4 layers: {}/{}/{}/{}/{}", m_physical_device->properties().name, counted[0], counted[1], counted[2], counted[3],
                 counted[4]);
    EXPECT_GT(counted[3], 200U);
    EXPECT_EQ(beyond, 0U);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(TransparencyGpuTest, TransparentSurfacesAreNotTraced)
{
    // Rays meet no transparent surface (render-design.md R12a): the traced instances leave them out, and a material turned from BLEND
    // to SOLID counts as a change of what is traced, its instance traced from then on.
    RendererDescription description = transparency_description();
    description.scene.maximum_trace_words = 1U << 20U;
    description.tracing = TraceMethod::SOFTWARE;
    Renderer renderer{*m_device, description};
    std::vector<Rectangle> rectangles = layered_scene();
    build(renderer.scene(), rectangles);
    const ViewHandle view = renderer.add_view(plain_view());
    GraphRunner runner{*m_device, EXTENT};
    ImageReader reader{*m_device, EXTENT, 8};
    const auto traced_slots = [&]
    {
        (void)runner.run(renderer, [&](RenderGraph& graph) { reader.declare(graph, renderer.outputs(view).color); });
        std::vector<TracedInstance> traced{};
        renderer.scene().traced_instances(renderer.origin(), traced);
        std::set<std::uint32_t> slots{};
        for (const TracedInstance& instance : traced)
        {
            slots.insert(instance.slot);
        }
        return slots;
    };
    (void)traced_slots();
    std::set<std::uint32_t> opaque{};
    for (const Rectangle& rectangle : rectangles)
    {
        if (!rectangle.transparent)
        {
            opaque.insert(rectangle.slot);
        }
    }
    EXPECT_EQ(traced_slots(), opaque);
    const std::uint64_t changes = renderer.scene().trace_changes();
    renderer.scene().update_material(rectangles[2].material, {.base_color = {.x = 0.0F, .y = 0.0F, .z = 0.0F, .w = 1.0F},
                                                              .emissive = rectangles[2].color,
                                                              .roughness = 1.0F});
    EXPECT_GT(renderer.scene().trace_changes(), changes);
    opaque.insert(rectangles[2].slot);
    EXPECT_EQ(traced_slots(), opaque);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(TransparencyGpuTest, TransparencyValuesOutsideTheirRangesAreRefused)
{
    Renderer renderer{*m_device, transparency_description()};
    ViewDescription view = plain_view();
    view.transparency.layers = RENDERER_MAXIMUM_TRANSPARENCY_LAYERS + 1;
    EXPECT_THROW((void)renderer.add_view(view), InvalidUsageError);
    view.transparency.layers = 0;
    const ViewHandle handle = renderer.add_view(view);
    view.transparency.layers = RENDERER_MAXIMUM_TRANSPARENCY_LAYERS + 1;
    EXPECT_THROW(renderer.update_view(handle, view), InvalidUsageError);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(TransparencyGpuTest, NoLayersDrawsNoTransparentSurface)
{
    // Layers 0: transparent surfaces are not drawn (the color is the opaque color; no layer is declared).
    Renderer renderer{*m_device, transparency_description()};
    std::vector<Rectangle> rectangles = layered_scene();
    build(renderer.scene(), rectangles);
    ViewDescription description = plain_view();
    description.transparency.layers = 0;
    const ViewHandle view = renderer.add_view(description);
    GraphRunner runner{*m_device, EXTENT};
    ImageReader color{*m_device, EXTENT, 8};
    for (std::uint32_t frame = 0; frame < 2; ++frame)
    {
        (void)runner.run(renderer, [&](RenderGraph& graph) { color.declare(graph, renderer.outputs(view).color); });
    }
    EXPECT_FALSE(renderer.outputs(view).opaque_color.is_valid());
    EXPECT_FALSE(renderer.outputs(view).layer_visibility[0].is_valid());
    const std::vector<float> read = color.halves();
    // The wall's gray and the square's teal only.
    std::uint32_t other = 0;
    for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
    {
        const float r = read[pixel * 4];
        const float g = read[pixel * 4 + 1];
        const float b = read[pixel * 4 + 2];
        const bool wall = std::abs(r - 0.2F) < 1.0e-3F && std::abs(g - 0.2F) < 1.0e-3F && std::abs(b - 0.2F) < 1.0e-3F;
        const bool square = r == 0.0F && std::abs(g - 0.6F) < 1.0e-3F && std::abs(b - 0.6F) < 1.0e-3F;
        other += wall || square ? 0U : 1U;
    }
    EXPECT_EQ(other, 0U);
    EXPECT_TRUE(take_validation_messages().empty());
}

// ------------------------------------------------------------------------------------------------------- temporal anti-aliasing

/// @p rgba's red channel through T(c) = c / (1 + c) (temporal anti-aliasing's space), @p extent's pixels of rows @p stride wide.
auto
red_through_t(const std::vector<float>& rgba,
              Extent extent,
              std::uint32_t stride) -> std::vector<double>
{
    std::vector<double> values(std::size_t{extent.width} * extent.height);
    for (std::uint32_t y = 0; y < extent.height; ++y)
    {
        for (std::uint32_t x = 0; x < extent.width; ++x)
        {
            const double value = rgba[(std::size_t{y} * stride + x) * 4];
            values[std::size_t{y} * extent.width + x] = value / (1.0 + value);
        }
    }
    return values;
}

/// What temporal anti-aliasing makes of transparent bars moving across a still black wall.
struct MovingBars
{
    double temporal_error = 0.0;   // mean |output − 4 × 4 supersampled| through T over the measured frames
    double plain_error = 0.0;      // the same of one sample a pixel
    double brightest_trail = 0.0;  // the brightest pixel (through T) whose reference and its 5 × 5 neighbors are black (far from a bar)
    std::uint32_t trail_pixels = 0;
    double near_trail = 0.0;       // the mean (through T) of pixels black in the reference within 3 pixels behind a bar
    std::uint32_t near_pixels = 0;
    std::uint32_t reactive_pixels = 0; // pixels whose reactive mask is at least half the bars' opacity
};

TEST_P(TransparencyGpuTest, MovingTransparentSurfacesLeaveNoTrailUnderTemporalAntiAliasing)
{
    // A comb of transparent white bars (unlit) moving 1.3 pixels a frame across a still black wall, temporal anti-aliasing on, against
    // the 4 × 4 supersampled pictures through T. Mostly opaque bars (opacity 0.9): the motion vectors are the bars' (the first layer's
    // where its coverage reaches RENDERER_TRANSPARENCY_MOTION_COVERAGE), the reactive mask 0 — the temporal output is as near as one
    // sample a pixel and leaves no trail, as for opaque bars. Faint bars (opacity 0.3): the motion vectors are the wall's, so last frame's
    // picture is read where the bars were; the reactive mask (0.3) makes the current frame's share at least 0.3 ×
    // RENDERER_TEMPORAL_REACTIVE_SHARE there, which keeps what the output holds of where the bars were fainter than without it.
    constexpr Extent SMALL{.width = 96, .height = 96, .depth = 1};
    constexpr Extent LARGE{.width = SMALL.width * 4, .height = SMALL.height * 4, .depth = 1};
    const double pixel = 2.0 * 2.95 * std::tan(0.45) / 96.0; // meters a pixel at the bars (2.95 m from the camera)
    const auto measure = [&](float opacity) -> MovingBars
    {
        Renderer renderer{*m_device, transparency_description()};
        Scene& scene = renderer.scene();
        const MeshData cube = cube_mesh();
        const MeshHandle mesh = scene.add_mesh({.vertices = cube.vertices, .indices = cube.indices});
        const MaterialHandle glass = scene.add_material({.shading_model = ShadingModel::UNLIT,
                                                         .base_color = {.x = 1.0F, .y = 1.0F, .z = 1.0F, .w = opacity},
                                                         .alpha_mode = AlphaMode::BLEND});
        const MaterialHandle wall =
            scene.add_material({.shading_model = ShadingModel::UNLIT, .base_color = {.x = 0.0F, .y = 0.0F, .z = 0.0F, .w = 1.0F}});
        (void)scene.add_instance({.mesh = mesh, .material = wall, .transform = {.translation = {.z = -1.0}, .scale = {.x = 8.0F, .y = 8.0F, .z = 0.1F}}});
        const auto place = [](std::uint32_t bar, double offset) -> InstanceTransform
        {
            return {.translation = {.x = -1.4 + 0.25 * bar + offset},
                    .rotation = Quaternion::from_axis_angle({.z = 1.0F}, 0.08F),
                    .scale = {.x = 0.12F, .y = 1.6F, .z = 0.1F}};
        };
        std::vector<InstanceHandle> bars{};
        for (std::uint32_t bar = 0; bar < 6; ++bar)
        {
            bars.push_back(scene.add_instance({.mesh = mesh, .material = glass, .transform = place(bar, 0.0)}));
        }
        const auto flat = [](Extent extent, AntiAliasingMethod anti_aliasing)
        {
            return ViewDescription{.camera = test_camera({.z = 3.0F}, {}, static_cast<float>(extent.width) / static_cast<float>(extent.height)),
                                   .extent = extent,
                                   .culling = CullingMode::FRUSTUM,
                                   .ambient = {},
                                   .background = {},
                                   .anti_aliasing = anti_aliasing,
                                   .debug_name = "reactive test view"};
        };
        const ViewHandle temporal = renderer.add_view(flat(SMALL, AntiAliasingMethod::TEMPORAL));
        const ViewHandle plain = renderer.add_view(flat(SMALL, AntiAliasingMethod::NONE));
        const ViewHandle supersampled = renderer.add_view(flat(LARGE, AntiAliasingMethod::NONE));
        GraphRunner runner{*m_device, LARGE};
        runner.run_frames(renderer, 4);
        ImageReader temporal_reader{*m_device, SMALL, 8};
        ImageReader plain_reader{*m_device, SMALL, 8};
        ImageReader supersampled_reader{*m_device, LARGE, 8};
        ImageReader reactive_reader{*m_device, SMALL, 4};
        MovingBars measured{};
        for (std::uint32_t frame = 1; frame <= 32; ++frame)
        {
            for (std::uint32_t bar = 0; bar < bars.size(); ++bar)
            {
                scene.set_transform(bars[bar], place(bar, 1.3 * pixel * frame));
            }
            (void)runner.run(renderer,
                             [&](RenderGraph& graph)
                             {
                                 temporal_reader.declare(graph, renderer.outputs(temporal).temporal);
                                 plain_reader.declare(graph, renderer.outputs(plain).color);
                                 supersampled_reader.declare(graph, renderer.outputs(supersampled).color);
                                 reactive_reader.declare(graph, renderer.outputs(temporal).reactive);
                             });
            if (frame <= 16)
            {
                continue; // measured once the history has seen the motion for a while
            }
            const std::vector<double> output = red_through_t(temporal_reader.halves(), SMALL, SMALL.width);
            const std::vector<double> one_sample = red_through_t(plain_reader.halves(), SMALL, SMALL.width);
            const std::vector<double> large = red_through_t(supersampled_reader.halves(), LARGE, LARGE.width);
            const std::vector<float> reactive = reactive_reader.floats();
            std::vector<double> reference(std::size_t{SMALL.width} * SMALL.height);
            for (std::uint32_t y = 0; y < SMALL.height; ++y)
            {
                for (std::uint32_t x = 0; x < SMALL.width; ++x)
                {
                    double sum = 0.0;
                    for (std::uint32_t sample = 0; sample < 16; ++sample)
                    {
                        sum += large[(std::size_t{y} * 4 + sample / 4) * LARGE.width + std::size_t{x} * 4 + sample % 4];
                    }
                    reference[std::size_t{y} * SMALL.width + x] = sum / 16.0;
                }
            }
            const double pixels = static_cast<double>(reference.size());
            for (std::size_t index = 0; index < reference.size(); ++index)
            {
                measured.temporal_error += std::abs(output[index] - reference[index]) / (16.0 * pixels);
                measured.plain_error += std::abs(one_sample[index] - reference[index]) / (16.0 * pixels);
                measured.reactive_pixels += reactive[index] >= 0.5F * opacity ? 1U : 0U;
            }
            for (std::uint32_t y = 2; y + 2 < SMALL.height; ++y)
            {
                for (std::uint32_t x = 2; x + 3 < SMALL.width; ++x)
                {
                    const std::size_t index = std::size_t{y} * SMALL.width + x;
                    // Far from every bar: the reference black over 5 × 5 pixels.
                    bool black = true;
                    for (std::uint32_t neighbor = 0; neighbor < 25 && black; ++neighbor)
                    {
                        black = reference[(std::size_t{y} + neighbor / 5 - 2) * SMALL.width + x + neighbor % 5 - 2] == 0.0;
                    }
                    if (black)
                    {
                        measured.brightest_trail = std::max(measured.brightest_trail, output[index]);
                        ++measured.trail_pixels;
                    }
                    // Just behind a bar (they move toward +x): black in the reference with a bar's pixel 1 to 3 pixels to the right.
                    if (reference[index] == 0.0 && (reference[index + 1] > 0.0 || reference[index + 2] > 0.0 || reference[index + 3] > 0.0))
                    {
                        measured.near_trail += output[index];
                        ++measured.near_pixels;
                    }
                }
            }
        }
        EXPECT_TRUE(take_validation_messages().empty());
        measured.near_trail /= std::max(measured.near_pixels, 1U);
        return measured;
    };
    const MovingBars opaque = measure(0.9F);
    const MovingBars faint = measure(0.3F);
    for (const auto& [name, bars] : std::array{std::pair{"opacity 0.9", &opaque}, std::pair{"opacity 0.3", &faint}})
    {
        std::println("{}: transparent bars ({}) moving 1.3 pixels a frame: temporal anti-aliasing {:.5f}, one sample a pixel {:.5f} ({:.2f}); "
                     "the brightest of {} pixels far from them {:.4f}, the mean of {} just behind them {:.4f}; {} pixels reactive",
                     m_physical_device->properties().name, name, bars->temporal_error, bars->plain_error, bars->temporal_error / bars->plain_error,
                     bars->trail_pixels, bars->brightest_trail, bars->near_pixels, bars->near_trail, bars->reactive_pixels);
    }
    EXPECT_GT(opaque.trail_pixels, 16U * 100U);
    EXPECT_EQ(opaque.reactive_pixels, 0U);
    EXPECT_LT(opaque.temporal_error, 1.1 * opaque.plain_error);
    EXPECT_LT(opaque.brightest_trail, 0.02);
    EXPECT_GT(faint.reactive_pixels, 16U * 1000U);
    EXPECT_LT(faint.brightest_trail, 0.02);
    EXPECT_LT(faint.near_trail, FAINT_TRAIL_BOUND);
    EXPECT_LT(faint.temporal_error, FAINT_ERROR_BOUND * faint.plain_error);
}

// ------------------------------------------------------------------------------------------------------------------------- picture

/// The test scene with transparent objects: a blue glass sphere, an amber pane, a green unlit sheet, seen with temporal anti-aliasing.
void
add_transparent_objects(Scene& scene,
                        const TestScene& world)
{
    const MaterialHandle glass = scene.add_material({.base_color = {.x = 0.35F, .y = 0.55F, .z = 0.95F, .w = 0.35F}, .roughness = 0.1F, .alpha_mode = AlphaMode::BLEND});
    const MaterialHandle amber = scene.add_material({.base_color = {.x = 0.95F, .y = 0.6F, .z = 0.15F, .w = 0.5F}, .roughness = 0.4F, .alpha_mode = AlphaMode::BLEND,
                                                     .double_sided = true});
    const MaterialHandle sheet = scene.add_material({.shading_model = ShadingModel::UNLIT,
                                                     .base_color = {.x = 0.2F, .y = 0.9F, .z = 0.4F, .w = 0.45F},
                                                     .alpha_mode = AlphaMode::BLEND,
                                                     .double_sided = true});
    (void)scene.add_instance({.mesh = world.meshes[TestScene::SPHERE], .material = glass,
                              .transform = {.translation = {.x = -0.9F, .y = 1.0F, .z = -1.8F}, .scale = {.x = 0.8F, .y = 0.8F, .z = 0.8F}}});
    (void)scene.add_instance({.mesh = world.meshes[TestScene::CUBE], .material = amber,
                              .transform = {.translation = {.x = 1.1F, .y = 1.1F, .z = -2.6F}, .rotation = normalized(Quaternion{.y = 0.3F, .w = 0.95F}),
                                            .scale = {.x = 1.4F, .y = 1.4F, .z = 0.03F}}});
    (void)scene.add_instance({.mesh = world.meshes[TestScene::CUBE], .material = sheet,
                              .transform = {.translation = {.x = 0.0F, .y = 0.5F, .z = -1.2F}, .scale = {.x = 3.0F, .y = 0.6F, .z = 0.01F}}});
}

TEST_P(TransparencyGpuTest, TransparencyPictureAgainstItsReference)
{
    constexpr Extent PICTURE{.width = 192, .height = 128, .depth = 1};
    Renderer renderer{*m_device, transparency_description()};
    TestScene world{};
    world.build(renderer.scene());
    add_transparent_objects(renderer.scene(), world);
    const ViewHandle view = renderer.add_view({.camera = test_camera({.x = 0.0F, .y = 1.6F, .z = 2.5F}, {.x = 0.0F, .y = 0.8F, .z = -4.0F},
                                                                     static_cast<float>(PICTURE.width) / static_cast<float>(PICTURE.height)),
                                               .extent = PICTURE,
                                               .anti_aliasing = AntiAliasingMethod::TEMPORAL,
                                               .debug_name = "transparency picture"});
    GraphRunner runner{*m_device, PICTURE};
    ImageReader reader{*m_device, PICTURE, 4};
    for (std::uint32_t frame = 0; frame < 16; ++frame)
    {
        (void)runner.run(renderer, [&](RenderGraph& graph) { reader.declare(graph, renderer.outputs(view).output); });
    }
    const RgbaImage picture{.extent = PICTURE, .rgba = reader.bytes()};
    if (const char* const pictures = std::getenv("GFX_TEST_PICTURE_DIRECTORY"); pictures != nullptr)
    {
        render_graph_examples::write_file(std::filesystem::path{pictures} / std::format("renderer_transparency_device{}.png", GetParam()),
                                          render_graph_examples::encode_png(picture));
    }
    const std::filesystem::path reference_path = std::filesystem::path{GFX_RENDERER_TEST_REFERENCES} / "transparency.png";
    ASSERT_TRUE(std::filesystem::exists(reference_path)) << "no reference picture " << reference_path;
    const RgbaImage reference = render_graph_examples::decode_png(render_graph_examples::read_file(reference_path));
    const render_graph_examples::ImageComparison comparison = render_graph_examples::compare_images(picture, reference);
    std::println("transparency: against the reference, CIEDE2000 mean {:.3f}, 99th percentile {:.3f}, largest {:.2f}; SSIM {:.4f}", comparison.mean_delta_e,
                 comparison.p99_delta_e, comparison.maximum_delta_e, comparison.mean_ssim);
    constexpr render_graph_examples::ImageTolerance TOLERANCE{.p99_delta_e = 1.5, .mean_ssim = 0.99};
    EXPECT_TRUE(render_graph_examples::within(comparison, TOLERANCE))
        << "CIEDE2000 mean " << comparison.mean_delta_e << ", 99th percentile " << comparison.p99_delta_e << ", SSIM " << comparison.mean_ssim;
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(TransparencyGpuTest, TheTransparencyPassesAreMeasured)
{
    // The test scene with its transparent objects at 1920 × 1080, four layers: the GPU time of the layers' passes and the composite.
    constexpr Extent MEASURED{.width = 1920, .height = 1080, .depth = 1};
    Renderer renderer{*m_device, transparency_description()};
    TestScene world{};
    world.build(renderer.scene());
    add_transparent_objects(renderer.scene(), world);
    const ViewHandle view = renderer.add_view({.camera = test_camera({.x = 0.0F, .y = 1.6F, .z = 2.5F}, {.x = 0.0F, .y = 0.8F, .z = -4.0F},
                                                                     static_cast<float>(MEASURED.width) / static_cast<float>(MEASURED.height)),
                                               .extent = MEASURED,
                                               .anti_aliasing = AntiAliasingMethod::TEMPORAL,
                                               .debug_name = "measured view"});
    GraphRunner runner{*m_device, MEASURED};
    ImageReader reader{*m_device, MEASURED, 4};
    std::map<std::string, double> totals{};
    std::uint32_t timed = 0;
    for (std::uint32_t frame = 0; frame < 32; ++frame)
    {
        (void)runner.run(renderer, [&](RenderGraph& graph) { reader.declare(graph, renderer.outputs(view).output); });
        const std::span<const PassTiming> timings = runner.graph().pass_timings();
        if (frame >= 12 && !timings.empty())
        {
            ++timed;
            for (const PassTiming& timing : timings)
            {
                totals[std::string{timing.name}] += timing.milliseconds;
            }
        }
    }
    ASSERT_GT(timed, 0U);
    std::array<double, TRANSPARENCY_PASS_KINDS> kinds{};
    double composite = 0.0;
    for (const auto& [name, milliseconds] : totals)
    {
        for (std::size_t kind = 0; kind < TRANSPARENCY_PASS_KINDS; ++kind)
        {
            if (name.find("transparency layer") != std::string::npos && name.ends_with(TRANSPARENCY_PASS_NAMES[kind]))
            {
                kinds[kind] += milliseconds / timed;
            }
        }
        if (name.find("transparency composite") != std::string::npos)
        {
            composite += milliseconds / timed;
        }
    }
    std::println("{}: GPU time of transparency (four layers, every layer's passes summed)", m_physical_device->properties().name);
    double total = composite;
    for (std::size_t kind = 0; kind < TRANSPARENCY_PASS_KINDS; ++kind)
    {
        std::println("  {:<20} {:8.3f} ms", TRANSPARENCY_PASS_NAMES[kind], kinds[kind]);
        total += kinds[kind];
    }
    std::println("  {:<20} {:8.3f} ms", "composite", composite);
    std::println("  {:<20} {:8.3f} ms", "transparency", total);
    EXPECT_TRUE(take_validation_messages().empty());
}

} // namespace
