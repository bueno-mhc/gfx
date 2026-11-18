// FBX (binary and ASCII) and OBJ through ufbx: the scene converted by ufbx to the engine's axes (right-handed, +Y up) and
// meters; nodes with their local transforms; meshes triangulated, one vertex per face corner; the first skin deformer of a
// mesh as its skin (clusters = palette, geometry-to-bone matrices = inverse binds); blend shapes as morph targets; every
// animation stack baked by ufbx into keys of translation, rotation and scale (and blend-shape weights).
module;

#include <ufbx.h>

module gfx.animation.import;

import std;
import gfx.core.math;
import gfx.core.types;
import gfx.animation;

namespace gfx::animation
{

namespace
{

/// Frees ufbx's results at the end of the scope.
struct SceneOwner
{
    ufbx_scene* scene = nullptr;
    ufbx_baked_anim* baked = nullptr;

    SceneOwner() = default;
    SceneOwner(const SceneOwner&) = delete;
    auto operator=(const SceneOwner&) -> SceneOwner& = delete;

    ~SceneOwner()
    {
        if (baked != nullptr)
        {
            ufbx_free_baked_anim(baked);
        }
        if (scene != nullptr)
        {
            ufbx_free_scene(scene);
        }
    }
};

auto
to_vector(const ufbx_vec3& value) -> Vector3
{
    return {.x = static_cast<float>(value.x), .y = static_cast<float>(value.y), .z = static_cast<float>(value.z)};
}

auto
to_quaternion(const ufbx_quat& value) -> Quaternion
{
    return normalized(Quaternion{.x = static_cast<float>(value.x), .y = static_cast<float>(value.y), .z = static_cast<float>(value.z),
                                 .w = static_cast<float>(value.w)});
}

auto
to_text(const ufbx_string& value) -> std::string
{
    return std::string{value.data, value.length};
}

/// @p matrix (columns: x, y, z axes, translation) as rows.
auto
to_affine(const ufbx_matrix& matrix) -> AffineMatrix
{
    const auto row = [&](int index) {
        return Vector4{.x = static_cast<float>(matrix.cols[0].v[index]), .y = static_cast<float>(matrix.cols[1].v[index]),
                       .z = static_cast<float>(matrix.cols[2].v[index]), .w = static_cast<float>(matrix.cols[3].v[index])};
    };
    return {.rows = {row(0), row(1), row(2)}};
}

/// The importer of both formats.
class FbxImporter final : public ImporterPlugin
{
public:
    [[nodiscard]] auto name() const noexcept -> std::string_view override
    {
        return "FBX";
    }

    [[nodiscard]] auto extensions() const noexcept -> std::span<const std::string_view> override
    {
        static constexpr std::array<std::string_view, 2> EXTENSIONS{".fbx", ".obj"};
        return EXTENSIONS;
    }

    [[nodiscard]] auto probe(std::span<const std::byte> head) const noexcept -> bool override
    {
        // Binary FBX's magic, or an ASCII FBX's first comment (OBJ files are known by their extension only).
        const std::string_view text{reinterpret_cast<const char*>(head.data()), head.size()};
        return text.starts_with("Kaydara FBX Binary") || text.starts_with("; FBX");
    }

    [[nodiscard]] auto import(const ImportSource& source) const -> std::expected<ImportedScene, ImportError> override;
};

/// The mesh of @p mesh (triangulated, one vertex per face corner), its skin's palette written into @p skin.
auto
read_mesh(const ufbx_scene& scene,
          const ufbx_mesh& mesh,
          ImportedSkin& skin,
          bool& skinned) -> ImportedMesh
{
    ImportedMesh result{.name = to_text(mesh.name)};
    ImportedPrimitive primitive;
    const ufbx_skin_deformer* deformer = mesh.skin_deformers.count > 0 ? mesh.skin_deformers.data[0] : nullptr;
    skinned = deformer != nullptr && deformer->clusters.count > 0;
    if (skinned)
    {
        skin.name = to_text(deformer->name);
        for (std::size_t cluster = 0; cluster < deformer->clusters.count; ++cluster)
        {
            const ufbx_skin_cluster& entry = *deformer->clusters.data[cluster];
            skin.joints.push_back(entry.bone_node != nullptr ? entry.bone_node->typed_id : 0U);
            skin.inverse_bind.push_back(to_affine(entry.geometry_to_bone));
        }
        primitive.influences = static_cast<std::uint32_t>(std::max<std::size_t>(1, deformer->max_weights_per_vertex));
    }

    // Faces triangulated; each corner a vertex.
    std::vector<std::uint32_t> triangle(mesh.max_face_triangles * 3);
    for (std::size_t face = 0; face < mesh.faces.count; ++face)
    {
        const std::uint32_t triangles = ufbx_triangulate_face(triangle.data(), triangle.size(), &mesh, mesh.faces.data[face]);
        for (std::uint32_t corner = 0; corner < triangles * 3; ++corner)
        {
            const std::uint32_t index = triangle[corner];
            const auto vertex = static_cast<std::uint32_t>(primitive.positions.size());
            primitive.indices.push_back(vertex);
            primitive.positions.push_back(to_vector(mesh.vertex_position.values.data[mesh.vertex_position.indices.data[index]]));
            if (mesh.vertex_normal.exists)
            {
                primitive.normals.push_back(normalized(to_vector(mesh.vertex_normal.values.data[mesh.vertex_normal.indices.data[index]])));
            }
            if (mesh.vertex_uv.exists)
            {
                const ufbx_vec2 uv = mesh.vertex_uv.values.data[mesh.vertex_uv.indices.data[index]];
                primitive.uvs.push_back({.x = static_cast<float>(uv.x), .y = static_cast<float>(1.0 - uv.y)});
            }
            if (mesh.vertex_tangent.exists && mesh.vertex_bitangent.exists && mesh.vertex_normal.exists)
            {
                const Vector3 tangent = normalized(to_vector(mesh.vertex_tangent.values.data[mesh.vertex_tangent.indices.data[index]]));
                const Vector3 bitangent = to_vector(mesh.vertex_bitangent.values.data[mesh.vertex_bitangent.indices.data[index]]);
                const float handedness = dot(cross(primitive.normals.back(), tangent), bitangent) < 0.0F ? -1.0F : 1.0F;
                primitive.tangents.push_back({.x = tangent.x, .y = tangent.y, .z = tangent.z, .w = handedness});
            }
            if (skinned)
            {
                // The logical vertex's weights (the largest first are kept by the compiler).
                const std::uint32_t logical = mesh.vertex_indices.data[index];
                const ufbx_skin_vertex& weights = deformer->vertices.data[logical];
                for (std::uint32_t slot = 0; slot < primitive.influences; ++slot)
                {
                    if (slot < weights.num_weights)
                    {
                        const ufbx_skin_weight& weight = deformer->weights.data[weights.weight_begin + slot];
                        primitive.joints.push_back(weight.cluster_index);
                        primitive.weights.push_back(static_cast<float>(weight.weight));
                    }
                    else
                    {
                        primitive.joints.push_back(0);
                        primitive.weights.push_back(0.0F);
                    }
                }
            }
        }
    }
    if (primitive.tangents.size() != primitive.positions.size())
    {
        primitive.tangents.clear();
    }

    // Blend shapes: each channel's target shape as a morph target, offsets per logical vertex spread to its corners.
    for (std::size_t blend = 0; blend < mesh.blend_deformers.count; ++blend)
    {
        const ufbx_blend_deformer& deformer_entry = *mesh.blend_deformers.data[blend];
        for (std::size_t channel = 0; channel < deformer_entry.channels.count; ++channel)
        {
            const ufbx_blend_channel& entry = *deformer_entry.channels.data[channel];
            const ufbx_blend_shape* shape = entry.target_shape;
            if (shape == nullptr)
            {
                continue;
            }
            std::vector<Vector3> logical(mesh.num_vertices);
            for (std::size_t offset = 0; offset < shape->num_offsets; ++offset)
            {
                const std::uint32_t vertex = shape->offset_vertices.data[offset];
                if (vertex < logical.size())
                {
                    logical[vertex] = to_vector(shape->position_offsets.data[offset]);
                }
            }
            ImportedMorphTarget morph{.name = to_text(entry.name)};
            for (std::size_t face = 0; face < mesh.faces.count; ++face)
            {
                const std::uint32_t triangles = ufbx_triangulate_face(triangle.data(), triangle.size(), &mesh, mesh.faces.data[face]);
                for (std::uint32_t corner = 0; corner < triangles * 3; ++corner)
                {
                    morph.positions.push_back(logical[mesh.vertex_indices.data[triangle[corner]]]);
                }
            }
            primitive.morph_targets.push_back(std::move(morph));
        }
    }
    static_cast<void>(scene);
    result.primitives.push_back(std::move(primitive));
    return result;
}

auto
FbxImporter::import(const ImportSource& source) const -> std::expected<ImportedScene, ImportError>
{
    const std::string path = source.path.string();
    const auto failure = [&](std::string problem) { return std::unexpected{ImportError{.source = path, .problem = std::move(problem)}}; };
    if (source.bytes.empty())
    {
        return failure("the file is empty (ufbx reads an empty OBJ as an empty scene)");
    }

    // Loaded and converted by ufbx (OBJ told by the extension: it has no magic).
    ufbx_load_opts options{};
    options.target_axes = ufbx_axes_right_handed_y_up;
    options.target_unit_meters = 1.0;
    options.space_conversion = UFBX_SPACE_CONVERSION_ADJUST_TRANSFORMS;
    options.generate_missing_normals = true;
    std::string extension = source.path.extension().string();
    std::ranges::transform(extension, extension.begin(), [](char character) { return static_cast<char>(std::tolower(static_cast<unsigned char>(character))); });
    const bool obj = extension == ".obj";
    if (obj)
    {
        options.file_format = UFBX_FILE_FORMAT_OBJ;
    }
    ufbx_error error{};
    SceneOwner owner;
    owner.scene = ufbx_load_memory(source.bytes.data(), source.bytes.size(), &options, &error);
    if (owner.scene == nullptr)
    {
        return failure(std::format("ufbx: {}{}", to_text(error.description), error.info_length > 0 ? std::format(" ({})", std::string_view{error.info, error.info_length}) : ""));
    }
    const ufbx_scene& scene = *owner.scene;
    ImportedScene result{.source = path, .format = obj ? "OBJ" : "FBX"};

    // Nodes (the root left out: its children are roots), by typed id.
    std::vector<std::uint32_t> imported_node(scene.nodes.count, NO_IMPORTED_INDEX);
    for (std::size_t index = 0; index < scene.nodes.count; ++index)
    {
        const ufbx_node& node = *scene.nodes.data[index];
        if (node.is_root)
        {
            continue;
        }
        imported_node[node.typed_id] = static_cast<std::uint32_t>(result.nodes.size());
        const ufbx_transform& local = node.local_transform;
        result.nodes.push_back({.name = to_text(node.name),
                                .local = {.translation = to_vector(local.translation), .rotation = to_quaternion(local.rotation), .scale = to_vector(local.scale)}});
    }
    for (std::size_t index = 0; index < scene.nodes.count; ++index)
    {
        const ufbx_node& node = *scene.nodes.data[index];
        if (!node.is_root && node.parent != nullptr && !node.parent->is_root)
        {
            result.nodes[imported_node[node.typed_id]].parent = imported_node[node.parent->typed_id];
        }
    }

    // Meshes and skins (a skinned mesh's palette names nodes by imported index).
    for (std::size_t index = 0; index < scene.nodes.count; ++index)
    {
        const ufbx_node& node = *scene.nodes.data[index];
        if (node.is_root || node.mesh == nullptr || node.mesh->faces.count == 0)
        {
            continue;
        }
        ImportedSkin skin;
        bool skinned = false;
        ImportedMesh mesh = read_mesh(scene, *node.mesh, skin, skinned);
        ImportedNode& imported = result.nodes[imported_node[node.typed_id]];
        imported.mesh = static_cast<std::uint32_t>(result.meshes.size());
        if (skinned)
        {
            for (std::uint32_t& joint : skin.joints)
            {
                joint = imported_node[joint];
            }
            imported.skin = static_cast<std::uint32_t>(result.skins.size());
            result.skins.push_back(std::move(skin));
        }
        else if (!obj)
        {
            // A static mesh in its node's geometric space: the geometry transform baked in.
            const AffineMatrix geometry = to_affine(node.geometry_to_node);
            for (Vector3& position : mesh.primitives[0].positions)
            {
                position = transform_point(geometry, position);
            }
        }
        result.meshes.push_back(std::move(mesh));
    }

    // Animation stacks baked into keys.
    for (std::size_t stack = 0; stack < scene.anim_stacks.count; ++stack)
    {
        const ufbx_anim_stack& entry = *scene.anim_stacks.data[stack];
        ufbx_bake_opts bake_options{};
        ufbx_error bake_error{};
        ufbx_baked_anim* baked = ufbx_bake_anim(&scene, entry.anim, &bake_options, &bake_error);
        if (baked == nullptr)
        {
            result.warnings.push_back(std::format("animation stack '{}': {}", to_text(entry.name), to_text(bake_error.description)));
            continue;
        }
        if (owner.baked != nullptr)
        {
            ufbx_free_baked_anim(owner.baked);
        }
        owner.baked = baked;
        const double begin = baked->playback_time_begin;
        ImportedClip clip{.name = to_text(entry.name), .duration = static_cast<float>(baked->playback_time_end - begin)};
        for (std::size_t index = 0; index < baked->nodes.count; ++index)
        {
            const ufbx_baked_node& node = baked->nodes.data[index];
            if (node.typed_id >= imported_node.size() || imported_node[node.typed_id] == NO_IMPORTED_INDEX)
            {
                continue;
            }
            const std::uint32_t target = imported_node[node.typed_id];
            const auto add = [&](TrackTarget kind, std::uint32_t components, std::size_t count, auto&& key) {
                ImportedChannel channel{.node = target, .target = kind, .components = components};
                for (std::size_t item = 0; item < count; ++item)
                {
                    const auto [time, values] = key(item);
                    const auto relative = static_cast<float>(time - begin);
                    if (!channel.times.empty() && relative <= channel.times.back())
                    {
                        continue;
                    }
                    channel.times.push_back(std::max(0.0F, relative));
                    channel.values.insert(channel.values.end(), values.begin(), values.begin() + components);
                }
                if (!channel.times.empty())
                {
                    clip.channels.push_back(std::move(channel));
                }
            };
            add(TrackTarget::TRANSLATION, 3, node.translation_keys.count, [&](std::size_t item) {
                const Vector3 value = to_vector(node.translation_keys.data[item].value);
                return std::pair{node.translation_keys.data[item].time, std::array{value.x, value.y, value.z, 0.0F}};
            });
            add(TrackTarget::ROTATION, 4, node.rotation_keys.count, [&](std::size_t item) {
                const Quaternion value = to_quaternion(node.rotation_keys.data[item].value);
                return std::pair{node.rotation_keys.data[item].time, std::array{value.x, value.y, value.z, value.w}};
            });
            add(TrackTarget::SCALE, 3, node.scale_keys.count, [&](std::size_t item) {
                const Vector3 value = to_vector(node.scale_keys.data[item].value);
                return std::pair{node.scale_keys.data[item].time, std::array{value.x, value.y, value.z, 0.0F}};
            });
        }
        result.clips.push_back(std::move(clip));
    }
    return result;
}

} // namespace

auto
make_fbx_importer() -> std::unique_ptr<ImporterPlugin>
{
    return std::make_unique<FbxImporter>();
}

} // namespace gfx::animation
