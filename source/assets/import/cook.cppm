/// @file cook.cppm
/// @brief Cooking: intermediate representations into the runtime's cooked formats — what an AssetPack entry holds and the
///        runtime types decode (BlobAsset, ShaderAsset, TextureAsset as KTX2).
///
/// Textures (DirectXTex): BC blocks decoded when they must change, the full mip chain made when the texture has one level
/// (sRGB formats filtered in linear light; normal maps renormalized), then BC-encoded in bands of
/// TEXTURE_ENCODE_BAND_BLOCK_ROWS block rows on the application's JobScheduler — each band on its own, so the bytes do not
/// depend on the number of threads —, and written as KTX2 supercompressed with zstd.
export module gfx.assets.import:cook;

import std;
import gfx.core.jobs;
import gfx.assets;
import :context;
import :imported;
import :registry;

export namespace gfx::assets
{

/// @brief The cooked bytes of @p blob (a BlobAsset).
[[nodiscard]] auto cook_blob(const ImportedBlob& blob) -> std::vector<std::byte>;

/// @brief The cooked bytes of @p shader (a ShaderAsset).
[[nodiscard]] auto cook_shader(const ImportedShader& shader) -> std::vector<std::byte>;

/// @brief The format @p format becomes with @p settings (itself when nothing changes it).
[[nodiscard]] auto cooked_texture_format(TextureFormat format,
                                         const TextureCookSettings& settings) noexcept -> TextureFormat;

/// @brief @p texture processed with @p settings (see the file's description): INVALID_CONTENT when its shape and texels
///        disagree, UNSUPPORTED for ASTC sources that must change, INTERNAL when DirectXTex fails. @p scheduler (may be null:
///        the caller's thread) runs the encoding.
[[nodiscard]] auto process_texture(const ImportedTexture& texture,
                                   const TextureCookSettings& settings,
                                   JobScheduler* scheduler = nullptr) -> std::expected<TextureAsset, ImportError>;

/// @brief The cooked bytes (KTX2) of @p texture processed with @p settings.
[[nodiscard]] auto cook_texture(const ImportedTexture& texture,
                                const TextureCookSettings& settings,
                                JobScheduler* scheduler = nullptr) -> std::expected<std::vector<std::byte>, ImportError>;

/// @brief One asset a scene cooks into.
struct CookedSceneAsset
{
    std::string key{};                        ///< What it is within the scene: "mesh/<index>", "geometry/<index>",
                                              ///< "geometry/<index>/pages", "collision/<index>", "material/<index>", "material/default",
                                              ///< "texture/<image>/<COLOR|NORMAL|DATA>" (its GUID derives from it).
    std::string name{};                       ///< The source's name for it (may be empty).
    AssetTypeId type{};                       ///< MeshAsset, GeometryAsset, its page data, PhysicsAsset, MaterialAsset or TextureAsset.
    std::vector<std::byte> bytes{};           ///< Its cooked bytes.
    std::vector<std::uint32_t> dependencies{}; ///< The scene's assets it needs (hard), in its slot order.
    std::uint64_t pack_order = 0;             ///< Where a pack stores it: by this, then by GUID (0 for every part of a scene cooked
                                              ///< without a world; see cook_scene_world()).

    [[nodiscard]] auto operator==(const CookedSceneAsset&) const -> bool = default;
};

/// @brief What a scene cooks into: its meshes (each naming its materials), materials (each naming its textures) and
///        textures (each image cooked once per use: color, normal map or data).
struct CookedScene
{
    std::vector<CookedSceneAsset> assets{}; ///< Textures first, then materials, then meshes; with a world, its cells' manifests and
                                            ///< the world last.

    [[nodiscard]] auto operator==(const CookedScene&) const -> bool = default;
};

/// @brief @p scene cooked with @p settings: images through @p registry's texture importers and the texture cooker (base color
///        and emissive as sRGB color, normal maps as NORMAL_MAP, metallic-roughness and occlusion as linear DATA); each mesh's
///        primitives as submeshes of one MeshAsset (attributes the union of theirs, missing ones defaulted; vertices
///        deduplicated, quantized, optimized; 16-bit indices when they fit) — or, with SceneCookSettings::geometry, meshes of at
///        least its minimum_triangles as virtualized geometry (cook_geometry(): a geometry mesh per primitive, its page data
///        "geometry/<index>/pages" named by derive_asset_guid(settings.guid, that key)); materials as MaterialAssets (primitives
///        without one share "material/default"); with SceneCookSettings::world, the world too (cook_scene_world()).
///        Deterministic.
[[nodiscard]] auto cook_scene(const ImportedScene& scene,
                              const SceneCookSettings& settings,
                              const ImporterRegistry& registry,
                              const ImportContext& context,
                              JobScheduler* scheduler = nullptr) -> std::expected<CookedScene, ImportError>;

/// @brief Adds to @p cooked (what cook_scene() made of @p scene) the world @p settings.world describes, when it is set: every
///        node carrying a mesh is an instance in the cell holding its bounds' center (bounds: the mesh's box placed by the node's
///        world pose — composed parent by parent; a parent's non-uniform scale under a rotated child is kept per axis, as a
///        lossy scale), drawing "mesh/<index>" or "geometry/<index>" and colliding with "collision/<index>" when cooked; a
///        WorldCellAsset per cell ("cell/<layer>/<x>/<z>": its assets, SHARED when several cells list them, its instances
///        relative to its corner, their bounds) and the WorldAsset (WORLD_KEY) listing the cells along a Hilbert curve over their
///        range. Sets every part's pack order: the world first, then cell after cell along the curve — its manifest, then
///        what only it needs (its assets, their dependencies, a virtualized geometry's page data) —, then what several cells
///        need, then what none does. INVALID_CONTENT for a node hierarchy with a cycle or missing parent, poses that are not
///        finite, instances beyond the cells a world stores, a nil settings.guid or settings out of range; LIMIT_EXCEEDED past
///        the world's limits. Deterministic.
[[nodiscard]] auto cook_scene_world(const ImportedScene& scene,
                                    const SceneCookSettings& settings,
                                    CookedScene& cooked) -> std::expected<void, ImportError>;

/// @brief @p samples (interleaved, @p channels) resampled from @p from_rate to @p to_rate frames a second by a windowed-sinc
///        filter (AUDIO_RESAMPLER_HALF_TAPS taps on each side, Kaiser window, cut off below the lower Nyquist frequency): the
///        length scaled and rounded to the nearest frame. Deterministic on any number of threads.
[[nodiscard]] auto resample_audio(std::span<const float> samples,
                                  std::uint32_t channels,
                                  std::uint32_t from_rate,
                                  std::uint32_t to_rate,
                                  JobScheduler* scheduler = nullptr) -> std::vector<float>;

/// @brief @p sound cooked with @p settings: PCM16 at its own rate (rounded, clamped), Opus at 48 kHz (resampled when needed;
///        loop points scaled; packets of 20 ms in an Ogg stream whose last granule position trims the padding), or its Opus or
///        Vorbis stream kept (KEEP; INVALID_CONTENT when it has none); AUTOMATIC chooses by length (see AudioEncoding).
///        Deterministic.
[[nodiscard]] auto cook_audio(const ImportedAudio& sound,
                              const AudioCookSettings& settings,
                              JobScheduler* scheduler = nullptr) -> std::expected<AudioAsset, ImportError>;

/// @brief @p texture with its BC blocks decoded (BC1, BC2, BC3, BC7: R8G8B8A8, sRGB as they were; BC4: R8 (SNORM: R32);
///        BC5: R8G8 (SNORM: R32G32); BC6H: R32G32B32A32_SFLOAT); uncompressed textures as they are.
[[nodiscard]] auto decode_texture_blocks(const ImportedTexture& texture) -> std::expected<ImportedTexture, ImportError>;

} // namespace gfx::assets
