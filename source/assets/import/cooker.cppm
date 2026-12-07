/// @file cooker.cppm
/// @brief The asset cooker: a source and its `.meta` sidecar in, its cooked variants out — each found in the derived-data
///        cache when nothing it depends on changed, else imported through the registry, cooked (textures processed with
///        the sidecar's settings, a variant's top mip levels dropped) and stored there; then packs written from them.
///
/// A scene cooks into several assets: its meshes, materials and textures, with GUIDs derived from the sidecar's
/// (derive_asset_guid() of their keys) and their dependencies (a mesh needs its materials, a material its textures), and a
/// BlobAsset under the sidecar's GUID (schema "gfx.scene.contents"): canonical JSON listing each part's key, name, type and GUID.
///
/// A scene whose sidecar has "scene": {"world": {...}} also cooks into a world (cook_scene_world()): a WorldAsset and a
/// WorldCellAsset per cell, every part with a pack order so write_asset_pack() stores each cell's assets together after its
/// manifest, cells along a Hilbert curve; inspect_world_pack() reports how many reads each cell then takes.
///
/// A texture whose sidecar has "virtual_texture" cooks into two: its head (a VirtualTextureAsset, under the sidecar's GUID) and
/// its tile data (type VIRTUAL_TEXTURE_TILES_TYPE_NAME, under derive_asset_guid(GUID, VIRTUAL_TEXTURE_TILES_KEY), which the
/// head names; no dependency: the tile data is read by ranges, never loaded whole). Packs store tile data as it is.
///
/// The bytes depend only on the inputs: the same sources and sidecars cook the same pack on any number of threads.
export module gfx.assets.import:cooker;

import std;
import gfx.core.jobs;
import gfx.assets;
import :context;
import :imported;
import :registry;
import :meta;
import :cache;

export namespace gfx::assets
{

/// @brief How a cooker works.
struct CookerDescription
{
    const ImporterRegistry* registry = nullptr;       ///< The importers (nullptr: the built-in ones).
    DerivedDataCache* cache = nullptr;                ///< The derived-data cache (nullptr: none).
    JobScheduler* scheduler = nullptr;                ///< Runs texture encoding (nullptr: the caller's thread).
    std::string root{};                               ///< Root of the files sources may reference, and of the packs' paths
                                                      ///< (empty: each source's directory).
    std::vector<std::string> search_directories{};    ///< Directories searched for references (shader includes).
    ImportLimits limits{};                            ///< What an import may read and make.
    bool create_missing_meta = false;                 ///< Write a sidecar with a new GUID beside a source that has none.
};

/// @brief One cooked asset (a variant of a source).
struct CookedAsset
{
    AssetGuid guid{};                ///< Its GUID (from the sidecar).
    std::uint32_t variant = 0;       ///< Its variant (0: the base).
    AssetTypeId type{};              ///< Its runtime type.
    std::uint16_t version = 0;       ///< Its cooked format version.
    std::string path{};              ///< Its source, relative to the root ('/' separators).
    std::vector<std::byte> bytes{};  ///< Its cooked bytes.
    std::vector<std::string> files{};///< Every file it depends on: its source, the sidecar, the files read while importing.
    std::vector<AssetDependency> dependencies{}; ///< The assets it needs (a scene's mesh its materials, a material its textures).
    std::uint64_t pack_order = 0;    ///< Where write_asset_pack() stores it: by this, then by GUID (a world's parts: see cook_scene_world()).
    bool cached = false;             ///< Found in the derived-data cache.
};

/// @brief What a cooker did.
struct CookerStatistics
{
    std::uint64_t cooked = 0;           ///< Variants imported and cooked.
    std::uint64_t cached = 0;           ///< Variants found in the cache.
    std::uint64_t sidecars_created = 0; ///< Sidecars written for sources that had none.
};

/// @brief The cooker (see the file's description). One thread at a time.
class AssetCooker
{
public:
    explicit AssetCooker(CookerDescription description);

    /// @brief The variants of @p source (its base and those its sidecar lists): INVALID_CONTENT without a sidecar (unless
    ///        create_missing_meta), the importers' and the texture cooker's errors otherwise.
    [[nodiscard]] auto cook(std::string_view source) -> std::expected<std::vector<CookedAsset>, ImportError>;

    /// @brief What the imports remarked.
    [[nodiscard]] auto diagnostics() noexcept -> Diagnostics&
    {
        return m_diagnostics;
    }

    /// @brief What it did.
    [[nodiscard]] auto statistics() const noexcept -> CookerStatistics
    {
        return m_statistics;
    }

private:
    CookerDescription m_description{};
    ImporterRegistry m_builtins{};
    Diagnostics m_diagnostics{};
    CookerStatistics m_statistics{};
};

/// @brief Writes @p assets as a pack at @p path, their data in pack order, then GUID and variant (the same bytes for the same
///        assets); INVALID_CONTENT for two assets of one GUID and variant, INPUT_OUTPUT when the file cannot be written.
[[nodiscard]] auto write_asset_pack(std::span<const CookedAsset> assets,
                                    std::string_view path) -> std::expected<void, ImportError>;

/// @brief How one cell of a world is laid out in a pack.
struct WorldCellLayout
{
    WorldCellCoordinates coordinates{}; ///< The cell.
    std::uint32_t layer = 0;            ///< Its data layer.
    std::uint32_t entries = 0;          ///< Entries it needs: its manifest, its assets, their dependencies (transitively).
    std::uint32_t shared_entries = 0;   ///< Of those, the ones other cells need too.
    std::uint64_t bytes = 0;            ///< Their stored bytes.
    std::uint32_t runs = 0;             ///< Contiguous runs they make in the pack (1: one read).
    std::uint32_t own_runs = 0;         ///< Runs of the entries only it needs (1 when the cooker ordered the pack).
};

/// @brief How a world is laid out in a pack (see inspect_world_pack()).
struct WorldPackLayout
{
    std::vector<WorldCellLayout> cells{}; ///< Its cells, in the world's order.
    std::uint64_t seeks = 0;              ///< Every cell's runs beyond its first, summed.
    std::uint64_t own_seeks = 0;          ///< Every cell's own runs beyond its first, summed.
};

/// @brief The layout of the world in @p pack (its one WorldAsset): for each cell, the entries it needs and the contiguous runs
///        they make — entries closer than @p merge_gap bytes count as one run (an entry starts at the pack's entry alignment;
///        the default joins entries an aligned writer placed back to back); a virtualized geometry's page data counts as a
///        dependency of its head (which names it). INVALID_CONTENT when the pack
///        holds no world or several, a cell's manifest is missing, or an entry cannot be read.
[[nodiscard]] auto inspect_world_pack(std::span<const std::byte> pack,
                                      std::uint64_t merge_gap = DEFAULT_PACK_ENTRY_ALIGNMENT) -> std::expected<WorldPackLayout, ImportError>;

} // namespace gfx::assets
