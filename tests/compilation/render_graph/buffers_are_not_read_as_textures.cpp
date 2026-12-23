// Must not compile: a graph buffer is not a texture, and has no mip levels or layers to read.
import gfx;
import gfx.render_graph;

void declare(gfx::render_graph::PassBuilder& pass, gfx::render_graph::GraphBuffer buffer)
{
    pass.read(buffer, gfx::ResourceState::COMPUTE_SHADER_STORAGE_READ, gfx::render_graph::TextureRange::mip(0));
}

auto main() -> int
{
    return 0;
}
