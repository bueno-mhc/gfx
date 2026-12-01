// texture.ktx: KTX2 files read by TextureAsset's reader (libktx) — the texture as it was cooked.
module gfx.assets.import;

import std;
import gfx.core.types;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

constexpr std::array<std::string_view, 2> EXTENSIONS{".ktx2", ".ktx"};

constexpr std::array<MagicBytes, 2> MAGICS{
    MagicBytes{.offset = 0, .bytes = std::string_view{"\xABKTX 20\xBB\r\n\x1A\n", 12}},
    MagicBytes{.offset = 0, .bytes = std::string_view{"\xABKTX 11\xBB\r\n\x1A\n", 12}},
};

constexpr ImporterInformation INFORMATION{
    .identifier = "texture.ktx",
    .kind = ImportKind::TEXTURE,
    .version = Version{.major = 1, .minor = 0, .patch = 0},
    .library = "libktx",
    .library_version = "4.4.0",
    .license = "Apache-2.0",
    .extensions = EXTENSIONS,
    .magics = MAGICS,
    .capabilities = ImporterCapability::THREAD_SAFE | ImporterCapability::HIGH_DYNAMIC_RANGE,
};

/// Whether @p format is sRGB-encoded.
[[nodiscard]] constexpr auto
srgb_format(TextureFormat format) noexcept -> bool
{
    return format == TextureFormat::R8G8B8A8_SRGB || format == TextureFormat::BC1_RGBA_SRGB_BLOCK || format == TextureFormat::BC2_SRGB_BLOCK ||
           format == TextureFormat::BC3_SRGB_BLOCK || format == TextureFormat::BC7_SRGB_BLOCK || format == TextureFormat::ASTC_4x4_SRGB_BLOCK;
}

/// Reads KTX2 files.
class KtxImporter final : public TextureImporter
{
public:
    [[nodiscard]] auto information() const noexcept -> const ImporterInformation& override
    {
        return INFORMATION;
    }

    [[nodiscard]] auto probe(std::span<const std::byte> head,
                             std::string_view path) const noexcept -> ProbeResult override
    {
        // Signatures only: an extension alone does not make a KTX file.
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
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, "no memory for the texture", source.path);
        }
        catch (...)
        {
            return import_failure(ImportErrorCode::INTERNAL, "the texture could not be imported", source.path);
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
        if (probe_by_information(INFORMATION, source.bytes, source.path) != ProbeResult::CERTAIN)
        {
            return import_failure(ImportErrorCode::NOT_THIS_FORMAT, "not a KTX file", source.path);
        }
        std::expected<TextureAsset, AssetError> decoded = TextureAsset::decode(DecodeInput{.bytes = source.bytes});
        if (!decoded)
        {
            const AssetErrorCode code = decoded.error().code;
            return import_failure(code == AssetErrorCode::CORRUPT          ? ImportErrorCode::CORRUPT
                                  : code == AssetErrorCode::LIMIT_EXCEEDED ? ImportErrorCode::LIMIT_EXCEEDED
                                  : code == AssetErrorCode::OUT_OF_MEMORY  ? ImportErrorCode::LIMIT_EXCEEDED
                                                                           : ImportErrorCode::UNSUPPORTED,
                                  std::format("libktx: {}", decoded.error().message), source.path);
        }
        const std::uint64_t pixels = std::uint64_t{decoded->width} * decoded->height * decoded->depth * decoded->layers * decoded->faces;
        if (decoded->width > context.limits.maximum_dimension || decoded->height > context.limits.maximum_dimension ||
            decoded->depth > context.limits.maximum_dimension || pixels > context.limits.maximum_pixels)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, std::format("{} × {} × {} texels exceed the limits", decoded->width, decoded->height, decoded->depth),
                                  source.path);
        }
        if (settings.color_space && (*settings.color_space == TextureColorSpace::SRGB) != srgb_format(decoded->format))
        {
            context.warn(std::format("'{}': a KTX2 texture keeps the color space it was cooked with ({})", source.path, to_string(decoded->format)));
        }
        return ImportedTexture{.width = decoded->width,
                               .height = decoded->height,
                               .depth = decoded->depth,
                               .layers = decoded->layers,
                               .faces = decoded->faces,
                               .mip_levels = decoded->mip_levels,
                               .format = decoded->format,
                               .color_space = srgb_format(decoded->format) ? TextureColorSpace::SRGB : TextureColorSpace::LINEAR,
                               .texels = std::move(decoded->texels)};
    }
};

} // namespace

auto
make_ktx_importer() -> std::unique_ptr<TextureImporter>
{
    return std::make_unique<KtxImporter>();
}

} // namespace gfx::assets
