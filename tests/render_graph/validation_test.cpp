// The render graph refuses declarations it cannot compile: every problem is reported, naming its pass and its resource,
// in one RenderGraphError thrown by compile().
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

/// A graph on a fresh device, frame 1 begun.
struct Frame
{
    GraphTestDevice device;
    RenderGraph graph;

    explicit Frame(QueueSetup setup = QueueSetup::SEPARATE_FAMILIES,
                   RenderGraphOptions options = {})
        : device{setup}
        , graph{device.device(), {.options = options}}
    {
        graph.begin_frame(1);
    }

    /// The error compile() throws (fails the test when it throws none).
    auto error() -> std::optional<RenderGraphError>
    {
        try
        {
            (void)graph.compile();
        }
        catch (const RenderGraphError& error)
        {
            return error;
        }
        ADD_FAILURE() << "compile() threw no RenderGraphError";
        return std::nullopt;
    }
};

/// Whether @p error reports @p problem for pass @p pass and resource @p resource, with both named in its message.
auto
reports(const RenderGraphError& error,
        RenderGraphProblem problem,
        std::string_view pass,
        std::string_view resource) -> testing::AssertionResult
{
    for (const GraphIssue& issue : error.issues())
    {
        if (issue.problem == problem && issue.pass == pass && issue.resource == resource)
        {
            if (!pass.empty() && issue.message.find(pass) == std::string::npos)
            {
                return testing::AssertionFailure() << "the message does not name pass '" << pass << "': " << issue.message;
            }
            if (!resource.empty() && issue.message.find(resource) == std::string::npos)
            {
                return testing::AssertionFailure() << "the message does not name '" << resource << "': " << issue.message;
            }
            if (std::string_view{error.what()}.find(issue.message) == std::string_view::npos)
            {
                return testing::AssertionFailure() << "what() does not hold the message";
            }
            return testing::AssertionSuccess();
        }
    }
    return testing::AssertionFailure() << "no " << to_string(problem) << " for pass '" << pass << "' and '" << resource << "' in:\n"
                                       << error.what();
}

auto
color(std::string_view name) -> GraphTextureDescription
{
    return {.format = Format::R8G8B8A8_UNORM, .size = TextureSize::absolute(32, 32), .debug_name = name};
}

void
nothing(PassContext&, ComputeRecorder&)
{
}

TEST(RenderGraphValidationTest, ReadingWhatNoPassWroteIsRefused)
{
    Frame frame;
    const GraphTexture texture = frame.graph.create_texture(color("never written"));
    frame.graph.add_compute_pass("reader", [&](PassBuilder& pass)
                                 {
                                     pass.read(texture, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                                     pass.side_effect();
                                 },
                                 nothing);
    const auto error = frame.error();
    ASSERT_TRUE(error);
    EXPECT_TRUE(reports(*error, RenderGraphProblem::READ_BEFORE_WRITE, "reader", "never written"));
    EXPECT_EQ(error->subsystem(), RenderGraphSubsystem::COMPILATION);
    EXPECT_FALSE(error->suggestion().empty());
}

TEST(RenderGraphValidationTest, ACycleThroughAStaleReadIsRefused)
{
    // A writes t (v1). B overwrites t (v2) and writes x. C reads t at v1 (before B) and x (after B): a cycle B → C → B.
    Frame frame;
    GraphTexture t = frame.graph.create_texture(color("t"));
    GraphBuffer x = frame.graph.create_buffer({.size = 256, .debug_name = "x"});
    GraphTexture t1{};
    frame.graph.add_compute_pass("A", [&](PassBuilder& pass) { t1 = pass.write(t, ResourceState::COMPUTE_SHADER_STORAGE_WRITE); }, nothing);
    frame.graph.add_compute_pass("B", [&](PassBuilder& pass)
                                 {
                                     (void)pass.write(t1, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                                     x = pass.write(x, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                                 },
                                 nothing);
    frame.graph.add_compute_pass("C", [&](PassBuilder& pass)
                                 {
                                     pass.read(t1, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                                     pass.read(x, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                                     pass.side_effect();
                                 },
                                 nothing);
    const auto error = frame.error();
    ASSERT_TRUE(error);
    ASSERT_TRUE(error->has(RenderGraphProblem::CYCLE));
    const auto cycle = std::ranges::find_if(error->issues(), [](const GraphIssue& issue) { return issue.problem == RenderGraphProblem::CYCLE; });
    EXPECT_NE(cycle->message.find("'B'"), std::string::npos) << cycle->message;
    EXPECT_NE(cycle->message.find("'C'"), std::string::npos) << cycle->message;
}

TEST(RenderGraphValidationTest, AStaleReadWithoutACycleRunsBeforeTheOverwrite)
{
    // A writes t (v1); B overwrites t (v2); C, declared after B, reads v1: C must run before B.
    Frame frame;
    GraphTexture t = frame.graph.create_texture(color("t"));
    GraphTexture t1{};
    frame.graph.add_compute_pass("A", [&](PassBuilder& pass) { t1 = pass.write(t, ResourceState::COMPUTE_SHADER_STORAGE_WRITE); }, nothing);
    frame.graph.add_compute_pass("B", [&](PassBuilder& pass)
                                 {
                                     (void)pass.write(t1, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                                     pass.side_effect();
                                 },
                                 nothing);
    frame.graph.add_compute_pass("C", [&](PassBuilder& pass)
                                 {
                                     pass.read(t1, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                                     pass.side_effect();
                                 },
                                 nothing);
    const CompiledGraph& plan = frame.graph.compile();
    ASSERT_EQ(plan.passes.size(), 3U);
    EXPECT_EQ(plan.passes[0].name, "A");
    EXPECT_EQ(plan.passes[1].name, "C");
    EXPECT_EQ(plan.passes[2].name, "B");
}

TEST(RenderGraphValidationTest, AccessesOfOnePassToTheSameSubresourcesMustAgree)
{
    Frame frame;
    GraphTexture texture = frame.graph.create_texture(color("shared"));
    frame.graph.add_compute_pass("make", [&](PassBuilder& pass) { texture = pass.write(texture, ResourceState::COMPUTE_SHADER_STORAGE_WRITE); },
                                 nothing);
    frame.graph.add_compute_pass("both", [&](PassBuilder& pass)
                                 {
                                     pass.read(texture, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                                     (void)pass.write(texture, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                                     pass.side_effect();
                                 },
                                 nothing);
    const auto error = frame.error();
    ASSERT_TRUE(error);
    EXPECT_TRUE(reports(*error, RenderGraphProblem::CONFLICTING_ACCESS, "both", "shared"));
}

TEST(RenderGraphValidationTest, WritingAnOldVersionIsRefused)
{
    Frame frame;
    const GraphBuffer buffer = frame.graph.create_buffer({.size = 256, .debug_name = "counter"});
    frame.graph.add_compute_pass("first", [&](PassBuilder& pass) { (void)pass.write(buffer, ResourceState::COMPUTE_SHADER_STORAGE_WRITE); }, nothing);
    frame.graph.add_compute_pass("second", [&](PassBuilder& pass)
                                 {
                                     (void)pass.write(buffer, ResourceState::COMPUTE_SHADER_STORAGE_WRITE); // version 0 again
                                     pass.side_effect();
                                 },
                                 nothing);
    const auto error = frame.error();
    ASSERT_TRUE(error);
    EXPECT_TRUE(reports(*error, RenderGraphProblem::CONFLICTING_WRITE, "second", "counter"));
}

TEST(RenderGraphValidationTest, StatesMustFitTheAccessAndTheResource)
{
    Frame frame;
    GraphTexture texture = frame.graph.create_texture(color("image"));
    GraphBuffer buffer = frame.graph.create_buffer({.size = 256, .debug_name = "data"});
    frame.graph.add_compute_pass("wrong", [&](PassBuilder& pass)
                                 {
                                     texture = pass.write(texture, ResourceState::COMPUTE_SHADER_SAMPLED_READ); // a read state written
                                     (void)pass.write(buffer, ResourceState::COLOR_ATTACHMENT_WRITE);           // an image state on a buffer
                                     pass.side_effect();
                                 },
                                 nothing);
    const auto error = frame.error();
    ASSERT_TRUE(error);
    EXPECT_TRUE(reports(*error, RenderGraphProblem::INVALID_STATE, "wrong", "image"));
    EXPECT_TRUE(reports(*error, RenderGraphProblem::INVALID_STATE, "wrong", "data"));
}

TEST(RenderGraphValidationTest, StagesTheQueueCannotRunAreRefused)
{
    // An asynchronous compute pass (compute queue of its own family) reading in a fragment shader stage.
    Frame frame{QueueSetup::SEPARATE_FAMILIES, {.async_compute = AsyncQueuePolicy::ALWAYS}};
    GraphTexture texture = frame.graph.create_texture(color("shadow"));
    frame.graph.add_compute_pass("make", [&](PassBuilder& pass) { texture = pass.write(texture, ResourceState::COMPUTE_SHADER_STORAGE_WRITE); },
                                 nothing);
    frame.graph.add_async_compute_pass("async", [&](PassBuilder& pass)
                                       {
                                           pass.read(texture, ResourceState::FRAGMENT_SHADER_SAMPLED_READ);
                                           pass.side_effect();
                                       },
                                       nothing);
    const auto error = frame.error();
    ASSERT_TRUE(error);
    EXPECT_TRUE(reports(*error, RenderGraphProblem::STAGE_MISMATCH, "async", "shadow"));
}

TEST(RenderGraphValidationTest, AttachmentsNeedFittingFormats)
{
    Frame frame;
    GraphTexture depth = frame.graph.create_texture({.format = Format::D32_SFLOAT, .size = TextureSize::absolute(32, 32), .debug_name = "depth"});
    GraphTexture rgba = frame.graph.create_texture(color("rgba"));
    frame.graph.add_raster_pass("draw", [&](PassBuilder& pass)
                                {
                                    (void)pass.color_attachment(depth, 0);
                                    (void)pass.depth_attachment(rgba, Load::clear_depth(0.0F));
                                    pass.side_effect();
                                },
                                [](PassContext&, RenderingCommands&) {});
    const auto error = frame.error();
    ASSERT_TRUE(error);
    EXPECT_TRUE(reports(*error, RenderGraphProblem::FORMAT_MISMATCH, "draw", "depth"));
    EXPECT_TRUE(reports(*error, RenderGraphProblem::FORMAT_MISMATCH, "draw", "rgba"));
}

TEST(RenderGraphValidationTest, ImportedResourcesMustAllowTheirUsage)
{
    Frame frame;
    const GraphTexture texture = frame.graph.import_texture({.image = TestHandles::make<ImageTag>(1),
                                                             .format = Format::R8G8B8A8_UNORM,
                                                             .extent = {.width = 32, .height = 32, .depth = 1},
                                                             .usage = ImageUsage::SAMPLED,
                                                             .debug_name = "sampled only"});
    frame.graph.add_raster_pass("draw", [&](PassBuilder& pass) { (void)pass.color_attachment(texture, 0); },
                                [](PassContext&, RenderingCommands&) {});
    const auto error = frame.error();
    ASSERT_TRUE(error);
    EXPECT_TRUE(reports(*error, RenderGraphProblem::USAGE_MISMATCH, "", "sampled only"));
}

TEST(RenderGraphValidationTest, RangesMustNameSubresourcesTheResourceHas)
{
    Frame frame;
    GraphTexture texture = frame.graph.create_texture({.format = Format::R8G8B8A8_UNORM, .size = TextureSize::absolute(32, 32), .mip_level_count = 2,
                                                       .debug_name = "two levels"});
    GraphBuffer buffer = frame.graph.create_buffer({.size = 256, .debug_name = "small"});
    frame.graph.add_compute_pass("past the end", [&](PassBuilder& pass)
                                 {
                                     (void)pass.write(texture, ResourceState::COMPUTE_SHADER_STORAGE_WRITE, TextureRange::mip(3));
                                     (void)pass.write(buffer, ResourceState::COMPUTE_SHADER_STORAGE_WRITE, {.offset = 128, .size = 256});
                                     pass.side_effect();
                                 },
                                 nothing);
    const auto error = frame.error();
    ASSERT_TRUE(error);
    EXPECT_TRUE(reports(*error, RenderGraphProblem::INVALID_SUBRESOURCE, "past the end", "two levels"));
    EXPECT_TRUE(reports(*error, RenderGraphProblem::INVALID_SUBRESOURCE, "past the end", "small"));
}

TEST(RenderGraphValidationTest, DescriptionsThatMakeNoResourceAreRefused)
{
    Frame frame;
    GraphTexture texture = frame.graph.create_texture({.format = Format::UNDEFINED, .debug_name = "formless"});
    GraphBuffer buffer = frame.graph.create_buffer({.size = 0, .debug_name = "empty"});
    frame.graph.add_compute_pass("use", [&](PassBuilder& pass)
                                 {
                                     (void)pass.write(texture, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                                     (void)pass.write(buffer, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                                     pass.side_effect();
                                 },
                                 nothing);
    const auto error = frame.error();
    ASSERT_TRUE(error);
    EXPECT_TRUE(reports(*error, RenderGraphProblem::INVALID_DESCRIPTION, "", "formless"));
    EXPECT_TRUE(reports(*error, RenderGraphProblem::INVALID_DESCRIPTION, "", "empty"));
}

TEST(RenderGraphValidationTest, HandlesThisFrameDidNotIssueAreRefused)
{
    Frame frame;
    frame.graph.add_compute_pass("stranger", [&](PassBuilder& pass)
                                 {
                                     pass.read(GraphTexture{}, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                                     pass.read(TestHandles::graph<GraphBufferTag>(42, 0), ResourceState::COMPUTE_SHADER_STORAGE_READ);
                                     pass.side_effect();
                                 },
                                 nothing);
    const auto error = frame.error();
    ASSERT_TRUE(error);
    EXPECT_EQ(std::ranges::count_if(error->issues(), [](const GraphIssue& issue) { return issue.problem == RenderGraphProblem::INVALID_HANDLE; }), 2);
    EXPECT_TRUE(reports(*error, RenderGraphProblem::INVALID_HANDLE, "stranger", ""));
}

TEST(RenderGraphValidationTest, HostPassesCannotReadWhatTheGpuWritesInTheFrame)
{
    Frame frame;
    GraphBuffer buffer = frame.graph.create_buffer({.size = 256, .location = MemoryLocation::HOST_READBACK, .debug_name = "readback"});
    frame.graph.add_compute_pass("write", [&](PassBuilder& pass) { buffer = pass.write(buffer, ResourceState::COMPUTE_SHADER_STORAGE_WRITE); },
                                 nothing);
    frame.graph.add_host_pass("read", [&](PassBuilder& pass) { pass.read(buffer, ResourceState::HOST_READ); }, [](PassContext&) {});
    const auto error = frame.error();
    ASSERT_TRUE(error);
    EXPECT_TRUE(reports(*error, RenderGraphProblem::HOST_READ_OF_GPU_WRITE, "read", ""));
}

TEST(RenderGraphValidationTest, RasterPassesNeedAnAttachment)
{
    Frame frame;
    GraphBuffer buffer = frame.graph.create_buffer({.size = 256, .debug_name = "vertices"});
    frame.graph.add_compute_pass("make", [&](PassBuilder& pass) { buffer = pass.write(buffer, ResourceState::COMPUTE_SHADER_STORAGE_WRITE); }, nothing);
    frame.graph.add_raster_pass("draw nowhere", [&](PassBuilder& pass)
                                {
                                    pass.read(buffer, ResourceState::VERTEX_BUFFER);
                                    pass.side_effect();
                                },
                                [](PassContext&, RenderingCommands&) {});
    const auto error = frame.error();
    ASSERT_TRUE(error);
    EXPECT_TRUE(reports(*error, RenderGraphProblem::MISSING_ATTACHMENT, "draw nowhere", ""));
}

TEST(RenderGraphValidationTest, HistoryResourcesMustBeWrittenAndTheirPreviousVersionIsReadOnly)
{
    Frame frame;
    const History<GraphTexture> history = frame.graph.history_texture("accumulation", color("accumulation"));
    frame.graph.add_compute_pass("misuse", [&](PassBuilder& pass)
                                 {
                                     (void)pass.write(history.previous, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                                     pass.side_effect();
                                 },
                                 nothing);
    const auto error = frame.error();
    ASSERT_TRUE(error);
    EXPECT_TRUE(reports(*error, RenderGraphProblem::INVALID_STATE, "misuse", "accumulation"));
    EXPECT_TRUE(reports(*error, RenderGraphProblem::HISTORY_NOT_WRITTEN, "", "accumulation"));
}

TEST(RenderGraphValidationTest, EveryProblemOfAFrameIsReportedAtOnce)
{
    Frame frame;
    const GraphTexture never = frame.graph.create_texture(color("never written"));
    GraphTexture formless = frame.graph.create_texture({.format = Format::UNDEFINED, .debug_name = "formless"});
    frame.graph.add_compute_pass("one", [&](PassBuilder& pass)
                                 {
                                     pass.read(never, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                                     (void)pass.write(formless, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                                     pass.side_effect();
                                 },
                                 nothing);
    const auto error = frame.error();
    ASSERT_TRUE(error);
    EXPECT_GE(error->issues().size(), 2U);
    EXPECT_NE(std::string_view{error->what()}.find("problems:"), std::string_view::npos);
}

TEST(RenderGraphValidationTest, FramesGoForwardAndPassesNeedAFrame)
{
    GraphTestDevice device;
    RenderGraph graph{device.device()};
    EXPECT_THROW(graph.add_compute_pass("early", [](PassBuilder&) {}, nothing), InvalidUsageError);
    graph.begin_frame(3);
    EXPECT_THROW(graph.begin_frame(3), InvalidUsageError);
    EXPECT_THROW(graph.begin_frame(2), InvalidUsageError);
    EXPECT_THROW((void)graph.compiled(), InvalidUsageError);
    EXPECT_THROW((RenderGraph{device.device(), {.frames_in_flight = 0}}), InvalidUsageError);
}

} // namespace
