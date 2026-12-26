// The virtualized-geometry tests' cooking and streaming (render-design.md R8): toruses cooked by gfx::asset_import, their page data in
// a mounted pack, a GraphicsGpuSink, a GeometryPageProvider and gfx::renderer_assets's GeometryPageSource, and frames of a renderer
// drawing them. Include after <gtest/gtest.h> and renderer_test_support.hpp.
#pragma once

import gfx.assets.import;
import gfx.renderer.assets;
import gfx.tests.assets_support;

namespace gfx::tests::renderer_geometry
{

using namespace gfx::tests::renderer_gpu;
namespace assets = gfx::assets;
using gfx::renderer_assets::GeometryPageSource;

constexpr Extent EXTENT{.width = 240, .height = 135, .depth = 1};

/// Cooked as the asset tests cook: small clusters and pages, so a few thousand triangles make several levels and many pages.
constexpr assets::GeometryCookSettings SMALL{.cluster_triangles = 64, .page_bytes = 16U * 1024U};
constexpr std::uint32_t SLOT_BYTES = 16U * 1024U;
constexpr std::uint32_t CANDIDATES = 1U << 14U;

/// How long the tests run frames waiting for pages (reads run on the IO backend's threads: wait by time, not by frames).
constexpr std::chrono::seconds STREAMING_TIME_LIMIT{60};

inline auto
test_name() -> std::string
{
    const testing::TestInfo* information = testing::UnitTest::GetInstance()->current_test_info();
    std::string name = std::format("renderer_{}_{}", information->test_suite_name(), information->name());
    std::ranges::replace(name, '/', '_');
    return name;
}

inline auto
utf8(const std::filesystem::path& path) -> std::string
{
    const std::u8string text = path.generic_u8string();
    return std::string{text.begin(), text.end()};
}

/// A torus around the y axis (major radius @p major, tube radius @p minor), counter-clockwise seen from outside.
struct SourceMesh
{
    std::vector<std::array<float, 3>> positions{};
    std::vector<std::array<float, 3>> normals{};
    std::vector<std::array<float, 2>> uvs{};
    std::vector<std::uint32_t> indices{};
};

inline auto
torus(std::uint32_t around,
      std::uint32_t tube,
      float major,
      float minor) -> SourceMesh
{
    SourceMesh mesh;
    constexpr float TAU = 6.283185307179586F;
    for (std::uint32_t i = 0; i <= around; ++i)
    {
        const float u = static_cast<float>(i % around) / static_cast<float>(around) * TAU;
        for (std::uint32_t j = 0; j <= tube; ++j)
        {
            const float v = static_cast<float>(j % tube) / static_cast<float>(tube) * TAU;
            const std::array<float, 3> normal{std::cos(u) * std::cos(v), std::sin(v), std::sin(u) * std::cos(v)};
            mesh.positions.push_back({std::cos(u) * major + normal[0] * minor, normal[1] * minor, std::sin(u) * major + normal[2] * minor});
            mesh.normals.push_back(normal);
            mesh.uvs.push_back({static_cast<float>(i) / static_cast<float>(around), static_cast<float>(j) / static_cast<float>(tube)});
        }
    }
    for (std::uint32_t i = 0; i < around; ++i)
    {
        for (std::uint32_t j = 0; j < tube; ++j)
        {
            const std::uint32_t a = i * (tube + 1) + j;
            const std::uint32_t b = (i + 1) * (tube + 1) + j;
            mesh.indices.insert(mesh.indices.end(), {a, a + 1, b, b, a + 1, b + 1});
        }
    }
    return mesh;
}

/// A cooked geometry and where the provider streams it.
struct Cooked
{
    std::vector<std::byte> head{};
    std::vector<std::byte> pages{};
    assets::GeometryView view{};
    assets::GeometryHandle handle{};
    std::uint32_t index = 0;
};

inline auto
cook(std::uint32_t number,
     const SourceMesh& mesh) -> std::unique_ptr<Cooked>
{
    auto cooked = std::make_unique<Cooked>();
    const std::array sources{assets::GeometryMeshSource{.positions = mesh.positions, .normals = mesh.normals, .uvs = mesh.uvs, .indices = mesh.indices}};
    std::expected<assets::CookedGeometry, assets::ImportError> result =
        assets::cook_geometry(sources, SMALL, assets::AssetKey{.guid = gfx::tests::guid(2 * number + 1, 0x8E5), .variant = 0});
    if (!result)
    {
        ADD_FAILURE() << result.error().message;
        return cooked;
    }
    cooked->head = std::move(result->head);
    cooked->pages = std::move(result->pages);
    std::expected<assets::GeometryView, assets::AssetError> view = assets::GeometryView::parse(cooked->head);
    if (!view)
    {
        ADD_FAILURE() << view.error().message;
        return cooked;
    }
    cooked->view = *view;
    return cooked;
}

/// The renderer's candidates read back: (instance slot, cluster) of each, and their count.
struct Candidates
{
    std::uint32_t count = 0;
    std::multiset<std::pair<std::uint32_t, std::uint32_t>> clusters{};
};

/// Copies a view's candidates into host memory each frame (two sets: frames in flight).
class CandidateReader
{
public:
    CandidateReader(Device& device,
                    std::uint32_t capacity)
        : m_capacity{capacity}
    {
        for (std::unique_ptr<Buffer>& buffer : m_buffers)
        {
            buffer = device.create_buffer({.size = (std::uint64_t{RENDERER_CANDIDATE_HEADER_WORDS} + std::uint64_t{capacity} * RENDERER_GEOMETRY_CLUSTER_WORDS) * 4,
                                           .usage = BufferUsage::TRANSFER_DESTINATION,
                                           .location = MemoryLocation::HOST_READBACK,
                                           .bindless = false,
                                           .debug_name = "test: candidates"});
        }
    }

    void declare(RenderGraph& graph,
                 const ViewOutputs& outputs)
    {
        ASSERT_TRUE(outputs.geometry_candidates.is_valid());
        Buffer& buffer = *m_buffers[graph.frame() % m_buffers.size()];
        ImportedBuffer imported = ImportedBuffer::of(buffer);
        imported.initial_state = ResourceState::UNDEFINED;
        imported.final_state = ResourceState::HOST_READ;
        const GraphBuffer destination = graph.import_buffer(imported);
        struct Copy
        {
            GraphBuffer source{};
            GraphBuffer destination{};
        };
        graph.add_transfer_pass<Copy>(
            "test: copy the candidates",
            [&](PassBuilder& pass, Copy& data)
            {
                data.source = outputs.geometry_candidates;
                pass.read(outputs.geometry_candidates, ResourceState::TRANSFER_SOURCE);
                data.destination = pass.write(destination, ResourceState::TRANSFER_DESTINATION);
            },
            [size = buffer.size()](const Copy& data, PassContext& context, TransferRecorder& recorder)
            {
                const std::array regions{BufferCopyRegion{.size = size}};
                recorder.copy_buffer(context.buffer(data.source), context.buffer(data.destination), regions);
            });
    }

    /// Frame @p frame's candidates of geometry @p geometry (after its GPU work), clusters from their identity.
    [[nodiscard]] auto read(std::uint64_t frame,
                            std::uint32_t geometry) const -> Candidates
    {
        Buffer& buffer = *m_buffers[frame % m_buffers.size()];
        buffer.invalidate_mapped_range();
        std::vector<std::uint32_t> words(buffer.size() / 4);
        std::memcpy(words.data(), buffer.mapped_memory().data(), words.size() * 4);
        Candidates candidates{.count = words[0]};
        for (std::uint32_t index = 0; index < std::min(words[0], m_capacity); ++index)
        {
            const std::size_t word = RENDERER_CANDIDATE_HEADER_WORDS + std::size_t{index} * RENDERER_GEOMETRY_CLUSTER_WORDS;
            const std::uint32_t identity = words[word + 6];
            candidates.clusters.insert({words[word], identity ^ (geometry * 0x9E3779B1U)});
        }
        return candidates;
    }

private:
    std::uint32_t m_capacity = 0;
    std::array<std::unique_ptr<Buffer>, 2> m_buffers{};
};

/// The fixture: the renderer's fixture, plus an IO backend, a file system with the cooked page data, the sink, the provider and the
/// source.
class GeometryRendererTest : public RendererGpuTest
{
protected:
    void release_device_objects() override
    {
        m_source.reset();
        m_provider.reset();
        m_sink.reset();
    }

    /// Writes the page data of @p geometries into a pack, mounts it, and makes the sink, a provider of @p slots slots and the source
    ///  (writing its feedback into @p feedback, else into its own).
    void stream(std::span<Cooked* const> geometries,
                std::uint32_t slots,
                gfx::renderer_assets::StreamingFeedback* feedback = nullptr)
    {
        m_scratch = std::make_unique<gfx::tests::ScratchDirectory>(test_name());
        const std::filesystem::path path = m_scratch->path() / "geometry.gfxpack";
        {
            assets::PackWriter writer{path};
            for (const Cooked* cooked : geometries)
            {
                writer.add(assets::PackEntryDescription{.guid = cooked->view.pages().guid,
                                                        .variant = cooked->view.pages().variant,
                                                        .type = assets::AssetTypeId::from_name(assets::GEOMETRY_PAGES_TYPE_NAME),
                                                        .version = assets::GEOMETRY_FORMAT_VERSION,
                                                        .compression = assets::CompressionKind::NONE,
                                                        .bytes = cooked->pages});
            }
            static_cast<void>(writer.finish());
        }
        ASSERT_TRUE(m_filesystem.mount({.path = utf8(path), .access = assets::MountAccess::MAPPED}));
        m_sink = std::make_unique<assets::GraphicsGpuSink>(
            assets::GraphicsGpuSinkDescription{.device = m_device.get(), .queue_type = QueueType::TRANSFER, .frames_in_flight = 2});
        m_provider = std::make_unique<assets::GeometryPageProvider>(assets::GeometryPageProviderDescription{.filesystem = &m_filesystem,
                                                                                                           .sink = m_sink.get(),
                                                                                                           .slot_bytes = SLOT_BYTES,
                                                                                                           .slots = slots,
                                                                                                           .maximum_geometries = 4,
                                                                                                           .page_table_entries = 4096,
                                                                                                           .loads_in_flight = 16,
                                                                                                           .loads_per_frame = 16,
                                                                                                           .name = "test geometry"});
        m_source = std::make_unique<GeometryPageSource>(*m_device, gfx::renderer_assets::GeometryPageSourceDescription{
                                                                       .provider = m_provider.get(), .sink = m_sink.get(), .frames_in_flight = 2,
                                                                       .feedback = feedback});
        for (Cooked* cooked : geometries)
        {
            const std::expected<assets::GeometryHandle, assets::AssetError> handle = m_source->add_geometry(cooked->view);
            ASSERT_TRUE(handle) << handle.error().message;
            cooked->handle = *handle;
            cooked->index = m_provider->information(*handle)->index;
        }
    }

    [[nodiscard]] static auto description() -> RendererDescription
    {
        RendererDescription made = renderer_description(4);
        made.maximum_geometry_candidates = CANDIDATES;
        made.cluster_triangles = SMALL.cluster_triangles;
        return made;
    }

    /// One frame: the provider fed and updated, the renderer declared, the readers' copies, executed after the sink's uploads, waited
    /// for. Returns the frame and, in @p words, the page-table copy the frame's selections read.
    auto frame(RenderGraph& graph,
               Renderer& renderer,
               std::span<const std::pair<ViewHandle, ViewReader*>> reads,
               std::span<const std::pair<ViewHandle, CandidateReader*>> candidates = {},
               std::vector<std::uint32_t>* words = nullptr) -> std::uint64_t
    {
        ++m_frame;
        graph.begin_frame(m_frame);
        m_source->update(graph);
        if (m_texture_source != nullptr)
        {
            m_texture_source->update(graph);
        }
        if (words != nullptr)
        {
            const std::span<const std::uint32_t> copy = m_provider->copy_words(m_provider->current_copy());
            words->assign(copy.begin(), copy.end());
        }
        renderer.declare(graph);
        for (const auto& [view, reader] : reads)
        {
            reader->declare(graph, renderer.outputs(view));
        }
        for (const auto& [view, reader] : candidates)
        {
            reader->declare(graph, renderer.outputs(view));
        }
        const std::array waits{m_sink->submissions_wait()};
        graph.execute({.waits = waits});
        graph.wait_idle();
        return m_frame;
    }

    /// Whether the last update loaded, uploaded and missed nothing (what the views want is resident).
    [[nodiscard]] auto settled() const -> bool
    {
        const assets::GeometryStreamingStatistics& statistics = m_provider->statistics();
        return statistics.loads_started == 0 && statistics.pages_uploaded == 0 && statistics.misses == 0 && statistics.uploads_waiting == 0 &&
               m_provider->state(m_first) == assets::GeometryState::READY;
    }

    assets::ThreadPoolIoBackend m_io{2};
    assets::VirtualFilesystem m_filesystem{m_io};
    std::unique_ptr<gfx::tests::ScratchDirectory> m_scratch{};
    std::unique_ptr<assets::GraphicsGpuSink> m_sink{};
    std::unique_ptr<assets::GeometryPageProvider> m_provider{};
    std::unique_ptr<GeometryPageSource> m_source{};
    gfx::renderer_assets::TexturePageSource* m_texture_source{nullptr}; // updated by frame() after the geometry, when set
    assets::GeometryHandle m_first{};
    std::uint64_t m_frame{0};
};

/// The tests' camera (positions kept positive and exactly representable: the renderer's origin is then 0 and the relative positions
/// the GPU sees are the CPU's).
inline auto
camera_view(Vector3 eye,
            Vector3 target,
            CullingMode culling = CullingMode::FRUSTUM_AND_OCCLUSION,
            DebugView debug_view = DebugView::SHADED,
            float pixel_error = DEFAULT_GEOMETRY_PIXEL_ERROR) -> ViewDescription
{
    return {.camera = test_camera(eye, target, static_cast<float>(EXTENT.width) / static_cast<float>(EXTENT.height)),
            .extent = EXTENT,
            .debug_view = debug_view,
            .culling = culling,
            .geometry_pixel_error = pixel_error,
            .debug_name = "test view"};
}


} // namespace gfx::tests::renderer_geometry
