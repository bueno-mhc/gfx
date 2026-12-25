// The scene cooker: images cooked once per use, materials naming their textures, meshes built from their primitives —
// vertices quantized into MeshAsset's layout, deduplicated, triangles ordered for the vertex cache and against overdraw,
// vertices ordered for fetch — each written by the runtime types' writers.
module;

#include "scene_codec.hpp"

module gfx.assets.import;

import std;
import gfx.core.binary;
import gfx.core.jobs;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

/// The texture class of a material slot: what the image is cooked as.
enum class TextureUse : std::uint8_t
{
    COLOR,
    NORMAL,
    DATA,
};

/// The class of @p slot.
[[nodiscard]] constexpr auto
use_of(MaterialTexture slot) noexcept -> TextureUse
{
    switch (slot)
    {
        case MaterialTexture::BASE_COLOR:
        case MaterialTexture::EMISSIVE:
        case MaterialTexture::SPECULAR_COLOR:
        case MaterialTexture::SHEEN_COLOR:
            return TextureUse::COLOR;
        case MaterialTexture::NORMAL:
        case MaterialTexture::CLEARCOAT_NORMAL:
            return TextureUse::NORMAL;
        default:
            return TextureUse::DATA;
    }
}

/// The name of @p use in keys.
[[nodiscard]] constexpr auto
use_name(TextureUse use) noexcept -> std::string_view
{
    return use == TextureUse::COLOR ? "COLOR" : use == TextureUse::NORMAL ? "NORMAL" : "DATA";
}

/// @p value clamped to [-1, 1] as a snorm16.
[[nodiscard]] auto
snorm16(float value) noexcept -> std::int16_t
{
    return static_cast<std::int16_t>(std::lround(std::clamp(value, -1.0F, 1.0F) * 32767.0F));
}

/// @p vector (unit) as octahedral snorm16 × 2.
[[nodiscard]] auto
octahedral(std::array<float, 3> vector) noexcept -> std::array<std::int16_t, 2>
{
    const float length = std::abs(vector[0]) + std::abs(vector[1]) + std::abs(vector[2]);
    if (!(length > 0.0F))
    {
        return {0, snorm16(1.0F)};
    }
    float x = vector[0] / length;
    float y = vector[1] / length;
    if (vector[2] < 0.0F)
    {
        const float folded_x = (1.0F - std::abs(y)) * (x >= 0.0F ? 1.0F : -1.0F);
        const float folded_y = (1.0F - std::abs(x)) * (y >= 0.0F ? 1.0F : -1.0F);
        x = folded_x;
        y = folded_y;
    }
    return {snorm16(x), snorm16(y)};
}

/// @p value in [0, 1] as a unorm8.
[[nodiscard]] auto
unorm8(float value) noexcept -> std::uint8_t
{
    return static_cast<std::uint8_t>(std::lround(std::clamp(value, 0.0F, 1.0F) * 255.0F));
}

/// The vertices of @p primitive in the layout of @p attributes (missing attributes defaulted).
[[nodiscard]] auto
layout_vertices(const ImportedPrimitive& primitive,
                MeshAttribute attributes) -> std::vector<std::byte>
{
    const std::uint32_t stride = mesh_vertex_stride(attributes);
    std::vector<std::byte> vertices(primitive.positions.size() * stride);
    for (std::size_t vertex = 0; vertex < primitive.positions.size(); ++vertex)
    {
        const std::span<std::byte> out = std::span{vertices}.subspan(vertex * stride, stride);
        std::size_t offset = 0;
        for (const float value : primitive.positions[vertex])
        {
            store_little_endian<float>(out, offset, value);
            offset += 4;
        }
        if (has_any(attributes, MeshAttribute::NORMAL))
        {
            const std::array<std::int16_t, 2> normal = octahedral(primitive.normals.empty() ? std::array{0.0F, 0.0F, 1.0F} : primitive.normals[vertex]);
            store_little_endian<std::int16_t>(out, offset, normal[0]);
            store_little_endian<std::int16_t>(out, offset + 2, normal[1]);
            offset += 4;
        }
        if (has_any(attributes, MeshAttribute::TANGENT))
        {
            const std::array<float, 4> tangent = primitive.tangents.empty() ? std::array{1.0F, 0.0F, 0.0F, 1.0F} : primitive.tangents[vertex];
            const std::array<std::int16_t, 2> direction = octahedral({tangent[0], tangent[1], tangent[2]});
            store_little_endian<std::int16_t>(out, offset, direction[0]);
            store_little_endian<std::int16_t>(out, offset + 2, direction[1]);
            store_little_endian<std::int16_t>(out, offset + 4, snorm16(tangent[3] < 0.0F ? -1.0F : 1.0F));
            store_little_endian<std::int16_t>(out, offset + 6, 0);
            offset += 8;
        }
        for (const auto& [attribute, uvs] : {std::pair{MeshAttribute::UV0, &primitive.uv0}, std::pair{MeshAttribute::UV1, &primitive.uv1}})
        {
            if (has_any(attributes, attribute))
            {
                const std::array<float, 2> uv = uvs->empty() ? std::array{0.0F, 0.0F} : (*uvs)[vertex];
                store_little_endian<std::uint16_t>(out, offset, gfx_quantize_half(uv[0]));
                store_little_endian<std::uint16_t>(out, offset + 2, gfx_quantize_half(uv[1]));
                offset += 4;
            }
        }
        if (has_any(attributes, MeshAttribute::COLOR))
        {
            const std::array<float, 4> color = primitive.colors.empty() ? std::array{1.0F, 1.0F, 1.0F, 1.0F} : primitive.colors[vertex];
            for (std::size_t channel = 0; channel < 4; ++channel)
            {
                out[offset + channel] = static_cast<std::byte>(unorm8(color[channel]));
            }
            offset += 4;
        }
        if (has_any(attributes, MeshAttribute::SKIN))
        {
            const std::array<std::uint16_t, 4> joints = primitive.joints.empty() ? std::array<std::uint16_t, 4>{} : primitive.joints[vertex];
            std::array<float, 4> weights = primitive.weights.empty() ? std::array{1.0F, 0.0F, 0.0F, 0.0F} : primitive.weights[vertex];
            for (std::size_t at = 0; at < 4; ++at)
            {
                store_little_endian<std::uint16_t>(out, offset + at * 2, joints[at]);
            }
            // Weights to unorm8 summing to exactly 255 (the remainder on the largest).
            const float sum = weights[0] + weights[1] + weights[2] + weights[3];
            std::array<int, 4> quantized{};
            int total = 0;
            for (std::size_t at = 0; at < 4; ++at)
            {
                quantized[at] = sum > 0.0F ? static_cast<int>(std::lround(std::max(weights[at], 0.0F) / sum * 255.0F)) : (at == 0 ? 255 : 0);
                total += quantized[at];
            }
            quantized[static_cast<std::size_t>(std::ranges::max_element(quantized) - quantized.begin())] += 255 - total;
            for (std::size_t at = 0; at < 4; ++at)
            {
                out[offset + 8 + at] = static_cast<std::byte>(std::clamp(quantized[at], 0, 255));
            }
            offset += 12;
        }
    }
    return vertices;
}

/// The attributes @p mesh's primitives have between them.
[[nodiscard]] auto
attributes_of(const ImportedMeshData& mesh) noexcept -> MeshAttribute
{
    MeshAttribute attributes = MeshAttribute::POSITION;
    for (const ImportedPrimitive& primitive : mesh.primitives)
    {
        attributes = attributes | (primitive.normals.empty() ? MeshAttribute::NONE : MeshAttribute::NORMAL) |
                     (primitive.tangents.empty() ? MeshAttribute::NONE : MeshAttribute::TANGENT) | (primitive.uv0.empty() ? MeshAttribute::NONE : MeshAttribute::UV0) |
                     (primitive.uv1.empty() ? MeshAttribute::NONE : MeshAttribute::UV1) | (primitive.colors.empty() ? MeshAttribute::NONE : MeshAttribute::COLOR) |
                     (primitive.joints.empty() || primitive.weights.empty() ? MeshAttribute::NONE : MeshAttribute::SKIN);
    }
    return attributes;
}

/// @p mesh as a MeshAsset: primitives as submeshes over one vertex buffer; material slots in the order the primitives use
/// them (@p slots receives the scene's material of each: NO_IMPORTED_INDEX for the default one).
[[nodiscard]] auto
build_mesh(const ImportedMeshData& mesh,
           const SceneCookSettings& settings,
           std::vector<std::uint32_t>& slots) -> std::expected<MeshAsset, ImportError>
{
    MeshAsset asset{};
    asset.attributes = attributes_of(mesh);
    const std::uint32_t stride = asset.stride();
    std::vector<std::byte> vertices;
    std::vector<std::uint32_t> indices;
    for (const ImportedPrimitive& primitive : mesh.primitives)
    {
        const auto has = [&](std::size_t count) { return count == 0 || count == primitive.positions.size(); };
        if (primitive.positions.empty() || !has(primitive.normals.size()) || !has(primitive.tangents.size()) || !has(primitive.uv0.size()) ||
            !has(primitive.uv1.size()) || !has(primitive.colors.size()) || !has(primitive.joints.size()) || !has(primitive.weights.size()) ||
            primitive.indices.size() % 3 != 0 || std::ranges::any_of(primitive.indices, [&](std::uint32_t index) { return index >= primitive.positions.size(); }))
        {
            return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("mesh '{}': a primitive whose attributes or indices disagree", mesh.name));
        }
        // Deduplicated within the primitive, then appended.
        std::vector<std::byte> laid_out = layout_vertices(primitive, asset.attributes);
        std::vector<std::uint32_t> remap(primitive.positions.size());
        const auto unique = static_cast<std::size_t>(
            gfx_mesh_generate_remap(remap.data(), primitive.indices.data(), primitive.indices.size(), laid_out.data(), primitive.positions.size(), stride));
        std::vector<std::byte> deduplicated(unique * stride);
        gfx_mesh_remap_vertices(deduplicated.data(), laid_out.data(), primitive.positions.size(), stride, remap.data());
        std::vector<std::uint32_t> local(primitive.indices.size());
        gfx_mesh_remap_indices(local.data(), primitive.indices.data(), local.size(), remap.data());
        const auto base = static_cast<std::uint32_t>(vertices.size() / stride);
        vertices.insert(vertices.end(), deduplicated.begin(), deduplicated.end());
        const std::uint32_t material = primitive.material;
        const auto found = std::ranges::find(slots, material);
        const auto slot = static_cast<std::uint32_t>(found - slots.begin());
        if (found == slots.end())
        {
            slots.push_back(material);
        }
        asset.submeshes.push_back(MeshSubmesh{.first_index = static_cast<std::uint32_t>(indices.size()), .index_count = static_cast<std::uint32_t>(local.size()),
                                              .material = slot});
        for (const std::uint32_t index : local)
        {
            indices.push_back(base + index);
        }
    }
    const std::size_t vertex_count = vertices.size() / stride;
    if (vertex_count > MAXIMUM_MESH_VERTICES || indices.size() > MAXIMUM_MESH_INDICES)
    {
        return import_failure(ImportErrorCode::LIMIT_EXCEEDED, std::format("mesh '{}' has more vertices or indices than a cooked mesh holds", mesh.name));
    }
    // Triangles ordered within each submesh; vertices ordered by first use.
    if (settings.optimize)
    {
        for (const MeshSubmesh& submesh : asset.submeshes)
        {
            gfx_mesh_optimize_triangles(indices.data() + submesh.first_index, submesh.index_count, vertices.data(), vertex_count, stride, settings.overdraw_threshold);
        }
        std::vector<std::uint32_t> remap(vertex_count);
        const auto used = static_cast<std::size_t>(gfx_mesh_fetch_remap(remap.data(), indices.data(), indices.size(), vertex_count));
        std::vector<std::byte> ordered(used * stride);
        gfx_mesh_remap_vertices(ordered.data(), vertices.data(), vertex_count, stride, remap.data());
        gfx_mesh_remap_indices(indices.data(), indices.data(), indices.size(), remap.data());
        vertices = std::move(ordered);
    }
    asset.vertex_count = static_cast<std::uint32_t>(vertices.size() / stride);
    asset.vertices = std::move(vertices);
    asset.index_bytes = asset.vertex_count <= 65536 ? 2 : 4;
    asset.indices.resize(indices.size() * asset.index_bytes);
    for (std::size_t at = 0; at < indices.size(); ++at)
    {
        if (asset.index_bytes == 2)
        {
            store_little_endian<std::uint16_t>(asset.indices, at * 2, static_cast<std::uint16_t>(indices[at]));
        }
        else
        {
            store_little_endian<std::uint32_t>(asset.indices, at * 4, indices[at]);
        }
    }
    asset.bounds_minimum = {std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
    asset.bounds_maximum = {std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest()};
    for (std::uint32_t vertex = 0; vertex < asset.vertex_count; ++vertex)
    {
        const std::array<float, 3> position = asset.position(vertex);
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            asset.bounds_minimum[axis] = std::min(asset.bounds_minimum[axis], position[axis]);
            asset.bounds_maximum[axis] = std::max(asset.bounds_maximum[axis], position[axis]);
        }
    }
    return asset;
}

} // namespace

auto
cook_scene(const ImportedScene& scene,
           const SceneCookSettings& settings,
           const ImporterRegistry& registry,
           const ImportContext& context,
           JobScheduler* scheduler) -> std::expected<CookedScene, ImportError>
{
    if (settings.collision && *settings.collision != PhysicsShapeKind::TRIANGLE_MESH && *settings.collision != PhysicsShapeKind::CONVEX_HULL)
    {
        return import_failure(ImportErrorCode::INVALID_CONTENT, "a scene's collision shapes are TRIANGLE_MESH or CONVEX_HULL");
    }
    // Textures: each image cooked once per class of use (color, normal map, data), in image then class order.
    CookedScene cooked;
    std::map<std::pair<std::uint32_t, TextureUse>, std::uint32_t> textures;
    for (const ImportedMaterial& material : scene.materials)
    {
        for (std::size_t slot = 0; slot < MATERIAL_TEXTURE_SLOTS; ++slot)
        {
            const std::uint32_t image = material.textures[slot].image;
            if (image == NO_IMPORTED_INDEX)
            {
                continue;
            }
            if (image >= scene.images.size())
            {
                return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("material '{}' names image {} of {}", material.name, image, scene.images.size()));
            }
            textures.emplace(std::pair{image, use_of(static_cast<MaterialTexture>(slot))}, 0U);
        }
    }
    for (auto& [key, index] : textures)
    {
        if (context.cancelled())
        {
            return import_failure(ImportErrorCode::CANCELLED, "cancelled");
        }
        const auto [image, use] = key;
        const ImportedImage& source = scene.images[image];
        const std::string path = source.name.empty() ? std::format("image{}", image) : source.name;
        const TextureImportSettings import_settings{.color_space = use == TextureUse::COLOR ? TextureColorSpace::SRGB : TextureColorSpace::LINEAR};
        std::expected<ImportedTexture, ImportError> texture = registry.import_texture(ByteSource{.bytes = source.bytes, .path = path}, import_settings, context);
        if (!texture)
        {
            return std::unexpected(texture.error());
        }
        TextureCookSettings cook = settings.textures;
        cook.content = use == TextureUse::NORMAL ? TextureContent::NORMAL_MAP : use == TextureUse::DATA ? TextureContent::DATA : TextureContent::COLOR;
        std::expected<std::vector<std::byte>, ImportError> bytes = cook_texture(*texture, cook, scheduler);
        if (!bytes)
        {
            return std::unexpected(bytes.error());
        }
        index = static_cast<std::uint32_t>(cooked.assets.size());
        cooked.assets.push_back(CookedSceneAsset{.key = std::format("texture/{}/{}", image, use_name(use)),
                                                 .name = source.name,
                                                 .type = asset_type_id<TextureAsset>(),
                                                 .bytes = std::move(*bytes)});
    }

    // Materials: their textures as their dependencies, each once, in slot order.
    std::vector<std::uint32_t> materials(scene.materials.size());
    for (std::size_t index = 0; index < scene.materials.size(); ++index)
    {
        const ImportedMaterial& source = scene.materials[index];
        MaterialAsset material{};
        material.base_color = source.base_color;
        material.emissive = source.emissive;
        material.emissive_strength = source.emissive_strength;
        material.metallic = source.metallic;
        material.roughness = source.roughness;
        material.normal_scale = source.normal_scale;
        material.occlusion_strength = source.occlusion_strength;
        material.alpha_cutoff = source.alpha_cutoff;
        material.alpha_mode = source.alpha_mode;
        material.flags = source.flags;
        material.extensions = source.extensions;
        material.factors = source.factors;
        std::vector<std::uint32_t> dependencies;
        for (std::size_t slot = 0; slot < MATERIAL_TEXTURE_SLOTS; ++slot)
        {
            const ImportedMaterialTexture& texture = source.textures[slot];
            if (texture.image == NO_IMPORTED_INDEX)
            {
                continue;
            }
            const std::uint32_t asset = textures.at({texture.image, use_of(static_cast<MaterialTexture>(slot))});
            const auto found = std::ranges::find(dependencies, asset);
            material.textures[slot] = MaterialTextureSlot{.dependency = static_cast<std::uint32_t>(found - dependencies.begin()),
                                                          .texcoord = texture.texcoord,
                                                          .transform = texture.transform};
            if (found == dependencies.end())
            {
                dependencies.push_back(asset);
            }
        }
        materials[index] = static_cast<std::uint32_t>(cooked.assets.size());
        cooked.assets.push_back(CookedSceneAsset{.key = std::format("material/{}", index),
                                                 .name = source.name,
                                                 .type = asset_type_id<MaterialAsset>(),
                                                 .bytes = write_material(material),
                                                 .dependencies = std::move(dependencies)});
    }
    std::optional<std::uint32_t> default_material;

    // The cooked material a mesh's primitive is drawn with (the default one, made once, for primitives without one).
    const auto material_asset = [&](std::uint32_t material,
                                    std::string_view mesh_name) -> std::expected<std::uint32_t, ImportError> {
        if (material == NO_IMPORTED_INDEX)
        {
            if (!default_material)
            {
                default_material = static_cast<std::uint32_t>(cooked.assets.size());
                cooked.assets.push_back(CookedSceneAsset{.key = "material/default", .type = asset_type_id<MaterialAsset>(), .bytes = write_material(MaterialAsset{})});
            }
            return *default_material;
        }
        if (material < materials.size())
        {
            return materials[material];
        }
        return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("mesh '{}' names material {} of {}", mesh_name, material, materials.size()));
    };

    // Meshes: their material slots as their dependencies; large ones as virtualized geometry.
    for (std::size_t index = 0; index < scene.meshes.size(); ++index)
    {
        if (context.cancelled())
        {
            return import_failure(ImportErrorCode::CANCELLED, "cancelled");
        }
        const ImportedMeshData& source_mesh = scene.meshes[index];
        std::uint64_t triangles = 0;
        for (const ImportedPrimitive& primitive : source_mesh.primitives)
        {
            triangles += primitive.indices.size() / 3;
        }
        if (settings.geometry && triangles > 0 && triangles >= settings.geometry->minimum_triangles)
        {
            // A geometry mesh per primitive with triangles, its material a slot of the geometry's dependencies (each once).
            std::vector<GeometryMeshSource> sources;
            std::vector<std::uint32_t> dependencies;
            for (const ImportedPrimitive& primitive : source_mesh.primitives)
            {
                if (primitive.indices.empty())
                {
                    continue;
                }
                const std::expected<std::uint32_t, ImportError> material = material_asset(primitive.material, source_mesh.name);
                if (!material)
                {
                    return std::unexpected(material.error());
                }
                const auto found = std::ranges::find(dependencies, *material);
                sources.push_back(GeometryMeshSource{.positions = primitive.positions,
                                                     .normals = primitive.normals,
                                                     .uvs = primitive.uv0,
                                                     .indices = primitive.indices,
                                                     .material = static_cast<std::uint32_t>(found - dependencies.begin())});
                if (found == dependencies.end())
                {
                    dependencies.push_back(*material);
                }
            }
            const std::string pages_key = std::format("geometry/{}/pages", index);
            std::expected<CookedGeometry, ImportError> geometry =
                cook_geometry(sources, settings.geometry->cook, AssetKey{.guid = derive_asset_guid(settings.guid, pages_key), .variant = 0}, scheduler);
            if (!geometry)
            {
                ImportError error = geometry.error();
                error.message = std::format("mesh '{}' as virtualized geometry: {}", source_mesh.name, error.message);
                return std::unexpected(std::move(error));
            }
            cooked.assets.push_back(CookedSceneAsset{.key = std::format("geometry/{}", index),
                                                     .name = source_mesh.name,
                                                     .type = asset_type_id<GeometryAsset>(),
                                                     .bytes = std::move(geometry->head),
                                                     .dependencies = std::move(dependencies)});
            cooked.assets.push_back(CookedSceneAsset{.key = pages_key,
                                                     .name = source_mesh.name,
                                                     .type = AssetTypeId::from_name(GEOMETRY_PAGES_TYPE_NAME),
                                                     .bytes = std::move(geometry->pages)});
        }
        else
        {
            std::vector<std::uint32_t> slots;
            std::expected<MeshAsset, ImportError> mesh = build_mesh(source_mesh, settings, slots);
            if (!mesh)
            {
                return std::unexpected(mesh.error());
            }
            std::vector<std::uint32_t> dependencies;
            for (const std::uint32_t material : slots)
            {
                const std::expected<std::uint32_t, ImportError> asset = material_asset(material, source_mesh.name);
                if (!asset)
                {
                    return std::unexpected(asset.error());
                }
                dependencies.push_back(*asset);
            }
            std::expected<std::vector<std::byte>, AssetError> bytes = write_mesh(*mesh);
            if (!bytes)
            {
                return import_failure(ImportErrorCode::INTERNAL, std::format("mesh '{}': {}", source_mesh.name, bytes.error().message));
            }
            cooked.assets.push_back(CookedSceneAsset{.key = std::format("mesh/{}", index),
                                                     .name = source_mesh.name,
                                                     .type = asset_type_id<MeshAsset>(),
                                                     .bytes = std::move(*bytes),
                                                     .dependencies = std::move(dependencies)});
        }
        if (settings.collision)
        {
            // Its collision shape: every primitive's triangles as one mesh, or the hull of every position.
            PhysicsShapeData shape{.kind = *settings.collision};
            for (const ImportedPrimitive& primitive : scene.meshes[index].primitives)
            {
                const auto first = static_cast<std::uint32_t>(shape.points.size());
                shape.points.insert(shape.points.end(), primitive.positions.begin(), primitive.positions.end());
                for (std::size_t at = 0; shape.kind == PhysicsShapeKind::TRIANGLE_MESH && at + 2 < primitive.indices.size(); at += 3)
                {
                    shape.triangles.push_back({first + primitive.indices[at], first + primitive.indices[at + 1], first + primitive.indices[at + 2]});
                }
            }
            std::expected<std::vector<std::byte>, AssetError> collision = write_physics_shape(shape);
            if (!collision)
            {
                return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("mesh '{}' as a collision shape: {}", scene.meshes[index].name, collision.error().message));
            }
            cooked.assets.push_back(CookedSceneAsset{.key = std::format("collision/{}", index),
                                                     .name = scene.meshes[index].name,
                                                     .type = AssetTypeId::from_name(PHYSICS_ASSET_TYPE_NAME),
                                                     .bytes = std::move(*collision)});
        }
    }
    if (std::expected<void, ImportError> world = cook_scene_world(scene, settings, cooked); !world)
    {
        return std::unexpected(world.error());
    }
    return cooked;
}

} // namespace gfx::assets
