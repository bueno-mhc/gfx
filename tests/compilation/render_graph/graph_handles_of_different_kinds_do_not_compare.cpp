// Must not compile: graph textures and graph buffers are handles of different kinds.
import gfx;
import gfx.render_graph;

auto same(gfx::render_graph::GraphTexture texture, gfx::render_graph::GraphBuffer buffer) -> bool
{
    return texture == buffer;
}

auto main() -> int
{
    return 0;
}
