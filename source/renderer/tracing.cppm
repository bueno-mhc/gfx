/// @file
/// @brief The software tracer's bounding volume hierarchies (render-design.md R10b): built on the CPU over boxes — a mesh's triangles
///        when the mesh is added, the instances when they changed — and read by gfx/renderer/tracing.glsl where rays are traced without
///        ray queries; the trace scene the frame uploads (the instances' hierarchy and each instance's record); and the CPU traversal
///        tests compare the GPU's with.
module;

export module gfx.renderer:tracing;

import std;
import gfx.renderer.enums;

export namespace gfx::renderer
{

/// @brief A node of a bounding volume hierarchy as the GPU reads it (RENDERER_BVH_NODE_WORDS words): its box, then either its first
///        child (an inner node: `count` 0; the second child follows the first) or its first primitive in the hierarchy's order (a leaf:
///        `count` primitives). Indices are relative to the hierarchy's first node and first order word.
struct GpuBvhNode
{
    std::array<float, 3> minimum{}; ///< Smallest corner of its box.
    std::uint32_t first = 0;        ///< Inner node: its first child; leaf: its first primitive in the order.
    std::array<float, 3> maximum{}; ///< Largest corner of its box.
    std::uint32_t count = 0;        ///< Leaf: its primitives (0: an inner node).
};
static_assert(sizeof(GpuBvhNode) == RENDERER_BVH_NODE_WORDS * 4);

/// @brief A primitive of a hierarchy's build: its box.
struct BvhPrimitive
{
    std::array<float, 3> minimum{}; ///< Smallest corner.
    std::array<float, 3> maximum{}; ///< Largest corner.
};

/// @brief A built hierarchy: its nodes (the root first; 2n − 1 at most for n primitives) and the primitives' order its leaves name.
struct Bvh
{
    std::vector<GpuBvhNode> nodes{};    ///< The root first.
    std::vector<std::uint32_t> order{}; ///< Primitive indices, leaves' ranges of it.
};

/// @brief Reusable storage of builds: once sized for the largest build, later builds allocate nothing.
struct BvhScratch
{
    std::vector<std::array<float, 3>> centers{}; ///< The primitives' box centers.
    std::vector<std::uint32_t> stack{};          ///< Nodes waiting for their split, with their depth.
};

/// @brief Builds @p bvh over @p primitives: binned surface area heuristic (RENDERER_BVH_BINS bins per axis), leaves of at most
///        @p leaf_size primitives, none deeper than RENDERER_BVH_MAXIMUM_DEPTH; deterministic. Reuses @p bvh's and @p scratch's storage
///        (no allocation once they hold the largest build).
void build_bvh(std::span<const BvhPrimitive> primitives,
               std::uint32_t leaf_size,
               Bvh& bvh,
               BvhScratch& scratch);

/// @brief The boxes of a mesh's triangles (@p positions three floats each, @p indices three per triangle), the primitives of its
///        hierarchy, into @p primitives (its storage reused).
void triangle_primitives(std::span<const std::array<float, 3>> positions,
                         std::span<const std::uint32_t> indices,
                         std::vector<BvhPrimitive>& primitives);

/// @brief A ray's nearest hit with a mesh's triangles (the CPU reference of the software tracer's traversal).
struct BvhHit
{
    float distance = std::numeric_limits<float>::infinity(); ///< Ray parameter of the hit (the direction's length is the unit).
    std::uint32_t triangle = ~0U;                            ///< The triangle (index / 3), ~0: none.
    float u = 0.0F;                                          ///< Barycentric weight of the triangle's second corner.
    float v = 0.0F;                                          ///< Barycentric weight of its third corner.
    bool front = true;                                       ///< The ray met the side cross(b − a, c − a) faces.
};

/// @brief The nearest hit along @p origin + t @p direction for t in (@p minimum, @p maximum), through @p bvh of the triangles: the
///        operations gfx/renderer/tracing.glsl's software traversal runs, in the same order.
[[nodiscard]] auto trace_bvh(const Bvh& bvh,
                             std::span<const std::array<float, 3>> positions,
                             std::span<const std::uint32_t> indices,
                             std::array<float, 3> origin,
                             std::array<float, 3> direction,
                             float minimum,
                             float maximum) -> BvhHit;

/// @brief An instance rays meet (Scene::traced_instances()), with what the trace scene's record of it holds.
struct TracedInstance
{
    std::uint32_t slot = 0;              ///< The instance's slot (what a hit names).
    std::uint32_t mesh = 0;              ///< The traced mesh's slot (a virtualized mesh's proxy).
    std::array<float, 12> model{};       ///< Model rows (3 × 4, row-major) relative to the frame's origin.
    std::array<float, 3> box_minimum{};  ///< The mesh's box, in its space.
    std::array<float, 3> box_maximum{};  ///< Its largest corner.
    std::uint32_t first_node_word = 0;   ///< The mesh's hierarchy in the trace pool: its first node's word.
    std::uint32_t order_word = 0;        ///< Its order's first word.
    std::uint32_t first_vertex = 0;      ///< The mesh's first vertex in the vertex pool.
    std::uint32_t first_index = 0;       ///< Its first index in the index pool.
    std::uint32_t mask = RENDERER_TRACE_MASK_ALL; ///< The rays it meets (RENDERER_TRACE_MASK_*).
    std::uint32_t vertex_count = 0;      ///< The mesh's vertices (the hardware tracer's bottom level).
    std::uint32_t index_count = 0;       ///< Its indices (3 a triangle).
    std::uint32_t mesh_generation = 0;   ///< Its slot's generation: another mesh in the same slot has another.
};

/// @brief Builds the trace scene a frame uploads: RENDERER_TRACE_HEADER_WORDS words (instances, then where the nodes, the order and
///        the records start), the instances' hierarchy (their boxes relative to the frame's origin), its order, then a record of
///        RENDERER_TRACE_RECORD_WORDS words per instance (its inverse model rows, slot, mesh's hierarchy and geometry, mask; at a
///        multiple of 4 words). Its storage is reused: once reserved for the most instances, builds allocate nothing.
class TraceSceneBuilder
{
public:
    /// @brief Words a trace scene of @p instances takes at most.
    [[nodiscard]] static constexpr auto words_for(std::uint32_t instances) noexcept -> std::uint64_t
    {
        const std::uint64_t count = instances;
        const std::uint64_t nodes = count == 0 ? 1 : 2 * count - 1;
        return RENDERER_TRACE_HEADER_WORDS + nodes * RENDERER_BVH_NODE_WORDS + count + 3 + count * RENDERER_TRACE_RECORD_WORDS;
    }

    /// @brief Sizes the storage for @p instances.
    void reserve(std::uint32_t instances);

    /// @brief Builds the trace scene of @p instances; its words, valid until the next build.
    auto build(std::span<const TracedInstance> instances) -> std::span<const std::uint32_t>;

    /// @brief The last build's words.
    [[nodiscard]] auto words() const noexcept -> std::span<const std::uint32_t>
    {
        return {m_words.data(), m_used};
    }

private:
    std::vector<BvhPrimitive> m_primitives{};
    Bvh m_bvh{};
    BvhScratch m_scratch{};
    std::vector<std::uint32_t> m_words{};
    std::size_t m_used{0};
};

} // namespace gfx::renderer
