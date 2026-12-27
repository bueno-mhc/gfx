// The lighting tests' read-back of one view (its color, depth, G-buffer, visibility, clusters, tiles, DFG table and output) and a
// runner of frames for one renderer and one view: shared by the lighting and shadow tests.
#pragma once

#include "renderer_test_support.hpp"

namespace gfx::tests::renderer_lit
{

using namespace gfx::tests::renderer_gpu;

inline constexpr std::uint32_t LIT_CLUSTER_COUNT = RENDERER_CLUSTER_COLUMNS * RENDERER_CLUSTER_ROWS * RENDERER_CLUSTER_SLICES;

inline auto
lit_half_to_float(std::uint16_t bits) -> float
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
    std::vector<std::uint32_t> clusters{};    // (LIT_CLUSTER_COUNT + 1) lists of RENDERER_CLUSTER_WORDS
    std::vector<std::uint32_t> tiles{};       // header, then the tile lists
    std::vector<float> dfg{};                 // RGBA per entry, RENDERER_DFG_SIZE²
    std::vector<std::uint32_t> extension{};   // four words per pixel: the material extensions (empty: the view had none)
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
        m_clusters = buffer(std::uint64_t{LIT_CLUSTER_COUNT + 1} * RENDERER_CLUSTER_WORDS * 4, "test: clusters");
        m_tiles = buffer((RENDERER_TILE_HEADER_WORDS + RENDERER_SHADING_MODELS * tiles) * 4, "test: tiles");
        m_dfg = buffer(std::uint64_t{RENDERER_DFG_SIZE} * RENDERER_DFG_SIZE * 8, "test: DFG table");
        m_extension = buffer(pixels * 16, "test: material extensions");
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
            std::array<Copy, 10> images{};
            GraphBuffer clusters{};
            GraphBuffer clusters_copy{};
            GraphBuffer tiles{};
            GraphBuffer tiles_copy{};
            std::uint64_t clusters_size{0};
            std::uint64_t tiles_size{0};
        };
        m_extension_read = outputs.material_extensions.is_valid();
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
                if (outputs.material_extensions.is_valid())
                {
                    pass.read(outputs.material_extensions, ResourceState::TRANSFER_SOURCE);
                    data.images[images.size()] = {.source = outputs.material_extensions,
                                                  .destination = pass.write(import(*m_extension), ResourceState::TRANSFER_DESTINATION),
                                                  .extent = m_extent};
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
                    if (!copy.source.is_valid())
                    {
                        continue;
                    }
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
                values[index] = lit_half_to_float(bits);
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
        if (m_extension_read)
        {
            copy(*m_extension, readback.extension, pixels * 4);
        }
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
    std::unique_ptr<Buffer> m_extension{};
    bool m_extension_read{false};
};

/// Copies a one-layer texture of the frame's graph (level 0) into a host buffer.
class ImageReader
{
public:
    ImageReader(Device& device,
                Extent extent,
                std::uint32_t texel_bytes)
        : m_extent{extent}
        , m_buffer{device.create_buffer({.size = std::uint64_t{extent.width} * extent.height * texel_bytes,
                                         .usage = BufferUsage::TRANSFER_DESTINATION,
                                         .location = MemoryLocation::HOST_READBACK,
                                         .bindless = false,
                                         .debug_name = "test: image read back"})}
    {
    }

    void declare(RenderGraph& graph,
                 GraphTexture texture)
    {
        ImportedBuffer imported = ImportedBuffer::of(*m_buffer);
        imported.initial_state = ResourceState::UNDEFINED;
        imported.final_state = ResourceState::HOST_READ;
        const GraphBuffer buffer = graph.import_buffer(imported);
        struct Read
        {
            GraphTexture texture{};
            GraphBuffer buffer{};
        };
        graph.add_transfer_pass<Read>(
            "test: image read back",
            [&](PassBuilder& pass, Read& data)
            {
                data.texture = texture;
                pass.read(texture, ResourceState::TRANSFER_SOURCE);
                data.buffer = pass.write(buffer, ResourceState::TRANSFER_DESTINATION);
            },
            [extent = m_extent](const Read& data, PassContext& context, TransferRecorder& recorder)
            {
                const std::array region{BufferImageCopyRegion{.image_extent = extent}};
                recorder.copy_image_to_buffer(context.image(data.texture), ImageLayout::TRANSFER_SOURCE, context.buffer(data.buffer), region);
            });
    }

    [[nodiscard]] auto floats() const -> std::vector<float>
    {
        m_buffer->invalidate_mapped_range();
        const std::span<const std::byte> bytes = m_buffer->mapped_memory();
        std::vector<float> values(bytes.size() / 4);
        std::memcpy(values.data(), bytes.data(), values.size() * 4);
        return values;
    }

    [[nodiscard]] auto halves() const -> std::vector<float>
    {
        m_buffer->invalidate_mapped_range();
        const std::span<const std::byte> bytes = m_buffer->mapped_memory();
        std::vector<float> values(bytes.size() / 2);
        for (std::size_t index = 0; index < values.size(); ++index)
        {
            std::uint16_t bits = 0;
            std::memcpy(&bits, bytes.data() + index * 2, 2);
            values[index] = lit_half_to_float(bits);
        }
        return values;
    }

    [[nodiscard]] auto words() const -> std::vector<std::uint32_t>
    {
        m_buffer->invalidate_mapped_range();
        const std::span<const std::byte> bytes = m_buffer->mapped_memory();
        std::vector<std::uint32_t> values(bytes.size() / 4);
        std::memcpy(values.data(), bytes.data(), values.size() * 4);
        return values;
    }

    [[nodiscard]] auto bytes() const -> std::vector<std::byte>
    {
        m_buffer->invalidate_mapped_range();
        const std::span<const std::byte> bytes = m_buffer->mapped_memory();
        return {bytes.begin(), bytes.end()};
    }

private:
    Extent m_extent{};
    std::unique_ptr<Buffer> m_buffer{};
};

/// Runs frames of a renderer, letting the caller declare its read-backs after the renderer's passes, and waits for each.
class GraphRunner
{
public:
    GraphRunner(Device& device,
                Extent reference)
        : m_graph{device, {.frames_in_flight = 2, .reference_extent = reference, .debug_name = "renderer test graph"}}
    {
    }

    ~GraphRunner()
    {
        m_graph.wait_idle();
    }

    GraphRunner(const GraphRunner&) = delete;
    auto operator=(const GraphRunner&) -> GraphRunner& = delete;

    /// Declares and runs the next frame; @p reads(graph) declares the read-backs. Returns the frame.
    template<class Reads>
    auto run(Renderer& renderer,
             Reads&& reads) -> std::uint64_t
    {
        ++m_frame;
        m_graph.begin_frame(m_frame);
        renderer.declare(m_graph);
        std::forward<Reads>(reads)(m_graph);
        m_graph.execute();
        m_graph.wait_idle();
        return m_frame;
    }

    /// Runs @p frames frames without read-backs.
    void run_frames(Renderer& renderer,
                    std::uint32_t frames)
    {
        for (std::uint32_t frame = 0; frame < frames; ++frame)
        {
            (void)run(renderer, [](RenderGraph&) {});
        }
    }

    [[nodiscard]] auto graph() noexcept -> RenderGraph&
    {
        return m_graph;
    }

private:
    RenderGraph m_graph;
    std::uint64_t m_frame{0};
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

    /// The graph the frames ran in (its pass timings).
    [[nodiscard]] auto graph() noexcept -> RenderGraph&
    {
        return m_graph;
    }

private:
    RenderGraph m_graph;
    LitReader m_reader;
    std::uint64_t m_frame{0};
};

} // namespace gfx::tests::renderer_lit
