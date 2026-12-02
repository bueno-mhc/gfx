// The asset cooker: sidecars read (or made), keys hashed, the cache consulted, sources imported and cooked, packs written.
module gfx.assets.import;

import std;
import gfx.core.jobs;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

/// A path as UTF-8 text with '/' separators.
[[nodiscard]] auto
utf8(const std::filesystem::path& path) -> std::string
{
    const std::u8string text = path.generic_u8string();
    return std::string{text.begin(), text.end()};
}

/// UTF-8 text as a path.
[[nodiscard]] auto
path_of(std::string_view text) -> std::filesystem::path
{
    return std::filesystem::path{std::u8string{text.begin(), text.end()}};
}

/// The bytes of @p path, or INPUT_OUTPUT.
[[nodiscard]] auto
read_bytes(const std::filesystem::path& path) -> std::expected<std::vector<std::byte>, ImportError>
{
    std::ifstream file{path, std::ios::binary};
    if (!file)
    {
        return import_failure(ImportErrorCode::INPUT_OUTPUT, "the file cannot be opened", utf8(path));
    }
    file.seekg(0, std::ios::end);
    const std::streamoff size = file.tellg();
    file.seekg(0, std::ios::beg);
    std::vector<std::byte> bytes(static_cast<std::size_t>(std::max<std::streamoff>(size, 0)));
    if (size < 0 || !file.read(reinterpret_cast<char*>(bytes.data()), size))
    {
        return import_failure(ImportErrorCode::INPUT_OUTPUT, "the file cannot be read", utf8(path));
    }
    return bytes;
}

/// @p texture with its top @p levels mip levels dropped (at least one level stays).
void
drop_levels(TextureAsset& texture,
            std::uint32_t levels)
{
    const std::uint32_t dropped = std::min(levels, texture.mip_levels - 1);
    if (dropped == 0)
    {
        return;
    }
    const std::uint64_t offset = texture.level_offset(dropped);
    texture.texels.erase(texture.texels.begin(), texture.texels.begin() + static_cast<std::ptrdiff_t>(offset));
    texture.width = std::max(1U, texture.width >> dropped);
    texture.height = std::max(1U, texture.height >> dropped);
    texture.depth = std::max(1U, texture.depth >> dropped);
    texture.mip_levels -= dropped;
}

/// The kind of importer named @p identifier in @p registry.
[[nodiscard]] auto
pinned_kind(const ImporterRegistry& registry,
            std::string_view identifier) -> std::optional<ImportKind>
{
    for (const ImporterInformation* information : registry.importers())
    {
        if (information->identifier == identifier)
        {
            return information->kind;
        }
    }
    return std::nullopt;
}

} // namespace

AssetCooker::AssetCooker(CookerDescription description)
    : m_description(std::move(description))
    , m_builtins(m_description.registry == nullptr ? ImporterRegistry::with_builtins() : ImporterRegistry{})
{
}

auto
AssetCooker::cook(std::string_view source) -> std::expected<std::vector<CookedAsset>, ImportError>
{
    // The sidecar first (made when allowed), then the kind, then each variant from the cache or cooked.
    const ImporterRegistry& registry = m_description.registry != nullptr ? *m_description.registry : m_builtins;
    const std::filesystem::path source_path = path_of(source);
    const std::filesystem::path root = m_description.root.empty() ? source_path.parent_path() : path_of(m_description.root);
    const std::string sidecar = meta_path(source);
    AssetMeta meta{};
    if (std::filesystem::exists(path_of(sidecar)))
    {
        const std::expected<std::vector<std::byte>, ImportError> text = read_bytes(path_of(sidecar));
        if (!text)
        {
            return std::unexpected(text.error());
        }
        std::expected<AssetMeta, ImportError> parsed = parse_meta(std::string_view{reinterpret_cast<const char*>(text->data()), text->size()});
        if (!parsed)
        {
            ImportError error = parsed.error();
            error.path = sidecar;
            return std::unexpected(std::move(error));
        }
        meta = std::move(*parsed);
    }
    else if (m_description.create_missing_meta)
    {
        meta.guid = generate_asset_guid();
        std::ofstream file{path_of(sidecar), std::ios::binary | std::ios::trunc};
        const std::string text = format_meta(meta);
        file.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!file)
        {
            return import_failure(ImportErrorCode::INPUT_OUTPUT, "the sidecar cannot be written", sidecar);
        }
        ++m_statistics.sidecars_created;
        m_diagnostics.note(std::format("'{}': sidecar made with the GUID {}", sidecar, meta.guid));
    }
    else
    {
        return import_failure(ImportErrorCode::INVALID_CONTENT,
                              std::format("no sidecar '{}' (write one, or run gfx_asset_cooker --create-meta once)", sidecar), std::string{source});
    }

    std::vector<AssetVariantMeta> variants{AssetVariantMeta{.variant = 0}};
    variants.insert(variants.end(), meta.variants.begin(), meta.variants.end());
    std::vector<CookedAsset> cooked;
    for (const AssetVariantMeta& variant : variants)
    {
        const std::filesystem::path variant_path = variant.source.empty() ? source_path : source_path.parent_path() / path_of(variant.source);
        const std::expected<std::vector<std::byte>, ImportError> bytes = read_bytes(variant_path);
        if (!bytes)
        {
            return std::unexpected(bytes.error());
        }
        const std::string path_text = utf8(variant_path);
        const ByteSource byte_source{.bytes = *bytes, .path = path_text};
        const std::optional<ImportKind> kind = meta.importer.empty() ? registry.kind_of(byte_source) : pinned_kind(registry, meta.importer);
        if (!kind)
        {
            return import_failure(meta.importer.empty() ? ImportErrorCode::NOT_THIS_FORMAT : ImportErrorCode::UNSUPPORTED,
                                  meta.importer.empty() ? std::string{"no importer recognizes the format"} : std::format("no importer is named '{}'", meta.importer),
                                  path_text);
        }
        CookedAsset asset{.guid = meta.guid, .variant = variant.variant};
        std::error_code relative_error;
        const std::filesystem::path relative = std::filesystem::relative(variant_path, root, relative_error);
        asset.path = relative_error || relative.empty() || utf8(relative).starts_with("..") ? utf8(variant_path.filename()) : utf8(relative);
        asset.files = {utf8(source_path), utf8(path_of(sidecar))};
        if (!variant.source.empty())
        {
            asset.files.push_back(path_text);
        }
        switch (*kind)
        {
            case ImportKind::TEXTURE:
                asset.type = asset_type_id<TextureAsset>();
                break;
            case ImportKind::SHADER:
                asset.type = asset_type_id<ShaderAsset>();
                break;
            case ImportKind::BLOB:
                asset.type = asset_type_id<BlobAsset>();
                break;
            default:
                return import_failure(ImportErrorCode::UNSUPPORTED, std::format("{} assets are not cooked yet", to_string(*kind)), path_text);
        }

        // The cache: a hit counts only while the files read when it was cooked are unchanged.
        const Hash128 key = derived_data_key(*bytes, registry.fingerprint(*kind), settings_text(meta, *kind),
                                             std::format("variant={};drop_mip_levels={}", variant.variant, variant.drop_mip_levels));
        if (m_description.cache != nullptr)
        {
            std::optional<DerivedData> entry = m_description.cache->find(key);
            const bool current = entry && std::ranges::all_of(entry->dependencies, [](const DerivedDataDependency& dependency) {
                const std::expected<std::vector<std::byte>, ImportError> contents = read_bytes(path_of(dependency.path));
                return contents && xxh3_128(*contents) == dependency.hash;
            });
            if (current)
            {
                asset.bytes = std::move(entry->bytes);
                for (const DerivedDataDependency& dependency : entry->dependencies)
                {
                    asset.files.push_back(dependency.path);
                }
                asset.cached = true;
                ++m_statistics.cached;
                cooked.push_back(std::move(asset));
                continue;
            }
        }

        // Imported and cooked.
        FileSource files{utf8(root)};
        for (const std::string& directory : m_description.search_directories)
        {
            files.add_search_directory(directory);
        }
        const ImportContext context{.files = &files, .diagnostics = &m_diagnostics, .limits = m_description.limits};
        const std::string_view pinned = meta.importer;
        switch (*kind)
        {
            case ImportKind::TEXTURE:
            {
                const std::expected<ImportedTexture, ImportError> texture = registry.import_texture(byte_source, meta.texture, context, pinned);
                if (!texture)
                {
                    return std::unexpected(texture.error());
                }
                std::expected<TextureAsset, ImportError> processed = process_texture(*texture, meta.cook, m_description.scheduler);
                if (!processed)
                {
                    ImportError error = processed.error();
                    error.path = path_text;
                    return std::unexpected(std::move(error));
                }
                drop_levels(*processed, variant.drop_mip_levels);
                std::expected<std::vector<std::byte>, AssetError> written = write_texture(*processed, meta.cook.supercompression_level);
                if (!written)
                {
                    return import_failure(ImportErrorCode::INTERNAL, std::string{written.error().message}, path_text);
                }
                asset.bytes = std::move(*written);
                break;
            }
            case ImportKind::SHADER:
            {
                const std::expected<ImportedShader, ImportError> shader = registry.import_shader(byte_source, meta.shader, context, pinned);
                if (!shader)
                {
                    return std::unexpected(shader.error());
                }
                asset.bytes = cook_shader(*shader);
                break;
            }
            default:
            {
                const std::expected<ImportedBlob, ImportError> blob = registry.import_blob(byte_source, meta.blob, context, pinned);
                if (!blob)
                {
                    return std::unexpected(blob.error());
                }
                asset.bytes = cook_blob(*blob);
                break;
            }
        }
        DerivedData entry{.bytes = asset.bytes};
        for (const std::string& read : files.files_read())
        {
            const std::expected<std::vector<std::byte>, ImportError> contents = read_bytes(path_of(read));
            if (contents)
            {
                entry.dependencies.push_back(DerivedDataDependency{.path = read, .hash = xxh3_128(*contents)});
            }
            asset.files.push_back(read);
        }
        if (m_description.cache != nullptr)
        {
            m_description.cache->store(key, entry);
        }
        ++m_statistics.cooked;
        cooked.push_back(std::move(asset));
    }
    return cooked;
}

auto
write_asset_pack(std::span<const CookedAsset> assets,
                 std::string_view path) -> std::expected<void, ImportError>
{
    // Sorted by key (the order streaming reads them); textures are already supercompressed, so they are stored as they are.
    std::vector<const CookedAsset*> sorted;
    for (const CookedAsset& asset : assets)
    {
        sorted.push_back(&asset);
    }
    std::ranges::sort(sorted, [](const CookedAsset* first, const CookedAsset* second) {
        return std::tie(first->guid, first->variant) < std::tie(second->guid, second->variant);
    });
    for (std::size_t index = 1; index < sorted.size(); ++index)
    {
        if (sorted[index - 1]->guid == sorted[index]->guid && sorted[index - 1]->variant == sorted[index]->variant)
        {
            return import_failure(ImportErrorCode::INVALID_CONTENT,
                                  std::format("'{}' and '{}' share the GUID {} and variant {}", sorted[index - 1]->path, sorted[index]->path, sorted[index]->guid,
                                              sorted[index]->variant));
        }
    }
    try
    {
        PackWriter writer{path_of(path)};
        for (const CookedAsset* asset : sorted)
        {
            const bool texture = asset->type == asset_type_id<TextureAsset>();
            writer.add(PackEntryDescription{.guid = asset->guid,
                                            .variant = asset->variant,
                                            .type = asset->type,
                                            .version = asset->version,
                                            .path = asset->path,
                                            .compression = texture ? CompressionKind::NONE : CompressionKind::ZSTD,
                                            .level = texture ? 0 : 9,
                                            .bytes = asset->bytes});
        }
        writer.finish();
        return {};
    }
    catch (const std::exception& exception)
    {
        return import_failure(ImportErrorCode::INPUT_OUTPUT, exception.what(), std::string{path});
    }
}

} // namespace gfx::assets
