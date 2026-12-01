/// @file cook.cppm
/// @brief Cooking: intermediate representations into the runtime's cooked formats — what an AssetPack entry holds and the
///        runtime types decode (BlobAsset, ShaderAsset, TextureAsset as KTX2).
///
/// Textures (DirectXTex): BC blocks decoded when they must change, the full mip chain made when the texture has one level
/// (sRGB formats filtered in linear light; normal maps renormalized), then BC-encoded in bands of
/// TEXTURE_ENCODE_BAND_BLOCK_ROWS block rows on the application's JobScheduler — each band on its own, so the bytes do not
/// depend on the number of threads —, and written as KTX2 supercompressed with zstd.
export module gfx.assets.import:cook;

import std;
import gfx.core.jobs;
import gfx.assets;
import :context;
import :imported;

export namespace gfx::assets
{

/// @brief The cooked bytes of @p blob (a BlobAsset).
[[nodiscard]] auto cook_blob(const ImportedBlob& blob) -> std::vector<std::byte>;

/// @brief The cooked bytes of @p shader (a ShaderAsset).
[[nodiscard]] auto cook_shader(const ImportedShader& shader) -> std::vector<std::byte>;

/// @brief The format @p format becomes with @p settings (itself when nothing changes it).
[[nodiscard]] auto cooked_texture_format(TextureFormat format,
                                         const TextureCookSettings& settings) noexcept -> TextureFormat;

/// @brief @p texture processed with @p settings (see the file's description): INVALID_CONTENT when its shape and texels
///        disagree, UNSUPPORTED for ASTC sources that must change, INTERNAL when DirectXTex fails. @p scheduler (may be null:
///        the caller's thread) runs the encoding.
[[nodiscard]] auto process_texture(const ImportedTexture& texture,
                                   const TextureCookSettings& settings,
                                   JobScheduler* scheduler = nullptr) -> std::expected<TextureAsset, ImportError>;

/// @brief The cooked bytes (KTX2) of @p texture processed with @p settings.
[[nodiscard]] auto cook_texture(const ImportedTexture& texture,
                                const TextureCookSettings& settings,
                                JobScheduler* scheduler = nullptr) -> std::expected<std::vector<std::byte>, ImportError>;

/// @brief @p texture with its BC blocks decoded (BC1, BC2, BC3, BC7: R8G8B8A8, sRGB as they were; BC4: R8 (SNORM: R32);
///        BC5: R8G8 (SNORM: R32G32); BC6H: R32G32B32A32_SFLOAT); uncompressed textures as they are.
[[nodiscard]] auto decode_texture_blocks(const ImportedTexture& texture) -> std::expected<ImportedTexture, ImportError>;

} // namespace gfx::assets
