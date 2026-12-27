/// @file gpu_narrow_phase.cppm
/// @brief The GPU backend's narrow phase (exported by gfx.physics.gpu_xpbd): a table of shapes on the GPU (every kind:
///        convex shapes, triangle meshes, height fields, compounds), the boxes of posed instances (what a GpuBvh is built
///        over), the contact manifolds of each candidate pair, and the contact cache matching this step's points to the
///        previous step's — recorded into the caller's command buffer like GpuPrimitives and GpuBvh.
///
/// **The CPU's narrow phase, on the GPU.** The shaders port physics::collide() operation by operation. A pair becomes its
/// sub-pairs in the order collide() visits them — compounds descended through the CPU's own static hierarchies (the first
/// shape's before the second's), a convex shape against the triangles under its box, two meshes or height fields triangle
/// by triangle — then each sub-pair collides as collide_convex() dispatches it (the analytic pairs, separating axes for two
/// boxes and two triangles, GJK, EPA and face clipping otherwise), triangle contacts one-sided unless the mesh is
/// two-sided and corrected on inactive edges, and each pair's manifolds merge as collide() merges them (normals within the
/// merge cosine, four points, the deepest `maximum_manifolds`). So a pair's manifolds are the ones physics::collide()
/// makes at the same poses, within float rounding (GPU divisions, square roots and sines are not the CPU's).
///
/// **Deterministic.** Sub-pairs and manifolds go to slots scanned from counts; the cache sorts by pair with stable sorts and
/// finds predecessors by binary search. The same inputs give the same bits.
export module gfx.physics.gpu_xpbd:narrow_phase;

import std;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.profiler.graphics;
import gfx.physics.enums;
import gfx.physics.gpu_common;
import gfx.physics.narrow_phase;
import gfx.physics.shapes;
import :settings;
import :primitives;

export namespace gfx::physics::gpu_xpbd
{

/// @brief A shape at a pose, as the narrow phase reads it.
struct GpuInstance
{
    std::array<float, 3> position{};                          ///< The shape's frame in the world.
    std::uint32_t shape = 0;                                  ///< Its index in the GpuNarrowPhase's shape table.
    std::array<float, 4> orientation{0.0F, 0.0F, 0.0F, 1.0F}; ///< Unit quaternion x, y, z, w.
};

/// @brief A contact point of a GpuManifold.
struct GpuContactPoint
{
    std::array<float, 3> position{}; ///< Midway between the surfaces (world space).
    float separation = 0.0F;         ///< Along the manifold's normal (negative: overlapping).
    ContactFeature feature{};        ///< As physics::collide() names it (its triangles, its local features).
    std::uint32_t reserved = 0;      ///< (Alignment.)
};

/// @brief A manifold of a pair: up to four points sharing a normal from the first instance to the second.
struct GpuManifold
{
    std::uint32_t first = 0;                   ///< The pair's first instance.
    std::uint32_t second = 0;                  ///< Its second instance.
    std::uint32_t point_count = 0;             ///< 0: an empty slot.
    std::uint32_t algorithm = 0;               ///< The ContactAlgorithm that made it (its value).
    std::uint32_t sub_shape_first = NO_SUB_SHAPE;  ///< The first shape's compound child or triangle it comes from.
    std::uint32_t sub_shape_second = NO_SUB_SHAPE; ///< The second shape's.
    std::array<std::uint32_t, 2> reserved{};   ///< (Alignment.)
    std::array<float, 3> normal{};             ///< Unit length (zero in an empty slot).
    float reserved_normal = 0.0F;              ///< (Alignment.)
    std::array<GpuContactPoint, MAXIMUM_MANIFOLD_POINTS> points{}; ///< The first point_count in use, the others zero.
};

/// @brief Where GpuNarrowPhase::collide() writes.
struct GpuManifoldSpans
{
    GpuSpan manifolds{};        ///< GpuManifold slots: each pair's manifolds from its first slot, the slots after them empty.
    GpuSpan ranges{};           ///< Per pair: its first slot (from `manifolds`) and its manifolds (two words).
    GpuSpan total{};            ///< A word: the slots the pairs needed (above `capacity`: the pairs past it were cut short).
    std::uint32_t capacity = 0; ///< Slots of `manifolds`, at most reserved_manifolds().
};

/// @brief Where GpuNarrowPhase::pieces() leaves the mid phase's output.
struct GpuPieceSpans
{
    GpuSpan sub_pairs{}; ///< The sub-pairs (narrow_phase.glsl's SubPair: SUB_PAIR_VECTORS vectors each).
    GpuSpan counts{};    ///< Per pair: its sub-pairs.
    GpuSpan offsets{};   ///< Per pair: its first sub-pair.
};

/// @brief @p manifold as the CPU's narrow phase holds one (its points' impulses zero).
[[nodiscard]] auto to_contact_manifold(const GpuManifold& manifold) noexcept -> ContactManifold;

/// @brief What a contact cache may know of the previous manifolds (GpuNarrowPhase::match()).
struct GpuMatchOptions
{
    std::uint32_t instance_count = 0; ///< Above every instance the manifolds name: the sorts take its bits only (an empty
                                      ///< manifold sorts at it); 0: unknown (32-bit keys).
    GpuSpan listed{};                 ///< The previous slots to match against, in order (a word each); none: every slot.
};

/// @brief The narrow phase: its pipelines, its shape table, its scratch.
class GpuNarrowPhase
{
public:
    /// @param device     The device (it outlives the narrow phase).
    /// @param primitives The primitives it scans and sorts with (they outlive it; reserved by reserve()).
    GpuNarrowPhase(Device& device,
                   GpuPrimitives& primitives);
    ~GpuNarrowPhase();

    GpuNarrowPhase(const GpuNarrowPhase&) = delete;
    auto operator=(const GpuNarrowPhase&) -> GpuNarrowPhase& = delete;

    /// @brief Adds @p shape to the shape table (a copy: hulls with their faces, meshes with their triangles, active edges
    ///        and static hierarchy, height fields with their heights and active edges, compounds with their children —
    ///        each child added too, a child shared by several stored once).
    /// @return Its index (GpuInstance::shape).
    /// @throws BackendCapabilityError for compounds holding compounds deeper than GPU_XPBD_COMPOUND_DEPTH.
    auto add_shape(const Shape& shape) -> std::uint32_t;

    /// @brief Throws what add_shape() would for @p shape (BackendCapabilityError for compounds holding compounds deeper
    ///        than GPU_XPBD_COMPOUND_DEPTH), without adding it.
    static void check_shape(const Shape& shape);

    /// @brief The index of child @p child of the compound @p compound (an index add_shape() returned for it, or this).
    [[nodiscard]] auto child_shape(std::uint32_t compound,
                                   std::uint32_t child) const noexcept -> std::uint32_t;

    /// @brief The shape table itself (gfx.physics.gpu_common), for the other passes that read it.
    [[nodiscard]] auto shapes() const noexcept -> const gpu_common::GpuShapeTable&;

    /// @brief Shapes in the table (a compound's children count).
    [[nodiscard]] auto shape_count() const noexcept -> std::uint32_t;

    /// @brief Times its passes through @p timer (nullptr: not timed): a GPU scope per pass while a profiler records the
    ///        GPU category with the timer added. Its primitives are timed by their own (GpuPrimitives::set_timer()).
    void set_timer(profiler::GpuTimer* timer) noexcept;

    /// @brief Records the upload of the shape table (after shapes were added; before recording the commands that read
    ///        it, never between recording and submitting them, as GpuPrimitives::reserve()).
    void upload_shapes(ComputeRecorder& recorder);

    /// @brief Makes room for up to @p maximum_pairs candidate pairs per collide() and @p maximum_manifolds manifold slots
    ///        (collide()'s capacity, the cache's manifolds), and the primitives for them.
    /// @throws InvalidUsageError if either is above GPU_XPBD_MAXIMUM_ELEMENTS.
    void reserve(std::uint32_t maximum_pairs,
                 std::uint32_t maximum_manifolds);

    /// @brief The most candidate pairs reserved.
    [[nodiscard]] auto reserved_pairs() const noexcept -> std::uint32_t;

    /// @brief The most manifold slots reserved.
    [[nodiscard]] auto reserved_manifolds() const noexcept -> std::uint32_t;

    /// @brief Records the box around each of @p count instances of @p instances (GpuInstance; boxes of two vectors into
    ///        @p boxes, as GpuBvh::build() reads them), as Shape::bounds(pose) gives it, grown by @p expansion.
    /// @throws InvalidUsageError if shapes were added since the last upload_shapes(), or @p expansion is negative or not
    ///         finite.
    void bounds(ComputeRecorder& recorder,
                GpuSpan instances,
                GpuSpan boxes,
                const GpuCount& count,
                float expansion = 0.0F);

    /// @brief Records the manifolds of each of @p count pairs of @p pairs (GpuPair: instance indices into @p instances):
    ///        the ones physics::collide() makes with @p settings, into @p output (each pair's range of slots). With
    ///        @p motions (a vector per instance: its displacement over the step, then the rest of its reach), a pair is
    ///        searched within its own motion: the side whose triangles or children are searched for is swept by the pair's
    ///        relative displacement (the first instance's less the second's) and grown by the speculative distance and both
    ///        reaches' rests, and its points are kept within the speculative distance, the displacement's length and both
    ///        rests; without, every pair within the speculative distance alone. With @p motions and @p hits_checked
    ///        (GpuOptimization::HIT_CHECKED_CONTACTS), a sub-pair whose points are all beyond the speculative distance keeps
    ///        them only when conservative advancement along the pieces' displacement (their turns and fall bounded by the
    ///        rests) brings them within it before the step ends, in GPU_XPBD_ADVANCEMENT_STEPS steps at most (then kept);
    ///        the points are the start's. Two triangles are kept as without.
    /// @throws InvalidUsageError if shapes were added since the last upload_shapes(), the count's maximum is above
    ///         reserved_pairs(), the capacity above reserved_manifolds(), or @p settings are invalid (as collide() checks
    ///         them).
    void collide(ComputeRecorder& recorder,
                 GpuSpan instances,
                 GpuSpan pairs,
                 const GpuCount& count,
                 const GpuManifoldSpans& output,
                 const CollisionSettings& settings = {},
                 GpuSpan motions = {},
                 bool hits_checked = false);

    /// @brief Records collide()'s mid phase alone: each of @p count pairs' sub-pairs (compound children, the triangles of
    ///        meshes and height fields under the partner's box grown by @p expansion), their total into the word
    ///        @p total, the first @p capacity of them written — what piece_spans() names until the next collide() or
    ///        pieces() (the queries' pieces).
    /// @throws InvalidUsageError as collide() does (the capacity: at most reserved_manifolds()).
    void pieces(ComputeRecorder& recorder,
                GpuSpan instances,
                GpuSpan pairs,
                const GpuCount& count,
                GpuSpan total,
                std::uint32_t capacity,
                float expansion);

    /// @brief Where the last pieces() wrote.
    [[nodiscard]] auto piece_spans() const noexcept -> GpuPieceSpans;

    /// @brief Records the copy, over the table's record @p index (a shape added before), of the record of @p shape — a
    ///        sphere, capsule, cylinder, cone or box, whose records need nothing else of the table — through @p staging
    ///        (its mapped bytes @p mapped, record_bytes() at @p offset written here).
    /// @return Whether @p shape is such a shape (nothing recorded otherwise).
    /// @throws InvalidUsageError if the table was not uploaded.
    auto write_primitive(ComputeRecorder& recorder,
                         std::uint32_t index,
                         const Shape& shape,
                         const Buffer& staging,
                         std::span<std::byte> mapped,
                         std::uint64_t offset) -> bool;

    /// @brief Bytes of a shape's record.
    [[nodiscard]] static auto record_bytes() noexcept -> std::uint32_t;

    /// @brief The table's bindless index (what the passes' `tables` push constant names; valid once uploaded).
    [[nodiscard]] auto table_index() const noexcept -> std::uint32_t;

    /// @brief Whether the table holds every shape added (uploaded since).
    [[nodiscard]] auto uploaded() const noexcept -> bool;

    /// @brief Records the contact cache: for each point of the @p count manifold slots of @p current, its predecessor
    ///        among the @p previous_count slots of @p previous — the point with the same feature among the previous
    ///        manifolds of the same pair, the first of them — as that manifold's slot × 4 + its point, or 0xFFFFFFFF; four
    ///        words per current slot into @p predecessors (empty slots have none). With @p options.listed, only the
    ///        previous slots that list names (@p previous_count then counts the list's entries); with
    ///        @p options.instance_count, the sorts take the bits of that count only (the same predecessors).
    /// @throws InvalidUsageError if the previous count's maximum is above reserved_manifolds().
    void match(ComputeRecorder& recorder,
               GpuSpan previous,
               const GpuCount& previous_count,
               GpuSpan current,
               const GpuCount& count,
               GpuSpan predecessors,
               const GpuMatchOptions& options = {});

    /// @brief What only the implementation touches (pipelines, tables, scratch).
    struct State;

private:
    std::unique_ptr<State> m_state{};
};

} // namespace gfx::physics::gpu_xpbd
