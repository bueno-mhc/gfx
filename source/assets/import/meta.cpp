// `.meta` sidecars: JSON flattened by nlohmann/json (json_canonical.cpp) into (path, value) leaves read here field by field;
// written back with only what differs from the defaults.
module;

#include "json_canonical.hpp"

module gfx.assets.import;

import std;
import gfx.core.enums;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

/// One leaf of a sidecar.
struct Leaf
{
    std::string path{};
    int kind = GFX_JSON_NULL;
    std::string value{};
};

/// A field that is wrong.
[[nodiscard]] auto
wrong(const Leaf& leaf,
      std::string_view expectation) -> std::unexpected<ImportError>
{
    return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("'{}': {} expected", leaf.path, expectation));
}

/// The string of @p leaf.
[[nodiscard]] auto
read_string(const Leaf& leaf) -> std::expected<std::string, ImportError>
{
    if (leaf.kind != GFX_JSON_STRING)
    {
        return wrong(leaf, "a string");
    }
    return leaf.value;
}

/// The boolean of @p leaf.
[[nodiscard]] auto
read_boolean(const Leaf& leaf) -> std::expected<bool, ImportError>
{
    if (leaf.kind != GFX_JSON_BOOLEAN)
    {
        return wrong(leaf, "true or false");
    }
    return leaf.value == "true";
}

/// The integer of @p leaf within [@p minimum, @p maximum].
[[nodiscard]] auto
read_integer(const Leaf& leaf,
             std::int64_t minimum,
             std::int64_t maximum) -> std::expected<std::int64_t, ImportError>
{
    std::int64_t value = 0;
    const auto [end, problem] = std::from_chars(leaf.value.data(), leaf.value.data() + leaf.value.size(), value);
    if (leaf.kind != GFX_JSON_INTEGER || problem != std::errc{} || end != leaf.value.data() + leaf.value.size() || value < minimum || value > maximum)
    {
        return wrong(leaf, std::format("an integer from {} to {}", minimum, maximum));
    }
    return value;
}

/// The enumerator of @p leaf (its name).
template<class Enumeration>
[[nodiscard]] auto
read_enumerator(const Leaf& leaf) -> std::expected<Enumeration, ImportError>
{
    const std::optional<Enumeration> value = leaf.kind == GFX_JSON_STRING ? from_string<Enumeration>(leaf.value) : std::nullopt;
    if (!value)
    {
        std::string names;
        for (const auto& entry : EnumerationTraits<Enumeration>::NAMES)
        {
            names += names.empty() ? "" : ", ";
            names += entry.name;
        }
        return wrong(leaf, std::format("one of {}", names));
    }
    return *value;
}

/// @p text as a JSON string (quoted, escaped).
[[nodiscard]] auto
json_string(std::string_view text) -> std::string
{
    std::string quoted = "\"";
    for (const char character : text)
    {
        switch (character)
        {
            case '"':
                quoted += "\\\"";
                break;
            case '\\':
                quoted += "\\\\";
                break;
            case '\n':
                quoted += "\\n";
                break;
            case '\t':
                quoted += "\\t";
                break;
            case '\r':
                quoted += "\\r";
                break;
            default:
                if (static_cast<unsigned char>(character) < 0x20)
                {
                    quoted += std::format("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(character)));
                }
                else
                {
                    quoted += character;
                }
        }
    }
    return quoted + "\"";
}

/// Applies the leaf @p leaf (its path split into @p parts) to @p meta.
[[nodiscard]] auto
apply(AssetMeta& meta,
      const Leaf& leaf,
      const std::vector<std::string_view>& parts,
      bool& has_format,
      bool& has_version,
      bool& has_guid) -> std::expected<void, ImportError>
{
    // Containers left empty ({} or []) are allowed where a container belongs.
    const std::string_view head = parts[0];
    if (leaf.kind == GFX_JSON_EMPTY && head == "virtual_texture")
    {
        // {} makes the texture a virtual texture with the defaults; [] no layers beside the first; {} a layer (its source is
        // then missing, reported once everything is read).
        if (parts.size() == 1 || (parts.size() == 2 && parts[1] == "layers"))
        {
            if (!meta.virtual_texture)
            {
                meta.virtual_texture.emplace();
            }
            return {};
        }
        if (parts.size() != 3 || parts[1] != "layers")
        {
            return wrong(leaf, "a value");
        }
    }
    else if (leaf.kind == GFX_JSON_EMPTY && parts.size() == 2 && head == "scene" && parts[1] == "world")
    {
        // {} cooks the scene as a world with the defaults.
        if (!meta.scene_world)
        {
            meta.scene_world.emplace();
        }
        return {};
    }
    else if (leaf.kind == GFX_JSON_EMPTY && parts.size() == 2 && head == "scene" && parts[1] == "geometry")
    {
        // {} cooks the scene's large meshes as virtualized geometry with the defaults.
        if (!meta.scene_geometry)
        {
            meta.scene_geometry.emplace();
        }
        return {};
    }
    else if (leaf.kind == GFX_JSON_EMPTY)
    {
        const bool container = parts.size() == 1 ? (head == "texture" || head == "cook" || head == "shader" || head == "blob" || head == "scene" || head == "audio" || head == "physics" || head == "variants")
                                                  : (parts.size() == 2 && head == "shader" && parts[1] == "definitions");
        return container ? std::expected<void, ImportError>{} : std::expected<void, ImportError>{wrong(leaf, "a value")};
    }
    const auto set = [](auto& target, auto read) -> std::expected<void, ImportError>
    {
        auto value = read();
        if (!value)
        {
            return std::unexpected(value.error());
        }
        target = std::move(*value);
        return {};
    };
    if (parts.size() == 1)
    {
        if (head == "format")
        {
            if (leaf.kind != GFX_JSON_STRING || leaf.value != ASSET_META_FORMAT)
            {
                return wrong(leaf, std::format("\"{}\"", ASSET_META_FORMAT));
            }
            has_format = true;
            return {};
        }
        if (head == "version")
        {
            const std::expected<std::int64_t, ImportError> version = read_integer(leaf, 1, ASSET_META_VERSION);
            has_version = version.has_value();
            return version ? std::expected<void, ImportError>{} : std::unexpected(version.error());
        }
        if (head == "guid")
        {
            const std::optional<AssetGuid> guid = leaf.kind == GFX_JSON_STRING ? AssetGuid::parse(leaf.value) : std::nullopt;
            if (!guid || !*guid)
            {
                return wrong(leaf, "a GUID (8-4-4-4-12 hexadecimal digits, not nil)");
            }
            meta.guid = *guid;
            has_guid = true;
            return {};
        }
        if (head == "importer")
        {
            return set(meta.importer, [&] { return read_string(leaf); });
        }
    }
    else if (parts.size() == 2 && head == "texture")
    {
        if (parts[1] == "color_space")
        {
            return set(meta.texture.color_space, [&] -> std::expected<std::optional<TextureColorSpace>, ImportError> {
                const std::expected<TextureColorSpace, ImportError> space = read_enumerator<TextureColorSpace>(leaf);
                return space ? std::expected<std::optional<TextureColorSpace>, ImportError>{*space} : std::unexpected(space.error());
            });
        }
        if (parts[1] == "keep_channels")
        {
            return set(meta.texture.keep_channels, [&] { return read_boolean(leaf); });
        }
    }
    else if (parts.size() == 2 && head == "cook")
    {
        if (parts[1] == "encoding")
        {
            return set(meta.cook.encoding, [&] { return read_enumerator<TextureEncoding>(leaf); });
        }
        if (parts[1] == "content")
        {
            return set(meta.cook.content, [&] { return read_enumerator<TextureContent>(leaf); });
        }
        if (parts[1] == "generate_mipmaps")
        {
            return set(meta.cook.generate_mipmaps, [&] { return read_boolean(leaf); });
        }
        if (parts[1] == "filter")
        {
            return set(meta.cook.filter, [&] { return read_enumerator<MipmapFilter>(leaf); });
        }
        if (parts[1] == "quality")
        {
            return set(meta.cook.quality, [&] { return read_enumerator<BlockCompressionQuality>(leaf); });
        }
        if (parts[1] == "supercompression_level")
        {
            return set(meta.cook.supercompression_level, [&] -> std::expected<int, ImportError> {
                const std::expected<std::int64_t, ImportError> level = read_integer(leaf, 0, 22);
                return level ? std::expected<int, ImportError>{static_cast<int>(*level)} : std::unexpected(level.error());
            });
        }
    }
    else if (head == "shader" && parts.size() >= 2)
    {
        if (parts.size() == 2 && parts[1] == "stage")
        {
            return set(meta.shader.stage, [&] -> std::expected<std::optional<ShaderAssetStage>, ImportError> {
                const std::expected<ShaderAssetStage, ImportError> stage = read_enumerator<ShaderAssetStage>(leaf);
                return stage ? std::expected<std::optional<ShaderAssetStage>, ImportError>{*stage} : std::unexpected(stage.error());
            });
        }
        if (parts.size() == 2 && parts[1] == "language")
        {
            return set(meta.shader.language, [&] { return read_enumerator<ShaderSourceLanguage>(leaf); });
        }
        if (parts.size() == 2 && parts[1] == "entry_point")
        {
            return set(meta.shader.entry_point, [&] { return read_string(leaf); });
        }
        if (parts.size() == 2 && parts[1] == "debug_information")
        {
            return set(meta.shader.debug_information, [&] { return read_boolean(leaf); });
        }
        if (parts.size() == 3 && parts[1] == "definitions")
        {
            const std::expected<std::string, ImportError> value = read_string(leaf);
            if (!value)
            {
                return std::unexpected(value.error());
            }
            meta.shader.definitions.push_back(ShaderDefinition{.name = std::string{parts[2]}, .value = *value});
            return {};
        }
    }
    else if (parts.size() == 2 && head == "blob" && parts[1] == "schema")
    {
        return set(meta.blob.schema, [&] { return read_string(leaf); });
    }
    else if (parts.size() == 2 && head == "scene" && parts[1] == "scale")
    {
        float scale = 0.0F;
        const auto [end, problem] = std::from_chars(leaf.value.data(), leaf.value.data() + leaf.value.size(), scale);
        if ((leaf.kind != GFX_JSON_NUMBER && leaf.kind != GFX_JSON_INTEGER) || problem != std::errc{} || !std::isfinite(scale) || scale <= 0.0F)
        {
            return wrong(leaf, "a positive number");
        }
        meta.scene.scale = scale;
        return {};
    }
    else if (parts.size() == 2 && head == "scene" && parts[1] == "collision")
    {
        return set(meta.scene_collision, [&] -> std::expected<std::optional<PhysicsShapeKind>, ImportError> {
            const std::expected<PhysicsShapeKind, ImportError> kind = read_enumerator<PhysicsShapeKind>(leaf);
            if (!kind)
            {
                return std::unexpected(kind.error());
            }
            if (*kind != PhysicsShapeKind::TRIANGLE_MESH && *kind != PhysicsShapeKind::CONVEX_HULL)
            {
                return std::unexpected(wrong(leaf, "TRIANGLE_MESH or CONVEX_HULL").error());
            }
            return std::optional{*kind};
        });
    }
    else if (parts.size() == 3 && head == "scene" && parts[1] == "geometry")
    {
        if (!meta.scene_geometry)
        {
            meta.scene_geometry.emplace();
        }
        SceneGeometrySettings& geometry = *meta.scene_geometry;
        const auto integer = [&](std::uint32_t& target,
                                 std::int64_t minimum,
                                 std::int64_t maximum) -> std::expected<void, ImportError> {
            const std::expected<std::int64_t, ImportError> value = read_integer(leaf, minimum, maximum);
            if (!value)
            {
                return std::unexpected(value.error());
            }
            target = static_cast<std::uint32_t>(*value);
            return {};
        };
        const auto weight = [&](float& target) -> std::expected<void, ImportError> {
            float value = 0.0F;
            const auto [end, problem] = std::from_chars(leaf.value.data(), leaf.value.data() + leaf.value.size(), value);
            if ((leaf.kind != GFX_JSON_NUMBER && leaf.kind != GFX_JSON_INTEGER) || problem != std::errc{} || !std::isfinite(value) || value < 0.0F)
            {
                return wrong(leaf, "a number, 0 or more");
            }
            target = value;
            return {};
        };
        if (parts[2] == "minimum_triangles")
        {
            return integer(geometry.minimum_triangles, 0, std::numeric_limits<std::uint32_t>::max());
        }
        if (parts[2] == "cluster_triangles")
        {
            return integer(geometry.cook.cluster_triangles, MINIMUM_GEOMETRY_CLUSTER_TRIANGLES, MAXIMUM_GEOMETRY_CLUSTER_TRIANGLES);
        }
        if (parts[2] == "position_bits")
        {
            return integer(geometry.cook.position_bits, MINIMUM_GEOMETRY_POSITION_BITS, MAXIMUM_GEOMETRY_POSITION_BITS);
        }
        if (parts[2] == "page_bytes")
        {
            return integer(geometry.cook.page_bytes, MINIMUM_GEOMETRY_PAGE_BYTES, MAXIMUM_GEOMETRY_PAGE_BYTES);
        }
        if (parts[2] == "hierarchy_width")
        {
            return integer(geometry.cook.hierarchy_width, 2, MAXIMUM_GEOMETRY_HIERARCHY_WIDTH);
        }
        if (parts[2] == "compression")
        {
            return set(geometry.cook.compression, [&] { return read_enumerator<CompressionKind>(leaf); });
        }
        if (parts[2] == "codec")
        {
            return set(geometry.cook.codec, [&] { return read_enumerator<GeometryCodec>(leaf); });
        }
        if (parts[2] == "compression_level")
        {
            return set(geometry.cook.compression_level, [&] -> std::expected<int, ImportError> {
                const std::expected<std::int64_t, ImportError> level = read_integer(leaf, 0, 22);
                return level ? std::expected<int, ImportError>{static_cast<int>(*level)} : std::unexpected(level.error());
            });
        }
        if (parts[2] == "normal_weight")
        {
            return weight(geometry.cook.normal_weight);
        }
        if (parts[2] == "uv_weight")
        {
            return weight(geometry.cook.uv_weight);
        }
    }
    else if (parts.size() == 3 && head == "scene" && parts[1] == "world")
    {
        if (!meta.scene_world)
        {
            meta.scene_world.emplace();
        }
        SceneWorldSettings& world = *meta.scene_world;
        if (parts[2] == "cell_size")
        {
            float size = 0.0F;
            const auto [end, problem] = std::from_chars(leaf.value.data(), leaf.value.data() + leaf.value.size(), size);
            if ((leaf.kind != GFX_JSON_NUMBER && leaf.kind != GFX_JSON_INTEGER) || problem != std::errc{} || !std::isfinite(size) || size <= 0.0F)
            {
                return wrong(leaf, "a positive number");
            }
            world.cell_size = size;
            return {};
        }
        if (parts[2] == "layer")
        {
            std::expected<std::string, ImportError> layer = read_string(leaf);
            if (!layer)
            {
                return std::unexpected(layer.error());
            }
            if (layer->empty() || layer->size() > MAXIMUM_WORLD_LAYER_NAME_BYTES || layer->find('\0') != std::string::npos)
            {
                return wrong(leaf, "a name of 1 to 255 bytes");
            }
            world.layer = std::move(*layer);
            return {};
        }
    }
    else if (parts.size() == 2 && head == "physics" && parts[1] == "scale")
    {
        float scale = 0.0F;
        const auto [end, problem] = std::from_chars(leaf.value.data(), leaf.value.data() + leaf.value.size(), scale);
        if ((leaf.kind != GFX_JSON_NUMBER && leaf.kind != GFX_JSON_INTEGER) || problem != std::errc{} || !std::isfinite(scale) || scale <= 0.0F)
        {
            return wrong(leaf, "a positive number");
        }
        meta.physics.scale = scale;
        return {};
    }
    else if (parts.size() == 2 && head == "audio")
    {
        if (parts[1] == "downmix")
        {
            return set(meta.audio.downmix, [&] { return read_boolean(leaf); });
        }
        if (parts[1] == "encoding")
        {
            return set(meta.audio_cook.encoding, [&] { return read_enumerator<AudioEncoding>(leaf); });
        }
        if (parts[1] == "bitrate")
        {
            return set(meta.audio_cook.bitrate, [&] -> std::expected<std::uint32_t, ImportError> {
                const std::expected<std::int64_t, ImportError> bits = read_integer(leaf, 0, 2048000);
                return bits ? std::expected<std::uint32_t, ImportError>{static_cast<std::uint32_t>(*bits)} : std::unexpected(bits.error());
            });
        }
        if (parts[1] == "complexity")
        {
            return set(meta.audio_cook.complexity, [&] -> std::expected<std::uint32_t, ImportError> {
                const std::expected<std::int64_t, ImportError> complexity = read_integer(leaf, 0, 10);
                return complexity ? std::expected<std::uint32_t, ImportError>{static_cast<std::uint32_t>(*complexity)} : std::unexpected(complexity.error());
            });
        }
        if (parts[1] == "streaming_seconds")
        {
            double seconds = 0.0;
            const auto [end, problem] = std::from_chars(leaf.value.data(), leaf.value.data() + leaf.value.size(), seconds);
            if ((leaf.kind != GFX_JSON_NUMBER && leaf.kind != GFX_JSON_INTEGER) || problem != std::errc{} || !std::isfinite(seconds) || seconds < 0.0)
            {
                return wrong(leaf, "a number of seconds, 0 or more");
            }
            meta.audio_cook.streaming_seconds = seconds;
            return {};
        }
    }
    else if (head == "virtual_texture" && (parts.size() == 2 || (parts.size() == 4 && parts[1] == "layers") || (parts.size() == 3 && parts[1] == "layers")))
    {
        if (!meta.virtual_texture)
        {
            meta.virtual_texture.emplace();
        }
        VirtualTextureMeta& virtual_texture = *meta.virtual_texture;
        if (parts.size() == 2)
        {
            if (parts[1] == "tile_size")
            {
                const std::expected<std::int64_t, ImportError> size = read_integer(leaf, MINIMUM_VIRTUAL_TEXTURE_TILE_SIZE, MAXIMUM_VIRTUAL_TEXTURE_TILE_SIZE);
                if (!size || !std::has_single_bit(static_cast<std::uint64_t>(*size)))
                {
                    return wrong(leaf, std::format("a power of two from {} to {}", MINIMUM_VIRTUAL_TEXTURE_TILE_SIZE, MAXIMUM_VIRTUAL_TEXTURE_TILE_SIZE));
                }
                virtual_texture.settings.tile_size = static_cast<std::uint32_t>(*size);
                return {};
            }
            if (parts[1] == "address")
            {
                return set(virtual_texture.settings.address, [&] { return read_enumerator<VirtualTextureAddress>(leaf); });
            }
            if (parts[1] == "compression")
            {
                return set(virtual_texture.settings.compression, [&] { return read_enumerator<CompressionKind>(leaf); });
            }
            if (parts[1] == "compression_level")
            {
                return set(virtual_texture.settings.compression_level, [&] -> std::expected<int, ImportError> {
                    const std::expected<std::int64_t, ImportError> level = read_integer(leaf, 0, 22);
                    return level ? std::expected<int, ImportError>{static_cast<int>(*level)} : std::unexpected(level.error());
                });
            }
        }
        else
        {
            std::size_t index = 0;
            const auto [end, problem] = std::from_chars(parts[2].data(), parts[2].data() + parts[2].size(), index);
            if (problem != std::errc{} || end != parts[2].data() + parts[2].size() || index >= MAXIMUM_VIRTUAL_TEXTURE_LAYERS)
            {
                return wrong(leaf, "a layer index");
            }
            if (virtual_texture.layers.size() <= index)
            {
                virtual_texture.layers.resize(index + 1);
            }
            VirtualTextureLayerMeta& layer = virtual_texture.layers[index];
            if (parts.size() == 3)
            {
                return leaf.kind == GFX_JSON_EMPTY ? std::expected<void, ImportError>{} : std::expected<void, ImportError>{wrong(leaf, "a layer object")};
            }
            if (parts[3] == "source")
            {
                return set(layer.source, [&] { return read_string(leaf); });
            }
            if (parts[3] == "encoding")
            {
                return set(layer.cook.encoding, [&] { return read_enumerator<TextureEncoding>(leaf); });
            }
            if (parts[3] == "content")
            {
                return set(layer.cook.content, [&] { return read_enumerator<TextureContent>(leaf); });
            }
            if (parts[3] == "quality")
            {
                return set(layer.cook.quality, [&] { return read_enumerator<BlockCompressionQuality>(leaf); });
            }
        }
    }
    else if (parts.size() == 3 && head == "variants")
    {
        std::size_t index = 0;
        const auto [end, problem] = std::from_chars(parts[1].data(), parts[1].data() + parts[1].size(), index);
        if (problem != std::errc{} || end != parts[1].data() + parts[1].size() || index > 1024)
        {
            return wrong(leaf, "a variant index");
        }
        if (meta.variants.size() <= index)
        {
            meta.variants.resize(index + 1, AssetVariantMeta{.variant = 0});
        }
        AssetVariantMeta& variant = meta.variants[index];
        if (parts[2] == "variant")
        {
            return set(variant.variant, [&] -> std::expected<std::uint32_t, ImportError> {
                const std::expected<std::int64_t, ImportError> number = read_integer(leaf, 1, std::numeric_limits<std::uint32_t>::max());
                return number ? std::expected<std::uint32_t, ImportError>{static_cast<std::uint32_t>(*number)} : std::unexpected(number.error());
            });
        }
        if (parts[2] == "source")
        {
            return set(variant.source, [&] { return read_string(leaf); });
        }
        if (parts[2] == "drop_mip_levels")
        {
            return set(variant.drop_mip_levels, [&] -> std::expected<std::uint32_t, ImportError> {
                const std::expected<std::int64_t, ImportError> levels = read_integer(leaf, 0, 31);
                return levels ? std::expected<std::uint32_t, ImportError>{static_cast<std::uint32_t>(*levels)} : std::unexpected(levels.error());
            });
        }
    }
    return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("'{}': unknown field", leaf.path));
}

} // namespace

auto
parse_meta(std::string_view text) -> std::expected<AssetMeta, ImportError>
{
    // Flattened into leaves, each applied; then what must be there and what must not repeat.
    std::vector<Leaf> leaves;
    std::array<char, 512> error{};
    const int status = gfx_flatten_json(text.data(), text.size(), 16, &leaves,
                                        [](void* context, const char* path, unsigned long long path_length, int kind, const char* value, unsigned long long value_length)
                                        {
                                            static_cast<std::vector<Leaf>*>(context)->push_back(
                                                Leaf{.path = std::string{path, static_cast<std::size_t>(path_length)},
                                                     .kind = kind,
                                                     .value = std::string{value, static_cast<std::size_t>(value_length)}});
                                        },
                                        error.data(), error.size());
    if (status != 0)
    {
        return import_failure(status == 1 ? ImportErrorCode::CORRUPT : ImportErrorCode::INVALID_CONTENT, std::format("not a sidecar: {}", error.data()));
    }
    AssetMeta meta{};
    bool has_format = false;
    bool has_version = false;
    bool has_guid = false;
    for (const Leaf& leaf : leaves)
    {
        if (leaf.path.empty())
        {
            return import_failure(ImportErrorCode::INVALID_CONTENT, "a sidecar is a JSON object");
        }
        std::vector<std::string_view> parts;
        for (const auto part : std::views::split(std::string_view{leaf.path}, '/'))
        {
            parts.emplace_back(part.begin(), part.end());
        }
        const std::expected<void, ImportError> applied = apply(meta, leaf, parts, has_format, has_version, has_guid);
        if (!applied)
        {
            return std::unexpected(applied.error());
        }
    }
    if (!has_format || !has_version || !has_guid)
    {
        return import_failure(ImportErrorCode::INVALID_CONTENT, "a sidecar needs 'format', 'version' and 'guid'");
    }
    std::set<std::uint32_t> numbers;
    for (std::size_t index = 0; index < meta.variants.size(); ++index)
    {
        if (meta.variants[index].variant == 0 || !numbers.insert(meta.variants[index].variant).second)
        {
            return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("'variants/{}': a distinct 'variant' from 1 up is needed", index));
        }
    }
    if (meta.virtual_texture)
    {
        if (meta.virtual_texture->layers.size() + 1 > MAXIMUM_VIRTUAL_TEXTURE_LAYERS)
        {
            return import_failure(ImportErrorCode::INVALID_CONTENT,
                                  std::format("'virtual_texture/layers': at most {} layers beside the source's", MAXIMUM_VIRTUAL_TEXTURE_LAYERS - 1));
        }
        for (std::size_t index = 0; index < meta.virtual_texture->layers.size(); ++index)
        {
            if (meta.virtual_texture->layers[index].source.empty())
            {
                return import_failure(ImportErrorCode::INVALID_CONTENT, std::format("'virtual_texture/layers/{}/source': a source is needed", index));
            }
        }
    }
    std::ranges::sort(meta.shader.definitions, {}, &ShaderDefinition::name);
    return meta;
}

auto
format_meta(const AssetMeta& meta) -> std::string
{
    // Fixed field order; objects written only when one of their fields differs from its default.
    const AssetMeta defaults{};
    std::vector<std::string> sections;
    sections.push_back(std::format("  \"format\": {},\n  \"version\": {},\n  \"guid\": \"{}\"", json_string(ASSET_META_FORMAT), ASSET_META_VERSION, meta.guid));
    if (!meta.importer.empty())
    {
        sections.push_back(std::format("  \"importer\": {}", json_string(meta.importer)));
    }
    const auto object = [&](std::string_view name, const std::vector<std::string>& fields)
    {
        if (!fields.empty())
        {
            std::string joined;
            for (const std::string& field : fields)
            {
                joined += joined.empty() ? field : ", " + field;
            }
            sections.push_back(std::format("  \"{}\": {{{}}}", name, joined));
        }
    };
    std::vector<std::string> texture;
    if (meta.texture.color_space)
    {
        texture.push_back(std::format("\"color_space\": \"{}\"", to_string(*meta.texture.color_space)));
    }
    if (meta.texture.keep_channels != defaults.texture.keep_channels)
    {
        texture.push_back(std::format("\"keep_channels\": {}", meta.texture.keep_channels));
    }
    object("texture", texture);
    std::vector<std::string> cook;
    if (meta.cook.encoding != defaults.cook.encoding)
    {
        cook.push_back(std::format("\"encoding\": \"{}\"", to_string(meta.cook.encoding)));
    }
    if (meta.cook.content != defaults.cook.content)
    {
        cook.push_back(std::format("\"content\": \"{}\"", to_string(meta.cook.content)));
    }
    if (meta.cook.generate_mipmaps != defaults.cook.generate_mipmaps)
    {
        cook.push_back(std::format("\"generate_mipmaps\": {}", meta.cook.generate_mipmaps));
    }
    if (meta.cook.filter != defaults.cook.filter)
    {
        cook.push_back(std::format("\"filter\": \"{}\"", to_string(meta.cook.filter)));
    }
    if (meta.cook.quality != defaults.cook.quality)
    {
        cook.push_back(std::format("\"quality\": \"{}\"", to_string(meta.cook.quality)));
    }
    if (meta.cook.supercompression_level != defaults.cook.supercompression_level)
    {
        cook.push_back(std::format("\"supercompression_level\": {}", meta.cook.supercompression_level));
    }
    object("cook", cook);
    std::vector<std::string> shader;
    if (meta.shader.stage)
    {
        shader.push_back(std::format("\"stage\": \"{}\"", to_string(*meta.shader.stage)));
    }
    if (meta.shader.language != defaults.shader.language)
    {
        shader.push_back(std::format("\"language\": \"{}\"", to_string(meta.shader.language)));
    }
    if (meta.shader.entry_point != defaults.shader.entry_point)
    {
        shader.push_back(std::format("\"entry_point\": {}", json_string(meta.shader.entry_point)));
    }
    if (!meta.shader.definitions.empty())
    {
        std::vector<ShaderDefinition> definitions = meta.shader.definitions;
        std::ranges::sort(definitions, {}, &ShaderDefinition::name);
        std::string list;
        for (const ShaderDefinition& definition : definitions)
        {
            list += std::format("{}{}: {}", list.empty() ? "" : ", ", json_string(definition.name), json_string(definition.value));
        }
        shader.push_back(std::format("\"definitions\": {{{}}}", list));
    }
    if (meta.shader.debug_information != defaults.shader.debug_information)
    {
        shader.push_back(std::format("\"debug_information\": {}", meta.shader.debug_information));
    }
    object("shader", shader);
    std::vector<std::string> blob;
    if (meta.blob.schema != defaults.blob.schema)
    {
        blob.push_back(std::format("\"schema\": {}", json_string(meta.blob.schema)));
    }
    object("blob", blob);
    std::vector<std::string> scene;
    if (meta.scene.scale != defaults.scene.scale)
    {
        scene.push_back(std::format("\"scale\": {}", meta.scene.scale));
    }
    if (meta.scene_collision)
    {
        scene.push_back(std::format("\"collision\": \"{}\"", to_string(*meta.scene_collision)));
    }
    if (meta.scene_geometry)
    {
        const SceneGeometrySettings geometry_defaults{};
        const SceneGeometrySettings& geometry = *meta.scene_geometry;
        std::vector<std::string> fields;
        if (geometry.minimum_triangles != geometry_defaults.minimum_triangles)
        {
            fields.push_back(std::format("\"minimum_triangles\": {}", geometry.minimum_triangles));
        }
        if (geometry.cook.cluster_triangles != geometry_defaults.cook.cluster_triangles)
        {
            fields.push_back(std::format("\"cluster_triangles\": {}", geometry.cook.cluster_triangles));
        }
        if (geometry.cook.position_bits != geometry_defaults.cook.position_bits)
        {
            fields.push_back(std::format("\"position_bits\": {}", geometry.cook.position_bits));
        }
        if (geometry.cook.page_bytes != geometry_defaults.cook.page_bytes)
        {
            fields.push_back(std::format("\"page_bytes\": {}", geometry.cook.page_bytes));
        }
        if (geometry.cook.hierarchy_width != geometry_defaults.cook.hierarchy_width)
        {
            fields.push_back(std::format("\"hierarchy_width\": {}", geometry.cook.hierarchy_width));
        }
        if (geometry.cook.compression != geometry_defaults.cook.compression)
        {
            fields.push_back(std::format("\"compression\": \"{}\"", to_string(geometry.cook.compression)));
        }
        if (geometry.cook.compression_level != geometry_defaults.cook.compression_level)
        {
            fields.push_back(std::format("\"compression_level\": {}", geometry.cook.compression_level));
        }
        if (geometry.cook.codec != geometry_defaults.cook.codec)
        {
            fields.push_back(std::format("\"codec\": \"{}\"", to_string(geometry.cook.codec)));
        }
        if (geometry.cook.normal_weight != geometry_defaults.cook.normal_weight)
        {
            fields.push_back(std::format("\"normal_weight\": {}", geometry.cook.normal_weight));
        }
        if (geometry.cook.uv_weight != geometry_defaults.cook.uv_weight)
        {
            fields.push_back(std::format("\"uv_weight\": {}", geometry.cook.uv_weight));
        }
        std::string joined;
        for (const std::string& field : fields)
        {
            joined += std::format("{}{}", joined.empty() ? "" : ", ", field);
        }
        scene.push_back(std::format("\"geometry\": {{{}}}", joined));
    }
    if (meta.scene_world)
    {
        const SceneWorldSettings world_defaults{};
        std::string fields;
        if (meta.scene_world->cell_size != world_defaults.cell_size)
        {
            fields += std::format("\"cell_size\": {}", meta.scene_world->cell_size);
        }
        if (meta.scene_world->layer != world_defaults.layer)
        {
            fields += std::format("{}\"layer\": {}", fields.empty() ? "" : ", ", json_string(meta.scene_world->layer));
        }
        scene.push_back(std::format("\"world\": {{{}}}", fields));
    }
    object("scene", scene);
    std::vector<std::string> physics;
    if (meta.physics.scale != defaults.physics.scale)
    {
        physics.push_back(std::format("\"scale\": {}", meta.physics.scale));
    }
    object("physics", physics);
    std::vector<std::string> audio;
    if (meta.audio.downmix != defaults.audio.downmix)
    {
        audio.push_back(std::format("\"downmix\": {}", meta.audio.downmix));
    }
    if (meta.audio_cook.encoding != defaults.audio_cook.encoding)
    {
        audio.push_back(std::format("\"encoding\": \"{}\"", to_string(meta.audio_cook.encoding)));
    }
    if (meta.audio_cook.bitrate != defaults.audio_cook.bitrate)
    {
        audio.push_back(std::format("\"bitrate\": {}", meta.audio_cook.bitrate));
    }
    if (meta.audio_cook.complexity != defaults.audio_cook.complexity)
    {
        audio.push_back(std::format("\"complexity\": {}", meta.audio_cook.complexity));
    }
    if (meta.audio_cook.streaming_seconds != defaults.audio_cook.streaming_seconds)
    {
        audio.push_back(std::format("\"streaming_seconds\": {}", meta.audio_cook.streaming_seconds));
    }
    object("audio", audio);
    if (meta.virtual_texture)
    {
        // Written even with nothing but defaults: it is what makes the texture virtual.
        const VirtualTextureMeta& virtual_texture = *meta.virtual_texture;
        const VirtualTextureCookSettings settings_defaults{};
        const TextureCookSettings layer_defaults{};
        std::vector<std::string> fields;
        if (virtual_texture.settings.tile_size != settings_defaults.tile_size)
        {
            fields.push_back(std::format("\"tile_size\": {}", virtual_texture.settings.tile_size));
        }
        if (virtual_texture.settings.address != settings_defaults.address)
        {
            fields.push_back(std::format("\"address\": \"{}\"", to_string(virtual_texture.settings.address)));
        }
        if (virtual_texture.settings.compression != settings_defaults.compression)
        {
            fields.push_back(std::format("\"compression\": \"{}\"", to_string(virtual_texture.settings.compression)));
        }
        if (virtual_texture.settings.compression_level != settings_defaults.compression_level)
        {
            fields.push_back(std::format("\"compression_level\": {}", virtual_texture.settings.compression_level));
        }
        if (!virtual_texture.layers.empty())
        {
            std::string list;
            for (const VirtualTextureLayerMeta& layer : virtual_texture.layers)
            {
                std::string layer_fields = std::format("\"source\": {}", json_string(layer.source));
                if (layer.cook.encoding != layer_defaults.encoding)
                {
                    layer_fields += std::format(", \"encoding\": \"{}\"", to_string(layer.cook.encoding));
                }
                if (layer.cook.content != layer_defaults.content)
                {
                    layer_fields += std::format(", \"content\": \"{}\"", to_string(layer.cook.content));
                }
                if (layer.cook.quality != layer_defaults.quality)
                {
                    layer_fields += std::format(", \"quality\": \"{}\"", to_string(layer.cook.quality));
                }
                list += std::format("{}{{{}}}", list.empty() ? "" : ", ", layer_fields);
            }
            fields.push_back(std::format("\"layers\": [{}]", list));
        }
        std::string joined;
        for (const std::string& field : fields)
        {
            joined += joined.empty() ? field : ", " + field;
        }
        sections.push_back(std::format("  \"virtual_texture\": {{{}}}", joined));
    }
    if (!meta.variants.empty())
    {
        std::string list;
        for (const AssetVariantMeta& variant : meta.variants)
        {
            std::string fields = std::format("\"variant\": {}", variant.variant);
            if (!variant.source.empty())
            {
                fields += std::format(", \"source\": {}", json_string(variant.source));
            }
            if (variant.drop_mip_levels != 0)
            {
                fields += std::format(", \"drop_mip_levels\": {}", variant.drop_mip_levels);
            }
            list += std::format("{}\n    {{{}}}", list.empty() ? "" : ",", fields);
        }
        sections.push_back(std::format("  \"variants\": [{}\n  ]", list));
    }
    std::string text = "{\n";
    for (std::size_t index = 0; index < sections.size(); ++index)
    {
        text += sections[index] + (index + 1 < sections.size() ? ",\n" : "\n");
    }
    return text + "}\n";
}

auto
meta_path(std::string_view source) -> std::string
{
    return std::string{source} + ".meta";
}

auto
generate_asset_guid() -> AssetGuid
{
    // 122 random bits, the version (4) and variant (RFC 4122) bits set.
    static std::mutex mutex;
    static std::mt19937_64 generator{[] {
        std::random_device device;
        std::seed_seq seed{device(), device(), device(), device(), device(), device(), device(), device()};
        return std::mt19937_64{seed};
    }()};
    const std::scoped_lock lock{mutex};
    std::uint64_t high = generator();
    std::uint64_t low = generator();
    high = (high & ~0xF000ULL) | 0x4000ULL;
    low = (low & ~(0xC0ULL << 56U)) | (0x80ULL << 56U);
    return AssetGuid{high, low};
}

auto
derive_asset_guid(AssetGuid parent,
                  std::string_view key) -> AssetGuid
{
    // XXH3-128 of the parent's text and the key; version 8 (RFC 9562: application-defined) and the RFC variant bits set.
    const std::string text = std::format("{}|{}", parent, key);
    const Hash128 hash = xxh3_128(std::as_bytes(std::span{text}));
    const std::uint64_t high = (hash.high & ~0xF000ULL) | 0x8000ULL;
    const std::uint64_t low = (hash.low & ~(0xC0ULL << 56U)) | (0x80ULL << 56U);
    return AssetGuid{high, low};
}

auto
settings_text(const AssetMeta& meta,
              ImportKind kind) -> std::string
{
    // Every setting of the kind, defaults included, in a fixed order.
    std::string text = std::format("importer={};", meta.importer);
    switch (kind)
    {
        case ImportKind::TEXTURE:
            text += std::format("color_space={};keep_channels={};encoding={};content={};generate_mipmaps={};filter={};quality={};supercompression_level={};",
                                meta.texture.color_space ? std::string{to_string(*meta.texture.color_space)} : std::string{"DEFAULT"},
                                meta.texture.keep_channels, to_string(meta.cook.encoding), to_string(meta.cook.content), meta.cook.generate_mipmaps,
                                to_string(meta.cook.filter), to_string(meta.cook.quality), meta.cook.supercompression_level);
            if (meta.virtual_texture)
            {
                const VirtualTextureCookSettings& settings = meta.virtual_texture->settings;
                // The GUID too: the head names its tile data by a GUID derived from it, so the cooked bytes depend on it.
                text += std::format("virtual_texture=tile_size:{},address:{},compression:{},compression_level:{};guid={};", settings.tile_size,
                                    to_string(settings.address), to_string(settings.compression), settings.compression_level, meta.guid);
                for (const VirtualTextureLayerMeta& layer : meta.virtual_texture->layers)
                {
                    text += std::format("layer=source:{},encoding:{},content:{},quality:{};", layer.source, to_string(layer.cook.encoding),
                                        to_string(layer.cook.content), to_string(layer.cook.quality));
                }
            }
            break;
        case ImportKind::SHADER:
        {
            text += std::format("stage={};language={};entry_point={};debug_information={};",
                                meta.shader.stage ? std::string{to_string(*meta.shader.stage)} : std::string{"FROM_EXTENSION"},
                                to_string(meta.shader.language), meta.shader.entry_point, meta.shader.debug_information);
            std::vector<ShaderDefinition> definitions = meta.shader.definitions;
            std::ranges::sort(definitions, {}, &ShaderDefinition::name);
            for (const ShaderDefinition& definition : definitions)
            {
                text += std::format("define {}={};", definition.name, definition.value);
            }
            break;
        }
        case ImportKind::BLOB:
            text += std::format("schema={};", meta.blob.schema);
            break;
        case ImportKind::SCENE:
            text += std::format("scale={};encoding={};generate_mipmaps={};filter={};quality={};supercompression_level={};", meta.scene.scale,
                                to_string(meta.cook.encoding), meta.cook.generate_mipmaps, to_string(meta.cook.filter), to_string(meta.cook.quality),
                                meta.cook.supercompression_level);
            text += std::format("collision={};", meta.scene_collision ? to_string(*meta.scene_collision) : std::string_view{"NONE"});
            if (meta.scene_geometry)
            {
                // The GUID too: each virtualized geometry names its page data by a GUID derived from it; the format's version (a
                // new version is cooked again).
                const SceneGeometrySettings& geometry = *meta.scene_geometry;
                text += std::format("geometry=format:{},minimum_triangles:{},cluster_triangles:{},position_bits:{},page_bytes:{},hierarchy_width:{},compression:{},"
                                    "compression_level:{},codec:{},normal_weight:{},uv_weight:{};guid={};",
                                    GEOMETRY_FORMAT_VERSION, geometry.minimum_triangles, geometry.cook.cluster_triangles, geometry.cook.position_bits, geometry.cook.page_bytes,
                                    geometry.cook.hierarchy_width, to_string(geometry.cook.compression), geometry.cook.compression_level,
                                    to_string(geometry.cook.codec), geometry.cook.normal_weight, geometry.cook.uv_weight, meta.guid);
            }
            if (meta.scene_world)
            {
                // The GUID too: the cells' and their assets' GUIDs derive from it.
                text += std::format("world=cell_size:{},layer:{};guid={};", meta.scene_world->cell_size, json_string(meta.scene_world->layer), meta.guid);
            }
            break;
        case ImportKind::PHYSICS:
            text += std::format("scale={};", meta.physics.scale);
            break;
        case ImportKind::PRECOOKED:
            break;
        case ImportKind::AUDIO:
            text += std::format("downmix={};encoding={};bitrate={};complexity={};streaming_seconds={};", meta.audio.downmix,
                                to_string(meta.audio_cook.encoding), meta.audio_cook.bitrate, meta.audio_cook.complexity,
                                meta.audio_cook.streaming_seconds);
            break;
        default:
            text += std::format("kind={};", to_string(kind));
            break;
    }
    return text;
}

} // namespace gfx::assets
