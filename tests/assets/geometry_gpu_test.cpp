// Virtualized geometry on the GPU (AM7.3), on every GPU of the machine with the Vulkan validation layers: a
// GeometryPageProvider streaming into a GraphicsGpuSink (copies on the transfer queue) and a traversal through
// gfx/assets/geometry.glsl (shaders/geometry_traversal.comp: hierarchy levels, groups, clusters, pass by pass with indirect
// dispatches) — the clusters it draws are exactly the CPU's (select_geometry_clusters()) for the same view and residency, also
// from views placed on groups' decision boundaries; the triangles it reads from the pool are the CPU's decoded positions and
// close every edge (watertight); the pages it reports, once each, are the CPU's (select_geometry_groups()), and given back to
// the provider they stream the view's pages in until the cut is the one every page resident gives; the provider's bias,
// raised under pressure, is followed. A measurement (AM7.4, docs/PERFORMANCE.md): the traversal of the same torus cooked with
// 2-, 4- and 8-wide hierarchies, timed by GPU timestamps.
#include "vulkan_test.hpp"

import std;
import gfx;
import gfx.core.binary;
import gfx.assets.graphics;
import gfx.assets.import;
import gfx.tests.assets_support;
import gfx.tests.geometry_shaders;

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::guid;
using gfx::tests::ScratchDirectory;

/// The test's name, for scratch directories.
auto
test_name() -> std::string
{
    const testing::TestInfo* information = testing::UnitTest::GetInstance()->current_test_info();
    std::string name = std::format("{}_{}", information->test_suite_name(), information->name());
    std::ranges::replace(name, '/', '_');
    return name;
}

/// UTF-8 text of @p path ('/' separators).
auto
utf8(const std::filesystem::path& path) -> std::string
{
    const std::u8string text = path.generic_u8string();
    return std::string{text.begin(), text.end()};
}

/// A mesh to cook.
struct SourceMesh
{
    std::vector<std::array<float, 3>> positions{};
    std::vector<std::array<float, 3>> normals{};
    std::vector<std::array<float, 2>> uvs{};
    std::vector<std::uint32_t> indices{};
};

/// A torus around Y (radii @p major and @p minor) of @p around × @p tube quads, centered at @p center.
auto
torus(std::uint32_t around,
      std::uint32_t tube,
      float major = 1.0F,
      float minor = 0.35F,
      std::array<float, 3> center = {}) -> SourceMesh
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
            mesh.positions.push_back({center[0] + std::cos(u) * major + normal[0] * minor, center[1] + normal[1] * minor,
                                      center[2] + std::sin(u) * major + normal[2] * minor});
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

/// Small clusters and pages: a few thousand triangles make several levels and many pages.
constexpr GeometryCookSettings SMALL{.cluster_triangles = 64, .page_bytes = 16U * 1024U};

/// Bytes of the tests' pool slots.
constexpr std::uint32_t SLOT_BYTES = 16U * 1024U;

/// How long the tests update the provider while waiting for pages and page-table copies (see update_until()).
constexpr std::chrono::seconds UPDATE_TIME_LIMIT{60};

/// A geometry of the tests: cooked, its pages decoded (what slots must hold), its index in the page table.
struct Streamed
{
    std::vector<std::byte> head{};
    std::vector<std::byte> pages{};
    GeometryView view{};
    std::vector<std::vector<std::byte>> decoded{};
    GeometryHandle handle{};
    std::uint32_t index = 0;
};

/// @p mesh cooked with @p settings as geometry number @p number (its page data's GUID from it).
auto
cook(std::uint32_t number,
     const SourceMesh& mesh,
     const GeometryCookSettings& settings = SMALL) -> std::unique_ptr<Streamed>
{
    auto streamed = std::make_unique<Streamed>();
    const std::array sources{GeometryMeshSource{.positions = mesh.positions, .normals = mesh.normals, .uvs = mesh.uvs, .indices = mesh.indices}};
    std::expected<CookedGeometry, ImportError> cooked = cook_geometry(sources, settings, AssetKey{.guid = guid(2 * number + 1, 0x6E3), .variant = 0});
    if (!cooked)
    {
        ADD_FAILURE() << cooked.error().message;
        return streamed;
    }
    streamed->head = std::move(cooked->head);
    streamed->pages = std::move(cooked->pages);
    std::expected<GeometryView, AssetError> view = GeometryView::parse(streamed->head);
    if (!view)
    {
        ADD_FAILURE() << view.error().message;
        return streamed;
    }
    streamed->view = *view;
    MemoryGeometryPageReader reader{streamed->pages};
    for (std::uint32_t page = 0; page < streamed->view.page_count(); ++page)
    {
        std::expected<std::vector<std::byte>, AssetError> decoded = decode_geometry_page(streamed->view, reader, page);
        if (!decoded)
        {
            ADD_FAILURE() << "page " << page << ": " << decoded.error().message;
            streamed->decoded.emplace_back();
            continue;
        }
        streamed->decoded.push_back(std::move(*decoded));
    }
    return streamed;
}

/// The page data of @p geometries written into a pack and mounted.
void
pack(const std::filesystem::path& path,
     std::span<const Streamed* const> geometries,
     VirtualFilesystem& filesystem)
{
    {
        PackWriter writer{path};
        for (const Streamed* streamed : geometries)
        {
            writer.add(PackEntryDescription{.guid = streamed->view.pages().guid,
                                            .variant = streamed->view.pages().variant,
                                            .type = AssetTypeId::from_name(GEOMETRY_PAGES_TYPE_NAME),
                                            .version = GEOMETRY_FORMAT_VERSION,
                                            .compression = CompressionKind::NONE,
                                            .bytes = streamed->pages});
        }
        static_cast<void>(writer.finish());
    }
    ASSERT_TRUE(filesystem.mount({.path = utf8(path), .access = MountAccess::MAPPED}));
}

/// A triangle as positions.
using Triangle = std::array<std::array<float, 3>, 3>;

/// Whether two triangles hold the same bits.
auto
same_bits(const Triangle& first,
          const Triangle& second) -> bool
{
    return std::bit_cast<std::array<std::uint32_t, 9>>(first) == std::bit_cast<std::array<std::uint32_t, 9>>(second);
}

/// Cluster @p cluster's triangles as the CPU decodes them (the page's decoded bytes).
auto
cpu_triangles(const Streamed& streamed,
              std::uint32_t cluster) -> std::vector<Triangle>
{
    const GeometryView& view = streamed.view;
    const std::uint32_t page = view.group(view.cluster(cluster).group).page;
    const GeometryPage record = view.page(page);
    const std::span<const std::byte> decoded = streamed.decoded[page];
    const std::uint32_t stride = view.vertex_stride();
    const GeometryPageLayout layout =
        geometry_page_layout(record.cluster_count, load_little_endian<std::uint32_t>(decoded, 4), load_little_endian<std::uint32_t>(decoded, 8), stride);
    const std::size_t table = layout.clusters + std::size_t{cluster - record.first_cluster} * GEOMETRY_DECODED_CLUSTER_BYTES;
    const auto first_vertex = load_little_endian<std::uint32_t>(decoded, table);
    const auto first_triangle = load_little_endian<std::uint32_t>(decoded, table + 8);
    const auto count = load_little_endian<std::uint32_t>(decoded, table + 12);
    std::vector<Triangle> triangles;
    for (std::uint32_t triangle = first_triangle; triangle < first_triangle + count; ++triangle)
    {
        const auto word = load_little_endian<std::uint32_t>(decoded, layout.triangles + std::size_t{triangle} * 4U);
        Triangle corners{};
        for (std::uint32_t corner = 0; corner < 3; ++corner)
        {
            const std::size_t vertex = layout.vertices + (std::size_t{first_vertex} + ((word >> (8U * corner)) & 0xFFU)) * stride;
            corners[corner] = {load_little_endian<float>(decoded, vertex), load_little_endian<float>(decoded, vertex + 4), load_little_endian<float>(decoded, vertex + 8)};
        }
        triangles.push_back(corners);
    }
    return triangles;
}

/// The directed edges of @p triangles not matched by a reverse edge (on the positions' bits).
auto
unmatched_edges(std::span<const Triangle> triangles) -> std::size_t
{
    using Key = std::array<std::uint32_t, 3>;
    const auto key_of = [](const std::array<float, 3>& position) -> Key
    { return {std::bit_cast<std::uint32_t>(position[0]), std::bit_cast<std::uint32_t>(position[1]), std::bit_cast<std::uint32_t>(position[2])}; };
    std::map<std::pair<Key, Key>, std::int64_t> balance;
    for (const Triangle& triangle : triangles)
    {
        for (std::size_t corner = 0; corner < 3; ++corner)
        {
            const Key from = key_of(triangle[corner]);
            const Key to = key_of(triangle[(corner + 1) % 3]);
            ++balance[{from, to}];
            --balance[{to, from}];
        }
    }
    std::size_t unmatched = 0;
    for (const auto& [edge, count] : balance)
    {
        unmatched += count > 0 ? static_cast<std::size_t>(count) : 0;
    }
    return unmatched;
}

/// A view at @p camera with a threshold of @p pixels on 1080 lines.
auto
view_at(std::array<float, 3> camera,
        float pixels = 1.0F) -> GeometryLodView
{
    return GeometryLodView{.camera = camera, .lod_scale = geometry_lod_scale(1.5F, 1080.0F, pixels), .near_distance = 0.01F};
}

/// The camera of update @p update: an orbit around both toruses whose distance swings from near to far.
auto
camera_on_path(std::uint32_t update) -> std::array<float, 3>
{
    const float angle = static_cast<float>(update) * 0.11F;
    const float distance = 1.6F + 14.0F * (0.5F + 0.5F * std::sin(static_cast<float>(update) * 0.045F));
    return {1.5F + distance * std::cos(angle), 0.6F + 0.3F * distance * std::sin(angle * 0.7F), distance * std::sin(angle)};
}

/// (geometry index, cluster or page).
using Pair = std::pair<std::uint32_t, std::uint32_t>;

/// What the CPU draws and wants of @p streamed from @p lod with the residency the page-table words @p words hold (the
/// provider's bias applied from them, as shaders do).
struct Expected
{
    std::set<Pair> clusters{};
    std::set<Pair> feedback{};
};

void
expect_cpu(const Streamed& streamed,
           std::span<const std::uint32_t> words,
           const GeometryLodView& lod,
           Expected& expected)
{
    const GeometryView& view = streamed.view;
    std::vector<std::uint64_t> resident((view.page_count() + 63) / 64);
    ASSERT_TRUE(geometry_page_residency(words, streamed.index, resident));
    GeometryLodView biased = lod;
    biased.lod_scale *= geometry_lod_scale_factor(words);
    std::vector<std::uint32_t> clusters;
    std::vector<std::uint32_t> groups;
    std::vector<GeometryFeedback> feedback;
    for (std::uint32_t mesh = 0; mesh < view.mesh_count(); ++mesh)
    {
        clusters.clear();
        select_geometry_clusters(view, mesh, biased, resident, clusters);
        for (const std::uint32_t cluster : clusters)
        {
            expected.clusters.insert({streamed.index, cluster});
        }
        groups.clear();
        select_geometry_groups(view, mesh, biased, groups);
        append_geometry_feedback(view, streamed.index, groups, feedback);
    }
    for (const GeometryFeedback entry : feedback)
    {
        expected.feedback.insert({entry.geometry, entry.page});
    }
}

/// The traversal shader's push constants (geometry_traversal.comp).
struct TraversalPush
{
    std::uint32_t table = 0;
    std::uint32_t scratch = 0;
    std::uint32_t output_words = 0;
    std::uint32_t requests = 0;
    std::uint32_t feedback = 0;
    std::uint32_t marks = 0;
    std::uint32_t frame = 0;
    std::uint32_t mode = 0;
    std::uint32_t request_count = 0;
    std::uint32_t source = 0;
    std::uint32_t destination = 0;
    std::uint32_t arguments = 0;
    std::uint32_t list_capacity = 0;
    std::uint32_t output_stride = 0;
    float camera_x = 0.0F;
    float camera_y = 0.0F;
    float camera_z = 0.0F;
    float lod_scale = 1.0F;
    float near_distance = 0.01F;
};
static_assert(sizeof(TraversalPush) == 76);

// The scratch buffer's words (geometry_traversal.comp).
constexpr std::uint32_t COUNT_NODES_0 = 0;
constexpr std::uint32_t COUNT_NODES_1 = 1;
constexpr std::uint32_t COUNT_GROUPS = 2;
constexpr std::uint32_t COUNT_CLUSTERS = 3;
constexpr std::uint32_t ARGUMENTS = 16;
constexpr std::uint32_t LISTS = 128;

/// Entries of each traversal list.
constexpr std::uint32_t CAPACITY = 4096;

/// What a GPU traversal gave.
struct Traversal
{
    std::set<Pair> clusters{};                       ///< (geometry index, cluster) drawn.
    std::map<Pair, std::vector<Triangle>> triangles{}; ///< Their triangles, read from the pool.
    std::set<Pair> feedback{};                       ///< (geometry index, page) reported.
    std::vector<GeometryFeedback> entries{};         ///< The feedback as written.
    std::uint32_t appended = 0;                      ///< Feedback entries appended.
    std::array<std::uint32_t, 4> counts{};           ///< The lists' counts.
    std::uint32_t unfinished_nodes = 0;              ///< Nodes left in the list after the last level (none).
    double gpu_microseconds = 0.0;                   ///< GPU time from the first pass to the last (timestamps).
};

/// A device on one GPU, a GraphicsGpuSink copying on its transfer queue, a GeometryPageProvider over it, a feedback readback,
/// feedback marks and the traversal shader.
class GeometryGpuTest : public tests::VulkanDeviceTest,
                        public testing::WithParamInterface<std::size_t>
{
protected:
    [[nodiscard]] auto physical_device() -> PhysicalDevice& override
    {
        return m_instance->physical_device(GetParam());
    }

    void release_device_objects() override
    {
        m_provider.reset();
        m_feedback.reset();
        m_marks.reset();
        m_timestamps.reset();
        m_pipeline.reset();
        m_module.reset();
        m_sink.reset();
    }

    /// The sink, the pipeline, the feedback buffers and a provider over @p filesystem with @p slots slots.
    void make(VirtualFilesystem& filesystem,
              std::uint32_t slots)
    {
        m_sink = std::make_unique<GraphicsGpuSink>(GraphicsGpuSinkDescription{.device = m_device.get(), .queue_type = QueueType::TRANSFER, .frames_in_flight = 2});
        m_module = m_device->create_shader_module(gfx::tests::geometry_shaders::geometry_traversal_comp);
        m_pipeline = m_device->create_compute_pipeline({.shader = m_module->handle(), .debug_name = "geometry traversal"});
        m_provider = std::make_unique<GeometryPageProvider>(GeometryPageProviderDescription{.filesystem = &filesystem,
                                                                                           .sink = m_sink.get(),
                                                                                           .slot_bytes = SLOT_BYTES,
                                                                                           .slots = slots,
                                                                                           .maximum_geometries = 4,
                                                                                           .page_table_entries = 2048,
                                                                                           .loads_in_flight = 8,
                                                                                           .loads_per_frame = 6,
                                                                                           .name = "geometry"});
        m_feedback = std::make_unique<VirtualTextureFeedbackReadback>(
            VirtualTextureFeedbackDescription{.device = m_device.get(), .capacity = 4096, .frames_in_flight = 2, .debug_name = "geometry feedback"});
        m_marks = m_device->create_buffer({.size = m_provider->page_table_bytes(),
                                           .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_DESTINATION,
                                           .debug_name = "geometry feedback marks"});
        m_timestamps = m_device->create_query_pool({.type = QueryType::TIMESTAMP, .count = 2, .debug_name = "traversal timestamps"});
        run([&](GraphicsRecorder& recorder)
        {
            recorder.fill_buffer(m_marks->handle(), 0, m_marks->size(), 0);
            const std::array after{buffer_barrier(m_marks->handle(), ResourceState::TRANSFER_DESTINATION, ResourceState::COMPUTE_SHADER_STORAGE_WRITE)};
            recorder.barrier({.buffer_barriers = after});
        });
    }

    /// Adds @p streamed: its handle and index.
    void add(Streamed& streamed)
    {
        const std::expected<GeometryHandle, AssetError> handle = m_provider->add_geometry(streamed.view);
        ASSERT_TRUE(handle) << handle.error().message;
        streamed.handle = *handle;
        streamed.index = m_provider->information(*handle)->index;
    }

    /// The provider's next update (feedback first).
    void update(std::span<const GeometryFeedback> feedback = {})
    {
        m_provider->submit_feedback(feedback);
        m_provider->update(++m_frame);
    }

    /// Updates (with @p feedback) until @p done holds or UPDATE_TIME_LIMIT has passed: the updates made. Uploads and page-table
    /// writes wait for staging the GPU gave back, which a loaded machine delays — a count of updates ran out on Intel in a full
    /// parallel Release run of the suite.
    template<class Done>
    auto update_until(const Done& done,
                      std::span<const GeometryFeedback> feedback = {}) -> std::uint32_t
    {
        const auto deadline = std::chrono::steady_clock::now() + UPDATE_TIME_LIMIT;
        std::uint32_t updates = 0;
        while (!done() && std::chrono::steady_clock::now() < deadline)
        {
            update(feedback);
            ++updates;
            std::this_thread::yield();
        }
        return updates;
    }

    /// Updates (with @p feedback) until every page of @p geometries is valid in the copies of as many updates in a row as there
    /// are copies, or UPDATE_TIME_LIMIT has passed: whether they are.
    auto update_until_every_copy_holds(std::span<const Streamed* const> geometries,
                                       std::span<const GeometryFeedback> feedback) -> bool
    {
        const auto copy_complete = [&]
        {
            for (const Streamed* streamed : geometries)
            {
                std::vector<std::uint64_t> resident((streamed->view.page_count() + 63) / 64);
                std::uint32_t valid = 0;
                if (geometry_page_residency(copy_words(), streamed->index, resident))
                {
                    for (const std::uint64_t word : resident)
                    {
                        valid += static_cast<std::uint32_t>(std::popcount(word));
                    }
                }
                if (valid != streamed->view.page_count())
                {
                    return false;
                }
            }
            return true;
        };
        const auto deadline = std::chrono::steady_clock::now() + UPDATE_TIME_LIMIT;
        std::uint32_t complete = 0;
        while (complete < m_provider->copies() && std::chrono::steady_clock::now() < deadline)
        {
            update(feedback);
            complete = copy_complete() ? complete + 1 : 0;
            std::this_thread::yield();
        }
        return complete == m_provider->copies();
    }

    /// The words of the page-table copy the provider's last update wrote (what the GPU reads once the uploads completed).
    [[nodiscard]] auto copy_words() const -> std::span<const std::uint32_t>
    {
        return m_provider->copy_words(m_provider->current_copy());
    }

    /// Runs the traversal of every mesh of @p geometries from @p lod on the graphics queue, after the sink's uploads, through
    /// the page-table copy the provider's last update wrote (feedback marked with the update's frame): the clusters drawn,
    /// their triangles, the feedback.
    auto traverse(std::span<const Streamed* const> geometries,
                  const GeometryLodView& lod) -> Traversal
    {
        std::vector<std::array<std::uint32_t, 2>> requests;
        std::uint32_t depth = 0;
        std::uint32_t maximum_triangles = 1;
        for (const Streamed* streamed : geometries)
        {
            for (std::uint32_t mesh = 0; mesh < streamed->view.mesh_count(); ++mesh)
            {
                requests.push_back({streamed->index, mesh});
            }
            depth = std::max(depth, streamed->view.hierarchy_depth());
            for (std::uint32_t cluster = 0; cluster < streamed->view.cluster_count(); ++cluster)
            {
                maximum_triangles = std::max(maximum_triangles, streamed->view.cluster(cluster).triangles);
            }
        }
        const std::uint32_t stride = 1 + maximum_triangles * 9;
        const std::span<const std::byte> request_bytes = std::as_bytes(std::span{requests});
        std::unique_ptr<Buffer> request_buffer = m_device->create_buffer(
            {.size = std::max<std::uint64_t>(request_bytes.size(), 16), .usage = BufferUsage::STORAGE, .location = MemoryLocation::HOST_UPLOAD, .debug_name = "requests"});
        std::ranges::copy(request_bytes, request_buffer->mapped_memory().begin());
        request_buffer->flush_mapped_range();
        const std::uint64_t scratch_words = LISTS + 4ULL * CAPACITY * 2;
        std::unique_ptr<Buffer> scratch = m_device->create_buffer(
            {.size = scratch_words * 4, .usage = BufferUsage::STORAGE | BufferUsage::INDIRECT | BufferUsage::TRANSFER_DESTINATION | BufferUsage::TRANSFER_SOURCE, .debug_name = "traversal lists"});
        std::unique_ptr<Buffer> output = m_device->create_buffer(
            {.size = std::uint64_t{CAPACITY} * stride * 4, .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE, .debug_name = "traversal triangles"});
        TraversalPush push{.table = m_sink->shader_index(m_provider->current_page_table()),
                           .scratch = scratch->bindless_index().value(),
                           .output_words = output->bindless_index().value(),
                           .requests = request_buffer->bindless_index().value(),
                           .feedback = m_feedback->shader_index(m_frame),
                           .marks = m_marks->bindless_index().value(),
                           .frame = static_cast<std::uint32_t>(m_frame),
                           .request_count = static_cast<std::uint32_t>(requests.size()),
                           .list_capacity = CAPACITY,
                           .output_stride = stride,
                           .camera_x = lod.camera[0],
                           .camera_y = lod.camera[1],
                           .camera_z = lod.camera[2],
                           .lod_scale = lod.lod_scale,
                           .near_distance = lod.near_distance};
        constexpr GlobalMemoryBarrier BEFORE{.source_stages = PipelineStage::TRANSFER | PipelineStage::COMPUTE_SHADER,
                                             .source_access = MemoryAccess::TRANSFER_WRITE | MemoryAccess::SHADER_STORAGE_WRITE,
                                             .destination_stages = PipelineStage::COMPUTE_SHADER,
                                             .destination_access = MemoryAccess::SHADER_STORAGE_READ | MemoryAccess::SHADER_STORAGE_WRITE};
        constexpr GlobalMemoryBarrier BETWEEN{.source_stages = PipelineStage::COMPUTE_SHADER,
                                              .source_access = MemoryAccess::SHADER_STORAGE_WRITE,
                                              .destination_stages = PipelineStage::DRAW_INDIRECT | PipelineStage::COMPUTE_SHADER,
                                              .destination_access = MemoryAccess::INDIRECT_COMMAND_READ | MemoryAccess::SHADER_STORAGE_READ | MemoryAccess::SHADER_STORAGE_WRITE};
        std::unique_ptr<CommandPool> pool = m_device->create_command_pool({.queue_type = QueueType::GRAPHICS, .debug_name = "traversal pool"});
        std::unique_ptr<CommandBuffer> command_buffer = pool->allocate(CommandBufferLevel::PRIMARY, "traversal");
        std::uint32_t last_nodes = COUNT_NODES_0;
        {
            GraphicsRecorder recorder{*command_buffer};
            const auto barrier = [&recorder](const GlobalMemoryBarrier& memory) { recorder.barrier({.memory_barriers = std::span{&memory, 1}}); };
            std::uint32_t argument_set = 0;
            // A pass: direct with @p groups workgroups, or indirect from the last COUNT pass's arguments.
            const auto pass = [&](std::uint32_t mode, std::uint32_t source, std::uint32_t destination, bool indirect, std::uint32_t groups)
            {
                if (mode == 1)
                {
                    ++argument_set;
                }
                push.mode = mode;
                push.source = source;
                push.destination = destination;
                push.arguments = ARGUMENTS + 3 * argument_set;
                recorder.bind_pipeline(m_pipeline->handle());
                recorder.push_constants(push);
                if (indirect)
                {
                    recorder.dispatch_indirect(scratch->handle(), std::uint64_t{push.arguments} * 4);
                }
                else
                {
                    recorder.dispatch(groups);
                }
                barrier(BETWEEN);
            };
            recorder.reset_query_pool(m_timestamps->handle(), 0, 2);
            m_feedback->record_reset(recorder, m_frame);
            recorder.fill_buffer(scratch->handle(), 0, LISTS * 4, 0);
            barrier(BEFORE);
            // Timestamps once every earlier command completed: before the first pass, after the last.
            recorder.write_timestamp(m_timestamps->handle(), PipelineStage::ALL_COMMANDS, 0);
            pass(0, 0, 0, false, (push.request_count + 63) / 64);
            std::uint32_t source = COUNT_NODES_0;
            std::uint32_t destination = COUNT_NODES_1;
            for (std::uint32_t level = 0; level < depth; ++level)
            {
                pass(1, source, destination, false, 1);
                pass(2, source, destination, true, 0);
                std::swap(source, destination);
            }
            last_nodes = source;
            pass(1, COUNT_GROUPS, COUNT_CLUSTERS, false, 1);
            pass(3, 0, 0, true, 0);
            pass(1, COUNT_CLUSTERS, COUNT_CLUSTERS, false, 1);
            pass(4, 0, 0, true, 0);
            recorder.write_timestamp(m_timestamps->handle(), PipelineStage::ALL_COMMANDS, 1);
            m_feedback->record_readback(recorder, m_frame);
        }
        std::unique_ptr<Fence> fence = m_device->create_fence({.debug_name = "traversal fence"});
        const std::array command_buffers{command_buffer->handle()};
        const std::array waits{m_sink->submissions_wait()};
        const std::array batches{SubmitDescription{.command_buffers = command_buffers, .timeline_waits = waits}};
        m_device->queue(QueueType::GRAPHICS).submit(batches, fence->handle());
        EXPECT_EQ(fence->wait(tests::GPU_WORK_TIMEOUT), WaitStatus::SIGNALED);

        Traversal traversal;
        std::array<std::uint64_t, 2> ticks{};
        EXPECT_TRUE(m_timestamps->results(0, ticks));
        const std::uint32_t valid_bits = physical_device().queue_families()[m_device->queue(QueueType::GRAPHICS).family_index()].timestamp_valid_bits;
        const std::uint64_t mask = valid_bits >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << valid_bits) - 1;
        traversal.gpu_microseconds = static_cast<double>((ticks[1] - ticks[0]) & mask) * physical_device().properties().limits.timestamp_period_nanoseconds / 1000.0;
        const std::vector<std::uint32_t> words = read_buffer<std::uint32_t>(*scratch, scratch_words, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
        std::ranges::copy(std::span{words}.first(4), traversal.counts.begin());
        traversal.unfinished_nodes = words[last_nodes];
        const std::uint32_t clusters = std::min(words[COUNT_CLUSTERS], CAPACITY);
        const std::vector<std::uint32_t> triangles =
            read_buffer<std::uint32_t>(*output, std::max<std::size_t>(std::size_t{clusters} * stride, 1), ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
        const std::uint64_t cluster_list = LISTS + std::uint64_t{COUNT_CLUSTERS} * CAPACITY * 2;
        for (std::uint32_t entry = 0; entry < clusters; ++entry)
        {
            const Pair key{words[cluster_list + 2 * entry], words[cluster_list + 2 * entry + 1]};
            EXPECT_TRUE(traversal.clusters.insert(key).second) << "cluster " << key.second << " drawn twice";
            std::vector<Triangle>& of = traversal.triangles[key];
            const std::uint32_t count = triangles[std::size_t{entry} * stride];
            for (std::uint32_t triangle = 0; triangle < count && triangle < maximum_triangles; ++triangle)
            {
                Triangle corners{};
                for (std::uint32_t value = 0; value < 9; ++value)
                {
                    corners[value / 3][value % 3] = std::bit_cast<float>(triangles[std::size_t{entry} * stride + 1 + triangle * 9 + value]);
                }
                of.push_back(corners);
            }
        }
        traversal.appended = m_feedback->appended(m_frame);
        for (const GeometryFeedback entry : m_feedback->geometry_entries(m_frame))
        {
            traversal.entries.push_back(entry);
            traversal.feedback.insert({entry.geometry, entry.page});
        }
        return traversal;
    }

    /// Runs mode @p mode (ERRORS, CHILDREN) of the traversal shader over @p count invocations for geometry index @p geometry
    /// after the sink's uploads: @p words output words.
    auto decode(std::uint32_t mode,
                std::uint32_t count,
                std::uint32_t geometry,
                std::size_t words) -> std::vector<std::uint32_t>
    {
        std::unique_ptr<Buffer> output = m_device->create_buffer({.size = words * 4, .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE, .debug_name = "decoded"});
        const TraversalPush push{.table = m_sink->shader_index(m_provider->current_page_table()),
                                 .output_words = output->bindless_index().value(),
                                 .mode = mode,
                                 .request_count = count,
                                 .source = geometry};
        std::unique_ptr<CommandPool> pool = m_device->create_command_pool({.queue_type = QueueType::GRAPHICS, .debug_name = "decode pool"});
        std::unique_ptr<CommandBuffer> command_buffer = pool->allocate(CommandBufferLevel::PRIMARY, "decode");
        {
            GraphicsRecorder recorder{*command_buffer};
            recorder.bind_pipeline(m_pipeline->handle());
            recorder.push_constants(push);
            recorder.dispatch((count + 63) / 64);
        }
        std::unique_ptr<Fence> fence = m_device->create_fence({.debug_name = "decode fence"});
        const std::array command_buffers{command_buffer->handle()};
        const std::array waits{m_sink->submissions_wait()};
        const std::array batches{SubmitDescription{.command_buffers = command_buffers, .timeline_waits = waits}};
        m_device->queue(QueueType::GRAPHICS).submit(batches, fence->handle());
        EXPECT_EQ(fence->wait(tests::GPU_WORK_TIMEOUT), WaitStatus::SIGNALED);
        return read_buffer<std::uint32_t>(*output, words, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
    }

    /// Checks @p traversal of @p geometries from @p lod against the CPU with the last update's copy: clusters, feedback (each
    /// page once), triangles bit for bit and, with @p watertight, closed cuts. Returns the triangles drawn.
    auto check(std::span<const Streamed* const> geometries,
               const Traversal& traversal,
               const GeometryLodView& lod,
               bool watertight = true) -> std::size_t
    {
        Expected expected;
        for (const Streamed* streamed : geometries)
        {
            expect_cpu(*streamed, copy_words(), lod, expected);
        }
        EXPECT_EQ(traversal.unfinished_nodes, 0U) << "nodes left past the hierarchy's depth";
        EXPECT_LE(traversal.counts[COUNT_GROUPS], CAPACITY);
        EXPECT_LE(traversal.counts[COUNT_CLUSTERS], CAPACITY);
        EXPECT_EQ(traversal.clusters, expected.clusters) << traversal.clusters.size() << " clusters drawn, the CPU draws " << expected.clusters.size();
        EXPECT_EQ(traversal.feedback, expected.feedback);
        EXPECT_EQ(traversal.appended, traversal.entries.size()) << "feedback past the capacity";
        EXPECT_EQ(traversal.entries.size(), traversal.feedback.size()) << "a page reported twice in a frame";
        std::size_t drawn = 0;
        for (const Streamed* streamed : geometries)
        {
            std::vector<Triangle> cut;
            for (const auto& [key, triangles] : traversal.triangles)
            {
                if (key.first != streamed->index)
                {
                    continue;
                }
                const std::vector<Triangle> reference = cpu_triangles(*streamed, key.second);
                const bool same = triangles.size() == reference.size() && std::ranges::equal(triangles, reference, same_bits);
                EXPECT_TRUE(same) << "cluster " << key.second << " of geometry " << key.first << ": the pool's triangles are not the CPU's";
                cut.insert(cut.end(), triangles.begin(), triangles.end());
            }
            if (watertight)
            {
                EXPECT_EQ(unmatched_edges(cut), 0U) << "geometry " << streamed->index << ": the cut has cracks";
            }
            drawn += cut.size();
        }
        return drawn;
    }

    std::unique_ptr<GraphicsGpuSink> m_sink;
    std::unique_ptr<ShaderModule> m_module;
    std::unique_ptr<ComputePipeline> m_pipeline;
    std::unique_ptr<GeometryPageProvider> m_provider;
    std::unique_ptr<VirtualTextureFeedbackReadback> m_feedback;
    std::unique_ptr<Buffer> m_marks;
    std::unique_ptr<QueryPool> m_timestamps;
    std::uint64_t m_frame = 0;
};

TEST_P(GeometryGpuTest, TraversalsDrawTheCpusClustersFromEveryResidencyWhileStreaming)
{
    // Two toruses streamed into a pool holding about a third of their pages along a camera path swinging from near to far
    // (feedback from the CPU): every few updates the GPU traverses the copy the update wrote and draws exactly the CPU's
    // clusters for that residency, reads the CPU's triangles out of the pool, closes every edge and reports the CPU's pages.
    ScratchDirectory scratch{test_name()};
    const std::unique_ptr<Streamed> first = cook(2, torus(96, 48));
    const std::unique_ptr<Streamed> second = cook(3, torus(64, 32, 0.8F, 0.3F, {3.0F, 0.0F, 0.0F}));
    const std::array<const Streamed*, 2> geometries{first.get(), second.get()};
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    pack(scratch.path() / "geometry.gfxpack", geometries, filesystem);
    const std::uint32_t pages = first->view.page_count() + second->view.page_count();
    const std::uint32_t roots = first->view.root_page_count() + second->view.root_page_count();
    make(filesystem, roots + std::max(8U, (pages - roots) / 3));
    add(*first);
    add(*second);

    std::vector<std::uint32_t> groups;
    std::vector<GeometryFeedback> feedback;
    std::uint32_t traversals = 0;
    std::size_t fewest = std::numeric_limits<std::size_t>::max();
    std::size_t most = 0;
    for (std::uint32_t step = 1; step <= 96; ++step)
    {
        const GeometryLodView lod = view_at(camera_on_path(step));
        feedback.clear();
        for (const Streamed* streamed : geometries)
        {
            for (std::uint32_t mesh = 0; mesh < streamed->view.mesh_count(); ++mesh)
            {
                groups.clear();
                select_geometry_groups(streamed->view, mesh, lod, groups);
                append_geometry_feedback(streamed->view, streamed->index, groups, feedback);
            }
        }
        update(feedback);
        if (step % 6 != 0 || m_provider->state(first->handle) != GeometryState::READY || m_provider->state(second->handle) != GeometryState::READY)
        {
            continue;
        }
        SCOPED_TRACE(std::format("update {}", step));
        const Traversal traversal = traverse(geometries, lod);
        const std::size_t drawn = check(geometries, traversal, lod);
        fewest = std::min(fewest, drawn);
        most = std::max(most, drawn);
        ++traversals;
        if (HasFailure())
        {
            break;
        }
    }
    EXPECT_GE(traversals, 12U);
    EXPECT_GT(most * 2, fewest * 3) << "the path must change the levels drawn";
    EXPECT_GT(m_provider->statistics().total_evicted, 0U) << "the pool must be too small for every page";
    EXPECT_EQ(m_sink->statistics().misuses, 0U);
}

TEST_P(GeometryGpuTest, GpuFeedbackStreamsTheViewInAndTheBiasIsFollowed)
{
    // Only the GPU's feedback, read back and given to the provider, drives loading: within a bounded number of frames every
    // page the view wants is resident and the cut is the one every page resident gives. Then a governor's pressure raises the
    // bias: the GPU follows the scale the page table holds — the CPU's cut and pages with the same factor, coarser than before.
    ScratchDirectory scratch{test_name()};
    const std::unique_ptr<Streamed> streamed = cook(4, torus(128, 64));
    const std::array<const Streamed*, 1> geometries{streamed.get()};
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    pack(scratch.path() / "geometry.gfxpack", geometries, filesystem);
    make(filesystem, streamed->view.page_count() + 8);
    add(*streamed);
    update_until([&] { return m_provider->state(streamed->handle) == GeometryState::READY; });
    ASSERT_EQ(m_provider->state(streamed->handle), GeometryState::READY);

    const GeometryLodView lod = view_at({0.0F, 0.5F, 1.6F}, 0.5F);
    std::vector<std::uint64_t> every((streamed->view.page_count() + 63) / 64, ~std::uint64_t{0});
    std::set<Pair> complete;
    {
        std::vector<std::uint32_t> clusters;
        select_geometry_clusters(streamed->view, 0, lod, every, clusters);
        for (const std::uint32_t cluster : clusters)
        {
            complete.insert({streamed->index, cluster});
        }
    }
    std::optional<std::uint32_t> streamed_in;
    std::size_t complete_triangles = 0;
    for (std::uint32_t frame = 0; frame < 80 && !streamed_in; ++frame)
    {
        const Traversal traversal = traverse(geometries, lod);
        static_cast<void>(check(geometries, traversal, lod));
        if (HasFailure())
        {
            return;
        }
        std::vector<std::uint64_t> resident((streamed->view.page_count() + 63) / 64);
        ASSERT_TRUE(geometry_page_residency(copy_words(), streamed->index, resident));
        const bool missing = std::ranges::any_of(traversal.entries, [&](const GeometryFeedback entry) { return (resident[entry.page / 64] >> (entry.page % 64) & 1U) == 0; });
        if (!missing)
        {
            streamed_in = frame;
            EXPECT_EQ(traversal.clusters, complete) << "every wanted page resident: the cut is the one every page resident gives";
            for (const auto& [key, triangles] : traversal.triangles)
            {
                complete_triangles += triangles.size();
            }
            break;
        }
        update(traversal.entries);
    }
    ASSERT_TRUE(streamed_in) << "the GPU's feedback did not stream the view in";
    EXPECT_GT(*streamed_in, 0U) << "the view must need more than the root pages";

    // Pressure: the bias rises (the scale halves in the page table), the GPU follows it.
    for (std::uint32_t step = 0; step < GEOMETRY_PROTECTED_FRAMES + 1; ++step)
    {
        update();
    }
    static_cast<void>(m_provider->shrink(MemoryTier::GPU, 1U << 30U, ResidencyPressure::HIGH));
    ASSERT_EQ(m_provider->lod_bias(), 1U);
    update();
    EXPECT_EQ(geometry_lod_scale_factor(copy_words()), 0.5F);
    const Traversal biased = traverse(geometries, lod);
    std::size_t biased_triangles = 0;
    for (const auto& [key, triangles] : biased.triangles)
    {
        biased_triangles += triangles.size();
    }
    static_cast<void>(check(geometries, biased, lod));
    Expected unbiased;
    {
        std::vector<std::uint32_t> groups;
        std::vector<GeometryFeedback> feedback;
        select_geometry_groups(streamed->view, 0, lod, groups);
        append_geometry_feedback(streamed->view, streamed->index, groups, feedback);
        for (const GeometryFeedback entry : feedback)
        {
            unbiased.feedback.insert({entry.geometry, entry.page});
        }
    }
    EXPECT_LT(biased.feedback.size(), unbiased.feedback.size()) << "a raised bias wants fewer pages";
    EXPECT_LT(biased_triangles, complete_triangles) << "a raised bias draws coarser clusters";
    EXPECT_EQ(m_sink->statistics().misuses, 0U);
}

TEST_P(GeometryGpuTest, ErrorCodesAndHierarchyChildrenDecodeAsOnTheCpu)
{
    // What every decision starts from, decoded by the include from the head and the generated tables: every error code to the
    // CPU's float (codes below the smallest normal float may flush to zero), every child of every node — sphere, error, kind,
    // index, count — to GeometryView::child()'s bits.
    ScratchDirectory scratch{test_name()};
    const std::unique_ptr<Streamed> streamed = cook(6, torus(96, 48));
    const std::array<const Streamed*, 1> geometries{streamed.get()};
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    pack(scratch.path() / "geometry.gfxpack", geometries, filesystem);
    make(filesystem, streamed->view.page_count() + 8);
    add(*streamed);
    update_until([&] { return m_provider->state(streamed->handle) == GeometryState::READY; });
    ASSERT_EQ(m_provider->state(streamed->handle), GeometryState::READY);

    const std::vector<std::uint32_t> errors = decode(5, GEOMETRY_ERROR_INFINITE + 1, streamed->index, GEOMETRY_ERROR_INFINITE + 1);
    std::uint32_t flushed = 0;
    for (std::uint32_t code = 0; code <= GEOMETRY_ERROR_INFINITE; ++code)
    {
        const float expected = geometry_error_value(code);
        if (expected != 0.0F && std::isfinite(expected) && !std::isnormal(expected) && errors[code] == 0)
        {
            ++flushed;
            continue;
        }
        ASSERT_EQ(errors[code], std::bit_cast<std::uint32_t>(expected)) << "code " << code;
    }
    EXPECT_LT(flushed, 2 * GEOMETRY_ERROR_STEPS);

    const GeometryView& view = streamed->view;
    const std::uint32_t children = view.node_count() * view.hierarchy_width();
    const std::vector<std::uint32_t> decoded = decode(6, children, streamed->index, std::size_t{children} * 8);
    for (std::uint32_t node = 0; node < view.node_count(); ++node)
    {
        for (std::uint32_t slot = 0; slot < view.hierarchy_width(); ++slot)
        {
            const GeometryChild child = view.child(node, slot);
            const std::size_t base = (std::size_t{node} * view.hierarchy_width() + slot) * 8;
            const std::array<std::uint32_t, 8> expected{std::bit_cast<std::uint32_t>(child.sphere.center[0]), std::bit_cast<std::uint32_t>(child.sphere.center[1]),
                                                        std::bit_cast<std::uint32_t>(child.sphere.center[2]), std::bit_cast<std::uint32_t>(child.sphere.radius),
                                                        std::bit_cast<std::uint32_t>(child.error), std::to_underlying(child.kind), child.index, child.count};
            ASSERT_TRUE(std::ranges::equal(std::span{decoded}.subspan(base, 8), expected)) << "node " << node << ", child " << slot;
        }
    }
    EXPECT_EQ(m_sink->statistics().misuses, 0U);
}

TEST_P(GeometryGpuTest, DecisionsMatchTheCpuBitForBitEvenOnDecisionBoundaries)
{
    // Every page resident, 64 views: half at random places and thresholds, half placed on a random group's decision boundary
    // (its error × scale + radius away from its center, so the comparison is decided by the last bits): the GPU draws and
    // reports exactly what the CPU does in every one.
    ScratchDirectory scratch{test_name()};
    const std::unique_ptr<Streamed> streamed = cook(5, torus(96, 48));
    const std::array<const Streamed*, 1> geometries{streamed.get()};
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    pack(scratch.path() / "geometry.gfxpack", geometries, filesystem);
    make(filesystem, streamed->view.page_count() + 8);
    add(*streamed);
    std::vector<GeometryFeedback> all;
    for (std::uint32_t page = 0; page < streamed->view.page_count(); ++page)
    {
        all.push_back({.geometry = streamed->index, .page = page});
    }
    update_until([&] { return m_provider->information(streamed->handle)->resident_pages == streamed->view.page_count(); }, all);
    ASSERT_EQ(m_provider->information(streamed->handle)->resident_pages, streamed->view.page_count());
    ASSERT_TRUE(update_until_every_copy_holds(geometries, all)) << "every page valid in every copy";

    std::mt19937 random{static_cast<std::uint32_t>(GetParam()) * 7919U + 17U};
    std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
    std::uniform_real_distribution<float> pixels{0.25F, 8.0F};
    std::uniform_int_distribution<std::uint32_t> pick_group{0, streamed->view.group_count() - 1};
    std::uint32_t boundaries = 0;
    for (std::uint32_t view_number = 0; view_number < 64; ++view_number)
    {
        GeometryLodView lod = view_at({0.0F, 0.0F, 0.0F}, pixels(random));
        if (view_number % 2 == 0)
        {
            lod.camera = {4.0F * unit(random), 2.0F * unit(random), 4.0F * unit(random)};
        }
        else
        {
            // On the boundary of a group with a finite error: |camera - center| = error × scale + radius.
            GeometryGroup group = streamed->view.group(pick_group(random));
            for (std::uint32_t attempt = 0; attempt < 64 && !std::isfinite(group.error); ++attempt)
            {
                group = streamed->view.group(pick_group(random));
            }
            std::array<float, 3> direction{unit(random), unit(random), unit(random)};
            const float length = std::hypot(direction[0], direction[1], direction[2]);
            const float distance = group.error * lod.lod_scale + group.sphere.radius;
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                lod.camera[axis] = group.sphere.center[axis] + direction[axis] / length * distance;
            }
            ++boundaries;
        }
        ++m_frame; // a frame of its own for the feedback marks
        SCOPED_TRACE(std::format("view {}", view_number));
        const Traversal traversal = traverse(geometries, lod);
        static_cast<void>(check(geometries, traversal, lod));
        if (HasFailure())
        {
            return;
        }
    }
    EXPECT_EQ(boundaries, 32U);
    EXPECT_EQ(m_sink->statistics().misuses, 0U);
}

TEST_P(GeometryGpuTest, TraversalsOfTwoFourAndEightWideHierarchiesAreMeasured)
{
    // A measurement (AM7.4, docs/PERFORMANCE.md "Virtualized geometry"): the same torus cooked with 2-, 4- and 8-wide
    // hierarchies, every page resident, traversed by the test shader (a pass per hierarchy level, then groups, then clusters,
    // each pass behind a barrier) from 48 views near to far; the GPU time between the first pass and the last (timestamps),
    // the nodes visited and clusters drawn (the CPU's counts: the same decisions). Every eighth traversal is checked against
    // the CPU (clusters, triangles, closed cuts).
    ScratchDirectory scratch{test_name()};
    std::vector<std::unique_ptr<Streamed>> cooked;
    for (const std::uint32_t width : {2U, 4U, 8U})
    {
        GeometryCookSettings settings = SMALL;
        settings.hierarchy_width = width;
        cooked.push_back(cook(10 + width, torus(320, 160), settings));
    }
    std::vector<const Streamed*> geometries;
    std::uint32_t pages = 0;
    for (const std::unique_ptr<Streamed>& streamed : cooked)
    {
        geometries.push_back(streamed.get());
        pages += streamed->view.page_count();
    }
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    pack(scratch.path() / "geometry.gfxpack", geometries, filesystem);
    make(filesystem, pages + 8);
    for (const std::unique_ptr<Streamed>& streamed : cooked)
    {
        add(*streamed);
    }

    // Every page asked for until every one is resident, then until every page is valid in the copies of as many updates in a
    // row as there are copies (page-table writes wait for staging the GPU gave back: an optimized build's updates outrun it).
    std::vector<GeometryFeedback> every;
    for (const Streamed* streamed : geometries)
    {
        for (std::uint32_t page = 0; page < streamed->view.page_count(); ++page)
        {
            every.push_back({.geometry = streamed->index, .page = page});
        }
    }
    const auto all_resident = [&]
    {
        for (const Streamed* streamed : geometries)
        {
            for (std::uint32_t page = 0; page < streamed->view.page_count(); ++page)
            {
                if (m_provider->page_state(streamed->handle, page) != GeometryPageState::RESIDENT)
                {
                    return false;
                }
            }
        }
        return true;
    };
    const std::uint32_t updates = update_until(all_resident, every);
    ASSERT_TRUE(all_resident()) << "after " << updates << " updates";
    ASSERT_TRUE(update_until_every_copy_holds(geometries, every)) << "every page valid in every copy";

    const std::string device_name{physical_device().properties().name};
    for (const Streamed* streamed : geometries)
    {
        SCOPED_TRACE(std::format("{}-wide", streamed->view.hierarchy_width()));
        std::vector<double> times;
        double nodes = 0.0;
        double clusters = 0.0;
        std::vector<std::uint32_t> selected;
        for (std::uint32_t index = 0; index < 48; ++index)
        {
            // Distances 0.4 to 30, log-spaced, around the torus.
            const float distance = 0.4F * std::pow(75.0F, static_cast<float>(index) / 47.0F);
            const float angle = static_cast<float>(index) * 0.7F;
            const GeometryLodView lod = view_at({distance * std::cos(angle), 0.3F * distance, distance * std::sin(angle)});
            const std::array<const Streamed*, 1> one{streamed};
            ++m_frame; // a frame of its own for the feedback marks
            const Traversal traversal = traverse(one, lod);
            if (index % 8 == 0)
            {
                check(one, traversal, lod);
            }
            times.push_back(traversal.gpu_microseconds);
            GeometryTraversalStatistics counted{};
            selected.clear();
            select_geometry_clusters(streamed->view, 0, lod, {}, selected, &counted);
            nodes += counted.nodes;
            clusters += counted.clusters;
            EXPECT_EQ(traversal.clusters.size(), counted.clusters);
        }
        std::ranges::sort(times);
        const double mean = std::accumulate(times.begin(), times.end(), 0.0) / static_cast<double>(times.size());
        std::cout << std::format("{} | {}-wide | depth {} | {} nodes | {} passes | GPU traversal median {:.1f} µs, mean {:.1f} µs, fastest {:.1f} µs | "
                                 "{:.0f} nodes visited, {:.0f} clusters drawn per view\n",
                                 device_name, streamed->view.hierarchy_width(), streamed->view.hierarchy_depth(), streamed->view.node_count(),
                                 2 * streamed->view.hierarchy_depth() + 5, times[times.size() / 2], mean, times.front(), nodes / 48.0, clusters / 48.0);
        if (HasFailure())
        {
            break;
        }
    }
    EXPECT_EQ(m_sink->statistics().misuses, 0U);
}

/// Every usable GPU.
auto
devices() -> std::vector<std::size_t>
{
    return tests::usable_physical_devices();
}

INSTANTIATE_TEST_SUITE_P(Gpu,
                         GeometryGpuTest,
                         testing::ValuesIn(devices()),
                         [](const testing::TestParamInfo<std::size_t>& parameter) { return std::format("Device{}", parameter.param); });
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(GeometryGpuTest);

} // namespace
