// The asset cooker: sidecars read (or made), keys hashed, the cache consulted, sources imported and cooked, packs written.
module gfx.assets.import;

import std;
import gfx.core.binary;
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

constexpr std::array<std::byte, 4> SCENE_MAGIC{std::byte{'G'}, std::byte{'S'}, std::byte{'C'}, std::byte{'N'}};
constexpr std::array<std::byte, 4> VIRTUAL_TEXTURE_ENTRY_MAGIC{std::byte{'G'}, std::byte{'V'}, std::byte{'T'}, std::byte{'C'}};

/// Appends @p value little-endian to @p bytes.
template<class Value>
void
append(std::vector<std::byte>& bytes,
       Value value)
{
    std::array<std::byte, sizeof(Value)> stored{};
    store_little_endian<Value>(stored, 0, value);
    bytes.insert(bytes.end(), stored.begin(), stored.end());
}

/// Appends @p text, its length first.
void
append_text(std::vector<std::byte>& bytes,
            std::string_view text)
{
    append<std::uint32_t>(bytes, static_cast<std::uint32_t>(text.size()));
    const auto* begin = reinterpret_cast<const std::byte*>(text.data());
    bytes.insert(bytes.end(), begin, begin + text.size());
}

/// A cooked scene as one derived-data entry's bytes.
[[nodiscard]] auto
serialize_scene(const CookedScene& scene) -> std::vector<std::byte>
{
    std::vector<std::byte> bytes{SCENE_MAGIC.begin(), SCENE_MAGIC.end()};
    append<std::uint32_t>(bytes, static_cast<std::uint32_t>(scene.assets.size()));
    for (const CookedSceneAsset& asset : scene.assets)
    {
        append_text(bytes, asset.key);
        append_text(bytes, asset.name);
        append<std::uint64_t>(bytes, asset.type.value());
        append<std::uint32_t>(bytes, static_cast<std::uint32_t>(asset.dependencies.size()));
        for (const std::uint32_t dependency : asset.dependencies)
        {
            append<std::uint32_t>(bytes, dependency);
        }
        append<std::uint64_t>(bytes, asset.bytes.size());
        bytes.insert(bytes.end(), asset.bytes.begin(), asset.bytes.end());
    }
    return bytes;
}

/// The cooked scene in a derived-data entry's bytes (std::nullopt when damaged: cooked again).
[[nodiscard]] auto
deserialize_scene(std::span<const std::byte> bytes) -> std::optional<CookedScene>
{
    std::size_t offset = 4;
    const auto take = [&](std::size_t count) -> std::optional<std::span<const std::byte>>
    {
        if (count > bytes.size() - offset)
        {
            return std::nullopt;
        }
        const std::span<const std::byte> taken = bytes.subspan(offset, count);
        offset += count;
        return taken;
    };
    const auto number = [&]<class Value>() -> std::optional<Value>
    {
        const std::optional<std::span<const std::byte>> taken = take(sizeof(Value));
        return taken ? std::optional<Value>{load_little_endian<Value>(*taken, 0)} : std::nullopt;
    };
    const auto text = [&]() -> std::optional<std::string>
    {
        const std::optional<std::uint32_t> length = number.template operator()<std::uint32_t>();
        const std::optional<std::span<const std::byte>> taken = length ? take(*length) : std::nullopt;
        return taken ? std::optional<std::string>{std::string{reinterpret_cast<const char*>(taken->data()), taken->size()}} : std::nullopt;
    };
    if (bytes.size() < 8 || !std::ranges::equal(bytes.first(4), SCENE_MAGIC))
    {
        return std::nullopt;
    }
    const std::optional<std::uint32_t> count = number.template operator()<std::uint32_t>();
    CookedScene scene;
    for (std::uint32_t index = 0; count && index < *count; ++index)
    {
        CookedSceneAsset asset;
        const std::optional<std::string> key = text();
        const std::optional<std::string> name = text();
        const std::optional<std::uint64_t> type = number.template operator()<std::uint64_t>();
        const std::optional<std::uint32_t> dependencies = number.template operator()<std::uint32_t>();
        if (!key || !name || !type || !dependencies || *dependencies > *count)
        {
            return std::nullopt;
        }
        asset.key = *key;
        asset.name = *name;
        asset.type = AssetTypeId{*type};
        for (std::uint32_t at = 0; at < *dependencies; ++at)
        {
            const std::optional<std::uint32_t> dependency = number.template operator()<std::uint32_t>();
            if (!dependency || *dependency >= *count)
            {
                return std::nullopt;
            }
            asset.dependencies.push_back(*dependency);
        }
        const std::optional<std::uint64_t> size = number.template operator()<std::uint64_t>();
        const std::optional<std::span<const std::byte>> payload = size ? take(static_cast<std::size_t>(*size)) : std::nullopt;
        if (!payload)
        {
            return std::nullopt;
        }
        asset.bytes.assign(payload->begin(), payload->end());
        scene.assets.push_back(std::move(asset));
    }
    if (!count || offset != bytes.size())
    {
        return std::nullopt;
    }
    return scene;
}

/// A cooked virtual texture (head and tile data) as one derived-data entry's bytes.
[[nodiscard]] auto
serialize_virtual_texture(std::span<const std::byte> head,
                          std::span<const std::byte> data) -> std::vector<std::byte>
{
    std::vector<std::byte> bytes{VIRTUAL_TEXTURE_ENTRY_MAGIC.begin(), VIRTUAL_TEXTURE_ENTRY_MAGIC.end()};
    append<std::uint64_t>(bytes, head.size());
    bytes.insert(bytes.end(), head.begin(), head.end());
    bytes.insert(bytes.end(), data.begin(), data.end());
    return bytes;
}

/// The head and tile data in a derived-data entry's bytes (std::nullopt when damaged: cooked again).
[[nodiscard]] auto
deserialize_virtual_texture(std::span<const std::byte> bytes) -> std::optional<std::pair<std::vector<std::byte>, std::vector<std::byte>>>
{
    if (bytes.size() < 12 || !std::ranges::equal(bytes.first(4), VIRTUAL_TEXTURE_ENTRY_MAGIC))
    {
        return std::nullopt;
    }
    const std::uint64_t head = load_little_endian<std::uint64_t>(bytes, 4);
    if (head > bytes.size() - 12)
    {
        return std::nullopt;
    }
    const std::span<const std::byte> rest = bytes.subspan(12);
    const auto head_bytes = static_cast<std::size_t>(head);
    return std::pair{std::vector<std::byte>{rest.begin(), rest.begin() + static_cast<std::ptrdiff_t>(head_bytes)},
                     std::vector<std::byte>{rest.begin() + static_cast<std::ptrdiff_t>(head_bytes), rest.end()}};
}

/// The tile data of the virtual texture cooked as @p head (its GUID, path and files filled), holding @p data.
[[nodiscard]] auto
tile_data_asset(const CookedAsset& head,
                std::vector<std::byte> data) -> CookedAsset
{
    return CookedAsset{.guid = derive_asset_guid(head.guid, VIRTUAL_TEXTURE_TILES_KEY),
                       .variant = 0,
                       .type = AssetTypeId::from_name(VIRTUAL_TEXTURE_TILES_TYPE_NAME),
                       .path = std::format("{}/{}", head.path, VIRTUAL_TEXTURE_TILES_KEY),
                       .bytes = std::move(data),
                       .files = head.files,
                       .cached = head.cached};
}

/// The name of type @p type in a scene's contents.
[[nodiscard]] auto
type_name(AssetTypeId type) -> std::string_view
{
    return type == asset_type_id<MeshAsset>()                       ? MeshAsset::ASSET_TYPE_NAME
           : type == asset_type_id<GeometryAsset>()                  ? GeometryAsset::ASSET_TYPE_NAME
           : type == AssetTypeId::from_name(GEOMETRY_PAGES_TYPE_NAME) ? GEOMETRY_PAGES_TYPE_NAME
           : type == asset_type_id<MaterialAsset>()                 ? MaterialAsset::ASSET_TYPE_NAME
           : type == AssetTypeId::from_name(PHYSICS_ASSET_TYPE_NAME) ? PHYSICS_ASSET_TYPE_NAME
                                                                    : TextureAsset::ASSET_TYPE_NAME;
}

/// @p text as a JSON string.
[[nodiscard]] auto
json_text(std::string_view text) -> std::string
{
    std::string quoted = "\"";
    for (const char character : text)
    {
        if (character == '"' || character == '\\')
        {
            quoted += '\\';
            quoted += character;
        }
        else if (static_cast<unsigned char>(character) < 0x20)
        {
            quoted += std::format("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(character)));
        }
        else
        {
            quoted += character;
        }
    }
    return quoted + "\"";
}

/// The scene @p scene of the source cooked as @p contents (its GUID, path and files filled): its contents blob in @p contents,
/// its parts appended to @p cooked.
void
expand_scene(const CookedScene& scene,
             CookedAsset& contents,
             std::vector<CookedAsset>& cooked)
{
    std::vector<AssetGuid> guids;
    for (const CookedSceneAsset& part : scene.assets)
    {
        guids.push_back(derive_asset_guid(contents.guid, part.key));
    }
    std::string json = "{\"assets\":[";
    for (std::size_t index = 0; index < scene.assets.size(); ++index)
    {
        const CookedSceneAsset& part = scene.assets[index];
        json += std::format("{}{{\"guid\":\"{}\",\"key\":{},\"name\":{},\"type\":\"{}\"}}", index == 0 ? "" : ",", guids[index], json_text(part.key),
                            json_text(part.name), type_name(part.type));
        CookedAsset asset{.guid = guids[index], .variant = 0, .type = part.type, .path = std::format("{}/{}", contents.path, part.key), .bytes = part.bytes,
                          .files = contents.files, .cached = contents.cached};
        for (const std::uint32_t dependency : part.dependencies)
        {
            asset.dependencies.push_back(AssetDependency{.guid = guids[dependency]});
        }
        cooked.push_back(std::move(asset));
    }
    json += "]}";
    contents.bytes = write_blob(blob_schema("gfx.scene.contents"), std::as_bytes(std::span{json}));
}

/// The virtual texture @p meta describes, from its first layer @p source (imported with the sidecar's texture settings) and the
/// layers its sidecar lists (read through @p files, imported linear unless their content is COLOR): its head and tile data.
[[nodiscard]] auto
cook_virtual_texture_source(const ImporterRegistry& registry,
                            const ByteSource& source,
                            const AssetMeta& meta,
                            const ImportContext& context,
                            const FileSource& files,
                            AssetGuid guid,
                            JobScheduler* scheduler) -> std::expected<std::pair<std::vector<std::byte>, std::vector<std::byte>>, ImportError>
{
    std::vector<ImportedTextureSource> images;
    std::vector<TextureCookSettings> cooks;
    const std::expected<ImportedTexture, ImportError> first = registry.import_texture(source, meta.texture, context, meta.importer);
    if (!first)
    {
        return std::unexpected(first.error());
    }
    std::expected<ImportedTextureSource, ImportError> first_image = ImportedTextureSource::make(*first);
    if (!first_image)
    {
        return std::unexpected(first_image.error());
    }
    images.push_back(std::move(*first_image));
    cooks.push_back(meta.cook);
    for (const VirtualTextureLayerMeta& layer : meta.virtual_texture->layers)
    {
        std::expected<std::pair<std::string, std::vector<std::byte>>, ImportError> read = files.read(layer.source, source.path, context.limits);
        if (!read)
        {
            return std::unexpected(read.error());
        }
        const ByteSource layer_source{.bytes = read->second, .path = read->first};
        const TextureImportSettings settings{.color_space = layer.cook.content == TextureContent::COLOR ? std::nullopt : std::optional{TextureColorSpace::LINEAR}};
        const std::expected<ImportedTexture, ImportError> texture = registry.import_texture(layer_source, settings, context, {});
        if (!texture)
        {
            ImportError error = texture.error();
            error.path = read->first;
            return std::unexpected(std::move(error));
        }
        std::expected<ImportedTextureSource, ImportError> image = ImportedTextureSource::make(*texture);
        if (!image)
        {
            ImportError error = image.error();
            error.path = read->first;
            return std::unexpected(std::move(error));
        }
        images.push_back(std::move(*image));
        cooks.push_back(layer.cook);
    }
    std::vector<VirtualTextureLayerSource> layers;
    for (std::size_t index = 0; index < images.size(); ++index)
    {
        layers.push_back(VirtualTextureLayerSource{.source = &images[index], .cook = cooks[index]});
    }
    MemoryTileWriter data;
    std::expected<std::vector<std::byte>, ImportError> head =
        cook_virtual_texture(layers, meta.virtual_texture->settings, AssetKey{.guid = derive_asset_guid(guid, VIRTUAL_TEXTURE_TILES_KEY)}, data, scheduler);
    if (!head)
    {
        return std::unexpected(head.error());
    }
    return std::pair{std::move(*head), data.take()};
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
                asset.type = meta.virtual_texture ? asset_type_id<VirtualTextureAsset>() : asset_type_id<TextureAsset>();
                break;
            case ImportKind::SHADER:
                asset.type = asset_type_id<ShaderAsset>();
                break;
            case ImportKind::BLOB:
            case ImportKind::SCENE:
                asset.type = asset_type_id<BlobAsset>();
                break;
            case ImportKind::AUDIO:
                asset.type = asset_type_id<AudioAsset>();
                break;
            case ImportKind::PHYSICS:
                asset.type = AssetTypeId::from_name(PHYSICS_ASSET_TYPE_NAME);
                break;
            case ImportKind::PRECOOKED:
            {
                // The file is the cooked asset: its type by its magic.
                const std::optional<std::string_view> precooked = precooked_type_name(*bytes);
                if (!precooked)
                {
                    return import_failure(ImportErrorCode::NOT_THIS_FORMAT, "neither a .gfxanim nor a .uiatlas file", path_text);
                }
                asset.type = AssetTypeId::from_name(*precooked);
                break;
            }
            default:
                return import_failure(ImportErrorCode::UNSUPPORTED, std::format("{} assets are not cooked yet", to_string(*kind)), path_text);
        }
        if (*kind == ImportKind::SCENE && variant.variant != 0)
        {
            m_diagnostics.warn(std::format("'{}': scenes have no variants yet (variant {} skipped)", path_text, variant.variant));
            continue;
        }
        const bool virtual_texture = *kind == ImportKind::TEXTURE && meta.virtual_texture.has_value();
        if (virtual_texture && variant.variant != 0)
        {
            m_diagnostics.warn(std::format("'{}': virtual textures have no variants yet (variant {} skipped)", path_text, variant.variant));
            continue;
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
            const std::optional<CookedScene> scene = current && *kind == ImportKind::SCENE ? deserialize_scene(entry->bytes) : std::nullopt;
            std::optional<std::pair<std::vector<std::byte>, std::vector<std::byte>>> tiled =
                current && virtual_texture ? deserialize_virtual_texture(entry->bytes) : std::nullopt;
            if (current && (*kind != ImportKind::SCENE || scene) && (!virtual_texture || tiled))
            {
                for (const DerivedDataDependency& dependency : entry->dependencies)
                {
                    asset.files.push_back(dependency.path);
                }
                asset.cached = true;
                ++m_statistics.cached;
                std::vector<CookedAsset> parts;
                if (scene)
                {
                    expand_scene(*scene, asset, parts);
                }
                else if (tiled)
                {
                    asset.bytes = std::move(tiled->first);
                    parts.push_back(tile_data_asset(asset, std::move(tiled->second)));
                }
                else
                {
                    asset.bytes = std::move(entry->bytes);
                }
                cooked.push_back(std::move(asset));
                std::ranges::move(parts, std::back_inserter(cooked));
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
        std::vector<std::byte> tile_data;
        switch (*kind)
        {
            case ImportKind::TEXTURE:
            {
                if (virtual_texture)
                {
                    std::expected<std::pair<std::vector<std::byte>, std::vector<std::byte>>, ImportError> made =
                        cook_virtual_texture_source(registry, byte_source, meta, context, files, asset.guid, m_description.scheduler);
                    if (!made)
                    {
                        ImportError error = made.error();
                        if (error.path.empty())
                        {
                            error.path = path_text;
                        }
                        return std::unexpected(std::move(error));
                    }
                    asset.bytes = std::move(made->first);
                    tile_data = std::move(made->second);
                    break;
                }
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
            case ImportKind::SCENE:
            {
                const std::expected<ImportedScene, ImportError> scene = registry.import_scene(byte_source, meta.scene, context, pinned);
                if (!scene)
                {
                    return std::unexpected(scene.error());
                }
                std::expected<CookedScene, ImportError> parts =
                    cook_scene(*scene, SceneCookSettings{.textures = meta.cook, .collision = meta.scene_collision, .geometry = meta.scene_geometry, .guid = asset.guid},
                               registry, context, m_description.scheduler);
                if (!parts)
                {
                    ImportError error = parts.error();
                    error.path = path_text;
                    return std::unexpected(std::move(error));
                }
                asset.bytes = serialize_scene(*parts);
                break;
            }
            case ImportKind::PHYSICS:
            {
                const std::expected<ImportedPhysics, ImportError> physics = registry.import_physics(byte_source, meta.physics, context, pinned);
                if (!physics)
                {
                    return std::unexpected(physics.error());
                }
                std::expected<std::vector<std::byte>, AssetError> written = write_physics_shape(physics->shape);
                if (!written)
                {
                    return import_failure(ImportErrorCode::INVALID_CONTENT, std::string{written.error().message}, path_text);
                }
                asset.bytes = std::move(*written);
                break;
            }
            case ImportKind::PRECOOKED:
            {
                std::expected<ImportedPrecooked, ImportError> precooked = registry.import_precooked(byte_source, {}, context, pinned);
                if (!precooked)
                {
                    return std::unexpected(precooked.error());
                }
                asset.bytes = std::move(precooked->bytes);
                break;
            }
            case ImportKind::AUDIO:
            {
                const std::expected<ImportedAudio, ImportError> sound = registry.import_audio(byte_source, meta.audio, context, pinned);
                if (!sound)
                {
                    return std::unexpected(sound.error());
                }
                const std::expected<AudioAsset, ImportError> processed = cook_audio(*sound, meta.audio_cook, m_description.scheduler);
                if (!processed)
                {
                    ImportError error = processed.error();
                    error.path = path_text;
                    return std::unexpected(std::move(error));
                }
                std::expected<std::vector<std::byte>, AssetError> written = write_audio(*processed);
                if (!written)
                {
                    return import_failure(ImportErrorCode::INTERNAL, std::string{written.error().message}, path_text);
                }
                asset.bytes = std::move(*written);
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
        DerivedData entry{.bytes = virtual_texture ? serialize_virtual_texture(asset.bytes, tile_data) : asset.bytes};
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
        std::vector<CookedAsset> parts;
        if (*kind == ImportKind::SCENE)
        {
            // The cache holds the whole scene; the pack its parts and its contents.
            const std::optional<CookedScene> scene = deserialize_scene(asset.bytes);
            expand_scene(*scene, asset, parts);
        }
        if (virtual_texture)
        {
            parts.push_back(tile_data_asset(asset, std::move(tile_data)));
        }
        cooked.push_back(std::move(asset));
        std::ranges::move(parts, std::back_inserter(cooked));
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
            // Textures (supercompressed already), Opus or Vorbis sounds, virtual textures' tile data and virtualized geometry's page
            // data (read by ranges, their tiles and pages compressed one by one) are stored as they are; the rest with zstd.
            const bool texture = asset->type == asset_type_id<TextureAsset>();
            const bool encoded_sound = asset->type == asset_type_id<AudioAsset>() && asset->bytes.size() > 6 && asset->bytes[6] != std::byte{0};
            const bool tile_data = asset->type == AssetTypeId::from_name(VIRTUAL_TEXTURE_TILES_TYPE_NAME)
                                   || asset->type == AssetTypeId::from_name(GEOMETRY_PAGES_TYPE_NAME);
            const bool stored = texture || encoded_sound || tile_data;
            writer.add(PackEntryDescription{.guid = asset->guid,
                                            .variant = asset->variant,
                                            .type = asset->type,
                                            .version = asset->version,
                                            .path = asset->path,
                                            .compression = stored ? CompressionKind::NONE : CompressionKind::ZSTD,
                                            .level = stored ? 0 : 9,
                                            .bytes = asset->bytes,
                                            .dependencies = asset->dependencies});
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
