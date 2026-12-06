// The geometry page provider (AM7.2) on a simulated GPU that keeps what is copied into its buffers: toruses cooked into
// virtualized geometry, written into packs, streamed from feedback that the CPU traversal reports (select_geometry_groups())
// into a pool smaller than their pages — after every update, every copy of the page table names only pages whose
// dependencies it names too, each in a slot holding exactly that page decoded, and the cut drawn from each copy's residency
// out of the pool's bytes is watertight; inline and on jobs, from mapped and unbuffered packs, with staging to spare and
// staging that runs out; damaged pages retried then given up (their dependents blocked, the geometry still drawn), damaged
// root pages failing their geometry; removed geometries' slots, index and entries given back once every copy dropped them;
// memory pressure evicting and raising the level-of-detail bias, then relaxing; what cannot be streamed refused.
#include <gtest/gtest.h>

import std;
import gfx.core.binary;
import gfx.core.jobs;
import gfx.assets.import;
import gfx.tests.assets_support;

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
    return std::format("{}_{}", information->test_suite_name(), information->name());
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

/// A geometry of the provider's tests: cooked, its pages decoded (what slots must hold), its handle.
struct Streamed
{
    std::vector<std::byte> head{};
    std::vector<std::byte> pages{};
    GeometryView view{};
    std::vector<std::vector<std::byte>> decoded{};
    GeometryHandle handle{};
};

/// @p mesh cooked as geometry number @p number (its page data's GUID from it).
auto
cook(std::uint32_t number,
     const SourceMesh& mesh,
     const GeometryCookSettings& settings = SMALL) -> std::unique_ptr<Streamed>
{
    auto streamed = std::make_unique<Streamed>();
    const std::array sources{GeometryMeshSource{.positions = mesh.positions, .normals = mesh.normals, .uvs = mesh.uvs, .indices = mesh.indices}};
    std::expected<CookedGeometry, ImportError> cooked = cook_geometry(sources, settings, AssetKey{.guid = guid(2 * number + 1, 0x6E0), .variant = 0});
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

/// The heads and page data of @p geometries written into a pack and mounted.
void
pack(const std::filesystem::path& path,
     std::span<const Streamed* const> geometries,
     VirtualFilesystem& filesystem,
     MountAccess access,
     CompressionKind pages_compression = CompressionKind::NONE,
     bool without_pages = false)
{
    {
        PackWriter writer{path};
        for (std::uint32_t index = 0; index < geometries.size(); ++index)
        {
            const Streamed& streamed = *geometries[index];
            writer.add(PackEntryDescription{.guid = guid(2 * index, 0x6E1),
                                            .type = AssetTypeId::from_name(GEOMETRY_ASSET_TYPE_NAME),
                                            .version = GEOMETRY_FORMAT_VERSION,
                                            .bytes = streamed.head});
            if (!without_pages)
            {
                writer.add(PackEntryDescription{.guid = streamed.view.pages().guid,
                                                .variant = streamed.view.pages().variant,
                                                .type = AssetTypeId::from_name(GEOMETRY_PAGES_TYPE_NAME),
                                                .version = GEOMETRY_FORMAT_VERSION,
                                                .compression = pages_compression,
                                                .bytes = streamed.pages});
            }
        }
        static_cast<void>(writer.finish());
    }
    ASSERT_TRUE(filesystem.mount({.path = utf8(path), .access = access}));
}

/// A simulated GPU keeping buffers' contents.
auto
kept_sink(std::uint32_t frames_in_flight,
          std::uint64_t staging_bytes = 16ULL * 1024ULL * 1024ULL) -> SimulatedGpuSinkDescription
{
    return SimulatedGpuSinkDescription{.staging_bytes_per_frame = staging_bytes, .frames_in_flight = frames_in_flight, .keep_buffer_contents = true};
}

/// A sink refusing one staging allocation in @p one_in at random (0: none), the rest forwarded to a simulated GPU.
class RefusingSink final : public GpuSink
{
public:
    RefusingSink(SimulatedGpuSink& inner,
                 std::uint32_t one_in)
        : m_inner{inner}
        , m_one_in{one_in}
    {
    }

    [[nodiscard]] auto capabilities() const noexcept -> GpuSinkCapabilities override { return m_inner.capabilities(); }
    void begin_frame(std::uint64_t frame) noexcept override { m_inner.begin_frame(frame); }
    [[nodiscard]] auto create_buffer(const GpuBufferDescription& description) noexcept -> std::expected<GpuBufferHandle, AssetError> override
    {
        return m_inner.create_buffer(description);
    }
    [[nodiscard]] auto create_texture(const GpuTextureDescription& description) noexcept -> std::expected<GpuTextureHandle, AssetError> override
    {
        return m_inner.create_texture(description);
    }
    void destroy(GpuBufferHandle buffer) noexcept override { m_inner.destroy(buffer); }
    void destroy(GpuTextureHandle texture) noexcept override { m_inner.destroy(texture); }
    [[nodiscard]] auto allocate_staging(std::uint64_t size,
                                        std::uint32_t alignment) noexcept -> std::optional<StagingAllocation> override
    {
        if (m_one_in != 0 && m_random() % m_one_in == 0)
        {
            ++m_refused;
            return std::nullopt;
        }
        return m_inner.allocate_staging(size, alignment);
    }
    void copy_to_buffer(const StagingAllocation& source,
                        GpuBufferHandle destination,
                        std::uint64_t offset) noexcept override
    {
        m_inner.copy_to_buffer(source, destination, offset);
    }
    void copy_to_texture(const StagingAllocation& source,
                         GpuTextureHandle destination,
                         const GpuTextureRegion& region) noexcept override
    {
        m_inner.copy_to_texture(source, destination, region);
    }
    [[nodiscard]] auto submit() noexcept -> GpuFence override { return m_inner.submit(); }
    [[nodiscard]] auto completed() const noexcept -> GpuFence override { return m_inner.completed(); }
    [[nodiscard]] auto submitted() const noexcept -> GpuFence override { return m_inner.submitted(); }
    [[nodiscard]] auto statistics() const noexcept -> GpuSinkStatistics override { return m_inner.statistics(); }
    [[nodiscard]] auto shader_index(GpuTextureHandle texture) const noexcept -> std::uint32_t override { return m_inner.shader_index(texture); }
    [[nodiscard]] auto shader_index(GpuBufferHandle buffer) const noexcept -> std::uint32_t override { return m_inner.shader_index(buffer); }

    /// @brief Allocations refused.
    [[nodiscard]] auto refused() const noexcept -> std::uint64_t { return m_refused; }

private:
    SimulatedGpuSink& m_inner;
    std::uint32_t m_one_in = 0;
    std::minstd_rand m_random{7};
    std::uint64_t m_refused = 0;
};

/// The words of page-table copy @p table as the sink holds them.
auto
words_of(const SimulatedGpuSink& sink,
         GpuBufferHandle table) -> std::vector<std::uint32_t>
{
    const std::span<const std::byte> bytes = sink.contents(table);
    std::vector<std::uint32_t> words(bytes.size() / sizeof(std::uint32_t));
    std::memcpy(words.data(), bytes.data(), words.size() * sizeof(std::uint32_t));
    return words;
}

/// A view at @p camera with a threshold of @p pixels on 1080 lines.
auto
view_at(std::array<float, 3> camera,
        float pixels = 1.0F) -> GeometryLodView
{
    return GeometryLodView{.camera = camera, .lod_scale = geometry_lod_scale(1.5F, 1080.0F, pixels), .near_distance = 0.01F};
}

/// @p lod with its scale multiplied by @p factor (the provider's bias).
auto
scaled(GeometryLodView lod,
       float factor) -> GeometryLodView
{
    lod.lod_scale *= factor;
    return lod;
}

/// The feedback a traversal from @p lod reports for @p streamed (index @p index): the pages of the groups not coarse enough.
void
add_feedback(const Streamed& streamed,
             std::uint32_t index,
             const GeometryLodView& lod,
             std::vector<std::uint32_t>& groups,
             std::vector<GeometryFeedback>& feedback)
{
    for (std::uint32_t mesh = 0; mesh < streamed.view.mesh_count(); ++mesh)
    {
        groups.clear();
        select_geometry_groups(streamed.view, mesh, lod, groups);
        append_geometry_feedback(streamed.view, index, groups, feedback);
    }
}

/// A geometry as a copy of the page table may still name it: its index, first entry and pages (a removed geometry's too).
struct Named
{
    const Streamed* streamed = nullptr;
    std::uint32_t index = 0;
    std::uint32_t first_entry = 0;
    bool ready = false;
};

/// Every page-table copy against the pool: in each copy every valid entry of @p geometries names a page whose dependencies
/// the copy names too, in a slot no other entry of the copy names, holding exactly that page decoded; READY geometries have
/// their record live and their root pages valid in every copy. The problems found (the first few reported).
auto
check_copies(const GeometryPageProvider& provider,
             const SimulatedGpuSink& sink,
             std::span<const Named> geometries) -> std::uint32_t
{
    std::uint32_t problems = 0;
    const auto report = [&](std::string text)
    {
        if (++problems <= 5)
        {
            ADD_FAILURE() << text;
        }
    };
    const std::span<const std::byte> pool = sink.contents(provider.pool());
    if (pool.size() < std::uint64_t{provider.slot_count()} * provider.slot_bytes())
    {
        report("the pool's contents are missing");
        return problems;
    }
    for (std::uint32_t copy = 0; copy < provider.copies(); ++copy)
    {
        const std::vector<std::uint32_t> words = words_of(sink, provider.page_table(copy));
        if (words.size() * sizeof(std::uint32_t) < provider.page_table_bytes())
        {
            report(std::format("copy {} was never written", copy));
            continue;
        }
        std::map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>> claimed;
        for (const Named& named : geometries)
        {
            const GeometryView& view = named.streamed->view;
            if (named.ready)
            {
                const std::uint32_t record = words[1] + named.index * GEOMETRY_RECORD_WORDS;
                if ((words[record + GEOMETRY_RECORD_WORDS - 1] & 1U) == 0 || words[record] != named.first_entry || words[record + 1] != view.page_count())
                {
                    report(std::format("copy {}: geometry {}'s record is not live", copy, named.index));
                }
            }
            for (std::uint32_t page = 0; page < view.page_count(); ++page)
            {
                const std::uint32_t entry = words[named.first_entry + page];
                if (!geometry_page_valid(entry))
                {
                    if (named.ready && page < view.root_page_count())
                    {
                        report(std::format("copy {}: geometry {}'s root page {} is not valid", copy, named.index, page));
                    }
                    continue;
                }
                const GeometryPage record = view.page(page);
                for (std::uint32_t dependency = record.first_dependency; dependency < record.first_dependency + record.dependency_count; ++dependency)
                {
                    const std::uint32_t needed = view.dependency(dependency);
                    if (!geometry_page_valid(words[named.first_entry + needed]))
                    {
                        report(std::format("copy {}: geometry {}'s page {} without page {} it depends on", copy, named.index, page, needed));
                    }
                }
                const std::uint32_t slot = geometry_page_slot(entry);
                if (slot >= provider.slot_count())
                {
                    report(std::format("copy {}: geometry {}'s page {} in slot {} past the pool", copy, named.index, page, slot));
                    continue;
                }
                const auto [found, inserted] = claimed.emplace(slot, std::pair{named.index, page});
                if (!inserted)
                {
                    report(std::format("copy {}: slot {} named by geometry {} page {} and geometry {} page {}", copy, slot, found->second.first, found->second.second, named.index, page));
                }
                const std::vector<std::byte>& expected = named.streamed->decoded[page];
                const std::span<const std::byte> held = pool.subspan(std::size_t{slot} * provider.slot_bytes(), expected.size());
                if (!std::ranges::equal(held, expected))
                {
                    report(std::format("copy {}: slot {} does not hold geometry {}'s page {}", copy, slot, named.index, page));
                }
            }
        }
    }
    return problems;
}

/// A triangle as positions.
using Triangle = std::array<std::array<float, 3>, 3>;

/// The triangles a traversal from @p lod draws of @p named with the residency of page-table copy @p words, read from the pool.
auto
cut_from_copy(const GeometryPageProvider& provider,
              const SimulatedGpuSink& sink,
              const Named& named,
              std::span<const std::uint32_t> words,
              const GeometryLodView& lod) -> std::vector<Triangle>
{
    const GeometryView& view = named.streamed->view;
    std::vector<std::uint64_t> resident((view.page_count() + 63) / 64);
    if (!geometry_page_residency(words, named.index, resident))
    {
        ADD_FAILURE() << "the copy names no geometry " << named.index;
        return {};
    }
    const std::span<const std::byte> pool = sink.contents(provider.pool());
    std::vector<Triangle> triangles;
    std::vector<std::uint32_t> clusters;
    const std::uint32_t stride = view.vertex_stride();
    for (std::uint32_t mesh = 0; mesh < view.mesh_count(); ++mesh)
    {
        clusters.clear();
        select_geometry_clusters(view, mesh, scaled(lod, geometry_lod_scale_factor(words)), resident, clusters);
        for (const std::uint32_t cluster : clusters)
        {
            const std::uint32_t page = view.group(view.cluster(cluster).group).page;
            const GeometryPage record = view.page(page);
            const std::span<const std::byte> decoded = pool.subspan(std::size_t{geometry_page_slot(words[named.first_entry + page])} * provider.slot_bytes(), provider.slot_bytes());
            const GeometryPageLayout layout =
                geometry_page_layout(record.cluster_count, load_little_endian<std::uint32_t>(decoded, 4), load_little_endian<std::uint32_t>(decoded, 8), stride);
            const std::size_t table = layout.clusters + std::size_t{cluster - record.first_cluster} * 16U;
            const auto first_vertex = load_little_endian<std::uint32_t>(decoded, table);
            const auto first_triangle = load_little_endian<std::uint32_t>(decoded, table + 8);
            const auto count = load_little_endian<std::uint32_t>(decoded, table + 12);
            for (std::uint32_t triangle = first_triangle; triangle < first_triangle + count; ++triangle)
            {
                const auto word = load_little_endian<std::uint32_t>(decoded, layout.triangles + std::size_t{triangle} * 4U);
                Triangle corners{};
                for (std::uint32_t corner = 0; corner < 3; ++corner)
                {
                    const std::size_t vertex = layout.vertices + (std::size_t{first_vertex} + ((word >> (8U * corner)) & 0xFFU)) * stride;
                    corners[corner] = {load_little_endian<float>(decoded, vertex), load_little_endian<float>(decoded, vertex + 4),
                                       load_little_endian<float>(decoded, vertex + 8)};
                }
                triangles.push_back(corners);
            }
        }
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

/// The camera of update @p update of the streaming path: an orbit around both toruses whose distance swings from near to far.
auto
camera_on_path(std::uint32_t update) -> std::array<float, 3>
{
    const float angle = static_cast<float>(update) * 0.11F;
    const float distance = 1.6F + 14.0F * (0.5F + 0.5F * std::sin(static_cast<float>(update) * 0.045F));
    return {1.5F + distance * std::cos(angle), 0.6F + 0.3F * distance * std::sin(angle * 0.7F), distance * std::sin(angle)};
}

/// The pages wanted from @p lod (with every page resident) of @p streamed, each once.
auto
wanted_pages(const Streamed& streamed,
             const GeometryLodView& lod) -> std::set<std::uint32_t>
{
    std::vector<std::uint32_t> groups;
    std::vector<GeometryFeedback> feedback;
    add_feedback(streamed, 0, lod, groups, feedback);
    std::set<std::uint32_t> pages;
    for (const GeometryFeedback entry : feedback)
    {
        pages.insert(entry.page);
    }
    return pages;
}

// ================================================================================================= Formulas

TEST(GeometryProviderTest, FeedbackEntriesAndGroupsFollowTheirFormulas)
{
    // Entries round trip their slot; feedback is one entry per page; the groups a traversal reports are those whose error is too
    // large from the view — every group a cut with every page resident draws from, and only such groups.
    static_assert(geometry_page_valid(make_geometry_page(0)) && !geometry_page_valid(0));
    static_assert(geometry_page_slot(make_geometry_page(GEOMETRY_PAGE_SLOT_MASK)) == GEOMETRY_PAGE_SLOT_MASK);
    static_assert(geometry_page_slot(make_geometry_page(GEOMETRY_PAGE_SLOT_MASK + 5)) == 4);
    EXPECT_EQ(geometry_lod_scale_factor(std::span<const std::uint32_t>{}), 1.0F);

    const std::unique_ptr<Streamed> streamed = cook(0, torus(96, 48));
    const GeometryView& view = streamed->view;
    ASSERT_TRUE(view.valid());
    std::mt19937 random{5};
    std::normal_distribution<float> direction{0.0F, 1.0F};
    std::uniform_real_distribution<float> distance{0.5F, 40.0F};
    std::vector<std::uint32_t> groups;
    std::vector<std::uint32_t> clusters;
    std::vector<GeometryFeedback> feedback;
    std::size_t reported_pages = 0;
    for (std::uint32_t round = 0; round < 120; ++round)
    {
        std::array<float, 3> camera{direction(random), direction(random), direction(random)};
        const float length = std::sqrt(camera[0] * camera[0] + camera[1] * camera[1] + camera[2] * camera[2]);
        const float at = distance(random);
        for (float& axis : camera)
        {
            axis = axis / length * at;
        }
        const GeometryLodView lod = view_at(camera, 0.5F + static_cast<float>(round % 8));
        groups.clear();
        GeometryTraversalStatistics statistics{};
        select_geometry_groups(view, 0, lod, groups, &statistics);
        EXPECT_EQ(statistics.clusters, 0U);
        const std::set<std::uint32_t> reported(groups.begin(), groups.end());
        EXPECT_EQ(reported.size(), groups.size()) << "each group once";
        for (const std::uint32_t group : groups)
        {
            const GeometryGroup record = view.group(group);
            EXPECT_FALSE(geometry_lod_ok(record.sphere, record.error, lod)) << "group " << group;
        }
        // Every group whose error is too large is reported (the hierarchy skips only coarse enough ones).
        for (std::uint32_t group = 0; group < view.group_count(); ++group)
        {
            const GeometryGroup record = view.group(group);
            EXPECT_EQ(reported.contains(group), !geometry_lod_ok(record.sphere, record.error, lod)) << "group " << group;
        }
        clusters.clear();
        select_geometry_clusters(view, 0, lod, {}, clusters);
        for (const std::uint32_t cluster : clusters)
        {
            EXPECT_TRUE(reported.contains(view.cluster(cluster).group)) << "cluster " << cluster;
        }
        // Feedback: the reported groups' pages, each once, in page order, after what was there.
        feedback.assign(3, GeometryFeedback{.geometry = 9, .page = 9});
        append_geometry_feedback(view, 7, groups, feedback);
        std::set<std::uint32_t> pages;
        for (const std::uint32_t group : groups)
        {
            pages.insert(view.group(group).page);
        }
        ASSERT_EQ(feedback.size(), 3 + pages.size());
        auto page = pages.begin();
        for (std::size_t entry = 3; entry < feedback.size(); ++entry, ++page)
        {
            EXPECT_EQ(feedback[entry], (GeometryFeedback{.geometry = 7, .page = *page}));
        }
        reported_pages += pages.size();
    }
    EXPECT_GT(reported_pages, 120U);
}

// ================================================================================================= Streaming

TEST(GeometryProviderTest, GeometriesAreReadyOnceTheirHeadAndRootPagesAreInEveryCopy)
{
    // The root pages are read at the first update; a geometry is READY once its head is uploaded and its root pages are in each
    // of the three copies; the header, the record and the head buffer as the format says.
    ScratchDirectory scratch{test_name()};
    const std::unique_ptr<Streamed> streamed = cook(1, torus(96, 48));
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    const std::array<const Streamed*, 1> geometries{streamed.get()};
    pack(scratch.path() / "geometry.gfxpack", geometries, filesystem, MountAccess::MAPPED);
    SimulatedGpuSink sink{kept_sink(3)};
    GeometryPageProvider provider{{.filesystem = &filesystem, .sink = &sink, .slot_bytes = SLOT_BYTES, .slots = 64, .maximum_geometries = 4, .page_table_entries = 1024}};
    EXPECT_EQ(provider.copies(), 3U);
    EXPECT_EQ(provider.page_table_bytes(), (GEOMETRY_TABLE_HEADER_WORDS + 4 * GEOMETRY_RECORD_WORDS + 1024) * sizeof(std::uint32_t));
    const std::expected<GeometryHandle, AssetError> handle = provider.add_geometry(streamed->view);
    ASSERT_TRUE(handle) << handle.error().message;
    const std::optional<GeometryInformation> information = provider.information(*handle);
    ASSERT_TRUE(information);
    EXPECT_EQ(information->index, 0U);
    EXPECT_EQ(information->pages, streamed->view.page_count());
    EXPECT_EQ(information->root_pages, streamed->view.root_page_count());
    EXPECT_EQ(provider.state(*handle), GeometryState::LOADING);

    std::uint32_t ready_at = 0;
    for (std::uint32_t update = 1; update <= 8 && ready_at == 0; ++update)
    {
        provider.update(update);
        if (provider.state(*handle) == GeometryState::READY)
        {
            ready_at = update;
        }
    }
    EXPECT_EQ(ready_at, 3U) << "the root pages are read and written at the first update, the last copy written at the third";
    const Named named{.streamed = streamed.get(), .index = information->index, .first_entry = information->first_entry, .ready = true};
    EXPECT_EQ(check_copies(provider, sink, std::span{&named, 1}), 0U);
    for (std::uint32_t page = 0; page < streamed->view.page_count(); ++page)
    {
        EXPECT_EQ(provider.page_state(*handle, page), page < streamed->view.root_page_count() ? GeometryPageState::RESIDENT : GeometryPageState::NOT_RESIDENT);
    }

    // Header and record, in every copy.
    for (std::uint32_t copy = 0; copy < 3; ++copy)
    {
        const std::vector<std::uint32_t> words = words_of(sink, provider.page_table(copy));
        ASSERT_EQ(words.size() * sizeof(std::uint32_t), provider.page_table_bytes());
        EXPECT_EQ(words[0], 4U);
        EXPECT_EQ(words[1], GEOMETRY_TABLE_HEADER_WORDS);
        EXPECT_EQ(words[2], GEOMETRY_TABLE_HEADER_WORDS + 4 * GEOMETRY_RECORD_WORDS);
        EXPECT_EQ(words[3], SLOT_BYTES);
        EXPECT_EQ(words[4], 64U);
        EXPECT_EQ(words[5], sink.shader_index(provider.pool()));
        EXPECT_NE(words[5], 0U);
        EXPECT_EQ(std::bit_cast<float>(words[6]), 1.0F);
        EXPECT_EQ(words[7], 0U);
        EXPECT_EQ(words[8], 3U);
        const std::span<const std::uint32_t> record{words.data() + words[1], GEOMETRY_RECORD_WORDS};
        EXPECT_EQ(record[0], information->first_entry);
        EXPECT_EQ(record[1], streamed->view.page_count());
        EXPECT_EQ(record[2], streamed->view.root_page_count());
        EXPECT_EQ(record[3], streamed->view.mesh_count());
        EXPECT_EQ(record[4], sink.shader_index(provider.head_buffer(*handle)));
        EXPECT_EQ(record[5], streamed->head.size());
        EXPECT_EQ(record[6], streamed->view.page_bytes());
        EXPECT_EQ(record[7], 1U);
        // The other records stay empty.
        EXPECT_TRUE(std::ranges::all_of(std::span{words}.subspan(words[1] + GEOMETRY_RECORD_WORDS, 3 * GEOMETRY_RECORD_WORDS), [](std::uint32_t word) { return word == 0; }));
    }
    EXPECT_TRUE(std::ranges::equal(sink.contents(provider.head_buffer(*handle)), std::span<const std::byte>{streamed->head}));
    std::vector<std::uint64_t> resident((streamed->view.page_count() + 63) / 64);
    ASSERT_TRUE(geometry_page_residency(provider.page_table_words(), information->index, resident));
    EXPECT_FALSE(geometry_page_residency(provider.page_table_words(), 1, resident)) << "geometry 1 is not live";
    EXPECT_EQ(provider.statistics().resident_pages, streamed->view.root_page_count());
    EXPECT_EQ(provider.usage(MemoryTier::GPU), std::uint64_t{streamed->view.root_page_count()} * SLOT_BYTES + streamed->head.size());
}

/// One run of the streaming test.
struct StreamingRun
{
    std::string_view name{};
    bool jobs = false;
    MountAccess access = MountAccess::MAPPED;
    std::uint64_t staging_bytes = 16ULL * 1024ULL * 1024ULL;
    std::uint64_t page_table_bytes = 64;
    std::uint32_t refuse_one_in = 0;
};

TEST(GeometryProviderTest, CutsDrawnFromEveryCopyStayWatertightWhileStreaming)
{
    // Two toruses streamed into a pool holding about a third of their pages, the camera swinging from near to far: after every
    // update every copy is closed under dependencies with each slot holding its page, and the cuts drawn from each copy's
    // residency out of the pool's bytes are watertight. Runs: inline from a mapped pack; on jobs from an unbuffered pack; with
    // little staging and new entries limited to 16 a copy; with one staging allocation in five refused (page-table writes
    // deferred midway, undone and written at the copy's next turn).
    ScratchDirectory scratch{test_name()};
    const std::unique_ptr<Streamed> first = cook(2, torus(96, 48));
    const std::unique_ptr<Streamed> second = cook(3, torus(64, 32, 0.8F, 0.3F, {3.0F, 0.0F, 0.0F}));
    const std::array<const Streamed*, 2> geometries{first.get(), second.get()};
    const std::uint32_t pages = first->view.page_count() + second->view.page_count();
    const std::uint32_t roots = first->view.root_page_count() + second->view.root_page_count();
    const std::uint32_t slots = roots + std::max(8U, (pages - roots) / 3);
    ASSERT_GT(pages, slots + 8) << "the pool must be smaller than the pages";
    std::uint32_t run_number = 0;

    for (const StreamingRun& run : {StreamingRun{.name = "inline, mapped"},
                                    StreamingRun{.name = "jobs, unbuffered", .jobs = true, .access = MountAccess::READ},
                                    StreamingRun{.name = "little staging", .staging_bytes = 48U * 1024U, .page_table_bytes = 64},
                                    StreamingRun{.name = "staging refused", .page_table_bytes = 0, .refuse_one_in = 5}})
    {
        SCOPED_TRACE(run.name);
        ThreadPoolIoBackend io{2};
        VirtualFilesystem filesystem{io};
        pack(scratch.path() / std::format("geometry_{}.gfxpack", ++run_number), geometries, filesystem, run.access);
        std::optional<ThreadJobScheduler> scheduler;
        if (run.jobs)
        {
            scheduler.emplace(3);
        }
        SimulatedGpuSink sink{kept_sink(3, run.staging_bytes)};
        RefusingSink refusing{sink, run.refuse_one_in};
        GeometryPageProvider provider{{.filesystem = &filesystem,
                                       .sink = &refusing,
                                       .scheduler = scheduler ? &*scheduler : nullptr,
                                       .slot_bytes = SLOT_BYTES,
                                       .slots = slots,
                                       .maximum_geometries = 4,
                                       .page_table_entries = 1024,
                                       .loads_in_flight = 8,
                                       .loads_per_frame = 4,
                                       .page_table_bytes_per_frame = run.page_table_bytes}};
        std::array<Named, 2> named{};
        for (std::uint32_t index = 0; index < 2; ++index)
        {
            Streamed& streamed = const_cast<Streamed&>(*geometries[index]);
            const std::expected<GeometryHandle, AssetError> handle = provider.add_geometry(streamed.view);
            ASSERT_TRUE(handle) << handle.error().message;
            streamed.handle = *handle;
            named[index] = Named{.streamed = &streamed, .index = provider.information(*handle)->index, .first_entry = provider.information(*handle)->first_entry};
        }

        std::vector<std::uint32_t> groups;
        std::vector<GeometryFeedback> feedback;
        std::uint32_t problems = 0;
        std::uint32_t cuts = 0;
        std::uint64_t most_resident = 0;
        for (std::uint32_t update = 1; update <= 260 && problems == 0; ++update)
        {
            const GeometryLodView lod = view_at(camera_on_path(update));
            feedback.clear();
            for (std::uint32_t index = 0; index < 2; ++index)
            {
                add_feedback(*geometries[index], named[index].index, scaled(lod, provider.lod_scale_factor()), groups, feedback);
            }
            provider.submit_feedback(feedback);
            provider.update(update);
            for (std::uint32_t index = 0; index < 2; ++index)
            {
                named[index].ready = provider.state(geometries[index]->handle) == GeometryState::READY;
            }
            problems += check_copies(provider, sink, named);
            most_resident = std::max<std::uint64_t>(most_resident, provider.statistics().resident_pages);
            if (update % 5 == 0 && named[0].ready && named[1].ready)
            {
                for (std::uint32_t copy = 0; copy < provider.copies(); ++copy)
                {
                    const std::vector<std::uint32_t> words = words_of(sink, provider.page_table(copy));
                    for (const Named& each : named)
                    {
                        const std::vector<Triangle> triangles = cut_from_copy(provider, sink, each, words, lod);
                        EXPECT_FALSE(triangles.empty());
                        const std::size_t unmatched = unmatched_edges(triangles);
                        EXPECT_EQ(unmatched, 0U) << "update " << update << ", copy " << copy << ", geometry " << each.index;
                        problems += unmatched == 0 ? 0U : 1U;
                        ++cuts;
                    }
                }
            }
        }
        EXPECT_EQ(problems, 0U);
        EXPECT_GT(cuts, 200U);
        const GeometryStreamingStatistics& statistics = provider.statistics();
        EXPECT_GT(statistics.total_uploaded, pages) << "pages streamed in, evicted and streamed in again";
        EXPECT_GT(statistics.total_evicted, 0U);
        EXPECT_GT(statistics.total_hits, 0U);
        EXPECT_GT(statistics.total_misses, 0U);
        EXPECT_EQ(statistics.total_failures, 0U);
        EXPECT_LE(most_resident, slots);
        if (run.refuse_one_in != 0)
        {
            EXPECT_GT(refusing.refused(), 20U);
            EXPECT_GT(statistics.total_page_table_deferred, 0U) << "page-table changes were undone and written later";
        }
        EXPECT_GT(statistics.resolve_percentile(0.5), 0U);

        // A view whose wanted pages fit the pool, held: every wanted page becomes resident in every copy.
        std::array<float, 3> camera{};
        std::set<std::uint32_t> wanted_first;
        std::set<std::uint32_t> wanted_second;
        for (const float distance : {3.0F, 4.0F, 6.0F, 9.0F, 14.0F, 20.0F})
        {
            camera = {1.5F, 0.5F, distance};
            wanted_first = wanted_pages(*first, view_at(camera));
            wanted_second = wanted_pages(*second, view_at(camera));
            if (wanted_first.size() + wanted_second.size() + 4 <= slots)
            {
                break;
            }
        }
        ASSERT_LE(wanted_first.size() + wanted_second.size() + 4, slots);
        for (std::uint32_t update = 261; update <= 400; ++update)
        {
            feedback.clear();
            for (std::uint32_t index = 0; index < 2; ++index)
            {
                add_feedback(*geometries[index], named[index].index, view_at(camera), groups, feedback);
            }
            provider.submit_feedback(feedback);
            provider.update(update);
        }
        EXPECT_EQ(check_copies(provider, sink, named), 0U);
        for (const std::uint32_t page : wanted_first)
        {
            EXPECT_EQ(provider.page_state(first->handle, page), GeometryPageState::RESIDENT) << "first, page " << page;
        }
        for (const std::uint32_t page : wanted_second)
        {
            EXPECT_EQ(provider.page_state(second->handle, page), GeometryPageState::RESIDENT) << "second, page " << page;
        }
        EXPECT_EQ(provider.statistics().misses, 0U);
        EXPECT_EQ(provider.statistics().hits, wanted_first.size() + wanted_second.size());
        // Every copy now draws the cut every page would draw.
        for (std::uint32_t copy = 0; copy < provider.copies(); ++copy)
        {
            const std::vector<std::uint32_t> words = words_of(sink, provider.page_table(copy));
            const std::vector<Triangle> drawn = cut_from_copy(provider, sink, named[0], words, view_at(camera));
            std::vector<std::uint32_t> clusters;
            select_geometry_clusters(first->view, 0, view_at(camera), {}, clusters);
            std::size_t triangles = 0;
            for (const std::uint32_t cluster : clusters)
            {
                triangles += first->view.cluster(cluster).triangles;
            }
            EXPECT_EQ(drawn.size(), triangles) << "copy " << copy;
        }
        provider.remove_geometry(first->handle);
        provider.remove_geometry(second->handle);
    }
}

// ================================================================================================= Failures

TEST(GeometryProviderTest, DamagedPagesAreRetriedThenGivenUpAndTheirDependentsBlocked)
{
    // A page whose stored bytes are damaged fails its reads, is read again after GEOMETRY_RETRY_FRAMES, given up after
    // GEOMETRY_MAXIMUM_FAILURES: QUARANTINED, the pages depending on it BLOCKED, the geometry still drawn watertight from the
    // rest; retry_failed() lets it be read again. A damaged root page fails its geometry (ROOT_FAILED).
    ScratchDirectory scratch{test_name()};
    const std::unique_ptr<Streamed> streamed = cook(4, torus(96, 48));
    const GeometryView& view = streamed->view;
    // The pages needing each page (directly or through others): pages depend on smaller ones, so one pass in order.
    const auto needing = [&](std::uint32_t needed) -> std::set<std::uint32_t>
    {
        std::set<std::uint32_t> found;
        for (std::uint32_t page = needed + 1; page < view.page_count(); ++page)
        {
            const GeometryPage record = view.page(page);
            for (std::uint32_t entry = record.first_dependency; entry < record.first_dependency + record.dependency_count; ++entry)
            {
                const std::uint32_t dependency = view.dependency(entry);
                if (dependency == needed || found.contains(dependency))
                {
                    found.insert(page);
                    break;
                }
            }
        }
        return found;
    };
    // The page a near view wants that the fewest wanted pages need, but some do.
    const GeometryLodView near_view = view_at({0.0F, 0.4F, 1.5F}, 0.25F);
    const std::set<std::uint32_t> wanted = wanted_pages(*streamed, near_view);
    std::uint32_t damaged = view.page_count();
    std::set<std::uint32_t> dependents;
    for (const std::uint32_t page : wanted)
    {
        const std::set<std::uint32_t> found = needing(page);
        if (page >= view.root_page_count() && !found.empty() && (damaged == view.page_count() || found.size() < dependents.size()))
        {
            damaged = page;
            dependents = found;
        }
    }
    ASSERT_LT(damaged, view.page_count());
    ASSERT_FALSE(dependents.empty());
    std::vector<std::byte> pages = streamed->pages;
    pages[static_cast<std::size_t>(view.page(damaged).offset + view.page(damaged).stored / 2)] ^= std::byte{0x5A};
    Streamed damaged_streamed{.head = streamed->head, .pages = pages, .view = view, .decoded = streamed->decoded};
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    const std::array<const Streamed*, 1> geometries{&damaged_streamed};
    pack(scratch.path() / "damaged.gfxpack", geometries, filesystem, MountAccess::MAPPED);
    SimulatedGpuSink sink{kept_sink(2)};
    GeometryPageProvider provider{{.filesystem = &filesystem, .sink = &sink, .slot_bytes = SLOT_BYTES, .slots = 256, .maximum_geometries = 2, .page_table_entries = 1024}};
    const std::expected<GeometryHandle, AssetError> handle = provider.add_geometry(view);
    ASSERT_TRUE(handle);
    Named named{.streamed = streamed.get(), .index = provider.information(*handle)->index, .first_entry = provider.information(*handle)->first_entry};
    std::vector<std::uint32_t> groups;
    std::vector<GeometryFeedback> feedback;
    std::uint32_t problems = 0;
    const auto run = [&](std::uint32_t from, std::uint32_t to)
    {
        for (std::uint32_t update = from; update <= to; ++update)
        {
            feedback.clear();
            add_feedback(*streamed, named.index, near_view, groups, feedback);
            provider.submit_feedback(feedback);
            provider.update(update);
            named.ready = provider.state(*handle) == GeometryState::READY;
            problems += check_copies(provider, sink, std::span{&named, 1});
        }
    };
    run(1, 2);
    EXPECT_EQ(provider.statistics().total_failures, 1U) << "read with the first requests";
    EXPECT_EQ(provider.page_state(*handle, damaged), GeometryPageState::NOT_RESIDENT);
    run(3, 2 * GEOMETRY_RETRY_FRAMES + 10);
    EXPECT_EQ(problems, 0U);
    EXPECT_EQ(provider.statistics().total_failures, GEOMETRY_MAXIMUM_FAILURES);
    EXPECT_EQ(provider.page_state(*handle, damaged), GeometryPageState::QUARANTINED);
    EXPECT_EQ(provider.information(*handle)->quarantined_pages, 1U);
    EXPECT_EQ(provider.state(*handle), GeometryState::READY);
    for (const std::uint32_t page : dependents)
    {
        EXPECT_EQ(provider.page_state(*handle, page), GeometryPageState::BLOCKED) << "page " << page;
    }
    std::uint32_t resident_wanted = 0;
    // Every wanted page that does not need the damaged one is resident; the cut is watertight.
    for (const std::uint32_t page : wanted)
    {
        if (page != damaged && !dependents.contains(page))
        {
            EXPECT_EQ(provider.page_state(*handle, page), GeometryPageState::RESIDENT) << "page " << page;
            ++resident_wanted;
        }
    }
    EXPECT_GT(resident_wanted, view.root_page_count()) << "pages besides the damaged one's dependents streamed in";
    for (std::uint32_t copy = 0; copy < provider.copies(); ++copy)
    {
        EXPECT_EQ(unmatched_edges(cut_from_copy(provider, sink, named, words_of(sink, provider.page_table(copy)), near_view)), 0U) << "copy " << copy;
    }
    // Allowed again: read again at once, and given up again later.
    provider.retry_failed(*handle);
    EXPECT_EQ(provider.information(*handle)->quarantined_pages, 0U);
    EXPECT_EQ(provider.page_state(*handle, damaged), GeometryPageState::NOT_RESIDENT);
    run(2 * GEOMETRY_RETRY_FRAMES + 11, 2 * GEOMETRY_RETRY_FRAMES + 12);
    EXPECT_EQ(provider.statistics().total_failures, GEOMETRY_MAXIMUM_FAILURES + 1);
    EXPECT_EQ(problems, 0U);

    // A damaged root page: the geometry fails once it was given up, and only then.
    std::vector<std::byte> head = streamed->head;
    const std::span<const std::byte> root = view.root_page(0);
    head[static_cast<std::size_t>(root.data() - streamed->head.data()) + root.size() / 2] ^= std::byte{0xA5};
    const std::expected<GeometryView, AssetError> damaged_view = GeometryView::parse(head);
    ASSERT_TRUE(damaged_view) << "root pages' bytes are checked when read, not when parsed";
    const std::expected<GeometryHandle, AssetError> failing = provider.add_geometry(*damaged_view);
    ASSERT_TRUE(failing) << failing.error().message;
    std::uint32_t update = 1000;
    for (; update < 1000 + 3 * GEOMETRY_RETRY_FRAMES && provider.state(*failing) != GeometryState::ROOT_FAILED; ++update)
    {
        provider.update(update);
        EXPECT_NE(provider.state(*failing), GeometryState::READY);
    }
    EXPECT_EQ(provider.state(*failing), GeometryState::ROOT_FAILED);
    EXPECT_GE(update - 1000, 2 * GEOMETRY_RETRY_FRAMES) << "given up only after its retries";
    EXPECT_EQ(provider.page_state(*failing, 0), GeometryPageState::QUARANTINED);
    provider.retry_failed(*failing);
    EXPECT_EQ(provider.state(*failing), GeometryState::LOADING);
    provider.remove_geometry(*failing);
    EXPECT_FALSE(provider.information(*failing));
}

// ================================================================================================= Removal

TEST(GeometryProviderTest, RemovedGeometriesGiveBackTheirSlotsIndexAndEntriesOnceEveryCopyDroppedThem)
{
    // A geometry removed while three copies name its pages: until every copy was written after the removal, each copy still
    // naming one of its pages finds that page in the slot (no slot is reused early); then its index and entries are reused by
    // the next geometry added; its handle is stale.
    ScratchDirectory scratch{test_name()};
    const std::unique_ptr<Streamed> first = cook(5, torus(96, 48));
    const std::unique_ptr<Streamed> second = cook(6, torus(64, 32, 0.8F, 0.3F, {3.0F, 0.0F, 0.0F}));
    const std::unique_ptr<Streamed> third = cook(7, torus(48, 24, 0.7F, 0.25F, {-3.0F, 0.0F, 0.0F}));
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    const std::array<const Streamed*, 3> geometries{first.get(), second.get(), third.get()};
    pack(scratch.path() / "geometry.gfxpack", geometries, filesystem, MountAccess::MAPPED);
    SimulatedGpuSink sink{kept_sink(3)};
    const std::uint32_t slots = first->view.root_page_count() + second->view.root_page_count() + third->view.root_page_count() + 24;
    GeometryPageProvider provider{{.filesystem = &filesystem, .sink = &sink, .slot_bytes = SLOT_BYTES, .slots = slots, .maximum_geometries = 2, .page_table_entries = 1024}};
    std::array<Named, 2> named{};
    for (std::uint32_t index = 0; index < 2; ++index)
    {
        Streamed& streamed = const_cast<Streamed&>(*geometries[index]);
        const std::expected<GeometryHandle, AssetError> handle = provider.add_geometry(streamed.view);
        ASSERT_TRUE(handle);
        streamed.handle = *handle;
        named[index] = Named{.streamed = &streamed, .index = provider.information(*handle)->index, .first_entry = provider.information(*handle)->first_entry};
    }
    EXPECT_FALSE(provider.add_geometry(third->view)) << "maximum_geometries is 2";
    std::vector<std::uint32_t> groups;
    std::vector<GeometryFeedback> feedback;
    std::uint32_t problems = 0;
    std::uint32_t update = 0;
    const auto step = [&](bool first_wanted)
    {
        ++update;
        feedback.clear();
        const GeometryLodView lod = view_at({1.5F, 0.5F, 2.5F}, 0.5F);
        if (first_wanted)
        {
            add_feedback(*first, named[0].index, lod, groups, feedback);
        }
        add_feedback(*second, named[1].index, lod, groups, feedback);
        provider.submit_feedback(feedback);
        provider.update(update);
        for (Named& each : named)
        {
            each.ready = each.streamed->handle && provider.state(each.streamed->handle) == GeometryState::READY;
        }
    };
    for (std::uint32_t round = 0; round < 40; ++round)
    {
        step(true);
    }
    ASSERT_TRUE(named[0].ready && named[1].ready);
    const std::uint32_t resident_before = provider.statistics().resident_pages;
    const std::uint32_t first_resident = provider.information(first->handle)->resident_pages;
    ASSERT_GT(first_resident, first->view.root_page_count());

    // Removed: its pages leave the provider at once and the copies one by one; slots stay theirs until every copy dropped them.
    const GeometryHandle removed = first->handle;
    provider.remove_geometry(removed);
    const_cast<Streamed&>(*first).handle = GeometryHandle{};
    EXPECT_FALSE(provider.information(removed));
    EXPECT_EQ(provider.state(removed), GeometryState::LOADING);
    EXPECT_EQ(provider.page_state(removed, 0), GeometryPageState::NOT_RESIDENT);
    provider.remove_geometry(removed); // stale: ignored
    EXPECT_EQ(provider.statistics().resident_pages, resident_before) << "statistics change at the next update";
    for (std::uint32_t round = 0; round < 8; ++round)
    {
        step(false);
        problems += check_copies(provider, sink, named); // the removed geometry's entries still named hold its pages
        if (round == 0)
        {
            EXPECT_EQ(provider.statistics().resident_pages, resident_before - first_resident);
            std::uint32_t still_named = 0;
            for (std::uint32_t copy = 0; copy < 3; ++copy)
            {
                const std::vector<std::uint32_t> words = words_of(sink, provider.page_table(copy));
                still_named += geometry_page_valid(words[named[0].first_entry]) ? 1U : 0U;
            }
            EXPECT_EQ(still_named, 2U) << "the copy written this update dropped it; the two others still name it";
        }
    }
    EXPECT_EQ(problems, 0U);
    for (std::uint32_t copy = 0; copy < 3; ++copy)
    {
        const std::vector<std::uint32_t> words = words_of(sink, provider.page_table(copy));
        EXPECT_EQ(words[words[1] + named[0].index * GEOMETRY_RECORD_WORDS + GEOMETRY_RECORD_WORDS - 1], 0U) << "copy " << copy;
        EXPECT_TRUE(std::ranges::none_of(std::span{words}.subspan(named[0].first_entry, first->view.page_count()), geometry_page_valid)) << "copy " << copy;
    }

    // The next geometry takes its index and entries.
    const std::expected<GeometryHandle, AssetError> added = provider.add_geometry(third->view);
    ASSERT_TRUE(added) << added.error().message;
    EXPECT_EQ(provider.information(*added)->index, named[0].index);
    EXPECT_EQ(provider.information(*added)->first_entry, named[0].first_entry);
    EXPECT_NE(*added, removed);
    const_cast<Streamed&>(*third).handle = *added;
    named[0] = Named{.streamed = third.get(), .index = provider.information(*added)->index, .first_entry = provider.information(*added)->first_entry};
    for (std::uint32_t round = 0; round < 30; ++round)
    {
        ++update;
        feedback.clear();
        add_feedback(*third, named[0].index, view_at({-3.0F, 0.5F, 1.5F}, 0.5F), groups, feedback);
        add_feedback(*second, named[1].index, view_at({3.0F, 0.5F, 1.5F}, 0.5F), groups, feedback);
        provider.submit_feedback(feedback);
        provider.update(update);
        for (Named& each : named)
        {
            each.ready = provider.state(each.streamed->handle) == GeometryState::READY;
        }
        problems += check_copies(provider, sink, named);
    }
    EXPECT_EQ(problems, 0U);
    EXPECT_EQ(provider.state(*added), GeometryState::READY);
    EXPECT_GT(provider.information(*added)->resident_pages, third->view.root_page_count());
}

// ================================================================================================= Residency

TEST(GeometryProviderTest, PressureEvictsRaisesTheBiasThenRelaxes)
{
    // Under a governor's pressure the provider evicts pages unused for a few updates, keeps its pool at what remains and halves
    // the level-of-detail scale (written into every copy); without pressure for GEOMETRY_RELAX_FRAMES updates, the bias goes
    // down and the pool grows back. A governor drives it like any other provider.
    ScratchDirectory scratch{test_name()};
    const std::unique_ptr<Streamed> streamed = cook(8, torus(96, 48));
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    const std::array<const Streamed*, 1> geometries{streamed.get()};
    pack(scratch.path() / "geometry.gfxpack", geometries, filesystem, MountAccess::MAPPED);
    SimulatedGpuSink sink{kept_sink(2)};
    GeometryPageProvider provider{{.filesystem = &filesystem, .sink = &sink, .slot_bytes = SLOT_BYTES, .slots = 256, .maximum_geometries = 2, .page_table_entries = 1024, .name = "statues"}};
    EXPECT_EQ(provider.residency_name(), "statues");
    const std::expected<GeometryHandle, AssetError> handle = provider.add_geometry(streamed->view);
    ASSERT_TRUE(handle);
    const Named named{.streamed = streamed.get(), .index = provider.information(*handle)->index, .first_entry = provider.information(*handle)->first_entry, .ready = true};
    std::vector<std::uint32_t> groups;
    std::vector<GeometryFeedback> feedback;
    std::uint32_t update = 0;
    const auto step = [&](bool wanted)
    {
        ++update;
        feedback.clear();
        if (wanted)
        {
            add_feedback(*streamed, named.index, scaled(view_at({0.0F, 0.4F, 1.5F}, 0.25F), provider.lod_scale_factor()), groups, feedback);
        }
        provider.submit_feedback(feedback);
        provider.update(update);
    };
    for (std::uint32_t round = 0; round < 40; ++round)
    {
        step(true);
    }
    const std::uint32_t resident = provider.statistics().resident_pages;
    ASSERT_GT(resident, streamed->view.root_page_count() + 4);
    EXPECT_EQ(provider.usage(MemoryTier::GPU), std::uint64_t{resident} * SLOT_BYTES + streamed->head.size());
    EXPECT_EQ(provider.shrink(MemoryTier::CPU, 1U << 30U, ResidencyPressure::CRITICAL), 0U);

    // Recently used pages are protected; once unused, they go (never a root page), and the bias rises once per update.
    EXPECT_EQ(provider.shrink(MemoryTier::GPU, 1U << 30U, ResidencyPressure::NORMAL), 0U);
    EXPECT_EQ(provider.lod_bias(), 0U) << "no bias without pressure";
    for (std::uint32_t round = 0; round < GEOMETRY_PROTECTED_FRAMES + 1; ++round)
    {
        step(false);
    }
    const std::uint64_t freed = provider.shrink(MemoryTier::GPU, 1U << 30U, ResidencyPressure::HIGH);
    EXPECT_EQ(freed, std::uint64_t{resident - streamed->view.root_page_count()} * SLOT_BYTES);
    EXPECT_EQ(provider.lod_bias(), 1U);
    static_cast<void>(provider.shrink(MemoryTier::GPU, 1, ResidencyPressure::CRITICAL));
    EXPECT_EQ(provider.lod_bias(), 1U) << "raised once per update";
    EXPECT_EQ(provider.lod_scale_factor(), 0.5F);
    EXPECT_EQ(provider.statistics().resident_pages, streamed->view.root_page_count());
    EXPECT_EQ(provider.statistics().capacity_pages, streamed->view.root_page_count() + 1);
    std::uint32_t problems = 0;
    for (std::uint32_t round = 0; round < 3; ++round)
    {
        step(true);
        problems += check_copies(provider, sink, std::span{&named, 1});
    }
    EXPECT_EQ(problems, 0U);
    for (std::uint32_t copy = 0; copy < provider.copies(); ++copy)
    {
        const std::vector<std::uint32_t> words = words_of(sink, provider.page_table(copy));
        EXPECT_EQ(geometry_lod_scale_factor(words), 0.5F) << "copy " << copy;
        EXPECT_EQ(words[7], 1U) << "copy " << copy;
    }
    EXPECT_LE(provider.statistics().resident_pages, streamed->view.root_page_count() + 1) << "the pool kept at its size";

    // Quiet updates under a governor with room to spare relax the bias and grow the pool back.
    ResidencyGovernor governor{{.gpu_budget = 1ULL << 40U}};
    governor.add(provider);
    for (std::uint32_t round = 0; round < GEOMETRY_RELAX_FRAMES + 10; ++round)
    {
        step(true);
        static_cast<void>(governor.update());
    }
    EXPECT_EQ(provider.lod_bias(), 0U);
    EXPECT_GT(provider.statistics().capacity_pages, streamed->view.root_page_count() + 1);
    EXPECT_GT(provider.statistics().resident_pages, streamed->view.root_page_count() + 1);
    for (std::uint32_t round = 0; round < 3; ++round)
    {
        step(true);
        problems += check_copies(provider, sink, std::span{&named, 1});
    }
    EXPECT_EQ(problems, 0U);
    EXPECT_EQ(geometry_lod_scale_factor(words_of(sink, provider.current_page_table())), 1.0F);

    // A budget below the usage: the governor's update shrinks the provider, which raises its bias.
    governor.set_budget(MemoryTier::GPU, provider.usage(MemoryTier::GPU) / 2);
    step(true);
    static_cast<void>(governor.update());
    EXPECT_EQ(provider.lod_bias(), 1U);
    EXPECT_NE(governor.pressure(MemoryTier::GPU), ResidencyPressure::NORMAL);
    governor.remove(provider);
}

TEST(GeometryProviderTest, MassEvictionsWhileStagingRunsOutKeepEveryCopyClosed)
{
    // Cycles of streaming most pages in, then evicting them at once under pressure, with one staging allocation in three
    // refused: copies are written in part — clears from the finest page down, sets from the coarsest page up — and every copy
    // stays closed under dependencies, each slot holding its page.
    ScratchDirectory scratch{test_name()};
    const std::unique_ptr<Streamed> streamed = cook(13, torus(96, 48));
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    const std::array<const Streamed*, 1> geometries{streamed.get()};
    pack(scratch.path() / "geometry.gfxpack", geometries, filesystem, MountAccess::MAPPED);
    SimulatedGpuSink sink{kept_sink(3)};
    RefusingSink refusing{sink, 3};
    GeometryPageProvider provider{{.filesystem = &filesystem, .sink = &refusing, .slot_bytes = SLOT_BYTES, .slots = 256, .maximum_geometries = 2,
                                   .page_table_entries = 1024, .page_table_bytes_per_frame = 0}};
    const std::expected<GeometryHandle, AssetError> handle = provider.add_geometry(streamed->view);
    ASSERT_TRUE(handle);
    Named named{.streamed = streamed.get(), .index = provider.information(*handle)->index, .first_entry = provider.information(*handle)->first_entry};
    std::vector<std::uint32_t> groups;
    std::vector<GeometryFeedback> feedback;
    std::uint32_t problems = 0;
    std::uint32_t update = 0;
    std::uint32_t most_evicted = 0;
    const auto step = [&](bool wanted)
    {
        ++update;
        feedback.clear();
        if (wanted)
        {
            add_feedback(*streamed, named.index, view_at({0.0F, 0.4F, 1.5F}, 0.25F), groups, feedback);
        }
        provider.submit_feedback(feedback);
        provider.update(update);
        named.ready = provider.state(*handle) == GeometryState::READY;
        problems += check_copies(provider, sink, std::span{&named, 1});
    };
    for (std::uint32_t cycle = 0; cycle < 8 && problems == 0; ++cycle)
    {
        for (std::uint32_t round = 0; round < 20; ++round)
        {
            step(true);
        }
        for (std::uint32_t round = 0; round < GEOMETRY_PROTECTED_FRAMES + 1; ++round)
        {
            step(false);
        }
        // Evicted a third at a time (least recently used leaves first: the copies' clears interleave with pages kept), then
        // what remains at once.
        const std::uint32_t evictable = provider.statistics().resident_pages - streamed->view.root_page_count();
        for (std::uint32_t part = 0; part < 4; ++part)
        {
            const std::uint32_t before = provider.statistics().resident_pages;
            const std::uint64_t bytes = part < 3 ? std::uint64_t{std::max(1U, evictable / 3)} * SLOT_BYTES : 1ULL << 40U;
            static_cast<void>(provider.shrink(MemoryTier::GPU, bytes, ResidencyPressure::HIGH));
            most_evicted = std::max(most_evicted, before - provider.statistics().resident_pages);
            for (std::uint32_t round = 0; round < 2; ++round)
            {
                step(false);
            }
        }
        // Back to a full pool.
        for (std::uint32_t round = 0; round < GEOMETRY_RELAX_FRAMES + 1; ++round)
        {
            ++update;
            provider.update(update);
        }
    }
    EXPECT_EQ(problems, 0U);
    EXPECT_GT(most_evicted, 4U);
    EXPECT_GT(refusing.refused(), 20U);
    EXPECT_GT(provider.statistics().total_page_table_deferred, 0U);
}

// ================================================================================================= Refusals

TEST(GeometryProviderTest, WhatCannotBeStreamedIsRefused)
{
    ScratchDirectory scratch{test_name()};
    const std::unique_ptr<Streamed> small = cook(9, torus(96, 48));
    const std::unique_ptr<Streamed> large = cook(10, torus(96, 48), GeometryCookSettings{.cluster_triangles = 64, .page_bytes = 32U * 1024U});
    const std::unique_ptr<Streamed> compressed = cook(11, torus(64, 32));
    const std::unique_ptr<Streamed> missing = cook(12, torus(64, 32));
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    const std::array<const Streamed*, 2> plain{small.get(), large.get()};
    pack(scratch.path() / "plain.gfxpack", plain, filesystem, MountAccess::MAPPED);
    const std::array<const Streamed*, 1> zstd{compressed.get()};
    pack(scratch.path() / "compressed.gfxpack", zstd, filesystem, MountAccess::MAPPED, CompressionKind::ZSTD);
    const std::array<const Streamed*, 1> without{missing.get()};
    pack(scratch.path() / "without.gfxpack", without, filesystem, MountAccess::MAPPED, CompressionKind::NONE, true);
    SimulatedGpuSink sink{kept_sink(2)};

    // Descriptions.
    const auto refused = [&](GeometryPageProviderDescription description)
    {
        EXPECT_THROW(GeometryPageProvider{std::move(description)}, AssetManagerError);
    };
    refused({.sink = &sink});
    refused({.filesystem = &filesystem});
    refused({.filesystem = &filesystem, .sink = &sink, .slot_bytes = 8U * 1024U});
    refused({.filesystem = &filesystem, .sink = &sink, .slot_bytes = SLOT_BYTES + 8});
    refused({.filesystem = &filesystem, .sink = &sink, .slots = 0});
    refused({.filesystem = &filesystem, .sink = &sink, .maximum_geometries = MAXIMUM_STREAMED_GEOMETRIES + 1});
    refused({.filesystem = &filesystem, .sink = &sink, .frames_in_flight = 9});
    refused({.filesystem = &filesystem, .sink = &sink, .demand_decay = 0.0F});
    SimulatedGpuSink little{kept_sink(2, 24U * 1024U)};
    refused({.filesystem = &filesystem, .sink = &little, .slot_bytes = SLOT_BYTES, .page_table_entries = 1024}); // a page and the table's reserve
    refused({.filesystem = &filesystem, .sink = &little, .slot_bytes = SLOT_BYTES, .page_table_entries = 8192, .page_table_bytes_per_frame = 0}); // a whole table

    // Geometries.
    const std::uint32_t roots = small->view.root_page_count();
    GeometryPageProvider provider{{.filesystem = &filesystem, .sink = &sink, .slot_bytes = SLOT_BYTES, .slots = roots + 1 + roots, .maximum_geometries = 2,
                                   .page_table_entries = small->view.page_count() + small->view.page_count() / 2}};
    const auto code = [&](const GeometryView& view)
    {
        const std::expected<GeometryHandle, AssetError> handle = provider.add_geometry(view);
        return handle ? AssetErrorCode::NONE : handle.error().code;
    };
    EXPECT_EQ(code(GeometryView{}), AssetErrorCode::CORRUPT);
    EXPECT_EQ(code(large->view), AssetErrorCode::WRONG_TYPE) << "its pages decode to more than a slot";
    EXPECT_EQ(code(compressed->view), AssetErrorCode::CORRUPT) << "page data compressed in its pack";
    EXPECT_EQ(code(missing->view), AssetErrorCode::NOT_FOUND) << "page data in no mounted pack";
    const std::expected<GeometryHandle, AssetError> added = provider.add_geometry(small->view);
    ASSERT_TRUE(added) << added.error().message;
    EXPECT_EQ(code(small->view), AssetErrorCode::LIMIT_EXCEEDED) << "the page table has no room for a second copy's entries";
    EXPECT_EQ(provider.information(*added)->index, 0U) << "refusals take no index";

    // Feedback naming no geometry or page is dropped.
    const std::array feedback{GeometryFeedback{.geometry = 0, .page = 0}, GeometryFeedback{.geometry = 1, .page = 0},
                              GeometryFeedback{.geometry = 0, .page = small->view.page_count()}, GeometryFeedback{.geometry = 70000, .page = 0}};
    provider.submit_feedback(feedback);
    provider.update(1);
    EXPECT_EQ(provider.statistics().feedback_entries, 4U);
    EXPECT_EQ(provider.statistics().feedback_dropped, 3U);
    EXPECT_EQ(provider.page(*added, small->view.page_count()), 0U);
    EXPECT_EQ(provider.page_state(*added, small->view.page_count()), GeometryPageState::NOT_RESIDENT);
    EXPECT_TRUE(provider.copy_words(5).empty());
    EXPECT_FALSE(provider.page_table(5));
}

} // namespace
