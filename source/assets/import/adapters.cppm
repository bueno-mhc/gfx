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
/// | audio.dr_libs | dr_wav 0.14.6, dr_flac 0.13.4, dr_mp3 0.7.4 (public domain or MIT-0) | WAV (PCM 8–32 bits, float, A-law, mu-law, ADPCM; `smpl` loops, LIST INFO tags), FLAC (Vorbis comments), MP3 |
/// | audio.stb_vorbis | stb_vorbis 1.22 (MIT or public domain) | Ogg Vorbis (its stream kept) |
/// | audio.opus | opusfile 0.12, libopus 1.6.1, libogg 1.3.6 (BSD-3-Clause) | Ogg Opus, one link (its stream kept; 48 kHz) |
/// | physics.tetgen | — | TetGen's .node and .ele files (what tools/tetrahedralize.py writes): a tetrahedral mesh for soft-body volumes |
/// | precooked.gfx | — | `.gfxanim` (gfx_animation_importer) and `.uiatlas` (gfx_ui_atlas_builder) files, stored as they are |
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

/// @brief audio.dr_libs (see the file's description): samples as floats; a WAV's first `smpl` loop and its LIST INFO tags, a
///        FLAC's Vorbis comments; loop points also from LOOPSTART with LOOPEND or LOOPLENGTH comments. Lengths are checked
///        against the limits before decoding.
[[nodiscard]] auto make_dr_libs_audio_importer() -> std::unique_ptr<AudioImporter>;

/// @brief audio.stb_vorbis (see the file's description): samples as floats, comments as tags (LOOPSTART with LOOPEND or
///        LOOPLENGTH as the loop region), the stream kept for AudioEncoding::KEEP.
[[nodiscard]] auto make_vorbis_audio_importer() -> std::unique_ptr<AudioImporter>;

/// @brief audio.opus (see the file's description): as audio.stb_vorbis, at 48 kHz; chained streams refused.
[[nodiscard]] auto make_opus_audio_importer() -> std::unique_ptr<AudioImporter>;

/// @brief physics.tetgen (see the file's description): the source is the .node file, its .ele beside it is read through the
///        FileSource; indices from 0 or 1 (the first vertex's index says which), attributes and markers ignored, each
///        tetrahedron oriented positively (two corners swapped when given the other way); a scale.
[[nodiscard]] auto make_tetgen_importer() -> std::unique_ptr<PhysicsImporter>;

/// @brief precooked.gfx (see the file's description): recognized by their magic (and, for `.gfxanim`, the size the header
///        states); their own readers validate them when they load (gfx::assets_animation, gfx::assets_ui).
[[nodiscard]] auto make_precooked_importer() -> std::unique_ptr<PrecookedImporter>;

/// @brief The runtime type of a precooked file (ANIMATION_ASSET_TYPE_NAME, UI_ATLAS_ASSET_TYPE_NAME) by its magic, or nothing.
[[nodiscard]] auto precooked_type_name(std::span<const std::byte> bytes) noexcept -> std::optional<std::string_view>;

/// @brief shader.glslang (see the file's description): Vulkan 1.3 / SPIR-V 1.6, reflection by SPIRV-Cross (bindings with
///        names, specialization constants, push-constant bytes, workgroup size); compiler errors are INVALID_CONTENT with
///        glslang's log.
[[nodiscard]] auto make_glslang_importer() -> std::unique_ptr<ShaderImporter>;

/// @brief blob.json (see the file's description); nesting deeper than the limits is LIMIT_EXCEEDED.
[[nodiscard]] auto make_json_blob_importer() -> std::unique_ptr<BlobImporter>;

/// @brief blob.binary (see the file's description).
[[nodiscard]] auto make_binary_blob_importer() -> std::unique_ptr<BlobImporter>;

} // namespace gfx::assets
