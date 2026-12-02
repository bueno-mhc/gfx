// texture.openexr: OpenEXR files (scanlines or tiles, any compression OpenEXR reads) — the header read and checked against
// the limits first, then the first part's color as 32-bit float RGBA, linear.
module;

#include "openexr_codec.hpp"

module gfx.assets.import;

import std;
import gfx.core.types;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

constexpr std::array<std::string_view, 1> EXTENSIONS{".exr"};

constexpr std::array<MagicBytes, 1> MAGICS{
    MagicBytes{.offset = 0, .bytes = std::string_view{"\x76\x2F\x31\x01", 4}},
};

constexpr ImporterInformation INFORMATION{
    .identifier = "texture.openexr",
    .kind = ImportKind::TEXTURE,
    .version = Version{.major = 1, .minor = 0, .patch = 0},
    .library = "OpenEXR",
    .library_version = "3.4.19",
    .license = "BSD-3-Clause",
    .extensions = EXTENSIONS,
    .magics = MAGICS,
    .capabilities = ImporterCapability::THREAD_SAFE | ImporterCapability::HIGH_DYNAMIC_RANGE,
};

/// Reads OpenEXR images.
class OpenExrImporter final : public TextureImporter
{
public:
    [[nodiscard]] auto information() const noexcept -> const ImporterInformation& override
    {
        return INFORMATION;
    }

    [[nodiscard]] auto probe(std::span<const std::byte> head,
                             std::string_view path) const noexcept -> ProbeResult override
    {
        // The signature decides: an extension alone does not make an EXR file.
        const ProbeResult result = probe_by_information(INFORMATION, head, path);
        return result == ProbeResult::CERTAIN ? result : ProbeResult::NOT_THIS_FORMAT;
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
        std::array<char, 256> message{};
        GfxExrInformation header{};
        const int informed = gfx_openexr_information(bytes, source.bytes.size(), &header, message.data(), message.size());
        if (informed != GFX_EXR_OK)
        {
            return failure(informed, message.data(), source.path);
        }
        if (header.width > context.limits.maximum_dimension || header.height > context.limits.maximum_dimension ||
            std::uint64_t{header.width} * header.height > context.limits.maximum_pixels)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, std::format("{} × {} texels exceed the limits", header.width, header.height), source.path);
        }
        ImportedTexture texture{.width = header.width,
                                .height = header.height,
                                .format = TextureFormat::R32G32B32A32_SFLOAT,
                                .color_space = TextureColorSpace::LINEAR};
        texture.texels.resize(static_cast<std::size_t>(texture.total_bytes()));
        const int loaded = gfx_openexr_load(bytes, source.bytes.size(), reinterpret_cast<float*>(texture.texels.data()), texture.texels.size() / 4,
                                            message.data(), message.size());
        if (loaded != GFX_EXR_OK)
        {
            return failure(loaded, message.data(), source.path);
        }
        if (settings.color_space == TextureColorSpace::SRGB)
        {
            context.warn(std::format("'{}': EXR images are linear (the sRGB asked for does not apply)", source.path));
        }
        if ((header.channels & 0x10U) != 0 && (header.channels & 0x7U) == 0)
        {
            context.note(std::format("'{}': luminance (Y) repeated into R, G and B", source.path));
        }
        return texture;
    }

    /// The import error a codec status becomes.
    [[nodiscard]] static auto failure(int status,
                                      const char* message,
                                      const std::string& path) -> std::unexpected<ImportError>
    {
        const std::string text = std::format("OpenEXR: {}", message);
        switch (status)
        {
            case GFX_EXR_NOT_EXR:
                return import_failure(ImportErrorCode::NOT_THIS_FORMAT, text, path);
            case GFX_EXR_UNSUPPORTED:
                return import_failure(ImportErrorCode::UNSUPPORTED, text, path);
            case GFX_EXR_OUT_OF_MEMORY:
                return import_failure(ImportErrorCode::LIMIT_EXCEEDED, text, path);
            default:
                return import_failure(ImportErrorCode::CORRUPT, text, path);
        }
    }
};

} // namespace

auto
make_openexr_importer() -> std::unique_ptr<TextureImporter>
{
    return std::make_unique<OpenExrImporter>();
}

} // namespace gfx::assets
