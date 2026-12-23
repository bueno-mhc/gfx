// Must not compile: a compute pass records compute work, so its execute callable cannot take rendering commands.
import gfx;
import gfx.render_graph;

void declare(gfx::render_graph::RenderGraph& graph)
{
    graph.add_compute_pass("blur", [](gfx::render_graph::PassBuilder&) {},
                           [](gfx::render_graph::PassContext&, gfx::RenderingCommands&) {});
}

auto main() -> int
{
    return 0;
}
