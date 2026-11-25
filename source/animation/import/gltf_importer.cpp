// glTF 2.0 through cgltf: nodes (TRS or matrices decomposed), skins, triangle primitives with up to two sets of joints and
// weights, morph targets with their names, and animations of translation, rotation, scale and morph weights with every
// interpolation. Every accessor is read through cgltf's checked readers (sparse and normalized accessors included).
module;

#include <cgltf.h>

module gfx.animation.import;

import std;
import gfx.core.math;
import gfx.core.types;
import gfx.animation;

namespace gfx::animation
{

namespace
{

/// cgltf's results as words.
auto
describe(cgltf_result result) -> std::string_view
{
    switch (result)
    {
        case cgltf_result_success: return "success";
        case cgltf_result_data_too_short: return "the data is too short";
        case cgltf_result_unknown_format: return "the format is not glTF";
        case cgltf_result_invalid_json: return "the JSON is invalid";
        case cgltf_result_invalid_gltf: return "the glTF is invalid";
        case cgltf_result_invalid_options: return "invalid options";
        case cgltf_result_file_not_found: return "a file it refers to was not found";
        case cgltf_result_io_error: return "a file it refers to could not be read";
        case cgltf_result_out_of_memory: return "out of memory";
        case cgltf_result_legacy_gltf: return "glTF 1.0 is not supported";
        default: return "an unknown error";
    }
}

/// Frees cgltf's data at the end of the scope.
struct DataOwner
{
    cgltf_data* data = nullptr;

    DataOwner() = default;
    DataOwner(const DataOwner&) = delete;
    auto operator=(const DataOwner&) -> DataOwner& = delete;

    ~DataOwner()
    {
        if (data != nullptr)
        {
            cgltf_free(data);
        }
    }
};

/// The local transform of @p node: its TRS, or its matrix decomposed (translation, scale as the columns' lengths with the
/// determinant's sign on x, rotation of the normalized columns).
auto
local_transform(const cgltf_node& node) -> JointTransform
{
    if (!node.has_matrix)
    {
        JointTransform transform{};
        if (node.has_translation)
        {
            transform.translation = {.x = node.translation[0], .y = node.translation[1], .z = node.translation[2]};
        }
        if (node.has_rotation)
        {
            transform.rotation = normalized(Quaternion{.x = node.rotation[0], .y = node.rotation[1], .z = node.rotation[2], .w = node.rotation[3]});
        }
        if (node.has_scale)
        {
            transform.scale = {.x = node.scale[0], .y = node.scale[1], .z = node.scale[2]};
        }
        return transform;
    }
    const float* m = node.matrix; // column-major
    Vector3 x{.x = m[0], .y = m[1], .z = m[2]};
    Vector3 y{.x = m[4], .y = m[5], .z = m[6]};
    Vector3 z{.x = m[8], .y = m[9], .z = m[10]};
    Vector3 scale{.x = length(x), .y = length(y), .z = length(z)};
    if (dot(cross(x, y), z) < 0.0F)
    {
        scale.x = -scale.x;
    }
    x = scale.x != 0.0F ? x / scale.x : Vector3{.x = 1.0F};
    y = scale.y != 0.0F ? y / scale.y : Vector3{.y = 1.0F};
    z = scale.z != 0.0F ? z / scale.z : Vector3{.z = 1.0F};
    const Matrix3 rotation{.columns = {x, y, z}};
    return {.translation = {.x = m[12], .y = m[13], .z = m[14]}, .rotation = normalized(Quaternion::from_rotation_matrix(rotation)), .scale = scale};
}

/// The @p components floats of every element of @p accessor.
auto
read_floats(const cgltf_accessor* accessor,
            std::size_t components) -> std::vector<float>
{
    std::vector<float> values(accessor->count * components);
    for (std::size_t index = 0; index < accessor->count; ++index)
    {
        cgltf_accessor_read_float(accessor, index, values.data() + index * components, components);
    }
    return values;
}

/// The importer.
class GltfImporter final : public ImporterPlugin
{
public:
    [[nodiscard]] auto name() const noexcept -> std::string_view override
    {
        return "glTF";
    }

    [[nodiscard]] auto extensions() const noexcept -> std::span<const std::string_view> override
    {
        static constexpr std::array<std::string_view, 2> EXTENSIONS{".gltf", ".glb"};
        return EXTENSIONS;
    }

    [[nodiscard]] auto probe(std::span<const std::byte> head) const noexcept -> bool override
    {
        // A binary container, or JSON naming an asset.
        const std::string_view text{reinterpret_cast<const char*>(head.data()), head.size()};
        if (text.starts_with("glTF"))
        {
            return true;
        }
        const std::size_t first = text.find_first_not_of(" \t\r\n");
        return first != std::string_view::npos && text[first] == '{' && text.find("\"asset\"") != std::string_view::npos;
    }

    [[nodiscard]] auto import(const ImportSource& source) const -> std::expected<ImportedScene, ImportError> override;
};

auto
GltfImporter::import(const ImportSource& source) const -> std::expected<ImportedScene, ImportError>
{
    const std::string path = source.path.string();
    const auto failure = [&](std::string problem, std::string location = {}) {
        return std::unexpected{ImportError{.source = path, .location = std::move(location), .problem = std::move(problem)}};
    };

    // Parsed, buffers loaded (data URIs, or files next to it), validated.
    cgltf_options options{};
    DataOwner owner;
    cgltf_result result = cgltf_parse(&options, source.bytes.data(), source.bytes.size(), &owner.data);
    if (result != cgltf_result_success)
    {
        return failure(std::string{describe(result)});
    }
    cgltf_data& data = *owner.data;
    for (std::size_t index = 0; index < data.extensions_required_count; ++index)
    {
        const std::string_view extension = data.extensions_required[index];
        if (extension != "KHR_mesh_quantization" && extension != "KHR_texture_transform" && extension != "KHR_materials_emissive_strength")
        {
            return failure(std::format("the required extension {} is not supported", extension), "extensionsRequired");
        }
    }
    result = cgltf_load_buffers(&options, owner.data, path.c_str());
    if (result != cgltf_result_success)
    {
        return failure(std::format("its buffers: {}", describe(result)));
    }
    result = cgltf_validate(owner.data);
    if (result != cgltf_result_success)
    {
        return failure(std::string{describe(result)});
    }
    ImportedScene scene{.source = path, .format = "glTF"};
    const auto node_index = [&](const cgltf_node* node) { return static_cast<std::uint32_t>(node - data.nodes); };

    // Nodes.
    for (std::size_t index = 0; index < data.nodes_count; ++index)
    {
        const cgltf_node& node = data.nodes[index];
        scene.nodes.push_back({.name = node.name != nullptr ? node.name : std::string{},
                               .parent = node.parent != nullptr ? node_index(node.parent) : NO_IMPORTED_INDEX,
                               .local = local_transform(node),
                               .mesh = node.mesh != nullptr ? static_cast<std::uint32_t>(node.mesh - data.meshes) : NO_IMPORTED_INDEX,
                               .skin = node.skin != nullptr ? static_cast<std::uint32_t>(node.skin - data.skins) : NO_IMPORTED_INDEX});
    }

    // Skins.
    for (std::size_t index = 0; index < data.skins_count; ++index)
    {
        const cgltf_skin& skin = data.skins[index];
        ImportedSkin imported{.name = skin.name != nullptr ? skin.name : std::string{}};
        for (std::size_t joint = 0; joint < skin.joints_count; ++joint)
        {
            imported.joints.push_back(node_index(skin.joints[joint]));
            AffineMatrix inverse_bind{};
            if (skin.inverse_bind_matrices != nullptr)
            {
                std::array<float, 16> m{};
                cgltf_accessor_read_float(skin.inverse_bind_matrices, joint, m.data(), 16);
                inverse_bind.rows = {Vector4{.x = m[0], .y = m[4], .z = m[8], .w = m[12]}, Vector4{.x = m[1], .y = m[5], .z = m[9], .w = m[13]},
                                     Vector4{.x = m[2], .y = m[6], .z = m[10], .w = m[14]}};
            }
            imported.inverse_bind.push_back(inverse_bind);
        }
        scene.skins.push_back(std::move(imported));
    }

    // Meshes: triangle primitives.
    for (std::size_t index = 0; index < data.meshes_count; ++index)
    {
        const cgltf_mesh& mesh = data.meshes[index];
        ImportedMesh imported{.name = mesh.name != nullptr ? mesh.name : std::string{}};
        for (std::size_t primitive_index = 0; primitive_index < mesh.primitives_count; ++primitive_index)
        {
            const cgltf_primitive& primitive = mesh.primitives[primitive_index];
            const std::string location = std::format("mesh {} primitive {}", index, primitive_index);
            if (primitive.type != cgltf_primitive_type_triangles)
            {
                scene.warnings.push_back(std::format("{}: not triangles, skipped", location));
                continue;
            }
            ImportedPrimitive result_primitive;
            std::array<const cgltf_accessor*, 2> joints{};
            std::array<const cgltf_accessor*, 2> weights{};
            for (std::size_t attribute = 0; attribute < primitive.attributes_count; ++attribute)
            {
                const cgltf_attribute& entry = primitive.attributes[attribute];
                const cgltf_accessor* accessor = entry.data;
                switch (entry.type)
                {
                    case cgltf_attribute_type_position:
                    {
                        const std::vector<float> values = read_floats(accessor, 3);
                        for (std::size_t vertex = 0; vertex < accessor->count; ++vertex)
                        {
                            result_primitive.positions.push_back({.x = values[vertex * 3], .y = values[vertex * 3 + 1], .z = values[vertex * 3 + 2]});
                        }
                        break;
                    }
                    case cgltf_attribute_type_normal:
                    {
                        const std::vector<float> values = read_floats(accessor, 3);
                        for (std::size_t vertex = 0; vertex < accessor->count; ++vertex)
                        {
                            result_primitive.normals.push_back({.x = values[vertex * 3], .y = values[vertex * 3 + 1], .z = values[vertex * 3 + 2]});
                        }
                        break;
                    }
                    case cgltf_attribute_type_tangent:
                    {
                        const std::vector<float> values = read_floats(accessor, 4);
                        for (std::size_t vertex = 0; vertex < accessor->count; ++vertex)
                        {
                            result_primitive.tangents.push_back(
                                {.x = values[vertex * 4], .y = values[vertex * 4 + 1], .z = values[vertex * 4 + 2], .w = values[vertex * 4 + 3]});
                        }
                        break;
                    }
                    case cgltf_attribute_type_texcoord:
                        if (entry.index == 0)
                        {
                            const std::vector<float> values = read_floats(accessor, 2);
                            for (std::size_t vertex = 0; vertex < accessor->count; ++vertex)
                            {
                                result_primitive.uvs.push_back({.x = values[vertex * 2], .y = values[vertex * 2 + 1]});
                            }
                        }
                        break;
                    case cgltf_attribute_type_joints:
                        if (entry.index < 2)
                        {
                            joints[static_cast<std::size_t>(entry.index)] = accessor;
                        }
                        break;
                    case cgltf_attribute_type_weights:
                        if (entry.index < 2)
                        {
                            weights[static_cast<std::size_t>(entry.index)] = accessor;
                        }
                        break;
                    default:
                        break;
                }
            }
            const std::size_t vertices = result_primitive.positions.size();
            if (vertices == 0)
            {
                scene.warnings.push_back(std::format("{}: no positions, skipped", location));
                continue;
            }

            // Joints and weights: four per set, both sets when both are given.
            const std::uint32_t sets = joints[0] != nullptr && weights[0] != nullptr ? (joints[1] != nullptr && weights[1] != nullptr ? 2U : 1U) : 0U;
            result_primitive.influences = sets * 4;
            for (std::size_t vertex = 0; vertex < vertices && sets > 0; ++vertex)
            {
                for (std::uint32_t set = 0; set < sets; ++set)
                {
                    std::array<cgltf_uint, 4> indices{};
                    std::array<float, 4> amounts{};
                    if (vertex < joints[set]->count)
                    {
                        cgltf_accessor_read_uint(joints[set], vertex, indices.data(), 4);
                    }
                    if (vertex < weights[set]->count)
                    {
                        cgltf_accessor_read_float(weights[set], vertex, amounts.data(), 4);
                    }
                    result_primitive.joints.insert(result_primitive.joints.end(), indices.begin(), indices.end());
                    result_primitive.weights.insert(result_primitive.weights.end(), amounts.begin(), amounts.end());
                }
            }

            // Indices (sequential without an accessor).
            if (primitive.indices != nullptr)
            {
                for (std::size_t item = 0; item < primitive.indices->count; ++item)
                {
                    result_primitive.indices.push_back(static_cast<std::uint32_t>(cgltf_accessor_read_index(primitive.indices, item)));
                }
            }
            else
            {
                for (std::size_t item = 0; item < vertices; ++item)
                {
                    result_primitive.indices.push_back(static_cast<std::uint32_t>(item));
                }
            }

            // Morph targets.
            for (std::size_t target = 0; target < primitive.targets_count; ++target)
            {
                ImportedMorphTarget morph{.name = target < mesh.target_names_count && mesh.target_names[target] != nullptr ? mesh.target_names[target]
                                                                                                                           : std::format("target_{}", target)};
                for (std::size_t attribute = 0; attribute < primitive.targets[target].attributes_count; ++attribute)
                {
                    const cgltf_attribute& entry = primitive.targets[target].attributes[attribute];
                    std::vector<Vector3>* destination = entry.type == cgltf_attribute_type_position ? &morph.positions
                                                        : entry.type == cgltf_attribute_type_normal ? &morph.normals
                                                        : entry.type == cgltf_attribute_type_tangent ? &morph.tangents
                                                                                                     : nullptr;
                    if (destination == nullptr)
                    {
                        continue;
                    }
                    const std::vector<float> values = read_floats(entry.data, 3);
                    for (std::size_t vertex = 0; vertex < entry.data->count; ++vertex)
                    {
                        destination->push_back({.x = values[vertex * 3], .y = values[vertex * 3 + 1], .z = values[vertex * 3 + 2]});
                    }
                }
                if (morph.positions.size() != vertices)
                {
                    morph.positions.resize(vertices);
                }
                result_primitive.morph_targets.push_back(std::move(morph));
            }
            imported.primitives.push_back(std::move(result_primitive));
        }
        scene.meshes.push_back(std::move(imported));
    }

    // Animations.
    for (std::size_t index = 0; index < data.animations_count; ++index)
    {
        const cgltf_animation& animation = data.animations[index];
        ImportedClip clip{.name = animation.name != nullptr ? animation.name : std::format("animation_{}", index)};
        for (std::size_t channel_index = 0; channel_index < animation.channels_count; ++channel_index)
        {
            const cgltf_animation_channel& channel = animation.channels[channel_index];
            if (channel.target_node == nullptr || channel.sampler == nullptr)
            {
                continue;
            }
            const cgltf_animation_sampler& sampler = *channel.sampler;
            ImportedChannel imported{.node = node_index(channel.target_node)};
            switch (channel.target_path)
            {
                case cgltf_animation_path_type_translation: imported.target = TrackTarget::TRANSLATION; imported.components = 3; break;
                case cgltf_animation_path_type_rotation: imported.target = TrackTarget::ROTATION; imported.components = 4; break;
                case cgltf_animation_path_type_scale: imported.target = TrackTarget::SCALE; imported.components = 3; break;
                case cgltf_animation_path_type_weights:
                    imported.target = TrackTarget::MORPH_WEIGHT;
                    imported.components = channel.target_node->mesh != nullptr && channel.target_node->mesh->primitives_count > 0
                                              ? static_cast<std::uint32_t>(channel.target_node->mesh->primitives[0].targets_count)
                                              : 0U;
                    break;
                default:
                    continue;
            }
            imported.interpolation = sampler.interpolation == cgltf_interpolation_type_step           ? Interpolation::STEP
                                     : sampler.interpolation == cgltf_interpolation_type_cubic_spline ? Interpolation::CUBIC_SPLINE
                                                                                                       : Interpolation::LINEAR;
            imported.times = read_floats(sampler.input, 1);
            const std::size_t per_key = imported.components * (imported.interpolation == Interpolation::CUBIC_SPLINE ? 3U : 1U);
            if (imported.components == 0 || sampler.output->count * cgltf_num_components(sampler.output->type) != imported.times.size() * per_key)
            {
                scene.warnings.push_back(std::format("animation '{}' channel {}: its values do not match its keys, skipped", clip.name, channel_index));
                continue;
            }
            imported.values = read_floats(sampler.output, cgltf_num_components(sampler.output->type));
            clip.duration = std::max(clip.duration, imported.times.empty() ? 0.0F : imported.times.back());
            clip.channels.push_back(std::move(imported));
        }
        scene.clips.push_back(std::move(clip));
    }
    return scene;
}

} // namespace

auto
gltf_unsafe_for_assimp(const ImportSource& source) -> std::optional<std::string>
{
    // Parsed, its buffers loaded and validated by cgltf, then every skin's inverse bind matrices present.
    cgltf_options options{};
    DataOwner owner;
    const std::string path = source.path.string();
    cgltf_result result = cgltf_parse(&options, source.bytes.data(), source.bytes.size(), &owner.data);
    if (result == cgltf_result_success)
    {
        result = cgltf_load_buffers(&options, owner.data, path.c_str());
    }
    if (result == cgltf_result_success)
    {
        result = cgltf_validate(owner.data);
    }
    if (result != cgltf_result_success)
    {
        return std::format("cgltf finds it invalid: {}", describe(result));
    }
    for (std::size_t index = 0; index < owner.data->skins_count; ++index)
    {
        if (owner.data->skins[index].inverse_bind_matrices == nullptr)
        {
            return std::format("skin {} has no inverseBindMatrices (optional in glTF 2.0, which assimp 6.0.6 dereferences): read it with the glTF importer",
                               index);
        }
    }
    return std::nullopt;
}

auto
make_gltf_importer() -> std::unique_ptr<ImporterPlugin>
{
    return std::make_unique<GltfImporter>();
}

} // namespace gfx::animation
