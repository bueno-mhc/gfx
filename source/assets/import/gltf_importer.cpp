// scene.cgltf: glTF 2.0 (.gltf, .glb) through cgltf — buffers and images read through the FileSource (or from the GLB and
// data URIs), the whole document validated by cgltf before anything is read, every accessor read through cgltf's checked
// readers; KHR_draco_mesh_compression decoded by Draco and EXT_meshopt_compression by meshoptimizer (scene_codec.cpp).
module;

#include <cgltf.h>

#include "scene_codec.hpp"

module gfx.assets.import;

import std;
import gfx.core.types;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

constexpr std::array<std::string_view, 2> EXTENSIONS{".gltf", ".glb"};

constexpr std::array<MagicBytes, 1> MAGICS{
    MagicBytes{.offset = 0, .bytes = std::string_view{"glTF", 4}},
};

constexpr ImporterInformation INFORMATION{
    .identifier = "scene.cgltf",
    .kind = ImportKind::SCENE,
    .version = Version{.major = 1, .minor = 1, .patch = 0}, // 1.1: material extensions and texture transforms
    .library = "cgltf",
    .library_version = "1.15",
    .license = "MIT",
    .extensions = EXTENSIONS,
    .magics = MAGICS,
    .capabilities = ImporterCapability::THREAD_SAFE | ImporterCapability::CANCELLATION | ImporterCapability::EXTERNAL_REFERENCES,
};

/// What cgltf's file callbacks read through.
struct FileContext
{
    const ImportContext* context = nullptr;
    std::string referencing{};
    std::optional<ImportError> failure{};
};

/// cgltf's results as words.
[[nodiscard]] auto
describe(cgltf_result result) -> std::string_view
{
    switch (result)
    {
        case cgltf_result_data_too_short: return "the data is too short";
        case cgltf_result_unknown_format: return "the format is not glTF";
        case cgltf_result_invalid_json: return "the JSON is invalid";
        case cgltf_result_invalid_gltf: return "the glTF is invalid";
        case cgltf_result_invalid_options: return "invalid options";
        case cgltf_result_file_not_found: return "a file was not found";
        case cgltf_result_io_error: return "a file could not be read";
        case cgltf_result_out_of_memory: return "out of memory";
        case cgltf_result_legacy_gltf: return "glTF 1.0 is not read";
        default: return "cgltf failed";
    }
}

/// Reads a buffer cgltf asks for through the FileSource.
auto
read_file(const cgltf_memory_options* /*memory*/,
          const cgltf_file_options* options,
          const char* path,
          cgltf_size* size,
          void** data) -> cgltf_result
{
    auto& files = *static_cast<FileContext*>(options->user_data);
    if (files.context->files == nullptr)
    {
        files.failure = ImportError{.code = ImportErrorCode::INPUT_OUTPUT, .message = std::format("'{}' references '{}', but no files may be read", files.referencing, path)};
        return cgltf_result_file_not_found;
    }
    std::expected<std::pair<std::string, std::vector<std::byte>>, ImportError> read = files.context->files->read(path, files.referencing, files.context->limits);
    if (!read)
    {
        files.failure = read.error();
        return cgltf_result_file_not_found;
    }
    void* copy = std::malloc(std::max<std::size_t>(read->second.size(), 1));
    if (copy == nullptr)
    {
        return cgltf_result_out_of_memory;
    }
    std::memcpy(copy, read->second.data(), read->second.size());
    *size = read->second.size();
    *data = copy;
    return cgltf_result_success;
}

/// Releases what read_file() read.
void
release_file(const cgltf_memory_options* /*memory*/,
             const cgltf_file_options* /*options*/,
             void* data)
{
    std::free(data);
}

/// cgltf's document, freed with it.
struct Document
{
    cgltf_data* data = nullptr;

    Document() = default;
    Document(const Document&) = delete;
    auto operator=(const Document&) -> Document& = delete;
    ~Document()
    {
        // cgltf frees each view's `data` with its allocator: the meshopt-decoded views point at the reader's storage.
        if (data != nullptr)
        {
            for (cgltf_size view = 0; view < data->buffer_views_count; ++view)
            {
                if (data->buffer_views[view].has_meshopt_compression)
                {
                    data->buffer_views[view].data = nullptr;
                }
            }
        }
        cgltf_free(data);
    }
};

/// The bytes of buffer view @p view (its decoded data when an extension filled it).
[[nodiscard]] auto
view_bytes(const cgltf_buffer_view* view) -> std::span<const std::byte>
{
    if (view->data != nullptr)
    {
        return {static_cast<const std::byte*>(view->data), static_cast<std::size_t>(view->size)};
    }
    if (view->buffer == nullptr || view->buffer->data == nullptr || view->offset + view->size > view->buffer->size)
    {
        return {};
    }
    return {static_cast<const std::byte*>(view->buffer->data) + view->offset, static_cast<std::size_t>(view->size)};
}

/// The glTF importer's work on one document.
class Reader
{
public:
    Reader(cgltf_data* data,
           const ByteSource& source,
           const SceneImportSettings& settings,
           const ImportContext& context)
        : m_data(data)
        , m_source(source)
        , m_settings(settings)
        , m_context(context)
    {
    }

    [[nodiscard]] auto read() -> std::expected<ImportedScene, ImportError>
    {
        if (const std::optional<ImportError> failure = decode_meshopt())
        {
            return std::unexpected(*failure);
        }
        ImportedScene scene;
        for (cgltf_size index = 0; index < m_data->images_count; ++index)
        {
            std::expected<ImportedImage, ImportError> image = read_image(m_data->images[index]);
            if (!image)
            {
                return std::unexpected(image.error());
            }
            scene.images.push_back(std::move(*image));
        }
        for (cgltf_size index = 0; index < m_data->materials_count; ++index)
        {
            scene.materials.push_back(read_material(m_data->materials[index]));
        }
        for (cgltf_size index = 0; index < m_data->meshes_count; ++index)
        {
            if (m_context.cancelled())
            {
                return import_failure(ImportErrorCode::CANCELLED, "cancelled", m_source.path);
            }
            std::expected<ImportedMeshData, ImportError> mesh = read_mesh(m_data->meshes[index]);
            if (!mesh)
            {
                return std::unexpected(mesh.error());
            }
            scene.meshes.push_back(std::move(*mesh));
        }
        for (cgltf_size index = 0; index < m_data->nodes_count; ++index)
        {
            scene.nodes.push_back(read_node(m_data->nodes[index]));
        }
        return scene;
    }

private:
    /// EXT_meshopt_compression: each compressed buffer view decoded into storage the view then points at.
    [[nodiscard]] auto decode_meshopt() -> std::optional<ImportError>
    {
        for (cgltf_size index = 0; index < m_data->buffer_views_count; ++index)
        {
            cgltf_buffer_view& view = m_data->buffer_views[index];
            if (!view.has_meshopt_compression)
            {
                continue;
            }
            const cgltf_meshopt_compression& compression = view.meshopt_compression;
            if (compression.buffer == nullptr || compression.buffer->data == nullptr || compression.offset + compression.size > compression.buffer->size ||
                compression.count * compression.stride > view.size || compression.stride == 0)
            {
                return ImportError{.code = ImportErrorCode::CORRUPT, .message = "a meshopt-compressed view outside its buffer", .path = m_source.path};
            }
            const int mode = compression.mode == cgltf_meshopt_compression_mode_attributes ? 0 : compression.mode == cgltf_meshopt_compression_mode_triangles ? 1 : 2;
            const int filter = compression.filter == cgltf_meshopt_compression_filter_octahedral   ? 1
                               : compression.filter == cgltf_meshopt_compression_filter_quaternion ? 2
                               : compression.filter == cgltf_meshopt_compression_filter_exponential ? 3
                                                                                                    : 0;
            std::vector<std::byte>& decoded = m_decoded.emplace_back(static_cast<std::size_t>(view.size));
            const auto* source = static_cast<const unsigned char*>(compression.buffer->data) + compression.offset;
            if (gfx_meshopt_decode(mode, filter, decoded.data(), compression.count, compression.stride, source, compression.size) != 0)
            {
                return ImportError{.code = ImportErrorCode::CORRUPT, .message = "a damaged meshopt-compressed view", .path = m_source.path};
            }
            view.data = decoded.data();
        }
        return std::nullopt;
    }

    /// An image's bytes: from a buffer view, a data URI or a file.
    [[nodiscard]] auto read_image(const cgltf_image& image) -> std::expected<ImportedImage, ImportError>
    {
        ImportedImage imported{.name = image.name != nullptr ? image.name : (image.uri != nullptr ? image.uri : ""),
                               .mime_type = image.mime_type != nullptr ? image.mime_type : ""};
        if (image.buffer_view != nullptr)
        {
            const std::span<const std::byte> bytes = view_bytes(image.buffer_view);
            if (bytes.empty())
            {
                return import_failure(ImportErrorCode::CORRUPT, "an image's buffer view lies outside its buffer", m_source.path);
            }
            imported.bytes.assign(bytes.begin(), bytes.end());
            return imported;
        }
        if (image.uri == nullptr)
        {
            return import_failure(ImportErrorCode::CORRUPT, "an image with neither a buffer view nor a URI", m_source.path);
        }
        const std::string_view uri = image.uri;
        if (uri.starts_with("data:"))
        {
            const std::size_t comma = uri.find(',');
            if (comma == std::string_view::npos || uri.substr(0, comma).find(";base64") == std::string_view::npos)
            {
                return import_failure(ImportErrorCode::UNSUPPORTED, "a data URI that is not base64", m_source.path);
            }
            const std::string_view encoded = uri.substr(comma + 1);
            const std::size_t size = encoded.size() / 4 * 3 - (encoded.ends_with("==") ? 2 : encoded.ends_with("=") ? 1 : 0);
            void* decoded = nullptr;
            cgltf_options options{};
            if (cgltf_load_buffer_base64(&options, size, encoded.data(), &decoded) != cgltf_result_success)
            {
                return import_failure(ImportErrorCode::CORRUPT, "a damaged base64 data URI", m_source.path);
            }
            const std::unique_ptr<void, decltype(&std::free)> owner{decoded, &std::free};
            const auto* begin = static_cast<const std::byte*>(decoded);
            imported.bytes.assign(begin, begin + size);
            return imported;
        }
        if (m_context.files == nullptr)
        {
            return import_failure(ImportErrorCode::INPUT_OUTPUT, std::format("'{}' references the image '{}', but no files may be read", m_source.path, uri),
                                  m_source.path);
        }
        std::string decoded_uri{uri};
        decoded_uri.resize(cgltf_decode_uri(decoded_uri.data()));
        std::expected<std::pair<std::string, std::vector<std::byte>>, ImportError> read = m_context.files->read(decoded_uri, m_source.path, m_context.limits);
        if (!read)
        {
            return std::unexpected(read.error());
        }
        imported.bytes = std::move(read->second);
        return imported;
    }

    /// A material's parameters and texture uses.
    [[nodiscard]] auto read_material(const cgltf_material& material) const -> ImportedMaterial
    {
        ImportedMaterial imported{.name = material.name != nullptr ? material.name : ""};
        const auto use = [&](const cgltf_texture_view& view) -> ImportedMaterialTexture
        {
            if (view.texture == nullptr || view.texture->image == nullptr)
            {
                return {};
            }
            ImportedMaterialTexture texture{.image = static_cast<std::uint32_t>(cgltf_image_index(m_data, view.texture->image)),
                                            .texcoord = static_cast<std::uint32_t>(std::clamp(view.texcoord, 0, 1))};
            if (view.has_transform)
            {
                // KHR_texture_transform: its own texture coordinates replace the view's.
                const cgltf_texture_transform& transform = view.transform;
                texture.transform = {.offset = {transform.offset[0], transform.offset[1]},
                                     .rotation = transform.rotation,
                                     .scale = {transform.scale[0], transform.scale[1]}};
                if (transform.has_texcoord)
                {
                    texture.texcoord = static_cast<std::uint32_t>(std::clamp(transform.texcoord, 0, 1));
                }
                imported.extensions |= MaterialExtension::TEXTURE_TRANSFORM;
            }
            return texture;
        };
        const auto set = [&](MaterialTexture slot, const cgltf_texture_view& view) { imported.textures[std::to_underlying(slot)] = use(view); };
        if (material.has_pbr_metallic_roughness)
        {
            const cgltf_pbr_metallic_roughness& pbr = material.pbr_metallic_roughness;
            std::ranges::copy(pbr.base_color_factor, imported.base_color.begin());
            imported.metallic = pbr.metallic_factor;
            imported.roughness = pbr.roughness_factor;
            imported.textures[std::to_underlying(MaterialTexture::BASE_COLOR)] = use(pbr.base_color_texture);
            imported.textures[std::to_underlying(MaterialTexture::METALLIC_ROUGHNESS)] = use(pbr.metallic_roughness_texture);
        }
        imported.textures[std::to_underlying(MaterialTexture::NORMAL)] = use(material.normal_texture);
        imported.normal_scale = material.normal_texture.texture != nullptr ? material.normal_texture.scale : 1.0F;
        imported.textures[std::to_underlying(MaterialTexture::OCCLUSION)] = use(material.occlusion_texture);
        imported.occlusion_strength = material.occlusion_texture.texture != nullptr ? material.occlusion_texture.scale : 1.0F;
        imported.textures[std::to_underlying(MaterialTexture::EMISSIVE)] = use(material.emissive_texture);
        std::ranges::copy(material.emissive_factor, imported.emissive.begin());
        imported.emissive_strength = material.has_emissive_strength ? material.emissive_strength.emissive_strength : 1.0F;
        imported.alpha_mode = material.alpha_mode == cgltf_alpha_mode_mask    ? MaterialAlphaMode::MASK
                              : material.alpha_mode == cgltf_alpha_mode_blend ? MaterialAlphaMode::BLEND
                                                                              : MaterialAlphaMode::SOLID;
        imported.alpha_cutoff = material.alpha_cutoff;
        imported.flags = (material.double_sided ? MaterialFlag::DOUBLE_SIDED : MaterialFlag::NONE) | (material.unlit ? MaterialFlag::UNLIT : MaterialFlag::NONE);
        // The KHR_materials_* extensions cgltf parses (the specular-glossiness model and diffuse transmission are not read).
        MaterialExtensionFactors& factors = imported.factors;
        if (material.has_ior)
        {
            imported.extensions |= MaterialExtension::IOR;
            factors.ior = material.ior.ior;
        }
        if (material.has_specular)
        {
            imported.extensions |= MaterialExtension::SPECULAR;
            factors.specular = material.specular.specular_factor;
            std::ranges::copy(material.specular.specular_color_factor, factors.specular_color.begin());
            set(MaterialTexture::SPECULAR, material.specular.specular_texture);
            set(MaterialTexture::SPECULAR_COLOR, material.specular.specular_color_texture);
        }
        if (material.has_clearcoat)
        {
            imported.extensions |= MaterialExtension::CLEARCOAT;
            factors.clearcoat = material.clearcoat.clearcoat_factor;
            factors.clearcoat_roughness = material.clearcoat.clearcoat_roughness_factor;
            set(MaterialTexture::CLEARCOAT, material.clearcoat.clearcoat_texture);
            set(MaterialTexture::CLEARCOAT_ROUGHNESS, material.clearcoat.clearcoat_roughness_texture);
            set(MaterialTexture::CLEARCOAT_NORMAL, material.clearcoat.clearcoat_normal_texture);
        }
        if (material.has_sheen)
        {
            imported.extensions |= MaterialExtension::SHEEN;
            std::ranges::copy(material.sheen.sheen_color_factor, factors.sheen_color.begin());
            factors.sheen_roughness = material.sheen.sheen_roughness_factor;
            set(MaterialTexture::SHEEN_COLOR, material.sheen.sheen_color_texture);
            set(MaterialTexture::SHEEN_ROUGHNESS, material.sheen.sheen_roughness_texture);
        }
        if (material.has_transmission)
        {
            imported.extensions |= MaterialExtension::TRANSMISSION;
            factors.transmission = material.transmission.transmission_factor;
            set(MaterialTexture::TRANSMISSION, material.transmission.transmission_texture);
        }
        if (material.has_volume)
        {
            imported.extensions |= MaterialExtension::VOLUME;
            factors.thickness = material.volume.thickness_factor;
            // glTF's default (no attenuation) is +infinity, cgltf's FLT_MAX: stored as 0.
            const float distance = material.volume.attenuation_distance;
            factors.attenuation_distance = std::isfinite(distance) && distance < std::numeric_limits<float>::max() ? distance : 0.0F;
            std::ranges::copy(material.volume.attenuation_color, factors.attenuation_color.begin());
            set(MaterialTexture::THICKNESS, material.volume.thickness_texture);
        }
        if (material.has_anisotropy)
        {
            imported.extensions |= MaterialExtension::ANISOTROPY;
            factors.anisotropy = material.anisotropy.anisotropy_strength;
            factors.anisotropy_rotation = material.anisotropy.anisotropy_rotation;
            set(MaterialTexture::ANISOTROPY, material.anisotropy.anisotropy_texture);
        }
        if (material.has_iridescence)
        {
            imported.extensions |= MaterialExtension::IRIDESCENCE;
            factors.iridescence = material.iridescence.iridescence_factor;
            factors.iridescence_ior = material.iridescence.iridescence_ior;
            factors.iridescence_thickness_minimum = material.iridescence.iridescence_thickness_min;
            factors.iridescence_thickness_maximum = material.iridescence.iridescence_thickness_max;
            set(MaterialTexture::IRIDESCENCE, material.iridescence.iridescence_texture);
            set(MaterialTexture::IRIDESCENCE_THICKNESS, material.iridescence.iridescence_thickness_texture);
        }
        if (material.has_dispersion)
        {
            imported.extensions |= MaterialExtension::DISPERSION;
            factors.dispersion = material.dispersion.dispersion;
        }
        return imported;
    }

    /// A mesh's triangle primitives.
    [[nodiscard]] auto read_mesh(const cgltf_mesh& mesh) -> std::expected<ImportedMeshData, ImportError>
    {
        ImportedMeshData imported{.name = mesh.name != nullptr ? mesh.name : ""};
        for (cgltf_size index = 0; index < mesh.primitives_count; ++index)
        {
            const cgltf_primitive& primitive = mesh.primitives[index];
            if (primitive.type != cgltf_primitive_type_triangles)
            {
                m_context.warn(std::format("'{}': mesh '{}' primitive {}: not triangles (skipped)", m_source.path, imported.name, index));
                continue;
            }
            std::expected<ImportedPrimitive, ImportError> read = primitive.has_draco_mesh_compression ? read_draco(primitive) : read_primitive(primitive);
            if (!read)
            {
                return std::unexpected(read.error());
            }
            read->material = primitive.material != nullptr ? static_cast<std::uint32_t>(cgltf_material_index(m_data, primitive.material)) : NO_IMPORTED_INDEX;
            imported.primitives.push_back(std::move(*read));
        }
        if (imported.primitives.empty())
        {
            return import_failure(ImportErrorCode::UNSUPPORTED, std::format("mesh '{}' has no triangles", imported.name), m_source.path);
        }
        return imported;
    }

    /// An accessor's elements as arrays of @p Components floats (sparse and normalized accessors through cgltf's unpacker).
    template<std::size_t Components>
    [[nodiscard]] auto read_floats(const cgltf_accessor* accessor,
                                   std::vector<std::array<float, Components>>& output,
                                   cgltf_size vertices) const -> bool
    {
        if (accessor->count != vertices || cgltf_num_components(accessor->type) != Components)
        {
            return false;
        }
        std::vector<float> flat(static_cast<std::size_t>(vertices) * Components);
        if (cgltf_accessor_unpack_floats(accessor, flat.data(), flat.size()) != flat.size())
        {
            return false;
        }
        output.resize(static_cast<std::size_t>(vertices));
        for (std::size_t at = 0; at < output.size(); ++at)
        {
            std::copy_n(flat.begin() + static_cast<std::ptrdiff_t>(at * Components), Components, output[at].begin());
        }
        return std::ranges::all_of(flat, [](float value) { return std::isfinite(value); });
    }

    /// A primitive read from its accessors.
    [[nodiscard]] auto read_primitive(const cgltf_primitive& primitive) const -> std::expected<ImportedPrimitive, ImportError>
    {
        const cgltf_accessor* position = nullptr;
        for (cgltf_size at = 0; at < primitive.attributes_count; ++at)
        {
            if (primitive.attributes[at].type == cgltf_attribute_type_position)
            {
                position = primitive.attributes[at].data;
            }
        }
        if (position == nullptr || position->count == 0 || position->count > MAXIMUM_MESH_VERTICES)
        {
            return import_failure(position == nullptr ? ImportErrorCode::CORRUPT : ImportErrorCode::LIMIT_EXCEEDED,
                                  "a primitive without positions, or with more than MAXIMUM_MESH_VERTICES", m_source.path);
        }
        const cgltf_size vertices = position->count;
        ImportedPrimitive imported;
        bool good = true;
        for (cgltf_size at = 0; at < primitive.attributes_count && good; ++at)
        {
            const cgltf_attribute& attribute = primitive.attributes[at];
            switch (attribute.type)
            {
                case cgltf_attribute_type_position:
                    good = read_floats(attribute.data, imported.positions, vertices);
                    break;
                case cgltf_attribute_type_normal:
                    good = read_floats(attribute.data, imported.normals, vertices);
                    break;
                case cgltf_attribute_type_tangent:
                    good = read_floats(attribute.data, imported.tangents, vertices);
                    break;
                case cgltf_attribute_type_texcoord:
                    good = attribute.index > 1 || read_floats(attribute.data, attribute.index == 0 ? imported.uv0 : imported.uv1, vertices);
                    break;
                case cgltf_attribute_type_color:
                    if (attribute.index == 0)
                    {
                        if (cgltf_num_components(attribute.data->type) == 3)
                        {
                            std::vector<std::array<float, 3>> rgb;
                            good = read_floats(attribute.data, rgb, vertices);
                            for (const std::array<float, 3>& color : rgb)
                            {
                                imported.colors.push_back({color[0], color[1], color[2], 1.0F});
                            }
                        }
                        else
                        {
                            good = read_floats(attribute.data, imported.colors, vertices);
                        }
                    }
                    break;
                case cgltf_attribute_type_joints:
                    if (attribute.index == 0)
                    {
                        good = attribute.data->count == vertices;
                        imported.joints.resize(static_cast<std::size_t>(vertices));
                        for (cgltf_size vertex = 0; vertex < vertices && good; ++vertex)
                        {
                            std::array<cgltf_uint, 4> values{};
                            good = cgltf_accessor_read_uint(attribute.data, vertex, values.data(), 4) != 0;
                            for (std::size_t component = 0; component < 4; ++component)
                            {
                                imported.joints[static_cast<std::size_t>(vertex)][component] = static_cast<std::uint16_t>(std::min<cgltf_uint>(values[component], 65535));
                            }
                        }
                    }
                    break;
                case cgltf_attribute_type_weights:
                    good = attribute.index > 0 || read_floats(attribute.data, imported.weights, vertices);
                    break;
                default:
                    break;
            }
        }
        if (!good)
        {
            return import_failure(ImportErrorCode::CORRUPT, "an attribute that does not match the positions or cannot be read", m_source.path);
        }
        if (primitive.indices != nullptr)
        {
            if (primitive.indices->count % 3 != 0 || primitive.indices->count > MAXIMUM_MESH_INDICES)
            {
                return import_failure(ImportErrorCode::CORRUPT, "indices that are not whole triangles, or too many", m_source.path);
            }
            imported.indices.resize(static_cast<std::size_t>(primitive.indices->count));
            for (cgltf_size at = 0; at < primitive.indices->count; ++at)
            {
                const cgltf_size index = cgltf_accessor_read_index(primitive.indices, at);
                if (index >= vertices)
                {
                    return import_failure(ImportErrorCode::CORRUPT, "an index past the vertices", m_source.path);
                }
                imported.indices[static_cast<std::size_t>(at)] = static_cast<std::uint32_t>(index);
            }
        }
        else
        {
            if (vertices % 3 != 0)
            {
                return import_failure(ImportErrorCode::CORRUPT, "unindexed triangles that are not whole", m_source.path);
            }
            imported.indices.resize(static_cast<std::size_t>(vertices));
            std::iota(imported.indices.begin(), imported.indices.end(), 0U);
        }
        scale_positions(imported);
        return imported;
    }

    /// A Draco-compressed primitive: its attributes and faces from the decoded mesh.
    [[nodiscard]] auto read_draco(const cgltf_primitive& primitive) const -> std::expected<ImportedPrimitive, ImportError>
    {
        const cgltf_draco_mesh_compression& compression = primitive.draco_mesh_compression;
        const std::span<const std::byte> bytes = compression.buffer_view != nullptr ? view_bytes(compression.buffer_view) : std::span<const std::byte>{};
        GfxDracoMesh* decoded = nullptr;
        unsigned points = 0;
        unsigned faces = 0;
        if (bytes.empty() || gfx_draco_decode(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), &decoded, &points, &faces) != 0)
        {
            return import_failure(ImportErrorCode::CORRUPT, "a damaged Draco mesh", m_source.path);
        }
        const std::unique_ptr<GfxDracoMesh, decltype(&gfx_draco_free)> owner{decoded, &gfx_draco_free};
        if (points == 0 || points > MAXIMUM_MESH_VERTICES || std::uint64_t{faces} * 3 > MAXIMUM_MESH_INDICES)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, "a Draco mesh larger than the limits", m_source.path);
        }
        ImportedPrimitive imported;
        bool good = true;
        const auto read = [&]<std::size_t Components>(int id, std::vector<std::array<float, Components>>& output)
        {
            output.resize(points);
            good = good && gfx_draco_attribute(decoded, id, Components, output.front().data()) == 0;
        };
        for (cgltf_size at = 0; at < compression.attributes_count && good; ++at)
        {
            const cgltf_attribute& attribute = compression.attributes[at];
            const int id = static_cast<int>(cgltf_accessor_index(m_data, attribute.data));
            switch (attribute.type)
            {
                case cgltf_attribute_type_position:
                    read(id, imported.positions);
                    break;
                case cgltf_attribute_type_normal:
                    read(id, imported.normals);
                    break;
                case cgltf_attribute_type_tangent:
                    read(id, imported.tangents);
                    break;
                case cgltf_attribute_type_texcoord:
                    if (attribute.index <= 1)
                    {
                        read(id, attribute.index == 0 ? imported.uv0 : imported.uv1);
                    }
                    break;
                case cgltf_attribute_type_color:
                    if (attribute.index == 0)
                    {
                        read(id, imported.colors);
                    }
                    break;
                case cgltf_attribute_type_joints:
                    if (attribute.index == 0)
                    {
                        imported.joints.resize(points);
                        good = gfx_draco_attribute_u16(decoded, id, imported.joints.front().data()) == 0;
                    }
                    break;
                case cgltf_attribute_type_weights:
                    if (attribute.index == 0)
                    {
                        read(id, imported.weights);
                    }
                    break;
                default:
                    break;
            }
        }
        if (!good || imported.positions.empty())
        {
            return import_failure(ImportErrorCode::CORRUPT, "a Draco mesh without the attributes the primitive names", m_source.path);
        }
        imported.indices.resize(std::size_t{faces} * 3);
        gfx_draco_indices(decoded, imported.indices.data());
        if (std::ranges::any_of(imported.indices, [&](std::uint32_t index) { return index >= points; }))
        {
            return import_failure(ImportErrorCode::CORRUPT, "a Draco face past the points", m_source.path);
        }
        scale_positions(imported);
        return imported;
    }

    /// The settings' scale applied to positions.
    void scale_positions(ImportedPrimitive& primitive) const
    {
        if (m_settings.scale != 1.0F)
        {
            for (std::array<float, 3>& position : primitive.positions)
            {
                for (float& value : position)
                {
                    value *= m_settings.scale;
                }
            }
        }
    }

    /// A node: its parent, mesh and transform (a matrix decomposed into translation, rotation and scale).
    [[nodiscard]] auto read_node(const cgltf_node& node) const -> ImportedSceneNode
    {
        ImportedSceneNode imported{.name = node.name != nullptr ? node.name : ""};
        imported.parent = node.parent != nullptr ? static_cast<std::uint32_t>(cgltf_node_index(m_data, node.parent)) : NO_IMPORTED_INDEX;
        imported.mesh = node.mesh != nullptr ? static_cast<std::uint32_t>(cgltf_mesh_index(m_data, node.mesh)) : NO_IMPORTED_INDEX;
        if (node.has_matrix)
        {
            const cgltf_float* matrix = node.matrix;
            imported.translation = {matrix[12], matrix[13], matrix[14]};
            std::array<std::array<float, 3>, 3> columns{};
            for (std::size_t column = 0; column < 3; ++column)
            {
                const std::array<float, 3> axis{matrix[column * 4], matrix[column * 4 + 1], matrix[column * 4 + 2]};
                const float length = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
                imported.scale[column] = length;
                for (std::size_t row = 0; row < 3; ++row)
                {
                    columns[column][row] = length > 0.0F ? axis[row] / length : 0.0F;
                }
            }
            // The rotation of the normalized columns (Shepperd's method).
            const float trace = columns[0][0] + columns[1][1] + columns[2][2];
            std::array<float, 4>& q = imported.rotation;
            if (trace > 0.0F)
            {
                const float s = std::sqrt(trace + 1.0F) * 2.0F;
                q = {(columns[1][2] - columns[2][1]) / s, (columns[2][0] - columns[0][2]) / s, (columns[0][1] - columns[1][0]) / s, 0.25F * s};
            }
            else if (columns[0][0] > columns[1][1] && columns[0][0] > columns[2][2])
            {
                const float s = std::sqrt(1.0F + columns[0][0] - columns[1][1] - columns[2][2]) * 2.0F;
                q = {0.25F * s, (columns[1][0] + columns[0][1]) / s, (columns[2][0] + columns[0][2]) / s, (columns[1][2] - columns[2][1]) / s};
            }
            else if (columns[1][1] > columns[2][2])
            {
                const float s = std::sqrt(1.0F + columns[1][1] - columns[0][0] - columns[2][2]) * 2.0F;
                q = {(columns[1][0] + columns[0][1]) / s, 0.25F * s, (columns[2][1] + columns[1][2]) / s, (columns[2][0] - columns[0][2]) / s};
            }
            else
            {
                const float s = std::sqrt(1.0F + columns[2][2] - columns[0][0] - columns[1][1]) * 2.0F;
                q = {(columns[2][0] + columns[0][2]) / s, (columns[2][1] + columns[1][2]) / s, 0.25F * s, (columns[0][1] - columns[1][0]) / s};
            }
        }
        else
        {
            if (node.has_translation)
            {
                std::ranges::copy(node.translation, imported.translation.begin());
            }
            if (node.has_rotation)
            {
                std::ranges::copy(node.rotation, imported.rotation.begin());
            }
            if (node.has_scale)
            {
                std::ranges::copy(node.scale, imported.scale.begin());
            }
        }
        for (float& value : imported.translation)
        {
            value *= m_settings.scale;
        }
        return imported;
    }

    cgltf_data* m_data = nullptr;
    const ByteSource& m_source;
    const SceneImportSettings& m_settings;
    const ImportContext& m_context;
    std::deque<std::vector<std::byte>> m_decoded{};
};

/// Reads glTF scenes.
class GltfImporter final : public SceneImporter
{
public:
    [[nodiscard]] auto information() const noexcept -> const ImporterInformation& override
    {
        return INFORMATION;
    }

    [[nodiscard]] auto probe(std::span<const std::byte> head,
                             std::string_view path) const noexcept -> ProbeResult override
    {
        // GLB by its signature; .gltf by its extension and a JSON object.
        const ProbeResult result = probe_by_information(INFORMATION, head, path);
        if (result == ProbeResult::POSSIBLE)
        {
            const auto first = std::ranges::find_if(head, [](std::byte byte) { return byte != std::byte{' '} && byte != std::byte{'\n'} && byte != std::byte{'\r'} && byte != std::byte{'\t'}; });
            return first != head.end() && *first == std::byte{'{'} ? ProbeResult::POSSIBLE : ProbeResult::NOT_THIS_FORMAT;
        }
        return result;
    }

    [[nodiscard]] auto import(const ByteSource& source,
                              const SceneImportSettings& settings,
                              const ImportContext& context) const noexcept -> std::expected<ImportedScene, ImportError> override
    {
        try
        {
            return read(source, settings, context);
        }
        catch (const std::bad_alloc&)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, "no memory for the scene", source.path);
        }
        catch (...)
        {
            return import_failure(ImportErrorCode::INTERNAL, "the scene could not be imported", source.path);
        }
    }

private:
    [[nodiscard]] static auto read(const ByteSource& source,
                                   const SceneImportSettings& settings,
                                   const ImportContext& context) -> std::expected<ImportedScene, ImportError>
    {
        if (context.cancelled())
        {
            return import_failure(ImportErrorCode::CANCELLED, "cancelled", source.path);
        }
        if (source.bytes.size() > context.limits.maximum_bytes)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, std::format("{} bytes, more than the limit of {}", source.bytes.size(), context.limits.maximum_bytes),
                                  source.path);
        }
        if (!std::isfinite(settings.scale) || settings.scale <= 0.0F)
        {
            return import_failure(ImportErrorCode::INVALID_CONTENT, "a scale that is not a positive number", source.path);
        }
        // Parsed, buffers loaded (through the FileSource), the whole document validated.
        FileContext files{.context = &context, .referencing = source.path};
        cgltf_options options{};
        options.file.read = &read_file;
        options.file.release = &release_file;
        options.file.user_data = &files;
        Document document;
        cgltf_result result = cgltf_parse(&options, source.bytes.data(), source.bytes.size(), &document.data);
        if (result != cgltf_result_success)
        {
            const bool certain = probe_by_information(INFORMATION, source.bytes, source.path) == ProbeResult::CERTAIN;
            const ImportErrorCode code = result == cgltf_result_out_of_memory     ? ImportErrorCode::LIMIT_EXCEEDED
                                         : result == cgltf_result_data_too_short  ? ImportErrorCode::TRUNCATED
                                         : result == cgltf_result_legacy_gltf     ? ImportErrorCode::UNSUPPORTED
                                         : result == cgltf_result_unknown_format && !certain ? ImportErrorCode::NOT_THIS_FORMAT
                                                                                              : ImportErrorCode::CORRUPT;
            return import_failure(code, std::format("cgltf: {}", describe(result)), source.path);
        }
        result = cgltf_load_buffers(&options, document.data, "");
        if (result != cgltf_result_success)
        {
            if (files.failure)
            {
                return std::unexpected(*files.failure);
            }
            return import_failure(result == cgltf_result_out_of_memory ? ImportErrorCode::LIMIT_EXCEEDED : ImportErrorCode::CORRUPT,
                                  std::format("cgltf: {}", describe(result)), source.path);
        }
        result = cgltf_validate(document.data);
        if (result != cgltf_result_success)
        {
            return import_failure(ImportErrorCode::CORRUPT, std::format("cgltf: {} (validation)", describe(result)), source.path);
        }
        return Reader{document.data, source, settings, context}.read();
    }
};

} // namespace

auto
make_gltf_importer() -> std::unique_ptr<SceneImporter>
{
    return std::make_unique<GltfImporter>();
}

} // namespace gfx::assets
