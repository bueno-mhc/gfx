/// @file geometry.cppm
/// @brief Virtualized geometry as cooked (docs/asset-formats.md "Virtualized geometry"): meshes as graphs of clusters at every
///        level of detail, streamed in pages. Two pack entries: the **head** — header, meshes, the hierarchies over the cluster
///        groups, groups, clusters, pages, their dependencies and the root pages' bytes (a coarse mesh in one read), loaded whole
///        as a GeometryAsset and kept resident — and the **page data**, read by ranges, page by page, ending with a copy of the
///        head (the footer) and a trailer that finds it.
///
/// Clusters of up to MAXIMUM_GEOMETRY_CLUSTER_TRIANGLES triangles are grouped; each group is simplified into the clusters of
/// a coarser level, whose groups are simplified in turn, up to groups that cannot be (terminal). A group's record holds the
/// sphere and error of its simplified version; a cluster's, the group it was made by simplifying (none at the finest level).
/// For a view, a group is **coarse enough** when geometry_lod_ok() says its error seen from there is small enough, or when its
/// page is not resident; a cluster is drawn when its group is not coarse enough and the group it refines (if any) is. Errors
/// and spheres grow monotonically from a group to the groups made of its simplification (the writer makes them so, with
/// margins against rounding), and a page is resident only once the pages it depends on are, so every view and every set of
/// resident pages draws each part of the surface exactly once, at one level: no holes, no cracks (boundaries between groups
/// keep their vertices), no overlaps.
///
/// Positions are on a grid over the geometry's box (GeometryView::origin() + q × step(), q integer per axis): a vertex shared
/// by clusters of several levels decodes to the same float everywhere. Pages decode (read_geometry_page()) into the layout GPU
/// page pools hold: cluster table, vertices (float32 × 3 then the attributes' words), triangles (three 8-bit indices a word).
///
/// GeometryView::parse() checks a head whole once (sizes, counts, ranges, topological order of pages and hierarchy nodes);
/// lookups and traversals after that need no checks. select_geometry_clusters() is the CPU's traversal (the reference the GPU
/// traversal is compared with); validate_geometry() checks a geometry against its page data; export_geometry_gltf() writes
/// any set of clusters as a binary glTF.
export module gfx.assets.types:geometry;

import std;
import gfx.assets.enums;
import gfx.assets.errors;
import gfx.assets.handles;
import gfx.assets.core;

export namespace gfx::assets
{

/// @brief A sphere: a center and a radius.
struct GeometrySphere
{
    std::array<float, 3> center{}; ///< Its center.
    float radius = 0.0F;           ///< Its radius.

    [[nodiscard]] auto operator==(const GeometrySphere&) const -> bool = default;
};

/// @brief A mesh of a virtualized geometry: one material, its own graph of clusters and its own hierarchy.
struct GeometryMesh
{
    std::uint32_t root_node = 0;          ///< Its hierarchy's root node.
    std::uint32_t material = 0;           ///< Its material slot (the geometry's dependency of that index).
    std::uint32_t triangles = 0;          ///< Triangles of its finest level.
    std::uint32_t finest_clusters = 0;    ///< Clusters of its finest level.
    std::uint32_t groups = 0;             ///< Its groups (every level).
    std::uint32_t clusters = 0;           ///< Its clusters (every level).
    std::uint32_t levels = 0;             ///< Levels of its graph.
    std::array<float, 3> minimum{};       ///< Its box (decoded positions).
    std::array<float, 3> maximum{};       ///< Its box.

    [[nodiscard]] auto operator==(const GeometryMesh&) const -> bool = default;
};

/// @brief A cluster group: the clusters simplified together, and the sphere and error of their simplified version.
struct GeometryGroup
{
    GeometrySphere sphere{};          ///< The sphere of its simplified version (contains every group it was made from).
    float error = 0.0F;               ///< The error of its simplified version (+infinity: terminal, never replaced).
    std::uint32_t first_cluster = 0;  ///< Its first cluster (its clusters follow each other).
    std::uint32_t page = 0;           ///< The page holding it.
    std::uint32_t cluster_count = 0;  ///< Its clusters.
    std::uint32_t level = 0;          ///< Its level (0: the finest).
    std::uint32_t mesh = 0;           ///< Its mesh.

    [[nodiscard]] auto operator==(const GeometryGroup&) const -> bool = default;
};

/// @brief A cluster.
struct GeometryCluster
{
    GeometrySphere sphere{};                    ///< Its culling sphere (its own triangles).
    std::uint32_t refined = GEOMETRY_NO_GROUP;  ///< The group simplified into it (GEOMETRY_NO_GROUP: finest level).
    std::uint32_t group = 0;                    ///< Its group.
    std::uint32_t triangles = 0;                ///< Its triangles.
    std::uint32_t vertices = 0;                 ///< Its vertices.
    std::uint32_t cone = 0;                     ///< Its backface cone (format version 2; 0: none, never culled): the axis's x, y, z
                                                ///< snorm8 in bits 0-7, 8-15, 16-23, the cutoff's snorm8 in bits 24-31 (conservative:
                                                ///< seen from a point p, the cluster is wholly back-facing when
                                                ///< dot(center - p, axis) >= cutoff × |center - p| + radius).

    [[nodiscard]] auto operator==(const GeometryCluster&) const -> bool = default;
};

/// @brief A page: whole groups, the unit read, decoded and made resident.
struct GeometryPage
{
    std::uint64_t offset = 0;           ///< Its stored bytes: in the page data (or, for a root page, in the ROOT_PAGES section).
    std::uint32_t stored = 0;           ///< Bytes stored.
    std::uint32_t encoded = 0;          ///< Bytes once decompressed (its encoded clusters).
    std::uint32_t decoded = 0;          ///< Bytes once decoded (the GPU layout; at most the geometry's page_bytes()).
    std::uint32_t checksum = 0;         ///< Low 32 bits of the XXH3 (64 bits) of the stored bytes.
    std::uint32_t first_group = 0;      ///< Its first group.
    std::uint32_t group_count = 0;      ///< Its groups.
    std::uint32_t first_cluster = 0;    ///< Its first cluster (its groups' clusters, in order).
    std::uint32_t cluster_count = 0;    ///< Its clusters.
    std::uint32_t first_dependency = 0; ///< Its first entry in the PAGE_DEPENDENCIES section.
    std::uint32_t dependency_count = 0; ///< The pages it needs resident before it (all with smaller indices).

    [[nodiscard]] auto operator==(const GeometryPage&) const -> bool = default;
};

/// @brief A hierarchy node's child, decoded: what a traversal tests before going down.
struct GeometryChild
{
    GeometryChildKind kind = GeometryChildKind::EMPTY; ///< What it points to.
    GeometrySphere sphere{};                           ///< Contains every group below it.
    float error = 0.0F;                                ///< At least every group's error below it.
    std::uint32_t index = 0;                           ///< The node, or the first group.
    std::uint32_t count = 0;                           ///< Groups (GROUP children).
};

/// @brief A view for level-of-detail decisions, in the geometry's coordinates.
struct GeometryLodView
{
    std::array<float, 3> camera{}; ///< The eye.
    float lod_scale = 1.0F;        ///< An error e at distance d is small enough when e × lod_scale ≤ d (geometry_lod_scale()).
    float near_distance = 0.01F;   ///< Distances below it count as it (a positive near plane distance).
};

/// @brief The lod_scale drawing errors under @p threshold_pixels in a perspective of vertical cotangent @p cotangent (a
///        projection's [1][1]) over @p height_pixels.
[[nodiscard]] constexpr auto
geometry_lod_scale(float cotangent,
                   float height_pixels,
                   float threshold_pixels) noexcept -> float
{
    return cotangent * height_pixels * 0.5F / threshold_pixels;
}

/// @brief Whether the error @p error of @p sphere is small enough seen from @p view: e × lod_scale ≤ max(|camera − center| −
///        radius, near_distance) (an infinite error never is), evaluated without a square root — t = e × lod_scale; t ≤
///        near_distance, or (t + radius)² ≤ |camera − center|² — so that every operation is a correctly rounded add, multiply or
///        comparison: the GPU's traversal (gfx/assets/geometry.glsl, gfx_geometry_lod_ok(), `precise`) makes the same decision
///        bit for bit. One definition, so a group's two decisions (for its clusters, for the clusters made of its
///        simplification) always agree.
[[nodiscard]] auto geometry_lod_ok(const GeometrySphere& sphere,
                                   float error,
                                   const GeometryLodView& view) noexcept -> bool;

/// @brief The float a quantized position coordinate @p quantized decodes to: origin + quantized × step, rounded once.
[[nodiscard]] auto geometry_position(float origin,
                                     float step,
                                     std::uint32_t quantized) noexcept -> float;

/// @brief The sphere a hierarchy child's quantized center @p center and radius @p radius stand for in a node frame of origin
///        @p origin and scale @p scale (origin + center × scale, radius × scale): what traversals test, so what the cooker
///        checks its quantization against.
[[nodiscard]] auto geometry_child_sphere(const std::array<float, 3>& origin,
                                         float scale,
                                         const std::array<std::uint32_t, 3>& center,
                                         std::uint32_t radius) noexcept -> GeometrySphere;

/// @brief The 16-bit code of a hierarchy error @p error (rounded up, one step more; 0 for 0, GEOMETRY_ERROR_INFINITE for
///        infinity and errors past the scale).
[[nodiscard]] auto geometry_error_code(float error) noexcept -> std::uint32_t;

/// @brief The error a hierarchy error code @p code stands for: 0 for 0, infinity for GEOMETRY_ERROR_INFINITE, else
///        2^(code / GEOMETRY_ERROR_STEPS − GEOMETRY_ERROR_OFFSET) as ldexp(mantissa, exponent) — the mantissas of one power of
///        two rounded to float, scaled exactly — so that shaders, holding the same mantissas, decode the same float.
[[nodiscard]] auto geometry_error_value(std::uint32_t code) noexcept -> float;

/// @brief Bytes of a vertex of a geometry of @p attributes (position, then a word per attribute).
[[nodiscard]] constexpr auto
geometry_vertex_stride(GeometryAttribute attributes) noexcept -> std::uint32_t
{
    return 12U + (has_any(attributes, GeometryAttribute::NORMAL) ? 4U : 0U) + (has_any(attributes, GeometryAttribute::UV0) ? 4U : 0U);
}

/// @brief Where the parts of a decoded page are (bytes from its start; docs/asset-formats.md "Virtualized geometry").
struct GeometryPageLayout
{
    std::uint32_t clusters = 0;  ///< The cluster table: a uvec4 per cluster {first vertex, vertices, first triangle, triangles}.
    std::uint32_t vertices = 0;  ///< The vertices (stride bytes each).
    std::uint32_t triangles = 0; ///< The triangles (a word each: three 8-bit indices into the cluster's vertices).
    std::uint32_t bytes = 0;     ///< The whole page.
};

/// @brief The layout of a decoded page of @p clusters clusters, @p vertices vertices of @p stride bytes and @p triangles
///        triangles: a 16-byte header {clusters, vertices, triangles, stride}, the cluster table, the vertices, then the
///        triangles 16-byte aligned.
[[nodiscard]] constexpr auto
geometry_page_layout(std::uint32_t clusters,
                     std::uint32_t vertices,
                     std::uint32_t triangles,
                     std::uint32_t stride) noexcept -> GeometryPageLayout
{
    GeometryPageLayout layout{};
    layout.clusters = GEOMETRY_DECODED_PAGE_HEADER_BYTES;
    layout.vertices = layout.clusters + GEOMETRY_DECODED_CLUSTER_BYTES * clusters;
    layout.triangles = (layout.vertices + vertices * stride + 15U) & ~15U;
    layout.bytes = layout.triangles + 4U * triangles;
    return layout;
}

/// @brief A virtualized geometry's head, checked: a view of bytes the caller keeps alive.
class GeometryView
{
public:
    GeometryView() = default;

    /// @brief Checks @p head whole (see the file's description): CORRUPT for damaged or inconsistent bytes, DECODE_FAILED for
    ///        a version this build does not read or a required section it does not know.
    [[nodiscard]] static auto parse(std::span<const std::byte> head) noexcept -> std::expected<GeometryView, AssetError>;

    /// @brief Whether it views a head (a default-constructed view does not).
    [[nodiscard]] auto valid() const noexcept -> bool
    {
        return !m_head.empty();
    }

    [[nodiscard]] auto head() const noexcept -> std::span<const std::byte> { return m_head; }            ///< The bytes it views.
    [[nodiscard]] auto attributes() const noexcept -> GeometryAttribute { return m_attributes; }       ///< Vertex attributes.
    [[nodiscard]] auto vertex_stride() const noexcept -> std::uint32_t { return geometry_vertex_stride(m_attributes); } ///< Bytes of a vertex.
    [[nodiscard]] auto compression() const noexcept -> CompressionKind { return m_compression; }       ///< How pages are compressed.
    [[nodiscard]] auto codec() const noexcept -> GeometryCodec { return m_codec; }                     ///< How pages encode their clusters.
    [[nodiscard]] auto hierarchy_width() const noexcept -> std::uint32_t { return m_width; }           ///< Children of a node.
    [[nodiscard]] auto node_bytes() const noexcept -> std::uint32_t { return GEOMETRY_NODE_ENTRY_BYTES * (1U + m_width); } ///< Bytes of a node.
    [[nodiscard]] auto mesh_count() const noexcept -> std::uint32_t { return m_mesh_count; }           ///< Meshes.
    [[nodiscard]] auto node_count() const noexcept -> std::uint32_t { return m_node_count; }           ///< Hierarchy nodes.
    [[nodiscard]] auto group_count() const noexcept -> std::uint32_t { return m_group_count; }         ///< Groups.
    [[nodiscard]] auto cluster_count() const noexcept -> std::uint32_t { return m_cluster_count; }     ///< Clusters.
    [[nodiscard]] auto page_count() const noexcept -> std::uint32_t { return m_page_count; }           ///< Pages.
    [[nodiscard]] auto root_page_count() const noexcept -> std::uint32_t { return m_root_page_count; } ///< Root pages (the first ones).
    [[nodiscard]] auto dependency_count() const noexcept -> std::uint32_t { return m_dependency_count; } ///< Page dependency entries.
    [[nodiscard]] auto hierarchy_depth() const noexcept -> std::uint32_t { return m_hierarchy_depth; } ///< The deepest hierarchy's levels.
    [[nodiscard]] auto origin() const noexcept -> std::array<float, 3> { return m_origin; }            ///< The position grid's origin.
    [[nodiscard]] auto step() const noexcept -> float { return m_step; }                               ///< The position grid's step.
    [[nodiscard]] auto page_bytes() const noexcept -> std::uint32_t { return m_page_bytes; }           ///< The most bytes a decoded page takes.
    [[nodiscard]] auto maximum_cluster_triangles() const noexcept -> std::uint32_t { return m_cluster_triangles; } ///< A cluster's triangles at most.
    [[nodiscard]] auto pages() const noexcept -> AssetKey { return m_pages; }                          ///< The pack entry of its page data.
    [[nodiscard]] auto pages_bytes() const noexcept -> std::uint64_t { return m_pages_bytes; }         ///< Bytes of its page data (footer included).
    [[nodiscard]] auto footer_offset() const noexcept -> std::uint64_t { return m_footer_offset; }     ///< Where the footer starts in the page data.
    [[nodiscard]] auto scratch_bytes() const noexcept -> std::uint32_t { return m_scratch_bytes; }     ///< Scratch read_geometry_page() needs.

    /// @brief [offset, offset + bytes) of section @p section in the head (to upload the hot sections as they are).
    [[nodiscard]] auto section(GeometrySection section) const noexcept -> std::pair<std::uint32_t, std::uint32_t>;

    [[nodiscard]] auto mesh(std::uint32_t index) const noexcept -> GeometryMesh;           ///< Mesh @p index (< mesh_count()).
    [[nodiscard]] auto group(std::uint32_t index) const noexcept -> GeometryGroup;         ///< Group @p index (< group_count()).
    [[nodiscard]] auto cluster(std::uint32_t index) const noexcept -> GeometryCluster;     ///< Cluster @p index (< cluster_count()).
    [[nodiscard]] auto page(std::uint32_t index) const noexcept -> GeometryPage;           ///< Page @p index (< page_count()).
    [[nodiscard]] auto dependency(std::uint32_t index) const noexcept -> std::uint32_t;    ///< Dependency entry @p index.

    /// @brief Child @p slot (< hierarchy_width()) of node @p node (< node_count()), decoded.
    [[nodiscard]] auto child(std::uint32_t node,
                             std::uint32_t slot) const noexcept -> GeometryChild;

    /// @brief The stored bytes of root page @p page (< root_page_count()).
    [[nodiscard]] auto root_page(std::uint32_t page) const noexcept -> std::span<const std::byte>;

private:
    std::span<const std::byte> m_head{};
    GeometryAttribute m_attributes = GeometryAttribute::NONE;
    CompressionKind m_compression = CompressionKind::NONE;
    GeometryCodec m_codec = GeometryCodec::MESHOPTIMIZER;
    std::uint32_t m_width = 0;
    std::uint32_t m_mesh_count = 0;
    std::uint32_t m_node_count = 0;
    std::uint32_t m_group_count = 0;
    std::uint32_t m_cluster_count = 0;
    std::uint32_t m_page_count = 0;
    std::uint32_t m_root_page_count = 0;
    std::uint32_t m_dependency_count = 0;
    std::uint32_t m_hierarchy_depth = 0;
    std::array<float, 3> m_origin{};
    float m_step = 0.0F;
    std::uint32_t m_page_bytes = 0;
    std::uint32_t m_cluster_triangles = 0;
    AssetKey m_pages{};
    std::uint64_t m_pages_bytes = 0;
    std::uint64_t m_footer_offset = 0;
    std::uint32_t m_scratch_bytes = 0;
    std::array<std::uint32_t, 7> m_offsets{};
    std::array<std::uint32_t, 7> m_sizes{};
};

/// @brief What a virtualized geometry's head says (written by write_geometry_head(); the cooker fills it).
struct GeometryHeadDescription
{
    GeometryAttribute attributes = GeometryAttribute::NONE;     ///< Vertex attributes.
    CompressionKind compression = CompressionKind::ZSTD;        ///< How pages are compressed (stored when it does not shrink).
    GeometryCodec codec = GeometryCodec::MESHOPTIMIZER;         ///< How pages encode their clusters before compression.
    std::uint32_t hierarchy_width = GEOMETRY_HIERARCHY_WIDTH;   ///< Children of a node.
    std::uint32_t hierarchy_depth = 0;                          ///< The deepest hierarchy's levels.
    std::array<float, 3> origin{};                              ///< The position grid's origin.
    float step = 1.0F;                                          ///< The position grid's step.
    std::uint32_t page_bytes = GEOMETRY_PAGE_BYTES;             ///< The most bytes a decoded page takes.
    std::uint32_t cluster_triangles = GEOMETRY_CLUSTER_TRIANGLES; ///< A cluster's triangles at most.
    AssetKey pages{};                                           ///< The pack entry of the page data.
    std::uint64_t pages_bytes = 0;                              ///< Bytes of the page data (footer and trailer included).
    std::uint64_t footer_offset = 0;                            ///< Where the footer starts in the page data.
    std::vector<GeometryMesh> meshes{};                         ///< The meshes.
    std::vector<std::byte> nodes{};                             ///< The hierarchy nodes as stored (node_bytes() each).
    std::vector<GeometryGroup> groups{};                        ///< The groups, in page order.
    std::vector<GeometryCluster> clusters{};                    ///< The clusters, group after group.
    std::vector<GeometryPage> pages_records{};                  ///< The pages (root pages first; their offsets within root_pages).
    std::vector<std::uint32_t> dependencies{};                  ///< The pages' dependencies.
    std::uint32_t root_page_count = 0;                          ///< Root pages.
    std::vector<std::byte> root_pages{};                        ///< The root pages' stored bytes.
};

/// @brief The bytes of a virtualized geometry's head: GEOMETRY_FORMAT_VERSION, deterministic. DECODE_FAILED when the
///        description is inconsistent (GeometryView::parse() would refuse the result).
[[nodiscard]] auto write_geometry_head(const GeometryHeadDescription& description) -> std::expected<std::vector<std::byte>, AssetError>;

/// @brief The trailer that ends a virtualized geometry's page data, for a footer of @p footer_bytes bytes at @p footer_offset
///        whose XXH3 is @p checksum (low 32 bits).
[[nodiscard]] auto geometry_trailer(std::uint64_t footer_offset,
                                    std::uint32_t footer_bytes,
                                    std::uint32_t checksum) -> std::array<std::byte, GEOMETRY_TRAILER_BYTES>;

/// @brief Checks @p stored (the stored bytes of page @p page, as read) against its record (size, XXH3), decompresses and
///        decodes them into @p decoded (exactly page(page).decoded bytes; the GPU layout) using @p scratch (at least
///        scratch_bytes()): NONE, or CORRUPT. Allocates nothing.
[[nodiscard]] auto read_geometry_page(const GeometryView& view,
                                      std::uint32_t page,
                                      std::span<const std::byte> stored,
                                      std::span<std::byte> decoded,
                                      std::span<std::byte> scratch) noexcept -> AssetErrorCode;

/// @brief Reads ranges of a virtualized geometry's page data (the validator's and the exporter's access to it).
class GeometryPageReader
{
public:
    virtual ~GeometryPageReader() = default;

    /// @brief Reads @p bytes.size() bytes from @p offset of the page data into @p bytes: false when it cannot.
    [[nodiscard]] virtual auto read(std::uint64_t offset,
                                    std::span<std::byte> bytes) noexcept -> bool = 0;

protected:
    GeometryPageReader() = default;
    GeometryPageReader(const GeometryPageReader&) = default;
    auto operator=(const GeometryPageReader&) -> GeometryPageReader& = default;
};

/// @brief A GeometryPageReader over page data in memory.
class MemoryGeometryPageReader final : public GeometryPageReader
{
public:
    explicit MemoryGeometryPageReader(std::span<const std::byte> data) noexcept
        : m_data{data}
    {
    }

    [[nodiscard]] auto read(std::uint64_t offset,
                            std::span<std::byte> bytes) noexcept -> bool override;

private:
    std::span<const std::byte> m_data;
};

/// @brief The head kept at the end of a virtualized geometry's page data (the footer, found by the trailer), for a head that
///        cannot be read or parsed: @p data reads the page data, @p pages_bytes is its size (the page data entry's). The bytes
///        returned parse (GeometryView::parse()) into a view whose page data is this one. CORRUPT when the trailer, the footer's
///        checksum or the footer itself is damaged, or names other page data.
[[nodiscard]] auto recover_geometry_head(GeometryPageReader& data,
                                         std::uint64_t pages_bytes) -> std::expected<std::vector<std::byte>, AssetError>;

/// @brief Page @p page of @p view read (root pages from the head, the others through @p data) and decoded: CORRUPT when it
///        cannot be read or does not decode.
[[nodiscard]] auto decode_geometry_page(const GeometryView& view,
                                        GeometryPageReader& data,
                                        std::uint32_t page) -> std::expected<std::vector<std::byte>, AssetError>;

/// @brief What a traversal did.
struct GeometryTraversalStatistics
{
    std::uint32_t nodes = 0;    ///< Nodes visited.
    std::uint32_t groups = 0;   ///< Groups tested.
    std::uint32_t clusters = 0; ///< Clusters selected.
};

/// @brief The clusters of mesh @p mesh drawn from @p lod (see the file's description), appended to @p clusters in traversal
///        order: pages whose bit is clear in @p resident (a bit per page, page p in word p / 64, bit p % 64) count as not
///        resident; an empty @p resident means every page is. The root pages must be resident. Allocates nothing once
///        @p clusters has room.
auto select_geometry_clusters(const GeometryView& view,
                              std::uint32_t mesh,
                              const GeometryLodView& lod,
                              std::span<const std::uint64_t> resident,
                              std::vector<std::uint32_t>& clusters,
                              GeometryTraversalStatistics* statistics = nullptr) noexcept -> void;

/// @brief The groups of mesh @p mesh not coarse enough from @p lod by their error alone (whatever is resident), appended to
///        @p groups in traversal order: the groups whose clusters a cut from @p lod draws with every page resident, and the
///        coarser groups they come from — their pages are what a traversal reports as wanted (append_geometry_feedback()).
///        Allocates nothing once @p groups has room.
auto select_geometry_groups(const GeometryView& view,
                            std::uint32_t mesh,
                            const GeometryLodView& lod,
                            std::vector<std::uint32_t>& groups,
                            GeometryTraversalStatistics* statistics = nullptr) noexcept -> void;

/// @brief The clusters of level @p level of mesh @p mesh (clusters of groups of that level, and of terminal groups below
///        it: the cut a whole level makes), appended to @p clusters.
auto select_geometry_level(const GeometryView& view,
                           std::uint32_t mesh,
                           std::uint32_t level,
                           std::vector<std::uint32_t>& clusters) -> void;

/// @brief What is wrong with a virtualized geometry and its page data, named (empty: nothing): a page that cannot be read or
///        decoded or disagrees with its clusters' counts, a cluster whose sphere misses its vertices, a group whose sphere or
///        error does not contain those of a group it was made from, a hierarchy child whose sphere or error does not cover what
///        is below it or a group reached other than once, a page dependency missing (pages of the groups made from its groups)
///        or out of order, a terminal group outside the root pages or a root page holding another, a footer that is not a copy
///        of the head. At most @p limit problems.
[[nodiscard]] auto validate_geometry(const GeometryView& view,
                                     GeometryPageReader& data,
                                     std::uint32_t limit = 32) -> std::vector<std::string>;

/// @brief Triangles decoded from clusters of a virtualized geometry (decode_geometry_clusters()).
struct GeometryTriangles
{
    std::vector<std::array<float, 3>> positions{}; ///< The vertices' positions, as decoded (in the geometry's space).
    std::vector<std::array<float, 3>> normals{};   ///< Their normals (empty: the geometry has none).
    std::vector<std::array<float, 2>> uvs{};       ///< Their texture coordinates (empty: the geometry has none).
    std::vector<std::uint32_t> indices{};          ///< Three per triangle, as the clusters wind them.
};

/// @brief @p clusters of @p view decoded (pages read through @p data, root pages from the head), their triangles in the order given:
///        each cluster's vertices once, or with @p weld every vertex once per position (clusters' borders decode to the same floats:
///        a closed surface's welded triangles are closed; the first vertex at a position gives its normal and texture coordinates).
///        CORRUPT when a page cannot be read.
[[nodiscard]] auto decode_geometry_clusters(const GeometryView& view,
                                            GeometryPageReader& data,
                                            std::span<const std::uint32_t> clusters,
                                            bool weld) -> std::expected<GeometryTriangles, AssetError>;

/// @brief The largest deviation from the source of @p clusters (each cluster's: the error of the simplification that made it, 0 for
///        clusters of level 0), in the geometry's space.
[[nodiscard]] auto geometry_clusters_error(const GeometryView& view,
                                           std::span<const std::uint32_t> clusters) noexcept -> float;

/// @brief @p clusters (of any meshes of @p view) as a binary glTF: a mesh per geometry mesh present, one primitive each
///        (positions, normals and texture coordinates when the geometry has them, 32-bit indices), clusters' vertices as decoded.
///        CORRUPT when a page cannot be read.
[[nodiscard]] auto export_geometry_gltf(const GeometryView& view,
                                        GeometryPageReader& data,
                                        std::span<const std::uint32_t> clusters) -> std::expected<std::vector<std::byte>, AssetError>;

/// @brief A virtualized geometry's head as the AssetManager loads it: kept resident while the geometry is used; its pages are
///        read from the page data entry view.pages() by whoever streams them (AM7.2's provider).
struct GeometryAsset
{
    static constexpr std::string_view ASSET_TYPE_NAME = GEOMETRY_ASSET_TYPE_NAME;

    std::vector<std::byte> bytes{};              ///< The head.
    GeometryView view{};                         ///< Its view (of bytes: their storage moves with the vector).
    std::vector<UntypedAssetHandle> materials{}; ///< Its material slots: the handles of its dependencies, in order.

    GeometryAsset() = default;
    GeometryAsset(GeometryAsset&&) noexcept = default;
    auto operator=(GeometryAsset&&) noexcept -> GeometryAsset& = default;
    GeometryAsset(const GeometryAsset&) = delete;
    auto operator=(const GeometryAsset&) -> GeometryAsset& = delete;
    ~GeometryAsset() = default;

    /// @brief Reads a head (GeometryView::parse()'s errors; CORRUPT when a mesh names a material slot it has no dependency for).
    static auto decode(const DecodeInput& input) -> std::expected<GeometryAsset, AssetError>;

    /// @brief No geometry (an invalid view).
    static auto placeholder() -> GeometryAsset;

    /// @brief The memory it holds.
    [[nodiscard]] auto memory_bytes() const noexcept -> std::uint64_t
    {
        return sizeof(GeometryAsset) + bytes.capacity() + materials.capacity() * sizeof(UntypedAssetHandle);
    }
};

// =================================================================================================
// The records shaders read (gfx/assets/geometry_records.glsl is written from these at build time)
// =================================================================================================

/// @brief Fields of a head's header that readers use (the page data's GUID, variant and sizes, and the reserved words, are the
///        CPU's only).
inline constexpr std::array GEOMETRY_HEADER_FIELDS{
    GpuRecordField{.name = "magic", .offset = 0, .description = "GGEO"},
    GpuRecordField{.name = "version", .offset = 4, .shift = 0, .bits = 16, .description = "the format's version"},
    GpuRecordField{.name = "hierarchy_width", .offset = 4, .shift = 16, .bits = 8, .description = "children of a hierarchy node"},
    GpuRecordField{.name = "compression", .offset = 4, .shift = 24, .bits = 8, .description = "CompressionKind of the pages"},
    GpuRecordField{.name = "attributes", .offset = 8, .shift = 0, .bits = 8, .description = "GeometryAttribute bits"},
    GpuRecordField{.name = "hierarchy_depth", .offset = 8, .shift = 8, .bits = 8, .description = "levels of the deepest hierarchy"},
    GpuRecordField{.name = "cluster_triangles", .offset = 8, .shift = 16, .bits = 16, .description = "triangles of a cluster at most"},
    GpuRecordField{.name = "section_count", .offset = 12, .description = "entries of the section table"},
    GpuRecordField{.name = "meshes", .offset = 16, .description = "meshes"},
    GpuRecordField{.name = "nodes", .offset = 20, .description = "hierarchy nodes"},
    GpuRecordField{.name = "groups", .offset = 24, .description = "groups"},
    GpuRecordField{.name = "clusters", .offset = 28, .description = "clusters"},
    GpuRecordField{.name = "pages", .offset = 32, .description = "pages"},
    GpuRecordField{.name = "root_pages", .offset = 36, .description = "root pages (the first pages)"},
    GpuRecordField{.name = "dependencies", .offset = 40, .description = "page dependency entries"},
    GpuRecordField{.name = "page_bytes", .offset = 44, .description = "bytes a decoded page takes at most"},
    GpuRecordField{.name = "origin", .type = GpuFieldType::FLOAT_3, .offset = 48, .description = "the position grid's origin"},
    GpuRecordField{.name = "step", .type = GpuFieldType::FLOAT, .offset = 60, .description = "the position grid's step"},
};

/// @brief Fields of a section table entry.
inline constexpr std::array GEOMETRY_SECTION_FIELDS{
    GpuRecordField{.name = "kind", .offset = 0, .description = "GeometrySection"},
    GpuRecordField{.name = "flags", .offset = 4, .description = "bit 0: required"},
    GpuRecordField{.name = "offset", .offset = 8, .description = "bytes from the head's start"},
    GpuRecordField{.name = "bytes", .offset = 12, .description = "its size"},
};

/// @brief Fields of a mesh record.
inline constexpr std::array GEOMETRY_MESH_FIELDS{
    GpuRecordField{.name = "root_node", .offset = 0, .description = "its hierarchy's root node"},
    GpuRecordField{.name = "material", .offset = 4, .description = "its material slot"},
    GpuRecordField{.name = "triangles", .offset = 8, .description = "triangles of its finest level"},
    GpuRecordField{.name = "finest_clusters", .offset = 12, .description = "clusters of its finest level"},
    GpuRecordField{.name = "groups", .offset = 16, .description = "its groups"},
    GpuRecordField{.name = "clusters", .offset = 20, .description = "its clusters"},
    GpuRecordField{.name = "levels", .offset = 24, .description = "levels of its graph"},
    GpuRecordField{.name = "minimum", .type = GpuFieldType::FLOAT_3, .offset = 32, .description = "its box's minimum"},
    GpuRecordField{.name = "maximum", .type = GpuFieldType::FLOAT_3, .offset = 44, .description = "its box's maximum"},
};

/// @brief Fields of a hierarchy node's frame (its first 16 bytes; a child record of 16 bytes per slot follows).
inline constexpr std::array GEOMETRY_NODE_FRAME_FIELDS{
    GpuRecordField{.name = "origin", .type = GpuFieldType::FLOAT_3, .offset = 0, .description = "the frame's origin"},
    GpuRecordField{.name = "scale", .type = GpuFieldType::FLOAT, .offset = 12, .description = "the frame's scale"},
};

/// @brief Fields of a hierarchy node's child record.
inline constexpr std::array GEOMETRY_NODE_CHILD_FIELDS{
    GpuRecordField{.name = "x", .offset = 0, .shift = 0, .bits = 16, .description = "its sphere's center, quantized in the frame"},
    GpuRecordField{.name = "y", .offset = 0, .shift = 16, .bits = 16, .description = "its sphere's center, quantized in the frame"},
    GpuRecordField{.name = "z", .offset = 4, .shift = 0, .bits = 16, .description = "its sphere's center, quantized in the frame"},
    GpuRecordField{.name = "radius", .offset = 4, .shift = 16, .bits = 16, .description = "its sphere's radius, quantized in the frame"},
    GpuRecordField{.name = "error_code", .offset = 8, .shift = 0, .bits = 16, .description = "its error on the logarithmic scale"},
    GpuRecordField{.name = "count", .offset = 8, .shift = 16, .bits = 8, .description = "groups (GROUP children)"},
    GpuRecordField{.name = "kind", .offset = 8, .shift = 24, .bits = 8, .description = "GeometryChildKind"},
    GpuRecordField{.name = "index", .offset = 12, .description = "the node, or the first group"},
};

/// @brief Fields of a group record.
inline constexpr std::array GEOMETRY_GROUP_FIELDS{
    GpuRecordField{.name = "center", .type = GpuFieldType::FLOAT_3, .offset = 0, .description = "its simplified version's sphere"},
    GpuRecordField{.name = "radius", .type = GpuFieldType::FLOAT, .offset = 12, .description = "its simplified version's sphere"},
    GpuRecordField{.name = "error", .type = GpuFieldType::FLOAT, .offset = 16, .description = "its simplified version's error (+infinity: terminal)"},
    GpuRecordField{.name = "first_cluster", .offset = 20, .description = "its first cluster"},
    GpuRecordField{.name = "page", .offset = 24, .description = "the page holding it"},
    GpuRecordField{.name = "cluster_count", .offset = 28, .shift = 0, .bits = 8, .description = "its clusters"},
    GpuRecordField{.name = "level", .offset = 28, .shift = 8, .bits = 8, .description = "its level (0: the finest)"},
    GpuRecordField{.name = "mesh", .offset = 28, .shift = 16, .bits = 16, .description = "its mesh"},
};

/// @brief Fields of a cluster record.
inline constexpr std::array GEOMETRY_CLUSTER_FIELDS{
    GpuRecordField{.name = "center", .type = GpuFieldType::FLOAT_3, .offset = 0, .description = "its culling sphere"},
    GpuRecordField{.name = "radius", .type = GpuFieldType::FLOAT, .offset = 12, .description = "its culling sphere"},
    GpuRecordField{.name = "refined", .offset = 16, .description = "the group it refines (GEOMETRY_NO_GROUP: none)"},
    GpuRecordField{.name = "group", .offset = 20, .description = "its group"},
    GpuRecordField{.name = "triangles", .offset = 24, .shift = 0, .bits = 16, .description = "its triangles"},
    GpuRecordField{.name = "vertices", .offset = 24, .shift = 16, .bits = 16, .description = "its vertices"},
    GpuRecordField{.name = "cone", .offset = 28, .description = "its backface cone: axis snorm8 x, y, z, cutoff snorm8 (0: none)"},
};

/// @brief Fields of a page record.
inline constexpr std::array GEOMETRY_PAGE_FIELDS{
    GpuRecordField{.name = "offset_low", .offset = 0, .description = "where its stored bytes are in the page data (low word)"},
    GpuRecordField{.name = "offset_high", .offset = 4, .description = "where its stored bytes are in the page data (high word)"},
    GpuRecordField{.name = "stored", .offset = 8, .description = "bytes stored"},
    GpuRecordField{.name = "encoded", .offset = 12, .description = "bytes once decompressed"},
    GpuRecordField{.name = "decoded", .offset = 16, .description = "bytes once decoded (the pool's layout)"},
    GpuRecordField{.name = "checksum", .offset = 20, .description = "low 32 bits of the XXH3-64 of the stored bytes"},
    GpuRecordField{.name = "first_group", .offset = 24, .description = "its first group"},
    GpuRecordField{.name = "group_count", .offset = 28, .description = "its groups"},
    GpuRecordField{.name = "first_cluster", .offset = 32, .description = "its first cluster"},
    GpuRecordField{.name = "cluster_count", .offset = 36, .description = "its clusters"},
    GpuRecordField{.name = "first_dependency", .offset = 40, .description = "its first dependency entry"},
    GpuRecordField{.name = "dependency_count", .offset = 44, .description = "its dependency entries"},
};

/// @brief Fields of a decoded page's header (geometry_page_layout(): what a pool slot starts with).
inline constexpr std::array GEOMETRY_DECODED_PAGE_FIELDS{
    GpuRecordField{.name = "clusters", .offset = 0, .description = "clusters (a decoded cluster record each follows)"},
    GpuRecordField{.name = "vertices", .offset = 4, .description = "vertices (after the cluster records)"},
    GpuRecordField{.name = "triangles", .offset = 8, .description = "triangles (a word each, from the next 16-byte boundary)"},
    GpuRecordField{.name = "stride", .offset = 12, .description = "bytes of a vertex"},
};

/// @brief Fields of a decoded page's cluster record.
inline constexpr std::array GEOMETRY_DECODED_CLUSTER_FIELDS{
    GpuRecordField{.name = "first_vertex", .offset = 0, .description = "its first vertex in the page"},
    GpuRecordField{.name = "vertices", .offset = 4, .description = "its vertices"},
    GpuRecordField{.name = "first_triangle", .offset = 8, .description = "its first triangle in the page"},
    GpuRecordField{.name = "triangles", .offset = 12, .description = "its triangles"},
};

/// @brief A head's header.
inline constexpr GpuRecordLayout GEOMETRY_HEADER_RECORD{
    .name = "geometry_header", .bytes = GEOMETRY_HEADER_BYTES, .fields = GEOMETRY_HEADER_FIELDS, .description = "A head's header"};
/// @brief A section table entry.
inline constexpr GpuRecordLayout GEOMETRY_SECTION_RECORD{
    .name = "geometry_section", .bytes = GEOMETRY_SECTION_ENTRY_BYTES, .fields = GEOMETRY_SECTION_FIELDS, .description = "A section table entry"};
/// @brief A mesh record.
inline constexpr GpuRecordLayout GEOMETRY_MESH_RECORD{
    .name = "geometry_mesh", .bytes = GEOMETRY_MESH_BYTES, .fields = GEOMETRY_MESH_FIELDS, .description = "A mesh"};
/// @brief A hierarchy node's frame.
inline constexpr GpuRecordLayout GEOMETRY_NODE_FRAME_RECORD{
    .name = "geometry_node_frame", .bytes = GEOMETRY_NODE_ENTRY_BYTES, .fields = GEOMETRY_NODE_FRAME_FIELDS, .description = "A hierarchy node's frame"};
/// @brief A hierarchy node's child.
inline constexpr GpuRecordLayout GEOMETRY_NODE_CHILD_RECORD{
    .name = "geometry_node_child", .bytes = GEOMETRY_NODE_ENTRY_BYTES, .fields = GEOMETRY_NODE_CHILD_FIELDS, .description = "A hierarchy node's child"};
/// @brief A group record.
inline constexpr GpuRecordLayout GEOMETRY_GROUP_RECORD{
    .name = "geometry_group", .bytes = GEOMETRY_GROUP_BYTES, .fields = GEOMETRY_GROUP_FIELDS, .description = "A cluster group"};
/// @brief A cluster record.
inline constexpr GpuRecordLayout GEOMETRY_CLUSTER_RECORD{
    .name = "geometry_cluster", .bytes = GEOMETRY_CLUSTER_BYTES, .fields = GEOMETRY_CLUSTER_FIELDS, .description = "A cluster"};
/// @brief A page record.
inline constexpr GpuRecordLayout GEOMETRY_PAGE_RECORD{
    .name = "geometry_page", .bytes = GEOMETRY_PAGE_RECORD_BYTES, .fields = GEOMETRY_PAGE_FIELDS, .description = "A page"};
/// @brief A decoded page's header.
inline constexpr GpuRecordLayout GEOMETRY_DECODED_PAGE_RECORD{
    .name = "geometry_decoded_page", .bytes = GEOMETRY_DECODED_PAGE_HEADER_BYTES, .fields = GEOMETRY_DECODED_PAGE_FIELDS,
    .description = "A decoded page's header"};
/// @brief A decoded page's cluster record.
inline constexpr GpuRecordLayout GEOMETRY_DECODED_CLUSTER_RECORD{
    .name = "geometry_decoded_cluster", .bytes = GEOMETRY_DECODED_CLUSTER_BYTES, .fields = GEOMETRY_DECODED_CLUSTER_FIELDS,
    .description = "A decoded page's cluster record"};

/// @brief Every record of a virtualized geometry shaders read, in the order gfx/assets/geometry_records.glsl declares them.
inline constexpr std::array GEOMETRY_GPU_RECORDS{
    GEOMETRY_HEADER_RECORD, GEOMETRY_SECTION_RECORD, GEOMETRY_MESH_RECORD, GEOMETRY_NODE_FRAME_RECORD, GEOMETRY_NODE_CHILD_RECORD,
    GEOMETRY_GROUP_RECORD, GEOMETRY_CLUSTER_RECORD, GEOMETRY_PAGE_RECORD, GEOMETRY_DECODED_PAGE_RECORD, GEOMETRY_DECODED_CLUSTER_RECORD,
};

static_assert(std::ranges::all_of(GEOMETRY_GPU_RECORDS, [](const GpuRecordLayout& record) { return record.valid(); }),
              "a geometry record's description is inconsistent");

} // namespace gfx::assets

// The type's handle instantiated once (CLAUDE.md §6, defect 13).
template class gfx::Handle<gfx::assets::AssetTag<gfx::assets::GeometryAsset>>;
