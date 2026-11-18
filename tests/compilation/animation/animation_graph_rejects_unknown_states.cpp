// make_animation_graph() checks the graph while compiling: a transition naming a state the machine lacks does not compile.
import gfx.animation;

using namespace gfx::animation;

constexpr AnimationGraphDefinition GRAPH = make_animation_graph([](GraphBuilder& graph) {
    return graph.state_machine("root", {{"idle", graph.clip("idle")}, {"walk", graph.clip("walk")}},
                               {{.from = "idle", .to = "walk"}, {.from = "walk", .to = "jump"}});
});

auto main() -> int
{
    return static_cast<int>(GRAPH.node_count);
}
