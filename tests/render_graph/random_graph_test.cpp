// Random valid graphs (fixed seeds) under every switch and queue setup: the compiled plan must keep what the reference
// scheduler keeps, order every dependency the reference finds, and pass the hazard checker (no unsynchronized access, no
// wrong layout or owner, no aliasing overlap). Graphs with stale reads may contain cycles: the compiler must refuse exactly
// those the reference finds.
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

/// Seeds of the runs (GFX_TEST_SEED overrides the first, to explore).
auto
first_seed() -> std::uint32_t
{
    if (const char* value = std::getenv("GFX_TEST_SEED"); value != nullptr)
    {
        return static_cast<std::uint32_t>(std::strtoul(value, nullptr, 10));
    }
    return 20261223U;
}

/// Compiles and checks @p graphs random graphs with @p options on a device of @p setup; returns how many compiled.
auto
run(QueueSetup setup,
    const RenderGraphOptions& options,
    const RandomGraphSettings& settings,
    std::uint32_t graphs,
    std::uint32_t seed) -> std::uint32_t
{
    std::uint32_t compiled = 0;
    for (std::uint32_t index = 0; index < graphs; ++index)
    {
        std::mt19937 random{seed + index};
        const GraphSpec spec = random_graph(random, settings);
        GraphTestDevice device{setup, true};
        RenderGraph graph{device.device(), {.options = options}};
        graph.begin_frame(1);
        const GraphModel model = declare(graph, spec);
        const Reference expected = reference(model, options.culling);
        SCOPED_TRACE(std::format("seed {} (setup {}, culling {}, reordering {}, aliasing {}, split {}, concurrent {}, async {})", seed + index,
                                 std::to_underlying(setup), options.culling, options.reordering, options.aliasing, options.split_barriers,
                                 options.concurrent_sharing, options.async_compute));
        const CompiledGraph* plan = nullptr;
        try
        {
            plan = &graph.compile();
        }
        catch (const RenderGraphError& error)
        {
            EXPECT_TRUE(expected.cycle || expected.read_before_write) << error.what();
            EXPECT_EQ(error.has(RenderGraphProblem::CYCLE), expected.cycle) << error.what();
            continue;
        }
        EXPECT_FALSE(expected.cycle) << "the reference finds a cycle the compiler accepted";
        EXPECT_FALSE(expected.read_before_write);
        ++compiled;

        // The same passes kept.
        std::vector<bool> kept(model.passes.size(), false);
        std::vector<std::uint32_t> position(model.passes.size(), ~0U);
        for (std::uint32_t at = 0; at < plan->passes.size(); ++at)
        {
            kept[plan->passes[at].declared] = true;
            position[plan->passes[at].declared] = at;
        }
        for (std::uint32_t pass = 0; pass < model.passes.size(); ++pass)
        {
            EXPECT_EQ(kept[pass], expected.kept[pass]) << "pass " << pass << " ('" << spec.passes[pass].name << "')";
        }

        // Every pass reachable from a kept pass through dependencies (whatever passes lie between, kept or culled) after it.
        std::vector<std::vector<std::uint32_t>> successors(model.passes.size());
        for (const auto& [from, to] : expected.edges)
        {
            successors[from].push_back(to);
        }
        for (std::uint32_t from = 0; from < model.passes.size(); ++from)
        {
            if (!kept[from])
            {
                continue;
            }
            std::vector<bool> reached(model.passes.size(), false);
            std::vector<std::uint32_t> work = successors[from];
            while (!work.empty())
            {
                const std::uint32_t to = work.back();
                work.pop_back();
                if (reached[to])
                {
                    continue;
                }
                reached[to] = true;
                if (kept[to])
                {
                    EXPECT_LT(position[from], position[to]) << "passes " << from << " -> " << to;
                }
                work.insert(work.end(), successors[to].begin(), successors[to].end());
            }
        }

        // No hazard.
        if (!testing::Test::HasFailure())
        {
            for (const std::string& problem : check_plan(model, *plan, device))
            {
                ADD_FAILURE() << problem;
            }
        }
        if (testing::Test::HasFailure())
        {
            std::cout << describe_spec(spec) << '\n' << describe_plan(*plan) << '\n';
            return compiled;
        }
    }
    return compiled;
}

/// Random graphs per queue setup and switch combination (128 combinations: 8192 graphs).
constexpr std::uint32_t GRAPHS_PER_CONFIGURATION = 64;

struct Configuration
{
    QueueSetup setup;
    RenderGraphOptions options;
};

auto
configurations() -> std::vector<Configuration>
{
    std::vector<Configuration> list;
    for (const QueueSetup setup : {QueueSetup::GRAPHICS_ONLY, QueueSetup::ONE_FAMILY, QueueSetup::SEPARATE_FAMILIES, QueueSetup::SHARED_FAMILY})
    {
        for (std::uint32_t bits = 0; bits < 32; ++bits)
        {
            RenderGraphOptions options{};
            options.culling = (bits & 1U) == 0;
            options.reordering = (bits & 2U) == 0;
            options.aliasing = (bits & 4U) == 0;
            options.split_barriers = (bits & 8U) != 0;
            options.concurrent_sharing = (bits & 16U) != 0;
            options.async_compute = setup == QueueSetup::ONE_FAMILY && (bits & 1U) != 0 ? AsyncQueuePolicy::ALWAYS : AsyncQueuePolicy::AUTOMATIC;
            options.async_transfer = options.async_compute;
            list.push_back({setup, options});
        }
    }
    return list;
}

TEST(RenderGraphRandomTest, RandomGraphsCompileIntoHazardFreePlansUnderEverySwitch)
{
    std::uint32_t seed = first_seed();
    std::uint32_t total = 0;
    for (const Configuration& configuration : configurations())
    {
        total += run(configuration.setup, configuration.options, {.passes = 14, .history = (seed & 1U) != 0}, GRAPHS_PER_CONFIGURATION, seed);
        seed += GRAPHS_PER_CONFIGURATION;
        if (HasFailure())
        {
            return;
        }
    }
    EXPECT_EQ(total, configurations().size() * GRAPHS_PER_CONFIGURATION);
}

TEST(RenderGraphRandomTest, LargerGraphsWithHistoryStayHazardFree)
{
    std::uint32_t seed = first_seed() + 100000U;
    for (const QueueSetup setup : {QueueSetup::ONE_FAMILY, QueueSetup::SEPARATE_FAMILIES, QueueSetup::SHARED_FAMILY})
    {
        (void)run(setup, {}, {.passes = 60, .history = true}, 100, seed);
        seed += 100;
        if (HasFailure())
        {
            return;
        }
    }
}

TEST(RenderGraphRandomTest, StaleReadsAreOrderedOrRefusedAsCycles)
{
    std::uint32_t seed = first_seed() + 200000U;
    std::uint32_t compiled = 0;
    for (const QueueSetup setup : {QueueSetup::GRAPHICS_ONLY, QueueSetup::SEPARATE_FAMILIES, QueueSetup::SHARED_FAMILY})
    {
        compiled += run(setup, {}, {.passes = 16, .stale_reads = true}, 200, seed);
        seed += 200;
        if (HasFailure())
        {
            return;
        }
    }
    EXPECT_GT(compiled, 0U);
}

} // namespace
