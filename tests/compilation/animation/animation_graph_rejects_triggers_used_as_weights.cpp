// make_animation_graph() checks the graph while compiling: a trigger parameter used as a blend weight does not compile.
import gfx.animation;

using namespace gfx::animation;

constexpr AnimationGraphDefinition GRAPH = make_animation_graph([](GraphBuilder& graph) {
    const GraphIndex jump = graph.trigger_parameter("jump");
    return graph.blend(graph.clip("idle"), graph.clip("walk"), jump);
});

auto main() -> int
{
    return static_cast<int>(GRAPH.node_count);
}
