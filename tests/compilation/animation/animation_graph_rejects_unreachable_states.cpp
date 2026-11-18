// make_animation_graph() checks the graph while compiling: a state no transition leads to does not compile.
import gfx.animation;

using namespace gfx::animation;

constexpr AnimationGraphDefinition GRAPH = make_animation_graph([](GraphBuilder& graph) {
    return graph.state_machine("root", {{"idle", graph.clip("idle")}, {"walk", graph.clip("walk")}, {"swim", graph.clip("swim")}},
                               {{.from = "idle", .to = "walk"}, {.from = "walk", .to = "idle"}});
});

auto main() -> int
{
    return static_cast<int>(GRAPH.node_count);
}
