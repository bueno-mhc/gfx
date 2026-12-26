/// @file
/// @brief The software tracer's hierarchies: a binned surface-area build and the CPU traversal (render-design.md R10b).
module;

module gfx.renderer;

import std;

namespace gfx::renderer
{

namespace
{

using Float3 = std::array<float, 3>;

constexpr float INFINITY_VALUE = std::numeric_limits<float>::infinity();

/// A box growing over what it is given.
struct Box
{
    Float3 minimum{INFINITY_VALUE, INFINITY_VALUE, INFINITY_VALUE};
    Float3 maximum{-INFINITY_VALUE, -INFINITY_VALUE, -INFINITY_VALUE};

    void grow(const Float3& point)
    {
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            minimum[axis] = std::min(minimum[axis], point[axis]);
            maximum[axis] = std::max(maximum[axis], point[axis]);
        }
    }

    void grow(const BvhPrimitive& primitive)
    {
        grow(primitive.minimum);
        grow(primitive.maximum);
    }

    void grow(const Box& other)
    {
        grow(other.minimum);
        grow(other.maximum);
    }

    [[nodiscard]] auto empty() const -> bool
    {
        return minimum[0] > maximum[0];
    }

    /// Half the surface area (the heuristic compares areas only).
    [[nodiscard]] auto area() const -> float
    {
        if (empty())
        {
            return 0.0F;
        }
        const float x = maximum[0] - minimum[0];
        const float y = maximum[1] - minimum[1];
        const float z = maximum[2] - minimum[2];
        return x * y + y * z + z * x;
    }
};

auto subtract(const Float3& a,
              const Float3& b) -> Float3
{
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}

auto cross(const Float3& a,
           const Float3& b) -> Float3
{
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

auto dot(const Float3& a,
         const Float3& b) -> float
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

} // namespace

void
build_bvh(std::span<const BvhPrimitive> primitives,
          std::uint32_t leaf_size,
          Bvh& bvh,
          BvhScratch& scratch)
{
    // Every primitive in order under one root; each node on the stack holds its range (first, count) until split.
    const auto count = static_cast<std::uint32_t>(primitives.size());
    bvh.nodes.clear();
    bvh.nodes.reserve(count == 0 ? 1 : 2 * std::size_t{count} - 1);
    bvh.order.resize(count);
    std::iota(bvh.order.begin(), bvh.order.end(), 0U);
    scratch.centers.resize(count);
    for (std::uint32_t index = 0; index < count; ++index)
    {
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            scratch.centers[index][axis] = 0.5F * (primitives[index].minimum[axis] + primitives[index].maximum[axis]);
        }
    }
    const auto make_node = [&](std::uint32_t first, std::uint32_t size) -> std::uint32_t
    {
        Box box{};
        for (std::uint32_t at = first; at < first + size; ++at)
        {
            box.grow(primitives[bvh.order[at]]);
        }
        if (box.empty())
        {
            box.minimum = {};
            box.maximum = {};
        }
        bvh.nodes.push_back({.minimum = box.minimum, .first = first, .maximum = box.maximum, .count = size});
        return static_cast<std::uint32_t>(bvh.nodes.size() - 1);
    };
    make_node(0, count);
    if (count == 0)
    {
        return;
    }
    // The stack holds (node, depth): nodes at RENDERER_BVH_MAXIMUM_DEPTH stay leaves, so a traversal's stack of
    // RENDERER_BVH_STACK entries never overflows.
    scratch.stack.clear();
    scratch.stack.push_back(0);
    scratch.stack.push_back(0);
    while (!scratch.stack.empty())
    {
        const std::uint32_t level = scratch.stack.back();
        scratch.stack.pop_back();
        const std::uint32_t node = scratch.stack.back();
        scratch.stack.pop_back();
        const std::uint32_t first = bvh.nodes[node].first;
        const std::uint32_t size = bvh.nodes[node].count;
        if (size <= leaf_size || level >= RENDERER_BVH_MAXIMUM_DEPTH)
        {
            continue;
        }

        // The centers' box, the axis and bin of the cheapest split by the surface area heuristic.
        Box centers{};
        for (std::uint32_t at = first; at < first + size; ++at)
        {
            centers.grow(scratch.centers[bvh.order[at]]);
        }
        float best_cost = INFINITY_VALUE;
        std::size_t best_axis = 3;
        std::uint32_t best_split = 0;
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            const float extent = centers.maximum[axis] - centers.minimum[axis];
            if (!(extent > 0.0F))
            {
                continue;
            }
            std::array<Box, RENDERER_BVH_BINS> boxes{};
            std::array<std::uint32_t, RENDERER_BVH_BINS> counts{};
            const float scale = static_cast<float>(RENDERER_BVH_BINS) / extent;
            for (std::uint32_t at = first; at < first + size; ++at)
            {
                const std::uint32_t primitive = bvh.order[at];
                const auto bin = std::min(static_cast<std::uint32_t>((scratch.centers[primitive][axis] - centers.minimum[axis]) * scale), RENDERER_BVH_BINS - 1);
                boxes[bin].grow(primitives[primitive]);
                ++counts[bin];
            }
            std::array<float, RENDERER_BVH_BINS> right_areas{};
            std::array<std::uint32_t, RENDERER_BVH_BINS> right_counts{};
            Box right{};
            std::uint32_t right_count = 0;
            for (std::uint32_t bin = RENDERER_BVH_BINS - 1; bin > 0; --bin)
            {
                right.grow(boxes[bin]);
                right_count += counts[bin];
                right_areas[bin] = right.area();
                right_counts[bin] = right_count;
            }
            Box left{};
            std::uint32_t left_count = 0;
            for (std::uint32_t split = 1; split < RENDERER_BVH_BINS; ++split)
            {
                left.grow(boxes[split - 1]);
                left_count += counts[split - 1];
                if (left_count == 0 || right_counts[split] == 0)
                {
                    continue;
                }
                const float cost = static_cast<float>(left_count) * left.area() + static_cast<float>(right_counts[split]) * right_areas[split];
                if (cost < best_cost)
                {
                    best_cost = cost;
                    best_axis = axis;
                    best_split = split;
                }
            }
        }

        // Partition by the chosen bin, or in half when the centers coincide.
        std::uint32_t middle = first + size / 2;
        if (best_axis < 3)
        {
            const float extent = centers.maximum[best_axis] - centers.minimum[best_axis];
            const float scale = static_cast<float>(RENDERER_BVH_BINS) / extent;
            const auto begin = bvh.order.begin() + first;
            const auto split = std::partition(begin, begin + size,
                                                     [&](std::uint32_t primitive)
                                                     {
                                                         const auto bin = std::min(
                                                             static_cast<std::uint32_t>((scratch.centers[primitive][best_axis] - centers.minimum[best_axis]) * scale),
                                                             RENDERER_BVH_BINS - 1);
                                                         return bin < best_split;
                                                     });
            middle = static_cast<std::uint32_t>(split - bvh.order.begin());
        }
        const std::uint32_t left = make_node(first, middle - first);
        make_node(middle, first + size - middle);
        bvh.nodes[node].first = left;
        bvh.nodes[node].count = 0;
        scratch.stack.push_back(left + 1);
        scratch.stack.push_back(level + 1);
        scratch.stack.push_back(left);
        scratch.stack.push_back(level + 1);
    }
}

void
triangle_primitives(std::span<const std::array<float, 3>> positions,
                    std::span<const std::uint32_t> indices,
                    std::vector<BvhPrimitive>& primitives)
{
    primitives.resize(indices.size() / 3);
    for (std::size_t triangle = 0; triangle < primitives.size(); ++triangle)
    {
        Box box{};
        for (std::size_t corner = 0; corner < 3; ++corner)
        {
            box.grow(positions[indices[triangle * 3 + corner]]);
        }
        primitives[triangle] = {.minimum = box.minimum, .maximum = box.maximum};
    }
}

auto
trace_bvh(const Bvh& bvh,
          std::span<const std::array<float, 3>> positions,
          std::span<const std::uint32_t> indices,
          std::array<float, 3> origin,
          std::array<float, 3> direction,
          float minimum,
          float maximum) -> BvhHit
{
    BvhHit hit{.distance = maximum};
    if (bvh.nodes.empty() || bvh.order.empty())
    {
        hit.distance = INFINITY_VALUE;
        return hit;
    }
    const Float3 inverse{1.0F / direction[0], 1.0F / direction[1], 1.0F / direction[2]};
    std::array<std::uint32_t, RENDERER_BVH_STACK> stack{};
    std::uint32_t depth = 0;
    stack[depth++] = 0;
    while (depth > 0)
    {
        const GpuBvhNode& node = bvh.nodes[stack[--depth]];
        // The slab test of the node's box against the hit so far, its far side widened by RENDERER_BVH_ROBUST_SCALE (rounding never
        // loses a hit on a box's face: Ize 2013).
        float enter = minimum;
        float leave = hit.distance;
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            const float a = (node.minimum[axis] - origin[axis]) * inverse[axis];
            const float b = (node.maximum[axis] - origin[axis]) * inverse[axis];
            enter = std::max(enter, std::min(a, b));
            leave = std::min(leave, std::max(a, b) * RENDERER_BVH_ROBUST_SCALE);
        }
        if (!(enter <= leave))
        {
            continue;
        }
        if (node.count == 0)
        {
            stack[depth++] = node.first + 1;
            stack[depth++] = node.first;
            continue;
        }
        for (std::uint32_t at = node.first; at < node.first + node.count; ++at)
        {
            // Möller–Trumbore, both faces.
            const std::uint32_t triangle = bvh.order[at];
            const Float3& a = positions[indices[triangle * 3]];
            const Float3 edge_1 = subtract(positions[indices[triangle * 3 + 1]], a);
            const Float3 edge_2 = subtract(positions[indices[triangle * 3 + 2]], a);
            const Float3 p = cross(direction, edge_2);
            const float determinant = dot(edge_1, p);
            if (determinant == 0.0F)
            {
                continue;
            }
            const float inverse_determinant = 1.0F / determinant;
            const Float3 s = subtract(origin, a);
            const float u = dot(s, p) * inverse_determinant;
            if (u < 0.0F || u > 1.0F)
            {
                continue;
            }
            const Float3 q = cross(s, edge_1);
            const float v = dot(direction, q) * inverse_determinant;
            if (v < 0.0F || u + v > 1.0F)
            {
                continue;
            }
            const float t = dot(edge_2, q) * inverse_determinant;
            if (t > minimum && t < hit.distance)
            {
                hit = {.distance = t, .triangle = triangle, .u = u, .v = v, .front = determinant > 0.0F};
            }
        }
    }
    if (hit.triangle == ~0U)
    {
        hit.distance = INFINITY_VALUE;
    }
    return hit;
}

void
TraceSceneBuilder::reserve(std::uint32_t instances)
{
    m_primitives.reserve(instances);
    m_bvh.nodes.reserve(instances == 0 ? 1 : 2 * std::size_t{instances} - 1);
    m_bvh.order.reserve(instances);
    m_scratch.centers.reserve(instances);
    m_scratch.stack.reserve(4 * std::size_t{RENDERER_BVH_MAXIMUM_DEPTH} + 4);
    m_words.resize(words_for(instances));
}

auto
TraceSceneBuilder::build(std::span<const TracedInstance> instances) -> std::span<const std::uint32_t>
{
    // Each instance's box relative to the frame's origin: its mesh's box's corners through its model rows.
    m_primitives.resize(instances.size());
    for (std::size_t index = 0; index < instances.size(); ++index)
    {
        const TracedInstance& instance = instances[index];
        Box box{};
        for (std::uint32_t corner = 0; corner < 8; ++corner)
        {
            const Float3 local{(corner & 1U) != 0 ? instance.box_maximum[0] : instance.box_minimum[0],
                               (corner & 2U) != 0 ? instance.box_maximum[1] : instance.box_minimum[1],
                               (corner & 4U) != 0 ? instance.box_maximum[2] : instance.box_minimum[2]};
            Float3 world{};
            for (std::size_t row = 0; row < 3; ++row)
            {
                world[row] = instance.model[row * 4] * local[0] + instance.model[row * 4 + 1] * local[1] + instance.model[row * 4 + 2] * local[2] +
                             instance.model[row * 4 + 3];
            }
            box.grow(world);
        }
        m_primitives[index] = {.minimum = box.minimum, .maximum = box.maximum};
    }
    build_bvh(m_primitives, RENDERER_BVH_LEAF_INSTANCES, m_bvh, m_scratch);

    // The header, the nodes, the order, then the records (at a multiple of 4 words: the shaders read their rows as vectors).
    const auto count = static_cast<std::uint32_t>(instances.size());
    const auto node_words = static_cast<std::uint32_t>(m_bvh.nodes.size()) * RENDERER_BVH_NODE_WORDS;
    const std::uint32_t nodes_word = RENDERER_TRACE_HEADER_WORDS;
    const std::uint32_t order_word = nodes_word + node_words;
    const std::uint32_t records_word = (order_word + count + 3U) & ~3U;
    m_used = std::size_t{records_word} + std::size_t{count} * RENDERER_TRACE_RECORD_WORDS;
    if (m_words.size() < m_used)
    {
        m_words.resize(m_used);
    }
    m_words[0] = count;
    m_words[1] = nodes_word;
    m_words[2] = order_word;
    m_words[3] = records_word;
    std::memcpy(m_words.data() + nodes_word, m_bvh.nodes.data(), std::size_t{node_words} * 4);
    std::memcpy(m_words.data() + order_word, m_bvh.order.data(), std::size_t{count} * 4);
    std::fill(m_words.begin() + order_word + count, m_words.begin() + records_word, 0U);
    for (std::uint32_t index = 0; index < count; ++index)
    {
        // The inverse of the model rows [A | t]: [A⁻¹ | −A⁻¹ t], in double (a singular A traces nothing: zero rows).
        const TracedInstance& instance = instances[index];
        const auto m = [&instance](std::size_t row, std::size_t column) { return static_cast<double>(instance.model[row * 4 + column]); };
        const double determinant = m(0, 0) * (m(1, 1) * m(2, 2) - m(1, 2) * m(2, 1)) - m(0, 1) * (m(1, 0) * m(2, 2) - m(1, 2) * m(2, 0)) +
                                   m(0, 2) * (m(1, 0) * m(2, 1) - m(1, 1) * m(2, 0));
        std::array<double, 9> inverse{};
        if (determinant != 0.0 && std::isfinite(determinant))
        {
            const double scale = 1.0 / determinant;
            inverse = {(m(1, 1) * m(2, 2) - m(1, 2) * m(2, 1)) * scale, (m(0, 2) * m(2, 1) - m(0, 1) * m(2, 2)) * scale,
                       (m(0, 1) * m(1, 2) - m(0, 2) * m(1, 1)) * scale, (m(1, 2) * m(2, 0) - m(1, 0) * m(2, 2)) * scale,
                       (m(0, 0) * m(2, 2) - m(0, 2) * m(2, 0)) * scale, (m(0, 2) * m(1, 0) - m(0, 0) * m(1, 2)) * scale,
                       (m(1, 0) * m(2, 1) - m(1, 1) * m(2, 0)) * scale, (m(0, 1) * m(2, 0) - m(0, 0) * m(2, 1)) * scale,
                       (m(0, 0) * m(1, 1) - m(0, 1) * m(1, 0)) * scale};
        }
        std::uint32_t* const record = m_words.data() + records_word + std::size_t{index} * RENDERER_TRACE_RECORD_WORDS;
        for (std::size_t row = 0; row < 3; ++row)
        {
            double translation = 0.0;
            for (std::size_t column = 0; column < 3; ++column)
            {
                record[row * 4 + column] = std::bit_cast<std::uint32_t>(static_cast<float>(inverse[row * 3 + column]));
                translation -= inverse[row * 3 + column] * m(column, 3);
            }
            record[row * 4 + 3] = std::bit_cast<std::uint32_t>(static_cast<float>(translation));
        }
        record[12] = instance.slot;
        record[13] = instance.first_node_word;
        record[14] = instance.order_word;
        record[15] = instance.first_vertex;
        record[16] = instance.first_index;
        record[17] = instance.mask;
        record[18] = instance.mesh;
        record[19] = 0;
    }
    return words();
}

} // namespace gfx::renderer
