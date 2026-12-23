// Must not compile: only textures are rendered into.
import gfx;
import gfx.render_graph;

void declare(gfx::render_graph::PassBuilder& pass, gfx::render_graph::GraphBuffer buffer)
{
    (void)pass.color_attachment(buffer, 0);
}

auto main() -> int
{
    return 0;
}
