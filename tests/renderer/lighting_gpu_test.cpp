// The renderer's materials and lights on every GPU of the machine, with the validation layers and synchronization validation: the
// DFG table against the CPU's integration; the lights' clusters against the CPU (every light reaching a pixel is in its cluster's
// list; each list is the CPU's within a rounding margin, in slot order); the shading of every pixel against gfx.renderer:shading
// evaluated on the CPU from the G-buffer read back; a white furnace; area lights against point lights of the same power far away;
// the tiles' classification against the visibility buffer; masked and double-sided materials; the material pictures.
#include <gtest/gtest.h>

#include "renderer_test_support.hpp"

import render_graph_examples.image;

namespace
{

using namespace gfx::tests::renderer_gpu;
using render_graph_examples::RgbaImage;
namespace shading = gfx::renderer::shading;

constexpr std::uint32_t CLUSTER_COUNT = RENDERER_CLUSTER_COLUMNS * RENDERER_CLUSTER_ROWS * RENDERER_CLUSTER_SLICES;

auto
half_to_float(std::uint16_t bits) -> float
{
    std::float16_t value{};
    std::memcpy(&value, &bits, sizeof(bits));
    return static_cast<float>(value);
}

/// A view's images and lists of one frame, read back (the frame waited for).
struct LitReadback
{
    Extent extent{};
    std::vector<float> color{};               // RGBA, linear radiance (or the debug view)
    std::vector<float> depth{};               // reversed depth
    std::vector<float> normal{};              // RGBA: shading normal, perceptual roughness
    std::vector<std::uint8_t> base_color{};   // RGBA8: base color, metallic
    std::vector<float> emissive{};            // RGBA: emission, occlusion
    std::vector<float> specular{};            // RGBA: dielectric F0, F90
    std::vector<std::uint32_t> visibility{};  // two words per pixel
    std::vector<std::uint32_t> clusters{};    // (CLUSTER_COUNT + 1) lists of RENDERER_CLUSTER_WORDS
    std::vector<std::uint32_t> tiles{};       // header, then the tile lists
    std::vector<float> dfg{};                 // RGBA per entry, RENDERER_DFG_SIZE²
    std::vector<std::byte> output{};          // RGBA8, display-referred

    [[nodiscard]] auto pixel(std::uint32_t x,
                             std::uint32_t y) const noexcept -> std::size_t
    {
        return std::size_t{y} * extent.width + x;
    }

    /// The table of DFG values (red, green) as the shading looked them up.
    [[nodiscard]] auto dfg_table() const -> std::vector<std::pair<double, double>>
    {
        std::vector<std::pair<double, double>> table(std::size_t{RENDERER_DFG_SIZE} * RENDERER_DFG_SIZE);
        for (std::size_t entry = 0; entry < table.size(); ++entry)
        {
            table[entry] = {dfg[entry * 4], dfg[entry * 4 + 1]};
        }
        return table;
    }
};

/// Read-back buffers of one view and the pass copying into them (one set: the tests wait for every frame).
class LitReader
{
public:
    LitReader(Device& device,
              Extent extent)
        : m_extent{extent}
    {
        const auto buffer = [&device](std::uint64_t size, std::string_view name)
        {
            return device.create_buffer(
                {.size = size, .usage = BufferUsage::TRANSFER_DESTINATION, .location = MemoryLocation::HOST_READBACK, .bindless = false, .debug_name = name});
        };
        const std::uint64_t pixels = std::uint64_t{extent.width} * extent.height;
        const std::uint64_t tiles = std::uint64_t{(extent.width + RENDERER_IMAGE_WORKGROUP - 1) / RENDERER_IMAGE_WORKGROUP} *
                                    ((extent.height + RENDERER_IMAGE_WORKGROUP - 1) / RENDERER_IMAGE_WORKGROUP);
        m_color = buffer(pixels * 8, "test: color");
        m_depth = buffer(pixels * 4, "test: depth");
        m_normal = buffer(pixels * 8, "test: normal");
        m_base_color = buffer(pixels * 4, "test: base color");
        m_emissive = buffer(pixels * 8, "test: emissive");
        m_specular = buffer(pixels * 8, "test: specular");
        m_visibility = buffer(pixels * 8, "test: visibility");
        m_output = buffer(pixels * 4, "test: output");
        m_clusters = buffer(std::uint64_t{CLUSTER_COUNT + 1} * RENDERER_CLUSTER_WORDS * 4, "test: clusters");
        m_tiles = buffer((RENDERER_TILE_HEADER_WORDS + RENDERER_SHADING_MODELS * tiles) * 4, "test: tiles");
        m_dfg = buffer(std::uint64_t{RENDERER_DFG_SIZE} * RENDERER_DFG_SIZE * 8, "test: DFG table");
    }

    /// Declares the copies of @p outputs into the read-back buffers.
    void declare(RenderGraph& graph,
                 const ViewOutputs& outputs)
    {
        const auto import = [&graph](Buffer& buffer)
        {
            ImportedBuffer imported = ImportedBuffer::of(buffer);
            imported.initial_state = ResourceState::UNDEFINED;
            imported.final_state = ResourceState::HOST_READ;
            return graph.import_buffer(imported);
        };
        struct Copy
        {
            GraphTexture source{};
            GraphBuffer destination{};
            ImageAspect aspects{ImageAspect::COLOR};
            Extent extent{};
        };
        struct Read
        {
            std::array<Copy, 9> images{};
            GraphBuffer clusters{};
            GraphBuffer clusters_copy{};
            GraphBuffer tiles{};
            GraphBuffer tiles_copy{};
            std::uint64_t clusters_size{0};
            std::uint64_t tiles_size{0};
        };
        graph.add_transfer_pass<Read>(
            "test: read the lighting back",
            [&](PassBuilder& pass, Read& data)
            {
                const Extent dfg_extent{.width = RENDERER_DFG_SIZE, .height = RENDERER_DFG_SIZE, .depth = 1};
                const std::array<std::tuple<GraphTexture, Buffer*, ImageAspect, Extent>, 9> images{
                    std::tuple{outputs.color, m_color.get(), ImageAspect::COLOR, m_extent},
                    std::tuple{outputs.depth, m_depth.get(), ImageAspect::DEPTH, m_extent},
                    std::tuple{outputs.normal, m_normal.get(), ImageAspect::COLOR, m_extent},
                    std::tuple{outputs.base_color, m_base_color.get(), ImageAspect::COLOR, m_extent},
                    std::tuple{outputs.emissive, m_emissive.get(), ImageAspect::COLOR, m_extent},
                    std::tuple{outputs.specular, m_specular.get(), ImageAspect::COLOR, m_extent},
                    std::tuple{outputs.visibility, m_visibility.get(), ImageAspect::COLOR, m_extent},
                    std::tuple{outputs.output, m_output.get(), ImageAspect::COLOR, m_extent},
                    std::tuple{outputs.dfg, m_dfg.get(), ImageAspect::COLOR, dfg_extent}};
                for (std::size_t index = 0; index < images.size(); ++index)
                {
                    const auto& [texture, destination, aspects, extent] = images[index];
                    pass.read(texture, ResourceState::TRANSFER_SOURCE);
                    data.images[index] = {.source = texture,
                                          .destination = pass.write(import(*destination), ResourceState::TRANSFER_DESTINATION),
                                          .aspects = aspects,
                                          .extent = extent};
                }
                data.clusters = outputs.clusters;
                data.tiles = outputs.tiles;
                pass.read(outputs.clusters, ResourceState::TRANSFER_SOURCE);
                pass.read(outputs.tiles, ResourceState::TRANSFER_SOURCE);
                data.clusters_copy = pass.write(import(*m_clusters), ResourceState::TRANSFER_DESTINATION);
                data.tiles_copy = pass.write(import(*m_tiles), ResourceState::TRANSFER_DESTINATION);
                data.clusters_size = m_clusters->size();
                data.tiles_size = m_tiles->size();
            },
            [](const Read& data, PassContext& context, TransferRecorder& recorder)
            {
                for (const Copy& copy : data.images)
                {
                    const std::array region{BufferImageCopyRegion{.image_subresource = {.aspects = copy.aspects}, .image_extent = copy.extent}};
                    recorder.copy_image_to_buffer(context.image(copy.source), ImageLayout::TRANSFER_SOURCE, context.buffer(copy.destination), region);
                }
                const std::array clusters{BufferCopyRegion{.size = data.clusters_size}};
                recorder.copy_buffer(context.buffer(data.clusters), context.buffer(data.clusters_copy), clusters);
                const std::array tiles{BufferCopyRegion{.size = data.tiles_size}};
                recorder.copy_buffer(context.buffer(data.tiles), context.buffer(data.tiles_copy), tiles);
            });
    }

    /// What the last frame's copies read (after its GPU work finished).
    [[nodiscard]] auto read() const -> LitReadback
    {
        LitReadback readback{.extent = m_extent};
        const std::size_t pixels = std::size_t{m_extent.width} * m_extent.height;
        const auto bytes = [](Buffer& buffer) -> std::span<const std::byte>
        {
            buffer.invalidate_mapped_range();
            return buffer.mapped_memory();
        };
        const auto halves = [&bytes](Buffer& buffer, std::size_t count)
        {
            const std::span<const std::byte> source = bytes(buffer);
            std::vector<float> values(count);
            for (std::size_t index = 0; index < count; ++index)
            {
                std::uint16_t bits = 0;
                std::memcpy(&bits, source.data() + index * 2, 2);
                values[index] = half_to_float(bits);
            }
            return values;
        };
        const auto copy = [&bytes](Buffer& buffer, auto& destination, std::size_t count)
        {
            destination.resize(count);
            std::memcpy(destination.data(), bytes(buffer).data(), count * sizeof(destination[0]));
        };
        readback.color = halves(*m_color, pixels * 4);
        copy(*m_depth, readback.depth, pixels);
        readback.normal = halves(*m_normal, pixels * 4);
        copy(*m_base_color, readback.base_color, pixels * 4);
        readback.emissive = halves(*m_emissive, pixels * 4);
        readback.specular = halves(*m_specular, pixels * 4);
        copy(*m_visibility, readback.visibility, pixels * 2);
        copy(*m_output, readback.output, pixels * 4);
        copy(*m_clusters, readback.clusters, m_clusters->size() / 4);
        copy(*m_tiles, readback.tiles, m_tiles->size() / 4);
        readback.dfg = halves(*m_dfg, std::size_t{RENDERER_DFG_SIZE} * RENDERER_DFG_SIZE * 4);
        return readback;
    }

private:
    Extent m_extent{};
    std::unique_ptr<Buffer> m_color{};
    std::unique_ptr<Buffer> m_depth{};
    std::unique_ptr<Buffer> m_normal{};
    std::unique_ptr<Buffer> m_base_color{};
    std::unique_ptr<Buffer> m_emissive{};
    std::unique_ptr<Buffer> m_specular{};
    std::unique_ptr<Buffer> m_visibility{};
    std::unique_ptr<Buffer> m_output{};
    std::unique_ptr<Buffer> m_clusters{};
    std::unique_ptr<Buffer> m_tiles{};
    std::unique_ptr<Buffer> m_dfg{};
};

/// Runs frames of one renderer and one view, reading the last one back.
class LitRunner
{
public:
    LitRunner(Device& device,
              Extent extent)
        : m_graph{device, {.frames_in_flight = 2, .reference_extent = extent, .debug_name = "lighting test graph"}}
        , m_reader{device, extent}
    {
    }

    ~LitRunner()
    {
        m_graph.wait_idle();
    }

    LitRunner(const LitRunner&) = delete;
    auto operator=(const LitRunner&) -> LitRunner& = delete;

    /// Runs @p frames frames of @p renderer, waits for the last, returns its read-back.
    auto run(Renderer& renderer,
             ViewHandle view,
             std::uint32_t frames = 3) -> LitReadback
    {
        for (std::uint32_t frame = 0; frame < frames; ++frame)
        {
            ++m_frame;
            m_graph.begin_frame(m_frame);
            renderer.declare(m_graph);
            m_reader.declare(m_graph, renderer.outputs(view));
            m_graph.execute();
            m_graph.wait_idle();
        }
        return m_reader.read();
    }

    [[nodiscard]] auto frame() const noexcept -> std::uint64_t
    {
        return m_frame;
    }

private:
    RenderGraph m_graph;
    LitReader m_reader;
    std::uint64_t m_frame{0};
};

// ------------------------------------------------------------------------------------------------------------ helpers

using shading::Double3;

auto
to_double3(const std::array<float, 3>& value) -> Double3
{
    return {.x = value[0], .y = value[1], .z = value[2]};
}

auto
operator-(Double3 a,
          Double3 b) -> Double3
{
    return {.x = a.x - b.x, .y = a.y - b.y, .z = a.z - b.z};
}

auto
operator+(Double3 a,
          Double3 b) -> Double3
{
    return {.x = a.x + b.x, .y = a.y + b.y, .z = a.z + b.z};
}

auto
operator*(Double3 a,
          double b) -> Double3
{
    return {.x = a.x * b, .y = a.y * b, .z = a.z * b};
}

auto
length(Double3 a) -> double
{
    return std::sqrt(shading::dot(a, a));
}

/// A view's matrices and cluster parameters in double precision (from the constants the GPU read).
struct ViewGeometry
{
    std::array<double, 16> inverse_view_projection{};
    Double3 camera{};
    Double3 forward{};
    double cluster_near{0.0};
    double cluster_scale{0.0};
    std::uint32_t width{0};
    std::uint32_t height{0};

    explicit ViewGeometry(const GpuView& view)
        : camera{to_double3(view.camera_position)}
        , forward{to_double3(view.camera_forward)}
        , cluster_near{view.cluster_near}
        , cluster_scale{view.cluster_scale}
        , width{view.width}
        , height{view.height}
    {
        std::ranges::copy(view.inverse_view_projection, inverse_view_projection.begin());
    }

    /// The point at normalized device coordinates (x, y, depth).
    [[nodiscard]] auto unproject(double x,
                                 double y,
                                 double depth) const -> Double3
    {
        const std::array<double, 16>& m = inverse_view_projection;
        const double w = m[3] * x + m[7] * y + m[11] * depth + m[15];
        return {.x = (m[0] * x + m[4] * y + m[8] * depth + m[12]) / w,
                .y = (m[1] * x + m[5] * y + m[9] * depth + m[13]) / w,
                .z = (m[2] * x + m[6] * y + m[10] * depth + m[14]) / w};
    }

    /// The point drawn at pixel (x, y) with reversed depth @p depth.
    [[nodiscard]] auto pixel_point(std::uint32_t x,
                                   std::uint32_t y,
                                   double depth) const -> Double3
    {
        return unproject((x + 0.5) / width * 2.0 - 1.0, (y + 0.5) / height * 2.0 - 1.0, depth);
    }

    /// The (unclamped) logarithmic slice coordinate of view depth @p depth.
    [[nodiscard]] auto slice_coordinate(double depth) const -> double
    {
        return std::log(std::max(depth, cluster_near) / cluster_near) * cluster_scale;
    }

    /// The cluster of pixel (x, y) whose point has view depth @p depth.
    [[nodiscard]] auto cluster(std::uint32_t x,
                               std::uint32_t y,
                               double depth) const -> std::uint32_t
    {
        const std::uint32_t column = std::min(x * RENDERER_CLUSTER_COLUMNS / width, RENDERER_CLUSTER_COLUMNS - 1);
        const std::uint32_t row = std::min(y * RENDERER_CLUSTER_ROWS / height, RENDERER_CLUSTER_ROWS - 1);
        const auto slice = std::min(static_cast<std::uint32_t>(std::max(slice_coordinate(depth), 0.0)), RENDERER_CLUSTER_SLICES - 1);
        return (slice * RENDERER_CLUSTER_ROWS + row) * RENDERER_CLUSTER_COLUMNS + column;
    }

    /// The box of cluster @p cluster (the light culling's construction, in double precision).
    [[nodiscard]] auto cluster_box(std::uint32_t cluster) const -> std::pair<Double3, Double3>
    {
        const std::uint32_t column = cluster % RENDERER_CLUSTER_COLUMNS;
        const std::uint32_t row = (cluster / RENDERER_CLUSTER_COLUMNS) % RENDERER_CLUSTER_ROWS;
        const std::uint32_t slice = cluster / (RENDERER_CLUSTER_COLUMNS * RENDERER_CLUSTER_ROWS);
        const double depth_low = cluster_near * std::exp(slice / cluster_scale);
        const double depth_high = slice + 1 == RENDERER_CLUSTER_SLICES ? 1.0e30 : cluster_near * std::exp((slice + 1) / cluster_scale);
        constexpr double LARGE = std::numeric_limits<double>::max();
        Double3 minimum{.x = LARGE, .y = LARGE, .z = LARGE};
        Double3 maximum{.x = -LARGE, .y = -LARGE, .z = -LARGE};
        for (std::uint32_t corner = 0; corner < 4; ++corner)
        {
            const double x = static_cast<double>(column + (corner & 1U)) / RENDERER_CLUSTER_COLUMNS * 2.0 - 1.0;
            const double y = static_cast<double>(row + (corner >> 1U)) / RENDERER_CLUSTER_ROWS * 2.0 - 1.0;
            const Double3 near_point = unproject(x, y, 1.0);
            const Double3 direction = unproject(x, y, 0.5) - near_point;
            const double near_depth = shading::dot(near_point - camera, forward);
            const double rate = shading::dot(direction, forward);
            for (const double depth : {depth_low, depth_high})
            {
                const Double3 point = near_point + direction * ((depth - near_depth) / rate);
                minimum = {.x = std::min(minimum.x, point.x), .y = std::min(minimum.y, point.y), .z = std::min(minimum.z, point.z)};
                maximum = {.x = std::max(maximum.x, point.x), .y = std::max(maximum.y, point.y), .z = std::max(maximum.z, point.z)};
            }
        }
        return {minimum, maximum};
    }
};

/// The distance from @p point to the box [@p minimum, @p maximum].
auto
box_distance(Double3 point,
             Double3 minimum,
             Double3 maximum) -> double
{
    const Double3 nearest{.x = std::clamp(point.x, minimum.x, maximum.x),
                          .y = std::clamp(point.y, minimum.y, maximum.y),
                          .z = std::clamp(point.z, minimum.z, maximum.z)};
    return length(nearest - point);
}

/// The light slots of cluster list @p list.
auto
cluster_list(const LitReadback& readback,
             std::uint32_t list) -> std::span<const std::uint32_t>
{
    const std::uint32_t word = list * RENDERER_CLUSTER_WORDS;
    const std::uint32_t count = readback.clusters[word];
    return std::span{readback.clusters}.subspan(word + 1, std::min(count, RENDERER_CLUSTER_LIGHTS));
}

auto
lit_view(Vector3 eye,
         Vector3 target,
         Extent extent,
         DebugView debug_view = DebugView::SHADED) -> ViewDescription
{
    return {.camera = test_camera(eye, target, static_cast<float>(extent.width) / static_cast<float>(extent.height)),
            .extent = extent,
            .debug_view = debug_view,
            .culling = CullingMode::FRUSTUM_AND_OCCLUSION,
            .debug_name = "lighting test view"};
}

class LightingTest : public RendererGpuTest
{
};

INSTANTIATE_TEST_SUITE_P(Gpu,
                         LightingTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

// ------------------------------------------------------------------------------------------------------------ tests

TEST_P(LightingTest, TheDfgTableMatchesTheCpusIntegration)
{
    constexpr Extent EXTENT{.width = 64, .height = 36, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    TestScene scene{};
    scene.build(renderer.scene());
    const ViewHandle view = renderer.add_view(lit_view({.y = 2.0F, .z = 6.0F}, {.y = 1.0F}, EXTENT));
    LitRunner runner{*m_device, EXTENT};
    const LitReadback readback = runner.run(renderer, view, 2);
    ASSERT_TRUE(renderer.dfg_table_ready());
    const std::vector<std::pair<double, double>> reference = shading::dfg_table();
    double largest = 0.0;
    for (std::size_t entry = 0; entry < reference.size(); ++entry)
    {
        // Half precision (11 significant bits) and float sums of 1024 samples; at the grazing column (n·v = 1e-4) the reflected
        // directions cancel in float: 0.4 % on the RTX 5060 (measured), 0.1 % on the Intel GPU.
        const double first = std::abs(readback.dfg[entry * 4] - reference[entry].first);
        const double second = std::abs(readback.dfg[entry * 4 + 1] - reference[entry].second);
        largest = std::max({largest, first, second});
        EXPECT_LE(first, 1.5e-3 + 5e-3 * reference[entry].first) << "entry " << entry;
        EXPECT_LE(second, 1.5e-3 + 5e-3 * reference[entry].second) << "entry " << entry;
    }
    std::println("DFG table: largest difference from the CPU {:.2e}", largest);
}

TEST_P(LightingTest, EveryLightReachingAPixelIsInItsClustersList)
{
    constexpr Extent EXTENT{.width = 320, .height = 180, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& world = renderer.scene();
    TestScene scene{};
    scene.build(world);
    // Point and spot lights around the objects, ranges 1.5–4.5 m; a light switched off and one removed (their slots skipped).
    std::vector<LightHandle> lights{};
    for (std::uint32_t index = 0; index < 36; ++index)
    {
        const float x = -6.0F + 2.0F * static_cast<float>(index % 7);
        const float z = 2.0F - 2.2F * static_cast<float>(index / 7);
        const bool spot = index % 5 == 2;
        lights.push_back(world.add_light({.kind = spot ? LightKind::SPOT : LightKind::POINT,
                                          .position = WorldPoint{} + Vector3{.x = x, .y = 0.4F + 0.35F * static_cast<float>(index % 4), .z = z},
                                          .direction = normalized(Vector3{.x = 0.3F, .y = -1.0F, .z = -0.2F}),
                                          .color = {.x = 1.0F, .y = 0.8F, .z = 0.6F},
                                          .intensity = 2.0F,
                                          .range = 1.5F + 0.25F * static_cast<float>(index % 13),
                                          .outer_cone_angle = 0.7F}));
    }
    world.update_light(lights[3], [&] {
        LightDescription off = world.light(lights[3]);
        off.intensity = 0.0F;
        return off;
    }());
    world.remove_light(lights[10]);
    const ViewHandle view = renderer.add_view(lit_view({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, EXTENT));
    LitRunner runner{*m_device, EXTENT};
    const LitReadback readback = runner.run(renderer, view);
    const ViewGeometry geometry{renderer.view_constants(view)};

    // The lights as uploaded (relative to the frame's origin: the test's origin is zero).
    struct UploadedLight
    {
        std::uint32_t slot{0};
        GpuLight record{};
    };
    std::vector<UploadedLight> uploaded{};
    for (const LightHandle light : std::array{scene.sun, scene.lamp})
    {
        uploaded.push_back({.slot = world.slot(light), .record = world.light_record(light, {})});
    }
    for (std::size_t index = 0; index < lights.size(); ++index)
    {
        if (index != 10)
        {
            uploaded.push_back({.slot = world.slot(lights[index]), .record = world.light_record(lights[index], {})});
        }
    }
    const auto shines = [](const GpuLight& light) { return std::max({light.intensity[0], light.intensity[1], light.intensity[2]}) > 0.0F; };

    // The directional list: the shining directional lights in slot order.
    std::vector<std::uint32_t> directional{};
    for (const UploadedLight& light : uploaded)
    {
        if (light.record.kind == std::to_underlying(LightKind::DIRECTIONAL) && shines(light.record))
        {
            directional.push_back(light.slot);
        }
    }
    std::ranges::sort(directional);
    const std::span<const std::uint32_t> gpu_directional = cluster_list(readback, CLUSTER_COUNT);
    EXPECT_TRUE(std::ranges::equal(gpu_directional, directional));

    // Each cluster's list against the CPU's boxes: strictly reaching lights present, nothing beyond a rounding margin, slot order.
    std::uint32_t listed = 0;
    for (std::uint32_t cluster = 0; cluster < CLUSTER_COUNT; ++cluster)
    {
        const std::span<const std::uint32_t> list = cluster_list(readback, cluster);
        ASSERT_LT(readback.clusters[cluster * RENDERER_CLUSTER_WORDS], RENDERER_CLUSTER_LIGHTS) << "no cluster of this scene is full";
        EXPECT_TRUE(std::ranges::is_sorted(list) && std::ranges::adjacent_find(list) == list.end()) << "cluster " << cluster;
        listed += static_cast<std::uint32_t>(list.size());
        const auto [minimum, maximum] = geometry.cluster_box(cluster);
        for (const UploadedLight& light : uploaded)
        {
            if (light.record.kind == std::to_underlying(LightKind::DIRECTIONAL))
            {
                EXPECT_EQ(std::ranges::count(list, light.slot), 0) << "directional light in cluster " << cluster;
                continue;
            }
            const double distance = box_distance(to_double3(light.record.position), minimum, maximum);
            const double range = light.record.range;
            const bool present = std::ranges::count(list, light.slot) != 0;
            if (shines(light.record) && distance < range * (1.0 - 1e-4) - 1e-4)
            {
                EXPECT_TRUE(present) << "cluster " << cluster << " lacks light " << light.slot << " (" << distance << " m from its box, range " << range << ")";
            }
            if (present)
            {
                EXPECT_TRUE(shines(light.record)) << "cluster " << cluster << " lists dark light " << light.slot;
                EXPECT_LE(distance, range * (1.0 + 1e-4) + 1e-4) << "cluster " << cluster << " lists light " << light.slot << " " << distance << " m from its box";
            }
        }
    }
    // The counter counts every list's lights, the directional list's too.
    EXPECT_EQ(renderer.counters(view, runner.frame()).value().cluster_lights, listed + static_cast<std::uint32_t>(directional.size()));

    // Every pixel: each light whose range reaches its point (a rounding margin inside) is in its cluster's list.
    std::uint32_t checked = 0;
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const std::size_t pixel = readback.pixel(x, y);
            if (readback.visibility[pixel * 2] == 0)
            {
                continue;
            }
            const Double3 point = geometry.pixel_point(x, y, readback.depth[pixel]);
            const double depth = shading::dot(point - geometry.camera, geometry.forward);
            const double slice = geometry.slice_coordinate(depth);
            if (std::abs(slice - std::round(slice)) < 1e-3)
            {
                continue; // on a slice boundary: the GPU's float depth may pick the other slice
            }
            const std::span<const std::uint32_t> list = cluster_list(readback, geometry.cluster(x, y, depth));
            for (const UploadedLight& light : uploaded)
            {
                if (light.record.kind == std::to_underlying(LightKind::DIRECTIONAL) || !shines(light.record))
                {
                    continue;
                }
                const double distance = length(to_double3(light.record.position) - point);
                if (distance < light.record.range * (1.0 - 1e-3))
                {
                    ++checked;
                    EXPECT_NE(std::ranges::count(list, light.slot), 0) << "pixel " << x << ", " << y << " is " << distance << " m from light " << light.slot
                                                                       << " (range " << light.record.range << ") but its cluster lacks it";
                }
            }
        }
    }
    EXPECT_GT(checked, 1000U);
    std::println("clusters: {} lights listed, {} pixel-light pairs checked", listed, checked);
}

/// Compares the read-back output with tests/renderer/references/<name>.png (as the render graph examples' pictures: blurred
/// CIEDE2000 99th percentile ≤ 1.5, SSIM ≥ 0.99); writes it into GFX_TEST_PICTURE_DIRECTORY when set.
void
expect_reference_picture(const LitReadback& readback,
                         std::string_view name,
                         std::size_t device)
{
    const RgbaImage picture{.extent = readback.extent, .rgba = readback.output};
    if (const char* const pictures = std::getenv("GFX_TEST_PICTURE_DIRECTORY"); pictures != nullptr)
    {
        render_graph_examples::write_file(std::filesystem::path{pictures} / std::format("renderer_{}_device{}.png", name, device), render_graph_examples::encode_png(picture));
    }
    const std::filesystem::path reference_path = std::filesystem::path{GFX_RENDERER_TEST_REFERENCES} / std::format("{}.png", name);
    if (!std::filesystem::exists(reference_path))
    {
        ADD_FAILURE() << "no reference picture " << reference_path;
        return;
    }
    const RgbaImage reference = render_graph_examples::decode_png(render_graph_examples::read_file(reference_path));
    ASSERT_EQ(reference.extent.width, picture.extent.width);
    ASSERT_EQ(reference.extent.height, picture.extent.height);
    const render_graph_examples::ImageComparison comparison = render_graph_examples::compare_images(picture, reference);
    std::println("{}: against the reference, CIEDE2000 mean {:.3f}, 99th percentile {:.3f}, largest {:.2f}; SSIM {:.4f}", name, comparison.mean_delta_e,
                 comparison.p99_delta_e, comparison.maximum_delta_e, comparison.mean_ssim);
    constexpr render_graph_examples::ImageTolerance TOLERANCE{.p99_delta_e = 1.5, .mean_ssim = 0.99};
    EXPECT_TRUE(render_graph_examples::within(comparison, TOLERANCE))
        << name << ": CIEDE2000 mean " << comparison.mean_delta_e << ", 99th percentile " << comparison.p99_delta_e << ", largest " << comparison.maximum_delta_e
        << "; SSIM " << comparison.mean_ssim;
}

// ------------------------------------------------------------------------------------------------------------ CPU shading

auto
multiply(Double3 a,
         Double3 b) -> Double3
{
    return {.x = a.x * b.x, .y = a.y * b.y, .z = a.z * b.z};
}

auto
cross(Double3 a,
      Double3 b) -> Double3
{
    return {.x = a.y * b.z - a.z * b.y, .y = a.z * b.x - a.x * b.z, .z = a.x * b.y - a.y * b.x};
}

/// gfx/renderer/shading.glsl's Lobes, per channel in double precision.
struct CpuLobes
{
    Double3 f0{};
    Double3 f90{};
    Double3 compensation{};
    Double3 specular_albedo{};
    Double3 diffuse_color{};
    double alpha{0.0};
    double n_dot_v{0.0};
};

auto
cpu_lobes(const shading::Surface& surface,
          std::pair<double, double> dfg,
          double n_dot_v) -> CpuLobes
{
    const shading::ChannelLobes red = shading::channel_lobes(surface.base_color.x, surface.dielectric_f0.x, surface, dfg);
    const shading::ChannelLobes green = shading::channel_lobes(surface.base_color.y, surface.dielectric_f0.y, surface, dfg);
    const shading::ChannelLobes blue = shading::channel_lobes(surface.base_color.z, surface.dielectric_f0.z, surface, dfg);
    return {.f0 = {.x = red.f0, .y = green.f0, .z = blue.f0},
            .f90 = {.x = red.f90, .y = green.f90, .z = blue.f90},
            .compensation = {.x = red.compensation, .y = green.compensation, .z = blue.compensation},
            .specular_albedo = {.x = red.specular_albedo, .y = green.specular_albedo, .z = blue.specular_albedo},
            .diffuse_color = {.x = red.diffuse_color, .y = green.diffuse_color, .z = blue.diffuse_color},
            .alpha = shading::alpha_of(surface.perceptual_roughness),
            .n_dot_v = n_dot_v};
}

/// shade_lobes() of gfx/renderer/shading.glsl.
auto
cpu_shade_lobes(const CpuLobes& lobes,
                Double3 normal,
                Double3 view,
                Double3 diffuse_direction,
                Double3 diffuse_illuminance,
                Double3 specular_direction,
                Double3 specular_illuminance,
                double specular_alpha,
                double normalization) -> Double3
{
    Double3 radiance{};
    const double diffuse_cosine = shading::dot(normal, diffuse_direction);
    if (diffuse_cosine > 0.0)
    {
        radiance = multiply(lobes.diffuse_color, diffuse_illuminance) * (diffuse_cosine / shading::PI);
    }
    const double n_dot_l = shading::dot(normal, specular_direction);
    if (n_dot_l > 0.0)
    {
        const Double3 half = shading::normalized(view + specular_direction);
        const double n_dot_h = std::clamp(shading::dot(normal, half), 0.0, 1.0);
        const double v_dot_h = std::clamp(shading::dot(view, half), 0.0, 1.0);
        const double lobe = shading::ggx_distribution(n_dot_h, specular_alpha) * shading::smith_visibility(lobes.n_dot_v, n_dot_l, specular_alpha);
        const double weight = shading::schlick_weight(v_dot_h);
        const Double3 fresnel = lobes.f0 + (lobes.f90 - lobes.f0) * weight;
        radiance = radiance + multiply(multiply(fresnel, lobes.compensation), specular_illuminance) * (lobe * n_dot_l * normalization);
    }
    return radiance;
}

auto
sphere_representative(Double3 to_center,
                      double radius,
                      Double3 reflection) -> Double3
{
    const Double3 center_to_ray = reflection * shading::dot(to_center, reflection) - to_center;
    return to_center + center_to_ray * std::clamp(radius / std::max(length(center_to_ray), 1e-6), 0.0, 1.0);
}

auto
widened_specular(double alpha,
                 double size,
                 double distance) -> std::pair<double, double>
{
    const double widened = std::clamp(alpha + size / (2.0 * std::max(distance, RENDERER_MINIMUM_LIGHT_DISTANCE)), 0.0, 1.0);
    const double ratio = alpha / widened;
    return {widened, ratio * ratio};
}

/// light_radiance() of gfx/renderer/shading.glsl for directional, point and spot lights (spheres and profiles included).
auto
cpu_light_radiance(const GpuLight& light,
                   Double3 position,
                   Double3 normal,
                   Double3 view,
                   const CpuLobes& lobes,
                   const std::map<std::uint32_t, std::span<const float>>& profiles) -> Double3
{
    const Double3 reflection = normal * (2.0 * shading::dot(normal, view)) - view;
    const Double3 intensity = to_double3(light.intensity);
    if (light.kind == std::to_underlying(LightKind::DIRECTIONAL))
    {
        const Double3 direction = to_double3(light.direction) * -1.0;
        if (light.radius <= 0.0F)
        {
            return cpu_shade_lobes(lobes, normal, view, direction, intensity, direction, intensity, lobes.alpha, 1.0);
        }
        const double size = std::tan(static_cast<double>(light.radius));
        const Double3 representative = shading::normalized(sphere_representative(direction, size, reflection));
        const auto [widened, normalization] = widened_specular(lobes.alpha, size, 1.0);
        return cpu_shade_lobes(lobes, normal, view, direction, intensity, representative, intensity, widened, normalization);
    }
    const Double3 to_center = to_double3(light.position) - position;
    const double center_squared = shading::dot(to_center, to_center);
    const Double3 direction = to_center * (1.0 / std::sqrt(std::max(center_squared, 1e-12)));
    double attenuation = shading::distance_falloff(center_squared, light.range) *
                         shading::spot_falloff(-shading::dot(direction, to_double3(light.direction)), light.spot_scale, light.spot_offset);
    if (light.ies_profile != NO_IES_PROFILE)
    {
        const Double3 axis = to_double3(light.axis);
        const Double3 nadir = to_double3(light.direction);
        const Double3 outward = direction * -1.0;
        const double vertical = std::acos(std::clamp(shading::dot(outward, nadir), -1.0, 1.0)) * 180.0 / shading::PI;
        double horizontal = std::atan2(shading::dot(outward, cross(nadir, axis)), shading::dot(outward, axis)) * 180.0 / shading::PI;
        horizontal = horizontal < 0.0 ? horizontal + 360.0 : horizontal;
        attenuation *= ies_table_lookup(profiles.at(light.ies_profile), vertical, horizontal);
    }
    const Double3 illuminance = intensity * attenuation;
    if (light.radius <= 0.0F)
    {
        return cpu_shade_lobes(lobes, normal, view, direction, illuminance, direction, illuminance, lobes.alpha, 1.0);
    }
    const Double3 representative = shading::normalized(sphere_representative(to_center, light.radius, reflection));
    const auto [widened, normalization] = widened_specular(lobes.alpha, light.radius, std::sqrt(center_squared));
    return cpu_shade_lobes(lobes, normal, view, direction, illuminance, representative, illuminance, widened, normalization);
}

/// A photometric profile made in code: brighter below than above, brighter toward its axis (0°) than across.
auto
test_profile() -> IesProfile
{
    IesProfile profile{};
    for (std::uint32_t vertical = 0; vertical <= 8; ++vertical)
    {
        profile.vertical_angles.push_back(22.5 * vertical);
    }
    profile.horizontal_angles = {0.0, 90.0, 180.0, 270.0, 360.0};
    for (const double horizontal : profile.horizontal_angles)
    {
        for (const double vertical : profile.vertical_angles)
        {
            const double value = 1000.0 * (0.2 + 0.8 * (1.0 + std::cos(vertical * shading::PI / 180.0)) / 2.0) *
                                 (0.6 + 0.4 * std::cos(horizontal * shading::PI / 180.0));
            profile.candela.push_back(value);
            profile.maximum_candela = std::max(profile.maximum_candela, value);
        }
    }
    return profile;
}

/// A scene of spheres in a row of dielectrics and a row of metals over a floor, lit by every punctual kind.
struct ShadingScene
{
    std::array<MeshData, 2> data{sphere_mesh(32, 16), plane_mesh(40.0F, 8)};
    std::map<std::uint32_t, MaterialDescription> materials_by_slot{};
    std::map<std::uint32_t, std::uint32_t> material_of_instance{};
    std::vector<LightHandle> lights{};
    IesProfileHandle profile{};

    void build(Scene& scene,
               bool with_lights = true,
               bool white = false)
    {
        const MeshHandle sphere = scene.add_mesh({.vertices = data[0].vertices, .indices = data[0].indices});
        const MeshHandle plane = scene.add_mesh({.vertices = data[1].vertices, .indices = data[1].indices});
        const auto material = [&](const MaterialDescription& description)
        {
            const MaterialHandle handle = scene.add_material(description);
            materials_by_slot[scene.slot(handle)] = description;
            return handle;
        };
        const auto place = [&](MeshHandle mesh, MaterialHandle handle, Vector3 position, float scale)
        {
            const InstanceHandle instance = scene.add_instance({.mesh = mesh, .material = handle, .transform = {.translation = WorldPoint{} + position, .scale = {.x = scale, .y = scale, .z = scale}}});
            material_of_instance[scene.slot(instance)] = scene.slot(handle);
        };
        const Vector4 floor_color = white ? Vector4{.x = 1, .y = 1, .z = 1, .w = 1} : Vector4{.x = 0.6F, .y = 0.6F, .z = 0.58F, .w = 1};
        place(plane, material({.base_color = floor_color, .roughness = 0.7F}), {}, 1.0F);
        const std::array<Vector3, 5> colors{Vector3{.x = 0.9F, .y = 0.2F, .z = 0.15F}, Vector3{.x = 0.95F, .y = 0.75F, .z = 0.3F},
                                            Vector3{.x = 0.3F, .y = 0.8F, .z = 0.35F}, Vector3{.x = 0.2F, .y = 0.45F, .z = 0.9F},
                                            Vector3{.x = 0.85F, .y = 0.85F, .z = 0.85F}};
        for (std::uint32_t row = 0; row < 2; ++row)
        {
            for (std::uint32_t column = 0; column < 5; ++column)
            {
                const Vector3 color = white ? Vector3{.x = 1, .y = 1, .z = 1} : colors[(column + row * 2) % colors.size()];
                MaterialDescription description{.base_color = {.x = color.x, .y = color.y, .z = color.z, .w = 1.0F},
                                                .metallic = static_cast<float>(row),
                                                .roughness = 0.25F * static_cast<float>(column)};
                if (!white && row == 0 && column == 2)
                {
                    description.ior = 1.8F; // KHR_materials_ior
                    description.specular_color = {.x = 1.0F, .y = 0.8F, .z = 0.6F};
                }
                place(sphere, material(description), {.x = -4.0F + 2.0F * static_cast<float>(column), .y = 0.6F, .z = -3.0F - 2.5F * static_cast<float>(row)}, 1.1F);
            }
        }
        if (!white)
        {
            place(sphere, material({.base_color = {.x = 0.1F, .y = 0.1F, .z = 0.1F, .w = 1}, .emissive = {.x = 1.0F, .y = 0.4F, .z = 0.1F}, .emissive_strength = 2.0F}),
                  {.x = 3.2F, .y = 1.6F, .z = -1.2F}, 0.5F);
            place(sphere, material({.shading_model = ShadingModel::UNLIT, .base_color = {.x = 0.2F, .y = 0.7F, .z = 0.9F, .w = 1}}), {.x = -3.2F, .y = 1.6F, .z = -1.2F}, 0.5F);
        }
        if (with_lights)
        {
            profile = scene.add_ies_profile(test_profile());
            lights.push_back(scene.add_light({.kind = LightKind::DIRECTIONAL, .direction = normalized(Vector3{.x = 0.3F, .y = -0.8F, .z = -0.5F}), .intensity = 3.0F}));
            lights.push_back(scene.add_light({.kind = LightKind::DIRECTIONAL,
                                              .direction = normalized(Vector3{.x = -0.5F, .y = -0.6F, .z = -0.4F}),
                                              .color = {.x = 0.6F, .y = 0.7F, .z = 1.0F},
                                              .intensity = 0.6F,
                                              .radius = 0.02F}));
            lights.push_back(scene.add_light({.kind = LightKind::POINT, .position = WorldPoint{} + Vector3{.x = -2.0F, .y = 1.5F, .z = -2.0F}, .intensity = 2.0F}));
            lights.push_back(scene.add_light({.kind = LightKind::POINT,
                                              .position = WorldPoint{} + Vector3{.x = 2.5F, .y = 1.2F, .z = -2.5F},
                                              .color = {.x = 1.0F, .y = 0.6F, .z = 0.3F},
                                              .intensity = 2.5F,
                                              .radius = 0.15F}));
            lights.push_back(scene.add_light({.kind = LightKind::SPOT,
                                              .position = WorldPoint{} + Vector3{.x = 0.0F, .y = 3.0F, .z = -4.0F},
                                              .direction = normalized(Vector3{.x = 0.2F, .y = -1.0F, .z = 0.1F}),
                                              .color = {.x = 0.5F, .y = 1.0F, .z = 0.6F},
                                              .intensity = 6.0F,
                                              .inner_cone_angle = 0.3F,
                                              .outer_cone_angle = 0.6F}));
            lights.push_back(scene.add_light({.kind = LightKind::POINT,
                                              .position = WorldPoint{} + Vector3{.x = -1.0F, .y = 2.2F, .z = -5.0F},
                                              .direction = {.y = -1.0F},
                                              .axis = {.x = 1.0F},
                                              .intensity = 4.0F,
                                              .ies_profile = profile}));
        }
    }

    [[nodiscard]] auto model_of(std::uint32_t instance_slot) const -> ShadingModel
    {
        return materials_by_slot.at(material_of_instance.at(instance_slot)).shading_model;
    }
};

TEST_P(LightingTest, EveryPixelIsShadedAsTheCpuShadesItsGbuffer)
{
    constexpr Extent EXTENT{.width = 320, .height = 180, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& world = renderer.scene();
    ShadingScene scene{};
    scene.build(world);
    const ViewHandle view = renderer.add_view(lit_view({.x = 0.3F, .y = 3.0F, .z = 4.0F}, {.y = 0.6F, .z = -4.0F}, EXTENT));
    LitRunner runner{*m_device, EXTENT};
    const LitReadback readback = runner.run(renderer, view);
    const ViewGeometry geometry{renderer.view_constants(view)};
    const GpuView& constants = renderer.view_constants(view);
    const std::vector<std::pair<double, double>> table = readback.dfg_table();
    const auto lookup = [&table](double n_dot_v, double roughness) { return shading::dfg_lookup(table, n_dot_v, roughness); };
    std::map<std::uint32_t, GpuLight> lights{};
    for (const LightHandle light : scene.lights)
    {
        lights[world.slot(light)] = world.light_record(light, {});
    }
    const std::map<std::uint32_t, std::span<const float>> profiles{{world.slot(scene.profile), world.ies_table(scene.profile)}};

    std::size_t checked = 0;
    std::size_t within_percent = 0;
    std::size_t lit_by_clusters = 0;
    double largest = 0.0;
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const std::size_t pixel = readback.pixel(x, y);
            const std::uint32_t instance = readback.visibility[pixel * 2];
            const Double3 gpu{.x = readback.color[pixel * 4], .y = readback.color[pixel * 4 + 1], .z = readback.color[pixel * 4 + 2]};
            Double3 expected{};
            Double3 clustered{};
            if (instance == 0)
            {
                expected = {.x = constants.background[0], .y = constants.background[1], .z = constants.background[2]};
            }
            else if (scene.model_of(instance - 1) == ShadingModel::UNLIT)
            {
                expected = Double3{.x = readback.base_color[pixel * 4] / 255.0, .y = readback.base_color[pixel * 4 + 1] / 255.0, .z = readback.base_color[pixel * 4 + 2] / 255.0} +
                           Double3{.x = readback.emissive[pixel * 4], .y = readback.emissive[pixel * 4 + 1], .z = readback.emissive[pixel * 4 + 2]};
            }
            else
            {
                const Double3 position = geometry.pixel_point(x, y, readback.depth[pixel]);
                const Double3 normal = shading::normalized({.x = readback.normal[pixel * 4], .y = readback.normal[pixel * 4 + 1], .z = readback.normal[pixel * 4 + 2]});
                const Double3 view_direction = shading::normalized(geometry.camera - position);
                const shading::Surface surface{.base_color = {.x = readback.base_color[pixel * 4] / 255.0, .y = readback.base_color[pixel * 4 + 1] / 255.0,
                                                              .z = readback.base_color[pixel * 4 + 2] / 255.0},
                                               .metallic = readback.base_color[pixel * 4 + 3] / 255.0,
                                               .perceptual_roughness = readback.normal[pixel * 4 + 3],
                                               .dielectric_f0 = {.x = readback.specular[pixel * 4], .y = readback.specular[pixel * 4 + 1], .z = readback.specular[pixel * 4 + 2]},
                                               .dielectric_f90 = readback.specular[pixel * 4 + 3]};
                const double n_dot_v = std::max(shading::dot(normal, view_direction), RENDERER_MINIMUM_COSINE);
                const CpuLobes lobes = cpu_lobes(surface, lookup(n_dot_v, surface.perceptual_roughness), n_dot_v);
                const double occlusion = readback.emissive[pixel * 4 + 3];
                expected = multiply(to_double3(constants.ambient), lobes.diffuse_color + lobes.specular_albedo) * occlusion;
                const double depth = shading::dot(position - geometry.camera, geometry.forward);
                for (const std::uint32_t list : {CLUSTER_COUNT, geometry.cluster(x, y, depth)})
                {
                    for (const std::uint32_t slot : cluster_list(readback, list))
                    {
                        const Double3 radiance = cpu_light_radiance(lights.at(slot), position, normal, view_direction, lobes, profiles);
                        expected = expected + radiance;
                        clustered = list == CLUSTER_COUNT ? clustered : clustered + radiance;
                    }
                }
                expected = expected + Double3{.x = readback.emissive[pixel * 4], .y = readback.emissive[pixel * 4 + 1], .z = readback.emissive[pixel * 4 + 2]};
                lit_by_clusters += clustered.x + clustered.y + clustered.z > 0.2 * (expected.x + expected.y + expected.z) ? 1U : 0U;
            }
            for (const auto& [gpu_value, cpu_value] : {std::pair{gpu.x, expected.x}, std::pair{gpu.y, expected.y}, std::pair{gpu.z, expected.z}})
            {
                const double error = std::abs(gpu_value - cpu_value) / std::max(cpu_value, 0.05);
                largest = std::max(largest, error);
                within_percent += error <= 0.01 ? 1U : 0U;
                ++checked;
                // Half precision of the color (2^-11) and float arithmetic (positions from depth, highlights of α = 0.002): 0.1 %
                // at most on both GPUs (measured).
                EXPECT_LE(error, 0.005) << "pixel " << x << ", " << y << ": GPU " << gpu_value << ", CPU " << cpu_value;
            }
        }
    }
    const double share = static_cast<double>(within_percent) / static_cast<double>(checked);
    std::println("shading: {} values, {:.4f} % within 1 % of the CPU, largest relative difference {:.4f}; {} pixels a fifth lit by "
                 "their clusters' lights",
                 checked, 100.0 * share, largest, lit_by_clusters);
    EXPECT_GE(share, 0.999);
    // The check means something only where the cluster lights matter: pixels getting a fifth of their light from them (1561 of the
    // 57 600 on both GPUs: the lamps light the spheres' sides and the floor around them).
    EXPECT_GE(lit_by_clusters, 1000U);
}

TEST_P(LightingTest, AWhiteFurnaceReflectsWhatItReceives)
{
    // White dielectrics and white metals of every roughness under a uniform radiance of 1 and no light: with the multiple-scattering
    // compensation and the diffuse lobe scaled by the specular albedo's complement, each reflects exactly 1.
    constexpr Extent EXTENT{.width = 320, .height = 180, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    ShadingScene scene{};
    scene.build(renderer.scene(), false, true);
    ViewDescription description = lit_view({.x = 0.3F, .y = 3.0F, .z = 4.0F}, {.y = 0.6F, .z = -4.0F}, EXTENT);
    description.ambient = {.x = 1.0F, .y = 1.0F, .z = 1.0F};
    description.background = {};
    const ViewHandle view = renderer.add_view(description);
    LitRunner runner{*m_device, EXTENT};
    const LitReadback readback = runner.run(renderer, view);
    std::size_t surfaces = 0;
    double largest = 0.0;
    for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
    {
        if (readback.visibility[pixel * 2] == 0)
        {
            continue;
        }
        ++surfaces;
        for (std::uint32_t channel = 0; channel < 3; ++channel)
        {
            const double error = std::abs(readback.color[pixel * 4 + channel] - 1.0);
            largest = std::max(largest, error);
            ASSERT_LE(error, 2e-3) << "pixel " << pixel << " channel " << channel << ": " << readback.color[pixel * 4 + channel];
        }
    }
    EXPECT_GT(surfaces, 20000U);
    std::println("white furnace: {} pixels, largest difference from 1: {:.2e}", surfaces, largest);
}

TEST_P(LightingTest, AreaLightsFarAwayShineAsPointLightsOfTheSameIntensity)
{
    // A white rough floor lit from 20 m above by each area light, then by a point light of the intensity the area light has
    // toward the floor (nits × the area it shows): near the point below, the two pictures agree.
    constexpr Extent EXTENT{.width = 160, .height = 90, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& world = renderer.scene();
    const MeshData plane = plane_mesh(60.0F, 4);
    const MeshHandle mesh = world.add_mesh({.vertices = plane.vertices, .indices = plane.indices});
    (void)world.add_instance({.mesh = mesh, .material = world.add_material({.base_color = {.x = 1, .y = 1, .z = 1, .w = 1}, .roughness = 1.0F})});
    ViewDescription description = lit_view({.x = 0.0F, .y = 4.0F, .z = 3.0F}, {}, EXTENT);
    description.ambient = {};
    const ViewHandle view = renderer.add_view(description);
    LitRunner runner{*m_device, EXTENT};
    (void)runner.run(renderer, view, 1);
    const ViewGeometry geometry{renderer.view_constants(view)};
    const WorldPoint above = WorldPoint{} + Vector3{.y = 20.0F};
    constexpr float NITS = 1000.0F;
    struct Case
    {
        std::string_view name{};
        LightDescription area{};
        float intensity{0.0F};
    };
    const std::array cases{
        Case{.name = "tube", .area = {.kind = LightKind::TUBE, .position = above, .axis = {.x = 1.0F}, .intensity = NITS, .range = 100.0F, .radius = 0.02F, .length = 0.6F},
             .intensity = NITS * 2.0F * 0.02F * 0.6F},
        Case{.name = "rectangle", .area = {.kind = LightKind::RECTANGLE, .position = above, .direction = {.y = -1.0F}, .axis = {.x = 1.0F}, .intensity = NITS, .range = 100.0F,
                                           .width = 0.5F, .height = 0.4F},
             .intensity = NITS * 0.5F * 0.4F},
        Case{.name = "disk", .area = {.kind = LightKind::DISK, .position = above, .direction = {.y = -1.0F}, .axis = {.x = 1.0F}, .intensity = NITS, .range = 100.0F, .radius = 0.25F},
             .intensity = NITS * static_cast<float>(shading::PI) * 0.25F * 0.25F},
        Case{.name = "sphere", .area = {.kind = LightKind::POINT, .position = above, .intensity = 200.0F, .range = 100.0F, .radius = 0.25F}, .intensity = 200.0F},
    };
    for (const Case& light_case : cases)
    {
        const LightHandle area = world.add_light(light_case.area);
        const LitReadback lit_by_area = runner.run(renderer, view);
        world.remove_light(area);
        const LightHandle point = world.add_light({.kind = LightKind::POINT, .position = above, .intensity = light_case.intensity, .range = 100.0F});
        const LitReadback lit_by_point = runner.run(renderer, view);
        world.remove_light(point);
        std::size_t compared = 0;
        double largest = 0.0;
        for (std::uint32_t y = 0; y < EXTENT.height; ++y)
        {
            for (std::uint32_t x = 0; x < EXTENT.width; ++x)
            {
                const std::size_t pixel = lit_by_point.pixel(x, y);
                const Double3 point_on_floor = geometry.pixel_point(x, y, lit_by_point.depth[pixel]);
                if (lit_by_point.visibility[pixel * 2] == 0 || std::hypot(point_on_floor.x, point_on_floor.z) > 1.5)
                {
                    continue; // within 1.5 m of the point below: emitted cosines above 0.997
                }
                ++compared;
                for (std::uint32_t channel = 0; channel < 3; ++channel)
                {
                    const double reference = lit_by_point.color[pixel * 4 + channel];
                    const double error = std::abs(lit_by_area.color[pixel * 4 + channel] - reference) / reference;
                    largest = std::max(largest, error);
                    EXPECT_LE(error, 0.01) << light_case.name << ": pixel " << x << ", " << y;
                }
            }
        }
        EXPECT_GT(compared, 200U) << light_case.name;
        std::println("{}: {} pixels, largest relative difference from the point light {:.4f}", light_case.name, compared, largest);
    }
}

TEST_P(LightingTest, TilesAreListedForEveryShadingModelTheirPixelsUse)
{
    constexpr Extent EXTENT{.width = 300, .height = 170, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    ShadingScene scene{};
    scene.build(renderer.scene());
    const ViewHandle view = renderer.add_view(lit_view({.x = 0.3F, .y = 3.0F, .z = 4.0F}, {.y = 0.6F, .z = -4.0F}, EXTENT));
    LitRunner runner{*m_device, EXTENT};
    const LitReadback readback = runner.run(renderer, view);
    const std::uint32_t columns = (EXTENT.width + RENDERER_IMAGE_WORKGROUP - 1) / RENDERER_IMAGE_WORKGROUP;
    const std::uint32_t rows = (EXTENT.height + RENDERER_IMAGE_WORKGROUP - 1) / RENDERER_IMAGE_WORKGROUP;
    const std::uint32_t tile_count = columns * rows;
    std::array<std::set<std::uint32_t>, RENDERER_SHADING_MODELS> expected{};
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const std::uint32_t instance = readback.visibility[readback.pixel(x, y) * 2];
            const ShadingModel model = instance == 0 ? ShadingModel::BACKGROUND : scene.model_of(instance - 1);
            expected[std::to_underlying(model)].insert(x / RENDERER_IMAGE_WORKGROUP | (y / RENDERER_IMAGE_WORKGROUP) << 16U);
        }
    }
    const ViewCounters counters = renderer.counters(view, runner.frame()).value();
    for (std::uint32_t model = 0; model < RENDERER_SHADING_MODELS; ++model)
    {
        const std::uint32_t count = readback.tiles[model * 3];
        EXPECT_EQ(readback.tiles[model * 3 + 1], 1U);
        EXPECT_EQ(readback.tiles[model * 3 + 2], 1U);
        EXPECT_EQ(count, expected[model].size()) << to_string(static_cast<ShadingModel>(model));
        EXPECT_EQ(counters.tiles[model], expected[model].size());
        const std::span<const std::uint32_t> listed = std::span{readback.tiles}.subspan(RENDERER_TILE_HEADER_WORDS + model * tile_count, count);
        EXPECT_EQ(std::set<std::uint32_t>(listed.begin(), listed.end()), expected[model]) << to_string(static_cast<ShadingModel>(model));
        EXPECT_FALSE(expected[model].empty()) << "the scene uses every shading model";
    }
}

/// A texture the tests own: an image of RGBA8 texels uploaded once, its view and a sampler.
struct TestTexture
{
    std::unique_ptr<Image> image{};
    std::unique_ptr<ImageView> view{};
    std::unique_ptr<Sampler> sampler{};

    [[nodiscard]] auto material_texture(TextureTransform transform = {}) const -> MaterialTexture
    {
        return {.image = view->sampled_index(), .sampler = sampler->bindless_index(), .transform = transform};
    }
};

/// Two colors in a checker of @p size × @p size texels (the first at texel 0, 0).
auto
checker_texels(std::uint32_t size,
               std::array<std::uint8_t, 4> first,
               std::array<std::uint8_t, 4> second) -> std::vector<std::byte>
{
    std::vector<std::byte> texels(std::size_t{size} * size * 4);
    for (std::uint32_t y = 0; y < size; ++y)
    {
        for (std::uint32_t x = 0; x < size; ++x)
        {
            const std::array<std::uint8_t, 4>& color = (x + y) % 2 == 0 ? first : second;
            for (std::uint32_t channel = 0; channel < 4; ++channel)
            {
                texels[(std::size_t{y} * size + x) * 4 + channel] = static_cast<std::byte>(color[channel]);
            }
        }
    }
    return texels;
}

/// Where the ray through pixel (x, y) meets the plane z = @p plane_z (the tests' planes face the camera along z).
auto
pixel_ray_at(const ViewGeometry& geometry,
             std::uint32_t x,
             std::uint32_t y,
             double plane_z) -> Double3
{
    const double device_x = (x + 0.5) / geometry.width * 2.0 - 1.0;
    const double device_y = (y + 0.5) / geometry.height * 2.0 - 1.0;
    const Double3 near_point = geometry.unproject(device_x, device_y, 1.0);
    const Double3 direction = geometry.unproject(device_x, device_y, 0.5) - near_point;
    return near_point + direction * ((plane_z - near_point.z) / direction.z);
}

TEST_P(LightingTest, MaskedMaterialsCutHolesDoubleSidedOnesShowTheirBacksAndTexturesFollowTheirTransforms)
{
    constexpr Extent EXTENT{.width = 320, .height = 180, .depth = 1};
    constexpr std::uint32_t CHECKER = 8;
    const auto texture = [this](std::span<const std::byte> texels, std::uint32_t size, Format format, std::string_view name)
    {
        TestTexture made{};
        made.image = m_device->create_image({.format = format, .extent = {.width = size, .height = size, .depth = 1},
                                             .usage = ImageUsage::SAMPLED | ImageUsage::TRANSFER_DESTINATION, .debug_name = name});
        made.view = m_device->create_image_view({.image = made.image->handle(), .debug_name = name});
        made.sampler = m_device->create_sampler({.magnification_filter = Filter::NEAREST, .minification_filter = Filter::NEAREST,
                                                 .mipmap_mode = SamplerMipmapMode::NEAREST});
        Uploader uploader{*m_device, texels.size() + 4096, 1};
        uploader.begin_frame(0);
        run([&](GraphicsRecorder& recorder) { uploader.upload_image(recorder, *made.image, texels, ResourceState::UNDEFINED, ResourceState::SHADER_SAMPLED_READ); });
        return made;
    };
    // An alpha checker (opaque white and transparent texels) and a color checker (red and blue: exact in sRGB).
    const std::vector<std::byte> alpha_texels = checker_texels(CHECKER, {255, 255, 255, 255}, {255, 255, 255, 0});
    const std::vector<std::byte> color_texels = checker_texels(4, {255, 0, 0, 255}, {0, 0, 255, 255});
    const TestTexture alpha_checker = texture(alpha_texels, CHECKER, Format::R8G8B8A8_SRGB, "test: alpha checker");
    const TestTexture color_checker = texture(color_texels, 4, Format::R8G8B8A8_SRGB, "test: color checker");

    Renderer renderer{*m_device, renderer_description(1)};
    Scene& world = renderer.scene();
    const MeshData plane = plane_mesh(2.0F, 1);
    const MeshData small_plane = plane_mesh(0.4F, 1);
    const MeshData cube = cube_mesh();
    const MeshHandle plane_mesh_handle = world.add_mesh({.vertices = plane.vertices, .indices = plane.indices});
    const MeshHandle small_plane_handle = world.add_mesh({.vertices = small_plane.vertices, .indices = small_plane.indices});
    const MeshHandle cube_handle = world.add_mesh({.vertices = cube.vertices, .indices = cube.indices});
    // Planes made in the xz plane facing +y, turned to face +z (local z becomes world −y) or −z (away from the camera).
    const Quaternion toward_camera{.x = std::numbers::sqrt2_v<float> / 2.0F, .w = std::numbers::sqrt2_v<float> / 2.0F};
    const Quaternion away{.x = -std::numbers::sqrt2_v<float> / 2.0F, .w = std::numbers::sqrt2_v<float> / 2.0F};

    MaterialDescription masked{.alpha_mode = AlphaMode::MASK, .alpha_cutoff = 0.5F};
    masked.textures[std::to_underlying(TextureSlot::BASE_COLOR)] = alpha_checker.material_texture();
    constexpr TextureTransform TRANSFORM{.offset = {.x = 0.1F, .y = 0.3F}, .rotation = 0.5F, .scale = {.x = 2.0F, .y = 1.5F}};
    MaterialDescription transformed{};
    transformed.textures[std::to_underlying(TextureSlot::BASE_COLOR)] = color_checker.material_texture(TRANSFORM);
    const InstanceHandle masked_plane = world.add_instance(
        {.mesh = plane_mesh_handle, .material = world.add_material(masked), .transform = {.translation = WorldPoint{} + Vector3{.x = -1.2F, .y = 1.0F}, .rotation = toward_camera}});
    const InstanceHandle transformed_plane = world.add_instance(
        {.mesh = plane_mesh_handle, .material = world.add_material(transformed), .transform = {.translation = WorldPoint{} + Vector3{.x = 1.2F, .y = 1.0F}, .rotation = toward_camera}});
    const InstanceHandle wall = world.add_instance({.mesh = cube_handle,
                                                    .material = world.add_material({.base_color = {.x = 0.2F, .y = 0.6F, .z = 0.3F, .w = 1.0F}}),
                                                    .transform = {.translation = WorldPoint{} + Vector3{.y = 1.0F, .z = -1.1F}, .scale = {.x = 12.0F, .y = 8.0F, .z = 0.2F}}});
    const InstanceHandle single_back = world.add_instance({.mesh = small_plane_handle,
                                                           .material = world.add_material({.base_color = {.x = 0.9F, .y = 0.9F, .z = 0.2F, .w = 1.0F}}),
                                                           .transform = {.translation = WorldPoint{} + Vector3{.x = -1.2F, .y = 2.2F, .z = 0.5F}, .rotation = away}});
    const InstanceHandle double_back = world.add_instance({.mesh = small_plane_handle,
                                                           .material = world.add_material({.base_color = {.x = 0.9F, .y = 0.9F, .z = 0.2F, .w = 1.0F}, .double_sided = true}),
                                                           .transform = {.translation = WorldPoint{} + Vector3{.x = 1.2F, .y = 2.2F, .z = 0.5F}, .rotation = away}});
    const ViewHandle view = renderer.add_view(lit_view({.y = 1.0F, .z = 3.0F}, {.y = 1.0F}, EXTENT));
    LitRunner runner{*m_device, EXTENT};
    const LitReadback readback = runner.run(renderer, view);
    const ViewGeometry geometry{renderer.view_constants(view)};
    const ViewCounters counters = renderer.counters(view, runner.frame()).value();
    EXPECT_EQ(counters.first_phase_lists[std::to_underlying(AlphaMode::MASK) * 2] + counters.second_phase_lists[2], 1U) << "the masked plane: masked list";
    EXPECT_EQ(counters.first_phase_lists[1] + counters.second_phase_lists[1], 1U) << "the double-sided plane: double-sided list";

    const auto slot_plus_one = [&world](InstanceHandle instance) { return world.slot(instance) + 1; };
    std::size_t holes = 0;
    std::size_t solid = 0;
    std::size_t texels = 0;
    std::size_t backs = 0;
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const std::size_t pixel = readback.pixel(x, y);
            const std::uint32_t shown = readback.visibility[pixel * 2];
            const Double3 at_planes = pixel_ray_at(geometry, x, y, 0.0);
            // The planes' texture coordinates: u along x, v down the plane (local z = −(world y − 1)).
            const double v = (2.0 - at_planes.y) / 2.0;
            if (std::abs(at_planes.x + 1.2) < 1.0 && std::abs(at_planes.y - 1.0) < 1.0)
            {
                const double u = (at_planes.x + 1.2) / 2.0 + 0.5;
                const double texel_u = u * CHECKER;
                const double texel_v = v * CHECKER;
                if (std::min({texel_u - std::floor(texel_u), std::ceil(texel_u) - texel_u, texel_v - std::floor(texel_v), std::ceil(texel_v) - texel_v}) < 0.05)
                {
                    continue; // on a texel boundary
                }
                const bool opaque = (static_cast<std::uint32_t>(texel_u) + static_cast<std::uint32_t>(texel_v)) % 2 == 0;
                EXPECT_EQ(shown, opaque ? slot_plus_one(masked_plane) : slot_plus_one(wall)) << "masked plane, pixel " << x << ", " << y;
                (opaque ? solid : holes) += 1;
            }
            else if (std::abs(at_planes.x - 1.2) < 1.0 && std::abs(at_planes.y - 1.0) < 1.0)
            {
                const double u = (at_planes.x - 1.2) / 2.0 + 0.5;
                const double cosine = std::cos(static_cast<double>(TRANSFORM.rotation));
                const double sine = std::sin(static_cast<double>(TRANSFORM.rotation));
                const double transformed_u = cosine * TRANSFORM.scale.x * u + sine * TRANSFORM.scale.y * v + TRANSFORM.offset.x;
                const double transformed_v = -sine * TRANSFORM.scale.x * u + cosine * TRANSFORM.scale.y * v + TRANSFORM.offset.y;
                const double texel_u = transformed_u * 4.0;
                const double texel_v = transformed_v * 4.0;
                if (std::min({texel_u - std::floor(texel_u), std::ceil(texel_u) - texel_u, texel_v - std::floor(texel_v), std::ceil(texel_v) - texel_v}) < 0.05)
                {
                    continue;
                }
                ASSERT_EQ(shown, slot_plus_one(transformed_plane));
                const auto wrap = [](double coordinate) { return static_cast<std::int64_t>(std::floor(coordinate)) & 3; };
                const bool red = (wrap(texel_u) + wrap(texel_v)) % 2 == 0;
                EXPECT_EQ(readback.base_color[pixel * 4], red ? 255 : 0) << "transformed texture, pixel " << x << ", " << y;
                EXPECT_EQ(readback.base_color[pixel * 4 + 2], red ? 0 : 255) << "transformed texture, pixel " << x << ", " << y;
                ++texels;
            }
            // The small planes facing away: 0.4 m squares at z = 0.5, y = 2.2, x = ±1.2.
            const Double3 at_backs = pixel_ray_at(geometry, x, y, 0.5);
            if (std::abs(at_backs.y - 2.2) < 0.18 && std::abs(std::abs(at_backs.x) - 1.2) < 0.18)
            {
                if (at_backs.x < 0.0)
                {
                    EXPECT_NE(shown, slot_plus_one(single_back)) << "a single-sided plane seen from behind, pixel " << x << ", " << y;
                }
                else
                {
                    EXPECT_EQ(shown, slot_plus_one(double_back)) << "a double-sided plane seen from behind, pixel " << x << ", " << y;
                    EXPECT_GT(readback.normal[pixel * 4 + 2], 0.99F) << "its normal faces the camera, pixel " << x << ", " << y;
                    ++backs;
                }
            }
        }
    }
    EXPECT_GT(holes, 1000U);
    EXPECT_GT(solid, 1000U);
    EXPECT_GT(texels, 2000U);
    EXPECT_GT(backs, 100U);
    std::println("masked: {} hole pixels, {} opaque; {} transformed texels; {} double-sided back pixels", holes, solid, texels, backs);
    expect_reference_picture(readback, "cutouts", GetParam());
}

TEST_P(LightingTest, TheMaterialAndLightPicturesMatchTheirReferences)
{
    constexpr Extent EXTENT{.width = 480, .height = 270, .depth = 1};
    // The material spheres under every punctual kind.
    {
        Renderer renderer{*m_device, renderer_description(1)};
        ShadingScene scene{};
        scene.build(renderer.scene());
        const ViewHandle view = renderer.add_view(lit_view({.x = 0.3F, .y = 3.0F, .z = 4.0F}, {.y = 0.6F, .z = -4.0F}, EXTENT));
        LitRunner runner{*m_device, EXTENT};
        expect_reference_picture(runner.run(renderer, view), "materials", GetParam());
    }
    // Area lights (a tube, a rectangle, a disk, a sphere) and a spot shaped by a photometric profile, in a dark room.
    {
        Renderer renderer{*m_device, renderer_description(1)};
        Scene& world = renderer.scene();
        ShadingScene scene{};
        scene.build(world, false);
        const IesProfileHandle profile = world.add_ies_profile(test_profile());
        (void)world.add_light({.kind = LightKind::TUBE, .position = WorldPoint{} + Vector3{.x = -3.0F, .y = 1.8F, .z = -2.0F}, .axis = {.x = 1.0F},
                               .color = {.x = 1.0F, .y = 0.5F, .z = 0.3F}, .intensity = 400.0F, .radius = 0.03F, .length = 1.2F});
        (void)world.add_light({.kind = LightKind::RECTANGLE, .position = WorldPoint{} + Vector3{.x = 0.0F, .y = 2.6F, .z = -4.2F}, .direction = {.y = -1.0F},
                               .axis = {.x = 1.0F}, .color = {.x = 0.6F, .y = 0.8F, .z = 1.0F}, .intensity = 60.0F, .width = 1.6F, .height = 0.6F});
        (void)world.add_light({.kind = LightKind::DISK, .position = WorldPoint{} + Vector3{.x = 3.0F, .y = 1.6F, .z = -2.5F},
                               .direction = normalized(Vector3{.x = -0.4F, .y = -1.0F, .z = -0.2F}), .color = {.x = 0.5F, .y = 1.0F, .z = 0.5F},
                               .intensity = 120.0F, .radius = 0.25F});
        (void)world.add_light({.kind = LightKind::POINT, .position = WorldPoint{} + Vector3{.x = 1.5F, .y = 0.9F, .z = -1.2F},
                               .color = {.x = 1.0F, .y = 0.9F, .z = 0.6F}, .intensity = 1.5F, .radius = 0.1F});
        (void)world.add_light({.kind = LightKind::SPOT, .position = WorldPoint{} + Vector3{.x = -1.0F, .y = 3.5F, .z = -5.0F}, .direction = {.y = -1.0F},
                               .axis = {.x = 1.0F}, .intensity = 12.0F, .inner_cone_angle = 0.4F, .outer_cone_angle = 0.8F, .ies_profile = profile});
        ViewDescription description = lit_view({.x = 0.3F, .y = 3.0F, .z = 4.0F}, {.y = 0.6F, .z = -4.0F}, EXTENT);
        description.ambient = {.x = 0.02F, .y = 0.02F, .z = 0.025F};
        description.background = {.x = 0.01F, .y = 0.01F, .z = 0.015F};
        const ViewHandle view = renderer.add_view(description);
        LitRunner runner{*m_device, EXTENT};
        expect_reference_picture(runner.run(renderer, view), "lights", GetParam());
    }
}

} // namespace
