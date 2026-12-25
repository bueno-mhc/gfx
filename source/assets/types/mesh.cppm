/// @file mesh.cppm
/// @brief MeshAsset and MaterialAsset: a mesh cooked as interleaved, quantized vertices and indices compressed with
///        meshoptimizer's codecs (docs/asset-formats.md "Cooked meshes"), uploaded through the GpuSink as a vertex and an
///        index buffer, its submeshes naming material slots — its dependencies, in order; a material as metallic-roughness
///        PBR parameters with texture slots naming its dependencies ("Cooked materials").
export module gfx.assets.types:mesh;

import std;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.core;

export namespace gfx::assets
{

/// @brief Bytes attribute @p attribute takes in a vertex (0 for NONE or a combination).
[[nodiscard]] constexpr auto
mesh_attribute_bytes(MeshAttribute attribute) noexcept -> std::uint32_t
{
    switch (attribute)
    {
        case MeshAttribute::POSITION:
            return 12;
        case MeshAttribute::NORMAL:
        case MeshAttribute::UV0:
        case MeshAttribute::UV1:
        case MeshAttribute::COLOR:
            return 4;
        case MeshAttribute::TANGENT:
            return 8;
        case MeshAttribute::SKIN:
            return 12;
        default:
            return 0;
    }
}

/// @brief Where @p attribute starts in a vertex of @p attributes (std::nullopt when absent).
[[nodiscard]] constexpr auto
mesh_attribute_offset(MeshAttribute attributes,
                      MeshAttribute attribute) noexcept -> std::optional<std::uint32_t>
{
    if (!has_any(attributes, attribute))
    {
        return std::nullopt;
    }
    std::uint32_t offset = 0;
    for (std::uint32_t bit = 0; bit < 16; ++bit)
    {
        const auto each = static_cast<MeshAttribute>(1U << bit);
        if (each == attribute)
        {
            return offset;
        }
        if (has_any(attributes, each))
        {
            offset += mesh_attribute_bytes(each);
        }
    }
    return std::nullopt;
}

/// @brief Bytes of a vertex of @p attributes.
[[nodiscard]] constexpr auto
mesh_vertex_stride(MeshAttribute attributes) noexcept -> std::uint32_t
{
    std::uint32_t stride = 0;
    for (std::uint32_t bit = 0; bit < 16; ++bit)
    {
        const auto each = static_cast<MeshAttribute>(1U << bit);
        if (has_any(attributes, each))
        {
            stride += mesh_attribute_bytes(each);
        }
    }
    return stride;
}

/// @brief A range of a mesh's indices drawn with one material.
struct MeshSubmesh
{
    std::uint32_t first_index = 0; ///< Its first index.
    std::uint32_t index_count = 0; ///< Its indices (a multiple of 3).
    std::uint32_t material = 0;    ///< Its material slot (the mesh's dependency of that index).

    [[nodiscard]] auto operator==(const MeshSubmesh&) const -> bool = default;
};

/// @brief A mesh: its vertices and indices on the CPU, its buffers once uploaded.
struct MeshAsset
{
    static constexpr std::string_view ASSET_TYPE_NAME = "Mesh";

    MeshAttribute attributes = MeshAttribute::POSITION;   ///< What a vertex holds (see MeshAttribute for the layout).
    std::uint32_t vertex_count = 0;                       ///< Vertices.
    std::uint32_t index_bytes = 4;                        ///< 2 or 4.
    std::array<float, 3> bounds_minimum{};                ///< The positions' box.
    std::array<float, 3> bounds_maximum{};                ///< The positions' box.
    std::vector<MeshSubmesh> submeshes{};                 ///< Its submeshes, in index order.
    std::vector<std::byte> vertices{};                    ///< vertex_count × stride() bytes, interleaved.
    std::vector<std::byte> indices{};                     ///< index_bytes each.
    std::vector<UntypedAssetHandle> materials{};          ///< Its material slots: the handles of its dependencies, in order.
    GpuBufferHandle vertex_buffer{};                      ///< After upload().
    GpuBufferHandle index_buffer{};                       ///< After upload().
    std::uint64_t uploaded_bytes = 0;                     ///< Bytes of vertices then indices copied so far.

    /// @brief Reads a cooked mesh: CORRUPT for damaged ones, LIMIT_EXCEEDED above MAXIMUM_MESH_VERTICES/INDICES.
    static auto decode(const DecodeInput& input) -> std::expected<MeshAsset, AssetError>;

    /// @brief An empty mesh (nothing to draw).
    static auto placeholder() -> MeshAsset
    {
        return MeshAsset{};
    }

    /// @brief Makes its vertex buffer (VERTICES | STORAGE) and index buffer (INDICES | STORAGE) and copies them in parts
    ///        within the frame's staging: DEFERRED until every byte is copied.
    auto upload(GpuUploadContext& context) noexcept -> UploadResult;

    /// @brief Destroys its buffers.
    void release_gpu(GpuSink& sink) noexcept;

    /// @brief The memory it holds on the CPU.
    [[nodiscard]] auto memory_bytes() const noexcept -> std::uint64_t
    {
        return sizeof(MeshAsset) + vertices.capacity() + indices.capacity() + submeshes.capacity() * sizeof(MeshSubmesh) +
               materials.capacity() * sizeof(UntypedAssetHandle);
    }

    /// @brief Bytes of a vertex.
    [[nodiscard]] auto stride() const noexcept -> std::uint32_t
    {
        return mesh_vertex_stride(attributes);
    }

    /// @brief Its indices.
    [[nodiscard]] auto index_count() const noexcept -> std::uint32_t
    {
        return index_bytes == 0 ? 0 : static_cast<std::uint32_t>(indices.size() / index_bytes);
    }

    /// @brief Index @p at (whatever its size).
    [[nodiscard]] auto index(std::size_t at) const noexcept -> std::uint32_t;

    /// @brief The position of vertex @p at.
    [[nodiscard]] auto position(std::size_t at) const noexcept -> std::array<float, 3>;
};

/// @brief The cooked bytes of @p mesh (its vertices and indices encoded): DECODE_FAILED when its parts disagree (sizes,
///        indices out of range, a stride meshoptimizer's codec refuses). The index codec may rotate a triangle's corners
///        (its winding kept, its provoking vertex not): decoded, the triangles are the same, their first corners may differ.
[[nodiscard]] auto write_mesh(const MeshAsset& mesh) -> std::expected<std::vector<std::byte>, AssetError>;

/// @brief The transform of a texture's coordinates (KHR_texture_transform): uv' = offset + rotation(scale × uv), where the rotation
///        by r maps (u, v) to (cos r · u + sin r · v, −sin r · u + cos r · v).
struct MaterialTextureTransform
{
    std::array<float, 2> offset{0.0F, 0.0F}; ///< Added last.
    float rotation = 0.0F;                   ///< Radians.
    std::array<float, 2> scale{1.0F, 1.0F};  ///< Applied first.

    [[nodiscard]] auto operator==(const MaterialTextureTransform&) const -> bool = default;
};

/// @brief A texture slot of a material.
struct MaterialTextureSlot
{
    std::uint32_t dependency = NO_MATERIAL_TEXTURE; ///< The material's dependency holding the texture (or none).
    std::uint32_t texcoord = 0;                     ///< The texture coordinates it reads (0: UV0, 1: UV1).
    MaterialTextureTransform transform{};           ///< The transform of those coordinates.

    [[nodiscard]] auto operator==(const MaterialTextureSlot&) const -> bool = default;
};

/// @brief The values of glTF's material extensions (each the extension's default unless MaterialAsset::extensions names it).
struct MaterialExtensionFactors
{
    float ior = 1.5F;                                     ///< KHR_materials_ior: index of refraction (at least 1).
    float specular = 1.0F;                                ///< KHR_materials_specular: factor.
    std::array<float, 3> specular_color{1.0F, 1.0F, 1.0F}; ///< KHR_materials_specular: color (linear).
    float clearcoat = 0.0F;                               ///< KHR_materials_clearcoat: factor.
    float clearcoat_roughness = 0.0F;                     ///< KHR_materials_clearcoat: roughness.
    std::array<float, 3> sheen_color{0.0F, 0.0F, 0.0F};   ///< KHR_materials_sheen: color (linear).
    float sheen_roughness = 0.0F;                         ///< KHR_materials_sheen: roughness.
    float transmission = 0.0F;                            ///< KHR_materials_transmission: factor.
    float thickness = 0.0F;                               ///< KHR_materials_volume: thickness (in the mesh's units).
    float attenuation_distance = 0.0F;                    ///< KHR_materials_volume: attenuation distance (0: none, glTF's infinity).
    std::array<float, 3> attenuation_color{1.0F, 1.0F, 1.0F}; ///< KHR_materials_volume: attenuation color (linear).
    float anisotropy = 0.0F;                              ///< KHR_materials_anisotropy: strength.
    float anisotropy_rotation = 0.0F;                     ///< KHR_materials_anisotropy: rotation (radians).
    float iridescence = 0.0F;                             ///< KHR_materials_iridescence: factor.
    float iridescence_ior = 1.3F;                         ///< KHR_materials_iridescence: the film's index of refraction.
    float iridescence_thickness_minimum = 100.0F;         ///< KHR_materials_iridescence: thinnest film (nanometers).
    float iridescence_thickness_maximum = 400.0F;         ///< KHR_materials_iridescence: thickest film (nanometers).
    float dispersion = 0.0F;                              ///< KHR_materials_dispersion: dispersion (20 / Abbe number).

    [[nodiscard]] auto operator==(const MaterialExtensionFactors&) const -> bool = default;
};

/// @brief A metallic-roughness PBR material (as glTF's), CPU only: the application builds its GPU parameters.
struct MaterialAsset
{
    static constexpr std::string_view ASSET_TYPE_NAME = "Material";

    std::array<float, 4> base_color{1.0F, 1.0F, 1.0F, 1.0F}; ///< Linear RGBA factor.
    std::array<float, 3> emissive{0.0F, 0.0F, 0.0F};          ///< Linear RGB factor.
    float emissive_strength = 1.0F;                           ///< Multiplies emissive (KHR_materials_emissive_strength).
    float metallic = 1.0F;                                    ///< Factor.
    float roughness = 1.0F;                                   ///< Factor.
    float normal_scale = 1.0F;                                ///< Scales the normal texture's X and Y.
    float occlusion_strength = 1.0F;                          ///< Blends occlusion in.
    float alpha_cutoff = 0.5F;                                ///< MASK's threshold.
    MaterialAlphaMode alpha_mode = MaterialAlphaMode::SOLID;  ///< How alpha is used.
    MaterialFlag flags = MaterialFlag::NONE;                  ///< Double-sided, unlit.
    MaterialExtension extensions = MaterialExtension::NONE;   ///< The glTF extensions it uses.
    MaterialExtensionFactors factors{};                       ///< Their values.
    std::array<MaterialTextureSlot, MATERIAL_TEXTURE_SLOTS> textures{}; ///< By MaterialTexture.
    std::vector<UntypedAssetHandle> dependencies{};           ///< The handles of its dependencies (its textures), in order.

    /// @brief Reads a cooked material (version 1 or 2): CORRUPT when damaged or naming a dependency it does not have.
    static auto decode(const DecodeInput& input) -> std::expected<MaterialAsset, AssetError>;

    /// @brief The default material (white, rough, dielectric... as glTF's default).
    static auto placeholder() -> MaterialAsset
    {
        return MaterialAsset{};
    }

    /// @brief The memory it holds.
    [[nodiscard]] auto memory_bytes() const noexcept -> std::uint64_t
    {
        return sizeof(MaterialAsset) + dependencies.capacity() * sizeof(UntypedAssetHandle);
    }

    /// @brief The handle of the texture in @p slot (null when it has none): AssetManager::handle_as<TextureAsset>() types it.
    [[nodiscard]] auto texture(MaterialTexture slot) const noexcept -> UntypedAssetHandle
    {
        const MaterialTextureSlot& texture = textures[std::to_underlying(slot)];
        return texture.dependency < dependencies.size() ? dependencies[texture.dependency] : UntypedAssetHandle{};
    }
};

/// @brief The cooked bytes of @p material (version 2).
[[nodiscard]] auto write_material(const MaterialAsset& material) -> std::vector<std::byte>;

} // namespace gfx::assets

// The types' handles instantiated once (CLAUDE.md §6, defect 13).
template class gfx::Handle<gfx::assets::AssetTag<gfx::assets::MeshAsset>>;
template class gfx::Handle<gfx::assets::AssetTag<gfx::assets::MaterialAsset>>;
