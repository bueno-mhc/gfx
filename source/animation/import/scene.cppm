/// @file scene.cppm
/// @brief The importers' intermediate representation: every importer (glTF, FBX, OBJ, assimp, plugins) fills an
///        ImportedScene and the asset compiler never sees a source format. Nodes with their local transforms and
///        parents, skins (joint nodes and inverse bind matrices), meshes of primitives (vertex streams with any number of
///        influences, morph targets), and clips of channels (a node's translation, rotation, scale or morph weights over
///        time). Units and axes are already the engine's (right-handed, +Y up, meters) except for ImportedScene::unit_scale,
///        which the compiler applies with the settings' scale.
export module gfx.animation.import:scene;

import std;
import gfx.core.math;
import gfx.core.types;
import gfx.animation;

export namespace gfx::animation
{

/// @brief "No node", "no mesh", "no skin".
inline constexpr std::uint32_t NO_IMPORTED_INDEX = 0xFFFFFFFFU;

/// @brief A node of the source's hierarchy.
struct ImportedNode
{
    std::string name{};                       ///< As the source names it (may be empty or repeated).
    std::uint32_t parent = NO_IMPORTED_INDEX; ///< Its parent node.
    JointTransform local{};                   ///< Its transform relative to its parent.
    std::uint32_t mesh = NO_IMPORTED_INDEX;   ///< The mesh it carries.
    std::uint32_t skin = NO_IMPORTED_INDEX;   ///< The skin its mesh is bound with.
};

/// @brief A skin: the nodes of its palette and their inverse bind matrices.
struct ImportedSkin
{
    std::string name{};                      ///< As the source names it.
    std::vector<std::uint32_t> joints{};     ///< Nodes, palette order.
    std::vector<AffineMatrix> inverse_bind{}; ///< One per joint (the identity when the source has none).
};

/// @brief A morph target's dense deltas.
struct ImportedMorphTarget
{
    std::string name{};               ///< As the source names it.
    std::vector<Vector3> positions{}; ///< One per vertex.
    std::vector<Vector3> normals{};   ///< One per vertex, or none.
    std::vector<Vector3> tangents{};  ///< One per vertex, or none.
};

/// @brief A primitive: triangles of vertices with streams of one entry per vertex.
struct ImportedPrimitive
{
    std::vector<Vector3> positions{};               ///< Vertex positions.
    std::vector<Vector3> normals{};                 ///< One per vertex, or none (the compiler computes them).
    std::vector<Vector4> tangents{};                ///< One per vertex (w: handedness), or none.
    std::vector<Vector2> uvs{};                     ///< One per vertex, or none.
    std::vector<std::uint32_t> indices{};           ///< Triangles.
    std::uint32_t influences = 0;                   ///< Joints per vertex in joints/weights (any number; 0: static).
    std::vector<std::uint32_t> joints{};            ///< influences per vertex: palette indices of the node's skin.
    std::vector<float> weights{};                   ///< influences per vertex.
    std::vector<ImportedMorphTarget> morph_targets{}; ///< Its morph targets.
};

/// @brief A mesh: its primitives.
struct ImportedMesh
{
    std::string name{};                          ///< As the source names it.
    std::vector<ImportedPrimitive> primitives{}; ///< At least one.
};

/// @brief A channel of a clip: one property of one node over time.
struct ImportedChannel
{
    std::uint32_t node = 0;                              ///< The node animated.
    TrackTarget target = TrackTarget::TRANSLATION;       ///< TRANSLATION, ROTATION, SCALE or MORPH_WEIGHT.
    Interpolation interpolation = Interpolation::LINEAR; ///< As the source keys them.
    std::uint32_t components = 3;                        ///< Floats per key value (morph weights: one per target).
    std::vector<float> times{};                          ///< Seconds, increasing.
    std::vector<float> values{};                         ///< components per key (×3 with tangents for CUBIC_SPLINE).
};

/// @brief A clip: channels over a duration.
struct ImportedClip
{
    std::string name{};                    ///< As the source names it.
    float duration = 0.0F;                 ///< Seconds (0: the last key's time).
    std::vector<ImportedChannel> channels{}; ///< Its channels.
};

/// @brief What an importer read.
struct ImportedScene
{
    std::string source{};                 ///< The path or name it was read from.
    std::string format{};                 ///< "glTF", "FBX", "OBJ", "BVH", "Collada"... or a plugin's name.
    float unit_scale = 1.0F;              ///< Meters per source unit not yet applied (BVH: its own units).
    std::vector<ImportedNode> nodes{};    ///< Parents before or after children: any order.
    std::vector<ImportedSkin> skins{};    ///< Skins.
    std::vector<ImportedMesh> meshes{};   ///< Meshes.
    std::vector<ImportedClip> clips{};    ///< Clips.
    std::vector<std::string> warnings{};  ///< What the importer skipped or substituted.
};

} // namespace gfx::animation
