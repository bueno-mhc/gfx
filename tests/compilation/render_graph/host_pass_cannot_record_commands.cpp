// Must not compile: a host pass runs on the CPU at record time and has no command recorder.
import gfx;
import gfx.render_graph;

void declare(gfx::render_graph::RenderGraph& graph)
{
    graph.add_host_pass("upload", [](gfx::render_graph::PassBuilder&) {},
                        [](gfx::render_graph::PassContext&, gfx::ComputeRecorder&) {});
}

auto main() -> int
{
    return 0;
}
