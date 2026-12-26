// Virtualized geometry (AM7.1): meshes cooked into cluster graphs, hierarchies and pages — a Hilbert curve that visits face
// neighbors one after another; toruses whose graphs pass the validator; cuts from random views, with every page resident or
// only pages whose dependencies are, that are watertight (every directed edge matched by its reverse) and cover the surface
// once; whole levels as cuts; open meshes keeping their borders; monotonic spheres and errors, a violation found by the
// validator; the same bytes on one thread and eight; damaged heads, pages and footers found or walked safely; cuts exported
// as binary glTF and read back by the glTF importer; settings and sources refused. The DGF codec (AM7.4): pages that decode
// to what meshoptimizer's pages decode to, clusters too wide for DGF's offsets through the fallback streams, damaged DGF
// pages found or decoded safely.
#include <gtest/gtest.h>

import std;
import gfx.core.binary;
import gfx.core.jobs;
import gfx.assets.import;

namespace
{

using namespace gfx;
using namespace gfx::assets;

/// A mesh to cook.
struct TestMesh
{
    std::vector<std::array<float, 3>> positions{};
    std::vector<std::array<float, 3>> normals{};
    std::vector<std::array<float, 2>> uvs{};
    std::vector<std::uint32_t> indices{};

    [[nodiscard]] auto source(std::uint32_t material = 0) const -> GeometryMeshSource
    {
        return GeometryMeshSource{.positions = positions, .normals = normals, .uvs = uvs, .indices = indices, .material = material};
    }
};

/// A torus around Y (radii @p major and @p minor) of @p around × @p tube quads, centered at @p center; its seams duplicate
/// vertices (texture coordinates from 0 to 1), so only positions close it.
auto
torus(std::uint32_t around,
      std::uint32_t tube,
      float major = 1.0F,
      float minor = 0.35F,
      std::array<float, 3> center = {}) -> TestMesh
{
    TestMesh mesh;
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

/// A bumpy square of @p cells × @p cells quads over [0, 1] in x and z (an open mesh: its border is the square's).
auto
terrain(std::uint32_t cells) -> TestMesh
{
    TestMesh mesh;
    for (std::uint32_t z = 0; z <= cells; ++z)
    {
        for (std::uint32_t x = 0; x <= cells; ++x)
        {
            const float fx = static_cast<float>(x) / static_cast<float>(cells);
            const float fz = static_cast<float>(z) / static_cast<float>(cells);
            mesh.positions.push_back({fx, 0.04F * std::sin(fx * 17.0F) * std::cos(fz * 11.0F) + 0.02F * std::sin((fx + fz) * 41.0F), fz});
            mesh.normals.push_back({0.0F, 1.0F, 0.0F});
            mesh.uvs.push_back({fx, fz});
        }
    }
    for (std::uint32_t z = 0; z < cells; ++z)
    {
        for (std::uint32_t x = 0; x < cells; ++x)
        {
            const std::uint32_t a = z * (cells + 1) + x;
            const std::uint32_t b = a + cells + 1;
            mesh.indices.insert(mesh.indices.end(), {a, b, a + 1, a + 1, b, b + 1});
        }
    }
    return mesh;
}

/// A sphere of @p rings × @p segments around @p center (no normals or texture coordinates), its poles as fans.
auto
sphere(std::uint32_t rings,
       std::uint32_t segments,
       float radius,
       std::array<float, 3> center) -> TestMesh
{
    TestMesh mesh;
    constexpr float PI = 3.14159265358979F;
    mesh.positions.push_back({center[0], center[1] + radius, center[2]});
    for (std::uint32_t ring = 1; ring < rings; ++ring)
    {
        const float theta = static_cast<float>(ring) / static_cast<float>(rings) * PI;
        for (std::uint32_t segment = 0; segment < segments; ++segment)
        {
            const float phi = static_cast<float>(segment) / static_cast<float>(segments) * 2.0F * PI;
            mesh.positions.push_back({center[0] + radius * std::sin(theta) * std::cos(phi), center[1] + radius * std::cos(theta),
                                      center[2] + radius * std::sin(theta) * std::sin(phi)});
        }
    }
    mesh.positions.push_back({center[0], center[1] - radius, center[2]});
    const auto at = [&](std::uint32_t ring, std::uint32_t segment) { return 1 + (ring - 1) * segments + segment % segments; };
    const auto bottom = static_cast<std::uint32_t>(mesh.positions.size() - 1);
    for (std::uint32_t segment = 0; segment < segments; ++segment)
    {
        mesh.indices.insert(mesh.indices.end(), {0, at(1, segment + 1), at(1, segment)});
        mesh.indices.insert(mesh.indices.end(), {bottom, at(rings - 1, segment), at(rings - 1, segment + 1)});
        for (std::uint32_t ring = 1; ring + 1 < rings; ++ring)
        {
            const std::uint32_t a = at(ring, segment);
            const std::uint32_t b = at(ring, segment + 1);
            const std::uint32_t c = at(ring + 1, segment);
            const std::uint32_t d = at(ring + 1, segment + 1);
            mesh.indices.insert(mesh.indices.end(), {a, b, c, b, d, c});
        }
    }
    return mesh;
}

/// A cooked geometry and its view.
struct Cooked
{
    CookedGeometry geometry{};
    GeometryView view{};
    GeometryCookStatistics statistics{};
};

/// The pack key of the tests' page data.
constexpr AssetKey PAGES{.guid = AssetGuid{0x1234'5678'9ABC'DEF0ULL, 0x0FED'CBA9'8765'4321ULL}, .variant = 0};

/// @p meshes cooked with @p settings (on @p scheduler), checked to parse.
auto
cook(std::span<const GeometryMeshSource> meshes,
     const GeometryCookSettings& settings,
     JobScheduler* scheduler = nullptr) -> Cooked
{
    Cooked cooked{};
    std::expected<CookedGeometry, ImportError> geometry = cook_geometry(meshes, settings, PAGES, scheduler, &cooked.statistics);
    if (!geometry)
    {
        ADD_FAILURE() << geometry.error().message;
        return cooked;
    }
    cooked.geometry = std::move(*geometry);
    std::expected<GeometryView, AssetError> view = GeometryView::parse(cooked.geometry.head);
    if (!view)
    {
        ADD_FAILURE() << view.error().message;
        return cooked;
    }
    cooked.view = *view;
    return cooked;
}

/// A triangle as positions.
using Triangle = std::array<std::array<float, 3>, 3>;

/// Every page of @p view decoded.
auto
decode_pages(const GeometryView& view,
             std::span<const std::byte> data) -> std::vector<std::vector<std::byte>>
{
    MemoryGeometryPageReader reader{data};
    std::vector<std::vector<std::byte>> pages;
    for (std::uint32_t page = 0; page < view.page_count(); ++page)
    {
        std::expected<std::vector<std::byte>, AssetError> decoded = decode_geometry_page(view, reader, page);
        if (!decoded)
        {
            ADD_FAILURE() << "page " << page << ": " << decoded.error().message;
            pages.emplace_back();
            continue;
        }
        pages.push_back(std::move(*decoded));
    }
    return pages;
}

/// The triangles of @p clusters, from their decoded pages.
auto
triangles_of(const GeometryView& view,
             const std::vector<std::vector<std::byte>>& pages,
             std::span<const std::uint32_t> clusters) -> std::vector<Triangle>
{
    std::vector<Triangle> triangles;
    const std::uint32_t stride = view.vertex_stride();
    for (const std::uint32_t cluster : clusters)
    {
        const std::uint32_t page = view.group(view.cluster(cluster).group).page;
        const GeometryPage record = view.page(page);
        const std::span<const std::byte> decoded = pages[page];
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
    return triangles;
}

/// A position's bits (exact equality).
using PositionKey = std::array<std::uint32_t, 3>;

[[nodiscard]] auto
key_of(const std::array<float, 3>& position) -> PositionKey
{
    return {std::bit_cast<std::uint32_t>(position[0]), std::bit_cast<std::uint32_t>(position[1]), std::bit_cast<std::uint32_t>(position[2])};
}

/// The directed edges of @p triangles not matched by a reverse edge (each as many times as it is in excess).
auto
unmatched_edges(std::span<const Triangle> triangles) -> std::vector<std::pair<std::array<float, 3>, std::array<float, 3>>>
{
    std::map<std::pair<PositionKey, PositionKey>, std::int64_t> balance;
    std::map<PositionKey, std::array<float, 3>> positions;
    for (const Triangle& triangle : triangles)
    {
        for (std::size_t corner = 0; corner < 3; ++corner)
        {
            const PositionKey from = key_of(triangle[corner]);
            const PositionKey to = key_of(triangle[(corner + 1) % 3]);
            positions[from] = triangle[corner];
            ++balance[{from, to}];
            --balance[{to, from}];
        }
    }
    std::vector<std::pair<std::array<float, 3>, std::array<float, 3>>> unmatched;
    for (const auto& [edge, count] : balance)
    {
        for (std::int64_t copy = 0; copy < count; ++copy)
        {
            unmatched.emplace_back(positions[edge.first], positions[edge.second]);
        }
    }
    return unmatched;
}

/// The area of @p triangles.
auto
area_of(std::span<const Triangle> triangles) -> double
{
    double area = 0.0;
    for (const Triangle& triangle : triangles)
    {
        std::array<double, 3> e1{};
        std::array<double, 3> e2{};
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            e1[axis] = static_cast<double>(triangle[1][axis]) - static_cast<double>(triangle[0][axis]);
            e2[axis] = static_cast<double>(triangle[2][axis]) - static_cast<double>(triangle[0][axis]);
        }
        const double x = e1[1] * e2[2] - e1[2] * e2[1];
        const double y = e1[2] * e2[0] - e1[0] * e2[2];
        const double z = e1[0] * e2[1] - e1[1] * e2[0];
        area += 0.5 * std::sqrt(x * x + y * y + z * z);
    }
    return area;
}

/// A residency where every root page is resident and each other page is, with probability @p probability, when every page it
/// depends on is.
auto
random_residency(const GeometryView& view,
                 std::mt19937& random,
                 double probability) -> std::vector<std::uint64_t>
{
    std::vector<std::uint64_t> resident((view.page_count() + 63) / 64);
    std::bernoulli_distribution chosen{probability};
    for (std::uint32_t page = 0; page < view.page_count(); ++page)
    {
        const GeometryPage record = view.page(page);
        bool ready = page < view.root_page_count() || chosen(random);
        for (std::uint32_t entry = 0; entry < record.dependency_count && ready; ++entry)
        {
            const std::uint32_t needed = view.dependency(record.first_dependency + entry);
            ready = ((resident[needed / 64] >> (needed % 64)) & 1U) != 0;
        }
        if (ready)
        {
            resident[page / 64] |= std::uint64_t{1} << (page % 64);
        }
    }
    return resident;
}

/// A random view around the origin at a distance of @p near to @p far, its threshold 0.5 to 8 pixels on 1080.
auto
random_view(std::mt19937& random,
            float near,
            float far) -> GeometryLodView
{
    std::normal_distribution<float> direction{0.0F, 1.0F};
    std::uniform_real_distribution<float> distance{near, far};
    std::uniform_real_distribution<float> threshold{0.5F, 8.0F};
    std::array<float, 3> camera{direction(random), direction(random), direction(random)};
    const float length = std::sqrt(camera[0] * camera[0] + camera[1] * camera[1] + camera[2] * camera[2]);
    const float at = distance(random);
    for (float& axis : camera)
    {
        axis = axis / length * at;
    }
    return GeometryLodView{.camera = camera, .lod_scale = geometry_lod_scale(1.5F, 1080.0F, threshold(random)), .near_distance = 0.01F};
}

/// The settings of most tests: small clusters and pages, so a few thousand triangles make several levels and pages.
constexpr GeometryCookSettings SMALL{.cluster_triangles = 64, .page_bytes = 16U * 1024U};

// ================================================================================================= Ordering

TEST(GeometryCookTest, HilbertCurveVisitsFaceNeighborsOneAfterAnother)
{
    for (const std::uint32_t bits : {1U, 2U, 3U, 4U})
    {
        const std::uint32_t side = 1U << bits;
        std::vector<std::array<std::uint32_t, 3>> cells(std::size_t{side} * side * side, {~0U, ~0U, ~0U});
        for (std::uint32_t z = 0; z < side; ++z)
        {
            for (std::uint32_t y = 0; y < side; ++y)
            {
                for (std::uint32_t x = 0; x < side; ++x)
                {
                    const std::uint64_t index = hilbert_index_3d(x, y, z, bits);
                    ASSERT_LT(index, cells.size());
                    ASSERT_EQ(cells[index][0], ~0U) << "two cells at index " << index;
                    cells[index] = {x, y, z};
                }
            }
        }
        for (std::size_t index = 1; index < cells.size(); ++index)
        {
            std::uint32_t steps = 0;
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                steps += cells[index][axis] > cells[index - 1][axis] ? cells[index][axis] - cells[index - 1][axis] : cells[index - 1][axis] - cells[index][axis];
            }
            EXPECT_EQ(steps, 1U) << "bits " << bits << ", index " << index;
        }
    }
    static_assert(hilbert_index_3d(0, 0, 0, 10) == 0, "the curve starts at the origin");
}

// ================================================================================================= Graphs

TEST(GeometryCookTest, TorusesBuildGraphsThatPassTheValidator)
{
    const TestMesh mesh = torus(96, 48);
    const std::array sources{mesh.source(3)};
    const Cooked cooked = cook(sources, SMALL);
    ASSERT_TRUE(cooked.view.valid());
    const GeometryView& view = cooked.view;
    MemoryGeometryPageReader reader{cooked.geometry.pages};
    EXPECT_EQ(validate_geometry(view, reader), std::vector<std::string>{});

    // Counts as the statistics and the mesh's record say them.
    EXPECT_EQ(view.mesh_count(), 1U);
    const GeometryMesh record = view.mesh(0);
    EXPECT_EQ(record.material, 3U);
    EXPECT_EQ(record.triangles, 96U * 48U * 2U);
    EXPECT_EQ(record.groups, view.group_count());
    EXPECT_EQ(record.clusters, view.cluster_count());
    EXPECT_GE(record.levels, 4U) << "a few thousand triangles simplify over several levels";
    EXPECT_EQ(cooked.statistics.triangles, record.triangles);
    EXPECT_EQ(cooked.statistics.pages, view.page_count());
    EXPECT_GE(view.root_page_count(), 1U);
    EXPECT_GT(view.page_count(), view.root_page_count() + 4) << "16 KiB pages split the finer levels";
    EXPECT_EQ(view.attributes(), GeometryAttribute::NORMAL | GeometryAttribute::UV0);
    EXPECT_EQ(view.pages(), PAGES);
    EXPECT_EQ(view.hierarchy_depth(), cooked.statistics.hierarchy_depth);
    EXPECT_GT(cooked.statistics.stored_bytes, 0U);
    EXPECT_LT(cooked.statistics.stored_bytes, cooked.statistics.decoded_bytes) << "encoded and compressed pages are smaller than decoded ones";

    // The finest level is the mesh itself: every triangle once, the surface closed.
    const std::vector<std::vector<std::byte>> pages = decode_pages(view, cooked.geometry.pages);
    std::vector<std::uint32_t> finest;
    select_geometry_level(view, 0, 0, finest);
    EXPECT_EQ(finest.size(), record.finest_clusters);
    const std::vector<Triangle> triangles = triangles_of(view, pages, finest);
    EXPECT_EQ(triangles.size(), record.triangles);
    EXPECT_TRUE(unmatched_edges(triangles).empty());

    // Groups by page, terminal ones (infinite error) exactly in the root pages, levels coarse to fine.
    std::uint32_t previous_level = std::numeric_limits<std::uint32_t>::max();
    bool terminal = true;
    for (std::uint32_t index = 0; index < view.group_count(); ++index)
    {
        const GeometryGroup group = view.group(index);
        EXPECT_EQ(std::isinf(group.error), group.page < view.root_page_count()) << "group " << index;
        if (terminal && !std::isinf(group.error))
        {
            terminal = false;
            previous_level = std::numeric_limits<std::uint32_t>::max();
        }
        EXPECT_LE(group.level, previous_level) << "groups are ordered coarse to fine";
        previous_level = group.level;
    }
}

TEST(GeometryCookTest, CutsAreWatertightFromAnyViewWithAnyResidency)
{
    const TestMesh mesh = torus(96, 48);
    const std::array sources{mesh.source()};
    const Cooked cooked = cook(sources, SMALL);
    ASSERT_TRUE(cooked.view.valid());
    const GeometryView& view = cooked.view;
    const std::vector<std::vector<std::byte>> pages = decode_pages(view, cooked.geometry.pages);
    std::vector<std::uint32_t> finest;
    select_geometry_level(view, 0, 0, finest);
    const double surface = area_of(triangles_of(view, pages, finest));

    // Views near and far, every page resident or a random set closed under dependencies (the root pages alone too).
    std::mt19937 random{20261206};
    std::vector<std::uint32_t> clusters;
    std::size_t fewest = std::numeric_limits<std::size_t>::max();
    std::size_t most = 0;
    for (std::uint32_t round = 0; round < 240; ++round)
    {
        const GeometryLodView lod = random_view(random, 0.2F, 60.0F);
        const double probability = round % 3 == 0 ? 1.0 : round % 3 == 1 ? 0.6 : 0.0;
        const std::vector<std::uint64_t> resident = probability == 1.0 ? std::vector<std::uint64_t>{} : random_residency(view, random, probability);
        clusters.clear();
        GeometryTraversalStatistics statistics{};
        select_geometry_clusters(view, 0, lod, resident, clusters, &statistics);
        ASSERT_FALSE(clusters.empty());
        EXPECT_EQ(statistics.clusters, clusters.size());
        const std::vector<Triangle> triangles = triangles_of(view, pages, clusters);
        const auto unmatched = unmatched_edges(triangles);
        ASSERT_TRUE(unmatched.empty()) << "round " << round << ": " << unmatched.size() << " edges unmatched (" << triangles.size() << " triangles)";
        const double area = area_of(triangles);
        EXPECT_GT(area, 0.6 * surface) << "round " << round;
        EXPECT_LT(area, 1.05 * surface) << "round " << round << ": part of the surface drawn twice";
        fewest = std::min(fewest, triangles.size());
        most = std::max(most, triangles.size());

        // Each cluster drawn obeys the rule: its group not coarse enough, the group it refines (if any) coarse enough.
        for (const std::uint32_t cluster : clusters)
        {
            const GeometryCluster record = view.cluster(cluster);
            const GeometryGroup group = view.group(record.group);
            EXPECT_FALSE(geometry_lod_ok(group.sphere, group.error, lod));
        }
    }
    EXPECT_LT(fewest * 8, most) << "far views draw much coarser levels than near ones";
}

TEST(GeometryCookTest, WholeLevelsAreWatertightCuts)
{
    const TestMesh mesh = torus(80, 40);
    const std::array sources{mesh.source()};
    const Cooked cooked = cook(sources, SMALL);
    ASSERT_TRUE(cooked.view.valid());
    const std::vector<std::vector<std::byte>> pages = decode_pages(cooked.view, cooked.geometry.pages);
    std::size_t previous = std::numeric_limits<std::size_t>::max();
    for (std::uint32_t level = 0; level < cooked.view.mesh(0).levels; ++level)
    {
        std::vector<std::uint32_t> clusters;
        select_geometry_level(cooked.view, 0, level, clusters);
        const std::vector<Triangle> triangles = triangles_of(cooked.view, pages, clusters);
        EXPECT_TRUE(unmatched_edges(triangles).empty()) << "level " << level;
        EXPECT_LE(triangles.size(), previous) << "level " << level;
        previous = triangles.size();
    }
}

TEST(GeometryCookTest, OpenMeshesKeepTheirBorders)
{
    const TestMesh mesh = terrain(64);
    const std::array sources{mesh.source()};
    const Cooked cooked = cook(sources, SMALL);
    ASSERT_TRUE(cooked.view.valid());
    const GeometryView& view = cooked.view;
    MemoryGeometryPageReader reader{cooked.geometry.pages};
    EXPECT_EQ(validate_geometry(view, reader), std::vector<std::string>{});
    const std::vector<std::vector<std::byte>> pages = decode_pages(view, cooked.geometry.pages);
    const GeometryMesh record = view.mesh(0);

    // The border of the finest level: every edge of the square's sides, 4 × 64 of them.
    std::vector<std::uint32_t> finest;
    select_geometry_level(view, 0, 0, finest);
    auto border = unmatched_edges(triangles_of(view, pages, finest));
    std::ranges::sort(border);
    EXPECT_EQ(border.size(), 4U * 64U);
    std::mt19937 random{7};
    std::vector<std::uint32_t> clusters;
    for (std::uint32_t round = 0; round < 60; ++round)
    {
        GeometryLodView lod = random_view(random, 0.1F, 20.0F);
        lod.camera[0] += 0.5F;
        lod.camera[2] += 0.5F;
        const std::vector<std::uint64_t> resident = round % 2 == 0 ? std::vector<std::uint64_t>{} : random_residency(view, random, 0.5);
        clusters.clear();
        select_geometry_clusters(view, 0, lod, resident, clusters);
        const std::vector<Triangle> triangles = triangles_of(view, pages, clusters);

        // The unmatched edges are the square's border, whole: on its sides, as long as they are (in x and z), and every level
        // keeps every border edge (locked: tiles meet their neighbors, holes stay sealed).
        double length = 0.0;
        auto edges = unmatched_edges(triangles);
        std::ranges::sort(edges);
        EXPECT_EQ(edges, border) << "round " << round;
        for (const auto& [from, to] : edges)
        {
            const bool on_x = (from[0] == record.minimum[0] && to[0] == record.minimum[0]) || (from[0] == record.maximum[0] && to[0] == record.maximum[0]);
            const bool on_z = (from[2] == record.minimum[2] && to[2] == record.minimum[2]) || (from[2] == record.maximum[2] && to[2] == record.maximum[2]);
            ASSERT_TRUE(on_x || on_z) << "round " << round << ": an unmatched edge inside the square";
            length += std::hypot(static_cast<double>(to[0]) - static_cast<double>(from[0]), static_cast<double>(to[2]) - static_cast<double>(from[2]));
        }
        const double perimeter = 2.0 * (static_cast<double>(record.maximum[0]) - static_cast<double>(record.minimum[0]))
                                 + 2.0 * (static_cast<double>(record.maximum[2]) - static_cast<double>(record.minimum[2]));
        EXPECT_NEAR(length, perimeter, 1e-4) << "round " << round;
    }
}

// ================================================================================================= Monotonicity

TEST(GeometryCookTest, SpheresAndErrorsAreMonotonicAndViolationsAreFound)
{
    const TestMesh mesh = torus(64, 32);
    const std::array sources{mesh.source()};
    const Cooked cooked = cook(sources, SMALL);
    ASSERT_TRUE(cooked.view.valid());
    const GeometryView& view = cooked.view;

    // Every relation, exactly (double), with the format's margins: a group's sphere holds the spheres of the groups it was made
    // from, its error is above theirs.
    std::uint32_t relations = 0;
    for (std::uint32_t index = 0; index < view.cluster_count(); ++index)
    {
        const GeometryCluster cluster = view.cluster(index);
        if (cluster.refined == GEOMETRY_NO_GROUP)
        {
            continue;
        }
        ++relations;
        const GeometryGroup group = view.group(cluster.group);
        const GeometryGroup refined = view.group(cluster.refined);
        double distance = 0.0;
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            const double delta = static_cast<double>(group.sphere.center[axis]) - static_cast<double>(refined.sphere.center[axis]);
            distance += delta * delta;
        }
        EXPECT_GE(static_cast<double>(group.sphere.radius), (std::sqrt(distance) + static_cast<double>(refined.sphere.radius)) * (1.0 + GEOMETRY_RADIUS_MARGIN) * (1.0 - 1e-7));
        EXPECT_GE(static_cast<double>(group.error), static_cast<double>(refined.error) * (1.0 + GEOMETRY_ERROR_MARGIN) * (1.0 - 1e-7));
        EXPECT_GT(group.level, refined.level);
    }
    EXPECT_GT(relations, 40U);

    // A group's sphere shrunk, then its error lowered, in the head and its footer: the validator names it.
    std::uint32_t victim = GEOMETRY_NO_GROUP;
    std::uint32_t refined_group = 0;
    for (std::uint32_t index = 0; index < view.cluster_count() && victim == GEOMETRY_NO_GROUP; ++index)
    {
        const GeometryCluster cluster = view.cluster(index);
        if (cluster.refined != GEOMETRY_NO_GROUP && !std::isinf(view.group(cluster.group).error))
        {
            victim = cluster.group;
            refined_group = cluster.refined;
        }
    }
    ASSERT_NE(victim, GEOMETRY_NO_GROUP);
    const auto damaged = [&](std::size_t field, float value) {
        std::vector<std::byte> head = cooked.geometry.head;
        std::vector<std::byte> data = cooked.geometry.pages;
        const std::size_t at = view.section(GeometrySection::GROUPS).first + std::size_t{victim} * GEOMETRY_GROUP_BYTES + field;
        store_little_endian(std::span{head}, at, value);
        store_little_endian(std::span{data}, static_cast<std::size_t>(view.footer_offset()) + at, value);
        const std::expected<GeometryView, AssetError> parsed = GeometryView::parse(head);
        EXPECT_TRUE(parsed) << "monotonicity is the validator's to check";
        MemoryGeometryPageReader reader{data};
        return parsed ? validate_geometry(*parsed, reader) : std::vector<std::string>{};
    };
    const GeometryGroup refined = view.group(refined_group);
    const std::vector<std::string> radius_problems = damaged(12, refined.sphere.radius * 0.5F);
    EXPECT_TRUE(std::ranges::any_of(radius_problems, [](const std::string& problem) { return problem.contains("is not monotonic"); })) << radius_problems.size();
    const std::vector<std::string> error_problems = damaged(16, refined.error * 0.5F);
    EXPECT_TRUE(std::ranges::any_of(error_problems, [](const std::string& problem) { return problem.contains("is not monotonic"); })) << error_problems.size();

    // A hierarchy child's radius shrunk: the groups below it are no longer covered.
    std::vector<std::byte> head = cooked.geometry.head;
    std::vector<std::byte> data = cooked.geometry.pages;
    const std::size_t child = view.section(GeometrySection::NODES).first + GEOMETRY_NODE_ENTRY_BYTES + 4;
    const std::uint32_t word = load_little_endian<std::uint32_t>(head, child);
    store_little_endian(std::span{head}, child, word & 0xFFFFU);
    store_little_endian(std::span{data}, static_cast<std::size_t>(view.footer_offset()) + child, word & 0xFFFFU);
    const std::expected<GeometryView, AssetError> parsed = GeometryView::parse(head);
    ASSERT_TRUE(parsed);
    MemoryGeometryPageReader reader{data};
    const std::vector<std::string> problems = validate_geometry(*parsed, reader);
    EXPECT_TRUE(std::ranges::any_of(problems, [](const std::string& problem) { return problem.contains("is not covered"); })) << problems.size();
}

TEST(GeometryCookTest, ClustersCarryBackfaceConesHoldingEveryTriangle)
{
    const TestMesh mesh = torus(96, 48);
    const std::array sources{mesh.source()};
    const Cooked cooked = cook(sources, SMALL);
    ASSERT_TRUE(cooked.view.valid());
    const GeometryView& view = cooked.view;

    // A smooth surface: most clusters have a cone narrow enough to cull (a cutoff below 127), and every cone holds its triangles'
    // normals (the validator checks each triangle).
    std::uint32_t culling = 0;
    for (std::uint32_t index = 0; index < view.cluster_count(); ++index)
    {
        const std::uint32_t cone = view.cluster(index).cone;
        culling += cone != 0 && (cone >> 24U) != 127U ? 1U : 0U;
    }
    EXPECT_GT(culling, view.cluster_count() * 3 / 4) << view.cluster_count();
    MemoryGeometryPageReader valid_reader{cooked.geometry.pages};
    const std::vector<std::string> valid = validate_geometry(view, valid_reader);
    EXPECT_TRUE(valid.empty()) << (valid.empty() ? std::string{} : valid.front());

    // A cone turned away from its triangles (its axis negated, its cutoff kept), in the head and its footer: the validator names it.
    std::uint32_t victim = 0;
    while (victim < view.cluster_count() && ((view.cluster(victim).cone >> 24U) == 127U || view.cluster(victim).cone == 0))
    {
        ++victim;
    }
    ASSERT_LT(victim, view.cluster_count());
    const std::uint32_t cone = view.cluster(victim).cone;
    std::uint32_t turned = cone & 0xFF000000U;
    for (std::uint32_t axis = 0; axis < 3; ++axis)
    {
        const auto value = static_cast<std::int8_t>(static_cast<std::uint8_t>(cone >> (8U * axis)));
        turned |= std::uint32_t{static_cast<std::uint8_t>(static_cast<std::int8_t>(-std::max<int>(value, -127)))} << (8U * axis);
    }
    std::vector<std::byte> head = cooked.geometry.head;
    std::vector<std::byte> data = cooked.geometry.pages;
    const std::size_t at = view.section(GeometrySection::CLUSTERS).first + std::size_t{victim} * GEOMETRY_CLUSTER_BYTES + 28;
    store_little_endian(std::span{head}, at, turned);
    store_little_endian(std::span{data}, static_cast<std::size_t>(view.footer_offset()) + at, turned);
    const std::expected<GeometryView, AssetError> parsed = GeometryView::parse(head);
    ASSERT_TRUE(parsed);
    MemoryGeometryPageReader reader{data};
    const std::vector<std::string> problems = validate_geometry(*parsed, reader);
    EXPECT_TRUE(std::ranges::any_of(problems, [](const std::string& problem) { return problem.contains("backface cone"); })) << problems.size();

    // A version 1 head (which had no cones) with a cone where it reserved the word is refused.
    std::vector<std::byte> version_1 = cooked.geometry.head;
    store_little_endian(std::span{version_1}, 4, std::uint16_t{1});
    EXPECT_FALSE(GeometryView::parse(version_1));
    for (std::uint32_t index = 0; index < view.cluster_count(); ++index)
    {
        store_little_endian(std::span{version_1}, view.section(GeometrySection::CLUSTERS).first + std::size_t{index} * GEOMETRY_CLUSTER_BYTES + 28, std::uint32_t{0});
    }
    EXPECT_TRUE(GeometryView::parse(version_1)) << "version 1 without cones is still read";
}

// ================================================================================================= Determinism

TEST(GeometryCookTest, TheSameBytesOnOneThreadAndEight)
{
    const TestMesh first = torus(64, 32);
    const TestMesh second = sphere(24, 48, 0.8F, {3.0F, 0.5F, -1.0F});
    const TestMesh third = terrain(40);
    const std::array sources{first.source(0), second.source(1), third.source(0)};
    const Cooked alone = cook(sources, SMALL);
    ThreadJobScheduler scheduler{8};
    const Cooked shared = cook(sources, SMALL, &scheduler);
    ASSERT_TRUE(alone.view.valid());
    EXPECT_EQ(alone.geometry.head, shared.geometry.head);
    EXPECT_EQ(alone.geometry.pages, shared.geometry.pages);
    EXPECT_EQ(alone.view.mesh_count(), 3U);
    EXPECT_EQ(alone.view.mesh(1).material, 1U);
    MemoryGeometryPageReader reader{alone.geometry.pages};
    EXPECT_EQ(validate_geometry(alone.view, reader), std::vector<std::string>{});

    // Each mesh's levels are watertight cuts of its own (the sphere without attributes too).
    const std::vector<std::vector<std::byte>> pages = decode_pages(alone.view, alone.geometry.pages);
    for (std::uint32_t mesh = 0; mesh < 2; ++mesh)
    {
        std::vector<std::uint32_t> clusters;
        select_geometry_level(alone.view, mesh, 1, clusters);
        EXPECT_TRUE(unmatched_edges(triangles_of(alone.view, pages, clusters)).empty()) << "mesh " << mesh;
    }

    // LZ4 and stored pages give the same decoded pages.
    for (const CompressionKind compression : {CompressionKind::LZ4, CompressionKind::NONE})
    {
        GeometryCookSettings settings = SMALL;
        settings.compression = compression;
        settings.compression_level = 0;
        const Cooked other = cook(sources, settings);
        ASSERT_TRUE(other.view.valid());
        EXPECT_EQ(decode_pages(other.view, other.geometry.pages), pages) << to_string(compression);
    }
}

// ================================================================================================= Damage

TEST(GeometryCookTest, DamagedHeadsPagesAndFootersAreFoundOrWalkedSafely)
{
    const TestMesh mesh = torus(40, 20);
    const std::array sources{mesh.source()};
    const Cooked cooked = cook(sources, SMALL);
    ASSERT_TRUE(cooked.view.valid());
    const GeometryView& view = cooked.view;
    ASSERT_GT(view.page_count(), view.root_page_count());

    // Truncated heads are refused.
    for (const std::size_t size : {std::size_t{0}, std::size_t{100}, cooked.geometry.head.size() - 1})
    {
        EXPECT_FALSE(GeometryView::parse(std::span{cooked.geometry.head}.first(size))) << size;
    }

    // A streamed page damaged, the footer damaged, the trailer damaged: named.
    const auto problems_with = [&](std::size_t at) {
        std::vector<std::byte> data = cooked.geometry.pages;
        data[at] ^= std::byte{0x5A};
        MemoryGeometryPageReader reader{data};
        return validate_geometry(view, reader);
    };
    const GeometryPage streamed = view.page(view.root_page_count());
    const std::vector<std::string> page_problems = problems_with(static_cast<std::size_t>(streamed.offset + streamed.stored / 2));
    EXPECT_TRUE(std::ranges::any_of(page_problems, [&](const std::string& problem) { return problem.starts_with(std::format("page {}:", view.root_page_count())); }));
    const std::vector<std::string> footer_problems = problems_with(static_cast<std::size_t>(view.footer_offset()) + 200);
    EXPECT_TRUE(std::ranges::any_of(footer_problems, [](const std::string& problem) { return problem.contains("footer"); }));
    const std::vector<std::string> trailer_problems = problems_with(cooked.geometry.pages.size() - 8);
    EXPECT_TRUE(std::ranges::any_of(trailer_problems, [](const std::string& problem) { return problem.contains("trailer"); }));

    // Random damage to the head: refused, or every traversal, decode and the validator walk it without harm.
    std::mt19937 random{1234};
    std::uniform_int_distribution<std::size_t> position{0, cooked.geometry.head.size() - 1};
    std::uniform_int_distribution<int> bits{1, 255};
    std::uint32_t accepted = 0;
    std::vector<std::uint32_t> clusters;
    for (std::uint32_t round = 0; round < 1000; ++round)
    {
        std::vector<std::byte> head = cooked.geometry.head;
        for (std::uint32_t flip = 0; flip < 1 + round % 3; ++flip)
        {
            head[position(random)] ^= static_cast<std::byte>(bits(random));
        }
        const std::expected<GeometryView, AssetError> parsed = GeometryView::parse(head);
        if (!parsed)
        {
            EXPECT_FALSE(parsed.error().message.empty());
            continue;
        }
        ++accepted;
        MemoryGeometryPageReader reader{cooked.geometry.pages};
        for (std::uint32_t index = 0; index < parsed->mesh_count(); ++index)
        {
            clusters.clear();
            select_geometry_clusters(*parsed, index, random_view(random, 0.5F, 10.0F), {}, clusters);
        }
        for (std::uint32_t page = 0; page < parsed->page_count(); ++page)
        {
            static_cast<void>(decode_geometry_page(*parsed, reader, page));
        }
        if (round % 10 == 0)
        {
            static_cast<void>(validate_geometry(*parsed, reader, 8));
        }
    }
    EXPECT_GT(accepted, 50U) << "some damage lands where parse() cannot tell (sphere bits, page bytes)";
}

TEST(GeometryCookTest, DamagedHeadsAreRecoveredFromTheFooterUnlessItIsDamagedToo)
{
    const TestMesh mesh = torus(40, 20);
    const std::array sources{mesh.source()};
    const Cooked cooked = cook(sources, SMALL);
    ASSERT_TRUE(cooked.view.valid());
    const std::vector<std::byte>& head = cooked.geometry.head;
    const std::vector<std::byte>& pages = cooked.geometry.pages;

    // A head damaged where parse() tells (its magic): the footer gives the head back, byte for byte, and it parses.
    std::vector<std::byte> damaged = head;
    damaged[0] ^= std::byte{0x5A};
    ASSERT_FALSE(GeometryView::parse(damaged));
    MemoryGeometryPageReader reader{pages};
    const std::expected<std::vector<std::byte>, AssetError> recovered = recover_geometry_head(reader, pages.size());
    ASSERT_TRUE(recovered) << recovered.error().message;
    EXPECT_EQ(*recovered, head);
    const std::expected<GeometryView, AssetError> view = GeometryView::parse(*recovered);
    ASSERT_TRUE(view) << view.error().message;
    EXPECT_TRUE(validate_geometry(*view, reader).empty());

    // A damaged footer, trailer or size, or page data cut short: refused, never a wrong head.
    const auto recover_damaged = [&](std::size_t at, std::uint64_t size) {
        std::vector<std::byte> data = pages;
        if (at < data.size())
        {
            data[at] ^= std::byte{0x21};
        }
        MemoryGeometryPageReader damaged_reader{data};
        return recover_geometry_head(damaged_reader, size);
    };
    const std::size_t footer = static_cast<std::size_t>(cooked.view.footer_offset());
    for (const std::size_t at : {footer, footer + head.size() / 2, footer + head.size() - 1})
    {
        EXPECT_FALSE(recover_damaged(at, pages.size())) << "footer byte " << at - footer;
    }
    for (std::size_t at = pages.size() - GEOMETRY_TRAILER_BYTES; at < pages.size(); ++at)
    {
        const std::expected<std::vector<std::byte>, AssetError> answer = recover_damaged(at, pages.size());
        EXPECT_TRUE(!answer || *answer == head) << "trailer byte " << at - (pages.size() - GEOMETRY_TRAILER_BYTES);
    }
    EXPECT_FALSE(recover_damaged(pages.size(), pages.size() - 1));
    EXPECT_FALSE(recover_damaged(pages.size(), pages.size() + 1));
    EXPECT_FALSE(recover_damaged(pages.size(), GEOMETRY_TRAILER_BYTES - 1));
}

// ================================================================================================= Export

TEST(GeometryCookTest, ExportedCutsAreReadBackByTheGltfImporter)
{
    const TestMesh first = torus(48, 24);
    const TestMesh second = sphere(16, 32, 0.5F, {2.5F, 0.0F, 0.0F});
    const std::array sources{first.source(), second.source(1)};
    const Cooked cooked = cook(sources, SMALL);
    ASSERT_TRUE(cooked.view.valid());
    const GeometryView& view = cooked.view;
    const std::vector<std::vector<std::byte>> pages = decode_pages(view, cooked.geometry.pages);
    std::vector<std::uint32_t> clusters;
    select_geometry_clusters(view, 0, GeometryLodView{.camera = {0.0F, 0.5F, 3.0F}, .lod_scale = 400.0F}, {}, clusters);
    const std::size_t first_clusters = clusters.size();
    select_geometry_level(view, 1, 1, clusters);
    MemoryGeometryPageReader reader{cooked.geometry.pages};
    const std::expected<std::vector<std::byte>, AssetError> glb = export_geometry_gltf(view, reader, clusters);
    ASSERT_TRUE(glb) << glb.error().message;
    const std::expected<ImportedScene, ImportError> scene = make_gltf_importer()->import({.bytes = *glb, .path = "geometry.glb"}, {}, {});
    ASSERT_TRUE(scene) << scene.error().message;
    ASSERT_EQ(scene->meshes.size(), 2U);

    // Each mesh's triangles exactly (positions as decoded), normals and texture coordinates where the geometry has them.
    const auto sorted = [](std::vector<Triangle> triangles) {
        for (Triangle& triangle : triangles)
        {
            std::ranges::rotate(triangle, std::ranges::min_element(triangle));
        }
        std::ranges::sort(triangles);
        return triangles;
    };
    const std::array<std::span<const std::uint32_t>, 2> parts{std::span{clusters}.first(first_clusters), std::span{clusters}.subspan(first_clusters)};
    for (std::size_t mesh = 0; mesh < 2; ++mesh)
    {
        ASSERT_EQ(scene->meshes[mesh].primitives.size(), 1U);
        const ImportedPrimitive& primitive = scene->meshes[mesh].primitives[0];
        std::vector<Triangle> imported;
        for (std::size_t at = 0; at + 2 < primitive.indices.size(); at += 3)
        {
            imported.push_back({primitive.positions[primitive.indices[at]], primitive.positions[primitive.indices[at + 1]], primitive.positions[primitive.indices[at + 2]]});
        }
        EXPECT_EQ(sorted(imported), sorted(triangles_of(view, pages, parts[mesh]))) << "mesh " << mesh;
        EXPECT_EQ(primitive.normals.size(), primitive.positions.size());
        EXPECT_EQ(primitive.uv0.size(), primitive.positions.size());
    }
}

// ================================================================================================= Refusals

TEST(GeometryCookTest, SettingsAndSourcesTheCookerCannotUseAreRefused)
{
    const TestMesh mesh = torus(16, 8);
    const auto refused = [&](std::span<const GeometryMeshSource> sources, const GeometryCookSettings& settings) {
        const std::expected<CookedGeometry, ImportError> cooked = cook_geometry(sources, settings, PAGES);
        return cooked ? ImportErrorCode::NONE : cooked.error().code;
    };
    const std::array good{mesh.source()};
    EXPECT_EQ(refused(good, SMALL), ImportErrorCode::NONE);
    EXPECT_EQ(refused({}, SMALL), ImportErrorCode::INVALID_CONTENT);
    for (GeometryCookSettings settings :
         {GeometryCookSettings{.cluster_triangles = 8}, GeometryCookSettings{.cluster_triangles = 300}, GeometryCookSettings{.position_bits = 30},
          GeometryCookSettings{.page_bytes = 1024}, GeometryCookSettings{.hierarchy_width = 1}, GeometryCookSettings{.hierarchy_width = 9},
          GeometryCookSettings{.normal_weight = -1.0F}})
    {
        EXPECT_EQ(refused(good, settings), ImportErrorCode::INVALID_CONTENT);
    }

    // Sources that disagree with themselves.
    TestMesh broken = mesh;
    broken.indices.push_back(0);
    EXPECT_EQ(refused(std::array{broken.source()}, SMALL), ImportErrorCode::INVALID_CONTENT);
    broken = mesh;
    broken.indices[4] = static_cast<std::uint32_t>(broken.positions.size());
    EXPECT_EQ(refused(std::array{broken.source()}, SMALL), ImportErrorCode::INVALID_CONTENT);
    broken = mesh;
    broken.normals.pop_back();
    EXPECT_EQ(refused(std::array{broken.source()}, SMALL), ImportErrorCode::INVALID_CONTENT);
    broken = mesh;
    broken.positions[3][1] = std::numeric_limits<float>::quiet_NaN();
    EXPECT_EQ(refused(std::array{broken.source()}, SMALL), ImportErrorCode::INVALID_CONTENT);
    broken = mesh;
    for (std::size_t at = 0; at < broken.indices.size(); at += 3)
    {
        broken.indices[at + 1] = broken.indices[at];
    }
    EXPECT_EQ(refused(std::array{broken.source()}, SMALL), ImportErrorCode::INVALID_CONTENT) << "only degenerate triangles";

    // More meshes than the format holds.
    const std::vector<GeometryMeshSource> many(MAXIMUM_GEOMETRY_MESHES + 1, mesh.source());
    EXPECT_EQ(refused(many, SMALL), ImportErrorCode::LIMIT_EXCEEDED);

    // The largest clusters in the smallest pages: groups made small enough to fit.
    const TestMesh large = torus(96, 48);
    EXPECT_EQ(refused(std::array{large.source()}, GeometryCookSettings{.cluster_triangles = 256, .page_bytes = MINIMUM_GEOMETRY_PAGE_BYTES}),
              ImportErrorCode::NONE);
}

// ================================================================================================= The DGF codec

/// The triangles of cluster @p local of a decoded page, each rotated so that its smallest index comes first (winding kept),
/// sorted: DGF reorders a cluster's triangles and rotates their corners.
auto
canonical_triangles(const GeometryView& view,
                    std::span<const std::byte> decoded,
                    std::uint32_t clusters,
                    std::uint32_t local) -> std::vector<std::array<std::uint32_t, 3>>
{
    const GeometryPageLayout layout = geometry_page_layout(clusters, load_little_endian<std::uint32_t>(decoded, 4), load_little_endian<std::uint32_t>(decoded, 8),
                                                           view.vertex_stride());
    const std::size_t table = layout.clusters + std::size_t{local} * GEOMETRY_DECODED_CLUSTER_BYTES;
    const auto first = load_little_endian<std::uint32_t>(decoded, table + 8);
    const auto count = load_little_endian<std::uint32_t>(decoded, table + 12);
    std::vector<std::array<std::uint32_t, 3>> triangles;
    for (std::uint32_t triangle = first; triangle < first + count; ++triangle)
    {
        const auto word = load_little_endian<std::uint32_t>(decoded, layout.triangles + std::size_t{triangle} * 4U);
        std::array<std::uint32_t, 3> corners{word & 0xFFU, (word >> 8U) & 0xFFU, (word >> 16U) & 0xFFU};
        std::ranges::rotate(corners, std::ranges::min_element(corners));
        triangles.push_back(corners);
    }
    std::ranges::sort(triangles);
    return triangles;
}

/// Checks that @p dgf (cooked with GeometryCodec::DGF) decodes, page after page, to what @p reference (the same sources with
/// meshoptimizer's codecs) decodes to: the same headers, cluster records and vertex bytes, and each cluster's triangles the
/// same up to order and rotation.
void
expect_same_decoded_pages(const Cooked& reference,
                          const Cooked& dgf)
{
    ASSERT_EQ(dgf.view.page_count(), reference.view.page_count());
    ASSERT_EQ(dgf.view.cluster_count(), reference.view.cluster_count());
    const std::vector<std::vector<std::byte>> expected = decode_pages(reference.view, reference.geometry.pages);
    const std::vector<std::vector<std::byte>> found = decode_pages(dgf.view, dgf.geometry.pages);
    for (std::uint32_t page = 0; page < dgf.view.page_count(); ++page)
    {
        const GeometryPage record = dgf.view.page(page);
        ASSERT_EQ(found[page].size(), expected[page].size()) << "page " << page;
        const auto vertices = load_little_endian<std::uint32_t>(expected[page], 4);
        const auto triangles = load_little_endian<std::uint32_t>(expected[page], 8);
        const GeometryPageLayout layout = geometry_page_layout(record.cluster_count, vertices, triangles, dgf.view.vertex_stride());
        const auto bytes = [&](const std::vector<std::byte>& decoded, std::size_t first, std::size_t end) { return std::span{decoded}.subspan(first, end - first); };
        EXPECT_TRUE(std::ranges::equal(bytes(found[page], 0, layout.vertices + std::size_t{vertices} * dgf.view.vertex_stride()),
                                       bytes(expected[page], 0, layout.vertices + std::size_t{vertices} * dgf.view.vertex_stride())))
            << "page " << page << ": header, cluster records and vertices";
        for (std::uint32_t local = 0; local < record.cluster_count; ++local)
        {
            EXPECT_EQ(canonical_triangles(dgf.view, found[page], record.cluster_count, local),
                      canonical_triangles(reference.view, expected[page], record.cluster_count, local))
                << "page " << page << ", cluster " << local;
        }
    }
}

TEST(GeometryCodecTest, DgfPagesDecodeToWhatMeshoptimizerPagesDecodeTo)
{
    const TestMesh first = torus(64, 32);
    const TestMesh second = sphere(24, 48, 0.8F, {3.0F, 0.5F, -1.0F});
    const TestMesh third = terrain(40);
    const std::array sources{first.source(0), second.source(1), third.source(0)};
    const Cooked reference = cook(sources, SMALL);
    GeometryCookSettings settings = SMALL;
    settings.codec = GeometryCodec::DGF;
    const Cooked dgf = cook(sources, settings);
    ASSERT_TRUE(reference.view.valid());
    ASSERT_TRUE(dgf.view.valid());
    EXPECT_EQ(reference.view.codec(), GeometryCodec::MESHOPTIMIZER);
    EXPECT_EQ(dgf.view.codec(), GeometryCodec::DGF);
    MemoryGeometryPageReader reader{dgf.geometry.pages};
    EXPECT_EQ(validate_geometry(dgf.view, reader), std::vector<std::string>{});

    // The same graph, every cluster in DGF blocks or the fallback streams, most in blocks.
    EXPECT_EQ(reference.statistics.dgf_clusters + reference.statistics.dgf_fallback_clusters, 0U);
    EXPECT_EQ(dgf.statistics.dgf_clusters + dgf.statistics.dgf_fallback_clusters, dgf.view.cluster_count());
    EXPECT_GT(dgf.statistics.dgf_clusters, dgf.view.cluster_count() * 3 / 4);
    EXPECT_GE(dgf.statistics.dgf_blocks, dgf.statistics.dgf_clusters * 2) << "64 triangles a cluster take a few blocks of DGF's budget";
    expect_same_decoded_pages(reference, dgf);

    // Whole levels are watertight cuts read from DGF pages too.
    const std::vector<std::vector<std::byte>> pages = decode_pages(dgf.view, dgf.geometry.pages);
    for (std::uint32_t mesh = 0; mesh < 2; ++mesh)
    {
        std::vector<std::uint32_t> clusters;
        select_geometry_level(dgf.view, mesh, 1, clusters);
        EXPECT_TRUE(unmatched_edges(triangles_of(dgf.view, pages, clusters)).empty()) << "mesh " << mesh;
    }

    // The same bytes on one thread and eight; LZ4 and stored pages decode the same.
    ThreadJobScheduler scheduler{8};
    const Cooked shared = cook(sources, settings, &scheduler);
    EXPECT_EQ(shared.geometry.head, dgf.geometry.head);
    EXPECT_EQ(shared.geometry.pages, dgf.geometry.pages);
    for (const CompressionKind compression : {CompressionKind::LZ4, CompressionKind::NONE})
    {
        GeometryCookSettings other_settings = settings;
        other_settings.compression = compression;
        other_settings.compression_level = 0;
        const Cooked other = cook(sources, other_settings);
        ASSERT_TRUE(other.view.valid());
        EXPECT_EQ(decode_pages(other.view, other.geometry.pages), pages) << to_string(compression);
    }

    // Sidecars name the codec; the settings text tells the codecs apart.
    AssetMeta meta{.guid = generate_asset_guid(), .scene_geometry = SceneGeometrySettings{.cook = {.codec = GeometryCodec::DGF}}};
    const std::string sidecar = format_meta(meta);
    EXPECT_TRUE(sidecar.contains(R"("geometry": {"codec": "DGF"})")) << sidecar;
    EXPECT_EQ(parse_meta(sidecar), meta);
    AssetMeta plain = meta;
    plain.scene_geometry->cook.codec = GeometryCodec::MESHOPTIMIZER;
    EXPECT_NE(settings_text(meta, ImportKind::SCENE), settings_text(plain, ImportKind::SCENE));
    EXPECT_FALSE(parse_meta(std::format(R"({{"format": "gfx.asset.meta", "version": 1, "guid": "{}", "scene": {{"geometry": {{"codec": "DRACO"}}}}}})", meta.guid)));
}

TEST(GeometryCodecTest, ClustersTooWideForDgfOffsetsGoThroughTheFallbackStreams)
{
    // On a grid of 2^12 steps every cluster fits DGF's 16-bit offsets; on the default 2^18 a small torus's coarser clusters span
    // 2^16 steps or more and go through meshoptimizer's codecs within the same pages, the finer ones still in blocks.
    const TestMesh mesh = torus(64, 32);
    const std::array sources{mesh.source()};
    for (const std::uint32_t bits : {12U, GEOMETRY_POSITION_BITS})
    {
        GeometryCookSettings settings = SMALL;
        settings.position_bits = bits;
        const Cooked reference = cook(sources, settings);
        settings.codec = GeometryCodec::DGF;
        const Cooked dgf = cook(sources, settings);
        ASSERT_TRUE(dgf.view.valid()) << bits;
        EXPECT_GT(dgf.statistics.dgf_clusters, 0U) << bits;
        if (bits == 12U)
        {
            EXPECT_EQ(dgf.statistics.dgf_fallback_clusters, 0U);
        }
        else
        {
            EXPECT_GT(dgf.statistics.dgf_fallback_clusters, 0U);
        }
        MemoryGeometryPageReader reader{dgf.geometry.pages};
        EXPECT_EQ(validate_geometry(dgf.view, reader), std::vector<std::string>{}) << bits;
        expect_same_decoded_pages(reference, dgf);
    }
}

TEST(GeometryCodecTest, DamagedDgfPagesAreFoundOrDecodedSafely)
{
    // A root page stored as it is (in the head), damaged and its checksum resealed so that the decoder itself sees the damage:
    // every outcome is CORRUPT or a page, never a read or write out of bounds.
    const TestMesh mesh = torus(40, 20);
    const std::array sources{mesh.source()};
    GeometryCookSettings settings = SMALL;
    settings.codec = GeometryCodec::DGF;
    settings.compression = CompressionKind::NONE;
    settings.position_bits = 12; // every cluster in blocks
    const Cooked cooked = cook(sources, settings);
    ASSERT_TRUE(cooked.view.valid());
    const GeometryPage record = cooked.view.page(0);
    ASSERT_EQ(record.stored, record.encoded);
    const std::size_t page_at = cooked.view.section(GeometrySection::ROOT_PAGES).first + static_cast<std::size_t>(record.offset);
    const std::size_t checksum_at = cooked.view.section(GeometrySection::PAGES).first + GEOMETRY_PAGE_RECORD.field("checksum").byte_offset();
    const auto decode = [&](std::vector<std::byte>& head) {
        const auto bytes = std::span{head}.subspan(page_at, record.stored);
        store_little_endian(std::span{head}, checksum_at, static_cast<std::uint32_t>(xxh3_64(bytes)));
        const std::expected<GeometryView, AssetError> view = GeometryView::parse(head);
        if (!view)
        {
            ADD_FAILURE() << view.error().message;
            return AssetErrorCode::DECODE_FAILED;
        }
        std::vector<std::byte> decoded(record.decoded);
        std::vector<std::byte> scratch(view->scratch_bytes());
        return read_geometry_page(*view, 0, bytes, decoded, scratch);
    };
    std::vector<std::byte> intact = cooked.geometry.head;
    ASSERT_EQ(decode(intact), AssetErrorCode::NONE);

    // Named places: a block count, a vertex-table entry past the cluster's vertices, a cluster's block count.
    const auto blocks = load_little_endian<std::uint32_t>(std::span{intact}, page_at + 12);
    ASSERT_GT(blocks, 0U);
    const auto clusters = load_little_endian<std::uint32_t>(std::span{intact}, page_at);
    const std::size_t tables_at = page_at + 32U + 8U * clusters + 128U * std::size_t{blocks};
    for (const auto& [at, value] : std::array{std::pair{page_at + 12, std::byte{0xFF}}, std::pair{tables_at, std::byte{0xFF}}, std::pair{page_at + 32 + 4, std::byte{0x7F}}})
    {
        std::vector<std::byte> head = intact;
        head[at] = value;
        EXPECT_EQ(decode(head), AssetErrorCode::CORRUPT) << at - page_at;
    }

    // Random damage anywhere in the page, then in its blocks only.
    std::mt19937 random{20261206};
    std::uniform_int_distribution<int> bits{1, 255};
    std::uint32_t corrupt = 0;
    for (std::uint32_t round = 0; round < 3000; ++round)
    {
        std::vector<std::byte> head = intact;
        const std::size_t first = round < 1500 ? 0 : 32U + 8U * clusters;
        const std::size_t end = round < 1500 ? record.stored : 32U + 8U * clusters + 128U * std::size_t{blocks};
        std::uniform_int_distribution<std::size_t> position{first, end - 1};
        for (std::uint32_t flip = 0; flip < 1 + round % 3; ++flip)
        {
            head[page_at + position(random)] ^= static_cast<std::byte>(bits(random));
        }
        const AssetErrorCode result = decode(head);
        ASSERT_TRUE(result == AssetErrorCode::NONE || result == AssetErrorCode::CORRUPT) << round;
        corrupt += result == AssetErrorCode::CORRUPT ? 1U : 0U;
    }
    // Damage to positions within a block's offsets or to attribute words decodes to other values (the page checksum is what
    // finds accidental damage); counts, tables, headers and topology are checked.
    EXPECT_GT(corrupt, 500U);
}

} // namespace
