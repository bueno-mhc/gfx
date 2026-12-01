// The texture cooker: BC blocks decoded when they must change, mip levels made, normal maps renormalized, BC encoding in
// bands on the application's jobs, KTX2 written by TextureAsset's writer.
module;

#include "directxtex_codec.hpp"

module gfx.assets.import;

import std;
import gfx.core.jobs;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

/// Whether @p format is a block format.
[[nodiscard]] constexpr auto
is_block(TextureFormat format) noexcept -> bool
{
    return texture_format_block(format).width > 1;
}

/// Whether @p format is sRGB-encoded.
[[nodiscard]] constexpr auto
is_srgb(TextureFormat format) noexcept -> bool
{
    switch (format)
    {
        case TextureFormat::R8G8B8A8_SRGB:
        case TextureFormat::BC1_RGBA_SRGB_BLOCK:
        case TextureFormat::BC2_SRGB_BLOCK:
        case TextureFormat::BC3_SRGB_BLOCK:
        case TextureFormat::BC7_SRGB_BLOCK:
        case TextureFormat::ASTC_4x4_SRGB_BLOCK:
            return true;
        default:
            return false;
    }
}

/// Whether @p format holds floating-point values.
[[nodiscard]] constexpr auto
is_float(TextureFormat format) noexcept -> bool
{
    switch (format)
    {
        case TextureFormat::R16_SFLOAT:
        case TextureFormat::R16G16_SFLOAT:
        case TextureFormat::R16G16B16A16_SFLOAT:
        case TextureFormat::R32_SFLOAT:
        case TextureFormat::R32G32_SFLOAT:
        case TextureFormat::R32G32B32A32_SFLOAT:
        case TextureFormat::BC6H_UFLOAT_BLOCK:
        case TextureFormat::BC6H_SFLOAT_BLOCK:
            return true;
        default:
            return false;
    }
}

/// The channels @p format holds.
[[nodiscard]] constexpr auto
channels(TextureFormat format) noexcept -> std::uint32_t
{
    switch (format)
    {
        case TextureFormat::R8_UNORM:
        case TextureFormat::R16_UNORM:
        case TextureFormat::R16_SFLOAT:
        case TextureFormat::R32_SFLOAT:
        case TextureFormat::BC4_UNORM_BLOCK:
        case TextureFormat::BC4_SNORM_BLOCK:
            return 1;
        case TextureFormat::R8G8_UNORM:
        case TextureFormat::R16G16_UNORM:
        case TextureFormat::R16G16_SFLOAT:
        case TextureFormat::R32G32_SFLOAT:
        case TextureFormat::BC5_UNORM_BLOCK:
        case TextureFormat::BC5_SNORM_BLOCK:
            return 2;
        case TextureFormat::BC6H_UFLOAT_BLOCK:
        case TextureFormat::BC6H_SFLOAT_BLOCK:
            return 3;
        default:
            return 4;
    }
}

/// The uncompressed format the blocks of @p format decode to (itself when it is not a block format; UNDEFINED for ASTC).
[[nodiscard]] constexpr auto
decoded_format(TextureFormat format) noexcept -> TextureFormat
{
    switch (format)
    {
        case TextureFormat::BC1_RGBA_UNORM_BLOCK:
        case TextureFormat::BC2_UNORM_BLOCK:
        case TextureFormat::BC3_UNORM_BLOCK:
        case TextureFormat::BC7_UNORM_BLOCK:
            return TextureFormat::R8G8B8A8_UNORM;
        case TextureFormat::BC1_RGBA_SRGB_BLOCK:
        case TextureFormat::BC2_SRGB_BLOCK:
        case TextureFormat::BC3_SRGB_BLOCK:
        case TextureFormat::BC7_SRGB_BLOCK:
            return TextureFormat::R8G8B8A8_SRGB;
        case TextureFormat::BC4_UNORM_BLOCK:
            return TextureFormat::R8_UNORM;
        case TextureFormat::BC4_SNORM_BLOCK:
            return TextureFormat::R32_SFLOAT;
        case TextureFormat::BC5_UNORM_BLOCK:
            return TextureFormat::R8G8_UNORM;
        case TextureFormat::BC5_SNORM_BLOCK:
            return TextureFormat::R32G32_SFLOAT;
        case TextureFormat::BC6H_UFLOAT_BLOCK:
        case TextureFormat::BC6H_SFLOAT_BLOCK:
            return TextureFormat::R32G32B32A32_SFLOAT;
        case TextureFormat::ASTC_4x4_UNORM_BLOCK:
        case TextureFormat::ASTC_4x4_SRGB_BLOCK:
            return TextureFormat::UNDEFINED;
        default:
            return format;
    }
}

/// An imported texture as a TextureAsset (the shape and texels the cooker works on).
[[nodiscard]] auto
to_asset(const ImportedTexture& texture) -> TextureAsset
{
    TextureAsset asset{};
    asset.width = texture.width;
    asset.height = texture.height;
    asset.depth = texture.depth;
    asset.layers = texture.layers;
    asset.faces = texture.faces;
    asset.mip_levels = texture.mip_levels;
    asset.format = texture.format;
    asset.texels = texture.texels;
    return asset;
}

/// The DirectXTex shape of @p texture.
[[nodiscard]] auto
shape_of(const TextureAsset& texture) noexcept -> GfxTextureShape
{
    return GfxTextureShape{.format = std::to_underlying(texture.format),
                           .width = texture.width,
                           .height = texture.height,
                           .depth = texture.depth,
                           .layers = texture.layers,
                           .faces = texture.faces,
                           .levels = texture.mip_levels};
}

/// Grows the vector @p context points to to @p bytes and returns its memory.
auto
allocate_vector(void* context,
                unsigned long long bytes) -> unsigned char*
{
    auto* output = static_cast<std::vector<std::byte>*>(context);
    try
    {
        output->resize(static_cast<std::size_t>(bytes));
    }
    catch (...)
    {
        return nullptr;
    }
    return reinterpret_cast<unsigned char*>(output->data());
}

/// The import error a DirectXTex status becomes.
[[nodiscard]] auto
codec_failure(int status,
              const char* reason,
              std::string_view what) -> std::unexpected<ImportError>
{
    const ImportErrorCode code = status == GFX_DIRECTXTEX_OUT_OF_MEMORY ? ImportErrorCode::LIMIT_EXCEEDED
                                 : status == GFX_DIRECTXTEX_UNSUPPORTED ? ImportErrorCode::UNSUPPORTED
                                                                        : ImportErrorCode::INTERNAL;
    return import_failure(code, std::format("{}: {}", what, reason != nullptr ? reason : "DirectXTex failed"));
}

/// Every 2D image of @p texture converted to @p format (BC blocks decoded, or uncompressed texels converted).
[[nodiscard]] auto
convert_images(const TextureAsset& texture,
               TextureFormat format) -> std::expected<TextureAsset, ImportError>
{
    TextureAsset converted = texture;
    converted.format = format;
    converted.texels.assign(static_cast<std::size_t>(converted.total_bytes()), std::byte{0});
    for (std::uint32_t level = 0; level < texture.mip_levels; ++level)
    {
        const std::uint32_t images = texture.layers * texture.faces * texture.level_depth(level);
        const std::uint32_t width = std::max(1U, texture.width >> level);
        const std::uint32_t height = std::max(1U, texture.height >> level);
        for (std::uint32_t image = 0; image < images; ++image)
        {
            const auto* source = reinterpret_cast<const unsigned char*>(texture.texels.data() + texture.level_offset(level) + image * texture.image_bytes(level));
            auto* target = reinterpret_cast<unsigned char*>(converted.texels.data() + converted.level_offset(level) + image * converted.image_bytes(level));
            const char* reason = nullptr;
            const int status = gfx_directxtex_convert(std::to_underlying(texture.format), width, height, source, std::to_underlying(format), target,
                                                      converted.image_bytes(level), &reason);
            if (status != GFX_DIRECTXTEX_OK)
            {
                return codec_failure(status, reason, std::format("converting {} to {}", to_string(texture.format), to_string(format)));
            }
        }
    }
    return converted;
}

/// Renormalizes the normals of levels 1 and later of @p texture (R8G8B8A8_UNORM or R32G32B32A32_SFLOAT; others as they are).
void
renormalize(TextureAsset& texture) noexcept
{
    const auto normalized = [](float x,
                               float y,
                               float z) noexcept -> std::array<float, 3>
    {
        const float length = std::sqrt(x * x + y * y + z * z);
        return length > 1e-6F ? std::array{x / length, y / length, z / length} : std::array{0.0F, 0.0F, 1.0F};
    };
    const std::uint64_t first = texture.level_offset(1);
    if (texture.format == TextureFormat::R8G8B8A8_UNORM)
    {
        for (std::uint64_t offset = first; offset + 4 <= texture.texels.size(); offset += 4)
        {
            std::byte* texel = texture.texels.data() + offset;
            const auto decode = [](std::byte value) noexcept { return static_cast<float>(std::to_integer<int>(value)) / 127.5F - 1.0F; };
            const std::array<float, 3> normal = normalized(decode(texel[0]), decode(texel[1]), decode(texel[2]));
            for (std::size_t component = 0; component < 3; ++component)
            {
                texel[component] = static_cast<std::byte>(std::lround(std::clamp((normal[component] + 1.0F) * 127.5F, 0.0F, 255.0F)));
            }
        }
    }
    else if (texture.format == TextureFormat::R32G32B32A32_SFLOAT)
    {
        for (std::uint64_t offset = first; offset + 16 <= texture.texels.size(); offset += 16)
        {
            std::array<float, 3> values{};
            std::memcpy(values.data(), texture.texels.data() + offset, 12);
            values = normalized(values[0], values[1], values[2]);
            std::memcpy(texture.texels.data() + offset, values.data(), 12);
        }
    }
}

/// One band of block rows of one 2D image to encode.
struct Band
{
    std::uint32_t level = 0;      ///< Its mip level.
    std::uint32_t image = 0;      ///< Its image within the level (layer, face and slice).
    std::uint32_t first_row = 0;  ///< Its first block row.
    std::uint32_t block_rows = 0; ///< Its block rows.
};

/// @p texture encoded to the block format @p format, band after band on @p scheduler.
[[nodiscard]] auto
encode(const TextureAsset& texture,
       TextureFormat format,
       BlockCompressionQuality quality,
       JobScheduler* scheduler) -> std::expected<TextureAsset, ImportError>
{
    TextureAsset encoded = texture;
    encoded.format = format;
    encoded.texels.assign(static_cast<std::size_t>(encoded.total_bytes()), std::byte{0});
    const TextureFormatBlock block = texture_format_block(format);
    std::vector<Band> bands;
    for (std::uint32_t level = 0; level < texture.mip_levels; ++level)
    {
        const std::uint32_t images = texture.layers * texture.faces * texture.level_depth(level);
        const std::uint32_t block_rows = (std::max(1U, texture.height >> level) + block.height - 1) / block.height;
        for (std::uint32_t image = 0; image < images; ++image)
        {
            for (std::uint32_t row = 0; row < block_rows; row += TEXTURE_ENCODE_BAND_BLOCK_ROWS)
            {
                bands.push_back(Band{.level = level, .image = image, .first_row = row, .block_rows = std::min(TEXTURE_ENCODE_BAND_BLOCK_ROWS, block_rows - row)});
            }
        }
    }
    // Each band reads its own rows and writes its own blocks: the same bytes on any number of threads.
    std::mutex mutex;
    std::optional<ImportError> failure;
    for_each_range(scheduler, bands.size(), 1, [&](std::uint32_t begin, std::uint32_t end) {
        for (std::uint32_t index = begin; index < end; ++index)
        {
            const Band& band = bands[index];
            const std::uint32_t width = std::max(1U, texture.width >> band.level);
            const std::uint32_t height = std::max(1U, texture.height >> band.level);
            const std::uint32_t first_texel_row = band.first_row * block.height;
            const std::uint32_t rows = std::min(height, (band.first_row + band.block_rows) * block.height) - first_texel_row;
            const std::uint64_t source_row_bytes = texture_level_bytes(texture.format, width, 1);
            const std::uint64_t target_row_bytes = texture_level_bytes(format, width, 1);
            const auto* source = reinterpret_cast<const unsigned char*>(texture.texels.data() + texture.level_offset(band.level) +
                                                                        band.image * texture.image_bytes(band.level) + first_texel_row * source_row_bytes);
            auto* target = reinterpret_cast<unsigned char*>(encoded.texels.data() + encoded.level_offset(band.level) + band.image * encoded.image_bytes(band.level) +
                                                            std::uint64_t{band.first_row} * target_row_bytes);
            const char* reason = nullptr;
            const int status = gfx_directxtex_compress(std::to_underlying(texture.format), width, rows, source, source_row_bytes, std::to_underlying(format),
                                                       quality == BlockCompressionQuality::FAST ? 1 : 0, target,
                                                       target_row_bytes * band.block_rows, &reason);
            if (status != GFX_DIRECTXTEX_OK)
            {
                const std::scoped_lock lock{mutex};
                if (!failure)
                {
                    failure = codec_failure(status, reason, std::format("encoding {}", to_string(format))).error();
                }
            }
        }
    });
    if (failure)
    {
        return std::unexpected(*failure);
    }
    return encoded;
}

} // namespace

auto
cooked_texture_format(TextureFormat format,
                      const TextureCookSettings& settings) noexcept -> TextureFormat
{
    // Classified by what its blocks decode to; a block format already the target stays as it is.
    const TextureFormat decoded = decoded_format(format);
    const bool srgb = is_srgb(format);
    switch (settings.encoding)
    {
        case TextureEncoding::KEEP:
            return format;
        case TextureEncoding::BC1:
            return srgb ? TextureFormat::BC1_RGBA_SRGB_BLOCK : TextureFormat::BC1_RGBA_UNORM_BLOCK;
        case TextureEncoding::BC3:
            return srgb ? TextureFormat::BC3_SRGB_BLOCK : TextureFormat::BC3_UNORM_BLOCK;
        case TextureEncoding::BC4:
            return TextureFormat::BC4_UNORM_BLOCK;
        case TextureEncoding::BC5:
            return TextureFormat::BC5_UNORM_BLOCK;
        case TextureEncoding::BC6H:
            return TextureFormat::BC6H_UFLOAT_BLOCK;
        case TextureEncoding::BC7:
            return srgb ? TextureFormat::BC7_SRGB_BLOCK : TextureFormat::BC7_UNORM_BLOCK;
        case TextureEncoding::AUTOMATIC:
            break;
    }
    if (is_block(format) && decoded == TextureFormat::UNDEFINED)
    {
        return format;
    }
    if (settings.content == TextureContent::NORMAL_MAP)
    {
        return TextureFormat::BC5_UNORM_BLOCK;
    }
    if (is_float(format))
    {
        return settings.content == TextureContent::COLOR && channels(format) >= 3 ? TextureFormat::BC6H_UFLOAT_BLOCK : format;
    }
    if (channels(format) == 1)
    {
        return format == TextureFormat::BC4_SNORM_BLOCK ? format : TextureFormat::BC4_UNORM_BLOCK;
    }
    if (channels(format) == 2)
    {
        return format == TextureFormat::BC5_SNORM_BLOCK ? format : TextureFormat::BC5_UNORM_BLOCK;
    }
    if (format == TextureFormat::BC1_RGBA_UNORM_BLOCK || format == TextureFormat::BC1_RGBA_SRGB_BLOCK || format == TextureFormat::BC2_UNORM_BLOCK ||
        format == TextureFormat::BC2_SRGB_BLOCK || format == TextureFormat::BC3_UNORM_BLOCK || format == TextureFormat::BC3_SRGB_BLOCK)
    {
        return format;
    }
    return srgb ? TextureFormat::BC7_SRGB_BLOCK : TextureFormat::BC7_UNORM_BLOCK;
}

auto
decode_texture_blocks(const ImportedTexture& texture) -> std::expected<ImportedTexture, ImportError>
{
    if (!is_block(texture.format))
    {
        return texture;
    }
    const TextureFormat decoded = decoded_format(texture.format);
    if (decoded == TextureFormat::UNDEFINED)
    {
        return import_failure(ImportErrorCode::UNSUPPORTED, std::format("{} blocks are not decoded here", to_string(texture.format)));
    }
    const TextureAsset asset = to_asset(texture);
    if (!asset.consistent())
    {
        return import_failure(ImportErrorCode::INVALID_CONTENT, "the texture's shape and texels disagree");
    }
    std::expected<TextureAsset, ImportError> converted = convert_images(asset, decoded);
    if (!converted)
    {
        return std::unexpected(converted.error());
    }
    ImportedTexture result = texture;
    result.format = decoded;
    result.texels = std::move(converted->texels);
    return result;
}

auto
process_texture(const ImportedTexture& texture,
                const TextureCookSettings& settings,
                JobScheduler* scheduler) -> std::expected<TextureAsset, ImportError>
{
    try
    {
        TextureAsset current = to_asset(texture);
        if (!current.consistent())
        {
            return import_failure(ImportErrorCode::INVALID_CONTENT, "the texture's shape and texels disagree");
        }
        const TextureFormat target = cooked_texture_format(current.format, settings);
        const std::uint32_t chain = static_cast<std::uint32_t>(std::bit_width(std::max({current.width, current.height, current.depth})));
        const bool make_mipmaps = settings.generate_mipmaps && current.mip_levels == 1 && chain > 1;

        // Blocks decoded when the texture changes (another format, or mip levels to make).
        if (is_block(current.format) && (target != current.format || make_mipmaps))
        {
            const TextureFormat decoded = decoded_format(current.format);
            if (decoded == TextureFormat::UNDEFINED)
            {
                return import_failure(ImportErrorCode::UNSUPPORTED, std::format("{} blocks are not decoded here", to_string(current.format)));
            }
            std::expected<TextureAsset, ImportError> converted = convert_images(current, decoded);
            if (!converted)
            {
                return std::unexpected(converted.error());
            }
            current = std::move(*converted);
        }

        // The full chain from level 0.
        if (make_mipmaps)
        {
            const GfxTextureShape shape = shape_of(current);
            std::vector<std::byte> texels;
            const char* reason = nullptr;
            const int status = gfx_directxtex_generate_mipmaps(&shape, reinterpret_cast<const unsigned char*>(current.texels.data()),
                                                               static_cast<int>(std::to_underlying(settings.filter)), chain, &allocate_vector, &texels, &reason);
            if (status != GFX_DIRECTXTEX_OK)
            {
                return codec_failure(status, reason, "making mip levels");
            }
            current.mip_levels = chain;
            current.texels = std::move(texels);
            if (!current.consistent())
            {
                return import_failure(ImportErrorCode::INTERNAL, "DirectXTex made mip levels of an unexpected size");
            }
            if (settings.content == TextureContent::NORMAL_MAP)
            {
                renormalize(current);
            }
        }

        // Encoded when the target is another (block) format.
        if (target != current.format)
        {
            if (!is_block(target))
            {
                return convert_images(current, target);
            }
            return encode(current, target, settings.quality, scheduler);
        }
        return current;
    }
    catch (const std::bad_alloc&)
    {
        return import_failure(ImportErrorCode::LIMIT_EXCEEDED, "no memory to cook the texture");
    }
}

auto
cook_texture(const ImportedTexture& texture,
             const TextureCookSettings& settings,
             JobScheduler* scheduler) -> std::expected<std::vector<std::byte>, ImportError>
{
    std::expected<TextureAsset, ImportError> processed = process_texture(texture, settings, scheduler);
    if (!processed)
    {
        return std::unexpected(processed.error());
    }
    std::expected<std::vector<std::byte>, AssetError> written = write_texture(*processed, settings.supercompression_level);
    if (!written)
    {
        return import_failure(ImportErrorCode::INTERNAL, std::string{written.error().message});
    }
    return std::move(*written);
}

} // namespace gfx::assets
