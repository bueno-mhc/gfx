// GpuNarrowPhase: its shape table (GpuShapeTable of gfx.physics.gpu_common), collide()'s passes (mid phase counted and written,
// sub-pairs, merge) and the cache's sorts recorded with their push constants (the shaders' Push blocks); a GPU scope per pass
// (PROFILE_GPU_SCOPE through set_timer()'s timer).
module;

#include <gfx/profiler.hpp>

module gfx.physics.gpu_xpbd;

import gfx.profiler;

import std;
import gfx.core.math;
import gfx.enums;
import gfx.errors;
import gfx.handles;
import gfx.interface;
import gfx.physics.enums;
import gfx.physics.errors;
import gfx.physics.gpu_common;
import gfx.physics.narrow_phase;
import gfx.physics.primitives;
import gfx.physics.shapes;
import gfx.physics.gpu_xpbd.shaders;
import :settings;
import :resources;
import :primitives;
import :narrow_phase;

namespace gfx::physics::gpu_xpbd
{

namespace
{

static_assert(MAXIMUM_MANIFOLD_POINTS == 4, "GpuManifold holds four points: narrow_phase.glsl's MANIFOLD_POINTS");
static_assert(sizeof(GpuInstance) == 32 && sizeof(GpuContactPoint) == 32 && sizeof(GpuManifold) == 176, "narrow_phase.glsl: MANIFOLD_VECTORS 11");

/// A sub-pair (narrow_phase.glsl's SUB_PAIR_VECTORS).
constexpr std::uint64_t SUB_PAIR_BYTES = 7 * sizeof(GpuVector);

// The push constants of the passes (the shaders' Push blocks, word by word).
struct PairsPush
{
    std::uint32_t tables = 0;
    std::uint32_t instances_buffer = 0;
    std::uint32_t instances_first = 0;
    std::uint32_t pairs_buffer = 0;
    std::uint32_t pairs_first = 0;
    std::uint32_t maximum = 0;
    std::uint32_t count_buffer = INVALID_BINDLESS_INDEX;
    std::uint32_t count_word = 0;
    std::uint32_t counts_buffer = 0;
    std::uint32_t offsets_buffer = 0;
    std::uint32_t sub_pairs_buffer = 0;
    std::uint32_t capacity = 0;
    std::uint32_t writing = 0;
    float speculative_distance = 0.0F;
    std::uint32_t motions_buffer = INVALID_BINDLESS_INDEX;
    std::uint32_t motions_first = 0;
};

struct CollidePush
{
    std::uint32_t tables = 0;
    std::uint32_t sub_pairs_buffer = 0;
    std::uint32_t manifolds_buffer = 0;
    std::uint32_t manifolds_first = 0;
    std::uint32_t maximum = 0;
    std::uint32_t count_buffer = INVALID_BINDLESS_INDEX;
    std::uint32_t count_word = 0;
    float speculative_distance = 0.0F;
    std::uint32_t motions_buffer = INVALID_BINDLESS_INDEX;
    std::uint32_t motions_first = 0;
    std::uint32_t hits_checked = 0;
};

struct MergePush
{
    std::uint32_t manifolds_buffer = 0;
    std::uint32_t manifolds_first = 0;
    std::uint32_t counts_buffer = 0;
    std::uint32_t offsets_buffer = 0;
    std::uint32_t ranges_buffer = 0;
    std::uint32_t ranges_first = 0;
    std::uint32_t maximum = 0;
    std::uint32_t count_buffer = INVALID_BINDLESS_INDEX;
    std::uint32_t count_word = 0;
    std::uint32_t capacity = 0;
    float merge_cosine = 0.0F;
    std::uint32_t maximum_manifolds = 0;
};

struct BoundsPush
{
    std::uint32_t tables = 0;
    std::uint32_t instances_buffer = 0;
    std::uint32_t instances_first = 0;
    std::uint32_t boxes_buffer = 0;
    std::uint32_t boxes_first = 0;
    std::uint32_t maximum = 0;
    std::uint32_t count_buffer = INVALID_BINDLESS_INDEX;
    std::uint32_t count_word = 0;
    float expansion = 0.0F;
};

struct KeysPush
{
    std::uint32_t manifolds_buffer = 0;
    std::uint32_t manifolds_first = 0;
    std::uint32_t keys_buffer = 0;
    std::uint32_t values_buffer = 0;
    std::uint32_t order_buffer = 0;
    std::uint32_t maximum = 0;
    std::uint32_t count_buffer = INVALID_BINDLESS_INDEX;
    std::uint32_t count_word = 0;
    std::uint32_t gather = 0;
    std::uint32_t listed_buffer = INVALID_BINDLESS_INDEX;
    std::uint32_t listed_first = 0;
    std::uint32_t empty_key = 0xFFFFFFFFU;
};

struct MatchPush
{
    std::uint32_t previous_buffer = 0;
    std::uint32_t previous_first = 0;
    std::uint32_t sorted_firsts_buffer = 0;
    std::uint32_t order_buffer = 0;
    std::uint32_t previous_maximum = 0;
    std::uint32_t previous_count_buffer = INVALID_BINDLESS_INDEX;
    std::uint32_t previous_count_word = 0;
    std::uint32_t current_buffer = 0;
    std::uint32_t current_first = 0;
    std::uint32_t predecessors_buffer = 0;
    std::uint32_t predecessors_first = 0;
    std::uint32_t maximum = 0;
    std::uint32_t count_buffer = INVALID_BINDLESS_INDEX;
    std::uint32_t count_word = 0;
};
static_assert(sizeof(PairsPush) == 16 * sizeof(std::uint32_t) && sizeof(CollidePush) == 11 * sizeof(std::uint32_t) &&
              sizeof(MergePush) == 12 * sizeof(std::uint32_t));

/// Throws the InvalidUsageError of @p operation.
[[noreturn]] void
refuse(std::string_view operation,
       std::string problem,
       std::string_view suggestion)
{
    throw InvalidUsageError({.backend = PhysicsBackendKind::GPU_XPBD,
                             .operation = std::format("GpuNarrowPhase::{}", operation),
                             .problem = std::move(problem),
                             .suggestion = std::string{suggestion}});
}

/// How deep @p shape's compounds go (0: not a compound).
[[nodiscard]] auto
compound_depth(const Shape& shape) -> std::uint32_t
{
    const auto* compound = shape.get_if<CompoundShape>();
    if (compound == nullptr)
    {
        return 0;
    }
    std::uint32_t deepest = 0;
    for (const CompoundChild& child : compound->children())
    {
        deepest = std::max(deepest, compound_depth(*child.shape));
    }
    return deepest + 1;
}

} // namespace

auto
to_contact_manifold(const GpuManifold& manifold) noexcept -> ContactManifold
{
    ContactManifold result{.normal = {.x = manifold.normal[0], .y = manifold.normal[1], .z = manifold.normal[2]},
                           .point_count = std::min(manifold.point_count, MAXIMUM_MANIFOLD_POINTS),
                           .sub_shape_first = manifold.sub_shape_first,
                           .sub_shape_second = manifold.sub_shape_second,
                           .algorithm = static_cast<ContactAlgorithm>(manifold.algorithm)};
    for (std::uint32_t point = 0; point < result.point_count; ++point)
    {
        const GpuContactPoint& source = manifold.points[point];
        result.points[point] = {.position = {.x = source.position[0], .y = source.position[1], .z = source.position[2]},
                                .separation = source.separation,
                                .feature = source.feature};
    }
    return result;
}

// ===================================================================================================== State

struct GpuNarrowPhase::State
{
    State(Device& target,
          GpuPrimitives& shared_primitives)
        : device{target}
        , primitives{shared_primitives}
        , pairs{make_pipeline(target, shaders::narrow_phase_pairs_comp, modules)}
        , collide{make_pipeline(target, shaders::narrow_phase_collide_comp, modules)}
        , merge{make_pipeline(target, shaders::narrow_phase_merge_comp, modules)}
        , bounds{make_pipeline(target, shaders::shape_bounds_comp, modules)}
        , keys{make_pipeline(target, shaders::contact_keys_comp, modules)}
        , match{make_pipeline(target, shaders::contact_match_comp, modules)}
        , shapes{target, "GPU narrow phase"}
    {
    }

    /// A device-local storage buffer of @p bytes (at least a vector).
    [[nodiscard]] auto buffer(std::uint64_t bytes,
                              std::string_view name) const -> std::unique_ptr<Buffer>
    {
        return device.create_buffer({.size = std::max<std::uint64_t>(bytes, 16),
                                     .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_DESTINATION | BufferUsage::TRANSFER_SOURCE,
                                     .debug_name = std::format("GPU narrow phase: {}", name)});
    }

    [[nodiscard]] auto table() const noexcept -> std::uint32_t
    {
        return shapes.index();
    }

    /// Throws when shapes were added since the last upload.
    void require_uploaded(std::string_view operation) const
    {
        if (!shapes.uploaded())
        {
            refuse(operation, "shapes were added since the last upload_shapes()", "record GpuNarrowPhase::upload_shapes() before the passes that read them");
        }
    }

    Device& device;
    GpuPrimitives& primitives;
    std::vector<std::unique_ptr<ShaderModule>> modules{};
    std::shared_ptr<ComputePipeline> pairs{};
    std::shared_ptr<ComputePipeline> collide{};
    std::shared_ptr<ComputePipeline> merge{};
    std::shared_ptr<ComputePipeline> bounds{};
    std::shared_ptr<ComputePipeline> keys{};
    std::shared_ptr<ComputePipeline> match{};

    GpuShapeTable shapes;

    // Scratch: per pair (counts, offsets), per manifold slot (sub-pairs, the cache's sort).
    std::uint32_t maximum_pairs = 0;
    std::uint32_t maximum_manifolds = 0;
    std::unique_ptr<Buffer> pair_counts{};
    std::unique_ptr<Buffer> pair_offsets{};
    std::unique_ptr<Buffer> sub_pairs{};
    std::unique_ptr<Buffer> cache_keys{};
    std::unique_ptr<Buffer> cache_values{};
    std::unique_ptr<Buffer> cache_sorted_keys{};
    std::unique_ptr<Buffer> cache_order{};

    PassTimer passes{}; ///< What its passes are timed through.
};

// ===================================================================================================== GpuNarrowPhase

GpuNarrowPhase::GpuNarrowPhase(Device& device,
                               GpuPrimitives& primitives)
    : m_state{std::make_unique<State>(device, primitives)}
{
    reserve(GPU_XPBD_WORKGROUP_SIZE, GPU_XPBD_WORKGROUP_SIZE);
}

GpuNarrowPhase::~GpuNarrowPhase() = default;

auto
GpuNarrowPhase::add_shape(const Shape& shape) -> std::uint32_t
{
    check_shape(shape);
    return m_state->shapes.add(shape);
}

void
GpuNarrowPhase::check_shape(const Shape& shape)
{
    if (const std::uint32_t depth = compound_depth(shape); depth > GPU_XPBD_COMPOUND_DEPTH)
    {
        throw_unsupported(PhysicsBackendKind::GPU_XPBD, "GpuNarrowPhase::add_shape", PhysicsCapability::WORLD_OBJECTS,
                          std::format("the GPU narrow phase descends compounds {} deep at most (GPU_XPBD_COMPOUND_DEPTH); this one is {} deep",
                                      GPU_XPBD_COMPOUND_DEPTH, depth),
                          "flatten the compound (children holding the shapes of its inner compounds at their composed poses), or use another backend");
    }
}

auto
GpuNarrowPhase::child_shape(std::uint32_t compound,
                            std::uint32_t child) const noexcept -> std::uint32_t
{
    return m_state->shapes.child(compound, child);
}

auto
GpuNarrowPhase::shapes() const noexcept -> const GpuShapeTable&
{
    return m_state->shapes;
}

auto
GpuNarrowPhase::shape_count() const noexcept -> std::uint32_t
{
    return m_state->shapes.count();
}

void
GpuNarrowPhase::set_timer(profiler::GpuTimer* timer) noexcept
{
    m_state->passes.set(timer);
}

void
GpuNarrowPhase::upload_shapes(ComputeRecorder& recorder)
{
    m_state->shapes.upload(recorder, m_state->passes);
}

void
GpuNarrowPhase::reserve(std::uint32_t maximum_pairs,
                        std::uint32_t maximum_manifolds)
{
    State& state = *m_state;
    for (const std::uint32_t maximum : {maximum_pairs, maximum_manifolds})
    {
        if (maximum > GPU_XPBD_MAXIMUM_ELEMENTS)
        {
            refuse("reserve", std::format("{} is above GPU_XPBD_MAXIMUM_ELEMENTS ({})", maximum, GPU_XPBD_MAXIMUM_ELEMENTS),
                   "split the pairs between several narrow phases");
        }
    }
    state.primitives.reserve(std::max(maximum_pairs, maximum_manifolds));
    constexpr std::uint64_t WORD = sizeof(std::uint32_t);
    if (maximum_pairs > state.maximum_pairs)
    {
        state.pair_counts = state.buffer(maximum_pairs * WORD, "pair counts");
        state.pair_offsets = state.buffer(maximum_pairs * WORD, "pair offsets");
        state.maximum_pairs = maximum_pairs;
    }
    if (maximum_manifolds > state.maximum_manifolds)
    {
        state.sub_pairs = state.buffer(maximum_manifolds * SUB_PAIR_BYTES, "sub-pairs");
        state.cache_keys = state.buffer(maximum_manifolds * WORD, "cache keys");
        state.cache_values = state.buffer(maximum_manifolds * WORD, "cache values");
        state.cache_sorted_keys = state.buffer(maximum_manifolds * WORD, "cache sorted keys");
        state.cache_order = state.buffer(maximum_manifolds * WORD, "cache order");
        state.maximum_manifolds = maximum_manifolds;
    }
}

auto
GpuNarrowPhase::reserved_pairs() const noexcept -> std::uint32_t
{
    return m_state->maximum_pairs;
}

auto
GpuNarrowPhase::reserved_manifolds() const noexcept -> std::uint32_t
{
    return m_state->maximum_manifolds;
}

void
GpuNarrowPhase::bounds(ComputeRecorder& recorder,
                       GpuSpan instances,
                       GpuSpan boxes,
                       const GpuCount& count,
                       float expansion)
{
    const State& state = *m_state;
    state.require_uploaded("bounds");
    if (!std::isfinite(expansion) || expansion < 0.0F)
    {
        refuse("bounds", std::format("the expansion is {}", expansion), "grow the boxes by a finite distance of at least 0");
    }
    PROFILE_GPU_SCOPE("shape_bounds", recorder, state.passes);
    record_pass(recorder, *state.bounds,
                BoundsPush{.tables = state.table(),
                           .instances_buffer = instances.buffer,
                           .instances_first = instances.first,
                           .boxes_buffer = boxes.buffer,
                           .boxes_first = boxes.first,
                           .maximum = count.maximum,
                           .count_buffer = count.word.buffer,
                           .count_word = count.word.first,
                           .expansion = expansion},
                workgroups(std::max(count.maximum, 1U)));
}

void
GpuNarrowPhase::collide(ComputeRecorder& recorder,
                        GpuSpan instances,
                        GpuSpan pairs,
                        const GpuCount& count,
                        const GpuManifoldSpans& output,
                        const CollisionSettings& settings,
                        GpuSpan motions,
                        bool hits_checked)
{
    // Valid input, as collide() checks it; room for it.
    const State& state = *m_state;
    state.require_uploaded("collide");
    if (!std::isfinite(settings.speculative_distance) || !(settings.speculative_distance >= 0.0F) || settings.maximum_manifolds == 0 ||
        !(settings.merge_cosine >= -1.0F && settings.merge_cosine <= 1.0F))
    {
        refuse("collide",
               std::format("invalid settings: speculative distance {}, merge cosine {}, maximum manifolds {}", settings.speculative_distance,
                           settings.merge_cosine, settings.maximum_manifolds),
               "give a finite speculative distance of at least 0, a cosine in [-1, 1] and at least one manifold");
    }
    if (count.maximum > state.maximum_pairs || output.capacity > state.maximum_manifolds)
    {
        refuse("collide",
               std::format("{} pairs into {} slots, above the {} pairs and {} slots reserved", count.maximum, output.capacity, state.maximum_pairs,
                           state.maximum_manifolds),
               "call GpuNarrowPhase::reserve() with the largest counts before recording");
    }

    // The mid phase counted, the counts scanned into offsets (their sum: the slots needed), the mid phase written.
    PROFILE_GPU_SCOPE("narrow phase", recorder, state.passes);
    const std::uint32_t pair_workgroups = workgroups(std::max(count.maximum, 1U));
    PairsPush mid_phase{.tables = state.table(),
                        .instances_buffer = instances.buffer,
                        .instances_first = instances.first,
                        .pairs_buffer = pairs.buffer,
                        .pairs_first = pairs.first,
                        .maximum = count.maximum,
                        .count_buffer = count.word.buffer,
                        .count_word = count.word.first,
                        .counts_buffer = state.pair_counts->bindless_index().value(),
                        .offsets_buffer = state.pair_offsets->bindless_index().value(),
                        .sub_pairs_buffer = state.sub_pairs->bindless_index().value(),
                        .capacity = output.capacity,
                        .writing = 0,
                        .speculative_distance = settings.speculative_distance,
                        .motions_buffer = motions.buffer,
                        .motions_first = motions.first};
    {
        PROFILE_GPU_SCOPE("narrow_phase_pairs (count)", recorder, state.passes);
        record_pass(recorder, *state.pairs, mid_phase, pair_workgroups);
    }
    state.primitives.exclusive_scan(recorder, span_of(*state.pair_counts), span_of(*state.pair_offsets), count, output.total);
    mid_phase.writing = 1;
    {
        PROFILE_GPU_SCOPE("narrow_phase_pairs (write)", recorder, state.passes);
        record_pass(recorder, *state.pairs, mid_phase, pair_workgroups);
    }

    // Each sub-pair's manifold at its slot, then each pair's merged.
    {
        PROFILE_GPU_SCOPE("narrow_phase_collide", recorder, state.passes);
        record_pass(recorder, *state.collide,
                CollidePush{.tables = state.table(),
                            .sub_pairs_buffer = state.sub_pairs->bindless_index().value(),
                            .manifolds_buffer = output.manifolds.buffer,
                            .manifolds_first = output.manifolds.first,
                            .maximum = output.capacity,
                            .count_buffer = output.total.buffer,
                            .count_word = output.total.first,
                            .speculative_distance = settings.speculative_distance,
                            .motions_buffer = motions.buffer,
                            .motions_first = motions.first,
                            .hits_checked = hits_checked && motions.buffer != INVALID_BINDLESS_INDEX ? 1U : 0U},
                workgroups(std::max(output.capacity, 1U)));
    }
    PROFILE_GPU_SCOPE("narrow_phase_merge", recorder, state.passes);
    record_pass(recorder, *state.merge,
                MergePush{.manifolds_buffer = output.manifolds.buffer,
                          .manifolds_first = output.manifolds.first,
                          .counts_buffer = state.pair_counts->bindless_index().value(),
                          .offsets_buffer = state.pair_offsets->bindless_index().value(),
                          .ranges_buffer = output.ranges.buffer,
                          .ranges_first = output.ranges.first,
                          .maximum = count.maximum,
                          .count_buffer = count.word.buffer,
                          .count_word = count.word.first,
                          .capacity = output.capacity,
                          .merge_cosine = settings.merge_cosine,
                          .maximum_manifolds = settings.maximum_manifolds},
                pair_workgroups);
}

void
GpuNarrowPhase::pieces(ComputeRecorder& recorder,
                       GpuSpan instances,
                       GpuSpan pairs,
                       const GpuCount& count,
                       GpuSpan total,
                       std::uint32_t capacity,
                       float expansion)
{
    // Valid input, as collide() checks it; the mid phase counted, scanned, written.
    const State& state = *m_state;
    state.require_uploaded("pieces");
    if (!std::isfinite(expansion) || !(expansion >= 0.0F))
    {
        refuse("pieces", std::format("invalid expansion {}", expansion), "give a finite expansion of at least 0");
    }
    if (count.maximum > state.maximum_pairs || capacity > state.maximum_manifolds)
    {
        refuse("pieces",
               std::format("{} pairs into {} pieces, above the {} pairs and {} slots reserved", count.maximum, capacity, state.maximum_pairs,
                           state.maximum_manifolds),
               "call GpuNarrowPhase::reserve() with the largest counts before recording");
    }
    const std::uint32_t pair_workgroups = workgroups(std::max(count.maximum, 1U));
    PairsPush mid_phase{.tables = state.table(),
                        .instances_buffer = instances.buffer,
                        .instances_first = instances.first,
                        .pairs_buffer = pairs.buffer,
                        .pairs_first = pairs.first,
                        .maximum = count.maximum,
                        .count_buffer = count.word.buffer,
                        .count_word = count.word.first,
                        .counts_buffer = state.pair_counts->bindless_index().value(),
                        .offsets_buffer = state.pair_offsets->bindless_index().value(),
                        .sub_pairs_buffer = state.sub_pairs->bindless_index().value(),
                        .capacity = capacity,
                        .writing = 0,
                        .speculative_distance = expansion};
    record_pass(recorder, *state.pairs, mid_phase, pair_workgroups);
    state.primitives.exclusive_scan(recorder, span_of(*state.pair_counts), span_of(*state.pair_offsets), count, total);
    mid_phase.writing = 1;
    record_pass(recorder, *state.pairs, mid_phase, pair_workgroups);
}

auto
GpuNarrowPhase::piece_spans() const noexcept -> GpuPieceSpans
{
    const State& state = *m_state;
    return {.sub_pairs = span_of(*state.sub_pairs), .counts = span_of(*state.pair_counts), .offsets = span_of(*state.pair_offsets)};
}

auto
GpuNarrowPhase::write_primitive(ComputeRecorder& recorder,
                                std::uint32_t index,
                                const Shape& shape,
                                const Buffer& staging,
                                std::span<std::byte> mapped,
                                std::uint64_t offset) -> bool
{
    m_state->require_uploaded("write_primitive");
    return m_state->shapes.write_primitive(recorder, index, shape, staging, mapped, offset);
}

auto
GpuNarrowPhase::record_bytes() noexcept -> std::uint32_t
{
    return GpuShapeTable::record_bytes();
}

auto
GpuNarrowPhase::table_index() const noexcept -> std::uint32_t
{
    return m_state->table();
}

auto
GpuNarrowPhase::uploaded() const noexcept -> bool
{
    return m_state->shapes.uploaded();
}

void
GpuNarrowPhase::match(ComputeRecorder& recorder,
                      GpuSpan previous,
                      const GpuCount& previous_count,
                      GpuSpan current,
                      const GpuCount& count,
                      GpuSpan predecessors,
                      const GpuMatchOptions& options)
{
    // The previous manifolds (or the listed ones) sorted by pair: by second instance, then (stable) by first instance
    // gathered in that order; keys of the instance count's bits when it is known (empty manifolds sort at it, after every
    // pair, as at 0xFFFFFFFF: the same order).
    const State& state = *m_state;
    if (previous_count.maximum > state.maximum_manifolds)
    {
        refuse("match", std::format("the previous count's maximum is {}, above the {} reserved", previous_count.maximum, state.maximum_manifolds),
               "call GpuNarrowPhase::reserve() with the largest counts before recording");
    }
    const std::uint32_t keys = state.cache_keys->bindless_index().value();
    const std::uint32_t values = state.cache_values->bindless_index().value();
    const std::uint32_t sorted_keys = state.cache_sorted_keys->bindless_index().value();
    const std::uint32_t order = state.cache_order->bindless_index().value();
    const std::uint32_t previous_workgroups = workgroups(std::max(previous_count.maximum, 1U));
    KeysPush key_push{.manifolds_buffer = previous.buffer,
                      .manifolds_first = previous.first,
                      .keys_buffer = keys,
                      .values_buffer = values,
                      .order_buffer = order,
                      .maximum = previous_count.maximum,
                      .count_buffer = previous_count.word.buffer,
                      .count_word = previous_count.word.first,
                      .gather = 0,
                      .listed_buffer = options.listed.buffer,
                      .listed_first = options.listed.first,
                      .empty_key = options.instance_count > 0 ? options.instance_count : 0xFFFFFFFFU};
    const std::uint32_t key_bits =
        options.instance_count > 0 ? std::max(static_cast<std::uint32_t>(std::bit_width(options.instance_count)), 1U) : 32U;
    PROFILE_GPU_SCOPE("contact cache", recorder, state.passes);
    {
        PROFILE_GPU_SCOPE("contact_keys", recorder, state.passes);
        record_pass(recorder, *state.keys, key_push, previous_workgroups);
    }
    state.primitives.sort(recorder, {.buffer = keys}, {.buffer = values}, {.buffer = sorted_keys}, {.buffer = order}, previous_count, key_bits);
    key_push.gather = 1;
    {
        PROFILE_GPU_SCOPE("contact_keys", recorder, state.passes);
        record_pass(recorder, *state.keys, key_push, previous_workgroups);
    }
    state.primitives.sort(recorder, {.buffer = keys}, {.buffer = order}, {.buffer = sorted_keys}, {.buffer = values}, previous_count, key_bits);

    // Each current point's predecessor.
    PROFILE_GPU_SCOPE("contact_match", recorder, state.passes);
    record_pass(recorder, *state.match,
                MatchPush{.previous_buffer = previous.buffer,
                          .previous_first = previous.first,
                          .sorted_firsts_buffer = sorted_keys,
                          .order_buffer = values,
                          .previous_maximum = previous_count.maximum,
                          .previous_count_buffer = previous_count.word.buffer,
                          .previous_count_word = previous_count.word.first,
                          .current_buffer = current.buffer,
                          .current_first = current.first,
                          .predecessors_buffer = predecessors.buffer,
                          .predecessors_first = predecessors.first,
                          .maximum = count.maximum,
                          .count_buffer = count.word.buffer,
                          .count_word = count.word.first},
                workgroups(std::max(count.maximum, 1U)));
}

} // namespace gfx::physics::gpu_xpbd
