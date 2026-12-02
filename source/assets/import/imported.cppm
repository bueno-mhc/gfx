/// @file imported.cppm
/// @brief What importers produce (the intermediate representations): plain values, no pointer into library memory,
///        normalized at the boundary — images with their top-left texel first and an explicit color space, shaders as SPIR-V
///        with their interface, blobs as canonical bytes — and the settings of each kind.
export module gfx.assets.import:imported;

import std;
import gfx.assets.enums;
import gfx.assets.core;
import gfx.assets.types;

export namespace gfx::assets
{

/// @brief An imported texture: its shape, format, color space and texels — level after level (level 0 first), each level
///        holding its layers in order, each layer its faces, each face its depth slices, rows top to bottom, tightly packed.
struct ImportedTexture
{
    std::uint32_t width = 0;                                   ///< Texels across (level 0).
    std::uint32_t height = 0;                                  ///< Texels down (level 0).
    std::uint32_t depth = 1;                                   ///< Slices (level 0; volume textures).
    std::uint32_t layers = 1;                                  ///< Array layers.
    std::uint32_t faces = 1;                                   ///< 1, or 6 for a cube.
    std::uint32_t mip_levels = 1;                              ///< Levels held.
    TextureFormat format = TextureFormat::UNDEFINED;           ///< Its texel format.
    TextureColorSpace color_space = TextureColorSpace::LINEAR; ///< How its color channels are encoded.
    std::vector<std::byte> texels{};                           ///< Its texels (see above).

    /// @brief Bytes of one face of level @p level (all its depth slices).
    [[nodiscard]] auto face_bytes(std::uint32_t level) const noexcept -> std::uint64_t
    {
        return texture_level_bytes(format, std::max(1U, width >> level), std::max(1U, height >> level), std::max(1U, depth >> level));
    }

    /// @brief Bytes of level @p level (every layer and face).
    [[nodiscard]] auto level_bytes(std::uint32_t level) const noexcept -> std::uint64_t
    {
        return face_bytes(level) * layers * faces;
    }

    /// @brief Where level @p level starts in texels.
    [[nodiscard]] auto level_offset(std::uint32_t level) const noexcept -> std::uint64_t
    {
        std::uint64_t offset = 0;
        for (std::uint32_t earlier = 0; earlier < level; ++earlier)
        {
            offset += level_bytes(earlier);
        }
        return offset;
    }

    /// @brief Bytes every level holds together (what texels must hold).
    [[nodiscard]] auto total_bytes() const noexcept -> std::uint64_t
    {
        return level_offset(mip_levels);
    }

    [[nodiscard]] auto operator==(const ImportedTexture&) const -> bool = default;
};

/// @brief How a texture is imported.
struct TextureImportSettings
{
    std::optional<TextureColorSpace> color_space{}; ///< Forced (else: sRGB for 8-bit color images, linear otherwise).
    bool keep_channels = false;                     ///< Keep one and two channels as R8 and R8G8 (else everything is RGBA).

    [[nodiscard]] auto operator==(const TextureImportSettings&) const -> bool = default;
};

/// @brief How an imported texture is cooked (process_texture(), cook_texture()).
struct TextureCookSettings
{
    TextureEncoding encoding = TextureEncoding::AUTOMATIC;               ///< The format it is cooked to.
    TextureContent content = TextureContent::COLOR;                      ///< What it holds (AUTOMATIC's choice, normal maps' mips).
    bool generate_mipmaps = true;                                        ///< Make the full chain when it has one level.
    MipmapFilter filter = MipmapFilter::BOX;                             ///< The filter making them (BOX on power-of-two sizes,
                                                                         ///< else LINEAR).
    BlockCompressionQuality quality = BlockCompressionQuality::HIGH;     ///< How long BC7 may take.
    int supercompression_level = TEXTURE_SUPERCOMPRESSION_LEVEL;         ///< zstd level of the KTX2 file (0: none).

    [[nodiscard]] auto operator==(const TextureCookSettings&) const -> bool = default;
};

/// @brief An imported shader: the cooked shader (SPIR-V and interface) and the files its source included.
struct ImportedShader
{
    ShaderAsset shader{};                    ///< What is cooked.
    std::vector<std::string> included_files{}; ///< Files the source included (resolved paths): it depends on them.

    [[nodiscard]] auto operator==(const ImportedShader&) const -> bool = default;
};

/// @brief A preprocessor definition.
struct ShaderDefinition
{
    std::string name{};  ///< The macro.
    std::string value{}; ///< Its value (may be empty).

    [[nodiscard]] auto operator==(const ShaderDefinition&) const -> bool = default;
};

/// @brief How a shader is imported.
struct ShaderImportSettings
{
    std::optional<ShaderAssetStage> stage{};                ///< Its stage (else from the extension: .vert, .frag, .comp, ...).
    ShaderSourceLanguage language = ShaderSourceLanguage::GLSL; ///< Its language (.hlsl: HLSL).
    std::string entry_point = "main";                       ///< Its entry point (GLSL: always main).
    std::vector<ShaderDefinition> definitions{};            ///< Preprocessor definitions.
    bool debug_information = false;                         ///< Keep line information and the source in the SPIR-V.

    [[nodiscard]] auto operator==(const ShaderImportSettings&) const -> bool = default;
};

/// @brief An imported blob: canonical bytes of a schema.
struct ImportedBlob
{
    std::uint64_t schema = 0;        ///< blob_schema() of its schema's name.
    std::vector<std::byte> bytes{}; ///< Its canonical bytes.

    [[nodiscard]] auto operator==(const ImportedBlob&) const -> bool = default;
};

/// @brief How a blob is imported.
struct BlobImportSettings
{
    std::string schema{}; ///< Its schema's name (blob_schema() makes the id cooked with it).

    [[nodiscard]] auto operator==(const BlobImportSettings&) const -> bool = default;
};

} // namespace gfx::assets
