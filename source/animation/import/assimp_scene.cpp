// The assimp reader behind assimp_scene.hpp (a plain translation unit: assimp's C++ headers cannot share a unit with
// `import std`). The source file is served from memory and the files it names (a glTF's buffers, an OBJ's materials) from
// the disk next to it; the scene is walked once and reported to the visitor.
#include "assimp_scene.hpp"

#include <assimp/DefaultIOSystem.h>
#include <assimp/IOSystem.hpp>
#include <assimp/Importer.hpp>
#include <assimp/MemoryIOWrapper.h>
#include <assimp/config.h>
#include <assimp/postprocess.h>
#include <assimp/scene.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace gfx::animation::assimp_scene
{

namespace
{

static_assert(sizeof(aiVector3D) == 3 * sizeof(float), "assimp is built in single precision");

/// Serves the source from memory and every other file from the disk.
class SourceIoSystem final : public Assimp::IOSystem
{
public:
    SourceIoSystem(std::string path,
                   const unsigned char* bytes,
                   Size size)
        : m_path{std::move(path)}
        , m_bytes{bytes}
        , m_size{size}
    {
    }

    bool Exists(const char* file) const override
    {
        return is_source(file) || m_disk.Exists(file);
    }

    char getOsSeparator() const override
    {
        return m_disk.getOsSeparator();
    }

    Assimp::IOStream* Open(const char* file,
                           const char* mode) override
    {
        // The source from its bytes; anything else from the disk.
        if (is_source(file))
        {
            return new Assimp::MemoryIOStream{m_bytes, m_size, false};
        }
        return m_disk.Open(file, mode);
    }

    void Close(Assimp::IOStream* stream) override
    {
        delete stream;
    }

    bool ComparePaths(const char* one,
                      const char* second) const override
    {
        return std::string_view{one} == std::string_view{second} || m_disk.ComparePaths(one, second);
    }

private:
    bool is_source(const char* file) const
    {
        return file != nullptr && (m_path == file || m_disk.ComparePaths(file, m_path.c_str()));
    }

    std::string m_path{};
    const unsigned char* m_bytes = nullptr;
    Size m_size = 0;
    mutable Assimp::DefaultIOSystem m_disk{};
};

auto
text_of(const aiString& value) -> Text
{
    return {.data = value.data, .size = value.length};
}

/// Copies @p message into @p error, cut to fit.
void
write_error(std::string_view message,
            char* error,
            Size capacity)
{
    if (error == nullptr || capacity == 0)
    {
        return;
    }
    const Size count = std::min<Size>(message.size(), capacity - 1);
    std::memcpy(error, message.data(), count);
    error[count] = '\0';
}

/// Walks a scene once.
class Walker
{
public:
    Walker(const aiScene& scene,
           Visitor& visitor)
        : m_scene{scene}
        , m_visitor{visitor}
    {
    }

    void walk()
    {
        // Meshes first: nodes name them.
        for (unsigned int index = 0; index < m_scene.mNumMeshes; ++index)
        {
            report_mesh(index, *m_scene.mMeshes[index]);
        }

        // Nodes depth first, parents before their children.
        std::vector<std::pair<const aiNode*, unsigned int>> stack;
        if (m_scene.mRootNode != nullptr)
        {
            stack.emplace_back(m_scene.mRootNode, NO_PARENT);
        }
        unsigned int next = 0;
        while (!stack.empty())
        {
            const auto [node, parent] = stack.back();
            stack.pop_back();
            const unsigned int index = next++;
            m_node_names.try_emplace(std::string{node->mName.C_Str()}, node);
            aiVector3D scale;
            aiQuaternion rotation;
            aiVector3D translation;
            node->mTransformation.Decompose(scale, rotation, translation);
            const Transform local{.translation = {translation.x, translation.y, translation.z},
                                  .rotation = {rotation.x, rotation.y, rotation.z, rotation.w},
                                  .scale = {scale.x, scale.y, scale.z}};
            m_visitor.node(index, text_of(node->mName), parent, local);
            for (unsigned int mesh = 0; mesh < node->mNumMeshes; ++mesh)
            {
                m_visitor.node_mesh(index, node->mMeshes[mesh]);
            }
            for (unsigned int child = node->mNumChildren; child > 0; --child)
            {
                stack.emplace_back(node->mChildren[child - 1], index);
            }
        }

        // Animations.
        for (unsigned int index = 0; index < m_scene.mNumAnimations; ++index)
        {
            report_animation(index, *m_scene.mAnimations[index]);
        }
    }

private:
    void report_mesh(unsigned int index,
                     const aiMesh& mesh)
    {
        // Triangles only (points and lines were dropped, polygons triangulated).
        std::vector<unsigned int> indices;
        indices.reserve(static_cast<std::size_t>(mesh.mNumFaces) * 3);
        for (unsigned int face = 0; face < mesh.mNumFaces; ++face)
        {
            if (mesh.mFaces[face].mNumIndices == 3)
            {
                indices.insert(indices.end(), mesh.mFaces[face].mIndices, mesh.mFaces[face].mIndices + 3);
            }
        }
        const auto floats = [](const aiVector3D* vectors) { return vectors != nullptr ? &vectors[0].x : nullptr; };
        const Mesh reported{.name = text_of(mesh.mName),
                            .vertex_count = mesh.mNumVertices,
                            .positions = floats(mesh.mVertices),
                            .normals = floats(mesh.mNormals),
                            .tangents = mesh.mBitangents != nullptr ? floats(mesh.mTangents) : nullptr,
                            .bitangents = mesh.mTangents != nullptr ? floats(mesh.mBitangents) : nullptr,
                            .uvs = floats(mesh.mTextureCoords[0]),
                            .index_count = static_cast<unsigned int>(indices.size()),
                            .indices = indices.data()};
        m_visitor.mesh(index, reported);

        // Bones: their weights split into two arrays.
        std::vector<unsigned int> vertices;
        std::vector<float> weights;
        for (unsigned int bone_index = 0; bone_index < mesh.mNumBones; ++bone_index)
        {
            const aiBone& bone = *mesh.mBones[bone_index];
            vertices.clear();
            weights.clear();
            for (unsigned int weight = 0; weight < bone.mNumWeights; ++weight)
            {
                vertices.push_back(bone.mWeights[weight].mVertexId);
                weights.push_back(bone.mWeights[weight].mWeight);
            }
            const aiMatrix4x4& offset = bone.mOffsetMatrix;
            const Bone reported_bone{.name = text_of(bone.mName),
                                     .offset = {.rows = {{offset.a1, offset.a2, offset.a3, offset.a4},
                                                         {offset.b1, offset.b2, offset.b3, offset.b4},
                                                         {offset.c1, offset.c2, offset.c3, offset.c4}}},
                                     .weight_count = static_cast<unsigned int>(vertices.size()),
                                     .vertices = vertices.data(),
                                     .weights = weights.data()};
            m_visitor.bone(index, reported_bone);
        }

        // Morph targets (a target without positions keeps the mesh's).
        for (unsigned int target = 0; target < mesh.mNumAnimMeshes; ++target)
        {
            const aiAnimMesh& morph = *mesh.mAnimMeshes[target];
            const MorphTarget reported_target{.name = text_of(morph.mName),
                                              .positions = morph.mVertices != nullptr ? floats(morph.mVertices) : floats(mesh.mVertices),
                                              .normals = floats(morph.mNormals),
                                              .tangents = floats(morph.mTangents)};
            m_visitor.morph_target(index, reported_target);
        }
    }

    void report_animation(unsigned int index,
                          const aiAnimation& animation)
    {
        // Ticks to seconds (assimp's convention: 25 ticks a second when the source says nothing).
        const double ticks = animation.mTicksPerSecond > 0.0 ? animation.mTicksPerSecond : 25.0;
        m_visitor.animation(index, text_of(animation.mName), animation.mDuration / ticks);
        std::vector<double> times;
        std::vector<float> values;
        const auto report = [&](const aiString& node, ChannelKind kind, bool step, unsigned int components) {
            const Channel channel{.node = text_of(node),
                                  .kind = kind,
                                  .step = step,
                                  .key_count = static_cast<unsigned int>(times.size()),
                                  .components = components,
                                  .times = times.data(),
                                  .values = values.data()};
            if (!times.empty())
            {
                m_visitor.channel(index, channel);
            }
            times.clear();
            values.clear();
        };
        for (unsigned int channel_index = 0; channel_index < animation.mNumChannels; ++channel_index)
        {
            const aiNodeAnim& channel = *animation.mChannels[channel_index];
            bool step = channel.mNumPositionKeys > 0;
            for (unsigned int key = 0; key < channel.mNumPositionKeys; ++key)
            {
                const aiVectorKey& entry = channel.mPositionKeys[key];
                times.push_back(entry.mTime / ticks);
                values.insert(values.end(), {entry.mValue.x, entry.mValue.y, entry.mValue.z});
                step = step && entry.mInterpolation == aiAnimInterpolation_Step;
            }
            report(channel.mNodeName, ChannelKind::TRANSLATION, step, 3);
            step = channel.mNumRotationKeys > 0;
            for (unsigned int key = 0; key < channel.mNumRotationKeys; ++key)
            {
                const aiQuatKey& entry = channel.mRotationKeys[key];
                times.push_back(entry.mTime / ticks);
                values.insert(values.end(), {entry.mValue.x, entry.mValue.y, entry.mValue.z, entry.mValue.w});
                step = step && entry.mInterpolation == aiAnimInterpolation_Step;
            }
            report(channel.mNodeName, ChannelKind::ROTATION, step, 4);
            step = channel.mNumScalingKeys > 0;
            for (unsigned int key = 0; key < channel.mNumScalingKeys; ++key)
            {
                const aiVectorKey& entry = channel.mScalingKeys[key];
                times.push_back(entry.mTime / ticks);
                values.insert(values.end(), {entry.mValue.x, entry.mValue.y, entry.mValue.z});
                step = step && entry.mInterpolation == aiAnimInterpolation_Step;
            }
            report(channel.mNodeName, ChannelKind::SCALE, step, 3);
        }

        // Morph weights: sparse keys made dense over the node's morph targets.
        for (unsigned int channel_index = 0; channel_index < animation.mNumMorphMeshChannels; ++channel_index)
        {
            const aiMeshMorphAnim& channel = *animation.mMorphMeshChannels[channel_index];
            unsigned int targets = 0;
            const auto found = m_node_names.find(std::string{channel.mName.C_Str()});
            if (found != m_node_names.end())
            {
                for (unsigned int mesh = 0; mesh < found->second->mNumMeshes; ++mesh)
                {
                    targets = std::max(targets, m_scene.mMeshes[found->second->mMeshes[mesh]]->mNumAnimMeshes);
                }
            }
            for (unsigned int key = 0; key < channel.mNumKeys; ++key)
            {
                for (unsigned int value = 0; value < channel.mKeys[key].mNumValuesAndWeights; ++value)
                {
                    targets = std::max(targets, channel.mKeys[key].mValues[value] + 1);
                }
            }
            for (unsigned int key = 0; key < channel.mNumKeys; ++key)
            {
                const aiMeshMorphKey& entry = channel.mKeys[key];
                times.push_back(entry.mTime / ticks);
                const std::size_t first = values.size();
                values.resize(first + targets, 0.0F);
                for (unsigned int value = 0; value < entry.mNumValuesAndWeights; ++value)
                {
                    values[first + entry.mValues[value]] = static_cast<float>(entry.mWeights[value]);
                }
            }
            if (targets > 0)
            {
                report(channel.mName, ChannelKind::MORPH_WEIGHTS, false, targets);
            }
            times.clear();
            values.clear();
        }
    }

    const aiScene& m_scene;
    Visitor& m_visitor;
    std::unordered_map<std::string, const aiNode*> m_node_names{};
};

} // namespace

bool
read(const Source& source,
     Visitor& visitor,
     char* error,
     Size error_capacity)
{
    // The importer configured once per read (assimp's importers are not shared between threads).
    const std::string path = source.path.size > 0 ? std::string{source.path.data, source.path.size} : std::string{"source"};
    Assimp::Importer importer;
    importer.SetIOHandler(new SourceIoSystem{path, source.bytes, source.size});
    importer.SetPropertyBool(AI_CONFIG_IMPORT_NO_SKELETON_MESHES, true);
    importer.SetPropertyBool(AI_CONFIG_IMPORT_FBX_PRESERVE_PIVOTS, false);
    importer.SetPropertyBool(AI_CONFIG_FBX_CONVERT_TO_M, true);
    importer.SetPropertyInteger(AI_CONFIG_PP_SBP_REMOVE, aiPrimitiveType_POINT | aiPrimitiveType_LINE);
    // (No aiProcess_ValidateDataStructure: it refuses scenes without meshes, such as every BVH capture.)
    const unsigned int steps = aiProcess_Triangulate | aiProcess_JoinIdenticalVertices | aiProcess_SortByPType | aiProcess_FlipUVs;
    const aiScene* scene = importer.ReadFile(path, steps);
    if (scene == nullptr)
    {
        write_error(importer.GetErrorString(), error, error_capacity);
        return false;
    }
    Walker{*scene, visitor}.walk();
    return true;
}

void
extension_list(char* buffer,
               Size capacity)
{
    const Assimp::Importer importer;
    aiString list;
    importer.GetExtensionList(list);
    write_error(std::string_view{list.data, list.length}, buffer, capacity);
}

} // namespace gfx::animation::assimp_scene
