/// @file meta.cppm
/// @brief `.meta` sidecars: beside each source file `<source>.meta` (JSON) holds what identifies and cooks it — its GUID
///        (kept when the source moves: the sidecar moves with it), an importer pin, the settings of its kind, its variants.
///
/// @code{.json}
/// {
///   "format": "gfx.asset.meta",
///   "version": 1,
///   "guid": "0f8e2a4c-5b6d-4e7f-8091-a2b3c4d5e6f7",
///   "importer": "texture.directxtex",
///   "texture": {"color_space": "LINEAR", "keep_channels": true},
///   "cook": {"encoding": "BC5", "content": "NORMAL_MAP", "filter": "CUBIC", "quality": "FAST", "supercompression_level": 19},
///   "shader": {"stage": "FRAGMENT", "language": "HLSL", "entry_point": "main", "definitions": {"QUALITY": "2"}, "debug_information": false},
///   "blob": {"schema": "level"},
///   "scene": {"scale": 0.01, "geometry": {"minimum_triangles": 20000, "position_bits": 16}},
///   "virtual_texture": {"tile_size": 128, "address": "WRAP", "compression": "ZSTD", "compression_level": 9,
///                       "layers": [{"source": "rock_normal.png", "encoding": "BC5", "content": "NORMAL_MAP", "quality": "FAST"}]},
///   "variants": [{"variant": 1, "drop_mip_levels": 1}, {"variant": 2, "source": "albedo_fr.png"}]
/// }
/// @endcode
///
/// Every field but `format`, `version` and `guid` may be left out (its default); unknown fields are errors, named by their
/// path. Enumerations are written by their enumerators' names. format_meta() writes only what differs from the defaults.
///
/// `virtual_texture` (even empty: `{}`) cooks a texture source as a virtual texture (docs/asset-formats.md "Virtual
/// textures"): its first layer is the source cooked with `cook`, the others (`layers`, each needing its `source`) with their
/// own encoding, content and quality; they are imported linear unless their content is COLOR.
///
/// `scene`'s `geometry` (even empty: `{}`) cooks the scene's meshes of at least `minimum_triangles` triangles as virtualized
/// geometry (docs/asset-formats.md "Virtualized geometry") instead of MeshAssets: `cluster_triangles`, `position_bits`,
/// `page_bytes`, `hierarchy_width`, `compression`, `compression_level`, `codec` (`MESHOPTIMIZER` or `DGF`), `normal_weight`,
/// `uv_weight` (GeometryCookSettings).
export module gfx.assets.import:meta;

import std;
import gfx.assets;
import :context;
import :imported;

export namespace gfx::assets
{

/// @brief A variant of an asset beside its base (variant 0): another source, or fewer texture levels (a lower quality tier).
struct AssetVariantMeta
{
    std::uint32_t variant = 1;         ///< Its number (1 and up).
    std::string source{};              ///< Its own source, relative to the asset's directory (empty: the asset's).
    std::uint32_t drop_mip_levels = 0; ///< Texture levels dropped from the top after cooking.

    [[nodiscard]] auto operator==(const AssetVariantMeta&) const -> bool = default;
};

/// @brief A virtual texture's layer beside its first (the asset's own source, cooked with the sidecar's `cook`).
struct VirtualTextureLayerMeta
{
    std::string source{};       ///< Its source, relative to the asset's directory.
    TextureCookSettings cook{}; ///< Its encoding, content and BC7 quality.

    [[nodiscard]] auto operator==(const VirtualTextureLayerMeta&) const -> bool = default;
};

/// @brief A texture source cooked as a virtual texture (the sidecar's "virtual_texture").
struct VirtualTextureMeta
{
    VirtualTextureCookSettings settings{};         ///< Its tiles, borders and compression.
    std::vector<VirtualTextureLayerMeta> layers{}; ///< Its layers after the first (at most MAXIMUM_VIRTUAL_TEXTURE_LAYERS - 1).

    [[nodiscard]] auto operator==(const VirtualTextureMeta&) const -> bool = default;
};

/// @brief What a sidecar says (see the file's description).
struct AssetMeta
{
    AssetGuid guid{};                          ///< The asset's GUID (not nil).
    std::string importer{};                    ///< The importer pinned (empty: chosen by probing).
    TextureImportSettings texture{};           ///< How a texture is imported.
    TextureCookSettings cook{};                ///< How a texture is cooked.
    ShaderImportSettings shader{};             ///< How a shader is imported.
    BlobImportSettings blob{};                 ///< How a blob is imported.
    SceneImportSettings scene{};               ///< How a scene is imported (its textures cook with `cook`).
    AudioImportSettings audio{};               ///< How a sound is imported.
    AudioCookSettings audio_cook{};            ///< How a sound is cooked (the sidecar's "audio" object holds both).
    PhysicsImportSettings physics{};           ///< How physics data is imported.
    std::optional<PhysicsShapeKind> scene_collision{}; ///< A scene's collision shapes ("scene": {"collision": ...}).
    std::optional<SceneGeometrySettings> scene_geometry{}; ///< A scene's large meshes as virtualized geometry ("scene": {"geometry": {...}}).
    std::optional<SceneWorldSettings> scene_world{};       ///< A scene cooked as a world streamed in cells ("scene": {"world": {...}}).
    std::optional<VirtualTextureMeta> virtual_texture{}; ///< A texture cooked as a virtual texture.
    std::vector<AssetVariantMeta> variants{};  ///< Its variants beside the base (distinct numbers, 1 and up).

    [[nodiscard]] auto operator==(const AssetMeta&) const -> bool = default;
};

/// @brief Reads a sidecar's text: INVALID_CONTENT naming the field that is wrong (unknown, of the wrong kind, out of range,
///        missing), CORRUPT when it is not JSON.
[[nodiscard]] auto parse_meta(std::string_view text) -> std::expected<AssetMeta, ImportError>;

/// @brief The text of @p meta's sidecar (the fields that differ from the defaults; the same text for the same meta).
[[nodiscard]] auto format_meta(const AssetMeta& meta) -> std::string;

/// @brief The sidecar of the source @p source: `<source>.meta`.
[[nodiscard]] auto meta_path(std::string_view source) -> std::string;

/// @brief A new random GUID (RFC 4122 version 4).
[[nodiscard]] auto generate_asset_guid() -> AssetGuid;

/// @brief The GUID of the part @p key ("mesh/0", "material/2", ...) of the asset @p parent: XXH3-128 of both, as an RFC 9562
///        version 8 GUID — the same parent and key always give the same GUID (scenes' meshes, materials and textures).
[[nodiscard]] auto derive_asset_guid(AssetGuid parent,
                                     std::string_view key) -> AssetGuid;

/// @brief The settings an import and cook of @p kind uses, as canonical text (part of the derived-data cache key): the pin
///        and the settings of that kind, defaults included.
[[nodiscard]] auto settings_text(const AssetMeta& meta,
                                 ImportKind kind) -> std::string;

} // namespace gfx::assets
