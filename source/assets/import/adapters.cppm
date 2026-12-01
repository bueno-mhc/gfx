/// @file adapters.cppm
/// @brief The importers this library ships: thin adapters over permissively licensed libraries, each normalizing its
///        library's output to the intermediate representations.
///
/// | Identifier | Library (license) | Reads |
/// |---|---|---|
/// | texture.stb_image | stb_image 2.30 (MIT or public domain) | PNG (8 and 16 bits), JPEG, TGA, BMP, Radiance HDR |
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

/// @brief shader.glslang (see the file's description): Vulkan 1.3 / SPIR-V 1.6, reflection by SPIRV-Cross (bindings with
///        names, specialization constants, push-constant bytes, workgroup size); compiler errors are INVALID_CONTENT with
///        glslang's log.
[[nodiscard]] auto make_glslang_importer() -> std::unique_ptr<ShaderImporter>;

/// @brief blob.json (see the file's description); nesting deeper than the limits is LIMIT_EXCEEDED.
[[nodiscard]] auto make_json_blob_importer() -> std::unique_ptr<BlobImporter>;

/// @brief blob.binary (see the file's description).
[[nodiscard]] auto make_binary_blob_importer() -> std::unique_ptr<BlobImporter>;

} // namespace gfx::assets
