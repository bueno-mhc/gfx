/// @file provider.cppm
/// @brief Streaming of virtual textures (docs/asset-manager-design.md §7, docs/asset-formats.md "Virtual-texture page
///        tables"): VirtualTextureProvider keeps the tiles the application's shaders ask for resident in pools of tiles on the
///        GPU, and a page table telling the shaders where each tile is — or, while a tile is missing, its finest resident
///        ancestor, so sampling never waits: every entry of a READY texture maps a tile down to the texture's tail, which stays
///        resident.
///
/// **Frame.** The application's shaders append VirtualTextureFeedback entries (texture, level, tile) for what they sampled;
/// the application reads them back (at least a frame late) and gives them to submit_feedback(); update() once a frame turns
/// them into demand (coarser levels and older requests first, capped per frame), reads tiles from the tile data on the job
/// scheduler (positional reads of the pack, each tile's layers decompressed and checked), uploads finished tiles into pool
/// slots through the GpuSink, evicts the least recently used tiles nothing finer depends on, and writes the page-table
/// entries that changed into the copy of the page table the coming frame reads (current_page_table()).
///
/// **Copies.** The page table is a storage buffer of 32-bit words (a header, pool records, texture records and the entries),
/// one copy per frame in flight: update() writes the copy (update count modulo copies()), which the frame that many frames
/// ago finished reading. Eviction remaps and texture records are written into every copy at its turn; a freed pool slot is
/// reused, and a texture becomes READY, only once every copy holds the change. Other entries are written within
/// page_table_bytes_per_frame. Call update() once a frame, after waiting for the frame copies() frames ago (FrameTimeline),
/// and make the frame's rendering wait for the sink's submissions, this update's included (GraphicsGpuSink::submissions_wait()).
///
/// **Residency.** Tiles are resident only while their parent is (coarse to fine), the tail of each texture always: a missing
/// tile falls back to its finest resident ancestor, `virtual_tile_ancestor()` of its coordinates, as the shaders compute it.
/// As a ResidencyProvider it gives back resident tiles (GPU tier) and raises the mip bias under pressure, and grows back when
/// the pressure is gone.
///
/// @code
/// VirtualTextureProvider provider{{.filesystem = &filesystem, .sink = &sink, .scheduler = &jobs,
///                                  .pools = {{.tile_size = 128, .formats = {TextureFormat::BC7_SRGB_BLOCK, TextureFormat::BC5_UNORM_BLOCK}}}}};
/// const VirtualTextureHandle terrain = *provider.add_texture(manager.get(head).view);   // keep `head` referenced
/// // each frame, after waiting for the frame copies() frames ago:
/// provider.submit_feedback(feedback_read_back);
/// provider.update(frame);
/// bind(provider.current_page_table(), provider.pool_texture(0, 0), provider.pool_texture(0, 1));
/// @endcode
export module gfx.assets.virtual_texture;

import std;
import gfx.core.handles;
import gfx.core.jobs;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.core;
import gfx.assets.storage;
import gfx.assets.types;

export namespace gfx::assets
{

// ================================================================================================= Feedback and entries

/// @brief What a shader appends for a tile it wanted: two words, as the GLSL include writes them.
struct VirtualTextureFeedback
{
    std::uint32_t texture_level = 0; ///< The texture's index (bits 0–15) and the level wanted (bits 16–23).
    std::uint32_t tile = 0;          ///< The tile's column (bits 0–15) and row (bits 16–31) at that level.

    [[nodiscard]] constexpr auto operator==(const VirtualTextureFeedback&) const noexcept -> bool = default;
};

/// @brief A tile of a virtual texture, by the texture's index.
struct VirtualTileName
{
    std::uint32_t texture = 0; ///< The texture's index (VirtualTextureProvider::texture_index()).
    std::uint32_t level = 0;   ///< The level.
    std::uint32_t x = 0;       ///< The column at that level.
    std::uint32_t y = 0;       ///< The row at that level.

    [[nodiscard]] constexpr auto operator==(const VirtualTileName&) const noexcept -> bool = default;
};

/// @brief The feedback entry naming @p tile.
[[nodiscard]] constexpr auto
make_virtual_texture_feedback(const VirtualTileName& tile) noexcept -> VirtualTextureFeedback
{
    return VirtualTextureFeedback{.texture_level = (tile.texture & 0xFFFFU) | ((tile.level & 0xFFU) << 16U), .tile = (tile.x & 0xFFFFU) | ((tile.y & 0xFFFFU) << 16U)};
}

/// @brief The tile @p feedback names.
[[nodiscard]] constexpr auto
virtual_texture_feedback_tile(VirtualTextureFeedback feedback) noexcept -> VirtualTileName
{
    return VirtualTileName{.texture = feedback.texture_level & 0xFFFFU,
                           .level = (feedback.texture_level >> 16U) & 0xFFU,
                           .x = feedback.tile & 0xFFFFU,
                           .y = feedback.tile >> 16U};
}

/// @brief A page-table entry mapping pool slot @p slot holding a tile of level @p level.
[[nodiscard]] constexpr auto
make_virtual_page(std::uint32_t slot,
                  std::uint32_t level) noexcept -> std::uint32_t
{
    return VIRTUAL_PAGE_VALID | ((level & 0x1FU) << VIRTUAL_PAGE_LEVEL_SHIFT) | (slot & VIRTUAL_PAGE_SLOT_MASK);
}

/// @brief Whether page-table entry @p page maps a tile.
[[nodiscard]] constexpr auto
virtual_page_valid(std::uint32_t page) noexcept -> bool
{
    return (page & VIRTUAL_PAGE_VALID) != 0;
}

/// @brief The pool slot page-table entry @p page maps.
[[nodiscard]] constexpr auto
virtual_page_slot(std::uint32_t page) noexcept -> std::uint32_t
{
    return page & VIRTUAL_PAGE_SLOT_MASK;
}

/// @brief The level of the tile page-table entry @p page maps (the entry's own level, or an ancestor's).
[[nodiscard]] constexpr auto
virtual_page_level(std::uint32_t page) noexcept -> std::uint32_t
{
    return (page >> VIRTUAL_PAGE_LEVEL_SHIFT) & 0x1FU;
}

/// @brief Tiles across (or down) level @p level of a virtual texture @p size texels across (or down) in tiles of
///        @p tile_size: as virtual_texture_levels() makes them.
[[nodiscard]] constexpr auto
virtual_level_tiles(std::uint32_t size,
                    std::uint32_t tile_size,
                    std::uint32_t level) noexcept -> std::uint32_t
{
    const std::uint32_t texels = level >= 32 ? 1U : std::max(1U, size >> level);
    return (texels + tile_size - 1) / tile_size;
}

/// @brief The column (or row) at level @p to of the tile holding what tile @p coordinate of level @p from shows:
///        @p coordinate >> (to − from), clamped to the tiles of level @p to (levels are halved rounded down, so the last
///        tiles of a level may lie past the next level's). The page table's fallbacks and the shaders use this formula; the
///        texels it maps are within a texel of the tile's core, which its border covers.
[[nodiscard]] constexpr auto
virtual_tile_ancestor(std::uint32_t coordinate,
                      std::uint32_t from,
                      std::uint32_t to,
                      std::uint32_t size,
                      std::uint32_t tile_size) noexcept -> std::uint32_t
{
    const std::uint32_t shift = to - from;
    return std::min(shift >= 32 ? 0U : coordinate >> shift, virtual_level_tiles(size, tile_size, to) - 1);
}

// ================================================================================================= Descriptions

/// @brief A pool of tiles: one GPU texture array per layer, holding tiles of one size and set of layer formats in slots.
struct VirtualTexturePoolDescription
{
    std::uint32_t tile_size = VIRTUAL_TEXTURE_TILE_SIZE; ///< Core texels of its tiles (the border adds VIRTUAL_TEXTURE_BORDER a side).
    std::vector<TextureFormat> formats{};                ///< Each layer's format (1 to MAXIMUM_VIRTUAL_TEXTURE_LAYERS): textures match them.
    std::uint32_t slots_across = 16;                     ///< Slots across each array layer of its textures.
    std::uint32_t slots_down = 16;                       ///< Slots down each array layer.
    std::uint32_t array_layers = 4;                      ///< Array layers of its textures (slots = across × down × layers).
};

/// @brief How a VirtualTextureProvider works.
struct VirtualTextureProviderDescription
{
    VirtualFilesystem* filesystem = nullptr;              ///< Where the tile data is (packs mounted; outlives the provider).
    GpuSink* sink = nullptr;                              ///< Where the pools and page tables are (outlives the provider).
    JobScheduler* scheduler = nullptr;                    ///< Runs tile reads (nullptr: in update(), on the caller).
    std::vector<VirtualTexturePoolDescription> pools{};   ///< Its pools (1 to MAXIMUM_VIRTUAL_TEXTURE_POOLS).
    std::uint32_t maximum_textures = 64;                  ///< Textures added at once (at most MAXIMUM_VIRTUAL_TEXTURES).
    std::uint32_t page_table_entries = 1U << 20U;         ///< Entries of every texture together (one per tile per level).
    std::uint32_t frames_in_flight = 0;                   ///< Copies of the page table (0: the sink's frames in flight).
    std::uint32_t loads_in_flight = 32;                   ///< Tiles being read at once.
    std::uint32_t loads_per_frame = 16;                   ///< Tiles requested per update at most (tails apart).
    std::uint64_t upload_bytes_per_frame = 0;             ///< Tile bytes uploaded per update at most (0: what the sink's staging takes).
    std::uint64_t page_table_bytes_per_frame = 256 * 1024; ///< Page-table bytes written per update for new tiles (remaps always).
    std::uint32_t feedback_capacity = 1U << 16U;          ///< Distinct tiles of feedback taken per update (more are dropped).
    std::uint32_t request_capacity = 1U << 14U;           ///< Tiles waiting to be loaded tracked at once (more are dropped).
    float demand_decay = 0.9F;                            ///< Share of a request's demand kept per update without feedback.
    bool prefetch = true;                                 ///< Whether idle loads fetch the neighbors and children of tiles just made resident.
    std::string name{};                                   ///< For reports and debuggers.
};

/// @brief A texture added to a provider.
struct VirtualTextureInformation
{
    std::uint32_t index = 0;                                ///< Its index (feedback entries, page-table records).
    std::uint32_t pool = 0;                                 ///< The pool its tiles go to.
    VirtualTextureState state = VirtualTextureState::LOADING; ///< Whether it can be sampled.
    std::uint32_t levels = 0;                               ///< Its levels.
    std::uint32_t tiles = 0;                                ///< Its tiles (and page-table entries).
    std::uint32_t resident_tiles = 0;                       ///< Its tiles in the pool.
    std::uint32_t first_entry = 0;                          ///< Word of the page table holding its level 0's entry (0, 0).
};

/// @brief What a provider did in its last update, did in all, and holds.
struct VirtualTextureStatistics
{
    // The last update.
    std::uint32_t feedback_entries = 0;   ///< Feedback entries submitted for it.
    std::uint32_t feedback_dropped = 0;   ///< Of them, dropped (beyond feedback_capacity, or naming no tile).
    std::uint32_t unique_tiles = 0;       ///< Distinct tiles the feedback named.
    std::uint32_t hits = 0;               ///< Of them, resident.
    std::uint32_t misses = 0;             ///< Of them, not resident (sampled from an ancestor).
    std::uint32_t loads_started = 0;      ///< Tile reads started for demand and tails.
    std::uint32_t prefetches_started = 0; ///< Tile reads started by prefetching.
    std::uint32_t tiles_loaded = 0;       ///< Reads finished.
    std::uint32_t tiles_uploaded = 0;     ///< Tiles made resident.
    std::uint32_t tiles_evicted = 0;      ///< Tiles evicted.
    std::uint32_t load_failures = 0;      ///< Reads that failed (IO, damage).
    std::uint32_t uploads_waiting = 0;    ///< Read tiles waiting (for their parent, the budget, staging or a slot).
    std::uint64_t upload_bytes = 0;       ///< Tile bytes uploaded.
    std::uint64_t page_table_bytes = 0;   ///< Page-table bytes written.
    bool pool_exhausted = false;          ///< A pool had no slot to give (every tile in use).

    // Every update.
    std::uint64_t updates = 0;            ///< Updates.
    std::uint64_t total_hits = 0;         ///< Distinct tiles found resident, summed over updates.
    std::uint64_t total_misses = 0;       ///< Distinct tiles found missing, summed over updates.
    std::uint64_t total_uploaded = 0;     ///< Tiles made resident.
    std::uint64_t total_evicted = 0;      ///< Tiles evicted.
    std::uint64_t total_failures = 0;     ///< Reads that failed.
    std::uint64_t requests_dropped = 0;   ///< Requests not tracked (request_capacity reached).
    std::array<std::uint64_t, MAXIMUM_VIRTUAL_TEXTURE_LEVELS> fallback_levels{};     ///< Distinct tiles fed back, by levels coarser than wanted they were sampled at (0: hits).
    std::array<std::uint64_t, VIRTUAL_TEXTURE_RESOLVE_BUCKETS> frames_to_resolve{};  ///< Demanded tiles made resident, by updates from first request (last bucket: that many or more).

    // Now.
    std::uint32_t resident_tiles = 0;     ///< Tiles resident in every pool (tails included).
    std::uint32_t capacity_tiles = 0;     ///< Slots usable now in every pool (shrinking lowers it).
    std::uint64_t resident_bytes = 0;     ///< GPU bytes of the resident tiles.
    std::uint32_t loads_in_flight = 0;    ///< Reads running or waiting for upload.
    std::uint32_t requests = 0;           ///< Tiles waiting to be loaded.
    std::uint32_t mip_bias = 0;           ///< The mip bias the shaders apply.

    /// @brief Hits among the distinct tiles fed back, over every update (1 before any feedback).
    [[nodiscard]] auto hit_rate() const noexcept -> double
    {
        const std::uint64_t total = total_hits + total_misses;
        return total == 0 ? 1.0 : static_cast<double>(total_hits) / static_cast<double>(total);
    }

    /// @brief Updates within which @p fraction of the demanded tiles were made resident (0 before any).
    [[nodiscard]] auto resolve_percentile(double fraction) const noexcept -> std::uint32_t
    {
        std::uint64_t total = 0;
        for (const std::uint64_t count : frames_to_resolve)
        {
            total += count;
        }
        if (total == 0)
        {
            return 0;
        }
        const auto rank = static_cast<std::uint64_t>(std::ceil(std::clamp(fraction, 0.0, 1.0) * static_cast<double>(total)));
        std::uint64_t seen = 0;
        for (std::uint32_t bucket = 0; bucket < frames_to_resolve.size(); ++bucket)
        {
            seen += frames_to_resolve[bucket];
            if (seen >= std::max<std::uint64_t>(rank, 1))
            {
                return bucket;
            }
        }
        return VIRTUAL_TEXTURE_RESOLVE_BUCKETS - 1;
    }
};

// ================================================================================================= Provider

/// @brief Streams virtual textures (see the file's description). One owning thread calls everything but the jobs it starts.
class VirtualTextureProvider final : public ResidencyProvider, private HandleIssuer
{
public:
    /// @brief Makes the pools' textures and the page table's copies through the sink and writes their header and records.
    /// @throws AssetManagerError (VIRTUAL_TEXTURE) when the description is unusable or the sink cannot make them.
    explicit VirtualTextureProvider(VirtualTextureProviderDescription description);

    /// @brief Waits for the reads in flight, then destroys the pools and page tables through the sink.
    ~VirtualTextureProvider() override;

    VirtualTextureProvider(const VirtualTextureProvider&) = delete;
    auto operator=(const VirtualTextureProvider&) -> VirtualTextureProvider& = delete;

    /// @brief Streams the virtual texture @p view describes (its head stays alive and unchanged until remove_texture(): keep
    ///        its AssetReference): its pool chosen by tile size and layer formats, its tile data found in the filesystem
    ///        (stored uncompressed: as write_asset_pack() writes it), page-table entries and a record reserved. Its tail is
    ///        read at the next update; it is READY once the tail is in every page-table copy. WRONG_TYPE when no pool fits,
    ///        NOT_FOUND when its tile data is not in a mounted pack, CORRUPT when the view is invalid or the tile data
    ///        compressed or of another size, LIMIT_EXCEEDED when textures or entries run out.
    [[nodiscard]] auto add_texture(const VirtualTextureView& view) -> std::expected<VirtualTextureHandle, AssetError>;

    /// @brief Stops streaming @p texture: waits for its reads, evicts its tiles, clears its record (its index and entries are
    ///        reused once every page-table copy has the change). Stale handles are ignored.
    void remove_texture(VirtualTextureHandle texture) noexcept;

    /// @brief What @p texture is (std::nullopt for a stale handle).
    [[nodiscard]] auto information(VirtualTextureHandle texture) const noexcept -> std::optional<VirtualTextureInformation>;

    /// @brief Whether @p texture can be sampled (LOADING for a stale handle).
    [[nodiscard]] auto state(VirtualTextureHandle texture) const noexcept -> VirtualTextureState;

    /// @brief Takes feedback read back from the GPU (duplicates counted as coverage; entries naming no texture or tile are
    ///        dropped), used by the next update.
    void submit_feedback(std::span<const VirtualTextureFeedback> feedback) noexcept;

    /// @brief The frame's work (see the file's description): begins @p frame on the sink and submits what it recorded.
    void update(std::uint64_t frame) noexcept;

    /// @brief The page-table copy the last update wrote (the coming frame's).
    [[nodiscard]] auto current_page_table() const noexcept -> GpuBufferHandle;

    /// @brief Page-table copy @p copy (< copies()).
    [[nodiscard]] auto page_table(std::uint32_t copy) const noexcept -> GpuBufferHandle;

    /// @brief Copies of the page table (frames in flight).
    [[nodiscard]] auto copies() const noexcept -> std::uint32_t;

    /// @brief Bytes of each page-table copy.
    [[nodiscard]] auto page_table_bytes() const noexcept -> std::uint64_t;

    /// @brief The words every page-table copy converges to (header, pool and texture records, entries).
    [[nodiscard]] auto page_table_words() const noexcept -> std::span<const std::uint32_t>;

    /// @brief The entry of tile (@p x, @p y) of level @p level of @p texture in page_table_words() (0 when out of range).
    [[nodiscard]] auto page(VirtualTextureHandle texture,
                            std::uint32_t level,
                            std::uint32_t x,
                            std::uint32_t y) const noexcept -> std::uint32_t;

    /// @brief Pools.
    [[nodiscard]] auto pool_count() const noexcept -> std::uint32_t;

    /// @brief The texture array of layer @p layer of pool @p pool.
    [[nodiscard]] auto pool_texture(std::uint32_t pool,
                                    std::uint32_t layer) const noexcept -> GpuTextureHandle;

    /// @brief The mip bias the shaders apply (raised under memory pressure).
    [[nodiscard]] auto mip_bias() const noexcept -> std::uint32_t;

    /// @brief What it did and holds.
    [[nodiscard]] auto statistics() const noexcept -> const VirtualTextureStatistics&;

    // ResidencyProvider.
    [[nodiscard]] auto residency_name() const noexcept -> std::string_view override;
    [[nodiscard]] auto usage(MemoryTier tier) const noexcept -> std::uint64_t override;
    auto shrink(MemoryTier tier,
                std::uint64_t bytes,
                ResidencyPressure pressure) noexcept -> std::uint64_t override;

    /// The provider's state (public name, opaque).
    struct State;

private:
    std::unique_ptr<State> m_state;
};

} // namespace gfx::assets
