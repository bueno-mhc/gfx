/// @file geometry.cppm
/// @brief Cooking virtualized geometry (docs/asset-formats.md "Virtualized geometry"): meshes turned into graphs of clusters at
///        every level of detail, hierarchies over their cluster groups and pages streamed by ranges.
///
/// Positions are snapped first to the geometry's grid (GeometryCookSettings::position_bits per axis over the box of every
/// mesh), so the builder works on the positions shaders decode. Each mesh's cluster graph is built by meshoptimizer's cluster
/// level-of-detail builder (demo/clusterlod.h: clusters of up to cluster_triangles triangles, groups partitioned spatially,
/// simplified with their boundaries locked — attribute-aware, texture seams protected —, until a group cannot be), a mesh
/// per job on the application's JobScheduler. Spheres and errors are then made monotonic from each group to the groups made
/// of its simplification, with margins against rounding (GEOMETRY_RADIUS_MARGIN, GEOMETRY_ERROR_MARGIN). Groups are ordered
/// terminal first (the root pages: a coarse version of every mesh in one read), then by level, coarse to fine, then along a
/// 3D Hilbert curve, and packed whole into pages of at most page_bytes decoded; a page depends on the pages of the groups
/// made from its groups. Each mesh's hierarchy has a subtree per level (and one for its terminal groups) of Hilbert-ordered
/// groups, hierarchy_width children a node, under a top tree, laid out breadth first, children's spheres quantized outward
/// to 16 bits in their node's frame and errors rounded up. Pages are encoded (meshoptimizer's vertex and index codecs) and
/// compressed alone, a page per job, so the bytes do not depend on the number of threads.
export module gfx.assets.import:geometry;

import std;
import gfx.core.jobs;
import gfx.assets;
import :context;
import :imported;

export namespace gfx::assets
{

/// @brief One mesh of a virtualized geometry to cook: triangles over positions, with optional normals and texture
///        coordinates (one per position), and the material slot it is drawn with.
struct GeometryMeshSource
{
    std::span<const std::array<float, 3>> positions{}; ///< Its positions.
    std::span<const std::array<float, 3>> normals{};   ///< Unit normals (empty: none).
    std::span<const std::array<float, 2>> uvs{};       ///< Texture coordinates (empty: none).
    std::span<const std::uint32_t> indices{};          ///< Its triangles (a multiple of 3; degenerate ones are dropped).
    std::uint32_t material = 0;                        ///< Its material slot (an index into the geometry's dependencies).
};

/// @brief What cooking a virtualized geometry made.
struct GeometryCookStatistics
{
    std::uint32_t meshes = 0;            ///< Meshes.
    std::uint64_t triangles = 0;         ///< Triangles of the finest levels (degenerate ones dropped).
    std::uint64_t cluster_triangles = 0; ///< Triangles of every cluster of every level.
    std::uint32_t clusters = 0;          ///< Clusters (every level).
    std::uint32_t groups = 0;            ///< Groups (every level).
    std::uint32_t levels = 0;            ///< The most levels of a mesh.
    std::uint32_t pages = 0;             ///< Pages.
    std::uint32_t root_pages = 0;        ///< Root pages (held in the head).
    std::uint32_t stored_pages = 0;      ///< Pages stored as they are (compression did not shrink them).
    std::uint32_t nodes = 0;             ///< Hierarchy nodes.
    std::uint32_t hierarchy_depth = 0;   ///< The deepest hierarchy's levels.
    std::uint32_t radii_raised = 0;      ///< Group spheres grown to contain the spheres of the groups they were made from.
    std::uint32_t errors_raised = 0;     ///< Group errors raised above those of the groups they were made from.
    std::uint64_t decoded_bytes = 0;     ///< Bytes of every page decoded.
    std::uint64_t encoded_bytes = 0;     ///< Bytes of every page encoded (before compression).
    std::uint64_t stored_bytes = 0;      ///< Bytes of every page stored.
    std::uint64_t head_bytes = 0;        ///< Bytes of the head.
    std::uint64_t page_data_bytes = 0;   ///< Bytes of the page data (footer and trailer included).
    std::uint32_t dgf_clusters = 0;      ///< Clusters encoded in DGF blocks (GeometryCodec::DGF).
    std::uint32_t dgf_blocks = 0;        ///< DGF blocks.
    std::uint32_t dgf_fallback_clusters = 0; ///< Clusters of DGF pages encoded through meshoptimizer's codecs (spanning 2^16 grid steps
                                             ///< or more on an axis, or refused by DGF's packer).
};

/// @brief A cooked virtualized geometry: its head (a GeometryAsset) and its page data (the pack entry its head names).
struct CookedGeometry
{
    std::vector<std::byte> head{};  ///< The head.
    std::vector<std::byte> pages{}; ///< The page data: streamed pages, then a copy of the head and the trailer.
};

/// @brief Cooks @p meshes with @p settings (see the file's description), the head naming @p pages as its page data's pack
///        entry. INVALID_CONTENT for no mesh, a mesh without triangles, indices or attributes that disagree with its positions,
///        positions that are not finite, settings out of range; LIMIT_EXCEEDED for more than MAXIMUM_GEOMETRY_MESHES meshes, a
///        group whose decoded clusters do not fit in a page, more levels or a deeper hierarchy than the format holds.
///        @p scheduler (may be null: the caller's thread) builds the meshes' graphs and encodes the pages. Deterministic.
[[nodiscard]] auto cook_geometry(std::span<const GeometryMeshSource> meshes,
                                 const GeometryCookSettings& settings,
                                 AssetKey pages,
                                 JobScheduler* scheduler = nullptr,
                                 GeometryCookStatistics* statistics = nullptr) -> std::expected<CookedGeometry, ImportError>;

/// @brief The index along a 3D Hilbert curve of order @p bits (1 to 21) of the cell (@p x, @p y, @p z) (each below 2^bits):
///        consecutive indices are cells that share a face (Skilling's transposition).
[[nodiscard]] constexpr auto
hilbert_index_3d(std::uint32_t x,
                 std::uint32_t y,
                 std::uint32_t z,
                 std::uint32_t bits) noexcept -> std::uint64_t
{
    std::array<std::uint32_t, 3> axes{x, y, z};
    const std::uint32_t highest = 1U << (bits - 1U);

    // Inverse undo: the transposition's rotations and reflections, coarse to fine.
    for (std::uint32_t bit = highest; bit > 1U; bit >>= 1U)
    {
        const std::uint32_t lower = bit - 1U;
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            if ((axes[axis] & bit) != 0U)
            {
                axes[0] ^= lower;
            }
            else
            {
                const std::uint32_t swapped = (axes[0] ^ axes[axis]) & lower;
                axes[0] ^= swapped;
                axes[axis] ^= swapped;
            }
        }
    }

    // Gray encoding.
    axes[1] ^= axes[0];
    axes[2] ^= axes[1];
    std::uint32_t flip = 0;
    for (std::uint32_t bit = highest; bit > 1U; bit >>= 1U)
    {
        if ((axes[2] & bit) != 0U)
        {
            flip ^= bit - 1U;
        }
    }
    for (std::uint32_t& axis : axes)
    {
        axis ^= flip;
    }

    // The transposed index interleaved: bit b of axis a is bit 3b + 2 − a of the index.
    std::uint64_t index = 0;
    for (std::uint32_t bit = bits; bit-- > 0;)
    {
        for (const std::uint32_t axis : axes)
        {
            index = (index << 1U) | ((axis >> bit) & 1U);
        }
    }
    return index;
}

} // namespace gfx::assets
