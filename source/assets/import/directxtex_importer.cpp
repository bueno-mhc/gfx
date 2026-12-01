// texture.directxtex: DDS, TGA and Radiance HDR through DirectXTex — the header read and checked against the limits first,
// then the texels read (converted when TextureFormat lacks their format), then the settings applied.
module;

#include "directxtex_codec.hpp"

module gfx.assets.import;

import std;
import gfx.core.types;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

constexpr std::array<std::string_view, 4> EXTENSIONS{".dds", ".tga", ".hdr", ".pic"};

constexpr std::array<MagicBytes, 3> MAGICS{
    MagicBytes{.offset = 0, .bytes = std::string_view{"DDS ", 4}},
    MagicBytes{.offset = 0, .bytes = std::string_view{"#?RADIANCE", 10}},
    MagicBytes{.offset = 0, .bytes = std::string_view{"#?RGBE", 6}},
};

constexpr ImporterInformation INFORMATION{
    .identifier = "texture.directxtex",
    .kind = ImportKind::TEXTURE,
    .version = Version{.major = 1, .minor = 0, .patch = 0},
    .library = "DirectXTex",
    .library_version = "may2026",
    .license = "MIT",
    .extensions = EXTENSIONS,
    .magics = MAGICS,
    .capabilities = ImporterCapability::THREAD_SAFE | ImporterCapability::HIGH_DYNAMIC_RANGE,
};

/// Whether @p bytes start with @p magic.
[[nodiscard]] auto
starts_with(std::span<const std::byte> bytes,
            std::string_view magic) noexcept -> bool
{
    return bytes.size() >= magic.size() &&
           std::equal(magic.begin(), magic.end(), bytes.begin(), [](char expected, std::byte actual) { return static_cast<std::byte>(expected) == actual; });
}

/// The container of @p bytes at @p path (std::nullopt: not one of DirectXTex's here).
[[nodiscard]] auto
container_of(std::span<const std::byte> bytes,
             std::string_view path) noexcept -> std::optional<int>
{
    if (starts_with(bytes, "DDS "))
    {
        return GFX_DIRECTXTEX_DDS;
    }
    if (starts_with(bytes, "#?RADIANCE") || starts_with(bytes, "#?RGBE"))
    {
        return GFX_DIRECTXTEX_HDR;
    }
    const std::string extension = path_extension(path);
    if (extension == ".tga")
    {
        return GFX_DIRECTXTEX_TGA;
    }
    return std::nullopt;
}

/// @p format with the color space @p space, when it has a variant in it (8-bit RGBA and BC1, BC2, BC3, BC7).
[[nodiscard]] constexpr auto
with_color_space(TextureFormat format,
                 TextureColorSpace space) noexcept -> std::optional<TextureFormat>
{
    constexpr std::array<std::pair<TextureFormat, TextureFormat>, 5> PAIRS{
        std::pair{TextureFormat::R8G8B8A8_UNORM, TextureFormat::R8G8B8A8_SRGB},
        std::pair{TextureFormat::BC1_RGBA_UNORM_BLOCK, TextureFormat::BC1_RGBA_SRGB_BLOCK},
        std::pair{TextureFormat::BC2_UNORM_BLOCK, TextureFormat::BC2_SRGB_BLOCK},
        std::pair{TextureFormat::BC3_UNORM_BLOCK, TextureFormat::BC3_SRGB_BLOCK},
        std::pair{TextureFormat::BC7_UNORM_BLOCK, TextureFormat::BC7_SRGB_BLOCK},
    };
    for (const auto& [linear, srgb] : PAIRS)
    {
        if (format == linear || format == srgb)
        {
            return space == TextureColorSpace::SRGB ? srgb : linear;
        }
    }
    return std::nullopt;
}

/// Whether @p format is sRGB-encoded.
[[nodiscard]] constexpr auto
srgb_format(TextureFormat format) noexcept -> bool
{
    return with_color_space(format, TextureColorSpace::SRGB) == format;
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

/// Reads DDS, TGA and HDR images through DirectXTex.
class DirectXTexImporter final : public TextureImporter
{
public:
    [[nodiscard]] auto information() const noexcept -> const ImporterInformation& override
    {
        return INFORMATION;
    }

    [[nodiscard]] auto probe(std::span<const std::byte> head,
                             std::string_view path) const noexcept -> ProbeResult override
    {
        // DDS and HDR by their signatures; TGA (none) by its extension and DirectXTex's header check.
        const ProbeResult result = probe_by_information(INFORMATION, head, path);
        if (result == ProbeResult::POSSIBLE)
        {
            const std::optional<int> container = container_of(head, path);
            GfxTextureShape shape{};
            if (!container || gfx_directxtex_information(reinterpret_cast<const unsigned char*>(head.data()), head.size(), *container, &shape, nullptr) != GFX_DIRECTXTEX_OK)
            {
                return ProbeResult::NOT_THIS_FORMAT;
            }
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
        // The header: the shape it will be read as, checked against the limits before anything is decoded.
        if (context.cancelled())
        {
            return import_failure(ImportErrorCode::CANCELLED, "cancelled", source.path);
        }
        if (source.bytes.size() > context.limits.maximum_bytes)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, std::format("{} bytes, more than the limit of {}", source.bytes.size(), context.limits.maximum_bytes),
                                  source.path);
        }
        const std::optional<int> container = container_of(source.bytes, source.path);
        if (!container)
        {
            return import_failure(ImportErrorCode::NOT_THIS_FORMAT, "not a DDS, TGA or Radiance HDR file", source.path);
        }
        const auto* bytes = reinterpret_cast<const unsigned char*>(source.bytes.data());
        const bool signed_file = *container != GFX_DIRECTXTEX_TGA;
        GfxTextureShape shape{};
        const char* reason = nullptr;
        const int informed = gfx_directxtex_information(bytes, source.bytes.size(), *container, &shape, &reason);
        if (informed != GFX_DIRECTXTEX_OK)
        {
            return failure(informed, signed_file, reason, source.path);
        }
        const std::uint64_t pixels = std::uint64_t{shape.width} * shape.height * shape.depth * shape.layers * shape.faces;
        if (shape.width > context.limits.maximum_dimension || shape.height > context.limits.maximum_dimension ||
            shape.depth > context.limits.maximum_dimension || pixels > context.limits.maximum_pixels || shape.layers > MAXIMUM_TEXTURE_LAYERS)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED,
                                  std::format("{} × {} × {} texels in {} images exceed the limits", shape.width, shape.height, shape.depth, shape.layers * shape.faces),
                                  source.path);
        }

        // The texels, in the asset libraries' order.
        ImportedTexture texture{};
        const int loaded = gfx_directxtex_load(bytes, source.bytes.size(), *container, &shape, &allocate_vector, &texture.texels, &reason);
        if (loaded != GFX_DIRECTXTEX_OK)
        {
            return failure(loaded, signed_file, reason, source.path);
        }
        texture.width = shape.width;
        texture.height = shape.height;
        texture.depth = shape.depth;
        texture.layers = shape.layers;
        texture.faces = shape.faces;
        texture.mip_levels = shape.levels;
        texture.format = static_cast<TextureFormat>(shape.format);
        if (texture.texels.size() != texture.total_bytes())
        {
            return import_failure(ImportErrorCode::INTERNAL, "DirectXTex gave texels of an unexpected size", source.path);
        }

        // TGA: 8-bit color like the other importers (gray expanded unless kept, sRGB unless asked otherwise).
        if (*container == GFX_DIRECTXTEX_TGA)
        {
            if (!settings.keep_channels && (texture.format == TextureFormat::R8_UNORM || texture.format == TextureFormat::R8G8_UNORM))
            {
                expand_gray(texture);
            }
            if (texture.format == TextureFormat::R8G8B8A8_UNORM)
            {
                texture.format = settings.color_space.value_or(TextureColorSpace::SRGB) == TextureColorSpace::SRGB ? TextureFormat::R8G8B8A8_SRGB
                                                                                                                     : TextureFormat::R8G8B8A8_UNORM;
            }
        }
        else if (settings.color_space)
        {
            const std::optional<TextureFormat> reinterpreted = with_color_space(texture.format, *settings.color_space);
            if (reinterpreted)
            {
                texture.format = *reinterpreted;
            }
            else
            {
                context.warn(std::format("'{}': the color space asked for does not apply to {} texels (kept)", source.path, to_string(texture.format)));
            }
        }
        texture.color_space = srgb_format(texture.format) ? TextureColorSpace::SRGB : TextureColorSpace::LINEAR;
        return texture;
    }

    /// The import error a DirectXTex status becomes.
    [[nodiscard]] static auto failure(int status,
                                      bool signed_file,
                                      const char* reason,
                                      const std::string& path) -> std::unexpected<ImportError>
    {
        const std::string text = std::format("DirectXTex: {}", reason != nullptr ? reason : "failed");
        switch (status)
        {
            case GFX_DIRECTXTEX_CORRUPT:
                return import_failure(signed_file ? ImportErrorCode::CORRUPT : ImportErrorCode::NOT_THIS_FORMAT, text, path);
            case GFX_DIRECTXTEX_UNSUPPORTED:
                return import_failure(ImportErrorCode::UNSUPPORTED, text, path);
            case GFX_DIRECTXTEX_OUT_OF_MEMORY:
                return import_failure(ImportErrorCode::LIMIT_EXCEEDED, text, path);
            default:
                return import_failure(ImportErrorCode::INTERNAL, text, path);
        }
    }

    /// One- and two-channel 8-bit texels expanded to RGBA (gray repeated; alpha 255 or the second channel).
    static void expand_gray(ImportedTexture& texture)
    {
        const std::size_t channels = texture.format == TextureFormat::R8_UNORM ? 1 : 2;
        std::vector<std::byte> expanded(texture.texels.size() / channels * 4);
        for (std::size_t texel = 0; texel < texture.texels.size() / channels; ++texel)
        {
            const std::byte gray = texture.texels[texel * channels];
            expanded[texel * 4] = gray;
            expanded[texel * 4 + 1] = gray;
            expanded[texel * 4 + 2] = gray;
            expanded[texel * 4 + 3] = channels == 2 ? texture.texels[texel * channels + 1] : std::byte{0xFF};
        }
        texture.texels = std::move(expanded);
        texture.format = TextureFormat::R8G8B8A8_UNORM;
    }
};

} // namespace

auto
make_directxtex_importer() -> std::unique_ptr<TextureImporter>
{
    return std::make_unique<DirectXTexImporter>();
}

} // namespace gfx::assets
