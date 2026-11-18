/// @file graph.cppm
/// @brief Animation graphs (`import gfx.animation.graph;`, re-exported by gfx.animation): definitions built and checked at
///        compile time or at run time (:definition), the checked AnimationGraph shared by characters and each character's
///        AnimationGraphInstance (:graph). Nodes: clips, two-input blends, 1D and 2D blend spaces, layers (masked,
///        override or additive), additive inputs, state machines (crossfade or inertialization) and pose snapshots;
///        float, integer, boolean and trigger parameters; sync groups; event filtering by weight; blended root motion.
export module gfx.animation.graph;

export import :definition;
export import :graph;
