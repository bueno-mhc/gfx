/// @file assimp_scene.hpp
/// @brief A std-free interface to the assimp reader (assimp_scene.cpp, a plain translation unit: assimp's C++ headers
///        cannot share a unit with `import std`). The scene assimp reads is reported to a Visitor: nodes parents first,
///        meshes (triangles; streams as float arrays), their bones and morph targets, animations and their channels with
///        times in seconds. Every pointer is valid during the call that passes it only.
#pragma once

namespace gfx::animation::assimp_scene
{

/// Sizes.
using Size = decltype(sizeof(0));

/// "No parent".
inline constexpr unsigned int NO_PARENT = 0xFFFFFFFFU;

/// A string of @p size bytes (not terminated).
struct Text
{
    const char* data = nullptr; ///< Its bytes.
    Size size = 0;              ///< Their count.
};

/// A node's transform relative to its parent.
struct Transform
{
    float translation[3] = {0.0F, 0.0F, 0.0F}; ///< x, y, z.
    float rotation[4] = {0.0F, 0.0F, 0.0F, 1.0F}; ///< Unit quaternion x, y, z, w.
    float scale[3] = {1.0F, 1.0F, 1.0F};         ///< x, y, z.
};

/// The top three rows of a 4x4 matrix (column vectors).
struct Matrix
{
    float rows[3][4] = {{1.0F, 0.0F, 0.0F, 0.0F}, {0.0F, 1.0F, 0.0F, 0.0F}, {0.0F, 0.0F, 1.0F, 0.0F}}; ///< Row by row.
};

/// A mesh: triangles over vertices with streams of three floats per vertex.
struct Mesh
{
    Text name{};                           ///< As the source names it.
    unsigned int vertex_count = 0;         ///< Its vertices.
    const float* positions = nullptr;      ///< x, y, z per vertex.
    const float* normals = nullptr;        ///< x, y, z per vertex, or null.
    const float* tangents = nullptr;       ///< x, y, z per vertex, or null.
    const float* bitangents = nullptr;     ///< x, y, z per vertex, or null (with tangents).
    const float* uvs = nullptr;            ///< u, v, w per vertex of the first set (top-left origin), or null.
    unsigned int index_count = 0;          ///< Three per triangle.
    const unsigned int* indices = nullptr; ///< Its triangles.
};

/// A bone of a mesh: the node it follows (by name), the matrix from the mesh's space to the bone's, and its weights.
struct Bone
{
    Text name{};                            ///< The node's name.
    Matrix offset{};                        ///< Mesh space to bone space (inverse bind matrix).
    unsigned int weight_count = 0;          ///< Vertices it moves.
    const unsigned int* vertices = nullptr; ///< weight_count vertex indices.
    const float* weights = nullptr;         ///< weight_count weights.
};

/// A morph target of a mesh: absolute positions (and normals, tangents) per vertex.
struct MorphTarget
{
    Text name{};                      ///< As the source names it.
    const float* positions = nullptr; ///< x, y, z per vertex of the mesh.
    const float* normals = nullptr;   ///< x, y, z per vertex, or null.
    const float* tangents = nullptr;  ///< x, y, z per vertex, or null.
};

/// What a channel animates.
enum class ChannelKind : unsigned char
{
    TRANSLATION,   ///< Three floats per key.
    ROTATION,      ///< Four floats per key: x, y, z, w.
    SCALE,         ///< Three floats per key.
    MORPH_WEIGHTS, ///< One float per morph target of the node's meshes per key.
};

/// A channel: one property of one node over time.
struct Channel
{
    Text node{};                     ///< The node's name.
    ChannelKind kind = ChannelKind::TRANSLATION; ///< What it animates.
    bool step = false;               ///< Every key holds its value until the next (else linear).
    unsigned int key_count = 0;      ///< Its keys.
    unsigned int components = 0;     ///< Floats per key.
    const double* times = nullptr;   ///< key_count times in seconds.
    const float* values = nullptr;   ///< key_count × components values.
};

/// Receives the scene.
class Visitor
{
public:
    virtual ~Visitor() = default;

    /// The node @p index (parents reported first) named @p name, child of @p parent (NO_PARENT for the root).
    virtual void node(unsigned int index,
                      Text name,
                      unsigned int parent,
                      const Transform& local) = 0;

    /// Node @p node carries mesh @p mesh (reported before).
    virtual void node_mesh(unsigned int node,
                           unsigned int mesh) = 0;

    /// Mesh @p index.
    virtual void mesh(unsigned int index,
                      const Mesh& mesh) = 0;

    /// A bone of mesh @p mesh.
    virtual void bone(unsigned int mesh,
                      const Bone& bone) = 0;

    /// A morph target of mesh @p mesh.
    virtual void morph_target(unsigned int mesh,
                              const MorphTarget& target) = 0;

    /// Animation @p index named @p name, @p duration seconds long.
    virtual void animation(unsigned int index,
                           Text name,
                           double duration) = 0;

    /// A channel of animation @p animation.
    virtual void channel(unsigned int animation,
                         const Channel& channel) = 0;
};

/// What to read.
struct Source
{
    Text path{};                         ///< The file's path: assimp chooses its reader by the extension, then the contents;
                                         ///< files it names are opened next to it.
    const unsigned char* bytes = nullptr; ///< The file's contents.
    Size size = 0;                        ///< Their count.
};

/// Reads @p source with assimp (triangulated, identical vertices joined, points and lines dropped, UVs with a top-left
/// origin, no dummy skeleton mesh, FBX pivots folded and centimeters converted) and reports it to @p visitor (whose
/// exceptions propagate). On failure returns false with assimp's message in @p error (at most @p error_capacity bytes with
/// the terminator).
bool read(const Source& source,
          Visitor& visitor,
          char* error,
          Size error_capacity);

/// Writes the extensions assimp reads ("*.3ds;*.bvh;…") into @p buffer (at most @p capacity bytes with the terminator).
void extension_list(char* buffer,
                    Size capacity);

} // namespace gfx::animation::assimp_scene
