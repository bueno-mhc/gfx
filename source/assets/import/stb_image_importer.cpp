// texture.stb_image: the header read and checked against the limits first, then the image decoded straight into the
// imported texture's texels.
module;

#include "stb_image_codec.hpp"

module gfx.assets.import;

import std;
import gfx.core.types;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

constexpr std::array<std::string_view, 7> EXTENSIONS{".png", ".jpg", ".jpeg", ".tga", ".bmp", ".hdr", ".pic"};

constexpr std::array<MagicBytes, 5> MAGICS{
    MagicBytes{.offset = 0, .bytes = std::string_view{"\x89PNG\r\n\x1A\n", 8}},
    MagicBytes{.offset = 0, .bytes = std::string_view{"\xFF\xD8\xFF", 3}},
    MagicBytes{.offset = 0, .bytes = std::string_view{"BM", 2}},
    MagicBytes{.offset = 0, .bytes = std::string_view{"#?RADIANCE", 10}},
    MagicBytes{.offset = 0, .bytes = std::string_view{"#?RGBE", 6}},
};

constexpr ImporterInformation INFORMATION{
    .identifier = "texture.stb_image",
    .kind = ImportKind::TEXTURE,
    .version = Version{.major = 1, .minor = 0, .patch = 0},
    .library = "stb_image",
    .library_version = "2.30",
    .license = "MIT",
    .extensions = EXTENSIONS,
    .magics = MAGICS,
    .capabilities = ImporterCapability::THREAD_SAFE | ImporterCapability::HIGH_DYNAMIC_RANGE,
};

/// Reads PNG, JPEG, TGA, BMP and HDR images through stb_image.
class StbImageImporter final : public TextureImporter
{
public:
    [[nodiscard]] auto information() const noexcept -> const ImporterInformation& override
    {
        return INFORMATION;
    }

    [[nodiscard]] auto probe(std::span<const std::byte> head,
                             std::string_view path) const noexcept -> ProbeResult override
    {
        // TGA has no signature: its extension decides (and stb_image's header check).
        const ProbeResult result = probe_by_information(INFORMATION, head, path);
        if (result == ProbeResult::POSSIBLE && path_extension(path) != ".tga")
        {
            return gfx_stb_image_recognizes(reinterpret_cast<const unsigned char*>(head.data()), head.size()) != 0 ? ProbeResult::POSSIBLE
                                                                                                                  : ProbeResult::NOT_THIS_FORMAT;
        }
        return result;
    }

    [[nodiscard]] auto import(const ByteSource& source,
                              const TextureImportSettings& settings,
                              const ImportContext& context) const noexcept -> std::expected<ImportedTexture, ImportError> override
    {
        try
        {
            return read(source, settings, context);
        }
        catch (const std::bad_alloc&)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, "no memory for the image", source.path);
        }
        catch (...)
        {
            return import_failure(ImportErrorCode::INTERNAL, "the image could not be imported", source.path);
        }
    }

private:
    [[nodiscard]] static auto read(const ByteSource& source,
                                   const TextureImportSettings& settings,
                                   const ImportContext& context) -> std::expected<ImportedTexture, ImportError>
    {
        // The header: dimensions and kind, checked against the limits before anything is decoded.
        if (context.cancelled())
        {
            return import_failure(ImportErrorCode::CANCELLED, "cancelled", source.path);
        }
        if (source.bytes.size() > context.limits.maximum_bytes)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, std::format("{} bytes, more than the limit of {}", source.bytes.size(), context.limits.maximum_bytes),
                                  source.path);
        }
        const auto* bytes = reinterpret_cast<const unsigned char*>(source.bytes.data());
        GfxStbImageInformation header{};
        if (gfx_stb_image_information(bytes, source.bytes.size(), &header) == 0)
        {
            const std::string_view reason = gfx_stb_image_failure();
            const bool truncated = reason.find("corrupt") != std::string_view::npos || reason.find("EOF") != std::string_view::npos;
            return import_failure(probe_by_information(INFORMATION, source.bytes, source.path) == ProbeResult::CERTAIN
                                      ? (truncated ? ImportErrorCode::TRUNCATED : ImportErrorCode::CORRUPT)
                                      : ImportErrorCode::NOT_THIS_FORMAT,
                                  std::format("stb_image: {}", reason), source.path);
        }
        const auto width = static_cast<std::uint32_t>(header.width);
        const auto height = static_cast<std::uint32_t>(header.height);
        if (header.width <= 0 || header.height <= 0 || width > context.limits.maximum_dimension || height > context.limits.maximum_dimension
            || std::uint64_t{width} * height > context.limits.maximum_pixels)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, std::format("{} × {} texels exceed the limits", header.width, header.height), source.path);
        }

        // The texture's format: HDR floats, 16-bit PNGs, else 8 bits (RGBA, or one or two channels kept).
        ImportedTexture texture{.width = width, .height = height};
        int channels = 4;
        int component = 0;
        if (header.hdr != 0)
        {
            texture.format = TextureFormat::R32G32B32A32_SFLOAT;
            texture.color_space = TextureColorSpace::LINEAR;
            component = 2;
        }
        else if (header.sixteen_bit != 0)
        {
            texture.format = TextureFormat::R16G16B16A16_UNORM;
            texture.color_space = TextureColorSpace::LINEAR;
            component = 1;
        }
        else if (settings.keep_channels && header.channels <= 2)
        {
            channels = header.channels;
            texture.format = channels == 1 ? TextureFormat::R8_UNORM : TextureFormat::R8G8_UNORM;
            texture.color_space = TextureColorSpace::LINEAR;
        }
        else
        {
            texture.color_space = settings.color_space.value_or(TextureColorSpace::SRGB);
            texture.format = texture.color_space == TextureColorSpace::SRGB ? TextureFormat::R8G8B8A8_SRGB : TextureFormat::R8G8B8A8_UNORM;
        }
        if (settings.color_space && texture.format != TextureFormat::R8G8B8A8_SRGB && texture.format != TextureFormat::R8G8B8A8_UNORM
            && settings.color_space != texture.color_space)
        {
            context.warn(std::format("'{}': the color space asked for does not apply to {} texels (kept linear)", source.path, to_string(texture.format)));
        }

        // Decoded straight into the texels.
        texture.texels.resize(static_cast<std::size_t>(texture.total_bytes()));
        if (gfx_stb_image_decode(bytes, source.bytes.size(), channels, component, texture.texels.data(), texture.texels.size()) == 0)
        {
            return import_failure(ImportErrorCode::CORRUPT, std::format("stb_image: {}", gfx_stb_image_failure()), source.path);
        }
        if (header.channels == 3 && channels == 4 && header.hdr == 0)
        {
            context.note(std::format("'{}': RGB expanded to RGBA (alpha 1)", source.path));
        }
        return texture;
    }
};

} // namespace

auto
make_stb_image_importer() -> std::unique_ptr<TextureImporter>
{
    return std::make_unique<StbImageImporter>();
}

} // namespace gfx::assets
