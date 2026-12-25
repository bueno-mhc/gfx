// MeshAsset and MaterialAsset: their cooked formats read and written (docs/asset-formats.md), meshes uploaded in parts.
module;

#include "mesh_codec.hpp"

module gfx.assets.types;

import std;
import gfx.core.binary;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.core;

namespace gfx::assets
{

namespace
{

constexpr std::array<std::byte, 4> MESH_MAGIC{std::byte{'G'}, std::byte{'M'}, std::byte{'S'}, std::byte{'H'}};
constexpr std::array<std::byte, 4> MATERIAL_MAGIC{std::byte{'G'}, std::byte{'M'}, std::byte{'A'}, std::byte{'T'}};
constexpr std::uint16_t MESH_VERSION = 1;
constexpr std::uint16_t MATERIAL_VERSION = 2;
constexpr auto KNOWN_ATTRIBUTES = static_cast<std::uint16_t>(0x7F);
constexpr auto KNOWN_MATERIAL_FLAGS = static_cast<std::uint16_t>(0x3);

// Mesh header (MESH_HEADER_BYTES): magic[4] (0), version u16 (4), attributes u16 (6), vertices u32 (8), indices u32 (12),
// index bytes u8 (16), reserved[3], stride u32 (20), submeshes u32 (24), material slots u32 (28), bounds min f32×3 (32),
// bounds max f32×3 (44), encoded vertex bytes u32 (56), encoded index bytes u32 (60). Then the submeshes (first index u32,
// index count u32, material u32, reserved u32), the encoded vertices, the encoded indices.

/// A mesh's error.
[[nodiscard]] auto
corrupt(std::string_view message) -> std::unexpected<AssetError>
{
    return std::unexpected(AssetError{.code = AssetErrorCode::CORRUPT, .message = message});
}

/// Whether every value of @p values is finite.
[[nodiscard]] auto
finite(std::span<const float> values) noexcept -> bool
{
    return std::ranges::all_of(values, [](float value) { return std::isfinite(value); });
}

/// The number of material slots @p submeshes name (one more than the largest).
[[nodiscard]] auto
material_slots(std::span<const MeshSubmesh> submeshes) noexcept -> std::uint32_t
{
    std::uint32_t slots = 0;
    for (const MeshSubmesh& submesh : submeshes)
    {
        slots = std::max(slots, submesh.material + 1);
    }
    return slots;
}

/// Why @p mesh's parts disagree, or nothing.
[[nodiscard]] auto
mesh_problem(const MeshAsset& mesh) -> std::optional<std::string_view>
{
    if ((std::to_underlying(mesh.attributes) & ~KNOWN_ATTRIBUTES) != 0 || !has_any(mesh.attributes, MeshAttribute::POSITION))
    {
        return "unknown attributes, or no POSITION";
    }
    if (mesh.index_bytes != 2 && mesh.index_bytes != 4)
    {
        return "indices of 2 or 4 bytes";
    }
    if (mesh.vertex_count == 0 || mesh.vertex_count > MAXIMUM_MESH_VERTICES || mesh.index_count() > MAXIMUM_MESH_INDICES ||
        (mesh.index_bytes == 2 && mesh.vertex_count > 65536))
    {
        return "a vertex count outside 1 to MAXIMUM_MESH_VERTICES (65 536 with 16-bit indices), or too many indices";
    }
    if (mesh.vertices.size() != std::size_t{mesh.vertex_count} * mesh.stride() || mesh.indices.size() % mesh.index_bytes != 0 ||
        mesh.index_count() % 3 != 0)
    {
        return "vertices or indices of the wrong size (indices: whole triangles)";
    }
    std::uint64_t next = 0;
    for (const MeshSubmesh& submesh : mesh.submeshes)
    {
        if (submesh.index_count % 3 != 0 || submesh.first_index != next || std::uint64_t{submesh.first_index} + submesh.index_count > mesh.index_count())
        {
            return "submeshes that do not follow one another over the indices in whole triangles";
        }
        next = std::uint64_t{submesh.first_index} + submesh.index_count;
    }
    if (!finite(mesh.bounds_minimum) || !finite(mesh.bounds_maximum))
    {
        return "bounds that are not finite";
    }
    for (std::size_t at = 0; at < mesh.index_count(); ++at)
    {
        if (mesh.index(at) >= mesh.vertex_count)
        {
            return "an index past the vertices";
        }
    }
    return std::nullopt;
}

} // namespace

auto
MeshAsset::index(std::size_t at) const noexcept -> std::uint32_t
{
    return index_bytes == 2 ? std::uint32_t{load_little_endian<std::uint16_t>(indices, at * 2)} : load_little_endian<std::uint32_t>(indices, at * 4);
}

auto
MeshAsset::position(std::size_t at) const noexcept -> std::array<float, 3>
{
    const std::size_t offset = at * stride();
    return {load_little_endian<float>(vertices, offset), load_little_endian<float>(vertices, offset + 4), load_little_endian<float>(vertices, offset + 8)};
}

auto
MeshAsset::decode(const DecodeInput& input) -> std::expected<MeshAsset, AssetError>
{
    // The header and the sizes it names checked before anything is decoded; the decoded mesh checked whole.
    const std::span<const std::byte> bytes = input.bytes;
    if (bytes.size() < MESH_HEADER_BYTES || !std::ranges::equal(bytes.first(4), MESH_MAGIC) || load_little_endian<std::uint16_t>(bytes, 4) != MESH_VERSION)
    {
        return corrupt("not a cooked mesh (magic GMSH, version 1)");
    }
    MeshAsset mesh{};
    mesh.attributes = static_cast<MeshAttribute>(load_little_endian<std::uint16_t>(bytes, 6));
    mesh.vertex_count = load_little_endian<std::uint32_t>(bytes, 8);
    const auto index_count = load_little_endian<std::uint32_t>(bytes, 12);
    mesh.index_bytes = std::to_integer<std::uint32_t>(bytes[16]);
    const auto stride = load_little_endian<std::uint32_t>(bytes, 20);
    const auto submeshes = load_little_endian<std::uint32_t>(bytes, 24);
    const auto slots = load_little_endian<std::uint32_t>(bytes, 28);
    for (std::size_t axis = 0; axis < 3; ++axis)
    {
        mesh.bounds_minimum[axis] = load_little_endian<float>(bytes, 32 + axis * 4);
        mesh.bounds_maximum[axis] = load_little_endian<float>(bytes, 44 + axis * 4);
    }
    const auto vertex_bytes = load_little_endian<std::uint32_t>(bytes, 56);
    const auto encoded_index_bytes = load_little_endian<std::uint32_t>(bytes, 60);
    if (mesh.vertex_count > MAXIMUM_MESH_VERTICES || index_count > MAXIMUM_MESH_INDICES)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::LIMIT_EXCEEDED, .message = "more vertices or indices than MAXIMUM_MESH_VERTICES/INDICES"});
    }
    if ((std::to_underlying(mesh.attributes) & ~KNOWN_ATTRIBUTES) != 0 || stride != mesh.stride() || (mesh.index_bytes != 2 && mesh.index_bytes != 4) ||
        submeshes > index_count / 3 + 1 ||
        std::uint64_t{MESH_HEADER_BYTES} + std::uint64_t{submeshes} * MESH_SUBMESH_BYTES + vertex_bytes + encoded_index_bytes != bytes.size())
    {
        return corrupt("a mesh header that disagrees with its attributes or its size");
    }
    std::size_t offset = MESH_HEADER_BYTES;
    for (std::uint32_t at = 0; at < submeshes; ++at, offset += MESH_SUBMESH_BYTES)
    {
        mesh.submeshes.push_back(MeshSubmesh{.first_index = load_little_endian<std::uint32_t>(bytes, offset),
                                             .index_count = load_little_endian<std::uint32_t>(bytes, offset + 4),
                                             .material = load_little_endian<std::uint32_t>(bytes, offset + 8)});
        if (mesh.submeshes.back().material >= slots)
        {
            return corrupt("a submesh names a material slot the mesh does not have");
        }
    }
    if (!input.dependencies.empty() && input.dependencies.size() != slots)
    {
        return corrupt("a mesh's material slots and its dependencies disagree");
    }
    mesh.materials.assign(input.dependencies.begin(), input.dependencies.end());
    mesh.vertices.resize(std::size_t{mesh.vertex_count} * stride);
    mesh.indices.resize(std::size_t{index_count} * mesh.index_bytes);
    const auto* encoded = reinterpret_cast<const unsigned char*>(bytes.data() + offset);
    if (gfx_mesh_decode_vertices(mesh.vertices.data(), mesh.vertex_count, stride, encoded, vertex_bytes) != 0 ||
        gfx_mesh_decode_indices(mesh.indices.data(), index_count, mesh.index_bytes, encoded + vertex_bytes, encoded_index_bytes) != 0)
    {
        return corrupt("a damaged vertex or index stream");
    }
    if (const std::optional<std::string_view> problem = mesh_problem(mesh))
    {
        return corrupt(*problem);
    }
    return mesh;
}

auto
MeshAsset::upload(GpuUploadContext& context) noexcept -> UploadResult
{
    // Both buffers made once, then their bytes copied in parts no larger than the frame's staging.
    const std::uint64_t total = vertices.size() + indices.size();
    if (total == 0)
    {
        return UploadResult{.status = UploadStatus::DONE};
    }
    if (!vertex_buffer)
    {
        const std::expected<GpuBufferHandle, AssetError> created =
            context.create_buffer({.size = vertices.size(), .usage = GpuBufferUsage::VERTICES | GpuBufferUsage::STORAGE, .name = "Mesh vertices"});
        if (!created)
        {
            return UploadResult{.status = UploadStatus::FAILURE, .error = created.error()};
        }
        vertex_buffer = *created;
    }
    if (!index_buffer && !indices.empty())
    {
        const std::expected<GpuBufferHandle, AssetError> created =
            context.create_buffer({.size = indices.size(), .usage = GpuBufferUsage::INDICES | GpuBufferUsage::STORAGE, .name = "Mesh indices"});
        if (!created)
        {
            return UploadResult{.status = UploadStatus::FAILURE, .gpu_bytes = vertices.size(), .error = created.error()};
        }
        index_buffer = *created;
    }
    while (uploaded_bytes < total)
    {
        const bool in_vertices = uploaded_bytes < vertices.size();
        const std::span<const std::byte> source =
            in_vertices ? std::span<const std::byte>{vertices}.subspan(static_cast<std::size_t>(uploaded_bytes))
                        : std::span<const std::byte>{indices}.subspan(static_cast<std::size_t>(uploaded_bytes - vertices.size()));
        const std::uint64_t part = std::min<std::uint64_t>(source.size(), context.largest_staging() / 16 * 16);
        if (part == 0)
        {
            return UploadResult{.status = UploadStatus::FAILURE,
                                .gpu_bytes = total,
                                .error = AssetError{.code = AssetErrorCode::UPLOAD_FAILED, .message = "a frame's staging is smaller than 16 bytes"}};
        }
        const std::optional<StagingAllocation> staging = context.allocate_staging(part, 16);
        if (!staging)
        {
            return UploadResult{.status = UploadStatus::DEFERRED, .gpu_bytes = total};
        }
        std::ranges::copy(source.first(static_cast<std::size_t>(part)), staging->bytes.begin());
        context.copy_to_buffer(*staging, in_vertices ? vertex_buffer : index_buffer, in_vertices ? uploaded_bytes : uploaded_bytes - vertices.size());
        uploaded_bytes += part;
    }
    return UploadResult{.status = UploadStatus::DONE, .gpu_bytes = total};
}

void
MeshAsset::release_gpu(GpuSink& sink) noexcept
{
    if (vertex_buffer)
    {
        sink.destroy(vertex_buffer);
        vertex_buffer = {};
    }
    if (index_buffer)
    {
        sink.destroy(index_buffer);
        index_buffer = {};
    }
    uploaded_bytes = 0;
}

auto
write_mesh(const MeshAsset& mesh) -> std::expected<std::vector<std::byte>, AssetError>
{
    if (const std::optional<std::string_view> problem = mesh_problem(mesh))
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::DECODE_FAILED, .message = *problem});
    }
    // The streams: meshoptimizer's vertex codec over the interleaved vertices, its index codec over 32-bit indices.
    std::vector<std::byte> vertex_stream(static_cast<std::size_t>(gfx_mesh_vertex_bound(mesh.vertex_count, mesh.stride())));
    const auto vertex_bytes = static_cast<std::size_t>(gfx_mesh_encode_vertices(reinterpret_cast<unsigned char*>(vertex_stream.data()), vertex_stream.size(),
                                                                                 mesh.vertices.data(), mesh.vertex_count, mesh.stride()));
    std::vector<unsigned int> wide(mesh.index_count());
    for (std::size_t at = 0; at < wide.size(); ++at)
    {
        wide[at] = mesh.index(at);
    }
    std::vector<std::byte> index_stream(static_cast<std::size_t>(gfx_mesh_index_bound(wide.size(), mesh.vertex_count)));
    const auto index_bytes =
        static_cast<std::size_t>(gfx_mesh_encode_indices(reinterpret_cast<unsigned char*>(index_stream.data()), index_stream.size(), wide.data(), wide.size()));
    if (vertex_bytes == 0 || index_bytes == 0)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::DECODE_FAILED, .message = "meshoptimizer's codec refused the mesh"});
    }
    std::vector<std::byte> bytes(MESH_HEADER_BYTES + mesh.submeshes.size() * MESH_SUBMESH_BYTES);
    std::ranges::copy(MESH_MAGIC, bytes.begin());
    store_little_endian<std::uint16_t>(bytes, 4, MESH_VERSION);
    store_little_endian<std::uint16_t>(bytes, 6, std::to_underlying(mesh.attributes));
    store_little_endian<std::uint32_t>(bytes, 8, mesh.vertex_count);
    store_little_endian<std::uint32_t>(bytes, 12, mesh.index_count());
    bytes[16] = static_cast<std::byte>(mesh.index_bytes);
    store_little_endian<std::uint32_t>(bytes, 20, mesh.stride());
    store_little_endian<std::uint32_t>(bytes, 24, static_cast<std::uint32_t>(mesh.submeshes.size()));
    store_little_endian<std::uint32_t>(bytes, 28, material_slots(mesh.submeshes));
    for (std::size_t axis = 0; axis < 3; ++axis)
    {
        store_little_endian<float>(bytes, 32 + axis * 4, mesh.bounds_minimum[axis]);
        store_little_endian<float>(bytes, 44 + axis * 4, mesh.bounds_maximum[axis]);
    }
    store_little_endian<std::uint32_t>(bytes, 56, static_cast<std::uint32_t>(vertex_bytes));
    store_little_endian<std::uint32_t>(bytes, 60, static_cast<std::uint32_t>(index_bytes));
    std::size_t offset = MESH_HEADER_BYTES;
    for (const MeshSubmesh& submesh : mesh.submeshes)
    {
        store_little_endian<std::uint32_t>(bytes, offset, submesh.first_index);
        store_little_endian<std::uint32_t>(bytes, offset + 4, submesh.index_count);
        store_little_endian<std::uint32_t>(bytes, offset + 8, submesh.material);
        offset += MESH_SUBMESH_BYTES;
    }
    bytes.insert(bytes.end(), vertex_stream.begin(), vertex_stream.begin() + static_cast<std::ptrdiff_t>(vertex_bytes));
    bytes.insert(bytes.end(), index_stream.begin(), index_stream.begin() + static_cast<std::ptrdiff_t>(index_bytes));
    return bytes;
}

// Material version 1 (MATERIAL_VERSION_1_BYTES): magic[4] (0), version u16 (4), flags u16 (6), alpha mode u8 (8), reserved[3],
// base color f32×4 (12), emissive f32×3 (28), emissive strength (40), metallic (44), roughness (48), normal scale (52),
// occlusion strength (56), alpha cutoff (60), texture slots × 5 {dependency u32, texcoord u32} (64), reserved to 128.
// Version 2 (MATERIAL_BYTES) keeps those 128 bytes, then: extensions u32 (128), the extension factors (132 to 228: ior,
// specular, specular color × 3, clearcoat, clearcoat roughness, sheen color × 3, sheen roughness, transmission, thickness,
// attenuation distance, attenuation color × 3, anisotropy, anisotropy rotation, iridescence, iridescence ior, iridescence
// thickness minimum and maximum, dispersion), reserved to 256, texture slots 5 to 16 {dependency, texcoord} (256), each slot's
// transform {offset × 2, rotation, scale × 2, reserved u32} (352, 24 bytes each), reserved to 768.

namespace
{

constexpr std::size_t MATERIAL_EXTENSIONS_OFFSET = 128;
constexpr std::size_t MATERIAL_FACTORS_OFFSET = 132;
constexpr std::size_t MATERIAL_FACTOR_COUNT = 24;
constexpr std::size_t MATERIAL_EXTRA_SLOTS_OFFSET = 256;
constexpr std::size_t MATERIAL_TRANSFORMS_OFFSET = 352;
constexpr std::size_t MATERIAL_TRANSFORM_BYTES = 24;
constexpr auto KNOWN_MATERIAL_EXTENSIONS = static_cast<std::uint32_t>(0x3FF);

static_assert(MATERIAL_FACTORS_OFFSET + MATERIAL_FACTOR_COUNT * 4 <= MATERIAL_EXTRA_SLOTS_OFFSET);
static_assert(MATERIAL_EXTRA_SLOTS_OFFSET + (MATERIAL_TEXTURE_SLOTS - MATERIAL_VERSION_1_TEXTURE_SLOTS) * 8 == MATERIAL_TRANSFORMS_OFFSET);
static_assert(MATERIAL_TRANSFORMS_OFFSET + MATERIAL_TEXTURE_SLOTS * MATERIAL_TRANSFORM_BYTES <= MATERIAL_BYTES);
static_assert(sizeof(MaterialExtensionFactors) == MATERIAL_FACTOR_COUNT * sizeof(float));

/// The extension factors in their stored order.
auto
factor_pointers(MaterialExtensionFactors& factors) noexcept -> std::array<float*, MATERIAL_FACTOR_COUNT>
{
    return {&factors.ior,
            &factors.specular,
            &factors.specular_color[0],
            &factors.specular_color[1],
            &factors.specular_color[2],
            &factors.clearcoat,
            &factors.clearcoat_roughness,
            &factors.sheen_color[0],
            &factors.sheen_color[1],
            &factors.sheen_color[2],
            &factors.sheen_roughness,
            &factors.transmission,
            &factors.thickness,
            &factors.attenuation_distance,
            &factors.attenuation_color[0],
            &factors.attenuation_color[1],
            &factors.attenuation_color[2],
            &factors.anisotropy,
            &factors.anisotropy_rotation,
            &factors.iridescence,
            &factors.iridescence_ior,
            &factors.iridescence_thickness_minimum,
            &factors.iridescence_thickness_maximum,
            &factors.dispersion};
}

/// Where the {dependency, texcoord} of texture slot @p slot is stored.
constexpr auto
slot_offset(std::size_t slot) noexcept -> std::size_t
{
    return slot < MATERIAL_VERSION_1_TEXTURE_SLOTS ? 64 + slot * 8 : MATERIAL_EXTRA_SLOTS_OFFSET + (slot - MATERIAL_VERSION_1_TEXTURE_SLOTS) * 8;
}

} // namespace

auto
MaterialAsset::decode(const DecodeInput& input) -> std::expected<MaterialAsset, AssetError>
{
    const std::span<const std::byte> bytes = input.bytes;
    const std::uint16_t version = bytes.size() >= 6 ? load_little_endian<std::uint16_t>(bytes, 4) : 0;
    const bool version_1 = version == 1 && bytes.size() == MATERIAL_VERSION_1_BYTES;
    const bool version_2 = version == MATERIAL_VERSION && bytes.size() == MATERIAL_BYTES;
    if (bytes.size() < 6 || !std::ranges::equal(bytes.first(4), MATERIAL_MAGIC) || !(version_1 || version_2))
    {
        return corrupt("not a cooked material (magic GMAT, version 1 of 128 bytes or 2 of 768)");
    }
    MaterialAsset material{};
    const auto flags = load_little_endian<std::uint16_t>(bytes, 6);
    const auto alpha_mode = std::to_integer<std::uint8_t>(bytes[8]);
    if ((flags & ~KNOWN_MATERIAL_FLAGS) != 0 || alpha_mode > std::to_underlying(MaterialAlphaMode::BLEND))
    {
        return corrupt("unknown material flags or alpha mode");
    }
    material.flags = static_cast<MaterialFlag>(flags);
    material.alpha_mode = static_cast<MaterialAlphaMode>(alpha_mode);
    for (std::size_t at = 0; at < 4; ++at)
    {
        material.base_color[at] = load_little_endian<float>(bytes, 12 + at * 4);
    }
    for (std::size_t at = 0; at < 3; ++at)
    {
        material.emissive[at] = load_little_endian<float>(bytes, 28 + at * 4);
    }
    material.emissive_strength = load_little_endian<float>(bytes, 40);
    material.metallic = load_little_endian<float>(bytes, 44);
    material.roughness = load_little_endian<float>(bytes, 48);
    material.normal_scale = load_little_endian<float>(bytes, 52);
    material.occlusion_strength = load_little_endian<float>(bytes, 56);
    material.alpha_cutoff = load_little_endian<float>(bytes, 60);
    const std::array scalars{material.emissive_strength, material.metallic, material.roughness, material.normal_scale, material.occlusion_strength,
                             material.alpha_cutoff};
    if (!finite(material.base_color) || !finite(material.emissive) || !finite(scalars))
    {
        return corrupt("a material factor that is not finite");
    }
    const std::size_t slots = version_2 ? MATERIAL_TEXTURE_SLOTS : MATERIAL_VERSION_1_TEXTURE_SLOTS;
    if (version_2)
    {
        const auto extensions = load_little_endian<std::uint32_t>(bytes, MATERIAL_EXTENSIONS_OFFSET);
        if ((extensions & ~KNOWN_MATERIAL_EXTENSIONS) != 0)
        {
            return corrupt("unknown material extensions");
        }
        material.extensions = static_cast<MaterialExtension>(extensions);
        const std::array<float*, MATERIAL_FACTOR_COUNT> factors = factor_pointers(material.factors);
        for (std::size_t index = 0; index < factors.size(); ++index)
        {
            *factors[index] = load_little_endian<float>(bytes, MATERIAL_FACTORS_OFFSET + index * 4);
            if (!std::isfinite(*factors[index]))
            {
                return corrupt("a material extension factor that is not finite");
            }
        }
        if (material.factors.ior < 1.0F || material.factors.attenuation_distance < 0.0F)
        {
            return corrupt("an index of refraction below 1 or a negative attenuation distance");
        }
    }
    for (std::size_t slot = 0; slot < slots; ++slot)
    {
        MaterialTextureSlot& texture = material.textures[slot];
        texture.dependency = load_little_endian<std::uint32_t>(bytes, slot_offset(slot));
        texture.texcoord = load_little_endian<std::uint32_t>(bytes, slot_offset(slot) + 4);
        if (texture.texcoord > 1 || (texture.dependency != NO_MATERIAL_TEXTURE && !input.dependencies.empty() && texture.dependency >= input.dependencies.size()))
        {
            return corrupt("a texture slot naming a dependency the material does not have, or texture coordinates past UV1");
        }
        if (version_2)
        {
            const std::size_t at = MATERIAL_TRANSFORMS_OFFSET + slot * MATERIAL_TRANSFORM_BYTES;
            texture.transform = {.offset = {load_little_endian<float>(bytes, at), load_little_endian<float>(bytes, at + 4)},
                                 .rotation = load_little_endian<float>(bytes, at + 8),
                                 .scale = {load_little_endian<float>(bytes, at + 12), load_little_endian<float>(bytes, at + 16)}};
            const std::array values{texture.transform.offset[0], texture.transform.offset[1], texture.transform.rotation, texture.transform.scale[0],
                                    texture.transform.scale[1]};
            if (!finite(values))
            {
                return corrupt("a texture transform that is not finite");
            }
        }
    }
    material.dependencies.assign(input.dependencies.begin(), input.dependencies.end());
    return material;
}

auto
write_material(const MaterialAsset& material) -> std::vector<std::byte>
{
    std::vector<std::byte> bytes(MATERIAL_BYTES);
    std::ranges::copy(MATERIAL_MAGIC, bytes.begin());
    store_little_endian<std::uint16_t>(bytes, 4, MATERIAL_VERSION);
    store_little_endian<std::uint16_t>(bytes, 6, std::to_underlying(material.flags));
    bytes[8] = static_cast<std::byte>(std::to_underlying(material.alpha_mode));
    for (std::size_t at = 0; at < 4; ++at)
    {
        store_little_endian<float>(bytes, 12 + at * 4, material.base_color[at]);
    }
    for (std::size_t at = 0; at < 3; ++at)
    {
        store_little_endian<float>(bytes, 28 + at * 4, material.emissive[at]);
    }
    store_little_endian<float>(bytes, 40, material.emissive_strength);
    store_little_endian<float>(bytes, 44, material.metallic);
    store_little_endian<float>(bytes, 48, material.roughness);
    store_little_endian<float>(bytes, 52, material.normal_scale);
    store_little_endian<float>(bytes, 56, material.occlusion_strength);
    store_little_endian<float>(bytes, 60, material.alpha_cutoff);
    store_little_endian<std::uint32_t>(bytes, MATERIAL_EXTENSIONS_OFFSET, std::to_underlying(material.extensions));
    MaterialExtensionFactors factors = material.factors;
    const std::array<float*, MATERIAL_FACTOR_COUNT> pointers = factor_pointers(factors);
    for (std::size_t index = 0; index < pointers.size(); ++index)
    {
        store_little_endian<float>(bytes, MATERIAL_FACTORS_OFFSET + index * 4, *pointers[index]);
    }
    for (std::size_t slot = 0; slot < MATERIAL_TEXTURE_SLOTS; ++slot)
    {
        const MaterialTextureSlot& texture = material.textures[slot];
        store_little_endian<std::uint32_t>(bytes, slot_offset(slot), texture.dependency);
        store_little_endian<std::uint32_t>(bytes, slot_offset(slot) + 4, texture.texcoord);
        const std::size_t at = MATERIAL_TRANSFORMS_OFFSET + slot * MATERIAL_TRANSFORM_BYTES;
        store_little_endian<float>(bytes, at, texture.transform.offset[0]);
        store_little_endian<float>(bytes, at + 4, texture.transform.offset[1]);
        store_little_endian<float>(bytes, at + 8, texture.transform.rotation);
        store_little_endian<float>(bytes, at + 12, texture.transform.scale[0]);
        store_little_endian<float>(bytes, at + 16, texture.transform.scale[1]);
    }
    return bytes;
}

} // namespace gfx::assets
