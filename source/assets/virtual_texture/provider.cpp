/// @file provider.cpp
/// @brief VirtualTextureProvider (see provider.cppm): pools of slots with a leaf LRU list each, a CPU copy of the page-table
///        buffer and per-copy lists of dirty runs, an open-addressing table of requests, load slots read on the job
///        scheduler and handed back through an intrusive stack.

module;

#define GFX_PROFILE_CATEGORY ::gfx::profiler::ProfilerCategory::ASSETS
#include <gfx/profiler.hpp>

module gfx.assets.virtual_texture;

import std;
import gfx.core.binary;
import gfx.core.enums;
import gfx.core.handles;
import gfx.core.jobs;
import gfx.profiler;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.foundation;
import gfx.assets.core;
import gfx.assets.storage;
import gfx.assets.types;

namespace gfx::assets
{

namespace
{

/// No slot, load or texture.
constexpr std::uint32_t NO_INDEX = 0xFFFFFFFFU;

/// An empty cell of the request and feedback tables.
constexpr std::uint64_t EMPTY_KEY = ~std::uint64_t{0};

/// Words between two dirty runs of a copy that are written as one.
constexpr std::uint32_t MERGE_GAP_WORDS = 16;

/// Bytes of staging a run is written through at a time.
constexpr std::uint64_t RUN_CHUNK_BYTES = 256U * 1024U;

/// A tile's flags (a byte per tile of a texture): a read in flight; failures in the high nibble.
constexpr std::uint8_t TILE_LOADING = 1;
constexpr std::uint32_t TILE_FAILURE_SHIFT = 4;

/// A slot's flags.
constexpr std::uint8_t SLOT_RESIDENT = 1;
constexpr std::uint8_t SLOT_PINNED = 2;
constexpr std::uint8_t SLOT_LEAF = 4;

/// Score of a request: demand × (1 + LEVEL_WEIGHT × level) × (1 + AGE_WEIGHT × min(age, AGE_LIMIT)).
constexpr float LEVEL_WEIGHT = 0.5F;
constexpr float AGE_WEIGHT = 0.05F;
constexpr std::uint64_t AGE_LIMIT = 60;

/// Tiles remembered for prefetching (made resident on demand, most recent first).
constexpr std::uint32_t RECENT_TILES = 64;

/// Header words of the page-table buffer.
constexpr std::uint32_t HEADER_TEXTURES = 0;
constexpr std::uint32_t HEADER_POOLS = 1;
constexpr std::uint32_t HEADER_POOL_RECORDS = 2;
constexpr std::uint32_t HEADER_TEXTURE_RECORDS = 3;
constexpr std::uint32_t HEADER_ENTRIES = 4;
constexpr std::uint32_t HEADER_MIP_BIAS = 5;
constexpr std::uint32_t HEADER_COPIES = 6;

/// The key of a tile in the request and feedback tables: texture (16 bits), level (8), row (20), column (20).
[[nodiscard]] constexpr auto
tile_key(std::uint32_t texture,
         std::uint32_t level,
         std::uint32_t x,
         std::uint32_t y) noexcept -> std::uint64_t
{
    return (std::uint64_t{texture} << 48U) | (std::uint64_t{level} << 40U) | (std::uint64_t{y} << 20U) | std::uint64_t{x};
}

[[nodiscard]] constexpr auto
key_tile(std::uint64_t key) noexcept -> VirtualTileName
{
    return VirtualTileName{.texture = static_cast<std::uint32_t>(key >> 48U),
                           .level = static_cast<std::uint32_t>((key >> 40U) & 0xFFU),
                           .x = static_cast<std::uint32_t>(key & 0xFFFFFU),
                           .y = static_cast<std::uint32_t>((key >> 20U) & 0xFFFFFU)};
}

/// The cell a key starts its probe at (a 64-bit finalizer: keys of neighbors differ in low bits).
[[nodiscard]] constexpr auto
key_hash(std::uint64_t key) noexcept -> std::uint64_t
{
    key ^= key >> 33U;
    key *= 0xFF51AFD7ED558CCDULL;
    key ^= key >> 33U;
    key *= 0xC4CEB9FE1A85EC53ULL;
    key ^= key >> 33U;
    return key;
}

[[nodiscard]] constexpr auto
power_of_two_at_least(std::uint64_t value) noexcept -> std::uint64_t
{
    return std::bit_ceil(std::max<std::uint64_t>(value, 2));
}

/// A run of page-table words to write into a copy.
struct Run
{
    std::uint32_t offset = 0;
    std::uint32_t count = 0;
    bool required = false;
};

/// A slot, texture index or entry range waiting until every copy was written after @p update.
struct Retired
{
    std::uint32_t index = 0;
    std::uint32_t count = 0;
    std::uint64_t update = 0;
};

/// A pool of slots.
struct Pool
{
    VirtualTexturePoolDescription description{};
    std::uint32_t stored = 0;
    std::uint32_t capacity = 0;
    std::uint32_t limit = 0;
    std::uint32_t resident = 0;
    std::uint32_t pinned = 0;
    std::uint32_t loads = 0; // loads not yet uploaded or dropped
    std::uint32_t layer_count = 0;
    std::array<std::uint32_t, MAXIMUM_VIRTUAL_TEXTURE_LAYERS> layer_bytes{};
    std::array<std::uint32_t, MAXIMUM_VIRTUAL_TEXTURE_LAYERS> layer_offsets{};
    std::uint32_t tile_bytes = 0;
    std::array<GpuTextureHandle, MAXIMUM_VIRTUAL_TEXTURE_LAYERS> textures{};
    std::vector<std::uint32_t> slot_texture{};
    std::vector<std::uint32_t> slot_level{};
    std::vector<std::uint32_t> slot_x{};
    std::vector<std::uint32_t> slot_y{};
    std::vector<std::uint32_t> slot_children{};
    std::vector<std::uint64_t> slot_used{};
    std::vector<std::uint8_t> slot_flags{};
    std::vector<std::uint32_t> previous{};
    std::vector<std::uint32_t> next{};
    std::uint32_t oldest = NO_INDEX;
    std::uint32_t newest = NO_INDEX;
    std::vector<std::uint32_t> free_slots{};
    std::vector<Retired> quarantine{}; // a ring of capacity entries
    std::size_t quarantine_head = 0;
    std::size_t quarantine_count = 0;
    bool exhausted = false; // no slot could be given this update
};

/// A texture added to the provider.
struct Texture
{
    bool live = false;
    std::uint32_t generation = 0;
    VirtualTextureView view{};
    std::uint32_t pool = 0;
    std::uint32_t base = 0;
    std::uint32_t tiles = 0;
    std::uint32_t levels = 0;
    std::array<VirtualTextureLevel, MAXIMUM_VIRTUAL_TEXTURE_LEVELS> level{};
    std::vector<std::uint8_t> tile_flags{};
    StoredRange range{};
    VirtualTextureState state = VirtualTextureState::LOADING;
    bool tail_mapped = false;
    std::uint64_t tail_update = 0;
    std::uint32_t tail_failures = 0;
    std::uint64_t tail_retry = 0;
    std::uint32_t resident = 0;
    std::uint32_t loads = 0;
};

/// A tile wanted and not resident.
struct Request
{
    std::uint64_t key = EMPTY_KEY;
    float demand = 0.0F;
    std::uint64_t seen = 0;  // update of its last feedback
    std::uint64_t since = 0; // update it was first wanted
    std::uint64_t retry = 0; // update before which it is not read again (after a failure)
};

/// A request chosen for loading this update.
struct Candidate
{
    float score = 0.0F;
    VirtualTileName tile{};
    std::uint64_t since = 0;
};

/// A tile made resident on demand (its neighbors and children are prefetched when loads are idle).
struct RecentTile
{
    VirtualTileName tile{};
    std::uint32_t generation = 0;
};

/// A tile being read (or read and waiting for its upload).
struct Load
{
    bool in_use = false;
    std::uint32_t texture = NO_INDEX;
    std::uint32_t generation = 0;
    std::uint32_t pool = 0;
    std::uint32_t tile = 0;
    std::uint32_t level = 0;
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    bool prefetch = false;
    bool tail = false;
    std::uint64_t since = 0;
    VirtualTextureView view{};
    StoredRange range{};
    IoBackend* io = nullptr;
    std::uint32_t layer_count = 0;
    std::array<std::uint32_t, MAXIMUM_VIRTUAL_TEXTURE_LAYERS> layer_bytes{};
    std::array<std::uint32_t, MAXIMUM_VIRTUAL_TEXTURE_LAYERS> layer_offsets{};
    JobTicket ticket{};
    std::atomic<std::uint8_t> handoff{0};
    std::atomic<std::uint32_t> link{NO_INDEX};
    AssetErrorCode result = AssetErrorCode::NONE;
    AlignedBuffer read{};
    std::vector<std::byte> texels{};
};

[[nodiscard]] auto
problem(std::string_view operation,
        std::string problem,
        std::string suggestion) -> AssetManagerError
{
    return AssetManagerError({.subsystem = AssetSubsystem::VIRTUAL_TEXTURE,
                              .operation = std::string{operation},
                              .problems = {std::move(problem)},
                              .suggestion = std::move(suggestion)});
}

[[nodiscard]] auto
valid_tile_size(std::uint32_t tile_size) noexcept -> bool
{
    return tile_size >= MINIMUM_VIRTUAL_TEXTURE_TILE_SIZE && tile_size <= MAXIMUM_VIRTUAL_TEXTURE_TILE_SIZE && std::has_single_bit(tile_size);
}

} // namespace

// ================================================================================================= State

struct VirtualTextureProvider::State
{
    VirtualTextureProviderDescription description{};
    std::uint32_t copies = 1;
    std::vector<Pool> pools{};
    std::vector<Texture> textures{};
    std::vector<std::uint32_t> free_textures{};
    std::vector<Retired> retired_textures{};
    std::vector<Retired> free_ranges{}; // sorted by offset
    std::vector<Retired> retired_ranges{};
    std::vector<std::uint32_t> mirror{};
    std::uint32_t records_first = 0;
    std::uint32_t entries_first = 0;
    std::vector<GpuBufferHandle> tables{};
    std::vector<std::vector<Run>> dirty{};
    std::vector<std::uint8_t> dirty_overflow{};
    std::vector<std::uint64_t> flushed_through{};
    std::vector<Run> merged{};
    std::vector<Run> kept{};
    std::uint64_t updates = 0;
    bool in_update = false;
    std::uint32_t current_copy = 0;
    std::vector<Request> requests{};
    std::uint64_t request_mask = 0;
    std::uint32_t request_count = 0;
    std::vector<std::uint64_t> feedback_keys{};
    std::vector<std::uint32_t> feedback_counts{};
    std::vector<std::uint32_t> feedback_used{};
    std::uint64_t feedback_mask = 0;
    std::uint32_t feedback_entries = 0;
    std::uint32_t feedback_dropped = 0;
    std::vector<Candidate> candidates{};
    std::vector<std::uint64_t> expired{};
    std::unique_ptr<Load[]> loads{};
    std::uint32_t load_count = 0;
    std::vector<std::uint32_t> free_loads{};
    IndexStack completions{};
    std::vector<std::uint32_t> ready{};
    std::uint64_t upload_used = 0; ///< Tile bytes this update's uploads used (update() calls upload() twice).
    std::array<RecentTile, RECENT_TILES> recent{};
    std::uint32_t recent_count = 0;
    std::uint32_t recent_next = 0;
    std::uint32_t bias = 0;
    std::uint64_t bias_raised = NO_INDEX;
    std::uint64_t last_pressure = 0;
    std::uint32_t texel_bytes = 0;
    VirtualTextureStatistics statistics{};

    // --------------------------------------------------------------------------------------------- Page table

    /// The update whose page-table flushes a change made now goes with.
    [[nodiscard]] auto change_update() const noexcept -> std::uint64_t
    {
        return in_update ? updates : updates + 1;
    }

    /// The update every copy has been written through.
    [[nodiscard]] auto flushed_everywhere() const noexcept -> std::uint64_t
    {
        return *std::ranges::min_element(flushed_through);
    }

    /// Marks @p count words at @p offset to be written into every copy (@p required: at the copy's next turn, whatever the
    /// budget). A list that cannot grow makes its copy rewrite everything.
    void mark(std::uint32_t offset,
              std::uint32_t count,
              bool required) noexcept
    {
        if (count == 0)
        {
            return;
        }
        for (std::uint32_t copy = 0; copy < copies; ++copy)
        {
            if (dirty_overflow[copy] != 0)
            {
                continue;
            }
            std::vector<Run>& runs = dirty[copy];
            if (!runs.empty() && runs.back().required == required && runs.back().offset + runs.back().count == offset)
            {
                runs.back().count += count;
                continue;
            }
            try
            {
                runs.push_back(Run{.offset = offset, .count = count, .required = required});
            }
            catch (...)
            {
                dirty_overflow[copy] = 1;
            }
        }
    }

    void write_word(std::uint32_t offset,
                    std::uint32_t value) noexcept
    {
        mirror[offset] = value;
        mark(offset, 1, true);
    }

    /// Writes words of the mirror into copy @p copy through staging, in chunks: the words written (fewer when staging runs out).
    auto write_run(std::uint32_t copy,
                   std::uint32_t offset,
                   std::uint32_t count) noexcept -> std::uint32_t
    {
        GpuSink& sink = *description.sink;
        std::uint32_t written = 0;
        while (written < count)
        {
            const std::uint32_t words = static_cast<std::uint32_t>(std::min<std::uint64_t>(count - written, RUN_CHUNK_BYTES / sizeof(std::uint32_t)));
            const std::optional<StagingAllocation> staging = sink.allocate_staging(std::uint64_t{words} * sizeof(std::uint32_t), 16);
            if (!staging)
            {
                break;
            }
            const auto source = std::as_bytes(std::span{mirror}.subspan(offset + written, words));
            std::ranges::copy(source, staging->bytes.begin());
            sink.copy_to_buffer(*staging, tables[copy], std::uint64_t{offset + written} * sizeof(std::uint32_t));
            written += words;
        }
        statistics.page_table_bytes += std::uint64_t{written} * sizeof(std::uint32_t);
        return written;
    }

    /// Writes copy @p copy's dirty runs: every required one (else the copy is not counted as written through this update),
    /// then others within the budget; what is left waits for the copy's next turn.
    void flush(std::uint32_t copy) noexcept
    {
        PROFILE_SCOPE("Assets: virtual texture page table");
        std::vector<Run>& runs = dirty[copy];
        if (dirty_overflow[copy] != 0)
        {
            runs.clear();
            runs.push_back(Run{.offset = 0, .count = static_cast<std::uint32_t>(mirror.size()), .required = true}); // capacity kept from before
            dirty_overflow[copy] = 0;
        }
        if (runs.empty())
        {
            flushed_through[copy] = updates;
            return;
        }
        // Sorted and merged (runs closer than MERGE_GAP_WORDS become one; a merged run is required when a part is).
        std::ranges::sort(runs, {}, &Run::offset);
        merged.clear();
        for (const Run& run : runs)
        {
            if (!merged.empty() && run.offset <= merged.back().offset + merged.back().count + MERGE_GAP_WORDS)
            {
                Run& last = merged.back();
                const std::uint32_t end = std::max(last.offset + last.count, run.offset + run.count);
                last.count = end - last.offset;
                last.required = last.required || run.required;
            }
            else
            {
                merged.push_back(run);
            }
        }
        kept.clear();
        bool complete = true;
        bool staging_left = true;
        for (const Run& run : merged)
        {
            if (!run.required)
            {
                continue;
            }
            const std::uint32_t written = staging_left ? write_run(copy, run.offset, run.count) : 0;
            if (written < run.count)
            {
                staging_left = false;
                complete = false;
                kept.push_back(Run{.offset = run.offset + written, .count = run.count - written, .required = true});
            }
        }
        const std::uint64_t budget = description.page_table_bytes_per_frame == 0 ? std::numeric_limits<std::uint64_t>::max() : description.page_table_bytes_per_frame;
        std::uint64_t spent = 0;
        for (const Run& run : merged)
        {
            if (run.required)
            {
                continue;
            }
            std::uint32_t allowed = 0;
            if (staging_left && spent < budget)
            {
                allowed = static_cast<std::uint32_t>(std::min<std::uint64_t>(run.count, (budget - spent + sizeof(std::uint32_t) - 1) / sizeof(std::uint32_t)));
            }
            const std::uint32_t written = allowed == 0 ? 0 : write_run(copy, run.offset, allowed);
            spent += std::uint64_t{written} * sizeof(std::uint32_t);
            if (written < allowed)
            {
                staging_left = false;
            }
            if (written < run.count)
            {
                kept.push_back(Run{.offset = run.offset + written, .count = run.count - written, .required = false});
            }
        }
        runs.clear();
        runs.insert(runs.end(), kept.begin(), kept.end()); // never more than before: no allocation
        if (complete)
        {
            flushed_through[copy] = updates;
        }
    }

    // --------------------------------------------------------------------------------------------- Tiles

    [[nodiscard]] auto entry_index(const Texture& texture,
                                   std::uint32_t level,
                                   std::uint32_t x,
                                   std::uint32_t y) const noexcept -> std::uint32_t
    {
        const VirtualTextureLevel& record = texture.level[level];
        return texture.base + record.first_tile + y * record.tiles_x + x;
    }

    [[nodiscard]] static auto tile_index(const Texture& texture,
                                         std::uint32_t level,
                                         std::uint32_t x,
                                         std::uint32_t y) noexcept -> std::uint32_t
    {
        const VirtualTextureLevel& record = texture.level[level];
        return record.first_tile + y * record.tiles_x + x;
    }

    [[nodiscard]] auto is_resident(const Texture& texture,
                                   std::uint32_t level,
                                   std::uint32_t x,
                                   std::uint32_t y) const noexcept -> bool
    {
        const std::uint32_t page = mirror[entry_index(texture, level, x, y)];
        return virtual_page_valid(page) && virtual_page_level(page) == level;
    }

    [[nodiscard]] static auto ancestor_x(const Texture& texture,
                                         std::uint32_t x,
                                         std::uint32_t from,
                                         std::uint32_t to) noexcept -> std::uint32_t
    {
        return virtual_tile_ancestor(x, from, to, texture.view.width(), texture.view.tile_size());
    }

    [[nodiscard]] static auto ancestor_y(const Texture& texture,
                                         std::uint32_t y,
                                         std::uint32_t from,
                                         std::uint32_t to) noexcept -> std::uint32_t
    {
        return virtual_tile_ancestor(y, from, to, texture.view.height(), texture.view.tile_size());
    }

    /// The finest resident tile above level @p above holding what tile (@p x, @p y) of level @p level shows (0: none).
    [[nodiscard]] auto fallback(const Texture& texture,
                                std::uint32_t level,
                                std::uint32_t x,
                                std::uint32_t y,
                                std::uint32_t above) const noexcept -> std::uint32_t
    {
        for (std::uint32_t candidate = above + 1; candidate < texture.levels; ++candidate)
        {
            const std::uint32_t page = mirror[entry_index(texture, candidate, ancestor_x(texture, x, level, candidate), ancestor_y(texture, y, level, candidate))];
            if (virtual_page_valid(page) && virtual_page_level(page) == candidate)
            {
                return page;
            }
        }
        return 0;
    }

    /// The tiles of level @p level whose level-@p tile_level ancestor is (@p x, @p y): [first, end) across and down.
    [[nodiscard]] static auto descendants(const Texture& texture,
                                          std::uint32_t tile_level,
                                          std::uint32_t x,
                                          std::uint32_t y,
                                          std::uint32_t level) noexcept -> std::array<std::uint32_t, 4>
    {
        const std::uint32_t shift = tile_level - level;
        const VirtualTextureLevel& above = texture.level[tile_level];
        const VirtualTextureLevel& below = texture.level[level];
        const std::uint32_t x0 = std::min(x << shift, below.tiles_x);
        const std::uint32_t y0 = std::min(y << shift, below.tiles_y);
        const std::uint32_t x1 = x + 1 == above.tiles_x ? below.tiles_x : std::min((x + 1) << shift, below.tiles_x);
        const std::uint32_t y1 = y + 1 == above.tiles_y ? below.tiles_y : std::min((y + 1) << shift, below.tiles_y);
        return {x0, x1, y0, y1};
    }

    /// Maps tile (@p x, @p y) of level @p level, now in @p slot, for itself and every finer entry showing a coarser tile.
    void map_tile(const Texture& texture,
                  std::uint32_t level,
                  std::uint32_t x,
                  std::uint32_t y,
                  std::uint32_t slot,
                  bool required) noexcept
    {
        const std::uint32_t page = make_virtual_page(slot, level);
        for (std::uint32_t below = level + 1; below-- > 0;)
        {
            const auto [x0, x1, y0, y1] = descendants(texture, level, x, y, below);
            for (std::uint32_t row = y0; row < y1; ++row)
            {
                const std::uint32_t first = entry_index(texture, below, x0, row);
                bool changed = false;
                for (std::uint32_t at = first; at < first + (x1 - x0); ++at)
                {
                    const std::uint32_t old = mirror[at];
                    if (!virtual_page_valid(old) || virtual_page_level(old) > level)
                    {
                        mirror[at] = page;
                        changed = true;
                    }
                }
                if (changed)
                {
                    mark(first, x1 - x0, required);
                }
            }
        }
    }

    /// Points the entries showing tile (@p x, @p y) of level @p level (in @p slot) to their finest resident ancestors.
    void unmap_tile(const Texture& texture,
                    std::uint32_t level,
                    std::uint32_t x,
                    std::uint32_t y,
                    std::uint32_t slot) noexcept
    {
        const std::uint32_t page = make_virtual_page(slot, level);
        for (std::uint32_t below = level + 1; below-- > 0;)
        {
            const auto [x0, x1, y0, y1] = descendants(texture, level, x, y, below);
            for (std::uint32_t row = y0; row < y1; ++row)
            {
                const std::uint32_t first = entry_index(texture, below, x0, row);
                bool changed = false;
                for (std::uint32_t column = x0; column < x1; ++column)
                {
                    std::uint32_t& entry = mirror[first + (column - x0)];
                    if (entry == page)
                    {
                        entry = fallback(texture, below, column, row, level);
                        changed = true;
                    }
                }
                if (changed)
                {
                    mark(first, x1 - x0, true);
                }
            }
        }
    }

    // --------------------------------------------------------------------------------------------- Slots

    void leaf_unlink(Pool& pool,
                     std::uint32_t slot) noexcept
    {
        if ((pool.slot_flags[slot] & SLOT_LEAF) == 0)
        {
            return;
        }
        const std::uint32_t before = pool.previous[slot];
        const std::uint32_t after = pool.next[slot];
        (before == NO_INDEX ? pool.oldest : pool.next[before]) = after;
        (after == NO_INDEX ? pool.newest : pool.previous[after]) = before;
        pool.previous[slot] = NO_INDEX;
        pool.next[slot] = NO_INDEX;
        pool.slot_flags[slot] = static_cast<std::uint8_t>(pool.slot_flags[slot] & ~SLOT_LEAF);
    }

    /// Puts @p slot in the leaf list: at the newest end, or the oldest (evicted first).
    void leaf_insert(Pool& pool,
                     std::uint32_t slot,
                     bool newest) noexcept
    {
        if ((pool.slot_flags[slot] & (SLOT_LEAF | SLOT_PINNED)) != 0)
        {
            return;
        }
        pool.slot_flags[slot] = static_cast<std::uint8_t>(pool.slot_flags[slot] | SLOT_LEAF);
        if (newest)
        {
            pool.previous[slot] = pool.newest;
            pool.next[slot] = NO_INDEX;
            (pool.newest == NO_INDEX ? pool.oldest : pool.next[pool.newest]) = slot;
            pool.newest = slot;
        }
        else
        {
            pool.next[slot] = pool.oldest;
            pool.previous[slot] = NO_INDEX;
            (pool.oldest == NO_INDEX ? pool.newest : pool.previous[pool.oldest]) = slot;
            pool.oldest = slot;
        }
    }

    /// Marks the tile in @p slot used now, and its ancestors (they are its fallbacks).
    void touch(Pool& pool,
               std::uint32_t slot) noexcept
    {
        while (slot != NO_INDEX)
        {
            pool.slot_used[slot] = updates;
            if ((pool.slot_flags[slot] & SLOT_LEAF) != 0 && pool.newest != slot)
            {
                leaf_unlink(pool, slot);
                leaf_insert(pool, slot, true);
            }
            const Texture& texture = textures[pool.slot_texture[slot]];
            const std::uint32_t level = pool.slot_level[slot];
            if (level + 1 >= texture.levels)
            {
                break;
            }
            const std::uint32_t parent = mirror[entry_index(texture, level + 1, ancestor_x(texture, pool.slot_x[slot], level, level + 1), ancestor_y(texture, pool.slot_y[slot], level, level + 1))];
            slot = virtual_page_valid(parent) ? virtual_page_slot(parent) : NO_INDEX;
        }
    }

    /// Evicts the tile in @p slot (a leaf): its entries fall back to its ancestors; the slot waits in quarantine.
    void evict(Pool& pool,
               std::uint32_t slot) noexcept
    {
        leaf_unlink(pool, slot);
        Texture& texture = textures[pool.slot_texture[slot]];
        const std::uint32_t level = pool.slot_level[slot];
        const std::uint32_t x = pool.slot_x[slot];
        const std::uint32_t y = pool.slot_y[slot];
        unmap_tile(texture, level, x, y, slot);
        if (level + 1 < texture.levels)
        {
            const std::uint32_t parent = mirror[entry_index(texture, level + 1, ancestor_x(texture, x, level, level + 1), ancestor_y(texture, y, level, level + 1))];
            if (virtual_page_valid(parent))
            {
                const std::uint32_t parent_slot = virtual_page_slot(parent);
                if (pool.slot_children[parent_slot] > 0 && --pool.slot_children[parent_slot] == 0)
                {
                    leaf_insert(pool, parent_slot, pool.slot_used[parent_slot] + VIRTUAL_TEXTURE_PROTECTED_FRAMES > updates);
                }
            }
        }
        if ((pool.slot_flags[slot] & SLOT_PINNED) != 0)
        {
            --pool.pinned;
        }
        pool.slot_flags[slot] = 0;
        pool.slot_texture[slot] = NO_INDEX;
        --pool.resident;
        --texture.resident;
        pool.quarantine[(pool.quarantine_head + pool.quarantine_count) % pool.quarantine.size()] = Retired{.index = slot, .update = change_update()};
        ++pool.quarantine_count;
        ++statistics.tiles_evicted;
        ++statistics.total_evicted;
    }

    /// Evicts the least recently used leaf not used within VIRTUAL_TEXTURE_PROTECTED_FRAMES: false when there is none.
    auto evict_oldest(Pool& pool) noexcept -> bool
    {
        const std::uint32_t slot = pool.oldest;
        if (slot == NO_INDEX || pool.slot_used[slot] + VIRTUAL_TEXTURE_PROTECTED_FRAMES > updates)
        {
            return false;
        }
        evict(pool, slot);
        return true;
    }

    /// A free slot of @p pool within its limit (evicting when at the limit), or NO_INDEX.
    auto acquire_slot(Pool& pool) noexcept -> std::uint32_t
    {
        while (pool.resident >= pool.limit)
        {
            if (!evict_oldest(pool))
            {
                return NO_INDEX;
            }
        }
        if (pool.free_slots.empty())
        {
            return NO_INDEX;
        }
        const std::uint32_t slot = pool.free_slots.back();
        pool.free_slots.pop_back();
        return slot;
    }

    /// Returns quarantined slots, texture indices and entry ranges every copy no longer refers to.
    void release_retired() noexcept
    {
        const std::uint64_t through = flushed_everywhere();
        for (Pool& pool : pools)
        {
            while (pool.quarantine_count > 0 && pool.quarantine[pool.quarantine_head].update <= through)
            {
                pool.free_slots.push_back(pool.quarantine[pool.quarantine_head].index); // capacity: every slot
                pool.quarantine_head = (pool.quarantine_head + 1) % pool.quarantine.size();
                --pool.quarantine_count;
            }
        }
        std::erase_if(retired_textures,
                      [&](const Retired& retired)
                      {
                          if (retired.update > through)
                          {
                              return false;
                          }
                          free_textures.push_back(retired.index);
                          return true;
                      });
        std::erase_if(retired_ranges,
                      [&](const Retired& retired)
                      {
                          if (retired.update > through)
                          {
                              return false;
                          }
                          give_range(retired.index, retired.count);
                          return true;
                      });
    }

    // --------------------------------------------------------------------------------------------- Entry ranges

    [[nodiscard]] auto take_range(std::uint32_t count) noexcept -> std::uint32_t
    {
        for (auto range = free_ranges.begin(); range != free_ranges.end(); ++range)
        {
            if (range->count >= count)
            {
                const std::uint32_t offset = range->index;
                range->index += count;
                range->count -= count;
                if (range->count == 0)
                {
                    free_ranges.erase(range);
                }
                return offset;
            }
        }
        return NO_INDEX;
    }

    void give_range(std::uint32_t offset,
                    std::uint32_t count) noexcept
    {
        auto after = std::ranges::lower_bound(free_ranges, offset, {}, &Retired::index);
        if (after != free_ranges.begin() && std::prev(after)->index + std::prev(after)->count == offset)
        {
            auto before = std::prev(after);
            before->count += count;
            if (after != free_ranges.end() && before->index + before->count == after->index)
            {
                before->count += after->count;
                free_ranges.erase(after);
            }
            return;
        }
        if (after != free_ranges.end() && offset + count == after->index)
        {
            after->index = offset;
            after->count += count;
            return;
        }
        free_ranges.insert(after, Retired{.index = offset, .count = count}); // capacity reserved: at most a range per texture + 1
    }

    // --------------------------------------------------------------------------------------------- Requests

    [[nodiscard]] auto find_request(std::uint64_t key) noexcept -> Request*
    {
        for (std::uint64_t cell = key_hash(key) & request_mask;; cell = (cell + 1) & request_mask)
        {
            Request& request = requests[cell];
            if (request.key == key)
            {
                return &request;
            }
            if (request.key == EMPTY_KEY)
            {
                return nullptr;
            }
        }
    }

    void erase_request(std::uint64_t key) noexcept
    {
        std::uint64_t cell = key_hash(key) & request_mask;
        while (requests[cell].key != key)
        {
            if (requests[cell].key == EMPTY_KEY)
            {
                return;
            }
            cell = (cell + 1) & request_mask;
        }
        // Backward shift: entries after the hole move into it when the hole lies on their probe path.
        for (std::uint64_t next = (cell + 1) & request_mask;; next = (next + 1) & request_mask)
        {
            if (requests[next].key == EMPTY_KEY)
            {
                break;
            }
            const std::uint64_t home = key_hash(requests[next].key) & request_mask;
            if (((next - home) & request_mask) >= ((next - cell) & request_mask))
            {
                requests[cell] = requests[next];
                cell = next;
            }
        }
        requests[cell] = Request{};
        --request_count;
    }

    /// Adds @p count to the demand for a tile (new requests start now).
    void demand(std::uint64_t key,
                std::uint32_t count) noexcept
    {
        std::uint64_t cell = key_hash(key) & request_mask;
        while (requests[cell].key != EMPTY_KEY && requests[cell].key != key)
        {
            cell = (cell + 1) & request_mask;
        }
        Request& request = requests[cell];
        if (request.key == key)
        {
            request.demand = request.demand * std::pow(description.demand_decay, static_cast<float>(updates - request.seen)) + static_cast<float>(count);
            request.seen = updates;
            return;
        }
        if (request_count >= description.request_capacity)
        {
            ++statistics.requests_dropped;
            return;
        }
        request = Request{.key = key, .demand = static_cast<float>(count), .seen = updates, .since = updates, .retry = 0};
        ++request_count;
    }

    // --------------------------------------------------------------------------------------------- Feedback

    /// Turns the feedback taken since the last update into touches and demand.
    void process_feedback() noexcept
    {
        PROFILE_SCOPE("Assets: virtual texture feedback");
        statistics.feedback_entries = feedback_entries;
        statistics.feedback_dropped = feedback_dropped;
        statistics.unique_tiles = static_cast<std::uint32_t>(feedback_used.size());
        feedback_entries = 0;
        feedback_dropped = 0;
        for (const std::uint32_t cell : feedback_used)
        {
            const std::uint64_t key = feedback_keys[cell];
            const std::uint32_t count = feedback_counts[cell];
            feedback_keys[cell] = EMPTY_KEY;
            feedback_counts[cell] = 0;
            const VirtualTileName tile = key_tile(key);
            Texture& texture = textures[tile.texture];
            if (!texture.live || tile.level >= texture.levels || texture.state == VirtualTextureState::TAIL_FAILED)
            {
                continue; // removed since it was submitted, or unusable
            }
            Pool& pool = pools[texture.pool];
            const std::uint32_t page = mirror[entry_index(texture, tile.level, tile.x, tile.y)];
            if (virtual_page_valid(page))
            {
                touch(pool, virtual_page_slot(page));
            }
            if (virtual_page_valid(page) && virtual_page_level(page) == tile.level)
            {
                ++statistics.hits;
                ++statistics.fallback_levels[0];
                continue;
            }
            ++statistics.misses;
            const std::uint32_t coarser = virtual_page_valid(page) ? virtual_page_level(page) - tile.level : MAXIMUM_VIRTUAL_TEXTURE_LEVELS - 1;
            ++statistics.fallback_levels[std::min(coarser, MAXIMUM_VIRTUAL_TEXTURE_LEVELS - 1)];
            // The tile and its missing ancestors (loaded coarse to fine: a tile is resident only while its parent is).
            std::uint32_t level = tile.level;
            std::uint32_t x = tile.x;
            std::uint32_t y = tile.y;
            while (!is_resident(texture, level, x, y))
            {
                demand(tile_key(tile.texture, level, x, y), count);
                if (level + 1 >= texture.levels)
                {
                    break;
                }
                x = ancestor_x(texture, x, level, level + 1);
                y = ancestor_y(texture, y, level, level + 1);
                ++level;
            }
        }
        feedback_used.clear();
        statistics.total_hits += statistics.hits;
        statistics.total_misses += statistics.misses;
    }

    // --------------------------------------------------------------------------------------------- Loads

    /// Reads and decompresses load @p index's tile (a job, or the caller): only the load's own fields are touched.
    void run_load(std::uint32_t index) noexcept
    {
        PROFILE_SCOPE("Assets: virtual texture tile read");
        Load& load = loads[index];
        load.result = AssetErrorCode::NONE;
        const auto [first, end] = load.view.tile_range(load.tile);
        const std::uint64_t at = load.range.first + first;
        const std::uint64_t size = end - first;
        if (at + size > load.range.end)
        {
            load.result = AssetErrorCode::CORRUPT;
            return;
        }
        std::span<const std::byte> stored{};
        if (!load.range.mapped.empty())
        {
            if (at + size > load.range.mapped.size())
            {
                load.result = AssetErrorCode::CORRUPT;
                return;
            }
            stored = load.range.mapped.subspan(static_cast<std::size_t>(at), static_cast<std::size_t>(size));
        }
        else
        {
            const std::uint64_t alignment = std::max<std::uint32_t>(load.range.alignment, 1);
            const std::uint64_t begin = at / alignment * alignment;
            const std::uint64_t length = align_up(at + size, alignment) - begin;
            try
            {
                if (load.read.size() < length)
                {
                    load.read = AlignedBuffer(static_cast<std::size_t>(align_up(length, VIRTUAL_TEXTURE_MAXIMUM_READ_ALIGNMENT)), VIRTUAL_TEXTURE_MAXIMUM_READ_ALIGNMENT);
                }
            }
            catch (...)
            {
                load.result = AssetErrorCode::OUT_OF_MEMORY;
                return;
            }
            const auto read = load.io->read(load.range.file, begin, load.read.bytes().first(static_cast<std::size_t>(length)));
            if (!read || *read < (at - begin) + size)
            {
                load.result = AssetErrorCode::READ_FAILED;
                return;
            }
            stored = std::span<const std::byte>{load.read.bytes()}.subspan(static_cast<std::size_t>(at - begin), static_cast<std::size_t>(size));
        }
        for (std::uint32_t layer = 0; layer < load.layer_count; ++layer)
        {
            const VirtualTextureTile tile = load.view.tile(load.tile, layer);
            const AssetErrorCode code = read_virtual_tile(load.view,
                                                          load.tile,
                                                          layer,
                                                          stored.subspan(static_cast<std::size_t>(tile.offset - first), tile.stored),
                                                          std::span{load.texels}.subspan(load.layer_offsets[layer], load.layer_bytes[layer]));
            if (code != AssetErrorCode::NONE)
            {
                load.result = code;
                return;
            }
        }
    }

    /// One of the two arrivals at the end of a load's job (the starter's, the job's); the second hands the load back.
    void arrive(std::uint32_t index) noexcept
    {
        if (loads[index].handoff.fetch_add(1, std::memory_order_acq_rel) == 1)
        {
            completions.push(index, [this](std::uint32_t linked) -> std::atomic<std::uint32_t>& { return loads[linked].link; });
        }
    }

    /// Starts reading tile (@p x, @p y) of level @p level of texture @p texture_index.
    void start_load(std::uint32_t texture_index,
                    std::uint32_t level,
                    std::uint32_t x,
                    std::uint32_t y,
                    bool prefetch,
                    std::uint64_t since) noexcept
    {
        Texture& texture = textures[texture_index];
        Pool& pool = pools[texture.pool];
        const std::uint32_t index = free_loads.back();
        free_loads.pop_back();
        Load& load = loads[index];
        load.in_use = true;
        load.texture = texture_index;
        load.generation = texture.generation;
        load.pool = texture.pool;
        load.tile = tile_index(texture, level, x, y);
        load.level = level;
        load.x = x;
        load.y = y;
        load.prefetch = prefetch;
        load.tail = level + 1 == texture.levels;
        load.since = since;
        load.view = texture.view;
        load.range = texture.range;
        load.io = &description.filesystem->io();
        load.layer_count = pool.layer_count;
        load.layer_bytes = pool.layer_bytes;
        load.layer_offsets = pool.layer_offsets;
        load.ticket = JobTicket{};
        load.result = AssetErrorCode::NONE;
        load.handoff.store(0, std::memory_order_relaxed);
        texture.tile_flags[load.tile] = static_cast<std::uint8_t>(texture.tile_flags[load.tile] | TILE_LOADING);
        ++texture.loads;
        ++pool.loads;
        ++(prefetch ? statistics.prefetches_started : statistics.loads_started);
        if (description.scheduler == nullptr)
        {
            run_load(index);
            arrive(index);
            arrive(index);
            return;
        }
        try
        {
            load.ticket = description.scheduler->start([state = this, index] {
                state->run_load(index);
                state->arrive(index);
            });
        }
        catch (...)
        {
            // The scheduler refused (out of memory): the load fails here, as if its job had run.
            load.ticket = JobTicket{};
            load.result = AssetErrorCode::OUT_OF_MEMORY;
            load.handoff.store(1, std::memory_order_relaxed);
        }
        arrive(index);
    }

    /// Frees load @p index (and clears its tile's flag while its texture is the one it read).
    void release_load(std::uint32_t index) noexcept
    {
        Load& load = loads[index];
        Texture& texture = textures[load.texture];
        if (texture.live && texture.generation == load.generation)
        {
            texture.tile_flags[load.tile] = static_cast<std::uint8_t>(texture.tile_flags[load.tile] & ~TILE_LOADING);
            --texture.loads;
        }
        --pools[load.pool].loads;
        load.in_use = false;
        load.texture = NO_INDEX;
        free_loads.push_back(index);
    }

    /// Takes the loads whose jobs finished: failures counted (and retried later), the others wait for their upload.
    void process_completions() noexcept
    {
        std::uint32_t index = completions.take_all();
        while (index != NO_INDEX)
        {
            Load& load = loads[index];
            const std::uint32_t next = load.link.load(std::memory_order_relaxed);
            if (load.ticket.generation != 0)
            {
                try
                {
                    description.scheduler->finish(load.ticket);
                }
                catch (...)
                {
                    load.result = AssetErrorCode::DECODE_FAILED; // run_load throws nothing: the scheduler's own failure
                }
                load.ticket = JobTicket{};
            }
            Texture& texture = textures[load.texture];
            if (!texture.live || texture.generation != load.generation)
            {
                release_load(index);
            }
            else if (load.result != AssetErrorCode::NONE)
            {
                ++statistics.load_failures;
                ++statistics.total_failures;
                std::uint8_t& flags = texture.tile_flags[load.tile];
                const std::uint32_t failures = std::min((flags >> TILE_FAILURE_SHIFT) + 1U, 15U);
                flags = static_cast<std::uint8_t>((flags & 0x0FU) | (failures << TILE_FAILURE_SHIFT));
                if (load.tail)
                {
                    ++texture.tail_failures;
                    texture.tail_retry = updates + VIRTUAL_TEXTURE_RETRY_FRAMES;
                    if (texture.tail_failures >= VIRTUAL_TEXTURE_MAXIMUM_FAILURES)
                    {
                        texture.state = VirtualTextureState::TAIL_FAILED;
                    }
                }
                else if (Request* request = find_request(tile_key(load.texture, load.level, load.x, load.y)); request != nullptr)
                {
                    request->retry = updates + VIRTUAL_TEXTURE_RETRY_FRAMES;
                }
                release_load(index);
            }
            else
            {
                ++statistics.tiles_loaded;
                ready.push_back(index); // capacity: every load
            }
            index = next;
        }
    }

    /// Starts the tails not yet resident, then the requests scoring highest (coarser levels and older requests first), then
    /// prefetches when loads are idle.
    void start_loads() noexcept
    {
        // Tails first: a texture is not usable without its tail.
        for (std::uint32_t index = 0; index < textures.size() && !free_loads.empty(); ++index)
        {
            Texture& texture = textures[index];
            if (!texture.live || texture.tail_mapped || texture.state == VirtualTextureState::TAIL_FAILED || texture.tail_retry > updates)
            {
                continue;
            }
            const std::uint32_t tail = texture.levels - 1;
            if ((texture.tile_flags[tile_index(texture, tail, 0, 0)] & TILE_LOADING) == 0)
            {
                start_load(index, tail, 0, 0, false, 0);
            }
        }
        // Requests: expired ones dropped (unseen too long, given up, of a texture whose tail failed, or resident), the rest
        // scored.
        candidates.clear();
        expired.clear();
        for (const Request& request : requests)
        {
            if (request.key == EMPTY_KEY)
            {
                continue;
            }
            const VirtualTileName tile = key_tile(request.key);
            const Texture& texture = textures[tile.texture];
            const std::uint32_t index = tile_index(texture, tile.level, tile.x, tile.y);
            const std::uint64_t age = updates - request.seen;
            if (age > VIRTUAL_TEXTURE_REQUEST_FRAMES || texture.state == VirtualTextureState::TAIL_FAILED ||
                (texture.tile_flags[index] >> TILE_FAILURE_SHIFT) >= VIRTUAL_TEXTURE_MAXIMUM_FAILURES || is_resident(texture, tile.level, tile.x, tile.y))
            {
                expired.push_back(request.key); // capacity: every request
                continue;
            }
            if ((texture.tile_flags[index] & TILE_LOADING) != 0 || request.retry > updates || !texture.tail_mapped)
            {
                continue; // read, waiting after a failure, or waiting for its texture's tail
            }
            const float score = request.demand * std::pow(description.demand_decay, static_cast<float>(age)) * (1.0F + LEVEL_WEIGHT * static_cast<float>(tile.level)) *
                                (1.0F + AGE_WEIGHT * static_cast<float>(std::min(updates - request.since, AGE_LIMIT)));
            candidates.push_back(Candidate{.score = score, .tile = tile, .since = request.since}); // capacity: every request
        }
        for (const std::uint64_t key : expired)
        {
            erase_request(key);
        }
        const std::size_t allowed = std::min<std::size_t>(description.loads_per_frame, free_loads.size());
        const auto higher = [](const Candidate& left, const Candidate& right) { return left.score > right.score; };
        if (candidates.size() > allowed)
        {
            std::ranges::nth_element(candidates, candidates.begin() + static_cast<std::ptrdiff_t>(allowed), higher);
            candidates.resize(allowed);
        }
        std::ranges::sort(candidates,
                          [](const Candidate& left, const Candidate& right)
                          {
                              return left.tile.level != right.tile.level ? left.tile.level > right.tile.level : left.score > right.score;
                          });
        for (const Candidate& candidate : candidates)
        {
            start_load(candidate.tile.texture, candidate.tile.level, candidate.tile.x, candidate.tile.y, false, candidate.since);
        }
        // Prefetch: when every request found a load, the neighbors and children of tiles made resident on demand, as long
        // as their pool has free slots for them beyond its reserve (prefetching never evicts, nor takes the slots
        // keep_reserve() would evict for).
        if (!description.prefetch || candidates.size() < allowed)
        {
            return;
        }
        while (recent_count > 0 && !free_loads.empty())
        {
            recent_next = (recent_next + RECENT_TILES - 1) % RECENT_TILES;
            --recent_count;
            const RecentTile recent_tile = recent[recent_next];
            const Texture& texture = textures[recent_tile.tile.texture];
            if (!texture.live || texture.generation != recent_tile.generation || !is_resident(texture, recent_tile.tile.level, recent_tile.tile.x, recent_tile.tile.y))
            {
                continue;
            }
            const VirtualTileName& tile = recent_tile.tile;
            std::array<VirtualTileName, 8> around{};
            std::uint32_t count = 0;
            const auto add = [&](std::uint32_t at_level, std::int64_t x, std::int64_t y)
            {
                const VirtualTextureLevel& record = texture.level[at_level];
                if (x >= 0 && y >= 0 && x < record.tiles_x && y < record.tiles_y)
                {
                    around[count++] = VirtualTileName{.texture = tile.texture, .level = at_level, .x = static_cast<std::uint32_t>(x), .y = static_cast<std::uint32_t>(y)};
                }
            };
            add(tile.level, std::int64_t{tile.x} - 1, tile.y);
            add(tile.level, std::int64_t{tile.x} + 1, tile.y);
            add(tile.level, tile.x, std::int64_t{tile.y} - 1);
            add(tile.level, tile.x, std::int64_t{tile.y} + 1);
            if (tile.level > 0)
            {
                for (std::uint32_t child = 0; child < 4; ++child)
                {
                    add(tile.level - 1, std::int64_t{tile.x} * 2 + (child & 1U), std::int64_t{tile.y} * 2 + (child >> 1U));
                }
            }
            for (std::uint32_t at = 0; at < count && !free_loads.empty(); ++at)
            {
                const VirtualTileName& candidate = around[at];
                const Pool& pool = pools[texture.pool];
                const std::uint8_t flags = texture.tile_flags[tile_index(texture, candidate.level, candidate.x, candidate.y)];
                const std::uint32_t reserve = reserve_target(pool);
                if (pool.free_slots.size() <= std::size_t{pool.loads} + reserve || pool.resident + pool.loads + reserve >= pool.limit)
                {
                    return;
                }
                if (flags != 0 || is_resident(texture, candidate.level, candidate.x, candidate.y))
                {
                    continue;
                }
                start_load(candidate.texture, candidate.level, candidate.x, candidate.y, true, 0);
            }
        }
    }

    // --------------------------------------------------------------------------------------------- Uploads

    /// Copies the read tiles into pool slots, coarse levels first (a tile waits for its parent), within the budgets.
    void upload() noexcept
    {
        PROFILE_SCOPE("Assets: virtual texture uploads");
        for (Pool& pool : pools)
        {
            pool.exhausted = false;
        }
        std::ranges::sort(ready,
                          [this](std::uint32_t left, std::uint32_t right)
                          {
                              return loads[left].level != loads[right].level ? loads[left].level > loads[right].level : left < right;
                          });
        const std::uint64_t budget = description.upload_bytes_per_frame == 0 ? std::numeric_limits<std::uint64_t>::max() : description.upload_bytes_per_frame;
        std::uint64_t used = upload_used; // the update's earlier uploads count
        bool staging_left = true;
        std::size_t kept_count = 0;
        GpuSink& sink = *description.sink;
        for (const std::uint32_t index : ready)
        {
            Load& load = loads[index];
            Texture& texture = textures[load.texture];
            if (!texture.live || texture.generation != load.generation || is_resident(texture, load.level, load.x, load.y))
            {
                release_load(index);
                continue;
            }
            Pool& pool = pools[load.pool];
            if (!load.tail)
            {
                const std::uint32_t parent_x = ancestor_x(texture, load.x, load.level, load.level + 1);
                const std::uint32_t parent_y = ancestor_y(texture, load.y, load.level, load.level + 1);
                if (!is_resident(texture, load.level + 1, parent_x, parent_y))
                {
                    if ((texture.tile_flags[tile_index(texture, load.level + 1, parent_x, parent_y)] & TILE_LOADING) != 0)
                    {
                        ready[kept_count++] = index; // its parent is on its way
                    }
                    else
                    {
                        release_load(index); // requested again while wanted
                    }
                    continue;
                }
            }
            if (!staging_left || pool.exhausted || (used != 0 && used + pool.tile_bytes > budget))
            {
                ready[kept_count++] = index;
                continue;
            }
            const std::uint32_t slot = acquire_slot(pool);
            if (slot == NO_INDEX)
            {
                pool.exhausted = true;
                statistics.pool_exhausted = true;
                ready[kept_count++] = index;
                continue;
            }
            // The layers into the slot of each layer's texture array.
            const std::uint32_t per_layer = pool.description.slots_across * pool.description.slots_down;
            const GpuTextureRegion region{.layer = slot / per_layer,
                                          .x = (slot % pool.description.slots_across) * pool.stored,
                                          .y = (slot % per_layer) / pool.description.slots_across * pool.stored,
                                          .width = pool.stored,
                                          .height = pool.stored};
            bool copied = true;
            for (std::uint32_t layer = 0; layer < pool.layer_count && copied; ++layer)
            {
                const std::uint32_t alignment = std::max(16U, texture_format_block(pool.description.formats[layer]).bytes);
                const std::optional<StagingAllocation> staging = sink.allocate_staging(pool.layer_bytes[layer], alignment);
                if (!staging)
                {
                    copied = false;
                    break;
                }
                std::ranges::copy(std::span{load.texels}.subspan(pool.layer_offsets[layer], pool.layer_bytes[layer]), staging->bytes.begin());
                sink.copy_to_texture(*staging, pool.textures[layer], region);
            }
            if (!copied)
            {
                pool.free_slots.push_back(slot); // never mapped: free at once
                staging_left = false;
                ready[kept_count++] = index;
                continue;
            }
            install(load, slot);
            used += pool.tile_bytes;
            statistics.upload_bytes += pool.tile_bytes;
            release_load(index);
        }
        ready.resize(kept_count);
        statistics.uploads_waiting = static_cast<std::uint32_t>(ready.size());
        upload_used = used;
    }

    /// Makes load @p load's tile resident in @p slot.
    void install(const Load& load,
                 std::uint32_t slot) noexcept
    {
        Texture& texture = textures[load.texture];
        Pool& pool = pools[load.pool];
        // A prefetched tile that was asked for meanwhile counts as demanded: used now, at the newest end of the leaves.
        const std::uint64_t key = tile_key(load.texture, load.level, load.x, load.y);
        const Request* request = find_request(key);
        const bool demanded = !load.prefetch || request != nullptr;
        pool.slot_texture[slot] = load.texture;
        pool.slot_level[slot] = load.level;
        pool.slot_x[slot] = load.x;
        pool.slot_y[slot] = load.y;
        pool.slot_children[slot] = 0;
        pool.slot_used[slot] = demanded ? updates : 0;
        pool.slot_flags[slot] = static_cast<std::uint8_t>(SLOT_RESIDENT | (load.tail ? SLOT_PINNED : 0));
        ++pool.resident;
        ++texture.resident;
        if (load.tail)
        {
            ++pool.pinned;
        }
        else
        {
            const std::uint32_t parent = mirror[entry_index(texture, load.level + 1, ancestor_x(texture, load.x, load.level, load.level + 1),
                                                            ancestor_y(texture, load.y, load.level, load.level + 1))];
            const std::uint32_t parent_slot = virtual_page_slot(parent);
            ++pool.slot_children[parent_slot];
            leaf_unlink(pool, parent_slot);
            leaf_insert(pool, slot, demanded);
        }
        map_tile(texture, load.level, load.x, load.y, slot, load.tail);
        if (load.tail)
        {
            texture.tail_mapped = true;
            texture.tail_update = updates;
        }
        if (request != nullptr)
        {
            ++statistics.frames_to_resolve[std::min<std::uint64_t>(updates - request->since, VIRTUAL_TEXTURE_RESOLVE_BUCKETS - 1)];
            erase_request(key);
        }
        if (demanded && !load.tail)
        {
            recent[recent_next] = RecentTile{.tile = VirtualTileName{.texture = load.texture, .level = load.level, .x = load.x, .y = load.y}, .generation = load.generation};
            recent_next = (recent_next + 1) % RECENT_TILES;
            recent_count = std::min(recent_count + 1, RECENT_TILES);
        }
        ++statistics.tiles_uploaded;
        ++statistics.total_uploaded;
    }

    // --------------------------------------------------------------------------------------------- Residency

    void set_bias(std::uint32_t bias_now) noexcept
    {
        if (bias_now != bias)
        {
            bias = bias_now;
            write_word(HEADER_MIP_BIAS, bias);
        }
    }

    /// After VIRTUAL_TEXTURE_RELAX_FRAMES updates without pressure: the bias one lower, the pools an eighth larger.
    void relax() noexcept
    {
        bool shrunk = bias > 0;
        for (const Pool& pool : pools)
        {
            shrunk = shrunk || pool.limit < pool.capacity;
        }
        if (!shrunk || updates < last_pressure + VIRTUAL_TEXTURE_RELAX_FRAMES)
        {
            return;
        }
        last_pressure = updates;
        set_bias(bias > 0 ? bias - 1 : 0);
        for (Pool& pool : pools)
        {
            pool.limit = std::min(pool.capacity, pool.limit + std::max(1U, pool.capacity / 8));
        }
    }

    /// Slots of @p pool kept free or on their way: an update's loads, at most an eighth of the pool.
    [[nodiscard]] auto reserve_target(const Pool& pool) const noexcept -> std::uint32_t
    {
        return std::min(description.loads_per_frame, std::max(1U, pool.capacity / 8));
    }

    /// Keeps a few slots free or on their way (evicting tiles unused for VIRTUAL_TEXTURE_PROTECTED_FRAMES), so uploads find
    /// slots without waiting for the quarantine.
    void keep_reserve() noexcept
    {
        for (Pool& pool : pools)
        {
            const std::size_t target = reserve_target(pool);
            while (pool.free_slots.size() + pool.quarantine_count < target && evict_oldest(pool))
            {
            }
        }
    }

    void refresh_states() noexcept
    {
        const std::uint64_t through = flushed_everywhere();
        for (Texture& texture : textures)
        {
            if (texture.live && texture.state == VirtualTextureState::LOADING && texture.tail_mapped && texture.tail_update <= through)
            {
                texture.state = VirtualTextureState::READY;
            }
        }
    }

    void refresh_statistics() noexcept
    {
        statistics.resident_tiles = 0;
        statistics.capacity_tiles = 0;
        statistics.resident_bytes = 0;
        for (const Pool& pool : pools)
        {
            statistics.resident_tiles += pool.resident;
            statistics.capacity_tiles += pool.limit;
            statistics.resident_bytes += std::uint64_t{pool.resident} * pool.tile_bytes;
        }
        statistics.loads_in_flight = load_count - static_cast<std::uint32_t>(free_loads.size());
        statistics.requests = request_count;
        statistics.mip_bias = bias;
    }

    /// Waits for every job of the loads of texture @p texture (all with NO_INDEX): their completions are processed later.
    void finish_loads(std::uint32_t texture) noexcept
    {
        if (description.scheduler == nullptr)
        {
            return;
        }
        for (std::uint32_t index = 0; index < load_count; ++index)
        {
            Load& load = loads[index];
            if (load.in_use && (texture == NO_INDEX || load.texture == texture) && load.ticket.generation != 0)
            {
                try
                {
                    description.scheduler->finish(load.ticket);
                }
                catch (...)
                {
                    load.result = AssetErrorCode::DECODE_FAILED;
                }
                load.ticket = JobTicket{};
            }
        }
    }
};

// ================================================================================================= VirtualTextureProvider

VirtualTextureProvider::VirtualTextureProvider(VirtualTextureProviderDescription description)
    : m_state{std::make_unique<State>()}
{
    constexpr std::string_view OPERATION = "VirtualTextureProvider::VirtualTextureProvider";
    State& state = *m_state;
    if (description.filesystem == nullptr || description.sink == nullptr)
    {
        throw problem(OPERATION, "a provider needs a filesystem and a GPU sink", "give the VirtualFilesystem the packs are mounted in and the GpuSink");
    }
    if (description.pools.empty() || description.pools.size() > MAXIMUM_VIRTUAL_TEXTURE_POOLS)
    {
        throw problem(OPERATION, std::format("{} pools (1 to {})", description.pools.size(), MAXIMUM_VIRTUAL_TEXTURE_POOLS), "describe a pool per tile size and set of layer formats");
    }
    if (description.maximum_textures == 0 || description.maximum_textures > MAXIMUM_VIRTUAL_TEXTURES || description.page_table_entries == 0 ||
        description.loads_in_flight == 0 || description.loads_per_frame == 0 || description.feedback_capacity == 0 || description.request_capacity == 0 ||
        !(description.demand_decay > 0.0F && description.demand_decay <= 1.0F))
    {
        throw problem(OPERATION,
                      "maximum_textures (1 to 65536), page_table_entries, loads_in_flight, loads_per_frame, feedback_capacity and request_capacity must be "
                      "positive and demand_decay within (0, 1]",
                      "keep the defaults where unsure");
    }
    state.description = std::move(description);
    VirtualTextureProviderDescription& settings = state.description;
    GpuSink& sink = *settings.sink;
    state.copies = settings.frames_in_flight != 0 ? settings.frames_in_flight : std::max(1U, sink.capabilities().frames_in_flight);

    // The pools: slots, their lists, the bytes of a tile of each layer.
    state.pools.resize(settings.pools.size());
    for (std::size_t index = 0; index < settings.pools.size(); ++index)
    {
        const VirtualTexturePoolDescription& pool_description = settings.pools[index];
        Pool& pool = state.pools[index];
        pool.description = pool_description;
        const std::uint64_t capacity = std::uint64_t{pool_description.slots_across} * pool_description.slots_down * pool_description.array_layers;
        if (!valid_tile_size(pool_description.tile_size) || pool_description.formats.empty() || pool_description.formats.size() > MAXIMUM_VIRTUAL_TEXTURE_LAYERS ||
            capacity == 0 || capacity > std::uint64_t{VIRTUAL_PAGE_SLOT_MASK} + 1)
        {
            throw problem(OPERATION,
                          std::format("pool {}: tile size {}, {} layers, {} slots", index, pool_description.tile_size, pool_description.formats.size(), capacity),
                          "tile sizes are 64, 128 or 256; 1 to 4 layer formats; 1 to 2^24 slots");
        }
        pool.stored = pool_description.tile_size + 2 * VIRTUAL_TEXTURE_BORDER;
        pool.capacity = static_cast<std::uint32_t>(capacity);
        pool.limit = pool.capacity;
        pool.layer_count = static_cast<std::uint32_t>(pool_description.formats.size());
        for (std::uint32_t layer = 0; layer < pool.layer_count; ++layer)
        {
            const TextureFormat format = pool_description.formats[layer];
            const TextureFormatBlock block = texture_format_block(format);
            if (block.bytes == 0 || pool.stored % block.width != 0 || pool.stored % block.height != 0)
            {
                throw problem(OPERATION, std::format("pool {} layer {}: format {} cannot hold tiles", index, layer, format), "use a format of 1 × 1 or 4 × 4 blocks");
            }
            pool.layer_offsets[layer] = pool.tile_bytes;
            pool.layer_bytes[layer] = static_cast<std::uint32_t>(texture_level_bytes(format, pool.stored, pool.stored));
            pool.tile_bytes += pool.layer_bytes[layer];
        }
        state.texel_bytes = std::max(state.texel_bytes, pool.tile_bytes);
        pool.slot_texture.assign(pool.capacity, NO_INDEX);
        pool.slot_level.assign(pool.capacity, 0);
        pool.slot_x.assign(pool.capacity, 0);
        pool.slot_y.assign(pool.capacity, 0);
        pool.slot_children.assign(pool.capacity, 0);
        pool.slot_used.assign(pool.capacity, 0);
        pool.slot_flags.assign(pool.capacity, 0);
        pool.previous.assign(pool.capacity, NO_INDEX);
        pool.next.assign(pool.capacity, NO_INDEX);
        pool.quarantine.resize(pool.capacity);
        pool.free_slots.reserve(pool.capacity);
        for (std::uint32_t slot = pool.capacity; slot-- > 0;)
        {
            pool.free_slots.push_back(slot); // slot 0 taken first
        }
    }

    // The page-table buffer's words: header, pool records, texture records, entries.
    const std::uint64_t records_first = VIRTUAL_TEXTURE_TABLE_HEADER_WORDS + std::uint64_t{MAXIMUM_VIRTUAL_TEXTURE_POOLS} * VIRTUAL_TEXTURE_POOL_RECORD_WORDS;
    const std::uint64_t entries_first = records_first + std::uint64_t{settings.maximum_textures} * VIRTUAL_TEXTURE_RECORD_WORDS;
    const std::uint64_t words = entries_first + settings.page_table_entries;
    if (words > std::uint64_t{NO_INDEX} / 2)
    {
        throw problem(OPERATION, std::format("a page table of {} words", words), "lower page_table_entries or maximum_textures");
    }
    state.records_first = static_cast<std::uint32_t>(records_first);
    state.entries_first = static_cast<std::uint32_t>(entries_first);
    state.mirror.assign(static_cast<std::size_t>(words), 0);
    state.mirror[HEADER_TEXTURES] = settings.maximum_textures;
    state.mirror[HEADER_POOLS] = static_cast<std::uint32_t>(state.pools.size());
    state.mirror[HEADER_POOL_RECORDS] = VIRTUAL_TEXTURE_TABLE_HEADER_WORDS;
    state.mirror[HEADER_TEXTURE_RECORDS] = state.records_first;
    state.mirror[HEADER_ENTRIES] = state.entries_first;
    state.mirror[HEADER_MIP_BIAS] = 0;
    state.mirror[HEADER_COPIES] = state.copies;
    for (std::size_t index = 0; index < state.pools.size(); ++index)
    {
        const Pool& pool = state.pools[index];
        const std::uint32_t at = VIRTUAL_TEXTURE_TABLE_HEADER_WORDS + static_cast<std::uint32_t>(index) * VIRTUAL_TEXTURE_POOL_RECORD_WORDS;
        state.mirror[at + 0] = pool.description.slots_across;
        state.mirror[at + 1] = pool.description.slots_down;
        state.mirror[at + 2] = pool.description.array_layers;
        state.mirror[at + 3] = pool.stored;
        state.mirror[at + 4] = pool.description.tile_size;
        state.mirror[at + 5] = pool.layer_count;
        state.mirror[at + 6] = pool.description.slots_across * pool.stored;
        state.mirror[at + 7] = pool.description.slots_down * pool.stored;
    }

    // The rest of the state, sized now: updates allocate nothing once tables reached their largest runs.
    state.textures.resize(settings.maximum_textures);
    state.free_textures.reserve(settings.maximum_textures);
    for (std::uint32_t index = settings.maximum_textures; index-- > 0;)
    {
        state.free_textures.push_back(index); // index 0 taken first
    }
    state.retired_textures.reserve(settings.maximum_textures);
    state.free_ranges.reserve(std::size_t{settings.maximum_textures} + 1);
    state.free_ranges.push_back(Retired{.index = state.entries_first, .count = settings.page_table_entries});
    state.retired_ranges.reserve(settings.maximum_textures);
    state.dirty.resize(state.copies);
    for (std::vector<Run>& runs : state.dirty)
    {
        runs.reserve(1024);
    }
    state.dirty_overflow.assign(state.copies, 0);
    state.flushed_through.assign(state.copies, 0);
    state.merged.reserve(1024);
    state.kept.reserve(1024);
    const std::uint64_t request_cells = power_of_two_at_least(std::uint64_t{settings.request_capacity} * 2);
    state.requests.resize(static_cast<std::size_t>(request_cells));
    state.request_mask = request_cells - 1;
    const std::uint64_t feedback_cells = power_of_two_at_least(std::uint64_t{settings.feedback_capacity} * 2);
    state.feedback_keys.assign(static_cast<std::size_t>(feedback_cells), EMPTY_KEY);
    state.feedback_counts.assign(static_cast<std::size_t>(feedback_cells), 0);
    state.feedback_used.reserve(settings.feedback_capacity);
    state.feedback_mask = feedback_cells - 1;
    state.candidates.reserve(settings.request_capacity);
    state.expired.reserve(settings.request_capacity);
    state.load_count = settings.loads_in_flight;
    state.loads = std::make_unique<Load[]>(state.load_count);
    state.free_loads.reserve(state.load_count);
    for (std::uint32_t index = state.load_count; index-- > 0;)
    {
        state.loads[index].texels.resize(state.texel_bytes);
        state.free_loads.push_back(index);
    }
    state.ready.reserve(state.load_count);
    if (settings.scheduler != nullptr)
    {
        settings.scheduler->reserve(state.load_count);
    }
    state.mark(0, state.entries_first, true);

    // GPU objects: each pool's texture arrays, then the page-table copies.
    const std::string label = settings.name.empty() ? std::string{"virtual textures"} : settings.name;
    const auto release_made = [&]
    {
        for (const Pool& pool : state.pools)
        {
            for (const GpuTextureHandle texture : pool.textures)
            {
                if (texture)
                {
                    sink.destroy(texture);
                }
            }
        }
        for (const GpuBufferHandle table : state.tables)
        {
            sink.destroy(table);
        }
    };
    for (std::size_t index = 0; index < state.pools.size(); ++index)
    {
        Pool& pool = state.pools[index];
        for (std::uint32_t layer = 0; layer < pool.layer_count; ++layer)
        {
            const std::string name = std::format("{}: pool {} layer {}", label, index, layer);
            const auto texture = sink.create_texture(GpuTextureDescription{.width = pool.description.slots_across * pool.stored,
                                                                           .height = pool.description.slots_down * pool.stored,
                                                                           .layers = pool.description.array_layers,
                                                                           .format = pool.description.formats[layer],
                                                                           .flags = GpuTextureFlag::ARRAY,
                                                                           .name = name});
            if (!texture)
            {
                release_made();
                throw problem(OPERATION, std::format("pool {} layer {}: {}", index, layer, texture.error().message), "make the pool smaller, or give the sink more memory");
            }
            pool.textures[layer] = *texture;
            const std::uint32_t record = VIRTUAL_TEXTURE_TABLE_HEADER_WORDS + static_cast<std::uint32_t>(index) * VIRTUAL_TEXTURE_POOL_RECORD_WORDS;
            state.mirror[record + VIRTUAL_TEXTURE_POOL_RECORD_IMAGES_WORD + layer] = sink.shader_index(*texture);
        }
    }
    for (std::uint32_t copy = 0; copy < state.copies; ++copy)
    {
        const std::string name = std::format("{}: page table {}", label, copy);
        const auto table = sink.create_buffer(GpuBufferDescription{.size = std::uint64_t{words} * sizeof(std::uint32_t), .usage = GpuBufferUsage::STORAGE, .name = name});
        if (!table)
        {
            release_made();
            throw problem(OPERATION, std::format("page table {}: {}", copy, table.error().message), "lower page_table_entries, or give the sink more memory");
        }
        state.tables.push_back(*table);
    }
}

VirtualTextureProvider::~VirtualTextureProvider()
{
    State& state = *m_state;
    state.finish_loads(NO_INDEX);
    GpuSink& sink = *state.description.sink;
    for (const Pool& pool : state.pools)
    {
        for (std::uint32_t layer = 0; layer < pool.layer_count; ++layer)
        {
            sink.destroy(pool.textures[layer]);
        }
    }
    for (const GpuBufferHandle table : state.tables)
    {
        sink.destroy(table);
    }
}

auto
VirtualTextureProvider::add_texture(const VirtualTextureView& view) -> std::expected<VirtualTextureHandle, AssetError>
{
    State& state = *m_state;
    const auto refuse = [](AssetErrorCode code, std::string_view message) { return std::unexpected(AssetError{.code = code, .message = message}); };
    if (!view.valid())
    {
        return refuse(AssetErrorCode::CORRUPT, "the virtual texture's view is not valid");
    }
    std::uint32_t pool_index = NO_INDEX;
    for (std::uint32_t index = 0; index < state.pools.size() && pool_index == NO_INDEX; ++index)
    {
        const Pool& pool = state.pools[index];
        bool fits = pool.description.tile_size == view.tile_size() && pool.layer_count == view.layer_count();
        for (std::uint32_t layer = 0; fits && layer < pool.layer_count; ++layer)
        {
            fits = pool.description.formats[layer] == view.layer(layer).format;
        }
        pool_index = fits ? index : NO_INDEX;
    }
    if (pool_index == NO_INDEX)
    {
        return refuse(AssetErrorCode::WRONG_TYPE, "no pool holds tiles of the virtual texture's size and layer formats");
    }
    if (view.level_count() > MAXIMUM_VIRTUAL_TEXTURE_LEVELS)
    {
        return refuse(AssetErrorCode::LIMIT_EXCEEDED, "the virtual texture has more levels than a page-table record holds");
    }
    const std::optional<VirtualEntry> entry = state.description.filesystem->find(view.data());
    if (!entry)
    {
        return refuse(AssetErrorCode::NOT_FOUND, "the virtual texture's tile data is not in a mounted pack");
    }
    const std::optional<StoredRange> range = state.description.filesystem->stored_range(*entry);
    if (!range)
    {
        return refuse(AssetErrorCode::NOT_FOUND, "the virtual texture's tile data is not in a mounted pack");
    }
    if (entry->size != view.data_bytes() || range->end - range->first != view.data_bytes() || !state.description.filesystem->stored_uncompressed(*entry))
    {
        return refuse(AssetErrorCode::CORRUPT, "the virtual texture's tile data is compressed in its pack, or not of the size its head says");
    }
    if (range->mapped.empty() && range->alignment > VIRTUAL_TEXTURE_MAXIMUM_READ_ALIGNMENT)
    {
        return refuse(AssetErrorCode::LIMIT_EXCEEDED, "the pack's read alignment is larger than VIRTUAL_TEXTURE_MAXIMUM_READ_ALIGNMENT");
    }
    if (state.free_textures.empty())
    {
        return refuse(AssetErrorCode::LIMIT_EXCEEDED, "the provider streams maximum_textures textures");
    }
    const std::uint32_t base = state.take_range(view.tile_count());
    if (base == NO_INDEX)
    {
        return refuse(AssetErrorCode::LIMIT_EXCEEDED, "the page table has no room for the virtual texture's entries (page_table_entries)");
    }
    const std::uint32_t index = state.free_textures.back();
    Texture& texture = state.textures[index];
    try
    {
        texture.tile_flags.assign(view.tile_count(), 0);
    }
    catch (...)
    {
        state.give_range(base, view.tile_count());
        return refuse(AssetErrorCode::OUT_OF_MEMORY, "the virtual texture's tile flags could not be allocated");
    }
    state.free_textures.pop_back();
    texture.live = true;
    texture.generation = texture.generation >= MAXIMUM_HANDLE_GENERATION ? 1 : texture.generation + 1;
    texture.view = view;
    texture.pool = pool_index;
    texture.base = base;
    texture.tiles = view.tile_count();
    texture.levels = view.level_count();
    for (std::uint32_t level = 0; level < texture.levels; ++level)
    {
        texture.level[level] = view.level(level);
    }
    texture.range = *range;
    texture.state = VirtualTextureState::LOADING;
    texture.tail_mapped = false;
    texture.tail_update = 0;
    texture.tail_failures = 0;
    texture.tail_retry = 0;
    texture.resident = 0;
    texture.loads = 0;

    // Entries cleared and the record written in every copy.
    std::fill_n(state.mirror.begin() + base, texture.tiles, 0U);
    state.mark(base, texture.tiles, true);
    const std::uint32_t record = state.records_first + index * VIRTUAL_TEXTURE_RECORD_WORDS;
    std::array<std::uint32_t, VIRTUAL_TEXTURE_RECORD_WORDS> words{};
    words[0] = view.width();
    words[1] = view.height();
    words[2] = view.tile_size();
    words[3] = texture.levels;
    words[4] = pool_index;
    words[5] = static_cast<std::uint32_t>(view.address());
    words[6] = view.layer_count();
    words[7] = base;
    for (std::uint32_t level = 0; level < texture.levels; ++level)
    {
        words[VIRTUAL_TEXTURE_RECORD_LEVELS_WORD + level] = base + texture.level[level].first_tile;
    }
    std::ranges::copy(words, state.mirror.begin() + record);
    state.mark(record, VIRTUAL_TEXTURE_RECORD_WORDS, true);
    return VirtualTextureHandle::create(handle_key(), index, texture.generation);
}

void
VirtualTextureProvider::remove_texture(VirtualTextureHandle handle) noexcept
{
    State& state = *m_state;
    const std::uint32_t index = handle.index(handle_key());
    if (!handle || index >= state.textures.size() || !state.textures[index].live || state.textures[index].generation != handle.generation(handle_key()))
    {
        return;
    }
    Texture& texture = state.textures[index];
    state.finish_loads(index);
    // Its tiles evicted, children before parents (the finest levels first), its tail last.
    Pool& pool = state.pools[texture.pool];
    for (std::uint32_t level = 0; level < texture.levels; ++level)
    {
        for (std::uint32_t slot = 0; slot < pool.capacity; ++slot)
        {
            if (pool.slot_texture[slot] == index && pool.slot_level[slot] == level && (pool.slot_flags[slot] & SLOT_RESIDENT) != 0)
            {
                state.evict(pool, slot);
            }
        }
    }
    // Its requests, record and entries go; its index and entries are reused once every copy has the record cleared.
    state.expired.clear();
    for (const Request& request : state.requests)
    {
        if (request.key != EMPTY_KEY && key_tile(request.key).texture == index)
        {
            state.expired.push_back(request.key);
        }
    }
    for (const std::uint64_t key : state.expired)
    {
        state.erase_request(key);
    }
    const std::uint32_t record = state.records_first + index * VIRTUAL_TEXTURE_RECORD_WORDS;
    std::fill_n(state.mirror.begin() + record, VIRTUAL_TEXTURE_RECORD_WORDS, 0U);
    state.mark(record, VIRTUAL_TEXTURE_RECORD_WORDS, true);
    const std::uint64_t update = state.change_update();
    state.retired_textures.push_back(Retired{.index = index, .update = update});
    state.retired_ranges.push_back(Retired{.index = texture.base, .count = texture.tiles, .update = update});
    texture.live = false;
    texture.state = VirtualTextureState::LOADING;
    texture.tail_mapped = false;
    texture.view = VirtualTextureView{};
    texture.range = StoredRange{};
}

auto
VirtualTextureProvider::information(VirtualTextureHandle handle) const noexcept -> std::optional<VirtualTextureInformation>
{
    const State& state = *m_state;
    const std::uint32_t index = handle.index(handle_key());
    if (!handle || index >= state.textures.size() || !state.textures[index].live || state.textures[index].generation != handle.generation(handle_key()))
    {
        return std::nullopt;
    }
    const Texture& texture = state.textures[index];
    return VirtualTextureInformation{.index = index,
                                     .pool = texture.pool,
                                     .state = texture.state,
                                     .levels = texture.levels,
                                     .tiles = texture.tiles,
                                     .resident_tiles = texture.resident,
                                     .first_entry = texture.base};
}

auto
VirtualTextureProvider::state(VirtualTextureHandle texture) const noexcept -> VirtualTextureState
{
    const std::optional<VirtualTextureInformation> found = information(texture);
    return found ? found->state : VirtualTextureState::LOADING;
}

void
VirtualTextureProvider::submit_feedback(std::span<const VirtualTextureFeedback> feedback) noexcept
{
    State& state = *m_state;
    for (const VirtualTextureFeedback entry : feedback)
    {
        ++state.feedback_entries;
        const VirtualTileName tile = virtual_texture_feedback_tile(entry);
        const Texture& texture = state.textures[std::min<std::size_t>(tile.texture, state.textures.size() - 1)];
        if (tile.texture >= state.textures.size() || !texture.live || tile.level >= texture.levels || tile.x >= texture.level[tile.level].tiles_x ||
            tile.y >= texture.level[tile.level].tiles_y)
        {
            ++state.feedback_dropped;
            continue;
        }
        const std::uint64_t key = tile_key(tile.texture, tile.level, tile.x, tile.y);
        std::uint64_t cell = key_hash(key) & state.feedback_mask;
        while (state.feedback_keys[cell] != EMPTY_KEY && state.feedback_keys[cell] != key)
        {
            cell = (cell + 1) & state.feedback_mask;
        }
        if (state.feedback_keys[cell] == EMPTY_KEY)
        {
            if (state.feedback_used.size() >= state.description.feedback_capacity)
            {
                ++state.feedback_dropped;
                continue;
            }
            state.feedback_keys[cell] = key;
            state.feedback_used.push_back(static_cast<std::uint32_t>(cell)); // capacity: feedback_capacity
        }
        ++state.feedback_counts[cell];
    }
}

void
VirtualTextureProvider::update(std::uint64_t frame) noexcept
{
    PROFILE_SCOPE("Assets: virtual texture update");
    State& state = *m_state;
    GpuSink& sink = *state.description.sink;
    ++state.updates;
    state.in_update = true;
    VirtualTextureStatistics& statistics = state.statistics;
    statistics.hits = 0;
    statistics.misses = 0;
    statistics.loads_started = 0;
    statistics.prefetches_started = 0;
    statistics.tiles_loaded = 0;
    statistics.tiles_uploaded = 0;
    statistics.tiles_evicted = 0;
    statistics.load_failures = 0;
    statistics.upload_bytes = 0;
    statistics.page_table_bytes = 0;
    statistics.pool_exhausted = false;
    ++statistics.updates;
    sink.begin_frame(frame);

    state.release_retired();
    state.process_feedback();
    // The reads done since the last update are uploaded first, giving their loads back before new ones start (else a read
    // waiting for its upload holds its load, and only half the loads in flight start each update); reads done meanwhile
    // (on the caller, or quick jobs) are uploaded with what the update's budget has left.
    state.upload_used = 0;
    state.process_completions();
    state.upload();
    state.start_loads();
    state.process_completions();
    state.upload();
    state.relax();
    state.keep_reserve();
    state.current_copy = static_cast<std::uint32_t>(state.updates % state.copies);
    state.flush(state.current_copy);
    state.refresh_states();
    state.refresh_statistics();
    static_cast<void>(sink.submit());
    state.in_update = false;
}

auto
VirtualTextureProvider::current_page_table() const noexcept -> GpuBufferHandle
{
    return m_state->tables[m_state->current_copy];
}

auto
VirtualTextureProvider::page_table(std::uint32_t copy) const noexcept -> GpuBufferHandle
{
    return copy < m_state->tables.size() ? m_state->tables[copy] : GpuBufferHandle{};
}

auto
VirtualTextureProvider::copies() const noexcept -> std::uint32_t
{
    return m_state->copies;
}

auto
VirtualTextureProvider::page_table_bytes() const noexcept -> std::uint64_t
{
    return std::uint64_t{m_state->mirror.size()} * sizeof(std::uint32_t);
}

auto
VirtualTextureProvider::page_table_words() const noexcept -> std::span<const std::uint32_t>
{
    return m_state->mirror;
}

auto
VirtualTextureProvider::page(VirtualTextureHandle handle,
                             std::uint32_t level,
                             std::uint32_t x,
                             std::uint32_t y) const noexcept -> std::uint32_t
{
    const std::optional<VirtualTextureInformation> found = information(handle);
    if (!found || level >= found->levels)
    {
        return 0;
    }
    const Texture& texture = m_state->textures[found->index];
    if (x >= texture.level[level].tiles_x || y >= texture.level[level].tiles_y)
    {
        return 0;
    }
    return m_state->mirror[m_state->entry_index(texture, level, x, y)];
}

auto
VirtualTextureProvider::pool_count() const noexcept -> std::uint32_t
{
    return static_cast<std::uint32_t>(m_state->pools.size());
}

auto
VirtualTextureProvider::pool_texture(std::uint32_t pool,
                                     std::uint32_t layer) const noexcept -> GpuTextureHandle
{
    return pool < m_state->pools.size() && layer < m_state->pools[pool].layer_count ? m_state->pools[pool].textures[layer] : GpuTextureHandle{};
}

auto
VirtualTextureProvider::mip_bias() const noexcept -> std::uint32_t
{
    return m_state->bias;
}

auto
VirtualTextureProvider::statistics() const noexcept -> const VirtualTextureStatistics&
{
    return m_state->statistics;
}

auto
VirtualTextureProvider::residency_name() const noexcept -> std::string_view
{
    return m_state->description.name.empty() ? std::string_view{"virtual textures"} : std::string_view{m_state->description.name};
}

auto
VirtualTextureProvider::usage(MemoryTier tier) const noexcept -> std::uint64_t
{
    const State& state = *m_state;
    if (tier == MemoryTier::GPU)
    {
        std::uint64_t bytes = 0;
        for (const Pool& pool : state.pools)
        {
            bytes += std::uint64_t{pool.resident} * pool.tile_bytes;
        }
        return bytes;
    }
    std::uint64_t bytes = std::uint64_t{state.mirror.size()} * sizeof(std::uint32_t) + std::uint64_t{state.requests.size()} * sizeof(Request) +
                          std::uint64_t{state.feedback_keys.size()} * (sizeof(std::uint64_t) + sizeof(std::uint32_t)) + std::uint64_t{state.load_count} * state.texel_bytes;
    for (const Texture& texture : state.textures)
    {
        bytes += texture.tile_flags.capacity();
    }
    for (std::uint32_t index = 0; index < state.load_count; ++index)
    {
        bytes += state.loads[index].read.size();
    }
    return bytes;
}

auto
VirtualTextureProvider::shrink(MemoryTier tier,
                               std::uint64_t bytes,
                               ResidencyPressure pressure) noexcept -> std::uint64_t
{
    State& state = *m_state;
    if (tier != MemoryTier::GPU)
    {
        return 0;
    }
    // Least recently used tiles (unused for a few updates) from each pool in turn; then the pools kept at that size and,
    // under pressure, the mip bias raised (once per update).
    std::uint64_t freed = 0;
    bool progress = true;
    while (freed < bytes && progress)
    {
        progress = false;
        for (Pool& pool : state.pools)
        {
            if (freed < bytes && state.evict_oldest(pool))
            {
                freed += pool.tile_bytes;
                progress = true;
            }
        }
    }
    for (Pool& pool : state.pools)
    {
        pool.limit = std::min(pool.limit, std::max(pool.resident, pool.pinned + 1));
    }
    if (pressure != ResidencyPressure::NORMAL && state.bias_raised != state.updates)
    {
        state.bias_raised = state.updates;
        state.set_bias(std::min(state.bias + 1, MAXIMUM_VIRTUAL_TEXTURE_MIP_BIAS));
    }
    state.last_pressure = state.updates;
    state.refresh_statistics();
    return freed;
}

} // namespace gfx::assets
