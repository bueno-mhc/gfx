// The software tracer's CPU side (render-design.md R10b, gfx.renderer:tracing): bounding volume hierarchies built by the binned surface
// area heuristic hold every primitive once, nest their boxes, respect their leaf size and depth limit and stay within 2n − 1 nodes;
// their traversal meets the same triangle as a brute-force search of every triangle; the trace scene's records invert their models;
// and the scene lists the instances rays meet (proxies of virtualized meshes, not hidden ones, shadow masks).
#include <gtest/gtest.h>

import std;
import gfx;
import gfx.core.math;
import gfx.renderer;

namespace
{

using namespace gfx;
using namespace gfx::renderer;
using Float3 = std::array<float, 3>;

/// A soup of @p count random triangles in a 10 m cube (a mix of large and small ones), deterministic for @p seed.
void
random_triangles(std::uint32_t count,
                 std::uint32_t seed,
                 std::vector<Float3>& positions,
                 std::vector<std::uint32_t>& indices)
{
    std::mt19937 random{seed};
    std::uniform_real_distribution<float> place{-5.0F, 5.0F};
    std::uniform_real_distribution<float> size{0.01F, 1.5F};
    positions.clear();
    indices.clear();
    for (std::uint32_t triangle = 0; triangle < count; ++triangle)
    {
        const Float3 center{place(random), place(random), place(random)};
        const float extent = size(random);
        for (std::uint32_t corner = 0; corner < 3; ++corner)
        {
            std::uniform_real_distribution<float> offset{-extent, extent};
            positions.push_back({center[0] + offset(random), center[1] + offset(random), center[2] + offset(random)});
            indices.push_back(triangle * 3 + corner);
        }
    }
}

/// The hierarchy's invariants: every primitive in exactly one leaf; children adjacent, after their parent; every node's box holds its
/// children's (or its primitives'); leaves of at most @p leaf_size primitives unless at the depth limit; no node deeper than it.
void
check_hierarchy(const Bvh& bvh,
                std::span<const BvhPrimitive> primitives,
                std::uint32_t leaf_size)
{
    const auto count = static_cast<std::uint32_t>(primitives.size());
    ASSERT_LE(bvh.nodes.size(), count == 0 ? 1U : 2U * count - 1U);
    ASSERT_EQ(bvh.order.size(), count);
    std::vector<std::uint32_t> seen(count, 0);
    const auto holds = [](const GpuBvhNode& node, const Float3& minimum, const Float3& maximum)
    {
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            if (minimum[axis] < node.minimum[axis] || maximum[axis] > node.maximum[axis])
            {
                return false;
            }
        }
        return true;
    };
    std::vector<std::pair<std::uint32_t, std::uint32_t>> stack{{0U, 0U}};
    std::uint32_t deepest = 0;
    while (!stack.empty())
    {
        const auto [index, depth] = stack.back();
        stack.pop_back();
        deepest = std::max(deepest, depth);
        ASSERT_LE(depth, RENDERER_BVH_MAXIMUM_DEPTH);
        const GpuBvhNode& node = bvh.nodes[index];
        if (node.count == 0 && count > 0)
        {
            ASSERT_GT(node.first, index);
            ASSERT_LT(node.first + 1, bvh.nodes.size());
            for (const std::uint32_t child : {node.first, node.first + 1})
            {
                EXPECT_TRUE(holds(node, bvh.nodes[child].minimum, bvh.nodes[child].maximum)) << "node " << index << " child " << child;
                stack.emplace_back(child, depth + 1);
            }
            continue;
        }
        if (depth < RENDERER_BVH_MAXIMUM_DEPTH)
        {
            EXPECT_LE(node.count, leaf_size);
        }
        for (std::uint32_t at = node.first; at < node.first + node.count; ++at)
        {
            const std::uint32_t primitive = bvh.order[at];
            ASSERT_LT(primitive, count);
            ++seen[primitive];
            EXPECT_TRUE(holds(node, primitives[primitive].minimum, primitives[primitive].maximum)) << "leaf " << index << " primitive " << primitive;
        }
    }
    EXPECT_TRUE(std::ranges::all_of(seen, [](std::uint32_t times) { return times == 1; })) << "every primitive in exactly one leaf";
}

/// The nearest hit by testing every triangle (the same float operations as trace_bvh()).
auto
brute_force(std::span<const Float3> positions,
            std::span<const std::uint32_t> indices,
            Float3 origin,
            Float3 direction,
            float minimum,
            float maximum) -> BvhHit
{
    Bvh all{};
    all.nodes.push_back({.minimum = {-1e30F, -1e30F, -1e30F}, .first = 0, .maximum = {1e30F, 1e30F, 1e30F}, .count = static_cast<std::uint32_t>(indices.size() / 3)});
    all.order.resize(indices.size() / 3);
    std::iota(all.order.begin(), all.order.end(), 0U);
    return trace_bvh(all, positions, indices, origin, direction, minimum, maximum);
}

TEST(TracingTest, HierarchiesHoldEveryPrimitiveOnceInNestedBoxes)
{
    std::vector<Float3> positions{};
    std::vector<std::uint32_t> indices{};
    std::vector<BvhPrimitive> primitives{};
    Bvh bvh{};
    BvhScratch scratch{};
    for (const std::uint32_t count : {0U, 1U, 2U, 3U, 5U, 17U, 100U, 1000U, 20000U})
    {
        random_triangles(count, count + 7U, positions, indices);
        triangle_primitives(positions, indices, primitives);
        build_bvh(primitives, RENDERER_BVH_LEAF_TRIANGLES, bvh, scratch);
        SCOPED_TRACE(std::format("{} triangles", count));
        check_hierarchy(bvh, primitives, RENDERER_BVH_LEAF_TRIANGLES);
        if (count == 20000)
        {
            // A surface area build is far shallower than its depth limit on scattered triangles.
            std::println("20 000 triangles: {} nodes", bvh.nodes.size());
        }
    }
}

TEST(TracingTest, CoincidentPrimitivesSplitInHalvesUpToTheDepthLimit)
{
    // Every center at one point (no axis to split along): halves until the depth limit, which holds the rest in deep leaves.
    std::vector<BvhPrimitive> primitives(std::size_t{1} << 12U, BvhPrimitive{.minimum = {-1.0F, -1.0F, -1.0F}, .maximum = {1.0F, 1.0F, 1.0F}});
    Bvh bvh{};
    BvhScratch scratch{};
    build_bvh(primitives, 1, bvh, scratch);
    check_hierarchy(bvh, primitives, 1);
    // A chain of single primitives: the depth limit stops it with a leaf holding what is left.
    std::vector<BvhPrimitive> chain{};
    for (std::uint32_t index = 0; index < 64; ++index)
    {
        // Boxes doubling in size, all with one center at the origin's side: the cheapest split peels one at a time.
        const float size = std::ldexp(1.0F, static_cast<int>(index));
        chain.push_back({.minimum = {0.0F, 0.0F, 0.0F}, .maximum = {size, size, size}});
    }
    build_bvh(chain, 1, bvh, scratch);
    check_hierarchy(bvh, chain, 1);
}

TEST(TracingTest, TraversalsMeetWhatEveryTriangleTestedMeets)
{
    std::vector<Float3> positions{};
    std::vector<std::uint32_t> indices{};
    std::vector<BvhPrimitive> primitives{};
    Bvh bvh{};
    BvhScratch scratch{};
    random_triangles(3000, 11, positions, indices);
    triangle_primitives(positions, indices, primitives);
    build_bvh(primitives, RENDERER_BVH_LEAF_TRIANGLES, bvh, scratch);
    std::mt19937 random{29};
    std::uniform_real_distribution<float> place{-8.0F, 8.0F};
    std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
    std::uint32_t hits = 0;
    for (std::uint32_t ray = 0; ray < 5000; ++ray)
    {
        const Float3 origin{place(random), place(random), place(random)};
        // Half the rays aimed at a triangle's center (they hit), half anywhere; some along an axis (zero components).
        Float3 direction{unit(random), unit(random), unit(random)};
        if (ray % 2 == 0)
        {
            const std::uint32_t triangle = ray % (static_cast<std::uint32_t>(indices.size()) / 3);
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                direction[axis] = (positions[indices[triangle * 3]][axis] + positions[indices[triangle * 3 + 1]][axis] + positions[indices[triangle * 3 + 2]][axis]) / 3.0F -
                                  origin[axis];
            }
        }
        if (ray % 7 == 0)
        {
            direction[ray % 3] = 0.0F;
            direction[(ray + 1) % 3] = 0.0F;
        }
        const float maximum = ray % 5 == 0 ? 2.0F : std::numeric_limits<float>::infinity();
        const BvhHit traced = trace_bvh(bvh, positions, indices, origin, direction, 1.0e-4F, maximum);
        const BvhHit expected = brute_force(positions, indices, origin, direction, 1.0e-4F, maximum);
        ASSERT_EQ(traced.triangle, expected.triangle) << "ray " << ray;
        if (expected.triangle != ~0U)
        {
            ++hits;
            EXPECT_EQ(traced.distance, expected.distance);
            EXPECT_EQ(traced.u, expected.u);
            EXPECT_EQ(traced.v, expected.v);
            EXPECT_EQ(traced.front, expected.front);
        }
    }
    std::println("{} of 5000 rays hit", hits);
    EXPECT_GT(hits, 2250U);
}

TEST(TracingTest, TraceScenesInvertTheirModelsAndNameTheirMeshes)
{
    std::vector<TracedInstance> instances{};
    std::mt19937 random{5};
    std::uniform_real_distribution<float> place{-50.0F, 50.0F};
    std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
    for (std::uint32_t index = 0; index < 300; ++index)
    {
        const Quaternion rotation = normalized(Quaternion{.x = unit(random), .y = unit(random), .z = unit(random), .w = unit(random)});
        const Vector3 scale{.x = 0.5F + unit(random) * 0.25F, .y = index % 17 == 0 ? -1.5F : 1.0F + unit(random) * 0.5F, .z = 2.0F};
        const InstanceTransform transform{.translation = {.x = place(random), .y = place(random), .z = place(random)}, .rotation = rotation, .scale = scale};
        instances.push_back({.slot = index * 3,
                             .mesh = index % 4,
                             .model = model_rows(transform, {}),
                             .box_minimum = {-1.0F, -0.5F, -0.25F},
                             .box_maximum = {1.0F, 0.5F, 0.25F},
                             .first_node_word = 100 + index,
                             .order_word = 200 + index,
                             .first_vertex = 300 + index,
                             .first_index = 400 + index,
                             .mask = index % 3 == 0 ? RENDERER_TRACE_MASK_ALL : RENDERER_TRACE_MASK_ALL | RENDERER_TRACE_MASK_SHADOW});
    }
    TraceSceneBuilder builder{};
    builder.reserve(static_cast<std::uint32_t>(instances.size()));
    const std::span<const std::uint32_t> words = builder.build(instances);
    ASSERT_LE(words.size(), TraceSceneBuilder::words_for(static_cast<std::uint32_t>(instances.size())));
    ASSERT_EQ(words[0], instances.size());
    ASSERT_EQ(words[1], RENDERER_TRACE_HEADER_WORDS);
    ASSERT_EQ(words[3] % 4, 0U);
    const std::uint32_t records = words[3];
    // The instances' hierarchy holds each instance once (its order names the records).
    Bvh bvh{};
    bvh.nodes.resize((words[2] - words[1]) / RENDERER_BVH_NODE_WORDS);
    for (std::size_t node = 0; node < bvh.nodes.size(); ++node)
    {
        const std::uint32_t* at = words.data() + words[1] + node * RENDERER_BVH_NODE_WORDS;
        bvh.nodes[node] = {.minimum = {std::bit_cast<float>(at[0]), std::bit_cast<float>(at[1]), std::bit_cast<float>(at[2])},
                           .first = at[3],
                           .maximum = {std::bit_cast<float>(at[4]), std::bit_cast<float>(at[5]), std::bit_cast<float>(at[6])},
                           .count = at[7]};
    }
    bvh.order.assign(words.begin() + words[2], words.begin() + words[2] + static_cast<std::ptrdiff_t>(instances.size()));
    std::vector<BvhPrimitive> boxes(instances.size());
    for (std::size_t index = 0; index < instances.size(); ++index)
    {
        BvhPrimitive& box = boxes[index];
        box = {.minimum = {1e30F, 1e30F, 1e30F}, .maximum = {-1e30F, -1e30F, -1e30F}};
        for (std::uint32_t corner = 0; corner < 8; ++corner)
        {
            const Float3 local{(corner & 1U) != 0 ? 1.0F : -1.0F, (corner & 2U) != 0 ? 0.5F : -0.5F, (corner & 4U) != 0 ? 0.25F : -0.25F};
            for (std::size_t row = 0; row < 3; ++row)
            {
                const std::array<float, 12>& m = instances[index].model;
                const float value = m[row * 4] * local[0] + m[row * 4 + 1] * local[1] + m[row * 4 + 2] * local[2] + m[row * 4 + 3];
                box.minimum[row] = std::min(box.minimum[row], value);
                box.maximum[row] = std::max(box.maximum[row], value);
            }
        }
    }
    check_hierarchy(bvh, boxes, RENDERER_BVH_LEAF_INSTANCES);
    for (std::size_t index = 0; index < instances.size(); ++index)
    {
        // The record's inverse rows times the model rows: the identity (within float rounding).
        const std::uint32_t* record = words.data() + records + index * RENDERER_TRACE_RECORD_WORDS;
        const std::array<float, 12>& model = instances[index].model;
        const auto inverse = [record](std::size_t row, std::size_t column) { return static_cast<double>(std::bit_cast<float>(record[row * 4 + column])); };
        double largest = 0.0;
        for (std::size_t row = 0; row < 3; ++row)
        {
            for (std::size_t column = 0; column < 4; ++column)
            {
                double product = column == 3 ? inverse(row, 3) : 0.0;
                for (std::size_t k = 0; k < 3; ++k)
                {
                    product += inverse(row, k) * model[k * 4 + column];
                }
                const double identity = row == column ? 1.0 : 0.0;
                largest = std::max(largest, std::abs(product - identity) / (column == 3 ? 50.0 : 1.0));
            }
        }
        EXPECT_LT(largest, 1.0e-5) << "instance " << index;
        EXPECT_EQ(record[12], instances[index].slot);
        EXPECT_EQ(record[13], instances[index].first_node_word);
        EXPECT_EQ(record[14], instances[index].order_word);
        EXPECT_EQ(record[15], instances[index].first_vertex);
        EXPECT_EQ(record[16], instances[index].first_index);
        EXPECT_EQ(record[17], instances[index].mask);
    }
    // A rebuild with fewer instances reuses the storage; an empty scene has its header and an empty root (the tracers read the
    // header's count first).
    instances.resize(10);
    EXPECT_EQ(builder.build(instances)[0], 10U);
    const std::span<const std::uint32_t> empty = builder.build({});
    EXPECT_EQ(empty[0], 0U);
    EXPECT_EQ(empty.size(), RENDERER_TRACE_HEADER_WORDS + RENDERER_BVH_NODE_WORDS);
}

TEST(TracingTest, ScenesListTheInstancesRaysMeet)
{
    Scene scene{{.maximum_instances = 16, .maximum_meshes = 8, .maximum_materials = 4, .maximum_vertices = 4096, .maximum_indices = 8192, .trace_hierarchies = true}};
    std::vector<MeshVertex> vertices{};
    std::vector<std::uint32_t> indices{};
    // A unit square of two triangles, and a grid of 32 × 32 squares.
    const auto square = [&](std::uint32_t across)
    {
        vertices.clear();
        indices.clear();
        for (std::uint32_t y = 0; y <= across; ++y)
        {
            for (std::uint32_t x = 0; x <= across; ++x)
            {
                vertices.push_back({.position = {.x = static_cast<float>(x) / static_cast<float>(across), .y = static_cast<float>(y) / static_cast<float>(across)},
                                    .normal = {.z = 1.0F}});
            }
        }
        for (std::uint32_t y = 0; y < across; ++y)
        {
            for (std::uint32_t x = 0; x < across; ++x)
            {
                const std::uint32_t corner = y * (across + 1) + x;
                indices.insert(indices.end(), {corner, corner + 1, corner + across + 2, corner, corner + across + 2, corner + across + 1});
            }
        }
    };
    square(1);
    const MeshHandle small = scene.add_mesh({.vertices = vertices, .indices = indices, .debug_name = "square"});
    square(32);
    const MeshHandle grid = scene.add_mesh({.vertices = vertices, .indices = indices, .debug_name = "grid"});
    const MeshHandle virtualized = scene.add_virtualized_mesh({.bounds = scene.mesh_bounds(grid), .proxy = grid, .debug_name = "virtualized"});
    const MaterialHandle material = scene.add_material({});
    // Each instance told apart by its place along z (the traced list names slots, which handles keep to themselves).
    const InstanceHandle plain = scene.add_instance({.mesh = small, .material = material, .transform = {.translation = {.x = 1.0, .z = 1.0}}});
    static_cast<void>(scene.add_instance({.mesh = virtualized, .material = material, .transform = {.translation = {.z = 2.0}}}));
    static_cast<void>(scene.add_instance({.mesh = grid, .material = material, .transform = {.translation = {.z = 3.0}}, .flags = InstanceFlag::HIDDEN}));
    static_cast<void>(scene.add_instance({.mesh = grid, .material = material, .transform = {.translation = {.z = 4.0}}, .flags = InstanceFlag::CASTS_NO_SHADOW}));
    EXPECT_GT(scene.statistics().trace_words, 0U);

    // Nothing is traced before the geometry is uploaded whole; then the shown instances are, the virtualized one through its proxy.
    std::vector<TracedInstance> traced{};
    scene.traced_instances({}, traced);
    EXPECT_TRUE(traced.empty());
    const std::uint64_t before = scene.trace_changes();
    std::vector<std::byte> staging(std::size_t{1} << 20U);
    std::vector<GeometryCopy> copies{};
    scene.plan_geometry(staging, copies);
    EXPECT_GT(scene.trace_changes(), before);
    EXPECT_TRUE(std::ranges::any_of(copies, [](const GeometryCopy& copy) { return copy.target == GeometryTarget::TRACE_HIERARCHIES; }));
    scene.traced_instances({.x = 1.0}, traced);
    ASSERT_EQ(traced.size(), 3U);
    const auto find = [&traced](float z) { return std::ranges::find(traced, z, [](const TracedInstance& instance) { return instance.model[11]; }); };
    const auto plain_traced = find(1.0F);
    const auto proxy_traced = find(2.0F);
    const auto shadowless_traced = find(4.0F);
    ASSERT_NE(plain_traced, traced.end());
    EXPECT_FLOAT_EQ(plain_traced->model[3], 0.0F) << "relative to the origin";
    EXPECT_EQ(plain_traced->mask, RENDERER_TRACE_MASK_ALL | RENDERER_TRACE_MASK_SHADOW);
    EXPECT_EQ(plain_traced->first_index, scene.mesh_record(small).first_index);
    ASSERT_NE(proxy_traced, traced.end());
    EXPECT_EQ(proxy_traced->first_index, scene.mesh_record(grid).first_index) << "a virtualized mesh is traced through its proxy";
    ASSERT_NE(shadowless_traced, traced.end());
    EXPECT_EQ(shadowless_traced->mask, RENDERER_TRACE_MASK_ALL);
    EXPECT_EQ(find(3.0F), traced.end()) << "hidden instances are not traced";
    // The hierarchies' words: nodes, then a word a triangle; the two meshes' together are the scene's.
    EXPECT_EQ(shadowless_traced->order_word - shadowless_traced->first_node_word + 32U * 32U * 2U + plain_traced->order_word -
                  plain_traced->first_node_word + 2U,
              scene.statistics().trace_words);
    // Moving an instance counts as a change of what is traced.
    const std::uint64_t moved = scene.trace_changes();
    scene.set_transform(plain, {.translation = {.x = 2.0}});
    EXPECT_GT(scene.trace_changes(), moved);
}

TEST(TracingTest, TracePoolsRefuseMeshesTheyCannotHold)
{
    Scene scene{{.maximum_instances = 4, .maximum_meshes = 4, .maximum_materials = 1, .maximum_vertices = 4096, .maximum_indices = 8192,
                 .trace_hierarchies = true, .maximum_trace_words = 64}};
    std::vector<MeshVertex> vertices{};
    std::vector<std::uint32_t> indices{};
    for (std::uint32_t triangle = 0; triangle < 64; ++triangle)
    {
        for (std::uint32_t corner = 0; corner < 3; ++corner)
        {
            vertices.push_back({.position = {.x = static_cast<float>(triangle) + static_cast<float>(corner == 1), .y = static_cast<float>(corner == 2)}, .normal = {.z = 1.0F}});
            indices.push_back(triangle * 3 + corner);
        }
    }
    try
    {
        (void)scene.add_mesh({.vertices = vertices, .indices = indices, .debug_name = "too large"});
        ADD_FAILURE() << "a mesh whose hierarchy does not fit was accepted";
    }
    catch (const InvalidUsageError& error)
    {
        EXPECT_NE(std::string_view{error.what()}.find("trace pool"), std::string_view::npos) << error.what();
    }
    // The refusal leaves nothing behind: a small mesh still fits.
    EXPECT_EQ(scene.statistics().meshes, 0U);
    vertices.resize(3);
    indices.resize(3);
    EXPECT_NO_THROW((void)scene.add_mesh({.vertices = vertices, .indices = indices, .debug_name = "small"}));
}

} // namespace
