// Virtualized-geometry cooking: positions snapped to the grid, each mesh's cluster graph built by meshoptimizer's clusterlod.h
// (a job per mesh), spheres and errors made monotonic, groups ordered and packed into pages, hierarchies built and quantized,
// pages encoded and compressed (a job per page), the head written and copied after the pages (docs/asset-formats.md
// "Virtualized geometry").
module;

#include "cluster_lod.hpp"
#include "dgf_encode.hpp"
#include "../types/dgf_codec.hpp"
#include "../types/mesh_codec.hpp"

module gfx.assets.import;

import std;
import gfx.core.enums;
import gfx.core.binary;
import gfx.core.jobs;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

/// Bits per axis of the Hilbert curve groups are ordered along.
constexpr std::uint32_t HILBERT_BITS = 16;

/// Bytes of an encoded page's header {clusters, vertices, triangles, encoded vertex bytes}.
constexpr std::size_t ENCODED_HEADER_BYTES = 16;

/// Bytes of a DGF page's header {clusters, vertices, triangles, blocks, vertex-table bytes, attribute, fallback vertex and
/// fallback index stream bytes} and of its cluster records {vertices u16, triangles u16, blocks u16, 0 u16}.
constexpr std::size_t DGF_HEADER_BYTES = 32;
constexpr std::size_t DGF_CLUSTER_BYTES = 8;

/// The largest value a 16-bit quantized child coordinate takes.
constexpr std::uint32_t CHILD_MAXIMUM = 0xFFFFU;

/// How many quanta a node frame's extent spans (headroom below CHILD_MAXIMUM for the radii's rounding).
constexpr double FRAME_QUANTA = 60000.0;

/// clusterlod.h's default partition size: the clusters a group aims for.
constexpr std::uint32_t DEFAULT_PARTITION_SIZE = 16;

/// clusterlod.h's error of terminal groups (FLT_MAX), at or above which an error is infinite.
constexpr float TERMINAL_ERROR = 3.0e38F;

/// A cluster as built: the mesh's vertices it uses (first use order) and its triangles as 8-bit indices into them.
struct BuiltCluster
{
    std::int32_t refined = -1;             // the mesh's group it was made from (-1: the finest level)
    std::array<float, 3> center{};         // its culling sphere
    float radius = 0.0F;
    std::vector<std::uint32_t> vertices{}; // the mesh's vertices it uses
    std::vector<std::uint8_t> triangles{}; // three local indices a triangle
    std::uint32_t cone = 0;                // its backface cone (gfx_cluster_lod_cone())
};

/// A group as built.
struct BuiltGroup
{
    std::uint32_t depth = 0;         // the level it was made at
    std::array<float, 3> center{};   // the sphere of its simplified version
    float radius = 0.0F;
    float error = 0.0F;              // the error of its simplified version (infinite: terminal)
    std::uint32_t first_cluster = 0; // into the mesh's clusters
    std::uint32_t cluster_count = 0;
    std::uint32_t vertices = 0;      // its clusters' vertices and triangles
    std::uint32_t triangles = 0;
};

/// A mesh's graph as built.
struct BuiltMesh
{
    std::vector<BuiltGroup> groups{};     // in the order the builder made them (a group after the groups it was made from)
    std::vector<BuiltCluster> clusters{}; // group after group
    std::uint64_t triangles = 0;          // of its finest level (degenerate ones dropped)
    std::array<float, 3> minimum{};       // its box (snapped positions)
    std::array<float, 3> maximum{};
    std::uint32_t levels = 0;
    std::uint32_t radii_raised = 0;
    std::uint32_t errors_raised = 0;
    std::optional<ImportError> error{};   // why it could not be built
};

/// The position grid: origin + q × step per axis, q in [0, maximum].
struct Grid
{
    std::array<float, 3> origin{};
    float step = 1.0F;
    std::uint32_t maximum = 0;

    /// The grid coordinate of @p value on axis @p axis.
    [[nodiscard]] auto quantize(std::size_t axis,
                                float value) const noexcept -> std::uint32_t
    {
        const double position = std::nearbyint((static_cast<double>(value) - static_cast<double>(origin[axis])) / static_cast<double>(step));
        return static_cast<std::uint32_t>(std::clamp(position, 0.0, static_cast<double>(maximum)));
    }

    /// The float @p value on axis @p axis decodes to once snapped.
    [[nodiscard]] auto snapped(std::size_t axis,
                               float value) const noexcept -> float
    {
        return geometry_position(origin[axis], step, quantize(axis, value));
    }
};

/// A snapped position's bits (vertices at one position are one vertex for the topology).
using PositionKey = std::array<std::uint32_t, 3>;

/// Hashes a PositionKey.
struct PositionKeyHash
{
    [[nodiscard]] auto operator()(const PositionKey& key) const noexcept -> std::size_t
    {
        std::uint64_t hash = 0x9E3779B97F4A7C15ULL;
        for (const std::uint32_t word : key)
        {
            hash ^= word;
            hash *= 0xBF58476D1CE4E5B9ULL;
            hash ^= hash >> 31U;
        }
        return static_cast<std::size_t>(hash);
    }
};

/// What the vertices carry.
struct VertexAttributes
{
    bool normals = false;
    bool uvs = false;

    [[nodiscard]] auto floats() const noexcept -> std::uint32_t
    {
        return (normals ? 3U : 0U) + (uvs ? 2U : 0U);
    }
};

/// Clusters a group aims for: clusterlod.h's 16, fewer when a group of them (up to a third more) could outgrow a page with
/// clusters of every triangle and vertex they may hold.
[[nodiscard]] auto
partition_size(const GeometryCookSettings& settings,
               VertexAttributes attributes) noexcept -> std::uint32_t
{
    const GeometryAttribute kinds = (attributes.normals ? GeometryAttribute::NORMAL : GeometryAttribute::NONE) | (attributes.uvs ? GeometryAttribute::UV0 : GeometryAttribute::NONE);
    const std::uint32_t cluster = 16U + 4U * settings.cluster_triangles + settings.cluster_triangles * geometry_vertex_stride(kinds);
    const std::uint32_t clusters = (settings.page_bytes - 32U) / cluster;
    return std::clamp(clusters * 3U / 4U, 2U, DEFAULT_PARTITION_SIZE);
}

/// The smallest float at least @p value.
[[nodiscard]] auto
float_up(double value) noexcept -> float
{
    float result = static_cast<float>(value);
    if (static_cast<double>(result) < value)
    {
        result = std::nextafter(result, std::numeric_limits<float>::infinity());
    }
    return result;
}

/// The largest float at most @p value.
[[nodiscard]] auto
float_down(double value) noexcept -> float
{
    float result = static_cast<float>(value);
    if (static_cast<double>(result) > value)
    {
        result = std::nextafter(result, -std::numeric_limits<float>::infinity());
    }
    return result;
}

/// The exact distance between two points (double).
[[nodiscard]] auto
distance(const std::array<double, 3>& first,
         const std::array<double, 3>& second) noexcept -> double
{
    const double x = first[0] - second[0];
    const double y = first[1] - second[1];
    const double z = first[2] - second[2];
    return std::sqrt(x * x + y * y + z * z);
}

/// @p point in double.
[[nodiscard]] auto
widened(const std::array<float, 3>& point) noexcept -> std::array<double, 3>
{
    return {static_cast<double>(point[0]), static_cast<double>(point[1]), static_cast<double>(point[2])};
}

/// @p value clamped to [-1, 1] as a snorm16.
[[nodiscard]] auto
snorm16(float value) noexcept -> std::uint32_t
{
    return static_cast<std::uint16_t>(static_cast<std::int16_t>(std::lround(std::clamp(value, -1.0F, 1.0F) * 32767.0F)));
}

/// A normal as an octahedral snorm16 × 2 word (x low, y high).
[[nodiscard]] auto
octahedral_word(std::array<float, 3> vector) noexcept -> std::uint32_t
{
    const float length = std::abs(vector[0]) + std::abs(vector[1]) + std::abs(vector[2]);
    if (!(length > 0.0F) || !std::isfinite(length))
    {
        return snorm16(0.0F) | snorm16(0.0F) << 16U;
    }
    float x = vector[0] / length;
    float y = vector[1] / length;
    if (vector[2] < 0.0F)
    {
        const float folded_x = (1.0F - std::abs(y)) * (x >= 0.0F ? 1.0F : -1.0F);
        const float folded_y = (1.0F - std::abs(x)) * (y >= 0.0F ? 1.0F : -1.0F);
        x = folded_x;
        y = folded_y;
    }
    return snorm16(x) | snorm16(y) << 16U;
}

/// Texture coordinates as a float16 × 2 word (u low, v high).
[[nodiscard]] auto
half_word(std::array<float, 2> uv) noexcept -> std::uint32_t
{
    return std::uint32_t{std::bit_cast<std::uint16_t>(static_cast<std::float16_t>(uv[0]))}
           | std::uint32_t{std::bit_cast<std::uint16_t>(static_cast<std::float16_t>(uv[1]))} << 16U;
}

/// clusterlod.h's group callback: the group and its clusters appended to the BuiltMesh @p context; returns the group's index.
int
collect_group(void* context,
              const GfxClusterLodGroup* group,
              const GfxClusterLodCluster* clusters,
              unsigned long long cluster_count)
{
    BuiltMesh& mesh = *static_cast<BuiltMesh*>(context);
    const auto index = static_cast<int>(mesh.groups.size());
    BuiltGroup built{.depth = static_cast<std::uint32_t>(std::max(group->depth, 0)),
                     .center = {group->center[0], group->center[1], group->center[2]},
                     .radius = group->radius,
                     .error = group->error >= TERMINAL_ERROR ? std::numeric_limits<float>::infinity() : group->error,
                     .first_cluster = static_cast<std::uint32_t>(mesh.clusters.size()),
                     .cluster_count = static_cast<std::uint32_t>(cluster_count)};
    if (clusters == nullptr || cluster_count == 0 || cluster_count > MAXIMUM_GEOMETRY_GROUP_CLUSTERS)
    {
        if (!mesh.error)
        {
            mesh.error = ImportError{.code = ImportErrorCode::LIMIT_EXCEEDED,
                                     .message = std::format("a cluster group of {} clusters (at most {})", cluster_count, MAXIMUM_GEOMETRY_GROUP_CLUSTERS)};
        }
        mesh.groups.push_back(built);
        return index;
    }
    for (unsigned long long at = 0; at < cluster_count; ++at)
    {
        const GfxClusterLodCluster& source = clusters[at];
        BuiltCluster cluster{.refined = source.refined, .center = {source.center[0], source.center[1], source.center[2]}, .radius = source.radius};
        cluster.vertices.resize(static_cast<std::size_t>(source.index_count));
        cluster.triangles.resize(static_cast<std::size_t>(source.index_count));
        const unsigned long long unique =
            gfx_cluster_lod_local_indices(cluster.vertices.data(), cluster.triangles.data(), source.indices, source.index_count);
        cluster.vertices.resize(static_cast<std::size_t>(unique));
        built.vertices += static_cast<std::uint32_t>(unique);
        built.triangles += static_cast<std::uint32_t>(source.index_count / 3);
        mesh.clusters.push_back(std::move(cluster));
    }
    mesh.groups.push_back(built);
    return index;
}

/// Builds the cluster graph of @p source on @p grid into @p mesh, then makes its spheres and errors monotonic.
void
build_mesh(const GeometryMeshSource& source,
           const Grid& grid,
           VertexAttributes attributes,
           const GeometryCookSettings& settings,
           BuiltMesh& mesh)
{
    // Positions as shaders will decode them; attributes (missing ones defaulted).
    const std::size_t vertex_count = source.positions.size();
    std::vector<float> positions(vertex_count * 3);
    mesh.minimum = {std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
    mesh.maximum = {std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest()};
    for (std::size_t vertex = 0; vertex < vertex_count; ++vertex)
    {
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            const float value = grid.snapped(axis, source.positions[vertex][axis]);
            positions[vertex * 3 + axis] = value;
            mesh.minimum[axis] = std::min(mesh.minimum[axis], value);
            mesh.maximum[axis] = std::max(mesh.maximum[axis], value);
        }
    }
    const std::uint32_t floats = attributes.floats();
    std::vector<float> values(vertex_count * floats);
    std::vector<float> weights;
    std::uint32_t protect = 0;
    if (attributes.normals)
    {
        weights.insert(weights.end(), 3, settings.normal_weight);
    }
    if (attributes.uvs)
    {
        // Texture seams kept: their coordinates' discontinuities protected.
        const std::uint32_t first = attributes.normals ? 3U : 0U;
        protect = 1U << first | 1U << (first + 1U);
        weights.insert(weights.end(), 2, settings.uv_weight);
    }
    for (std::size_t vertex = 0; vertex < vertex_count && floats > 0; ++vertex)
    {
        float* out = values.data() + vertex * floats;
        if (attributes.normals)
        {
            const std::array<float, 3> normal = source.normals.empty() ? std::array{0.0F, 0.0F, 1.0F} : source.normals[vertex];
            out[0] = normal[0];
            out[1] = normal[1];
            out[2] = normal[2];
            out += 3;
        }
        if (attributes.uvs)
        {
            const std::array<float, 2> uv = source.uvs.empty() ? std::array{0.0F, 0.0F} : source.uvs[vertex];
            out[0] = uv[0];
            out[1] = uv[1];
        }
    }

    // Triangles, degenerate ones (a corner repeated) dropped.
    std::vector<std::uint32_t> indices;
    indices.reserve(source.indices.size());
    for (std::size_t at = 0; at + 2 < source.indices.size(); at += 3)
    {
        const std::uint32_t a = source.indices[at];
        const std::uint32_t b = source.indices[at + 1];
        const std::uint32_t c = source.indices[at + 2];
        if (a != b && b != c && a != c)
        {
            indices.insert(indices.end(), {a, b, c});
        }
    }
    mesh.triangles = indices.size() / 3;
    if (indices.empty())
    {
        mesh.error = ImportError{.code = ImportErrorCode::INVALID_CONTENT, .message = "a mesh has no triangle that is not degenerate"};
        return;
    }

    // Open borders locked (an edge of one triangle only, vertices joined by position): every level keeps them, so terrain
    // tiles meet their neighbors and holes stay sealed at any cut.
    std::vector<std::uint32_t> canonical(vertex_count);
    {
        std::unordered_map<PositionKey, std::uint32_t, PositionKeyHash> first_at;
        first_at.reserve(vertex_count);
        for (std::uint32_t vertex = 0; vertex < vertex_count; ++vertex)
        {
            const PositionKey key{std::bit_cast<std::uint32_t>(positions[vertex * 3]), std::bit_cast<std::uint32_t>(positions[vertex * 3 + 1]),
                                  std::bit_cast<std::uint32_t>(positions[vertex * 3 + 2])};
            canonical[vertex] = first_at.try_emplace(key, vertex).first->second;
        }
    }
    std::unordered_map<std::uint64_t, std::uint32_t> edges;
    edges.reserve(indices.size());
    for (std::size_t at = 0; at < indices.size(); at += 3)
    {
        for (std::size_t corner = 0; corner < 3; ++corner)
        {
            const std::uint32_t a = canonical[indices[at + corner]];
            const std::uint32_t b = canonical[indices[at + (corner + 1) % 3]];
            if (a != b)
            {
                ++edges[std::uint64_t{std::min(a, b)} << 32U | std::max(a, b)];
            }
        }
    }
    std::vector<unsigned char> border(vertex_count, 0);
    bool open = false;
    for (const auto& [edge, count] : edges)
    {
        if (count == 1)
        {
            border[static_cast<std::size_t>(edge >> 32U)] = 1;
            border[static_cast<std::size_t>(edge & 0xFFFFFFFFU)] = 1;
            open = true;
        }
    }
    std::vector<unsigned char> locks;
    if (open)
    {
        locks.resize(vertex_count);
        for (std::size_t vertex = 0; vertex < vertex_count; ++vertex)
        {
            locks[vertex] = border[canonical[vertex]];
        }
    }

    // The graph.
    const GfxClusterLodSettings lod{.max_triangles = settings.cluster_triangles,
                                    .attribute_weights = weights.empty() ? nullptr : weights.data(),
                                    .attribute_count = floats,
                                    .attribute_protect_mask = protect,
                                    .partition_size = partition_size(settings, attributes)};
    const GfxClusterLodMesh input{.positions = positions.data(),
                                  .vertex_count = vertex_count,
                                  .attributes = floats > 0 ? values.data() : nullptr,
                                  .attribute_stride = floats,
                                  .indices = indices.data(),
                                  .index_count = indices.size(),
                                  .vertex_lock = locks.empty() ? nullptr : locks.data()};
    if (gfx_cluster_lod_build(&lod, &input, &mesh, &collect_group) == 0 && !mesh.error)
    {
        mesh.error = ImportError{.code = ImportErrorCode::INTERNAL, .message = "the cluster level-of-detail builder refused the mesh"};
    }
    if (mesh.error)
    {
        return;
    }

    // Each cluster's backface cone, from the positions shaders decode.
    for (BuiltCluster& cluster : mesh.clusters)
    {
        cluster.cone = gfx_cluster_lod_cone(positions.data(), vertex_count, cluster.vertices.data(), cluster.triangles.data(), cluster.triangles.size() / 3);
    }

    // Monotonic spheres and errors: a group's sphere contains, and its error is above, those of every group its clusters were
    // made from (made earlier: final already), with margins against rounding.
    for (std::size_t index = 0; index < mesh.groups.size(); ++index)
    {
        BuiltGroup& group = mesh.groups[index];
        mesh.levels = std::max(mesh.levels, group.depth + 1);
        for (std::uint32_t cluster = group.first_cluster; cluster < group.first_cluster + group.cluster_count; ++cluster)
        {
            const std::int32_t refined = mesh.clusters[cluster].refined;
            if (refined < 0)
            {
                continue;
            }
            if (static_cast<std::size_t>(refined) >= index)
            {
                mesh.error = ImportError{.code = ImportErrorCode::INTERNAL, .message = "the cluster level-of-detail builder made a group before the group it refines"};
                return;
            }
            const BuiltGroup& source_group = mesh.groups[static_cast<std::size_t>(refined)];
            const double radius = (distance(widened(group.center), widened(source_group.center)) + static_cast<double>(source_group.radius)) * (1.0 + GEOMETRY_RADIUS_MARGIN);
            if (static_cast<double>(group.radius) < radius)
            {
                group.radius = float_up(radius);
                ++mesh.radii_raised;
            }
            const double error = static_cast<double>(source_group.error) * (1.0 + GEOMETRY_ERROR_MARGIN);
            if (std::isfinite(group.error) && static_cast<double>(group.error) < error)
            {
                group.error = float_up(error);
                ++mesh.errors_raised;
            }
        }
    }
}

/// A group in the geometry's order.
struct OrderedGroup
{
    std::uint32_t mesh = 0;
    std::uint32_t local = 0;     // its index in its mesh's groups
    bool terminal = false;
    std::uint32_t level = 0;
    std::uint64_t hilbert = 0;
};

/// A page as packed.
struct PagePlan
{
    std::uint32_t first_group = 0;
    std::uint32_t group_count = 0;
    std::uint32_t first_cluster = 0;
    std::uint32_t cluster_count = 0;
    std::uint32_t vertices = 0;
    std::uint32_t triangles = 0;
};

/// A page as encoded.
struct EncodedPage
{
    std::vector<std::byte> stored{};
    std::uint32_t encoded = 0;
    std::uint32_t decoded = 0;
    std::uint32_t checksum = 0;
    std::uint32_t dgf_clusters = 0;
    std::uint32_t dgf_blocks = 0;
    std::uint32_t dgf_fallback_clusters = 0;
    bool kept = false;  // stored as encoded
    bool failed = false;
};

/// A cluster of a page being encoded: its vertices (the page's, from first_vertex) and its triangles as 8-bit indices into them.
struct PageCluster
{
    std::uint32_t first_vertex = 0;
    std::uint32_t vertex_count = 0;
    std::span<const std::uint8_t> triangles{};
};

/// A triangle's corners rotated so the smallest comes first (winding kept): DGF reorders triangles and rotates their corners.
[[nodiscard]] auto
canonical_triangle(std::uint32_t first,
                   std::uint32_t second,
                   std::uint32_t third) noexcept -> std::array<std::uint32_t, 3>
{
    if (second < first && second <= third)
    {
        return {second, third, first};
    }
    if (third < first && third < second)
    {
        return {third, first, second};
    }
    return {first, second, third};
}

/// Packs one cluster into DGF blocks and checks them by decoding (every block vertex at its cluster vertex's grid coordinates,
/// every cluster vertex in a block, the same triangles with the same winding): the blocks and vertex table, or nothing when the
/// cluster spans 2^16 grid steps or more on an axis or DGF cannot pack it losslessly.
[[nodiscard]] auto
encode_dgf_cluster(std::span<const std::byte> vertices,
                   std::uint32_t stride,
                   const PageCluster& cluster,
                   std::vector<std::byte>& blocks,
                   std::vector<std::byte>& tables) -> std::optional<std::uint32_t>
{
    // Grid coordinates minus the bias (DGF's anchors are signed 24-bit), and the cluster's extent.
    std::vector<int> positions(3U * std::size_t{cluster.vertex_count});
    std::array<std::int64_t, 3> low{std::numeric_limits<std::int64_t>::max(), std::numeric_limits<std::int64_t>::max(), std::numeric_limits<std::int64_t>::max()};
    std::array<std::int64_t, 3> high{std::numeric_limits<std::int64_t>::min(), std::numeric_limits<std::int64_t>::min(), std::numeric_limits<std::int64_t>::min()};
    for (std::uint32_t vertex = 0; vertex < cluster.vertex_count; ++vertex)
    {
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            const auto quantized = load_little_endian<std::uint32_t>(vertices, (std::size_t{cluster.first_vertex} + vertex) * stride + axis * 4U);
            const std::int64_t biased = std::int64_t{quantized} - GEOMETRY_DGF_POSITION_BIAS;
            positions[3U * vertex + axis] = static_cast<int>(biased);
            low[axis] = std::min(low[axis], biased);
            high[axis] = std::max(high[axis], biased);
        }
    }
    // A cluster spanning 2^16 steps or more on an axis cannot be a DGF block (16-bit offsets): to the fallback streams without
    // asking the packer (which asserts on it: gfx_dgf_encode_cluster() turns that into a refusal, at the cost of trying).
    for (std::size_t axis = 0; axis < 3; ++axis)
    {
        if (high[axis] - low[axis] >= (std::int64_t{1} << GEOMETRY_DGF_OFFSET_BITS))
        {
            return std::nullopt;
        }
    }

    // Packed by DGF's baker.
    const std::uint32_t triangles = static_cast<std::uint32_t>(cluster.triangles.size() / 3);
    std::vector<unsigned char> packed(std::size_t{triangles} * GEOMETRY_DGF_BLOCK_BYTES);
    std::vector<unsigned char> table(3U * std::size_t{triangles});
    unsigned block_count = 0;
    unsigned table_count = 0;
    if (gfx_dgf_encode_cluster(positions.data(), cluster.vertex_count, cluster.triangles.data(), triangles, packed.data(), triangles, &block_count,
                               table.data(), static_cast<unsigned>(table.size()), &table_count)
        != 0)
    {
        return std::nullopt;
    }

    // Decoded again: what read_geometry_page() will make of it must be the cluster.
    std::vector<std::array<std::uint32_t, 3>> expected;
    expected.reserve(triangles);
    for (std::uint32_t triangle = 0; triangle < triangles; ++triangle)
    {
        expected.push_back(canonical_triangle(cluster.triangles[3U * triangle], cluster.triangles[3U * triangle + 1], cluster.triangles[3U * triangle + 2]));
    }
    std::vector<std::array<std::uint32_t, 3>> found;
    found.reserve(triangles);
    std::vector<bool> covered(cluster.vertex_count, false);
    std::uint32_t cursor = 0;
    for (unsigned block = 0; block < block_count; ++block)
    {
        std::array<int, 3 * GEOMETRY_DGF_BLOCK_TRIANGLES> decoded{};
        std::array<unsigned char, 3 * GEOMETRY_DGF_BLOCK_TRIANGLES> local{};
        unsigned block_vertices = 0;
        unsigned block_triangles = 0;
        if (gfx_dgf_decode_block(packed.data() + std::size_t{block} * GEOMETRY_DGF_BLOCK_BYTES, decoded.data(), local.data(), &block_vertices, &block_triangles) != 0
            || cursor + block_vertices > table_count)
        {
            return std::nullopt;
        }
        for (unsigned vertex = 0; vertex < block_vertices; ++vertex)
        {
            const std::uint32_t target = table[cursor + vertex];
            if (target >= cluster.vertex_count)
            {
                return std::nullopt;
            }
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                if (decoded[3U * vertex + axis] != positions[3U * target + axis])
                {
                    return std::nullopt;
                }
            }
            covered[target] = true;
        }
        for (unsigned triangle = 0; triangle < block_triangles; ++triangle)
        {
            found.push_back(canonical_triangle(table[cursor + local[3U * triangle]], table[cursor + local[3U * triangle + 1]], table[cursor + local[3U * triangle + 2]]));
        }
        cursor += block_vertices;
    }
    std::ranges::sort(expected);
    std::ranges::sort(found);
    if (cursor != table_count || expected != found || std::ranges::find(covered, false) != covered.end())
    {
        return std::nullopt;
    }
    const auto* packed_bytes = reinterpret_cast<const std::byte*>(packed.data());
    blocks.insert(blocks.end(), packed_bytes, packed_bytes + std::size_t{block_count} * GEOMETRY_DGF_BLOCK_BYTES);
    const auto* table_bytes = reinterpret_cast<const std::byte*>(table.data());
    tables.insert(tables.end(), table_bytes, table_bytes + table_count);
    return static_cast<std::uint32_t>(block_count);
}

/// A DGF page (docs/asset-formats.md "Virtualized geometry"): each cluster in DGF blocks when it can be, else through the
/// fallback streams; every vertex's attribute words in the attribute stream. @p vertices holds the page's vertices as the
/// meshoptimizer codec takes them (grid coordinates, then attribute words). Empty when a stream cannot be encoded.
[[nodiscard]] auto
encode_dgf_page(std::span<const std::byte> vertices,
                std::uint32_t vertex_count,
                std::uint32_t stride,
                std::span<const PageCluster> clusters,
                EncodedPage& page) -> std::vector<std::byte>
{
    const std::uint32_t attribute_stride = stride - 12U;
    std::vector<std::byte> table(DGF_CLUSTER_BYTES * clusters.size());
    std::vector<std::byte> blocks;
    std::vector<std::byte> tables;
    std::vector<std::byte> fallback_positions;
    std::vector<std::uint32_t> fallback_indices;
    std::uint32_t fallback_vertex = 0;
    std::uint32_t triangle_total = 0;
    for (std::size_t index = 0; index < clusters.size(); ++index)
    {
        const PageCluster& cluster = clusters[index];
        const auto triangles = static_cast<std::uint32_t>(cluster.triangles.size() / 3);
        triangle_total += triangles;
        const std::optional<std::uint32_t> encoded = encode_dgf_cluster(vertices, stride, cluster, blocks, tables);
        if (encoded)
        {
            ++page.dgf_clusters;
            page.dgf_blocks += *encoded;
        }
        else
        {
            ++page.dgf_fallback_clusters;
            for (std::uint32_t vertex = 0; vertex < cluster.vertex_count; ++vertex)
            {
                const auto position = vertices.subspan((std::size_t{cluster.first_vertex} + vertex) * stride, 12);
                fallback_positions.insert(fallback_positions.end(), position.begin(), position.end());
            }
            for (const std::uint8_t local : cluster.triangles)
            {
                fallback_indices.push_back(fallback_vertex + local);
            }
            fallback_vertex += cluster.vertex_count;
        }
        store_little_endian(std::span{table}, DGF_CLUSTER_BYTES * index, static_cast<std::uint16_t>(cluster.vertex_count));
        store_little_endian(std::span{table}, DGF_CLUSTER_BYTES * index + 2U, static_cast<std::uint16_t>(triangles));
        store_little_endian(std::span{table}, DGF_CLUSTER_BYTES * index + 4U, static_cast<std::uint16_t>(encoded.value_or(0)));
    }

    // The streams: every vertex's attribute words, the fallback clusters' grid coordinates and indices.
    const auto encode_vertices = [](std::span<const std::byte> words, std::uint32_t count, std::uint32_t size) -> std::optional<std::vector<std::byte>>
    {
        if (count == 0 || size == 0)
        {
            return std::vector<std::byte>{};
        }
        std::vector<std::byte> stream(gfx_mesh_vertex_bound(count, size));
        const unsigned long long bytes = gfx_mesh_encode_vertices(reinterpret_cast<unsigned char*>(stream.data()), stream.size(), words.data(), count, size);
        if (bytes == 0)
        {
            return std::nullopt;
        }
        stream.resize(static_cast<std::size_t>(bytes));
        return stream;
    };
    std::vector<std::byte> attribute_words(std::size_t{attribute_stride} * vertex_count);
    for (std::uint32_t vertex = 0; vertex < vertex_count && attribute_stride != 0; ++vertex)
    {
        const auto words = vertices.subspan(std::size_t{vertex} * stride + 12U, attribute_stride);
        std::ranges::copy(words, attribute_words.begin() + std::size_t{vertex} * attribute_stride);
    }
    const auto attribute_stream = encode_vertices(attribute_words, vertex_count, attribute_stride);
    const auto fallback_vertex_stream = encode_vertices(fallback_positions, fallback_vertex, 12);
    std::vector<std::byte> fallback_index_stream;
    if (!fallback_indices.empty())
    {
        fallback_index_stream.resize(gfx_mesh_index_bound(fallback_indices.size(), fallback_vertex));
        const unsigned long long bytes = gfx_mesh_encode_indices(reinterpret_cast<unsigned char*>(fallback_index_stream.data()), fallback_index_stream.size(),
                                                                 fallback_indices.data(), fallback_indices.size());
        if (bytes == 0)
        {
            return {};
        }
        fallback_index_stream.resize(static_cast<std::size_t>(bytes));
    }
    if (!attribute_stream || !fallback_vertex_stream)
    {
        return {};
    }

    // Header, cluster records, blocks, vertex tables, streams.
    std::vector<std::byte> bytes(DGF_HEADER_BYTES);
    store_little_endian(std::span{bytes}, 0, static_cast<std::uint32_t>(clusters.size()));
    store_little_endian(std::span{bytes}, 4, vertex_count);
    store_little_endian(std::span{bytes}, 8, triangle_total);
    store_little_endian(std::span{bytes}, 12, static_cast<std::uint32_t>(blocks.size() / GEOMETRY_DGF_BLOCK_BYTES));
    store_little_endian(std::span{bytes}, 16, static_cast<std::uint32_t>(tables.size()));
    store_little_endian(std::span{bytes}, 20, static_cast<std::uint32_t>(attribute_stream->size()));
    store_little_endian(std::span{bytes}, 24, static_cast<std::uint32_t>(fallback_vertex_stream->size()));
    store_little_endian(std::span{bytes}, 28, static_cast<std::uint32_t>(fallback_index_stream.size()));
    const std::array<const std::vector<std::byte>*, 6> parts{&table, &blocks, &tables, &*attribute_stream, &*fallback_vertex_stream, &fallback_index_stream};
    for (const std::vector<std::byte>* part : parts)
    {
        bytes.insert(bytes.end(), part->begin(), part->end());
    }
    return bytes;
}

/// A hierarchy child before quantization (spheres in double).
struct HierarchyItem
{
    GeometryChildKind kind = GeometryChildKind::EMPTY;
    std::uint32_t index = 0; // a temporary node, or a group
    std::array<double, 3> center{};
    double radius = 0.0;
    float error = 0.0F;
};

/// A hierarchy node before layout.
struct HierarchyNode
{
    std::vector<HierarchyItem> children{};
};

/// The item standing for a node over @p children: a sphere containing theirs, the largest of their errors.
[[nodiscard]] auto
enclosing_item(std::span<const HierarchyItem> children,
               std::uint32_t node) -> HierarchyItem
{
    std::array<double, 3> minimum{std::numeric_limits<double>::max(), std::numeric_limits<double>::max(), std::numeric_limits<double>::max()};
    std::array<double, 3> maximum{std::numeric_limits<double>::lowest(), std::numeric_limits<double>::lowest(), std::numeric_limits<double>::lowest()};
    float error = 0.0F;
    for (const HierarchyItem& child : children)
    {
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            minimum[axis] = std::min(minimum[axis], child.center[axis] - child.radius);
            maximum[axis] = std::max(maximum[axis], child.center[axis] + child.radius);
        }
        error = std::max(error, child.error);
    }
    HierarchyItem item{.kind = GeometryChildKind::NODE, .index = node, .error = error};
    for (std::size_t axis = 0; axis < 3; ++axis)
    {
        item.center[axis] = (minimum[axis] + maximum[axis]) * 0.5;
    }
    for (const HierarchyItem& child : children)
    {
        item.radius = std::max(item.radius, distance(item.center, child.center) + child.radius);
    }
    item.radius *= 1.0 + 1e-12;
    return item;
}

/// @p items reduced to at most @p width by grouping consecutive ones under new nodes (appended to @p nodes), level by level.
[[nodiscard]] auto
reduce_items(std::vector<HierarchyItem> items,
             std::uint32_t width,
             std::vector<HierarchyNode>& nodes) -> std::vector<HierarchyItem>
{
    while (items.size() > width)
    {
        std::vector<HierarchyItem> next;
        for (std::size_t first = 0; first < items.size(); first += width)
        {
            const std::size_t count = std::min<std::size_t>(width, items.size() - first);
            const std::span<const HierarchyItem> chunk{items.data() + first, count};
            if (count == 1)
            {
                next.push_back(chunk[0]);
                continue;
            }
            const auto node = static_cast<std::uint32_t>(nodes.size());
            nodes.push_back(HierarchyNode{.children = {chunk.begin(), chunk.end()}});
            next.push_back(enclosing_item(chunk, node));
        }
        items = std::move(next);
    }
    return items;
}

/// Node @p node's children quantized in a frame written with them into @p out (node_bytes bytes): false when a child's sphere
/// could not be held.
[[nodiscard]] auto
write_node(const HierarchyNode& node,
           std::span<const std::uint32_t> laid_out,
           std::span<std::byte> out) -> bool
{
    // The frame: its origin the children's box corner (rounded down), its scale the box's extent over FRAME_QUANTA (rounded up).
    std::array<double, 3> minimum{std::numeric_limits<double>::max(), std::numeric_limits<double>::max(), std::numeric_limits<double>::max()};
    double extent = 0.0;
    for (const HierarchyItem& child : node.children)
    {
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            minimum[axis] = std::min(minimum[axis], child.center[axis] - child.radius);
        }
    }
    std::array<float, 3> origin{};
    for (std::size_t axis = 0; axis < 3; ++axis)
    {
        origin[axis] = float_down(minimum[axis]);
    }
    for (const HierarchyItem& child : node.children)
    {
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            extent = std::max(extent, child.center[axis] + child.radius - static_cast<double>(origin[axis]));
        }
        extent = std::max(extent, 2.0 * child.radius);
    }
    float scale = float_up(std::max(extent, 1e-30) / FRAME_QUANTA);

    // Children: centers rounded to the nearest quantum, radii rounded up until the decoded sphere contains the child's (with a
    // margin); a scale too fine for a radius is doubled.
    for (std::uint32_t attempt = 0; attempt < 16; ++attempt)
    {
        std::vector<std::array<std::uint32_t, 4>> records;
        bool held = true;
        for (const HierarchyItem& child : node.children)
        {
            std::array<std::uint32_t, 3> center{};
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                const double quanta = std::nearbyint((child.center[axis] - static_cast<double>(origin[axis])) / static_cast<double>(scale));
                center[axis] = static_cast<std::uint32_t>(std::clamp(quanta, 0.0, static_cast<double>(CHILD_MAXIMUM)));
            }
            const double target = child.radius * (1.0 + GEOMETRY_RADIUS_MARGIN);
            const GeometrySphere at = geometry_child_sphere(origin, scale, center, 0);
            double needed = distance(widened(at.center), child.center) + target;
            auto radius = static_cast<std::uint64_t>(std::ceil(needed / static_cast<double>(scale))) + 1U;
            while (radius <= CHILD_MAXIMUM)
            {
                const GeometrySphere decoded = geometry_child_sphere(origin, scale, center, static_cast<std::uint32_t>(radius));
                if (distance(widened(decoded.center), child.center) + target <= static_cast<double>(decoded.radius))
                {
                    break;
                }
                ++radius;
            }
            if (radius > CHILD_MAXIMUM)
            {
                held = false;
                break;
            }
            const std::uint32_t code = geometry_error_code(child.error);
            const std::uint32_t count = child.kind == GeometryChildKind::GROUP ? 1U : 0U;
            const std::uint32_t index = child.kind == GeometryChildKind::NODE ? laid_out[child.index] : child.index;
            records.push_back({center[0] | center[1] << 16U, center[2] | static_cast<std::uint32_t>(radius) << 16U,
                               code | count << 16U | std::uint32_t{std::to_underlying(child.kind)} << 24U, index});
        }
        if (!held)
        {
            scale = float_up(static_cast<double>(scale) * 2.0);
            continue;
        }
        std::ranges::fill(out, std::byte{0});
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            store_little_endian(out, axis * 4U, origin[axis]);
        }
        store_little_endian(out, 12, scale);
        for (std::size_t slot = 0; slot < records.size(); ++slot)
        {
            for (std::size_t word = 0; word < 4; ++word)
            {
                store_little_endian(out, GEOMETRY_NODE_ENTRY_BYTES * (1U + slot) + word * 4U, records[slot][word]);
            }
        }
        return true;
    }
    return false;
}

/// The bytes write_geometry_head() makes for these counts.
[[nodiscard]] auto
predicted_head_bytes(std::array<std::uint64_t, 7> sizes) noexcept -> std::uint64_t
{
    std::uint64_t end = GEOMETRY_HEADER_BYTES + std::uint64_t{sizes.size()} * GEOMETRY_SECTION_ENTRY_BYTES;
    for (const std::uint64_t size : sizes)
    {
        end = align_up(end, GEOMETRY_SECTION_ALIGNMENT) + size;
    }
    return end;
}

} // namespace

auto
cook_geometry(std::span<const GeometryMeshSource> meshes,
              const GeometryCookSettings& settings,
              AssetKey pages,
              JobScheduler* scheduler,
              GeometryCookStatistics* statistics) -> std::expected<CookedGeometry, ImportError>
{
    // Settings and sources.
    if (settings.cluster_triangles < MINIMUM_GEOMETRY_CLUSTER_TRIANGLES || settings.cluster_triangles > MAXIMUM_GEOMETRY_CLUSTER_TRIANGLES
        || settings.position_bits < MINIMUM_GEOMETRY_POSITION_BITS || settings.position_bits > MAXIMUM_GEOMETRY_POSITION_BITS
        || settings.page_bytes < MINIMUM_GEOMETRY_PAGE_BYTES || settings.page_bytes > MAXIMUM_GEOMETRY_PAGE_BYTES || settings.hierarchy_width < 2
        || settings.hierarchy_width > MAXIMUM_GEOMETRY_HIERARCHY_WIDTH || std::to_underlying(settings.compression) > std::to_underlying(CompressionKind::LZ4)
        || std::to_underlying(settings.codec) > std::to_underlying(GeometryCodec::DGF)
        || !std::isfinite(settings.normal_weight) || settings.normal_weight < 0.0F || !std::isfinite(settings.uv_weight) || settings.uv_weight < 0.0F)
    {
        return import_failure(ImportErrorCode::INVALID_CONTENT, "virtualized geometry settings out of range");
    }
    if (meshes.empty())
    {
        return import_failure(ImportErrorCode::INVALID_CONTENT, "a virtualized geometry needs a mesh");
    }
    if (meshes.size() > MAXIMUM_GEOMETRY_MESHES)
    {
        return import_failure(ImportErrorCode::LIMIT_EXCEEDED, std::format("a virtualized geometry of {} meshes (at most {})", meshes.size(), MAXIMUM_GEOMETRY_MESHES));
    }
    VertexAttributes attributes{};
    std::array<double, 3> minimum{std::numeric_limits<double>::max(), std::numeric_limits<double>::max(), std::numeric_limits<double>::max()};
    std::array<double, 3> maximum{std::numeric_limits<double>::lowest(), std::numeric_limits<double>::lowest(), std::numeric_limits<double>::lowest()};
    for (std::size_t index = 0; index < meshes.size(); ++index)
    {
        const GeometryMeshSource& mesh = meshes[index];
        if (mesh.positions.empty() || mesh.indices.empty() || mesh.indices.size() % 3 != 0 || mesh.positions.size() > std::numeric_limits<std::uint32_t>::max()
            || (!mesh.normals.empty() && mesh.normals.size() != mesh.positions.size()) || (!mesh.uvs.empty() && mesh.uvs.size() != mesh.positions.size()))
        {
            return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("mesh {} of a virtualized geometry: no triangles, or attributes that disagree with its positions", index));
        }
        if (std::ranges::any_of(mesh.indices, [&](std::uint32_t vertex) { return vertex >= mesh.positions.size(); }))
        {
            return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("mesh {} of a virtualized geometry names a vertex it does not have", index));
        }
        for (const std::array<float, 3>& position : mesh.positions)
        {
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                if (!std::isfinite(position[axis]))
                {
                    return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("mesh {} of a virtualized geometry has a position that is not finite", index));
                }
                minimum[axis] = std::min(minimum[axis], static_cast<double>(position[axis]));
                maximum[axis] = std::max(maximum[axis], static_cast<double>(position[axis]));
            }
        }
        attributes.normals = attributes.normals || !mesh.normals.empty();
        attributes.uvs = attributes.uvs || !mesh.uvs.empty();
    }

    // The grid: (2^bits − 1) steps over the largest extent of the box, from its corner.
    Grid grid{};
    grid.maximum = (1U << settings.position_bits) - 1U;
    double extent = 0.0;
    for (std::size_t axis = 0; axis < 3; ++axis)
    {
        grid.origin[axis] = static_cast<float>(minimum[axis]);
        extent = std::max(extent, maximum[axis] - minimum[axis]);
    }
    grid.step = static_cast<float>(extent / static_cast<double>(grid.maximum));
    if (!(grid.step > 0.0F) || !std::isfinite(grid.step))
    {
        grid.step = 1.0F;
    }

    // Each mesh's graph, a job each.
    std::vector<BuiltMesh> built(meshes.size());
    for_each_range(scheduler, meshes.size(), 1, [&](std::size_t first, std::size_t end) {
        for (std::size_t index = first; index < end; ++index)
        {
            build_mesh(meshes[index], grid, attributes, settings, built[index]);
        }
    });
    for (std::size_t index = 0; index < built.size(); ++index)
    {
        if (built[index].error)
        {
            ImportError error = *built[index].error;
            error.message = std::format("mesh {} of a virtualized geometry: {}", index, error.message);
            return std::unexpected(std::move(error));
        }
        if (built[index].levels > MAXIMUM_GEOMETRY_LEVELS)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, std::format("mesh {} of a virtualized geometry has {} levels (at most {})", index, built[index].levels, MAXIMUM_GEOMETRY_LEVELS));
        }
    }

    // The groups' order: terminal first, then coarse to fine, then along a Hilbert curve over the box.
    const double cells = static_cast<double>((1U << HILBERT_BITS) - 1U);
    const double cell_size = extent > 0.0 ? extent / cells : 1.0;
    std::vector<OrderedGroup> order;
    for (std::uint32_t mesh = 0; mesh < built.size(); ++mesh)
    {
        for (std::uint32_t local = 0; local < built[mesh].groups.size(); ++local)
        {
            const BuiltGroup& group = built[mesh].groups[local];
            std::array<std::uint32_t, 3> cell{};
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                cell[axis] = static_cast<std::uint32_t>(std::clamp(std::floor((static_cast<double>(group.center[axis]) - minimum[axis]) / cell_size), 0.0, cells));
            }
            order.push_back(OrderedGroup{.mesh = mesh,
                                         .local = local,
                                         .terminal = std::isinf(group.error),
                                         .level = group.depth,
                                         .hilbert = hilbert_index_3d(cell[0], cell[1], cell[2], HILBERT_BITS)});
        }
    }
    std::ranges::sort(order, std::ranges::less{}, [](const OrderedGroup& group) {
        return std::tuple{!group.terminal, std::numeric_limits<std::uint32_t>::max() - group.level, group.hilbert, group.mesh, group.local};
    });
    std::vector<std::vector<std::uint32_t>> global_group(built.size());
    for (std::uint32_t mesh = 0; mesh < built.size(); ++mesh)
    {
        global_group[mesh].resize(built[mesh].groups.size());
    }
    for (std::uint32_t index = 0; index < order.size(); ++index)
    {
        global_group[order[index].mesh][order[index].local] = index;
    }

    // Pages: whole groups packed in order, at most page_bytes decoded each, terminal groups apart (the root pages).
    const std::uint32_t stride = geometry_vertex_stride((attributes.normals ? GeometryAttribute::NORMAL : GeometryAttribute::NONE)
                                                        | (attributes.uvs ? GeometryAttribute::UV0 : GeometryAttribute::NONE));
    const GeometryAttribute geometry_attributes =
        (attributes.normals ? GeometryAttribute::NORMAL : GeometryAttribute::NONE) | (attributes.uvs ? GeometryAttribute::UV0 : GeometryAttribute::NONE);
    std::vector<PagePlan> plans;
    std::vector<std::uint32_t> group_page(order.size());
    std::uint32_t root_page_count = 0;
    std::uint32_t next_cluster = 0;
    for (std::uint32_t index = 0; index < order.size(); ++index)
    {
        const BuiltGroup& group = built[order[index].mesh].groups[order[index].local];
        const GeometryPageLayout alone = geometry_page_layout(group.cluster_count, group.vertices, group.triangles, stride);
        if (alone.bytes > settings.page_bytes)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED,
                                  std::format("a cluster group takes {} bytes decoded, more than a page's {} (raise page_bytes)", alone.bytes, settings.page_bytes));
        }
        const bool boundary = index > 0 && order[index - 1].terminal && !order[index].terminal;
        if (!plans.empty() && !boundary)
        {
            const PagePlan& last = plans.back();
            const GeometryPageLayout joined =
                geometry_page_layout(last.cluster_count + group.cluster_count, last.vertices + group.vertices, last.triangles + group.triangles, stride);
            if (joined.bytes <= settings.page_bytes)
            {
                PagePlan& page = plans.back();
                ++page.group_count;
                page.cluster_count += group.cluster_count;
                page.vertices += group.vertices;
                page.triangles += group.triangles;
                group_page[index] = static_cast<std::uint32_t>(plans.size() - 1);
                next_cluster += group.cluster_count;
                continue;
            }
        }
        plans.push_back(PagePlan{.first_group = index,
                                 .group_count = 1,
                                 .first_cluster = next_cluster,
                                 .cluster_count = group.cluster_count,
                                 .vertices = group.vertices,
                                 .triangles = group.triangles});
        group_page[index] = static_cast<std::uint32_t>(plans.size() - 1);
        next_cluster += group.cluster_count;
    }
    // Root pages: those of terminal groups (first, and apart from the others).
    root_page_count = static_cast<std::uint32_t>(std::ranges::count_if(plans, [&](const PagePlan& plan) { return order[plan.first_group].terminal; }));

    // Groups and clusters in that order; page dependencies: a page needs the pages of the groups made from its groups.
    GeometryHeadDescription head{};
    head.attributes = geometry_attributes;
    head.compression = settings.compression;
    head.codec = settings.codec;
    head.hierarchy_width = settings.hierarchy_width;
    head.origin = grid.origin;
    head.step = grid.step;
    head.page_bytes = settings.page_bytes;
    head.cluster_triangles = settings.cluster_triangles;
    head.pages = pages;
    head.root_page_count = root_page_count;
    struct ClusterSource
    {
        std::uint32_t mesh = 0;
        std::uint32_t local = 0;
    };
    std::vector<ClusterSource> cluster_sources;
    for (std::uint32_t index = 0; index < order.size(); ++index)
    {
        const BuiltMesh& mesh = built[order[index].mesh];
        const BuiltGroup& group = mesh.groups[order[index].local];
        head.groups.push_back(GeometryGroup{.sphere = GeometrySphere{.center = group.center, .radius = group.radius},
                                            .error = group.error,
                                            .first_cluster = static_cast<std::uint32_t>(head.clusters.size()),
                                            .page = group_page[index],
                                            .cluster_count = group.cluster_count,
                                            .level = group.depth,
                                            .mesh = order[index].mesh});
        for (std::uint32_t local = group.first_cluster; local < group.first_cluster + group.cluster_count; ++local)
        {
            const BuiltCluster& cluster = mesh.clusters[local];
            head.clusters.push_back(GeometryCluster{
                .sphere = GeometrySphere{.center = cluster.center, .radius = cluster.radius},
                .refined = cluster.refined < 0 ? GEOMETRY_NO_GROUP : global_group[order[index].mesh][static_cast<std::size_t>(cluster.refined)],
                .group = index,
                .triangles = static_cast<std::uint32_t>(cluster.triangles.size() / 3),
                .vertices = static_cast<std::uint32_t>(cluster.vertices.size()),
                .cone = cluster.cone});
            cluster_sources.push_back(ClusterSource{.mesh = order[index].mesh, .local = local});
        }
    }
    std::vector<std::vector<std::uint32_t>> dependencies(plans.size());
    for (const GeometryCluster& cluster : head.clusters)
    {
        if (cluster.refined == GEOMETRY_NO_GROUP)
        {
            continue;
        }
        const std::uint32_t needed = head.groups[cluster.group].page;
        const std::uint32_t page = head.groups[cluster.refined].page;
        if (needed > page)
        {
            return import_failure(ImportErrorCode::INTERNAL, "a virtualized geometry's page would depend on a later page");
        }
        if (needed != page)
        {
            dependencies[page].push_back(needed);
        }
    }

    // Pages encoded and compressed, a job each.
    std::vector<EncodedPage> encoded(plans.size());
    for_each_range(scheduler, plans.size(), 1, [&](std::size_t first, std::size_t end) {
        for (std::size_t index = first; index < end; ++index)
        {
            const PagePlan& plan = plans[index];
            EncodedPage& page = encoded[index];
            std::vector<std::byte> vertices(std::size_t{plan.vertices} * stride);
            std::vector<std::uint32_t> indices;
            indices.reserve(std::size_t{plan.triangles} * 3U);
            std::vector<std::byte> table(4U * std::size_t{plan.cluster_count});
            std::vector<PageCluster> page_clusters;
            page_clusters.reserve(plan.cluster_count);
            std::uint32_t first_vertex = 0;
            for (std::uint32_t cluster = 0; cluster < plan.cluster_count; ++cluster)
            {
                const ClusterSource source = cluster_sources[plan.first_cluster + cluster];
                const BuiltCluster& built_cluster = built[source.mesh].clusters[source.local];
                const GeometryMeshSource& mesh = meshes[source.mesh];
                for (std::size_t vertex = 0; vertex < built_cluster.vertices.size(); ++vertex)
                {
                    const std::uint32_t original = built_cluster.vertices[vertex];
                    const std::size_t at = (std::size_t{first_vertex} + vertex) * stride;
                    for (std::size_t axis = 0; axis < 3; ++axis)
                    {
                        store_little_endian(std::span{vertices}, at + axis * 4U, grid.quantize(axis, mesh.positions[original][axis]));
                    }
                    std::size_t word = at + 12U;
                    if (attributes.normals)
                    {
                        store_little_endian(std::span{vertices}, word, octahedral_word(mesh.normals.empty() ? std::array{0.0F, 0.0F, 1.0F} : mesh.normals[original]));
                        word += 4U;
                    }
                    if (attributes.uvs)
                    {
                        store_little_endian(std::span{vertices}, word, half_word(mesh.uvs.empty() ? std::array{0.0F, 0.0F} : mesh.uvs[original]));
                    }
                }
                for (const std::uint8_t local : built_cluster.triangles)
                {
                    indices.push_back(first_vertex + local);
                }
                page_clusters.push_back(PageCluster{.first_vertex = first_vertex,
                                                    .vertex_count = static_cast<std::uint32_t>(built_cluster.vertices.size()),
                                                    .triangles = built_cluster.triangles});
                store_little_endian(std::span{table}, 4U * std::size_t{cluster}, static_cast<std::uint16_t>(built_cluster.vertices.size()));
                store_little_endian(std::span{table}, 4U * std::size_t{cluster} + 2U, static_cast<std::uint16_t>(built_cluster.triangles.size() / 3));
                first_vertex += static_cast<std::uint32_t>(built_cluster.vertices.size());
            }

            std::vector<std::byte> bytes;
            if (settings.codec == GeometryCodec::DGF)
            {
                // Clusters in DGF blocks (or the fallback streams), attributes in their own stream.
                bytes = encode_dgf_page(vertices, plan.vertices, stride, page_clusters, page);
                if (bytes.empty())
                {
                    page.failed = true;
                    continue;
                }
            }
            else
            {
                // Header, cluster table, vertex stream, index stream.
                bytes.resize(ENCODED_HEADER_BYTES + table.size() + gfx_mesh_vertex_bound(plan.vertices, stride) + gfx_mesh_index_bound(indices.size(), plan.vertices));
                const std::size_t vertex_at = ENCODED_HEADER_BYTES + table.size();
                const unsigned long long vertex_bytes =
                    gfx_mesh_encode_vertices(reinterpret_cast<unsigned char*>(bytes.data() + vertex_at), bytes.size() - vertex_at, vertices.data(), plan.vertices, stride);
                const std::size_t index_at = vertex_at + static_cast<std::size_t>(vertex_bytes);
                const unsigned long long index_bytes =
                    vertex_bytes == 0 ? 0 : gfx_mesh_encode_indices(reinterpret_cast<unsigned char*>(bytes.data() + index_at), bytes.size() - index_at, indices.data(), indices.size());
                if (vertex_bytes == 0 || index_bytes == 0)
                {
                    page.failed = true;
                    continue;
                }
                bytes.resize(index_at + static_cast<std::size_t>(index_bytes));
                store_little_endian(std::span{bytes}, 0, plan.cluster_count);
                store_little_endian(std::span{bytes}, 4, plan.vertices);
                store_little_endian(std::span{bytes}, 8, plan.triangles);
                store_little_endian(std::span{bytes}, 12, static_cast<std::uint32_t>(vertex_bytes));
                std::ranges::copy(table, bytes.begin() + ENCODED_HEADER_BYTES);
            }
            page.encoded = static_cast<std::uint32_t>(bytes.size());
            page.decoded = geometry_page_layout(plan.cluster_count, plan.vertices, plan.triangles, stride).bytes;

            // Compressed alone, or stored when that does not shrink it.
            page.kept = true;
            if (settings.compression != CompressionKind::NONE)
            {
                std::vector<std::byte> compressed(compress_bound(settings.compression, bytes.size()));
                const std::size_t size = compressed.empty() ? 0 : compress(settings.compression, settings.compression_level, bytes, compressed);
                if (size > 0 && size < bytes.size())
                {
                    compressed.resize(size);
                    page.stored = std::move(compressed);
                    page.kept = false;
                }
            }
            if (page.kept)
            {
                page.stored = std::move(bytes);
            }
            page.checksum = static_cast<std::uint32_t>(xxh3_64(page.stored));
        }
    });
    if (std::ranges::any_of(encoded, [](const EncodedPage& page) { return page.failed; }))
    {
        return import_failure(ImportErrorCode::INTERNAL, "a virtualized geometry's page could not be encoded");
    }

    // Page records: root pages within the head, the others within the page data.
    std::uint64_t root_offset = 0;
    std::uint64_t data_offset = 0;
    for (std::uint32_t index = 0; index < plans.size(); ++index)
    {
        const PagePlan& plan = plans[index];
        const EncodedPage& page = encoded[index];
        std::vector<std::uint32_t>& needed = dependencies[index];
        std::ranges::sort(needed);
        needed.erase(std::ranges::unique(needed).begin(), needed.end());
        const bool root = index < root_page_count;
        head.pages_records.push_back(GeometryPage{.offset = root ? root_offset : data_offset,
                                                  .stored = static_cast<std::uint32_t>(page.stored.size()),
                                                  .encoded = page.encoded,
                                                  .decoded = page.decoded,
                                                  .checksum = page.checksum,
                                                  .first_group = plan.first_group,
                                                  .group_count = plan.group_count,
                                                  .first_cluster = plan.first_cluster,
                                                  .cluster_count = plan.cluster_count,
                                                  .first_dependency = static_cast<std::uint32_t>(head.dependencies.size()),
                                                  .dependency_count = static_cast<std::uint32_t>(needed.size())});
        head.dependencies.insert(head.dependencies.end(), needed.begin(), needed.end());
        if (root)
        {
            head.root_pages.insert(head.root_pages.end(), page.stored.begin(), page.stored.end());
            root_offset += page.stored.size();
        }
        else
        {
            data_offset += page.stored.size();
        }
    }

    // Hierarchies: per mesh a subtree for its terminal groups and one per level (groups in order), under a top tree; laid out
    // breadth first, mesh after mesh.
    const std::uint32_t width = settings.hierarchy_width;
    const std::uint32_t node_bytes = GEOMETRY_NODE_ENTRY_BYTES * (1U + width);
    std::uint32_t hierarchy_depth = 0;
    for (std::uint32_t mesh = 0; mesh < built.size(); ++mesh)
    {
        std::vector<HierarchyNode> nodes;
        std::vector<HierarchyItem> top;
        std::vector<HierarchyItem> run;
        const auto close_run = [&]() {
            std::vector<HierarchyItem> reduced = reduce_items(std::move(run), width, nodes);
            run.clear();
            if (reduced.size() == 1)
            {
                top.push_back(reduced[0]);
            }
            else if (!reduced.empty())
            {
                const auto node = static_cast<std::uint32_t>(nodes.size());
                nodes.push_back(HierarchyNode{.children = reduced});
                top.push_back(enclosing_item(reduced, node));
            }
        };
        std::optional<std::pair<bool, std::uint32_t>> current;
        for (std::uint32_t index = 0; index < order.size(); ++index)
        {
            if (order[index].mesh != mesh)
            {
                continue;
            }
            const std::pair<bool, std::uint32_t> key{order[index].terminal, order[index].terminal ? 0U : order[index].level};
            if (current && *current != key)
            {
                close_run();
            }
            current = key;
            const GeometryGroup& group = head.groups[index];
            run.push_back(HierarchyItem{.kind = GeometryChildKind::GROUP,
                                        .index = index,
                                        .center = widened(group.sphere.center),
                                        .radius = static_cast<double>(group.sphere.radius),
                                        .error = group.error});
        }
        close_run();
        std::vector<HierarchyItem> roots = reduce_items(std::move(top), width, nodes);
        const auto root = static_cast<std::uint32_t>(nodes.size());
        nodes.push_back(HierarchyNode{.children = std::move(roots)});

        // Breadth first from the root: each node's NODE children are the next nodes reached.
        const auto first_node = static_cast<std::uint32_t>(head.nodes.size() / node_bytes);
        std::vector<std::uint32_t> laid_out(nodes.size(), 0);
        std::vector<std::uint32_t> queue{root};
        std::vector<std::uint32_t> depth{1};
        laid_out[root] = first_node;
        for (std::size_t at = 0; at < queue.size(); ++at)
        {
            hierarchy_depth = std::max(hierarchy_depth, depth[at]);
            for (const HierarchyItem& child : nodes[queue[at]].children)
            {
                if (child.kind == GeometryChildKind::NODE)
                {
                    laid_out[child.index] = first_node + static_cast<std::uint32_t>(queue.size());
                    queue.push_back(child.index);
                    depth.push_back(depth[at] + 1);
                }
            }
        }
        if (hierarchy_depth > MAXIMUM_GEOMETRY_HIERARCHY_DEPTH)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, std::format("a virtualized geometry's hierarchy is {} levels deep (at most {})", hierarchy_depth, MAXIMUM_GEOMETRY_HIERARCHY_DEPTH));
        }
        head.nodes.resize(head.nodes.size() + queue.size() * node_bytes);
        for (std::size_t at = 0; at < queue.size(); ++at)
        {
            const std::span<std::byte> out = std::span{head.nodes}.subspan((first_node + at) * node_bytes, node_bytes);
            if (!write_node(nodes[queue[at]], laid_out, out))
            {
                return import_failure(ImportErrorCode::INTERNAL, "a virtualized geometry's hierarchy node could not hold its children's spheres");
            }
        }

        // The mesh's record.
        const BuiltMesh& source = built[mesh];
        head.meshes.push_back(GeometryMesh{
            .root_node = first_node,
            .material = meshes[mesh].material,
            .triangles = static_cast<std::uint32_t>(source.triangles),
            .finest_clusters = static_cast<std::uint32_t>(std::ranges::count_if(source.clusters, [](const BuiltCluster& cluster) { return cluster.refined < 0; })),
            .groups = static_cast<std::uint32_t>(source.groups.size()),
            .clusters = static_cast<std::uint32_t>(source.clusters.size()),
            .levels = source.levels,
            .minimum = source.minimum,
            .maximum = source.maximum});
    }
    head.hierarchy_depth = hierarchy_depth;

    // The head: its size known before it is written (the page data's length and footer offset are in it).
    const std::uint64_t head_bytes = predicted_head_bytes({head.meshes.size() * std::uint64_t{GEOMETRY_MESH_BYTES}, head.nodes.size(),
                                                           head.groups.size() * std::uint64_t{GEOMETRY_GROUP_BYTES},
                                                           head.clusters.size() * std::uint64_t{GEOMETRY_CLUSTER_BYTES},
                                                           head.pages_records.size() * std::uint64_t{GEOMETRY_PAGE_RECORD_BYTES},
                                                           head.dependencies.size() * std::uint64_t{4}, head.root_pages.size()});
    head.footer_offset = data_offset;
    head.pages_bytes = data_offset + head_bytes + GEOMETRY_TRAILER_BYTES;
    std::expected<std::vector<std::byte>, AssetError> written = write_geometry_head(head);
    if (!written)
    {
        return import_failure(ImportErrorCode::INTERNAL, std::format("a virtualized geometry's head: {}", written.error().message));
    }
    if (written->size() != head_bytes)
    {
        return import_failure(ImportErrorCode::INTERNAL, "a virtualized geometry's head is not the size predicted");
    }

    // The page data: streamed pages, the footer (a copy of the head), the trailer.
    CookedGeometry cooked{};
    cooked.pages.reserve(static_cast<std::size_t>(head.pages_bytes));
    for (std::uint32_t index = root_page_count; index < plans.size(); ++index)
    {
        cooked.pages.insert(cooked.pages.end(), encoded[index].stored.begin(), encoded[index].stored.end());
    }
    cooked.pages.insert(cooked.pages.end(), written->begin(), written->end());
    const std::array<std::byte, GEOMETRY_TRAILER_BYTES> trailer =
        geometry_trailer(data_offset, static_cast<std::uint32_t>(written->size()), static_cast<std::uint32_t>(xxh3_64(*written)));
    cooked.pages.insert(cooked.pages.end(), trailer.begin(), trailer.end());
    cooked.head = std::move(*written);

    if (statistics != nullptr)
    {
        GeometryCookStatistics counted{};
        counted.meshes = static_cast<std::uint32_t>(meshes.size());
        for (const BuiltMesh& mesh : built)
        {
            counted.triangles += mesh.triangles;
            counted.levels = std::max(counted.levels, mesh.levels);
            counted.radii_raised += mesh.radii_raised;
            counted.errors_raised += mesh.errors_raised;
        }
        for (const GeometryCluster& cluster : head.clusters)
        {
            counted.cluster_triangles += cluster.triangles;
        }
        counted.clusters = static_cast<std::uint32_t>(head.clusters.size());
        counted.groups = static_cast<std::uint32_t>(head.groups.size());
        counted.pages = static_cast<std::uint32_t>(plans.size());
        counted.root_pages = root_page_count;
        for (const EncodedPage& page : encoded)
        {
            counted.stored_pages += page.kept ? 1U : 0U;
            counted.decoded_bytes += page.decoded;
            counted.encoded_bytes += page.encoded;
            counted.stored_bytes += page.stored.size();
            counted.dgf_clusters += page.dgf_clusters;
            counted.dgf_blocks += page.dgf_blocks;
            counted.dgf_fallback_clusters += page.dgf_fallback_clusters;
        }
        counted.nodes = static_cast<std::uint32_t>(head.nodes.size() / node_bytes);
        counted.hierarchy_depth = hierarchy_depth;
        counted.head_bytes = cooked.head.size();
        counted.page_data_bytes = cooked.pages.size();
        *statistics = counted;
    }
    return cooked;
}

} // namespace gfx::assets
