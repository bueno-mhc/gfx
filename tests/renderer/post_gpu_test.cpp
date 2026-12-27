// The post chain and the displays (render-design.md R11b) on every GPU of the machine, with the validation layers and
// synchronization validation: the output pass against the CPU references (post.cppm) from the read-back color — every tonemapper
// and display, automatic exposure's histogram, metering and adaptation, the dual-filter bloom, grading LUTs (uploaded in pieces),
// vignetting, chromatic aberration and grain —, refusals, a picture and the passes' cost.
#include <gtest/gtest.h>

#include "lit_reader.hpp"

import render_graph_examples.image;

namespace
{

using namespace gfx::tests::renderer_gpu;
using namespace gfx::tests::renderer_lit;
using render_graph_examples::RgbaImage;

class PostGpuTest : public RendererGpuTest
{
protected:
    /// The test renderer's description with room for the emitter grid's materials.
    [[nodiscard]] static auto post_description() -> RendererDescription
    {
        RendererDescription description = renderer_description();
        description.scene.maximum_materials = 64;
        description.scene.maximum_instances = std::max(description.scene.maximum_instances, 64U);
        return description;
    }
};

INSTANTIATE_TEST_SUITE_P(Gpu,
                         PostGpuTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

constexpr Extent EXTENT{.width = 96, .height = 64, .depth = 1};

/// A view looking at the plane z = 0 from (0, 0, 3): no light, no ambient light, @p background where nothing is drawn.
auto
post_view(Extent extent = EXTENT,
          Vector3 background = {}) -> ViewDescription
{
    ViewDescription view{.camera = test_camera({.z = 3.0F}, {}, static_cast<float>(extent.width) / static_cast<float>(extent.height)),
                         .extent = extent,
                         .culling = CullingMode::FRUSTUM,
                         .ambient = {},
                         .background = background,
                         .debug_name = "post test view"};
    return view;
}

/// Adds an emissive square (the unit cube flattened) at @p x, @p y of side @p size, emitting @p color × @p strength; returns its
/// material.
auto
add_emitter(Scene& scene,
            MeshHandle cube,
            float x,
            float y,
            float size,
            Vector3 color,
            float strength) -> MaterialHandle
{
    const MaterialHandle material = scene.add_material({.base_color = {.x = 0.0F, .y = 0.0F, .z = 0.0F, .w = 1.0F},
                                                        .emissive = color,
                                                        .emissive_strength = strength,
                                                        .roughness = 1.0F});
    (void)scene.add_instance({.mesh = cube, .material = material, .transform = {.translation = {.x = x, .y = y}, .scale = {.x = size, .y = size, .z = 0.01F}}});
    return material;
}

/// A grid of 8 × 6 emissive squares: hues around the circle, strengths from 2^−5 to 2^7 (HDR values past any display).
void
add_emitter_grid(Scene& scene)
{
    const MeshData cube_data = cube_mesh();
    const MeshHandle cube = scene.add_mesh({.vertices = cube_data.vertices, .indices = cube_data.indices});
    for (std::uint32_t row = 0; row < 6; ++row)
    {
        for (std::uint32_t column = 0; column < 8; ++column)
        {
            const float hue = static_cast<float>(column) / 8.0F * 6.2831853F;
            const Vector3 color{.x = 0.6F + 0.4F * std::cos(hue), .y = 0.6F + 0.4F * std::cos(hue - 2.0944F), .z = 0.6F + 0.4F * std::cos(hue + 2.0944F)};
            const float strength = std::exp2(-5.0F + 12.0F * static_cast<float>(row * 8 + column) / 47.0F);
            (void)add_emitter(scene, cube, -1.75F + 0.5F * static_cast<float>(column), 1.0F - 0.4F * static_cast<float>(row), 0.42F, color, strength);
        }
    }
}

/// Reads a graph buffer back.
class BufferReader
{
public:
    BufferReader(Device& device,
                 std::uint64_t size)
        : m_buffer{device.create_buffer({.size = size,
                                         .usage = BufferUsage::TRANSFER_DESTINATION,
                                         .location = MemoryLocation::HOST_READBACK,
                                         .bindless = false,
                                         .debug_name = "test: buffer read back"})}
        , m_size{size}
    {
    }

    void declare(RenderGraph& graph,
                 GraphBuffer source)
    {
        ImportedBuffer imported = ImportedBuffer::of(*m_buffer);
        imported.initial_state = ResourceState::UNDEFINED;
        imported.final_state = ResourceState::HOST_READ;
        const GraphBuffer buffer = graph.import_buffer(imported);
        struct Read
        {
            GraphBuffer source{};
            GraphBuffer buffer{};
        };
        graph.add_transfer_pass<Read>(
            "test: buffer read back",
            [&](PassBuilder& pass, Read& data)
            {
                data.source = source;
                pass.read(source, ResourceState::TRANSFER_SOURCE);
                data.buffer = pass.write(buffer, ResourceState::TRANSFER_DESTINATION);
            },
            [size = m_size](const Read& data, PassContext& context, TransferRecorder& recorder)
            {
                const std::array regions{BufferCopyRegion{.size = size}};
                recorder.copy_buffer(context.buffer(data.source), context.buffer(data.buffer), regions);
            });
    }

    template<class Value>
    [[nodiscard]] auto values() const -> std::vector<Value>
    {
        m_buffer->invalidate_mapped_range();
        const std::span<const std::byte> bytes = m_buffer->mapped_memory();
        std::vector<Value> result(bytes.size() / sizeof(Value));
        std::memcpy(result.data(), bytes.data(), result.size() * sizeof(Value));
        return result;
    }

private:
    std::unique_ptr<Buffer> m_buffer{};
    std::uint64_t m_size{0};
};

/// The output's pixels decoded to floats (three a pixel): 8-bit sRGB, 10-bit PQ or half floats.
auto
decode_output(OutputEncoding encoding,
              const ImageReader& reader,
              Extent extent) -> std::vector<float>
{
    std::vector<float> values(std::size_t{extent.width} * extent.height * 3);
    if (encoding == OutputEncoding::SRGB)
    {
        const std::vector<std::byte> bytes = reader.bytes();
        for (std::size_t pixel = 0; pixel < values.size() / 3; ++pixel)
        {
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                values[pixel * 3 + channel] = static_cast<float>(std::to_integer<int>(bytes[pixel * 4 + channel])) / 255.0F;
            }
        }
    }
    else if (encoding == OutputEncoding::HDR10)
    {
        const std::vector<std::uint32_t> words = reader.words();
        for (std::size_t pixel = 0; pixel < values.size() / 3; ++pixel)
        {
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                values[pixel * 3 + channel] = static_cast<float>((words[pixel] >> (10 * channel)) & 0x3FFU) / 1023.0F;
            }
        }
    }
    else
    {
        const std::vector<float> halves = reader.halves();
        for (std::size_t pixel = 0; pixel < values.size() / 3; ++pixel)
        {
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                values[pixel * 3 + channel] = halves[pixel * 4 + channel];
            }
        }
    }
    return values;
}

/// How far @p value is from @p expected in the output's steps (8 bits, 10 bits, or relative for half floats).
auto
steps_apart(OutputEncoding encoding,
            float value,
            float expected) -> double
{
    switch (encoding)
    {
        case OutputEncoding::SRGB:
            return std::abs(static_cast<double>(value) - static_cast<double>(expected)) * 255.0;
        case OutputEncoding::HDR10:
            return std::abs(static_cast<double>(value) - static_cast<double>(expected)) * 1023.0;
        case OutputEncoding::SCRGB:
            return std::abs(static_cast<double>(value) - static_cast<double>(expected)) / (std::abs(static_cast<double>(expected)) * 0x1p-10 + 1.0e-4);
    }
    return 0.0;
}

/// The texture bytes of an output of @p encoding.
auto
output_texel_bytes(OutputEncoding encoding) -> std::uint32_t
{
    return encoding == OutputEncoding::SCRGB ? 8U : 4U;
}

// ------------------------------------------------------------------------------------------------- tonemappers and displays

TEST_P(PostGpuTest, TheOutputEncodesEachTonemapperAndDisplayAsTheCpuDoes)
{
    // The emitter grid (values from 2^−5 to past 2^7, every hue) through every tonemapper on SRGB, and on HDR10 and scRGB at two
    // peaks and paper whites: each output pixel is the CPU's encode_output() of its read-back color times the exposure, within a step
    // of the output.
    struct Configuration
    {
        OutputEncoding encoding;
        Tonemapper tonemapper;
        float paper_white;
        float peak;
    };
    const std::array CONFIGURATIONS{Configuration{OutputEncoding::SRGB, Tonemapper::NONE, 203.0F, 1000.0F},
                                    Configuration{OutputEncoding::SRGB, Tonemapper::ACES_FITTED, 203.0F, 1000.0F},
                                    Configuration{OutputEncoding::SRGB, Tonemapper::AGX, 203.0F, 1000.0F},
                                    Configuration{OutputEncoding::SRGB, Tonemapper::PBR_NEUTRAL, 203.0F, 1000.0F},
                                    Configuration{OutputEncoding::HDR10, Tonemapper::ACES_FITTED, 203.0F, 1000.0F},
                                    Configuration{OutputEncoding::HDR10, Tonemapper::ACES_FITTED, 100.0F, 400.0F},
                                    Configuration{OutputEncoding::SCRGB, Tonemapper::ACES_FITTED, 80.0F, 1000.0F},
                                    Configuration{OutputEncoding::SCRGB, Tonemapper::ACES_FITTED, 300.0F, 4000.0F}};
    Renderer renderer{*m_device, post_description()};
    add_emitter_grid(renderer.scene());
    ViewDescription view = post_view(EXTENT, {.x = 0.02F, .y = 0.05F, .z = 0.1F});
    view.exposure = 0.8F;
    const ViewHandle handle = renderer.add_view(view);
    GraphRunner runner{*m_device, EXTENT};
    for (const Configuration& configuration : CONFIGURATIONS)
    {
        view.tonemapper = configuration.tonemapper;
        view.display = {.encoding = configuration.encoding, .paper_white = configuration.paper_white, .peak_luminance = configuration.peak};
        renderer.update_view(handle, view);
        ImageReader color_reader{*m_device, EXTENT, 8};
        ImageReader output_reader{*m_device, EXTENT, output_texel_bytes(configuration.encoding)};
        for (std::uint32_t frame = 0; frame < 2; ++frame)
        {
            (void)runner.run(renderer,
                             [&](RenderGraph& graph)
                             {
                                 color_reader.declare(graph, renderer.outputs(handle).color);
                                 output_reader.declare(graph, renderer.outputs(handle).output);
                             });
        }
        const std::vector<float> color = color_reader.halves();
        const std::vector<float> output = decode_output(configuration.encoding, output_reader, EXTENT);
        double largest = 0.0;
        std::uint32_t beyond = 0;
        for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
        {
            const LinearColor exposed{color[pixel * 4] * view.exposure, color[pixel * 4 + 1] * view.exposure, color[pixel * 4 + 2] * view.exposure};
            const LinearColor expected =
                encode_output(configuration.encoding, configuration.tonemapper, exposed, configuration.paper_white, configuration.peak);
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                const double apart = steps_apart(configuration.encoding, output[pixel * 3 + channel], expected[channel]);
                largest = std::max(largest, apart);
                beyond += apart > 1.0 ? 1U : 0U;
            }
        }
        std::println("{} ({} {}, paper white {}, peak {}): largest difference {:.3f} steps", m_physical_device->properties().name,
                     configuration.encoding, configuration.tonemapper, configuration.paper_white, configuration.peak, largest);
        EXPECT_EQ(beyond, 0U) << std::format("{} {} {} {}", configuration.encoding, configuration.tonemapper, configuration.paper_white,
                                             configuration.peak);
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(PostGpuTest, HdrOutputsKeepPaperWhiteAndReachThePeak)
{
    // An exposed 1 is paper white: PQ(203 cd/m²) on HDR10, 203 / 80 on scRGB; a patch far past the display reaches its peak.
    Renderer renderer{*m_device, post_description()};
    const MeshData cube_data = cube_mesh();
    const MeshHandle cube = renderer.scene().add_mesh({.vertices = cube_data.vertices, .indices = cube_data.indices});
    (void)add_emitter(renderer.scene(), cube, -0.8F, 0.0F, 1.2F, {.x = 1.0F, .y = 1.0F, .z = 1.0F}, 1.0F);
    (void)add_emitter(renderer.scene(), cube, 0.8F, 0.0F, 1.2F, {.x = 1.0F, .y = 1.0F, .z = 1.0F}, 500.0F);
    ViewDescription view = post_view();
    GraphRunner runner{*m_device, EXTENT};
    const ViewHandle handle = renderer.add_view(view);
    const std::array<std::uint32_t, 2> PIXELS{std::uint32_t{32 * EXTENT.width + 24}, std::uint32_t{32 * EXTENT.width + 72}};
    for (const OutputEncoding encoding : {OutputEncoding::HDR10, OutputEncoding::SCRGB})
    {
        view.display = {.encoding = encoding, .paper_white = 203.0F, .peak_luminance = 1000.0F};
        renderer.update_view(handle, view);
        ImageReader reader{*m_device, EXTENT, output_texel_bytes(encoding)};
        for (std::uint32_t frame = 0; frame < 2; ++frame)
        {
            (void)runner.run(renderer, [&](RenderGraph& graph) { reader.declare(graph, renderer.outputs(handle).output); });
        }
        const std::vector<float> output = decode_output(encoding, reader, EXTENT);
        const float paper = output[std::size_t{PIXELS[0]} * 3];
        const float peak = output[std::size_t{PIXELS[1]} * 3];
        std::println("{} ({}): paper white {}, the bright patch {}", m_physical_device->properties().name, encoding, paper, peak);
        if (encoding == OutputEncoding::HDR10)
        {
            EXPECT_NEAR(paper, encode_pq(203.0F), 1.0 / 1023.0);
            EXPECT_NEAR(peak, encode_pq(1000.0F), 1.0 / 1023.0);
        }
        else
        {
            EXPECT_NEAR(paper, 203.0F / 80.0F, 2.0e-3);
            EXPECT_NEAR(peak, 1000.0F / 80.0F, 0.02);
        }
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

// --------------------------------------------------------------------------------------------------------- automatic exposure

TEST_P(PostGpuTest, AutomaticExposureMetersTheHistogramAndAdapts)
{
    // A wall emitting a uniform luminance fills the view: the histogram is the CPU's binning of the read-back color (a few pixels on
    // a bin's edge may fall in its neighbor), the metered EV100 the CPU's of that histogram, the first frame's exposure its target;
    // then the wall brightens sixteen times and the EV100 adapts frame by frame as adapted_ev100() says (to the light at its rate),
    // then darkens back (to the dark at its rate); the output uses each frame's exposure.
    Renderer renderer{*m_device, post_description()};
    const MeshData cube_data = cube_mesh();
    const MeshHandle cube = renderer.scene().add_mesh({.vertices = cube_data.vertices, .indices = cube_data.indices});
    const MaterialHandle wall = add_emitter(renderer.scene(), cube, 0.0F, 0.0F, 8.0F, {.x = 0.9F, .y = 0.8F, .z = 0.7F}, 0.6F);
    ViewDescription view = post_view();
    view.exposure_mode = ExposureMode::AUTOMATIC;
    view.automatic_exposure = {.compensation = 0.5F, .adaptation_to_light = 3.0F, .adaptation_to_dark = 1.0F};
    view.tonemapper = Tonemapper::NONE;
    const ViewHandle handle = renderer.add_view(view);
    renderer.set_frame_time(0.1F);
    GraphRunner runner{*m_device, EXTENT};
    ImageReader color_reader{*m_device, EXTENT, 8};
    ImageReader output_reader{*m_device, EXTENT, 4};
    BufferReader histogram_reader{*m_device, std::uint64_t{RENDERER_EXPOSURE_BINS} * 4};
    BufferReader exposure_reader{*m_device, std::uint64_t{RENDERER_EXPOSURE_WORDS} * 4};
    const AutomaticExposureDescription& metering = view.automatic_exposure;
    const float minimum_log2 = metering.minimum_ev100 - 3.0F;
    const float maximum_log2 = metering.maximum_ev100 - 3.0F;
    float previous_ev100 = std::numeric_limits<float>::quiet_NaN();
    const auto frame = [&](std::uint32_t index)
    {
        (void)runner.run(renderer,
                         [&](RenderGraph& graph)
                         {
                             color_reader.declare(graph, renderer.outputs(handle).color);
                             output_reader.declare(graph, renderer.outputs(handle).output);
                             histogram_reader.declare(graph, renderer.outputs(handle).exposure_histogram);
                             exposure_reader.declare(graph, renderer.outputs(handle).exposure);
                         });
        const std::vector<float> color = color_reader.halves();
        const std::vector<std::uint32_t> histogram = histogram_reader.values<std::uint32_t>();
        const std::vector<float> exposure = exposure_reader.values<float>();
        // The histogram: the CPU's bins of the read-back color, give or take a pixel on an edge.
        std::vector<std::uint32_t> expected(RENDERER_EXPOSURE_BINS, 0);
        for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
        {
            const std::int32_t bin = exposure_bin(luminance({color[pixel * 4], color[pixel * 4 + 1], color[pixel * 4 + 2]}), minimum_log2, maximum_log2);
            if (bin >= 0)
            {
                ++expected[static_cast<std::size_t>(bin)];
            }
        }
        std::uint32_t moved = 0;
        for (std::size_t bin = 0; bin < RENDERER_EXPOSURE_BINS; ++bin)
        {
            moved += expected[bin] > histogram[bin] ? expected[bin] - histogram[bin] : 0U;
        }
        EXPECT_LE(moved, EXTENT.width * EXTENT.height / 100) << "frame " << index;
        // The target from that histogram, the adaptation from last frame's EV100, the exposure from it.
        const float target = target_ev100(metered_log2_luminance(histogram, minimum_log2, maximum_log2, metering.low_fraction, metering.high_fraction),
                                          metering.compensation, metering.minimum_ev100, metering.maximum_ev100);
        const float ev100 = std::isnan(previous_ev100) ? target : adapted_ev100(previous_ev100, target, 0.1F, metering.adaptation_to_light, metering.adaptation_to_dark);
        EXPECT_NEAR(exposure[2], target, 1.0e-4) << "frame " << index;
        EXPECT_NEAR(exposure[1], ev100, 1.0e-4) << "frame " << index;
        EXPECT_NEAR(exposure[0], 1.0 / (1.2 * std::exp2(static_cast<double>(exposure[1]))), 1.0e-6 * exposure[0]) << "frame " << index;
        EXPECT_FLOAT_EQ(exposure[3], 1.0F);
        // The output at the center: the color times this frame's exposure.
        const std::size_t center = std::size_t{EXTENT.height / 2} * EXTENT.width + EXTENT.width / 2;
        const std::vector<std::byte> output = output_reader.bytes();
        const float shown = encode_srgb(std::clamp(color[center * 4] * exposure[0], 0.0F, 1.0F));
        EXPECT_NEAR(std::to_integer<int>(output[center * 4]) / 255.0, shown, 1.0 / 255.0) << "frame " << index;
        previous_ev100 = exposure[1];
        return std::pair{target, exposure[1]};
    };
    const auto [first_target, first_ev100] = frame(0);
    EXPECT_FLOAT_EQ(first_target, first_ev100) << "the first frame starts at its target";
    // Metered: the wall's luminance (0.6 × the color's luminance) → log2 L + 3 − 0.5, to half a bin.
    const float wall_luminance = 0.6F * luminance({0.9F, 0.8F, 0.7F});
    EXPECT_NEAR(first_target, std::log2(wall_luminance) + 3.0F - 0.5F, 0.5F * (maximum_log2 - minimum_log2) / RENDERER_EXPOSURE_BINS + 1.0e-3F);
    renderer.scene().update_material(wall, {.base_color = {.x = 0.0F, .y = 0.0F, .z = 0.0F, .w = 1.0F},
                                            .emissive = {.x = 0.9F, .y = 0.8F, .z = 0.7F},
                                            .emissive_strength = 9.6F,
                                            .roughness = 1.0F});
    float last = first_ev100;
    for (std::uint32_t index = 1; index < 8; ++index)
    {
        const auto [target, ev100] = frame(index);
        if (index >= 2)
        {
            EXPECT_GT(ev100, last) << "brightening toward " << target;
            EXPECT_LT(ev100, target);
        }
        last = ev100;
    }
    renderer.scene().update_material(wall, {.base_color = {.x = 0.0F, .y = 0.0F, .z = 0.0F, .w = 1.0F},
                                            .emissive = {.x = 0.9F, .y = 0.8F, .z = 0.7F},
                                            .emissive_strength = 0.6F,
                                            .roughness = 1.0F});
    for (std::uint32_t index = 8; index < 12; ++index)
    {
        const auto [target, ev100] = frame(index);
        if (index >= 9)
        {
            EXPECT_LT(ev100, last) << "darkening toward " << target;
            EXPECT_GT(ev100, target);
        }
        last = ev100;
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(PostGpuTest, MeteringIgnoresTheDarkestAndBrightestPixels)
{
    // The emitter grid on black spans twelve stops: its histogram fills many bins, so the fractions matter. Under two pairs of
    // fractions the metered target is the CPU's of the read-back histogram, and the pairs give targets more than half a stop apart
    // (black pixels fall below the histogram and are not counted).
    Renderer renderer{*m_device, post_description()};
    add_emitter_grid(renderer.scene());
    GraphRunner runner{*m_device, EXTENT};
    ImageReader color_reader{*m_device, EXTENT, 8};
    BufferReader histogram_reader{*m_device, std::uint64_t{RENDERER_EXPOSURE_BINS} * 4};
    BufferReader exposure_reader{*m_device, std::uint64_t{RENDERER_EXPOSURE_WORDS} * 4};
    std::vector<float> targets{};
    for (const auto& [low, high] : {std::pair{0.4F, 0.9F}, std::pair{0.05F, 0.5F}})
    {
        ViewDescription view = post_view();
        view.exposure_mode = ExposureMode::AUTOMATIC;
        view.automatic_exposure = {.compensation = -1.0F, .low_fraction = low, .high_fraction = high};
        const ViewHandle handle = renderer.add_view(view);
        for (std::uint32_t frame = 0; frame < 2; ++frame)
        {
            (void)runner.run(renderer,
                             [&](RenderGraph& graph)
                             {
                                 color_reader.declare(graph, renderer.outputs(handle).color);
                                 histogram_reader.declare(graph, renderer.outputs(handle).exposure_histogram);
                                 exposure_reader.declare(graph, renderer.outputs(handle).exposure);
                             });
        }
        const std::vector<float> color = color_reader.halves();
        const std::vector<std::uint32_t> histogram = histogram_reader.values<std::uint32_t>();
        const std::vector<float> exposure = exposure_reader.values<float>();
        const AutomaticExposureDescription& metering = view.automatic_exposure;
        const float minimum_log2 = metering.minimum_ev100 - 3.0F;
        const float maximum_log2 = metering.maximum_ev100 - 3.0F;
        // The histogram: the CPU's bins of the read-back color (the black background below them), give or take a pixel on an edge.
        std::vector<std::uint32_t> expected(RENDERER_EXPOSURE_BINS, 0);
        std::uint32_t black = 0;
        for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
        {
            const float value = luminance({color[pixel * 4], color[pixel * 4 + 1], color[pixel * 4 + 2]});
            black += value == 0.0F ? 1U : 0U;
            const std::int32_t bin = exposure_bin(value, minimum_log2, maximum_log2);
            if (bin >= 0)
            {
                ++expected[static_cast<std::size_t>(bin)];
            }
        }
        std::uint32_t moved = 0;
        for (std::size_t bin = 0; bin < RENDERER_EXPOSURE_BINS; ++bin)
        {
            moved += expected[bin] > histogram[bin] ? expected[bin] - histogram[bin] : histogram[bin] - expected[bin];
        }
        EXPECT_GT(black, EXTENT.width * EXTENT.height / 4) << "the background is black";
        EXPECT_LE(moved, EXTENT.width * EXTENT.height / 100);
        const auto filled = std::ranges::count_if(histogram, [](std::uint32_t count) { return count != 0; });
        const float target = target_ev100(metered_log2_luminance(histogram, minimum_log2, maximum_log2, low, high), metering.compensation,
                                          metering.minimum_ev100, metering.maximum_ev100);
        std::println("{} (fractions {} to {}): {} bins filled, target EV100 {:.4f}, the GPU's {:.4f}", m_physical_device->properties().name, low, high,
                     filled, target, exposure[2]);
        EXPECT_GT(filled, 20);
        EXPECT_NEAR(exposure[2], target, 1.0e-4);
        targets.push_back(exposure[2]);
        renderer.remove_view(handle);
    }
    EXPECT_GT(std::abs(targets[0] - targets[1]), 0.5F);
    EXPECT_TRUE(take_validation_messages().empty());
}

// ------------------------------------------------------------------------------------------------------------------------------ bloom

/// A bilinear tap of an RGBA image (@p stride pixels a row) at @p x, @p y (its texels; centers at + 0.5), within its corner of
/// @p valid texels: clamped half a texel in, as the bloom passes read.
auto
bilinear_tap(const std::vector<float>& rgba,
             std::uint32_t stride,
             Extent valid,
             double x,
             double y,
             std::uint32_t channel) -> double
{
    const double u = std::clamp(x, 0.5, valid.width - 0.5) - 0.5;
    const double v = std::clamp(y, 0.5, valid.height - 0.5) - 0.5;
    const auto x0 = static_cast<std::uint32_t>(u);
    const auto y0 = static_cast<std::uint32_t>(v);
    const std::uint32_t x1 = std::min(x0 + 1, valid.width - 1);
    const std::uint32_t y1 = std::min(y0 + 1, valid.height - 1);
    const double fx = u - x0;
    const double fy = v - y0;
    const auto at = [&](std::uint32_t tx, std::uint32_t ty) { return static_cast<double>(rgba[(std::size_t{ty} * stride + tx) * 4 + channel]); };
    return (at(x0, y0) * (1.0 - fx) + at(x1, y0) * fx) * (1.0 - fy) + (at(x0, y1) * (1.0 - fx) + at(x1, y1) * fx) * fy;
}

/// The dual filter's chain on the CPU (renderer_bloom.comp's operations in double): the finest up level, its texels' valid corner of
/// @p levels levels from a color of @p extent (one channel; the Karis weights of the first downsample at @p exposure).
auto
bloom_reference(const std::vector<float>& color,
                Extent extent,
                std::uint32_t levels,
                float exposure) -> std::vector<float>
{
    const auto valid = [&](std::uint32_t level)
    {
        return Extent{.width = std::max(extent.width >> (level + 1), 1U), .height = std::max(extent.height >> (level + 1), 1U), .depth = 1};
    };
    std::vector<std::vector<float>> down(levels);
    for (std::uint32_t level = 0; level < levels; ++level)
    {
        const std::vector<float>& source = level == 0 ? color : down[level - 1];
        const Extent from = level == 0 ? extent : valid(level - 1);
        const Extent to = valid(level);
        down[level].assign(std::size_t{to.width} * to.height * 4, 0.0F);
        for (std::uint32_t y = 0; y < to.height; ++y)
        {
            for (std::uint32_t x = 0; x < to.width; ++x)
            {
                const double cx = (x + 0.5) * from.width / to.width;
                const double cy = (y + 0.5) * from.height / to.height;
                const std::array<std::array<double, 2>, 5> places{{{cx, cy}, {cx - 1, cy - 1}, {cx + 1, cy - 1}, {cx - 1, cy + 1}, {cx + 1, cy + 1}}};
                std::array<double, 3> sum{};
                double total = 0.0;
                for (std::size_t tap = 0; tap < 5; ++tap)
                {
                    std::array<double, 3> value{};
                    for (std::uint32_t channel = 0; channel < 3; ++channel)
                    {
                        value[channel] = bilinear_tap(source, from.width, from, places[tap][0], places[tap][1], channel);
                    }
                    double weight = tap == 0 ? 4.0 : 1.0;
                    if (level == 0)
                    {
                        weight /= 1.0 + exposure * (0.2126 * value[0] + 0.7152 * value[1] + 0.0722 * value[2]);
                    }
                    for (std::uint32_t channel = 0; channel < 3; ++channel)
                    {
                        sum[channel] += value[channel] * weight;
                    }
                    total += weight;
                }
                for (std::uint32_t channel = 0; channel < 3; ++channel)
                {
                    down[level][(std::size_t{y} * to.width + x) * 4 + channel] = static_cast<float>(sum[channel] / total);
                }
            }
        }
    }
    std::vector<float> up = down[levels - 1];
    for (std::uint32_t step = 0; step + 1 < levels; ++step)
    {
        const std::uint32_t level = levels - 2 - step;
        const Extent from = valid(level + 1);
        const Extent to = valid(level);
        std::vector<float> finer(std::size_t{to.width} * to.height * 4, 0.0F);
        for (std::uint32_t y = 0; y < to.height; ++y)
        {
            for (std::uint32_t x = 0; x < to.width; ++x)
            {
                const double cx = (x + 0.5) * from.width / to.width;
                const double cy = (y + 0.5) * from.height / to.height;
                for (std::uint32_t channel = 0; channel < 3; ++channel)
                {
                    const double neighbors = bilinear_tap(up, from.width, from, cx - 1, cy, channel) + bilinear_tap(up, from.width, from, cx + 1, cy, channel) +
                                             bilinear_tap(up, from.width, from, cx, cy - 1, channel) + bilinear_tap(up, from.width, from, cx, cy + 1, channel);
                    const double diagonals = bilinear_tap(up, from.width, from, cx - 0.5, cy - 0.5, channel) + bilinear_tap(up, from.width, from, cx + 0.5, cy - 0.5, channel) +
                                             bilinear_tap(up, from.width, from, cx - 0.5, cy + 0.5, channel) + bilinear_tap(up, from.width, from, cx + 0.5, cy + 0.5, channel);
                    const std::size_t texel = (std::size_t{y} * to.width + x) * 4 + channel;
                    finer[texel] = static_cast<float>(down[level][texel] + (neighbors + 2.0 * diagonals) / 12.0);
                }
            }
        }
        up = std::move(finer);
    }
    return up;
}

TEST_P(PostGpuTest, BloomKeepsTheEnergyAndSpreadsLikeTheCpuReference)
{
    // Small bright emitters on black: the finest up level is the CPU's dual filter of the read-back color (to the hardware bilinear
    // filter's 8-bit weights). At an exposure so small that Karis' 1 / (1 + exposed luma) weights are all 1, its energy (texels × 4
    // pixels ÷ levels) is the color's: the filter keeps it. At a real exposure the Karis weights discount these isolated highlights
    // (fireflies do not flicker the bloom): less energy, the reference's.
    constexpr Extent EXTENT_BLOOM{.width = 128, .height = 96, .depth = 1};
    constexpr std::uint32_t LEVELS = 5;
    Renderer renderer{*m_device, post_description()};
    const MeshData cube_data = cube_mesh();
    const MeshHandle cube = renderer.scene().add_mesh({.vertices = cube_data.vertices, .indices = cube_data.indices});
    (void)add_emitter(renderer.scene(), cube, -0.5F, 0.2F, 0.06F, {.x = 1.0F, .y = 0.6F, .z = 0.3F}, 40.0F);
    (void)add_emitter(renderer.scene(), cube, 0.6F, -0.3F, 0.12F, {.x = 0.3F, .y = 0.5F, .z = 1.0F}, 8.0F);
    ViewDescription view = post_view(EXTENT_BLOOM);
    view.bloom = {.intensity = 1.0F, .levels = LEVELS};
    view.tonemapper = Tonemapper::NONE;
    const ViewHandle handle = renderer.add_view(view);
    GraphRunner runner{*m_device, EXTENT_BLOOM};
    const Extent half{.width = EXTENT_BLOOM.width / 2, .height = EXTENT_BLOOM.height / 2, .depth = 1};
    ImageReader color_reader{*m_device, EXTENT_BLOOM, 8};
    ImageReader bloom_reader{*m_device, half, 8};
    for (const float exposure : {1.0e-4F, 0.5F})
    {
        view.exposure = exposure;
        renderer.update_view(handle, view);
        for (std::uint32_t frame = 0; frame < 2; ++frame)
        {
            (void)runner.run(renderer,
                             [&](RenderGraph& graph)
                             {
                                 color_reader.declare(graph, renderer.outputs(handle).color);
                                 bloom_reader.declare(graph, renderer.outputs(handle).bloom);
                             });
        }
        const std::vector<float> color = color_reader.halves();
        const std::vector<float> bloom = bloom_reader.halves();
        const std::vector<float> expected = bloom_reference(color, EXTENT_BLOOM, LEVELS, exposure);
        double largest = 0.0;
        double peak = 0.0;
        std::array<double, 3> bloom_energy{};
        std::array<double, 3> reference_energy{};
        std::array<double, 3> color_energy{};
        for (std::size_t texel = 0; texel < std::size_t{half.width} * half.height; ++texel)
        {
            for (std::uint32_t channel = 0; channel < 3; ++channel)
            {
                largest = std::max(largest, std::abs(static_cast<double>(bloom[texel * 4 + channel]) - expected[texel * 4 + channel]));
                peak = std::max(peak, static_cast<double>(expected[texel * 4 + channel]));
                bloom_energy[channel] += bloom[texel * 4 + channel] * 4.0 / LEVELS;
                reference_energy[channel] += expected[texel * 4 + channel] * 4.0 / LEVELS;
            }
        }
        for (std::size_t pixel = 0; pixel < std::size_t{EXTENT_BLOOM.width} * EXTENT_BLOOM.height; ++pixel)
        {
            for (std::uint32_t channel = 0; channel < 3; ++channel)
            {
                color_energy[channel] += color[pixel * 4 + channel];
            }
        }
        std::println("{} (exposure {}): the bloom's finest level within {:.5f} of the CPU's (peak {:.4f}); energy {:.3f} / {:.3f} (red), {:.3f} / {:.3f} "
                     "(blue)",
                     m_physical_device->properties().name, exposure, largest, peak, bloom_energy[0], color_energy[0], bloom_energy[2], color_energy[2]);
        EXPECT_LT(largest, 0.01 * peak + 1.0e-3) << exposure;
        for (std::uint32_t channel = 0; channel < 3; ++channel)
        {
            EXPECT_NEAR(bloom_energy[channel], reference_energy[channel], 0.01 * reference_energy[channel]) << exposure << ", channel " << channel;
            if (exposure < 1.0e-3F)
            {
                EXPECT_NEAR(bloom_energy[channel], color_energy[channel], 0.01 * color_energy[channel]) << "channel " << channel;
            }
            else
            {
                EXPECT_LT(bloom_energy[channel], 0.9 * color_energy[channel]) << "the Karis weights discount isolated highlights";
            }
        }
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

// ------------------------------------------------------------------------------------------------------------------------- grading

TEST_P(PostGpuTest, BloomAtARenderScaleReadsOnlyTheShownCornerAndTheOutputMixesIt)
{
    // Dynamic resolution: at render scale 0.5 without temporal upscaling the shown picture is the color's 64 × 48 corner. The bloom's
    // finest level is the CPU's dual filter of that corner alone (its valid corner 32 × 24; nothing from the texels beyond), and at
    // intensity 1 each output pixel shows the finest level's eight taps (as an upsample) ÷ the levels, times the exposure.
    constexpr Extent EXTENT_BLOOM{.width = 128, .height = 96, .depth = 1};
    constexpr std::uint32_t LEVELS = 4;
    constexpr float EXPOSURE = 0.5F;
    Renderer renderer{*m_device, post_description()};
    const MeshData cube_data = cube_mesh();
    const MeshHandle cube = renderer.scene().add_mesh({.vertices = cube_data.vertices, .indices = cube_data.indices});
    (void)add_emitter(renderer.scene(), cube, -0.5F, 0.2F, 0.1F, {.x = 1.0F, .y = 0.6F, .z = 0.3F}, 12.0F);
    (void)add_emitter(renderer.scene(), cube, 0.6F, -0.3F, 0.16F, {.x = 0.3F, .y = 0.5F, .z = 1.0F}, 4.0F);
    ViewDescription view = post_view(EXTENT_BLOOM);
    view.bloom = {.intensity = 1.0F, .levels = LEVELS};
    view.tonemapper = Tonemapper::NONE;
    view.exposure = EXPOSURE;
    view.render_scale = 0.5F;
    const ViewHandle handle = renderer.add_view(view);
    const Extent shown = render_extent(EXTENT_BLOOM, 0.5F);
    const Extent half{.width = EXTENT_BLOOM.width / 2, .height = EXTENT_BLOOM.height / 2, .depth = 1};
    const Extent valid{.width = shown.width / 2, .height = shown.height / 2, .depth = 1};
    GraphRunner runner{*m_device, EXTENT_BLOOM};
    ImageReader color_reader{*m_device, EXTENT_BLOOM, 8};
    ImageReader bloom_reader{*m_device, half, 8};
    ImageReader output_reader{*m_device, EXTENT_BLOOM, 4};
    for (std::uint32_t frame = 0; frame < 2; ++frame)
    {
        (void)runner.run(renderer,
                         [&](RenderGraph& graph)
                         {
                             color_reader.declare(graph, renderer.outputs(handle).color);
                             bloom_reader.declare(graph, renderer.outputs(handle).bloom);
                             output_reader.declare(graph, renderer.outputs(handle).output);
                         });
    }
    const std::vector<float> color = color_reader.halves();
    const std::vector<float> bloom = bloom_reader.halves();
    const std::vector<std::byte> output = output_reader.bytes();
    // The shown corner alone, and its bloom on the CPU.
    std::vector<float> corner(std::size_t{shown.width} * shown.height * 4, 0.0F);
    for (std::uint32_t y = 0; y < shown.height; ++y)
    {
        std::copy_n(color.begin() + static_cast<std::ptrdiff_t>((std::size_t{y} * EXTENT_BLOOM.width) * 4), std::size_t{shown.width} * 4,
                    corner.begin() + static_cast<std::ptrdiff_t>((std::size_t{y} * shown.width) * 4));
    }
    const std::vector<float> expected = bloom_reference(corner, shown, LEVELS, EXPOSURE);
    double largest = 0.0;
    double peak = 0.0;
    for (std::uint32_t y = 0; y < valid.height; ++y)
    {
        for (std::uint32_t x = 0; x < valid.width; ++x)
        {
            for (std::uint32_t channel = 0; channel < 3; ++channel)
            {
                const double want = expected[(std::size_t{y} * valid.width + x) * 4 + channel];
                largest = std::max(largest, std::abs(bloom[(std::size_t{y} * half.width + x) * 4 + channel] - want));
                peak = std::max(peak, want);
            }
        }
    }
    // The output: the finest level's eight taps within its valid corner, ÷ the levels, × the exposure, clamped, sRGB.
    double worst = 0.0;
    for (std::uint32_t y = 0; y < EXTENT_BLOOM.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT_BLOOM.width; ++x)
        {
            const double cx = (x + 0.5) / EXTENT_BLOOM.width * valid.width;
            const double cy = (y + 0.5) / EXTENT_BLOOM.height * valid.height;
            for (std::uint32_t channel = 0; channel < 3; ++channel)
            {
                const double neighbors = bilinear_tap(bloom, half.width, valid, cx - 1, cy, channel) + bilinear_tap(bloom, half.width, valid, cx + 1, cy, channel) +
                                         bilinear_tap(bloom, half.width, valid, cx, cy - 1, channel) + bilinear_tap(bloom, half.width, valid, cx, cy + 1, channel);
                const double diagonals = bilinear_tap(bloom, half.width, valid, cx - 0.5, cy - 0.5, channel) +
                                         bilinear_tap(bloom, half.width, valid, cx + 0.5, cy - 0.5, channel) +
                                         bilinear_tap(bloom, half.width, valid, cx - 0.5, cy + 0.5, channel) +
                                         bilinear_tap(bloom, half.width, valid, cx + 0.5, cy + 0.5, channel);
                const double light = (neighbors + 2.0 * diagonals) / 12.0 / LEVELS * EXPOSURE;
                const double want = encode_srgb(std::clamp(static_cast<float>(light), 0.0F, 1.0F));
                const double value = std::to_integer<int>(output[(std::size_t{y} * EXTENT_BLOOM.width + x) * 4 + channel]) / 255.0;
                worst = std::max(worst, std::abs(value - want) * 255.0);
            }
        }
    }
    std::println("{}: at render scale 0.5 the bloom's finest level within {:.5f} of the CPU's (peak {:.4f}); the output within {:.3f} steps",
                 m_physical_device->properties().name, largest, peak, worst);
    EXPECT_GT(peak, 0.1);
    EXPECT_LT(largest, 0.01 * peak + 1.0e-3);
    EXPECT_LT(worst, 1.0);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(PostGpuTest, GradingLutsGradeAsTheCpuDoes)
{
    // The emitter grid with an identity LUT shows what it shows without one (to a step); a LUT permuting the channels permutes them
    // (ACES maps channels apart); a curved LUT is the CPU's graded() of the read-back color. With a small staging budget the LUT is
    // uploaded over several frames: until it is whole the view shows the ungraded picture.
    RendererDescription settings = post_description();
    settings.geometry_upload_bytes = 128 * 1024; // the meshes fit; a 32³ LUT (384 KiB) takes four frames
    Renderer renderer{*m_device, settings};
    add_emitter_grid(renderer.scene());
    const std::uint32_t size = settings.scene.grading_lut_size;
    const std::vector<float> identity = identity_grading_lut(size);
    std::vector<float> permuted(identity.size());
    std::vector<float> curved(identity.size());
    for (std::size_t texel = 0; texel < identity.size() / 3; ++texel)
    {
        permuted[texel * 3 + 0] = identity[texel * 3 + 1];
        permuted[texel * 3 + 1] = identity[texel * 3 + 2];
        permuted[texel * 3 + 2] = identity[texel * 3 + 0];
        for (std::size_t channel = 0; channel < 3; ++channel)
        {
            curved[texel * 3 + channel] = std::pow(identity[texel * 3 + channel], channel == 0 ? 0.95F : channel == 1 ? 1.0F : 1.06F);
        }
    }
    ViewDescription view = post_view(EXTENT, {.x = 0.02F, .y = 0.05F, .z = 0.1F});
    view.exposure = 0.8F;
    const ViewHandle handle = renderer.add_view(view);
    GraphRunner runner{*m_device, EXTENT};
    ImageReader color_reader{*m_device, EXTENT, 8};
    ImageReader output_reader{*m_device, EXTENT, 4};
    const auto frame = [&]
    {
        (void)runner.run(renderer,
                         [&](RenderGraph& graph)
                         {
                             color_reader.declare(graph, renderer.outputs(handle).color);
                             output_reader.declare(graph, renderer.outputs(handle).output);
                         });
        return std::pair{color_reader.halves(), output_reader.bytes()};
    };
    // Settled without a LUT (the meshes uploaded).
    for (std::uint32_t index = 0; index < 4; ++index)
    {
        (void)frame();
    }
    const auto [plain_color, plain] = frame();
    const auto compare = [&](const std::vector<std::byte>& output,
                             const std::function<std::array<int, 3>(std::size_t pixel)>& expected) -> std::uint32_t
    {
        std::uint32_t beyond = 0;
        for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
        {
            const std::array<int, 3> want = expected(pixel);
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                beyond += std::abs(std::to_integer<int>(output[pixel * 4 + channel]) - want[channel]) > 1 ? 1U : 0U;
            }
        }
        return beyond;
    };
    const auto plain_pixel = [&](std::size_t pixel)
    {
        return std::array<int, 3>{std::to_integer<int>(plain[pixel * 4]), std::to_integer<int>(plain[pixel * 4 + 1]), std::to_integer<int>(plain[pixel * 4 + 2])};
    };
    // The identity, uploaded in pieces: the ungraded picture until whole, then the same picture.
    const GradingLutHandle identity_lut = renderer.scene().add_grading_lut(identity);
    view.grading = identity_lut;
    renderer.update_view(handle, view);
    std::uint32_t frames_to_ready = 0;
    while (!renderer.scene().grading_lut_ready(identity_lut))
    {
        const auto [color, output] = frame();
        EXPECT_EQ(compare(output, plain_pixel), 0U) << "before the LUT is whole";
        ++frames_to_ready;
        ASSERT_LT(frames_to_ready, 16U);
    }
    std::println("{}: the 32³ LUT was uploaded in {} frames", m_physical_device->properties().name, frames_to_ready);
    EXPECT_GE(frames_to_ready, 3U);
    const auto [identity_color, identity_output] = frame();
    EXPECT_EQ(compare(identity_output, plain_pixel), 0U) << "identity";
    // Permuted channels.
    const GradingLutHandle permuted_lut = renderer.scene().add_grading_lut(permuted);
    view.grading = permuted_lut;
    renderer.update_view(handle, view);
    while (!renderer.scene().grading_lut_ready(permuted_lut))
    {
        (void)frame();
    }
    const auto [permuted_color, permuted_output] = frame();
    EXPECT_EQ(compare(permuted_output, [&](std::size_t pixel) { const std::array<int, 3> rgb = plain_pixel(pixel); return std::array<int, 3>{rgb[1], rgb[2], rgb[0]}; }), 0U)
        << "permuted";
    // A curve: the CPU's graded() of the read-back color.
    renderer.scene().remove_grading_lut(identity_lut);
    const GradingLutHandle curved_lut = renderer.scene().add_grading_lut(curved);
    view.grading = curved_lut;
    renderer.update_view(handle, view);
    while (!renderer.scene().grading_lut_ready(curved_lut))
    {
        (void)frame();
    }
    const auto [curved_color, curved_output] = frame();
    EXPECT_EQ(compare(curved_output,
                      [&](std::size_t pixel)
                      {
                          const LinearColor exposed{curved_color[pixel * 4] * view.exposure, curved_color[pixel * 4 + 1] * view.exposure,
                                                    curved_color[pixel * 4 + 2] * view.exposure};
                          const LinearColor shown = encode_output(OutputEncoding::SRGB, Tonemapper::ACES_FITTED, graded(curved, size, exposed), 203.0F, 1000.0F);
                          return std::array<int, 3>{static_cast<int>(std::lround(shown[0] * 255.0F)), static_cast<int>(std::lround(shown[1] * 255.0F)),
                                                    static_cast<int>(std::lround(shown[2] * 255.0F))};
                      }),
              0U)
        << "curved";
    EXPECT_TRUE(take_validation_messages().empty());
}

// ---------------------------------------------------------------------------------------------------------------------------- lens

TEST_P(PostGpuTest, LensEffectsFollowTheirDefinitions)
{
    // A uniform wall: vignetting multiplies each pixel by vignette_factor(); grain by 1 + grain × (grain_noise() − 0.5), a new pattern
    // each frame; chromatic aberration reads red farther out and blue nearer in, as the CPU's taps of the read-back color say (to the
    // hardware bilinear filter's weights).
    Renderer renderer{*m_device, post_description()};
    const MeshData cube_data = cube_mesh();
    const MeshHandle cube = renderer.scene().add_mesh({.vertices = cube_data.vertices, .indices = cube_data.indices});
    (void)add_emitter(renderer.scene(), cube, 0.0F, 0.0F, 8.0F, {.x = 0.6F, .y = 0.5F, .z = 0.4F}, 1.0F);
    ViewDescription view = post_view();
    view.tonemapper = Tonemapper::NONE;
    const ViewHandle handle = renderer.add_view(view);
    GraphRunner runner{*m_device, EXTENT};
    ImageReader color_reader{*m_device, EXTENT, 8};
    ImageReader output_reader{*m_device, EXTENT, 4};
    const auto frame = [&]
    {
        const std::uint64_t ran = runner.run(renderer,
                                             [&](RenderGraph& graph)
                                             {
                                                 color_reader.declare(graph, renderer.outputs(handle).color);
                                                 output_reader.declare(graph, renderer.outputs(handle).output);
                                             });
        return std::tuple{color_reader.halves(), output_reader.bytes(), static_cast<std::uint32_t>(ran)};
    };
    const auto check = [&](std::string_view what,
                           const std::vector<std::byte>& output,
                           const std::function<LinearColor(std::uint32_t x, std::uint32_t y)>& expected)
    {
        std::uint32_t beyond = 0;
        for (std::uint32_t y = 0; y < EXTENT.height; ++y)
        {
            for (std::uint32_t x = 0; x < EXTENT.width; ++x)
            {
                const LinearColor want = expected(x, y);
                const std::size_t pixel = std::size_t{y} * EXTENT.width + x;
                for (std::size_t channel = 0; channel < 3; ++channel)
                {
                    const double shown = std::to_integer<int>(output[pixel * 4 + channel]) / 255.0;
                    beyond += std::abs(shown - encode_srgb(std::clamp(want[channel], 0.0F, 1.0F))) * 255.0 > 1.0 ? 1U : 0U;
                }
            }
        }
        EXPECT_EQ(beyond, 0U) << what;
    };
    view.lens = {.vignette = 0.5F};
    renderer.update_view(handle, view);
    (void)frame();
    {
        const auto [color, output, ran] = frame();
        check("vignette", output,
              [&](std::uint32_t x, std::uint32_t y)
              {
                  const std::size_t pixel = std::size_t{y} * EXTENT.width + x;
                  const float factor = vignette_factor(x, y, EXTENT.width, EXTENT.height, 0.5F);
                  return LinearColor{color[pixel * 4] * factor, color[pixel * 4 + 1] * factor, color[pixel * 4 + 2] * factor};
              });
    }
    view.lens = {.grain = 0.3F};
    renderer.update_view(handle, view);
    std::vector<std::byte> last_output{};
    for (std::uint32_t index = 0; index < 2; ++index)
    {
        const auto [color, output, ran] = frame();
        check("grain", output,
              [&, frame_number = ran](std::uint32_t x, std::uint32_t y)
              {
                  const std::size_t pixel = std::size_t{y} * EXTENT.width + x;
                  const float factor = 1.0F + 0.3F * (grain_noise(x, y, frame_number) - 0.5F);
                  return LinearColor{color[pixel * 4] * factor, color[pixel * 4 + 1] * factor, color[pixel * 4 + 2] * factor};
              });
        EXPECT_NE(output, last_output) << "a new pattern each frame";
        last_output = output;
    }
    // Chromatic aberration on bars (edges to shift).
    Renderer bars_renderer{*m_device, post_description()};
    const MeshHandle bar_cube = bars_renderer.scene().add_mesh({.vertices = cube_data.vertices, .indices = cube_data.indices});
    for (std::uint32_t bar = 0; bar < 6; ++bar)
    {
        (void)bars_renderer.scene().add_instance(
            {.mesh = bar_cube,
             .material = bars_renderer.scene().add_material({.base_color = {.x = 0.0F, .y = 0.0F, .z = 0.0F, .w = 1.0F}, .emissive = {.x = 0.8F, .y = 0.8F, .z = 0.8F}, .roughness = 1.0F}),
             .transform = {.translation = {.x = -1.5F + 0.6F * static_cast<float>(bar)}, .scale = {.x = 0.12F, .y = 3.0F, .z = 0.01F}}});
    }
    ViewDescription bars_view = post_view();
    bars_view.tonemapper = Tonemapper::NONE;
    bars_view.lens = {.chromatic_aberration = 3.0F};
    const ViewHandle bars = bars_renderer.add_view(bars_view);
    GraphRunner bars_runner{*m_device, EXTENT};
    for (const float scale : {1.0F, 0.5F})
    {
        // At a render scale the color's corner is upsampled: the shift (output pixels) is read in the color's texels.
        bars_view.render_scale = scale;
        bars_renderer.update_view(bars, bars_view);
        const Extent shown = render_extent(EXTENT, scale);
        for (std::uint32_t index = 0; index < 2; ++index)
        {
            (void)bars_runner.run(bars_renderer,
                                  [&](RenderGraph& graph)
                                  {
                                      color_reader.declare(graph, bars_renderer.outputs(bars).color);
                                      output_reader.declare(graph, bars_renderer.outputs(bars).output);
                                  });
        }
        const std::vector<float> color = color_reader.halves();
        const std::vector<std::byte> output = output_reader.bytes();
        std::uint32_t beyond = 0;
        std::uint32_t fringes = 0;
        const double corner = std::hypot(EXTENT.width * 0.5, EXTENT.height * 0.5);
        const double to_color_x = static_cast<double>(shown.width) / EXTENT.width;
        const double to_color_y = static_cast<double>(shown.height) / EXTENT.height;
        for (std::uint32_t y = 0; y < EXTENT.height; ++y)
        {
            for (std::uint32_t x = 0; x < EXTENT.width; ++x)
            {
                const double px = (x + 0.5) * to_color_x;
                const double py = (y + 0.5) * to_color_y;
                const double sx = (x + 0.5 - EXTENT.width * 0.5) / corner * 3.0 * to_color_x;
                const double sy = (y + 0.5 - EXTENT.height * 0.5) / corner * 3.0 * to_color_y;
                const std::array<double, 3> want{bilinear_tap(color, EXTENT.width, shown, px + sx, py + sy, 0),
                                                 bilinear_tap(color, EXTENT.width, shown, px, py, 1),
                                                 bilinear_tap(color, EXTENT.width, shown, px - sx, py - sy, 2)};
                const std::size_t pixel = std::size_t{y} * EXTENT.width + x;
                for (std::size_t channel = 0; channel < 3; ++channel)
                {
                    const double value = std::to_integer<int>(output[pixel * 4 + channel]) / 255.0;
                    beyond += std::abs(value - encode_srgb(std::clamp(static_cast<float>(want[channel]), 0.0F, 1.0F))) * 255.0 > 2.0 ? 1U : 0U;
                }
                fringes += std::abs(std::to_integer<int>(output[pixel * 4]) - std::to_integer<int>(output[pixel * 4 + 2])) > 32 ? 1U : 0U;
            }
        }
        std::println("{} (render scale {}): {} pixels show a colored fringe", m_physical_device->properties().name, scale, fringes);
        EXPECT_EQ(beyond, 0U) << "chromatic aberration at render scale " << scale;
        EXPECT_GT(fringes, 100U) << scale;
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

// ------------------------------------------------------------------------------------------------------------------------- refusals

TEST_P(PostGpuTest, PostProcessingValuesOutsideTheirRangesAreRefused)
{
    Renderer renderer{*m_device, post_description()};
    const ViewDescription good = post_view();
    const auto refused = [&](const std::function<void(ViewDescription&)>& change)
    {
        ViewDescription view = good;
        change(view);
        EXPECT_THROW((void)renderer.add_view(view), InvalidUsageError);
    };
    refused([](ViewDescription& view) { view.bloom.intensity = 1.5F; });
    refused([](ViewDescription& view) { view.bloom.levels = 0; });
    refused([](ViewDescription& view) { view.bloom.levels = RENDERER_MAXIMUM_BLOOM_LEVELS + 1; });
    refused([](ViewDescription& view) { view.lens.vignette = 1.0F; });
    refused([](ViewDescription& view) { view.lens.grain = -0.1F; });
    refused([](ViewDescription& view) { view.display.peak_luminance = 100.0F; });
    refused([](ViewDescription& view) { view.automatic_exposure.low_fraction = 0.95F; });
    refused([](ViewDescription& view) { view.automatic_exposure.minimum_ev100 = 20.0F; });
    refused(
        [&renderer](ViewDescription& view)
        {
            view.grading = renderer.scene().add_grading_lut(identity_grading_lut(renderer.scene().description().grading_lut_size));
            renderer.scene().remove_grading_lut(view.grading);
        });
    EXPECT_THROW(renderer.set_frame_time(-1.0F), InvalidUsageError);
    EXPECT_THROW((void)renderer.scene().add_grading_lut(std::vector<float>(12, 0.0F)), InvalidUsageError);
    // A LUT removed while a view names it: refused when the frame is declared.
    ViewDescription graded_view = good;
    const GradingLutHandle lut = renderer.scene().add_grading_lut(identity_grading_lut(renderer.scene().description().grading_lut_size));
    graded_view.grading = lut;
    (void)renderer.add_view(graded_view);
    renderer.scene().remove_grading_lut(lut);
    RenderGraph graph{*m_device, {.frames_in_flight = 2, .reference_extent = EXTENT, .debug_name = "refusal graph"}};
    graph.begin_frame(1);
    EXPECT_THROW(renderer.declare(graph), InvalidUsageError);
    EXPECT_TRUE(take_validation_messages().empty());
}

// ------------------------------------------------------------------------------------------------------------- a picture, the cost

/// The test scene lit by its sun, seen as the reference pictures see it, with every post effect: automatic exposure, bloom, a warm
/// grading LUT, vignetting, AgX.
auto
post_processed_view(Extent extent,
                    GradingLutHandle lut) -> ViewDescription
{
    ViewDescription view{.camera = test_camera({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, static_cast<float>(extent.width) / static_cast<float>(extent.height)),
                         .extent = extent,
                         .culling = CullingMode::FRUSTUM_AND_OCCLUSION,
                         .ambient_occlusion = AmbientOcclusionMethod::SCREEN_SPACE,
                         .anti_aliasing = AntiAliasingMethod::TEMPORAL,
                         .debug_name = "post processed view"};
    view.exposure_mode = ExposureMode::AUTOMATIC;
    view.automatic_exposure = {.compensation = 0.5F};
    view.tonemapper = Tonemapper::AGX;
    view.bloom = {.intensity = 0.06F};
    view.lens = {.vignette = 0.3F};
    view.grading = lut;
    return view;
}

/// A warm grading LUT: red raised, blue lowered by a few percent (in the log encoding: a fraction of a stop).
auto
warm_lut(std::uint32_t size) -> std::vector<float>
{
    std::vector<float> lut = identity_grading_lut(size);
    for (std::size_t texel = 0; texel < lut.size() / 3; ++texel)
    {
        lut[texel * 3 + 0] += 0.1F / 23.0F;
        lut[texel * 3 + 2] -= 0.15F / 23.0F;
    }
    return lut;
}

TEST_P(PostGpuTest, PostProcessedPictureAgainstItsReference)
{
    constexpr Extent PICTURE{.width = 192, .height = 128, .depth = 1};
    Renderer renderer{*m_device, post_description()};
    TestScene world{};
    world.build(renderer.scene());
    const GradingLutHandle lut = renderer.scene().add_grading_lut(warm_lut(renderer.scene().description().grading_lut_size));
    const ViewHandle view = renderer.add_view(post_processed_view(PICTURE, lut));
    GraphRunner runner{*m_device, PICTURE};
    ImageReader reader{*m_device, PICTURE, 4};
    for (std::uint32_t frame = 0; frame < 24; ++frame)
    {
        (void)runner.run(renderer, [&](RenderGraph& graph) { reader.declare(graph, renderer.outputs(view).output); });
    }
    const RgbaImage picture{.extent = PICTURE, .rgba = reader.bytes()};
    if (const char* const pictures = std::getenv("GFX_TEST_PICTURE_DIRECTORY"); pictures != nullptr)
    {
        render_graph_examples::write_file(std::filesystem::path{pictures} / std::format("renderer_post_processed_device{}.png", GetParam()),
                                          render_graph_examples::encode_png(picture));
    }
    const std::filesystem::path reference_path = std::filesystem::path{GFX_RENDERER_TEST_REFERENCES} / "post_processed.png";
    ASSERT_TRUE(std::filesystem::exists(reference_path)) << "no reference picture " << reference_path;
    const RgbaImage reference = render_graph_examples::decode_png(render_graph_examples::read_file(reference_path));
    const render_graph_examples::ImageComparison comparison = render_graph_examples::compare_images(picture, reference);
    std::println("post_processed: against the reference, CIEDE2000 mean {:.3f}, 99th percentile {:.3f}, largest {:.2f}; SSIM {:.4f}",
                 comparison.mean_delta_e, comparison.p99_delta_e, comparison.maximum_delta_e, comparison.mean_ssim);
    constexpr render_graph_examples::ImageTolerance TOLERANCE{.p99_delta_e = 1.5, .mean_ssim = 0.99};
    EXPECT_TRUE(render_graph_examples::within(comparison, TOLERANCE))
        << "CIEDE2000 mean " << comparison.mean_delta_e << ", 99th percentile " << comparison.p99_delta_e << ", SSIM " << comparison.mean_ssim;
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(PostGpuTest, ThePostPassesAreMeasured)
{
    // The test scene at 1920 × 1080 with every post effect: the GPU time of each post pass.
    constexpr Extent MEASURED{.width = 1920, .height = 1080, .depth = 1};
    Renderer renderer{*m_device, post_description()};
    TestScene world{};
    world.build(renderer.scene());
    const GradingLutHandle lut = renderer.scene().add_grading_lut(warm_lut(renderer.scene().description().grading_lut_size));
    ViewDescription description = post_processed_view(MEASURED, lut);
    description.lens = {.vignette = 0.3F, .chromatic_aberration = 2.0F, .grain = 0.05F};
    const ViewHandle view = renderer.add_view(description);
    GraphRunner runner{*m_device, MEASURED};
    ImageReader reader{*m_device, MEASURED, 4};
    std::map<std::string, double> totals{};
    std::uint32_t timed = 0;
    for (std::uint32_t frame = 0; frame < 32; ++frame)
    {
        // The output read back (else nothing reads it: the graph culls the output and bloom passes).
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
    double post = 0.0;
    std::println("{}: GPU time of the post passes", m_physical_device->properties().name);
    for (const auto& [name, milliseconds] : totals)
    {
        if (name.find("exposure") != std::string::npos || name.find("bloom") != std::string::npos || name.ends_with(": output"))
        {
            std::println("  {:<52} {:8.3f} ms", name, milliseconds / timed);
            post += milliseconds / timed;
        }
    }
    std::println("  {:<52} {:8.3f} ms", "every post pass", post);
    EXPECT_TRUE(take_validation_messages().empty());
}

} // namespace
