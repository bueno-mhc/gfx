// Every other format through assimp (the Open Asset Import Library, BSD-3-Clause): BVH motion capture, Collada, DirectX X,
// MD5, SMD, IQM, 3DS, PLY, STL — and glTF, FBX and OBJ when a registry holds this plugin alone. assimp reads the file
// (assimp_scene.cpp) and the scene is rebuilt here: nodes with their transforms, a node's meshes as the primitives of one
// mesh, the union of their bones as the node's skin (bones name nodes; offset matrices are the inverse binds), morph
// targets as deltas from the mesh, and channels named by node. BVH keeps assimp's reading: a joint's rotation is the
// product of its rotation channels in the order listed, its position channels (six channels) give its translation, and the
// "EndSite_" nodes assimp adds for end sites are left out; its single clip ("Motion") is named after the file.
module;

#include "assimp_scene.hpp"

module gfx.animation.import;

import std;
import gfx.core.math;
import gfx.core.types;
import gfx.animation;

namespace gfx::animation
{

namespace
{

auto
to_string(assimp_scene::Text text) -> std::string
{
    return text.data != nullptr ? std::string{text.data, text.size} : std::string{};
}

auto
vector_at(const float* values,
          std::size_t index) -> Vector3
{
    return {.x = values[index * 3], .y = values[index * 3 + 1], .z = values[index * 3 + 2]};
}

/// The lowercase extension of @p path, with its dot.
auto
lowercase_extension(const std::filesystem::path& path) -> std::string
{
    std::string extension = path.extension().string();
    std::ranges::transform(extension, extension.begin(), [](char character) { return static_cast<char>(std::tolower(static_cast<unsigned char>(character))); });
    return extension;
}

/// The format's name for ImportedScene::format.
auto
format_of(std::string_view extension) -> std::string
{
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 13> NAMES{{{".bvh", "BVH"},
                                                                                          {".dae", "Collada"},
                                                                                          {".x", "DirectX"},
                                                                                          {".md5mesh", "MD5"},
                                                                                          {".md5anim", "MD5"},
                                                                                          {".smd", "SMD"},
                                                                                          {".iqm", "IQM"},
                                                                                          {".3ds", "3DS"},
                                                                                          {".ply", "PLY"},
                                                                                          {".stl", "STL"},
                                                                                          {".gltf", "glTF"},
                                                                                          {".glb", "glTF"},
                                                                                          {".fbx", "FBX"}}};
    for (const auto& [suffix, name] : NAMES)
    {
        if (suffix == extension)
        {
            return std::string{name};
        }
    }
    return extension == ".obj" ? std::string{"OBJ"} : std::string{"assimp"};
}

/// @p head as text, from its first character that is not white space or a byte order mark.
auto
leading_text(std::span<const std::byte> head) noexcept -> std::string_view
{
    std::string_view text{reinterpret_cast<const char*>(head.data()), head.size()};
    const std::size_t start = text.find_first_not_of(" \t\r\n\xEF\xBB\xBF");
    text.remove_prefix(start == std::string_view::npos ? text.size() : start);
    return text;
}

/// A bone as reported.
struct BoneRecord
{
    std::string name{};
    AffineMatrix inverse_bind{};
    std::vector<std::uint32_t> vertices{};
    std::vector<float> weights{};
};

/// Rebuilds the scene from what assimp reports.
class SceneBuilder final : public assimp_scene::Visitor
{
public:
    explicit SceneBuilder(ImportedScene& scene)
        : m_scene{scene}
    {
    }

    void node(unsigned int index,
              assimp_scene::Text name,
              unsigned int parent,
              const assimp_scene::Transform& local) override
    {
        if (m_scene.nodes.size() <= index)
        {
            m_scene.nodes.resize(index + 1U);
            m_node_meshes.resize(index + 1U);
        }
        ImportedNode& node = m_scene.nodes[index];
        node.name = to_string(name);
        node.parent = parent == assimp_scene::NO_PARENT ? NO_IMPORTED_INDEX : parent;
        node.local = {.translation = {.x = local.translation[0], .y = local.translation[1], .z = local.translation[2]},
                      .rotation = normalized(Quaternion{.x = local.rotation[0], .y = local.rotation[1], .z = local.rotation[2], .w = local.rotation[3]}),
                      .scale = {.x = local.scale[0], .y = local.scale[1], .z = local.scale[2]}};
        m_node_names.try_emplace(node.name, index);
    }

    void node_mesh(unsigned int node,
                   unsigned int mesh) override
    {
        m_node_meshes[node].push_back(mesh);
    }

    void mesh(unsigned int index,
              const assimp_scene::Mesh& mesh) override
    {
        // The streams copied; tangents with their handedness from the bitangents.
        if (m_primitives.size() <= index)
        {
            m_primitives.resize(index + 1U);
            m_mesh_names.resize(index + 1U);
            m_bones.resize(index + 1U);
        }
        m_mesh_names[index] = to_string(mesh.name);
        ImportedPrimitive& primitive = m_primitives[index];
        const std::size_t count = mesh.vertex_count;
        primitive.positions.resize(count);
        for (std::size_t vertex = 0; vertex < count; ++vertex)
        {
            primitive.positions[vertex] = vector_at(mesh.positions, vertex);
            if (mesh.normals != nullptr)
            {
                primitive.normals.push_back(normalized(vector_at(mesh.normals, vertex)));
            }
            if (mesh.uvs != nullptr)
            {
                primitive.uvs.push_back({.x = mesh.uvs[vertex * 3], .y = mesh.uvs[vertex * 3 + 1]});
            }
            if (mesh.tangents != nullptr && mesh.normals != nullptr)
            {
                const Vector3 tangent = normalized(vector_at(mesh.tangents, vertex));
                const float handedness = dot(cross(primitive.normals.back(), tangent), vector_at(mesh.bitangents, vertex)) < 0.0F ? -1.0F : 1.0F;
                primitive.tangents.push_back({.x = tangent.x, .y = tangent.y, .z = tangent.z, .w = handedness});
            }
        }
        primitive.indices.assign(mesh.indices, mesh.indices + mesh.index_count);
    }

    void bone(unsigned int mesh,
              const assimp_scene::Bone& bone) override
    {
        BoneRecord record{.name = to_string(bone.name)};
        for (std::size_t row = 0; row < 3; ++row)
        {
            record.inverse_bind.rows[row] = {.x = bone.offset.rows[row][0], .y = bone.offset.rows[row][1], .z = bone.offset.rows[row][2],
                                             .w = bone.offset.rows[row][3]};
        }
        record.vertices.assign(bone.vertices, bone.vertices + bone.weight_count);
        record.weights.assign(bone.weights, bone.weights + bone.weight_count);
        m_bones[mesh].push_back(std::move(record));
    }

    void morph_target(unsigned int mesh,
                      const assimp_scene::MorphTarget& target) override
    {
        // Deltas from the mesh's own streams.
        ImportedPrimitive& primitive = m_primitives[mesh];
        ImportedMorphTarget morph{.name = to_string(target.name)};
        const std::size_t count = primitive.positions.size();
        morph.positions.resize(count);
        for (std::size_t vertex = 0; vertex < count; ++vertex)
        {
            morph.positions[vertex] = vector_at(target.positions, vertex) - primitive.positions[vertex];
        }
        if (target.normals != nullptr && primitive.normals.size() == count)
        {
            morph.normals.resize(count);
            for (std::size_t vertex = 0; vertex < count; ++vertex)
            {
                morph.normals[vertex] = normalized(vector_at(target.normals, vertex)) - primitive.normals[vertex];
            }
        }
        primitive.morph_targets.push_back(std::move(morph));
    }

    void animation(unsigned int index,
                   assimp_scene::Text name,
                   double duration) override
    {
        if (m_scene.clips.size() <= index)
        {
            m_scene.clips.resize(index + 1U);
        }
        m_scene.clips[index].name = to_string(name);
        m_scene.clips[index].duration = static_cast<float>(duration);
    }

    void channel(unsigned int animation,
                 const assimp_scene::Channel& channel) override
    {
        // A channel of a node no name finds is reported, not kept.
        ImportedClip& clip = m_scene.clips[animation];
        const std::string node = to_string(channel.node);
        const auto found = m_node_names.find(node);
        if (found == m_node_names.end())
        {
            m_scene.warnings.push_back(std::format("clip '{}': a channel names no node '{}', skipped", clip.name, node));
            return;
        }
        static constexpr std::array<TrackTarget, 4> TARGETS{TrackTarget::TRANSLATION, TrackTarget::ROTATION, TrackTarget::SCALE,
                                                            TrackTarget::MORPH_WEIGHT};
        ImportedChannel imported{.node = found->second,
                                 .target = TARGETS[static_cast<std::size_t>(channel.kind)],
                                 .interpolation = channel.step ? Interpolation::STEP : Interpolation::LINEAR,
                                 .components = channel.components};
        for (std::size_t key = 0; key < channel.key_count; ++key)
        {
            // Times increasing (repeated keys dropped), rotations normalized.
            const auto time = static_cast<float>(std::max(0.0, channel.times[key]));
            if (!imported.times.empty() && time <= imported.times.back())
            {
                continue;
            }
            imported.times.push_back(time);
            const float* value = channel.values + key * channel.components;
            if (imported.target == TrackTarget::ROTATION)
            {
                const Quaternion rotation = normalized(Quaternion{.x = value[0], .y = value[1], .z = value[2], .w = value[3]});
                imported.values.insert(imported.values.end(), {rotation.x, rotation.y, rotation.z, rotation.w});
            }
            else
            {
                imported.values.insert(imported.values.end(), value, value + channel.components);
            }
        }
        clip.channels.push_back(std::move(imported));
    }

    /// Meshes and skins attached to their nodes.
    void finish()
    {
        for (std::size_t node_index = 0; node_index < m_node_meshes.size(); ++node_index)
        {
            const std::vector<std::uint32_t>& meshes = m_node_meshes[node_index];
            if (meshes.empty())
            {
                continue;
            }
            ImportedNode& node = m_scene.nodes[node_index];
            ImportedMesh mesh{.name = !m_mesh_names[meshes[0]].empty() ? m_mesh_names[meshes[0]] : node.name};

            // The skin: every bone of the node's meshes, by name, first offset kept.
            ImportedSkin skin{.name = node.name};
            std::map<std::string, std::uint32_t> palette;
            for (const std::uint32_t source : meshes)
            {
                for (const BoneRecord& bone : m_bones[source])
                {
                    if (palette.contains(bone.name))
                    {
                        continue;
                    }
                    const auto found = m_node_names.find(bone.name);
                    if (found == m_node_names.end())
                    {
                        m_scene.warnings.push_back(std::format("mesh '{}': bone '{}' names no node, its vertices bound to the first joint", mesh.name, bone.name));
                        continue;
                    }
                    palette.emplace(bone.name, static_cast<std::uint32_t>(skin.joints.size()));
                    skin.joints.push_back(found->second);
                    skin.inverse_bind.push_back(bone.inverse_bind);
                }
            }

            // Each assimp mesh a primitive, its vertices' influences gathered from the bones.
            for (const std::uint32_t source : meshes)
            {
                ImportedPrimitive primitive = m_primitives[source];
                if (!skin.joints.empty())
                {
                    const std::size_t count = primitive.positions.size();
                    std::vector<std::vector<std::pair<std::uint32_t, float>>> influences(count);
                    for (const BoneRecord& bone : m_bones[source])
                    {
                        const auto entry = palette.find(bone.name);
                        for (std::size_t weight = 0; weight < bone.vertices.size(); ++weight)
                        {
                            if (bone.vertices[weight] < count && entry != palette.end())
                            {
                                influences[bone.vertices[weight]].emplace_back(entry->second, bone.weights[weight]);
                            }
                        }
                    }
                    std::size_t widest = 1;
                    for (const auto& list : influences)
                    {
                        widest = std::max(widest, list.size());
                    }
                    primitive.influences = static_cast<std::uint32_t>(widest);
                    primitive.joints.assign(count * widest, 0U);
                    primitive.weights.assign(count * widest, 0.0F);
                    for (std::size_t vertex = 0; vertex < count; ++vertex)
                    {
                        for (std::size_t slot = 0; slot < influences[vertex].size(); ++slot)
                        {
                            primitive.joints[vertex * widest + slot] = influences[vertex][slot].first;
                            primitive.weights[vertex * widest + slot] = influences[vertex][slot].second;
                        }
                    }
                }
                mesh.primitives.push_back(std::move(primitive));
            }
            node.mesh = static_cast<std::uint32_t>(m_scene.meshes.size());
            m_scene.meshes.push_back(std::move(mesh));
            if (!skin.joints.empty())
            {
                node.skin = static_cast<std::uint32_t>(m_scene.skins.size());
                m_scene.skins.push_back(std::move(skin));
            }
        }
    }

private:
    ImportedScene& m_scene;
    std::vector<std::vector<std::uint32_t>> m_node_meshes{};
    std::vector<ImportedPrimitive> m_primitives{};
    std::vector<std::string> m_mesh_names{};
    std::vector<std::vector<BoneRecord>> m_bones{};
    std::unordered_map<std::string, std::uint32_t> m_node_names{};
};

/// BVH as captures mean it: end sites (leaves assimp names "EndSite_<joint>") left out, nodes renumbered; and the
/// constant channels assimp synthesizes for a joint without position channels (one translation key at its offset, one
/// scale key of 1) dropped, so a capture played on another skeleton keeps that skeleton's bone lengths.
void
tidy_bvh(ImportedScene& scene)
{
    for (ImportedClip& clip : scene.clips)
    {
        std::erase_if(clip.channels, [&](const ImportedChannel& channel) {
            if (channel.times.size() != 1 || channel.values.size() != 3)
            {
                return false;
            }
            const Vector3 value{.x = channel.values[0], .y = channel.values[1], .z = channel.values[2]};
            return (channel.target == TrackTarget::TRANSLATION && value == scene.nodes[channel.node].local.translation)
                   || (channel.target == TrackTarget::SCALE && value == Vector3{.x = 1.0F, .y = 1.0F, .z = 1.0F});
        });
    }
    std::vector<bool> has_children(scene.nodes.size(), false);
    for (const ImportedNode& node : scene.nodes)
    {
        if (node.parent < scene.nodes.size())
        {
            has_children[node.parent] = true;
        }
    }
    std::vector<std::uint32_t> renumbered(scene.nodes.size(), NO_IMPORTED_INDEX);
    std::vector<ImportedNode> kept;
    for (std::size_t index = 0; index < scene.nodes.size(); ++index)
    {
        const ImportedNode& node = scene.nodes[index];
        if (node.name.starts_with("EndSite_") && !has_children[index] && node.mesh == NO_IMPORTED_INDEX)
        {
            continue;
        }
        renumbered[index] = static_cast<std::uint32_t>(kept.size());
        kept.push_back(node);
    }
    for (ImportedNode& node : kept)
    {
        node.parent = node.parent < renumbered.size() ? renumbered[node.parent] : NO_IMPORTED_INDEX;
    }
    for (ImportedClip& clip : scene.clips)
    {
        std::erase_if(clip.channels, [&](const ImportedChannel& channel) { return renumbered[channel.node] == NO_IMPORTED_INDEX; });
        for (ImportedChannel& channel : clip.channels)
        {
            channel.node = renumbered[channel.node];
        }
    }
    scene.nodes = std::move(kept);
}

/// The importer.
class AssimpImporter final : public ImporterPlugin
{
public:
    [[nodiscard]] auto name() const noexcept -> std::string_view override
    {
        return "assimp";
    }

    [[nodiscard]] auto extensions() const noexcept -> std::span<const std::string_view> override
    {
        // assimp's list ("*.3ds;*.bvh;…") read once.
        struct List
        {
            std::vector<std::string> names{};
            std::vector<std::string_view> views{};
        };
        static const List LIST = [] {
            List list;
            std::array<char, 4096> buffer{};
            assimp_scene::extension_list(buffer.data(), buffer.size());
            for (const auto entry : std::string_view{buffer.data()} | std::views::split(';'))
            {
                std::string_view pattern{entry.begin(), entry.end()};
                if (pattern.starts_with("*"))
                {
                    pattern.remove_prefix(1);
                }
                std::string name{pattern};
                std::ranges::transform(name, name.begin(), [](char character) { return static_cast<char>(std::tolower(static_cast<unsigned char>(character))); });
                if (name.starts_with('.'))
                {
                    list.names.push_back(std::move(name));
                }
            }
            for (const std::string& name : list.names)
            {
                list.views.emplace_back(name);
            }
            return list;
        }();
        return LIST.views;
    }

    [[nodiscard]] auto probe(std::span<const std::byte> head) const noexcept -> bool override
    {
        // BVH ("HIERARCHY" first), Collada (its root element) and DirectX X ("xof ") by their contents.
        const std::string_view text = leading_text(head);
        return text.starts_with("HIERARCHY") || text.starts_with("xof ") || (text.starts_with("<?xml") && text.contains("<COLLADA"));
    }

    [[nodiscard]] auto import(const ImportSource& source) const -> std::expected<ImportedScene, ImportError> override;
};

auto
AssimpImporter::import(const ImportSource& source) const -> std::expected<ImportedScene, ImportError>
{
    // A source whose contents say BVH is read as BVH whatever its name.
    const std::string extension = lowercase_extension(source.path);
    const bool bvh = extension == ".bvh" || leading_text(source.bytes.first(std::min<std::size_t>(source.bytes.size(), 64))).starts_with("HIERARCHY");
    ImportedScene scene{.source = source.path.string(), .format = format_of(bvh ? std::string_view{".bvh"} : std::string_view{extension})};
    // glTF is checked by cgltf first: assimp's glTF2 importer dereferences what a damaged file leaves invalid and a skin's
    // optional inverse bind matrices (found by the importers' fuzzer: a null accessor reference in ImportNode).
    if (extension == ".gltf" || extension == ".glb")
    {
        if (const std::optional<std::string> unsafe = gltf_unsafe_for_assimp(source))
        {
            return std::unexpected{ImportError{.source = scene.source, .problem = std::format("refused before assimp reads it: {}", *unsafe),
                                               .suggestion = "check that the file is complete and valid glTF 2.0, or use the glTF importer"}};
        }
    }
    SceneBuilder builder{scene};
    std::array<char, 1024> error{};
    const std::string path = source.path.empty() ? std::string{"source"} : source.path.generic_string();
    const assimp_scene::Source read{.path = {.data = path.data(), .size = path.size()},
                                    .bytes = reinterpret_cast<const unsigned char*>(source.bytes.data()),
                                    .size = source.bytes.size()};
    if (!assimp_scene::read(read, builder, error.data(), error.size()))
    {
        return std::unexpected{ImportError{.source = scene.source, .problem = std::format("assimp: {}", std::string_view{error.data()}),
                                           .suggestion = "check that the file is complete and in a format assimp reads"}};
    }
    builder.finish();
    if (scene.format == "BVH")
    {
        tidy_bvh(scene);
    }

    // Clips without a name of their own (BVH's "Motion") named after the file.
    const std::string stem = source.path.stem().string();
    for (std::size_t index = 0; index < scene.clips.size(); ++index)
    {
        ImportedClip& clip = scene.clips[index];
        if (clip.name.empty() || (scene.format == "BVH" && clip.name == "Motion"))
        {
            clip.name = scene.clips.size() == 1 ? stem : std::format("{}_{}", stem, index);
        }
    }
    return scene;
}

} // namespace

auto
make_assimp_importer() -> std::unique_ptr<ImporterPlugin>
{
    return std::make_unique<AssimpImporter>();
}

} // namespace gfx::animation
