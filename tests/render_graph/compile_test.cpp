// The render graph compiler on hand-made graphs: order, culling, barriers and layouts, subresources, queues and ownership,
// aliasing, history, imported resources and their semaphores, the plan cache, split barriers, load and store operations.
// Every plan is also replayed by the hazard checker (gfx.tests.render_graph_support).
#include <gtest/gtest.h>

import std;
import gfx;
import gfx.render_graph;
import gfx.tests.fake_backend;
import gfx.tests.render_graph_support;

namespace
{

using namespace gfx;
using namespace gfx::render_graph;
using namespace gfx::tests;

/// Compiles @p spec on a fresh graph and checks the plan with the hazard checker.
struct Compiled
{
    GraphTestDevice device;
    RenderGraph graph;
    GraphModel model{};
    const CompiledGraph* plan = nullptr;

    explicit Compiled(const GraphSpec& spec,
                      QueueSetup setup = QueueSetup::SEPARATE_FAMILIES,
                      RenderGraphOptions options = {})
        : device{setup}
        , graph{device.device(), {.options = options}}
    {
        graph.begin_frame(1);
        model = declare(graph, spec);
        plan = &graph.compile();
        const std::vector<std::string> problems = check_plan(model, *plan, device);
        for (const std::string& text : problems)
        {
            ADD_FAILURE() << text;
        }
    }

    /// The position of the pass named @p name.
    [[nodiscard]] auto position(std::string_view name) const -> std::uint32_t
    {
        for (std::uint32_t index = 0; index < plan->passes.size(); ++index)
        {
            if (plan->passes[index].name == name)
            {
                return index;
            }
        }
        ADD_FAILURE() << "no pass named " << name;
        return 0;
    }
};

/// A color texture, an imported output written last: the usual shape.
auto
scene_and_post() -> GraphSpec
{
    GraphSpec spec;
    spec.resources = {
        {.name = "scene color"},
        {.lifetime = ResourceLifetime::IMPORTED, .final_state = ResourceState::FRAGMENT_SHADER_SAMPLED_READ, .name = "output"},
    };
    spec.passes = {
        {.name = "scene",
         .kind = PassKind::RASTER,
         .accesses = {{.resource = 0, .mode = AccessMode::WRITE, .state = ResourceState::COLOR_ATTACHMENT_WRITE,
                       .attachment = AttachmentRole::COLOR, .load = LoadKind::CLEAR, .range = TextureRange::mip(0)}}},
        {.name = "post",
         .kind = PassKind::RASTER,
         .accesses = {{.resource = 0, .mode = AccessMode::READ, .state = ResourceState::FRAGMENT_SHADER_SAMPLED_READ},
                      {.resource = 1, .mode = AccessMode::WRITE, .state = ResourceState::COLOR_ATTACHMENT_WRITE,
                       .attachment = AttachmentRole::COLOR, .range = TextureRange::mip(0)}}},
    };
    return spec;
}

TEST(RenderGraphCompileTest, PassesRunInDependencyOrderWithTheirBarriers)
{
    const Compiled compiled{scene_and_post()};
    const CompiledGraph& plan = *compiled.plan;
    ASSERT_EQ(plan.passes.size(), 2U);
    EXPECT_EQ(plan.passes[0].name, "scene");
    EXPECT_EQ(plan.passes[1].name, "post");

    // Before "post": the scene color goes from color attachment to sampled, its write made visible to fragment shaders.
    const std::span<const PlannedBarrier> barriers = plan.barriers_before(1);
    const auto scene = std::ranges::find_if(barriers, [](const PlannedBarrier& barrier) { return barrier.resource == 0; });
    ASSERT_NE(scene, barriers.end());
    EXPECT_EQ(scene->old_layout, ImageLayout::COLOR_ATTACHMENT);
    EXPECT_EQ(scene->new_layout, ImageLayout::SHADER_READ_ONLY);
    EXPECT_EQ(scene->source_stages, PipelineStage::COLOR_ATTACHMENT_OUTPUT);
    EXPECT_EQ(scene->source_access, MemoryAccess::COLOR_ATTACHMENT_WRITE);
    EXPECT_TRUE(has_all(scene->destination_stages, PipelineStage::FRAGMENT_SHADER));
    EXPECT_TRUE(has_all(scene->destination_access, MemoryAccess::SHADER_SAMPLED_READ));

    // The output ends in the state the import asked for.
    const std::span<const PlannedBarrier> after = plan.barriers_after(1);
    const auto output = std::ranges::find_if(after, [](const PlannedBarrier& barrier) { return barrier.resource == 1; });
    ASSERT_NE(output, after.end());
    EXPECT_EQ(output->role, BarrierRole::FINAL);
    EXPECT_EQ(output->new_layout, ImageLayout::SHADER_READ_ONLY);

    // Attachments: the scene is cleared and stored (read later); one graphics batch ends the frame.
    const std::span<const PlannedAttachment> attachments = plan.attachments_of(0);
    ASSERT_EQ(attachments.size(), 1U);
    EXPECT_EQ(attachments[0].load, LoadOperation::CLEAR);
    EXPECT_EQ(attachments[0].store, StoreOperation::STORE);
    EXPECT_EQ(plan.passes[0].render_area.width, 64U);
    ASSERT_EQ(plan.batches.size(), 1U);
    EXPECT_TRUE(plan.batches[0].last_of_frame);
}

TEST(RenderGraphCompileTest, PassesNothingUsesAreCulledUnlessKeptOrCullingIsOff)
{
    GraphSpec spec = scene_and_post();
    spec.resources.push_back({.name = "unused"});
    spec.passes.push_back({.name = "nobody reads me",
                           .kind = PassKind::COMPUTE,
                           .accesses = {{.resource = 2, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE}}});
    {
        const Compiled compiled{spec};
        EXPECT_EQ(compiled.plan->passes.size(), 2U);
        ASSERT_EQ(compiled.plan->culled_names.size(), 1U);
        EXPECT_EQ(compiled.plan->culled_names[0], "nobody reads me");
        EXPECT_FALSE(compiled.plan->resources[2].used);
        EXPECT_EQ(compiled.plan->statistics.culled_passes, 1U);
    }
    spec.passes.back().side_effect = true;
    {
        const Compiled compiled{spec};
        EXPECT_EQ(compiled.plan->passes.size(), 3U);
    }
    spec.passes.back().side_effect = false;
    {
        const Compiled compiled{spec, QueueSetup::SEPARATE_FAMILIES, {.culling = false}};
        EXPECT_EQ(compiled.plan->passes.size(), 3U);
        EXPECT_TRUE(compiled.plan->culled.empty());
    }
}

TEST(RenderGraphCompileTest, MipLevelsAreTrackedOneByOne)
{
    // A mip chain: each pass reads the level above and writes the next; barriers name single levels.
    GraphSpec spec;
    spec.resources = {{.mip_levels = 4, .name = "pyramid"},
                      {.kind = GraphResourceKind::BUFFER, .lifetime = ResourceLifetime::IMPORTED, .name = "result"}};
    spec.passes.push_back({.name = "level 0", .kind = PassKind::COMPUTE,
                           .accesses = {{.resource = 0, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE,
                                         .range = TextureRange::mip(0)}}});
    for (std::uint32_t level = 1; level < 4; ++level)
    {
        spec.passes.push_back({.name = std::format("level {}", level), .kind = PassKind::COMPUTE,
                               .accesses = {{.resource = 0, .mode = AccessMode::READ, .state = ResourceState::COMPUTE_SHADER_SAMPLED_READ,
                                             .range = TextureRange::mip(level - 1)},
                                            {.resource = 0, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE,
                                             .range = TextureRange::mip(level)}}});
    }
    spec.passes.push_back({.name = "reduce", .kind = PassKind::COMPUTE,
                           .accesses = {{.resource = 0, .mode = AccessMode::READ, .state = ResourceState::COMPUTE_SHADER_SAMPLED_READ},
                                        {.resource = 1, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE}}});
    const Compiled compiled{spec};
    const CompiledGraph& plan = *compiled.plan;
    ASSERT_EQ(plan.passes.size(), 5U);
    for (std::uint32_t level = 1; level < 4; ++level)
    {
        for (const PlannedBarrier& barrier : plan.barriers_before(level))
        {
            if (barrier.resource == 0)
            {
                EXPECT_EQ(barrier.texture_range.mip_level_count, 1U) << "pass " << level;
            }
        }
    }
    // The last pass reads every level: the levels in GENERAL and the last read level in SHADER_READ_ONLY are joined by layout.
    std::uint32_t covered = 0;
    for (const PlannedBarrier& barrier : plan.barriers_before(4))
    {
        if (barrier.resource == 0)
        {
            covered += barrier.texture_range.mip_level_count * barrier.texture_range.array_layer_count;
            EXPECT_EQ(barrier.new_layout, ImageLayout::SHADER_READ_ONLY);
        }
    }
    EXPECT_GE(covered, 1U);
}

TEST(RenderGraphCompileTest, ConsecutiveReadsInOneLayoutShareOneBarrier)
{
    // A compute pass writes a texture; a compute pass and a raster pass sample it: one barrier, before the first reader, whose
    // destination holds both readers' stages.
    GraphSpec spec;
    spec.resources = {{.name = "lighting"}, {.lifetime = ResourceLifetime::IMPORTED, .name = "output"},
                      {.kind = GraphResourceKind::BUFFER, .lifetime = ResourceLifetime::IMPORTED, .size = 256, .name = "histogram"}};
    spec.passes = {
        {.name = "light", .kind = PassKind::COMPUTE,
         .accesses = {{.resource = 0, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE}}},
        {.name = "measure", .kind = PassKind::COMPUTE,
         .accesses = {{.resource = 0, .mode = AccessMode::READ, .state = ResourceState::COMPUTE_SHADER_SAMPLED_READ},
                      {.resource = 2, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE}}},
        {.name = "compose", .kind = PassKind::RASTER,
         .accesses = {{.resource = 0, .mode = AccessMode::READ, .state = ResourceState::FRAGMENT_SHADER_SAMPLED_READ},
                      {.resource = 1, .mode = AccessMode::WRITE, .state = ResourceState::COLOR_ATTACHMENT_WRITE,
                       .attachment = AttachmentRole::COLOR, .range = TextureRange::mip(0)}}},
    };
    const Compiled compiled{spec, QueueSetup::GRAPHICS_ONLY};
    const CompiledGraph& plan = *compiled.plan;
    const auto barriers_of = [&](std::uint32_t position)
    { return std::ranges::count_if(plan.barriers_before(position), [](const PlannedBarrier& barrier) { return barrier.resource == 0; }); };
    const std::uint32_t measure = compiled.position("measure");
    const std::uint32_t compose = compiled.position("compose");
    ASSERT_EQ(barriers_of(measure), 1);
    EXPECT_EQ(barriers_of(compose), 0);
    const auto shared = std::ranges::find_if(plan.barriers_before(measure), [](const PlannedBarrier& barrier) { return barrier.resource == 0; });
    EXPECT_TRUE(has_all(shared->destination_stages, PipelineStage::COMPUTE_SHADER | PipelineStage::FRAGMENT_SHADER));
}

TEST(RenderGraphCompileTest, AcquiresOrderTheAcquiringFamilysOtherQueue)
{
    // Compute and transfer queues share family 1. The graphics queue writes a buffer; the transfer queue acquires and reads it;
    // the compute queue (same family, no acquire of its own) reads it too: after the acquire, by a semaphore.
    GraphSpec spec;
    spec.resources = {{.kind = GraphResourceKind::BUFFER, .size = 1024, .name = "particles"},
                      {.kind = GraphResourceKind::BUFFER, .lifetime = ResourceLifetime::IMPORTED, .size = 1024, .sharing = SharingMode::CONCURRENT,
                       .name = "copy"},
                      {.kind = GraphResourceKind::BUFFER, .lifetime = ResourceLifetime::IMPORTED, .size = 1024, .sharing = SharingMode::CONCURRENT,
                       .name = "sum"}};
    spec.passes = {
        {.name = "emit", .kind = PassKind::COMPUTE,
         .accesses = {{.resource = 0, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE}}},
        {.name = "copy", .kind = PassKind::ASYNC_TRANSFER,
         .accesses = {{.resource = 0, .mode = AccessMode::READ, .state = ResourceState::TRANSFER_SOURCE},
                      {.resource = 1, .mode = AccessMode::WRITE, .state = ResourceState::TRANSFER_DESTINATION}}},
        {.name = "sum", .kind = PassKind::ASYNC_COMPUTE,
         .accesses = {{.resource = 0, .mode = AccessMode::READ, .state = ResourceState::COMPUTE_SHADER_STORAGE_READ},
                      {.resource = 2, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE}}},
    };
    const Compiled compiled{spec, QueueSetup::SHARED_FAMILY};
    const CompiledGraph& plan = *compiled.plan;
    const std::uint32_t copy = compiled.position("copy");
    const std::uint32_t sum = compiled.position("sum");
    ASSERT_EQ(plan.passes[copy].queue, PassQueue::TRANSFER);
    ASSERT_EQ(plan.passes[sum].queue, PassQueue::COMPUTE);
    ASSERT_LT(copy, sum);
    EXPECT_TRUE(std::ranges::any_of(plan.barriers_before(copy), [](const PlannedBarrier& barrier) { return barrier.role == BarrierRole::ACQUIRE; }));
    EXPECT_TRUE(std::ranges::none_of(plan.barriers_before(sum), [](const PlannedBarrier& barrier) { return barrier.role == BarrierRole::ACQUIRE; }));
    const std::uint32_t acquired = plan.batches[plan.passes[copy].batch].signal;
    EXPECT_TRUE(std::ranges::any_of(plan.waits_of(plan.passes[sum].batch), [&](const PlannedWait& wait)
                                    { return wait.queue == PassQueue::TRANSFER && wait.value >= acquired; }))
        << describe_plan(plan);
}

TEST(RenderGraphCompileTest, DisjointBufferRangesAreNotOrdered)
{
    // Two passes write halves of one buffer: no edge between them; a reader of the whole depends on both.
    GraphSpec spec;
    spec.resources = {{.kind = GraphResourceKind::BUFFER, .size = 1024, .name = "halves"},
                      {.kind = GraphResourceKind::BUFFER, .lifetime = ResourceLifetime::IMPORTED, .size = 1024, .name = "sum"}};
    spec.passes = {
        {.name = "first half", .kind = PassKind::COMPUTE,
         .accesses = {{.resource = 0, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE,
                       .buffer_range = {.offset = 0, .size = 512}}}},
        {.name = "second half", .kind = PassKind::COMPUTE,
         .accesses = {{.resource = 0, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE,
                       .buffer_range = {.offset = 512, .size = 512}}}},
        {.name = "sum", .kind = PassKind::COMPUTE,
         .accesses = {{.resource = 0, .mode = AccessMode::READ, .state = ResourceState::COMPUTE_SHADER_STORAGE_READ},
                      {.resource = 1, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE}}},
    };
    const Compiled compiled{spec};
    const CompiledGraph& plan = *compiled.plan;
    const std::uint32_t first = compiled.position("first half");
    const std::uint32_t second = compiled.position("second half");
    const std::uint32_t sum = compiled.position("sum");
    EXPECT_FALSE(std::ranges::contains(plan.dependencies, std::pair{std::min(first, second), std::max(first, second)}));
    EXPECT_TRUE(std::ranges::contains(plan.dependencies, std::pair{first, sum}));
    EXPECT_TRUE(std::ranges::contains(plan.dependencies, std::pair{second, sum}));
}

/// A compute pass feeding a raster pass, for queue tests.
auto
compute_then_draw(PassKind compute_kind) -> GraphSpec
{
    GraphSpec spec;
    spec.resources = {{.kind = GraphResourceKind::BUFFER, .size = 1024, .name = "particles"},
                      {.lifetime = ResourceLifetime::IMPORTED, .name = "target"}};
    spec.passes = {
        {.name = "simulate", .kind = compute_kind,
         .accesses = {{.resource = 0, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE}}},
        {.name = "draw", .kind = PassKind::RASTER,
         .accesses = {{.resource = 0, .mode = AccessMode::READ, .state = ResourceState::VERTEX_BUFFER},
                      {.resource = 1, .mode = AccessMode::WRITE, .state = ResourceState::COLOR_ATTACHMENT_WRITE,
                       .attachment = AttachmentRole::COLOR, .range = TextureRange::mip(0)}}},
    };
    return spec;
}

TEST(RenderGraphCompileTest, AsyncComputeOnASeparateFamilyTransfersOwnershipAcrossASemaphore)
{
    const Compiled compiled{compute_then_draw(PassKind::ASYNC_COMPUTE)};
    const CompiledGraph& plan = *compiled.plan;
    ASSERT_EQ(plan.passes.size(), 2U);
    EXPECT_EQ(plan.passes[0].queue, PassQueue::COMPUTE);
    EXPECT_EQ(plan.passes[1].queue, PassQueue::GRAPHICS);

    // Two batches: the compute one signals, the graphics one waits.
    ASSERT_EQ(plan.batches.size(), 2U);
    EXPECT_EQ(plan.batches[0].queue, PassQueue::COMPUTE);
    const std::span<const PlannedWait> waits = plan.waits_of(1);
    ASSERT_EQ(waits.size(), 1U);
    EXPECT_EQ(waits[0].queue, PassQueue::COMPUTE);
    EXPECT_EQ(waits[0].value, plan.batches[0].signal);

    // The buffer is released by the compute queue after the simulation and acquired by the graphics queue before the draw.
    const auto release = std::ranges::find_if(plan.barriers_after(0), [](const PlannedBarrier& b) { return b.role == BarrierRole::RELEASE; });
    ASSERT_NE(release, plan.barriers_after(0).end());
    EXPECT_EQ(release->source_queue, QueueType::COMPUTE);
    EXPECT_EQ(release->destination_queue, QueueType::GRAPHICS);
    const auto acquire = std::ranges::find_if(plan.barriers_before(1), [](const PlannedBarrier& b) { return b.role == BarrierRole::ACQUIRE; });
    ASSERT_NE(acquire, plan.barriers_before(1).end());
    EXPECT_EQ(acquire->destination_stages, PipelineStage::VERTEX_INPUT);
    EXPECT_EQ(plan.resources[0].sharing, SharingMode::EXCLUSIVE);
}

TEST(RenderGraphCompileTest, AsyncComputeStaysOnTheGraphicsQueueWhenOneFamilyServesAll)
{
    const Compiled automatic{compute_then_draw(PassKind::ASYNC_COMPUTE), QueueSetup::ONE_FAMILY};
    EXPECT_EQ(automatic.plan->passes[0].queue, PassQueue::GRAPHICS);
    EXPECT_EQ(automatic.plan->batches.size(), 1U);

    // ALWAYS uses the compute queue of the same family: a semaphore, no ownership transfer.
    const Compiled always{compute_then_draw(PassKind::ASYNC_COMPUTE), QueueSetup::ONE_FAMILY, {.async_compute = AsyncQueuePolicy::ALWAYS}};
    EXPECT_EQ(always.plan->passes[0].queue, PassQueue::COMPUTE);
    EXPECT_EQ(always.plan->batches.size(), 2U);
    for (const PlannedBarrier& barrier : always.plan->barriers)
    {
        EXPECT_FALSE(barrier.source_queue.has_value());
    }

    // No compute queue at all: the graphics queue runs it.
    const Compiled alone{compute_then_draw(PassKind::ASYNC_COMPUTE), QueueSetup::GRAPHICS_ONLY, {.async_compute = AsyncQueuePolicy::ALWAYS}};
    EXPECT_EQ(alone.plan->passes[0].queue, PassQueue::GRAPHICS);

    // Concurrent sharing: no transfer, the buffer is shared.
    const Compiled shared{compute_then_draw(PassKind::ASYNC_COMPUTE), QueueSetup::SEPARATE_FAMILIES, {.concurrent_sharing = true}};
    EXPECT_EQ(shared.plan->resources[0].sharing, SharingMode::CONCURRENT);
    for (const PlannedBarrier& barrier : shared.plan->barriers)
    {
        EXPECT_FALSE(barrier.source_queue.has_value());
    }
}

TEST(RenderGraphCompileTest, WritesAfterReadsOnAnotherQueueWaitForThem)
{
    // The graphics queue writes a buffer, the transfer queue reads it, the graphics queue overwrites half of it.
    GraphSpec spec;
    spec.resources = {{.kind = GraphResourceKind::BUFFER, .size = 1024, .name = "data"},
                      {.kind = GraphResourceKind::BUFFER, .lifetime = ResourceLifetime::IMPORTED, .size = 1024, .name = "copy"},
                      {.kind = GraphResourceKind::BUFFER, .lifetime = ResourceLifetime::IMPORTED, .size = 1024, .name = "out"}};
    spec.passes = {
        {.name = "fill", .kind = PassKind::COMPUTE,
         .accesses = {{.resource = 0, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE}}},
        {.name = "copy", .kind = PassKind::ASYNC_TRANSFER,
         .accesses = {{.resource = 0, .mode = AccessMode::READ, .state = ResourceState::TRANSFER_SOURCE},
                      {.resource = 1, .mode = AccessMode::WRITE, .state = ResourceState::TRANSFER_DESTINATION}}},
        {.name = "overwrite", .kind = PassKind::TRANSFER,
         .accesses = {{.resource = 0, .mode = AccessMode::WRITE, .state = ResourceState::TRANSFER_DESTINATION,
                       .buffer_range = {.offset = 0, .size = 512}}}},
        {.name = "use", .kind = PassKind::COMPUTE,
         .accesses = {{.resource = 0, .mode = AccessMode::READ, .state = ResourceState::COMPUTE_SHADER_STORAGE_READ,
                       .buffer_range = {.offset = 0, .size = 512}},
                      {.resource = 2, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE}}},
    };
    const Compiled compiled{spec};
    const CompiledGraph& plan = *compiled.plan;
    const std::uint32_t copy = compiled.position("copy");
    const std::uint32_t overwrite = compiled.position("overwrite");
    ASSERT_EQ(plan.passes[copy].queue, PassQueue::TRANSFER);
    EXPECT_TRUE(std::ranges::contains(plan.dependencies, std::pair{copy, overwrite}));
    const std::uint32_t batch = plan.passes[overwrite].batch;
    EXPECT_TRUE(std::ranges::any_of(plan.waits_of(batch), [&](const PlannedWait& wait)
                                    { return wait.queue == PassQueue::TRANSFER && wait.value >= plan.batches[plan.passes[copy].batch].signal; }))
        << describe_plan(plan);
}

TEST(RenderGraphCompileTest, TheFrameEndsWithAGraphicsBatchWaitingForEveryQueue)
{
    // The last pass runs on the compute queue: an empty graphics batch closes the frame.
    GraphSpec spec;
    spec.resources = {{.kind = GraphResourceKind::BUFFER, .lifetime = ResourceLifetime::IMPORTED, .size = 256, .name = "counters"}};
    spec.passes = {{.name = "count", .kind = PassKind::ASYNC_COMPUTE,
                    .accesses = {{.resource = 0, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE}}}};
    const Compiled compiled{spec};
    const CompiledGraph& plan = *compiled.plan;
    ASSERT_EQ(plan.batches.size(), 2U);
    EXPECT_EQ(plan.batches[1].queue, PassQueue::GRAPHICS);
    EXPECT_EQ(plan.batches[1].pass_count, 0U);
    EXPECT_TRUE(plan.batches[1].last_of_frame);
    ASSERT_EQ(plan.waits_of(1).size(), 1U);
    EXPECT_EQ(plan.waits_of(1)[0].queue, PassQueue::COMPUTE);
}

TEST(RenderGraphCompileTest, TransientsUsedAtDifferentTimesShareMemory)
{
    // Three transients in a chain: the first is dead when the third starts, so they share memory; the second overlaps both.
    GraphSpec spec;
    spec.resources = {{.name = "a"}, {.name = "b"}, {.name = "c"}, {.lifetime = ResourceLifetime::IMPORTED, .name = "out"}};
    const auto storage = [](std::uint32_t resource, AccessMode mode)
    {
        return SpecAccess{.resource = resource, .mode = mode,
                          .state = mode == AccessMode::READ ? ResourceState::COMPUTE_SHADER_SAMPLED_READ : ResourceState::COMPUTE_SHADER_STORAGE_WRITE};
    };
    spec.passes = {
        {.name = "make a", .kind = PassKind::COMPUTE, .accesses = {storage(0, AccessMode::WRITE)}},
        {.name = "a to b", .kind = PassKind::COMPUTE, .accesses = {storage(0, AccessMode::READ), storage(1, AccessMode::WRITE)}},
        {.name = "b to c", .kind = PassKind::COMPUTE, .accesses = {storage(1, AccessMode::READ), storage(2, AccessMode::WRITE)}},
        {.name = "c to out", .kind = PassKind::COMPUTE, .accesses = {storage(2, AccessMode::READ), storage(3, AccessMode::WRITE)}},
    };
    {
        const Compiled compiled{spec};
        const CompiledGraph& plan = *compiled.plan;
        const PlannedResource& a = plan.resources[0];
        const PlannedResource& c = plan.resources[2];
        ASSERT_NE(a.heap, PlannedResource::NO_HEAP);
        EXPECT_EQ(a.heap, c.heap);
        EXPECT_EQ(a.offset, c.offset);
        EXPECT_TRUE(std::ranges::contains(c.aliases, 0U));
        EXPECT_LT(plan.statistics.heap_bytes, plan.statistics.transient_bytes);
        // c's first barrier is an aliasing barrier.
        const auto aliasing = std::ranges::find_if(plan.barriers_before(compiled.position("b to c")),
                                                   [](const PlannedBarrier& barrier) { return barrier.resource == 2; });
        ASSERT_NE(aliasing, plan.barriers_before(compiled.position("b to c")).end());
        EXPECT_EQ(aliasing->role, BarrierRole::ALIASING);
    }
    {
        const Compiled compiled{spec, QueueSetup::SEPARATE_FAMILIES, {.aliasing = false}};
        EXPECT_NE(compiled.plan->resources[0].heap, compiled.plan->resources[2].heap);
        EXPECT_EQ(compiled.plan->statistics.heap_bytes, compiled.plan->statistics.transient_bytes);
    }
}

TEST(RenderGraphCompileTest, HistoryResourcesCarryOneFrameToTheNext)
{
    GraphTestDevice device;
    RenderGraph graph{device.device()};
    const GraphTextureDescription description{.format = Format::R16G16B16A16_SFLOAT, .size = TextureSize::absolute(32, 32)};
    for (std::uint64_t frame = 1; frame <= 3; ++frame)
    {
        graph.begin_frame(frame);
        const History<GraphTexture> history = graph.history_texture("taa", description);
        EXPECT_EQ(history.previous_valid, frame > 1) << "frame " << frame;
        graph.add_compute_pass("resolve",
                               [&](PassBuilder& pass)
                               {
                                   if (history.previous_valid)
                                   {
                                       pass.read(history.previous, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                                   }
                                   (void)pass.write(history.current, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                               },
                               [](PassContext&, ComputeRecorder&) {});
        const CompiledGraph& plan = graph.compile();
        ASSERT_EQ(plan.passes.size(), 1U) << "the history writer is kept";
        if (frame > 1)
        {
            // The previous version starts in the layout the last frame left it in.
            const auto previous = std::ranges::find_if(plan.barriers_before(0), [&](const PlannedBarrier& barrier)
                                                       { return barrier.resource == history.previous.resource(); });
            ASSERT_NE(previous, plan.barriers_before(0).end());
            EXPECT_EQ(previous->old_layout, ImageLayout::GENERAL);
            EXPECT_EQ(previous->new_layout, ImageLayout::SHADER_READ_ONLY);
        }
    }

    // Skipping a frame loses the history.
    graph.begin_frame(5);
    EXPECT_FALSE(graph.history_texture("taa", description).previous_valid);
}

TEST(RenderGraphCompileTest, ImportedSwapchainImagesWaitSignalAndEndPresentable)
{
    GraphTestDevice device;
    RenderGraph graph{device.device()};
    graph.begin_frame(1);
    const SemaphoreHandle acquired = TestHandles::make<SemaphoreTag>(7);
    const SemaphoreHandle rendered = TestHandles::make<SemaphoreTag>(8);
    const GraphTexture backbuffer = graph.import_texture({.image = TestHandles::make<ImageTag>(3),
                                                          .format = Format::B8G8R8A8_SRGB,
                                                          .extent = {.width = 1280, .height = 720, .depth = 1},
                                                          .usage = ImageUsage::COLOR_ATTACHMENT | ImageUsage::TRANSFER_DESTINATION,
                                                          .initial_state = ResourceState::UNDEFINED,
                                                          .final_state = ResourceState::PRESENT,
                                                          .wait = acquired,
                                                          .wait_stages = PipelineStage::COLOR_ATTACHMENT_OUTPUT,
                                                          .signal = rendered,
                                                          .debug_name = "backbuffer"});
    graph.add_raster_pass("draw", [&](PassBuilder& pass) { (void)pass.color_attachment(backbuffer, 0, Load::clear({0.1F, 0.2F, 0.3F, 1.0F})); },
                          [](PassContext&, RenderingCommands&) {});
    const CompiledGraph& plan = graph.compile();
    ASSERT_EQ(plan.passes.size(), 1U);
    ASSERT_EQ(plan.binary_semaphores.size(), 2U);
    EXPECT_FALSE(plan.binary_semaphores[0].signal);
    EXPECT_EQ(plan.binary_semaphores[0].stages, PipelineStage::COLOR_ATTACHMENT_OUTPUT);
    EXPECT_TRUE(plan.binary_semaphores[1].signal);

    // The first barrier chains with the acquisition's wait stage; the image ends in PRESENT_SOURCE.
    const auto first = plan.barriers_before(0).front();
    EXPECT_TRUE(has_all(first.source_stages, PipelineStage::COLOR_ATTACHMENT_OUTPUT));
    EXPECT_EQ(first.old_layout, ImageLayout::UNDEFINED);
    const auto last = plan.barriers_after(0).back();
    EXPECT_EQ(last.new_layout, ImageLayout::PRESENT_SOURCE);
    EXPECT_EQ(last.role, BarrierRole::FINAL);
    EXPECT_EQ(plan.attachments_of(0)[0].store, StoreOperation::STORE);
}

TEST(RenderGraphCompileTest, PlansAreCachedWhileTheTopologyStays)
{
    GraphTestDevice device;
    RenderGraph graph{device.device()};
    const auto frame = [&](std::uint64_t number, float red, std::uint32_t image)
    {
        graph.begin_frame(number);
        const GraphTexture output = graph.import_texture({.image = TestHandles::make<ImageTag>(image),
                                                          .format = Format::R8G8B8A8_UNORM,
                                                          .extent = {.width = 16, .height = 16, .depth = 1},
                                                          .usage = ImageUsage::COLOR_ATTACHMENT,
                                                          .debug_name = "output"});
        graph.add_raster_pass("clear", [&](PassBuilder& pass) { (void)pass.color_attachment(output, 0, Load::clear({red, 0.0F, 0.0F, 1.0F})); },
                              [](PassContext&, RenderingCommands&) {});
        (void)graph.compile();
    };
    frame(1, 0.0F, 1);
    EXPECT_EQ(graph.statistics().compilations, 1U);
    frame(2, 0.5F, 2); // another clear value, another image: same topology
    EXPECT_EQ(graph.statistics().compilations, 1U);
    EXPECT_EQ(graph.statistics().cache_hits, 1U);
    graph.set_options({.culling = false});
    frame(3, 0.5F, 2); // another switch: compiled again
    EXPECT_EQ(graph.statistics().compilations, 2U);
}

TEST(RenderGraphCompileTest, SeveralTopologiesTakeTheirPlansFromTheCacheTheLeastRecentlyUsedReplaced)
{
    GraphTestDevice device;
    // A frame of `passes` clears one after the other into an imported image (another count: another topology).
    const auto frame = [](RenderGraph& graph, std::uint64_t number, std::uint32_t passes)
    {
        graph.begin_frame(number);
        GraphTexture output = graph.import_texture({.image = TestHandles::make<ImageTag>(1),
                                                    .format = Format::R8G8B8A8_UNORM,
                                                    .extent = {.width = 16, .height = 16, .depth = 1},
                                                    .usage = ImageUsage::COLOR_ATTACHMENT,
                                                    .debug_name = "output"});
        for (std::uint32_t pass = 0; pass < passes; ++pass)
        {
            struct Clear
            {
                GraphTexture output{};
            };
            output = graph.add_raster_pass<Clear>(
                              "clear",
                              [output, pass](PassBuilder& builder, Clear& data)
                              {
                                  data.output = builder.color_attachment(output, 0, pass == 0 ? Load::clear({0.0F, 0.0F, 0.0F, 1.0F}) : Load::keep());
                              },
                              [](const Clear&, PassContext&, RenderingCommands&) {})
                         .output;
        }
        return graph.compile().key;
    };

    // Two topologies in turn, four plans kept: each compiled once, then switched to.
    {
        RenderGraph graph{device.device()};
        const std::uint64_t one = frame(graph, 1, 1);
        const std::uint64_t two = frame(graph, 2, 2);
        EXPECT_NE(one, two);
        EXPECT_EQ(frame(graph, 3, 1), one);
        EXPECT_EQ(frame(graph, 4, 2), two);
        EXPECT_EQ(frame(graph, 5, 2), two);
        EXPECT_EQ(graph.statistics().compilations, 2U);
        EXPECT_EQ(graph.statistics().cache_hits, 3U);
        EXPECT_EQ(graph.statistics().plan_switches, 2U);
        EXPECT_EQ(graph.compiled().passes.size(), 2U) << "the frame's plan is its own";
    }

    // Three topologies in turn, two plans kept: the least recently used one is replaced, so each comes back compiled again.
    {
        RenderGraph graph{device.device(), {.cached_plans = 2}};
        for (std::uint64_t number = 1; number <= 6; ++number)
        {
            (void)frame(graph, number, static_cast<std::uint32_t>(number % 3) + 1);
        }
        EXPECT_EQ(graph.statistics().compilations, 6U);
        // The plans of the last two frames (one clear, then three before it) are the cached ones.
        (void)frame(graph, 7, 3);
        (void)frame(graph, 8, 1);
        EXPECT_EQ(graph.statistics().compilations, 6U);
        EXPECT_EQ(graph.compiled().passes.size(), 1U);
    }

    // One plan kept: every change of topology compiles.
    {
        RenderGraph graph{device.device(), {.cached_plans = 1}};
        for (std::uint64_t number = 1; number <= 4; ++number)
        {
            (void)frame(graph, number, static_cast<std::uint32_t>(number % 2) + 1);
        }
        EXPECT_EQ(graph.statistics().compilations, 4U);
        EXPECT_EQ(graph.statistics().cache_hits, 0U);
    }

    // A frame whose declarations are refused leaves the cache as it was: the next frame of a cached topology compiles nothing.
    {
        RenderGraph graph{device.device()};
        (void)frame(graph, 1, 1);
        (void)frame(graph, 2, 2);
        graph.begin_frame(3);
        const GraphTexture never = graph.create_texture(
            {.format = Format::R8G8B8A8_UNORM, .size = TextureSize::absolute(16, 16), .debug_name = "never written"});
        graph.add_compute_pass("reader",
                               [never](PassBuilder& builder)
                               {
                                   builder.read(never, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                                   builder.side_effect();
                               },
                               [](PassContext&, ComputeRecorder&) {});
        EXPECT_THROW((void)graph.compile(), RenderGraphError);
        (void)frame(graph, 4, 2);
        EXPECT_EQ(graph.compiled().passes.size(), 2U) << "the frame before's plan is whole";
        (void)frame(graph, 5, 1);
        EXPECT_EQ(graph.compiled().passes.size(), 1U);
        EXPECT_EQ(graph.statistics().compilations, 2U);
    }

    // No plan kept at all is refused.
    EXPECT_THROW((RenderGraph{device.device(), {.cached_plans = 0}}), InvalidUsageError);
}

TEST(RenderGraphCompileTest, BarriersWithWorkBetweenProducerAndConsumerAreSplitWithEvents)
{
    // A writes x; B (unrelated) runs; C reads x: the barrier is set after A and waited before C.
    GraphSpec spec;
    spec.resources = {{.kind = GraphResourceKind::BUFFER, .size = 256, .name = "x"},
                      {.kind = GraphResourceKind::BUFFER, .size = 256, .name = "y"},
                      {.kind = GraphResourceKind::BUFFER, .lifetime = ResourceLifetime::IMPORTED, .size = 256, .name = "out"}};
    spec.passes = {
        {.name = "A", .kind = PassKind::COMPUTE,
         .accesses = {{.resource = 0, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE}}},
        {.name = "B", .kind = PassKind::COMPUTE,
         .accesses = {{.resource = 1, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE}},
         .side_effect = true},
        {.name = "C", .kind = PassKind::COMPUTE,
         .accesses = {{.resource = 0, .mode = AccessMode::READ, .state = ResourceState::COMPUTE_SHADER_STORAGE_READ},
                      {.resource = 2, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE}}},
    };
    {
        const Compiled compiled{spec, QueueSetup::SEPARATE_FAMILIES, {.reordering = false, .split_barriers = true}};
        const CompiledGraph& plan = *compiled.plan;
        ASSERT_EQ(plan.events.size(), 1U);
        EXPECT_EQ(plan.events[0].producer, compiled.position("A"));
        EXPECT_EQ(plan.events[0].consumer, compiled.position("C"));
        EXPECT_EQ(plan.statistics.split_barriers, 1U);
    }
    {
        const Compiled compiled{spec, QueueSetup::SEPARATE_FAMILIES, {.reordering = false, .split_barriers = false}};
        EXPECT_TRUE(compiled.plan->events.empty());
    }
}

TEST(RenderGraphCompileTest, StoresAreChosenByWhatComesLater)
{
    // A depth prepass whose depth is read later (stored) and whose scratch color nobody reads (not stored); the shading pass
    // tests depth without writing it (stores nothing) and renders the imported output (stored).
    GraphSpec spec;
    spec.resources = {{.format = Format::D32_SFLOAT, .name = "depth"},
                      {.name = "scratch"},
                      {.lifetime = ResourceLifetime::IMPORTED, .name = "output"}};
    spec.passes = {
        {.name = "prepass",
         .kind = PassKind::RASTER,
         .accesses = {{.resource = 1, .mode = AccessMode::WRITE, .state = ResourceState::COLOR_ATTACHMENT_WRITE,
                       .attachment = AttachmentRole::COLOR, .range = TextureRange::mip(0)},
                      {.resource = 0, .mode = AccessMode::WRITE, .state = ResourceState::DEPTH_STENCIL_ATTACHMENT_WRITE,
                       .attachment = AttachmentRole::DEPTH_STENCIL, .load = LoadKind::CLEAR, .range = TextureRange::mip(0)}}},
        {.name = "shade",
         .kind = PassKind::RASTER,
         .accesses = {{.resource = 2, .mode = AccessMode::WRITE, .state = ResourceState::COLOR_ATTACHMENT_WRITE,
                       .attachment = AttachmentRole::COLOR, .range = TextureRange::mip(0)},
                      {.resource = 0, .mode = AccessMode::READ, .state = ResourceState::DEPTH_STENCIL_ATTACHMENT_READ,
                       .attachment = AttachmentRole::DEPTH_STENCIL, .load = LoadKind::KEEP, .range = TextureRange::mip(0)}}},
    };
    const Compiled compiled{spec};
    const CompiledGraph& plan = *compiled.plan;
    const auto attachment = [&](std::string_view pass, std::uint32_t resource)
    {
        for (const PlannedAttachment& planned : plan.attachments_of(compiled.position(pass)))
        {
            if (planned.resource == resource)
            {
                return planned;
            }
        }
        ADD_FAILURE() << pass << " has no attachment " << resource;
        return PlannedAttachment{};
    };
    EXPECT_EQ(attachment("prepass", 0).store, StoreOperation::STORE);
    EXPECT_EQ(attachment("prepass", 0).load, LoadOperation::CLEAR);
    EXPECT_EQ(attachment("prepass", 1).store, StoreOperation::DONT_CARE);
    EXPECT_EQ(attachment("prepass", 1).load, LoadOperation::DONT_CARE);
    EXPECT_EQ(attachment("shade", 0).store, StoreOperation::NONE);
    EXPECT_EQ(attachment("shade", 0).load, LoadOperation::LOAD);
    EXPECT_TRUE(attachment("shade", 0).read_only);
    EXPECT_EQ(attachment("shade", 2).store, StoreOperation::STORE);
    // Colors come before the depth attachment.
    EXPECT_EQ(plan.attachments_of(compiled.position("prepass"))[0].role, AttachmentRole::COLOR);
}

TEST(RenderGraphCompileTest, HostPassesRunFirstAndNeedNoBarrier)
{
    GraphSpec spec;
    spec.resources = {{.kind = GraphResourceKind::BUFFER, .size = 256, .location = MemoryLocation::HOST_UPLOAD, .name = "constants"},
                      {.kind = GraphResourceKind::BUFFER, .lifetime = ResourceLifetime::IMPORTED, .size = 256, .name = "out"}};
    spec.passes = {
        {.name = "use", .kind = PassKind::COMPUTE,
         .accesses = {{.resource = 1, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE}}},
    };
    spec.passes.insert(spec.passes.begin(),
                       SpecPass{.name = "upload", .kind = PassKind::HOST,
                                .accesses = {{.resource = 0, .mode = AccessMode::WRITE, .state = ResourceState::HOST_WRITE}}});
    spec.passes[1].accesses.push_back({.resource = 0, .mode = AccessMode::READ, .state = ResourceState::COMPUTE_SHADER_UNIFORM_READ});
    const Compiled compiled{spec};
    const CompiledGraph& plan = *compiled.plan;
    ASSERT_EQ(plan.passes.size(), 2U);
    EXPECT_EQ(plan.passes[0].queue, PassQueue::HOST);
    EXPECT_EQ(plan.passes[0].batch, PlannedPass::NO_BATCH);
    for (const PlannedBarrier& barrier : plan.barriers_before(1))
    {
        EXPECT_NE(barrier.resource, 0U) << "host writes reach the GPU with the submission";
    }
    EXPECT_EQ(plan.resources[0].heap, PlannedResource::NO_HEAP) << "host-visible transients are not placed";
}

TEST(RenderGraphCompileTest, ReorderingStartsOtherQueuesEarly)
{
    // An independent async compute pass declared last moves first with reordering; declaration order without.
    GraphSpec spec = scene_and_post();
    spec.resources.push_back({.kind = GraphResourceKind::BUFFER, .lifetime = ResourceLifetime::IMPORTED, .size = 256, .name = "sim"});
    spec.passes.push_back({.name = "simulate", .kind = PassKind::ASYNC_COMPUTE,
                           .accesses = {{.resource = 2, .mode = AccessMode::WRITE, .state = ResourceState::COMPUTE_SHADER_STORAGE_WRITE}}});
    {
        const Compiled compiled{spec, QueueSetup::SEPARATE_FAMILIES, {.reordering = true}};
        EXPECT_EQ(compiled.position("simulate"), 0U);
    }
    {
        const Compiled compiled{spec, QueueSetup::SEPARATE_FAMILIES, {.reordering = false}};
        EXPECT_EQ(compiled.position("simulate"), 2U);
    }
}

TEST(RenderGraphCompileTest, DumpsNameEveryPassAndResource)
{
    GraphTestDevice device;
    RenderGraph graph{device.device()};
    graph.begin_frame(1);
    (void)declare(graph, scene_and_post());
    (void)graph.compile();
    const std::string mermaid = graph.mermaid();
    const std::string graphviz = graph.graphviz();
    for (const std::string_view name : {"scene", "post", "scene color", "output"})
    {
        EXPECT_NE(mermaid.find(name), std::string::npos) << name;
        EXPECT_NE(graphviz.find(name), std::string::npos) << name;
    }
    EXPECT_TRUE(mermaid.starts_with("flowchart LR"));
    EXPECT_TRUE(graphviz.starts_with("digraph render_graph"));
}

} // namespace
