/// @file cook.cppm
/// @brief Cooking: intermediate representations into the runtime's cooked formats — what an AssetPack entry holds and the
///        runtime types decode (BlobAsset, ShaderAsset; textures as KTX2 in the next step).
export module gfx.assets.import:cook;

import std;
import gfx.assets;
import :imported;

export namespace gfx::assets
{

/// @brief The cooked bytes of @p blob (a BlobAsset).
[[nodiscard]] auto cook_blob(const ImportedBlob& blob) -> std::vector<std::byte>;

/// @brief The cooked bytes of @p shader (a ShaderAsset).
[[nodiscard]] auto cook_shader(const ImportedShader& shader) -> std::vector<std::byte>;

} // namespace gfx::assets
