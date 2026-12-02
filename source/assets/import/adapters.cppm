/// @file adapters.cppm
/// @brief The importers this library ships: thin adapters over permissively licensed libraries, each normalizing its
///        library's output to the intermediate representations.
///
/// | Identifier | Library (license) | Reads |
/// |---|---|---|
/// | texture.stb_image | stb_image 2.30 (MIT or public domain) | PNG (8 and 16 bits), JPEG, TGA, BMP, Radiance HDR |
/// | texture.directxtex | DirectXTex may2026 (MIT) | DDS (legacy and DX10 headers: BC1–BC7, uncompressed, arrays, cubes, volumes, mip levels), TGA, Radiance HDR |
/// | texture.ktx | libktx 4.4.0 (Apache-2.0), through TextureAsset's reader | KTX2 (zstd and zlib supercompression; not Basis Universal) |
/// | texture.openexr | OpenEXR 3.4.19 (BSD-3-Clause) | OpenEXR (scanlines and tiles, every compression; the first part; not deep data) |
/// | scene.cgltf | cgltf 1.15 (MIT), Draco 1.5.9 (Apache-2.0), meshoptimizer 1.1.1 (MIT) | glTF 2.0 (.gltf with external or embedded buffers and images, .glb), KHR_draco_mesh_compression, EXT_meshopt_compression, KHR_materials_emissive_strength, KHR_materials_unlit |
/// | shader.glslang | glslang + SPIRV-Cross (BSD-3-Clause, Apache-2.0) | GLSL and HLSL (.vert .tesc .tese .geom .frag .comp .task .mesh .rgen .rahit .rchit .rmiss .rint .rcall .glsl .hlsl), includes through the FileSource |
/// | blob.json | nlohmann/json 3.12 (MIT) | JSON, made canonical (keys sorted, no whitespace) |
/// | blob.binary | — | any bytes, as they are (.bin) |
export module gfx.assets.import:adapters;

import std;
import :importer;

export namespace gfx::assets
{

/// @brief texture.stb_image (see the file's description). 8-bit images become R8G8B8A8 (sRGB unless the settings say
///        otherwise; or R8 / R8G8 with keep_channels), 16-bit PNGs R16G16B16A16_UNORM, HDR images R32G32B32A32_SFLOAT
///        (linear). One level, one layer. Dimensions and pixels are checked against the limits before decoding.
[[nodiscard]] auto make_stb_image_importer() -> std::unique_ptr<TextureImporter>;

/// @brief texture.directxtex (see the file's description). DDS keeps its format when TextureFormat has it (blocks
///        included), else it is converted (to R8G8B8A8, sRGB when it was; wider formats to 16- or 32-bit RGBA), with its
///        levels, layers, faces or slices; TGA becomes R8G8B8A8 (sRGB unless the settings say otherwise; gray images
///        expanded unless keep_channels), HDR R32G32B32A32_SFLOAT. A forced color space reinterprets 8-bit and BC formats.
[[nodiscard]] auto make_directxtex_importer() -> std::unique_ptr<TextureImporter>;

/// @brief texture.ktx (see the file's description): the texture as cooked, its color space from its format.
[[nodiscard]] auto make_ktx_importer() -> std::unique_ptr<TextureImporter>;

/// @brief texture.openexr (see the file's description): the data window's R, G, B and A (missing color 0, missing alpha
///        1; luminance Y repeated into R, G and B) as R32G32B32A32_SFLOAT, linear; dimensions checked before decoding.
[[nodiscard]] auto make_openexr_importer() -> std::unique_ptr<TextureImporter>;

/// @brief scene.cgltf (see the file's description): nodes (matrices decomposed), triangle primitives with their attributes
///        (normalized and sparse accessors read through cgltf's checked readers; Draco and meshopt streams decoded), materials
///        and images (embedded, data URIs, or files read through the FileSource). Points, lines and strips are skipped with a
///        warning; skins' joints and weights are kept, their skeletons and animations are the animation importer's.
[[nodiscard]] auto make_gltf_importer() -> std::unique_ptr<SceneImporter>;

/// @brief shader.glslang (see the file's description): Vulkan 1.3 / SPIR-V 1.6, reflection by SPIRV-Cross (bindings with
///        names, specialization constants, push-constant bytes, workgroup size); compiler errors are INVALID_CONTENT with
///        glslang's log.
[[nodiscard]] auto make_glslang_importer() -> std::unique_ptr<ShaderImporter>;

/// @brief blob.json (see the file's description); nesting deeper than the limits is LIMIT_EXCEEDED.
[[nodiscard]] auto make_json_blob_importer() -> std::unique_ptr<BlobImporter>;

/// @brief blob.binary (see the file's description).
[[nodiscard]] auto make_binary_blob_importer() -> std::unique_ptr<BlobImporter>;

} // namespace gfx::assets
