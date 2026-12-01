/// @file texture.cppm
/// @brief TextureAsset: a texture cooked as KTX2 (docs/asset-formats.md) — any format of TextureFormat, uncompressed or in
///        BC blocks, with its mip levels, array layers, cube faces or depth slices, supercompressed with zstd (or zlib) — read
///        by libktx, kept on the CPU and uploaded to the GPU through the asset manager's GpuSink, in bands of rows small enough
///        for the frame's staging (an upload may take several frames).
export module gfx.assets.types:texture;

import std;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.core;

export namespace gfx::assets
{

/// @brief A texture: its shape, format and texels on the CPU; its GPU texture once uploaded.
struct TextureAsset
{
    static constexpr std::string_view ASSET_TYPE_NAME = "Texture";

    std::uint32_t width = 1;                                ///< Texels across (level 0).
    std::uint32_t height = 1;                               ///< Texels down (level 0).
    std::uint32_t depth = 1;                                ///< Slices (level 0; volume textures).
    std::uint32_t layers = 1;                               ///< Array layers.
    std::uint32_t faces = 1;                                ///< 1, or 6 for a cube.
    std::uint32_t mip_levels = 1;                           ///< Levels held.
    TextureFormat format = TextureFormat::R8G8B8A8_SRGB;    ///< Its texel format.
    std::vector<std::byte> texels{};                        ///< Level after level (level 0 first), each level its layers, each
                                                            ///< layer its faces, each face its depth slices, rows top to
                                                            ///< bottom, tightly packed (blocks for BC formats).
    GpuTextureHandle texture{};                             ///< Its GPU texture (after upload(); null before and for CPU-only use).
    std::uint32_t uploaded_images = 0;                      ///< 2D images (level, layer, face, slice) fully uploaded.
    std::uint32_t uploaded_rows = 0;                        ///< Block rows of the next image uploaded.

    /// @brief Reads a cooked texture: CORRUPT for damaged or inconsistent KTX2 files, DECODE_FAILED for valid ones this
    ///        build does not read (KTX1, Basis Universal, a format outside TextureFormat), LIMIT_EXCEEDED above the limits
    ///        (MAXIMUM_TEXTURE_DIMENSION, MAXIMUM_TEXTURE_LAYERS, MAXIMUM_TEXTURE_BYTES).
    static auto decode(const DecodeInput& input) -> std::expected<TextureAsset, AssetError>;

    /// @brief One opaque magenta texel (R8G8B8A8_SRGB), never uploaded.
    static auto placeholder() -> TextureAsset;

    /// @brief Makes its GPU texture (CUBE when it has six faces, VOLUME when deeper than one slice) and copies its texels
    ///        in bands of block rows within the frame's staging: DEFERRED until every image is copied.
    auto upload(GpuUploadContext& context) noexcept -> UploadResult;

    /// @brief Destroys its GPU texture.
    void release_gpu(GpuSink& sink) noexcept;

    /// @brief The memory it holds on the CPU.
    [[nodiscard]] auto memory_bytes() const noexcept -> std::uint64_t
    {
        return sizeof(TextureAsset) + texels.capacity();
    }

    /// @brief Bytes of one 2D image (one slice of one face of one layer) of level @p level.
    [[nodiscard]] auto image_bytes(std::uint32_t level) const noexcept -> std::uint64_t
    {
        return texture_level_bytes(format, std::max(1U, width >> level), std::max(1U, height >> level));
    }

    /// @brief Slices of level @p level.
    [[nodiscard]] auto level_depth(std::uint32_t level) const noexcept -> std::uint32_t
    {
        return std::max(1U, depth >> level);
    }

    /// @brief Bytes of level @p level (every layer, face and slice).
    [[nodiscard]] auto level_bytes(std::uint32_t level) const noexcept -> std::uint64_t
    {
        return image_bytes(level) * level_depth(level) * layers * faces;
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

    /// @brief Bytes every level holds together (what texels holds).
    [[nodiscard]] auto total_bytes() const noexcept -> std::uint64_t
    {
        return level_offset(mip_levels);
    }

    /// @brief The texels of the 2D image of @p level, @p layer, @p face and @p slice.
    [[nodiscard]] auto image(std::uint32_t level,
                             std::uint32_t layer = 0,
                             std::uint32_t face = 0,
                             std::uint32_t slice = 0) const noexcept -> std::span<const std::byte>
    {
        const std::uint64_t index = (std::uint64_t{layer} * faces + face) * level_depth(level) + slice;
        return std::span<const std::byte>{texels}.subspan(static_cast<std::size_t>(level_offset(level) + index * image_bytes(level)),
                                                          static_cast<std::size_t>(image_bytes(level)));
    }

    /// @brief Whether its shape and texels agree (what the writer requires).
    [[nodiscard]] auto consistent() const noexcept -> bool;
};

/// @brief The cooked bytes (KTX2) of @p texture, supercompressed with zstd at @p supercompression_level (0: none): the same
///        bytes for the same texture. Fails (DECODE_FAILED) when the texture is not consistent().
[[nodiscard]] auto write_texture(const TextureAsset& texture,
                                 int supercompression_level = TEXTURE_SUPERCOMPRESSION_LEVEL) -> std::expected<std::vector<std::byte>, AssetError>;

} // namespace gfx::assets

// The type's handle instantiated once (CLAUDE.md §6, defect 13).
template class gfx::Handle<gfx::assets::AssetTag<gfx::assets::TextureAsset>>;
