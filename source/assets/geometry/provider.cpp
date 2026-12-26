/// @file provider.cpp
/// @brief GeometryPageProvider (see provider.cppm): one pool of slots with a leaf LRU list, a CPU copy of the page-table
///        buffer the copies converge to and the words each copy holds, per-copy lists of dirty words, an open-addressing table
///        of requests, load slots read on the job scheduler and handed back through an intrusive stack.

module;

#define GFX_PROFILE_CATEGORY ::gfx::profiler::ProfilerCategory::ASSETS
#include <gfx/profiler.hpp>

module gfx.assets.geometry;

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

/// No slot, load or geometry.
constexpr std::uint32_t NO_INDEX = 0xFFFFFFFFU;

/// An empty cell of the request and feedback tables.
constexpr std::uint64_t EMPTY_KEY = ~std::uint64_t{0};

/// Bytes of staging a run of page-table words or a part of a head is written through at a time.
constexpr std::uint64_t RUN_CHUNK_BYTES = 256U * 1024U;

/// Staging kept for a page table's required changes (header, records, clears, moved pages) beyond its budget of new entries.
constexpr std::uint64_t REQUIRED_TABLE_BYTES = 16U * 1024U;

/// Page-table words a run writes at most (one staging allocation: written whole or not at all).
constexpr std::size_t RUN_WORDS = RUN_CHUNK_BYTES / sizeof(std::uint32_t);

/// Dirty words a copy's list holds before the copy scans every word instead.
constexpr std::uint32_t DIRTY_CAPACITY = 1U << 16U;

/// Most copies of the page table (a dirty bit per copy in a byte).
constexpr std::uint32_t MAXIMUM_COPIES = 8;

/// A page's flags (a byte per page of a geometry): a read in flight, given up; failures in the high nibble.
constexpr std::uint8_t PAGE_LOADING = 1;
constexpr std::uint8_t PAGE_QUARANTINED = 2;
constexpr std::uint32_t PAGE_FAILURE_SHIFT = 4;

/// A slot's flags.
constexpr std::uint8_t SLOT_RESIDENT = 1;
constexpr std::uint8_t SLOT_PINNED = 2;
constexpr std::uint8_t SLOT_LEAF = 4;

/// Score of a request: demand × (1 + LEVEL_WEIGHT × level) × (1 + AGE_WEIGHT × min(age, AGE_LIMIT)).
constexpr float LEVEL_WEIGHT = 0.5F;
constexpr float AGE_WEIGHT = 0.05F;
constexpr std::uint64_t AGE_LIMIT = 60;

/// Pages a dependency walk collects at most (a requested page and the pages it needs that are missing).
constexpr std::uint32_t WALK_CAPACITY = 256;

/// The word of field @p field of @p record (the descriptions shaders' GLSL is written from).
[[nodiscard]] consteval auto
word_of(const GpuRecordLayout& record,
        std::string_view field) -> std::uint32_t
{
    return record.field(field).offset / 4U;
}

/// Header words of the page-table buffer (docs/asset-formats.md "Virtualized-geometry page tables").
constexpr std::uint32_t HEADER_GEOMETRIES = word_of(GEOMETRY_TABLE_HEADER_RECORD, "geometries");
constexpr std::uint32_t HEADER_RECORDS = word_of(GEOMETRY_TABLE_HEADER_RECORD, "records");
constexpr std::uint32_t HEADER_ENTRIES = word_of(GEOMETRY_TABLE_HEADER_RECORD, "entries");
constexpr std::uint32_t HEADER_SLOT_BYTES = word_of(GEOMETRY_TABLE_HEADER_RECORD, "slot_bytes");
constexpr std::uint32_t HEADER_SLOTS = word_of(GEOMETRY_TABLE_HEADER_RECORD, "slots");
constexpr std::uint32_t HEADER_POOL = word_of(GEOMETRY_TABLE_HEADER_RECORD, "pool");
constexpr std::uint32_t HEADER_LOD_SCALE = word_of(GEOMETRY_TABLE_HEADER_RECORD, "lod_scale");
constexpr std::uint32_t HEADER_LOD_BIAS = word_of(GEOMETRY_TABLE_HEADER_RECORD, "lod_bias");
constexpr std::uint32_t HEADER_COPIES = word_of(GEOMETRY_TABLE_HEADER_RECORD, "copies");

/// Words of a geometry's record (its flags last: written after the rest).
constexpr std::uint32_t RECORD_FIRST_ENTRY = word_of(GEOMETRY_TABLE_RECORD_RECORD, "first_entry");
constexpr std::uint32_t RECORD_PAGES = word_of(GEOMETRY_TABLE_RECORD_RECORD, "pages");
constexpr std::uint32_t RECORD_ROOT_PAGES = word_of(GEOMETRY_TABLE_RECORD_RECORD, "root_pages");
constexpr std::uint32_t RECORD_MESHES = word_of(GEOMETRY_TABLE_RECORD_RECORD, "meshes");
constexpr std::uint32_t RECORD_HEAD = word_of(GEOMETRY_TABLE_RECORD_RECORD, "head");
constexpr std::uint32_t RECORD_HEAD_BYTES = word_of(GEOMETRY_TABLE_RECORD_RECORD, "head_bytes");
constexpr std::uint32_t RECORD_PAGE_BYTES = word_of(GEOMETRY_TABLE_RECORD_RECORD, "page_bytes");
constexpr std::uint32_t RECORD_FLAGS = word_of(GEOMETRY_TABLE_RECORD_RECORD, "flags");
constexpr std::uint32_t RECORD_LIVE = GEOMETRY_RECORD_LIVE;
static_assert(RECORD_FLAGS == GEOMETRY_RECORD_WORDS - 1, "the flags word is written last: it must be the record's last");

/// The key of a page in the request and feedback tables.
[[nodiscard]] constexpr auto
page_key(std::uint32_t geometry,
         std::uint32_t page) noexcept -> std::uint64_t
{
    return (std::uint64_t{geometry} << 32U) | page;
}

/// The cell a key starts its probe at (a 64-bit finalizer).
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

/// A slot, geometry index or entry range waiting until every copy was written after @p update.
struct Retired
{
    std::uint32_t index = 0;
    std::uint32_t count = 0;
    std::uint64_t update = 0;
    GpuBufferHandle head{};
};

/// A change of a page-table word decided by a copy's flush: written, or undone when staging ran out first.
struct Change
{
    std::uint32_t word = 0;
    std::uint32_t old_value = 0;
    std::uint32_t new_value = 0;
    bool required = false;
};

/// A geometry added to the provider.
struct Geometry
{
    bool live = false;
    std::uint32_t generation = 0;
    GeometryView view{};
    std::uint32_t base = 0;
    std::uint32_t pages = 0;
    std::uint32_t root_pages = 0;
    StoredRange range{};
    GpuBufferHandle head{};
    std::uint64_t head_uploaded = 0;
    bool head_done = false;
    std::uint64_t head_update = 0;
    std::uint32_t roots_resident = 0;
    std::uint64_t roots_update = 0;
    GeometryState state = GeometryState::LOADING;
    std::vector<std::uint8_t> page_flags{};
    std::vector<std::uint32_t> page_retry{};
    std::vector<std::uint32_t> page_mark{};
    std::uint32_t resident = 0;
    std::uint32_t loads = 0;
    std::uint32_t quarantined = 0;
};

/// A page wanted and not resident.
struct Request
{
    std::uint64_t key = EMPTY_KEY;
    float demand = 0.0F;
    std::uint64_t seen = 0;  // update of its last feedback
    std::uint64_t since = 0; // update it was first wanted
};

/// A request chosen for loading this update.
struct Candidate
{
    float score = 0.0F;
    std::uint32_t geometry = 0;
    std::uint32_t page = 0;
    std::uint64_t since = 0;
};

/// A page being read (or read and waiting for its upload).
struct Load
{
    bool in_use = false;
    std::uint32_t geometry = NO_INDEX;
    std::uint32_t generation = 0;
    std::uint32_t page = 0;
    bool root = false;
    std::uint64_t since = 0;
    GeometryView view{};
    StoredRange range{};
    IoBackend* io = nullptr;
    JobTicket ticket{};
    std::atomic<std::uint8_t> handoff{0};
    std::atomic<std::uint32_t> link{NO_INDEX};
    AssetErrorCode result = AssetErrorCode::NONE;
    std::uint32_t decoded_bytes = 0;
    AlignedBuffer read{};
    std::vector<std::byte> decoded{};
    std::vector<std::byte> scratch{};
};

[[nodiscard]] auto
problem(std::string_view operation,
        std::string problem,
        std::string suggestion) -> AssetManagerError
{
    return AssetManagerError({.subsystem = AssetSubsystem::GEOMETRY,
                              .operation = std::string{operation},
                              .problems = {std::move(problem)},
                              .suggestion = std::move(suggestion)});
}

} // namespace

// ================================================================================================= Free functions

auto
append_geometry_feedback(const GeometryView& view,
                         std::uint32_t geometry,
                         std::span<const std::uint32_t> groups,
                         std::vector<GeometryFeedback>& feedback) noexcept -> void
{
    const std::size_t first = feedback.size();
    for (const std::uint32_t group : groups)
    {
        if (group < view.group_count())
        {
            feedback.push_back(GeometryFeedback{.geometry = geometry, .page = view.group(group).page});
        }
    }
    const auto added = std::ranges::subrange(feedback.begin() + static_cast<std::ptrdiff_t>(first), feedback.end());
    std::ranges::sort(added, {}, &GeometryFeedback::page);
    const auto duplicates = std::ranges::unique(added, {}, &GeometryFeedback::page);
    feedback.erase(duplicates.begin(), duplicates.end());
}

auto
geometry_page_residency(std::span<const std::uint32_t> table,
                        std::uint32_t geometry,
                        std::span<std::uint64_t> resident) noexcept -> bool
{
    if (table.size() < GEOMETRY_TABLE_HEADER_WORDS || geometry >= table[HEADER_GEOMETRIES])
    {
        return false;
    }
    const std::uint64_t record = std::uint64_t{table[HEADER_RECORDS]} + std::uint64_t{geometry} * GEOMETRY_RECORD_WORDS;
    if (record + GEOMETRY_RECORD_WORDS > table.size() || (table[record + RECORD_FLAGS] & RECORD_LIVE) == 0)
    {
        return false;
    }
    const std::uint32_t first = table[record + RECORD_FIRST_ENTRY];
    const std::uint32_t pages = table[record + RECORD_PAGES];
    if (std::uint64_t{first} + pages > table.size() || resident.size() < (std::uint64_t{pages} + 63) / 64)
    {
        return false;
    }
    std::ranges::fill(resident, 0);
    for (std::uint32_t page = 0; page < pages; ++page)
    {
        if (geometry_page_valid(table[first + page]))
        {
            resident[page / 64] |= std::uint64_t{1} << (page % 64);
        }
    }
    return true;
}

auto
geometry_lod_scale_factor(std::span<const std::uint32_t> table) noexcept -> float
{
    return table.size() < GEOMETRY_TABLE_HEADER_WORDS ? 1.0F : std::bit_cast<float>(table[HEADER_LOD_SCALE]);
}

// ================================================================================================= State

struct GeometryPageProvider::State
{
    GeometryPageProviderDescription description{};
    std::uint32_t copies = 1;
    std::vector<Geometry> geometries{};
    std::vector<std::uint32_t> free_geometries{};
    std::vector<Retired> retired_geometries{};
    std::vector<Retired> free_ranges{}; // sorted by offset
    std::vector<Retired> retired_ranges{};
    std::vector<std::uint32_t> entry_owner{}; // the geometry each entry belongs to (NO_INDEX: none)

    // Page table: the words copies converge to, what each copy holds, which words each copy has yet to write.
    std::vector<std::uint32_t> mirror{};
    std::uint32_t records_first = 0;
    std::uint32_t entries_first = 0;
    std::vector<GpuBufferHandle> tables{};
    std::vector<std::vector<std::uint32_t>> shadow{};
    std::vector<std::uint8_t> dirty_mask{};
    std::vector<std::vector<std::uint32_t>> dirty{};
    std::vector<std::uint8_t> dirty_full{};
    std::vector<std::uint8_t> unknown{};
    std::vector<std::uint64_t> flushed_through{};
    std::vector<std::uint32_t> candidates{};
    std::vector<Change> header_changes{};
    std::vector<Change> clear_changes{};
    std::vector<Change> set_changes{};
    std::uint64_t updates = 0;
    bool in_update = false;
    std::uint32_t current_copy = 0;

    // Pool.
    GpuBufferHandle pool{};
    std::uint32_t capacity = 0;
    std::uint32_t limit = 0;
    std::uint32_t resident = 0;
    std::uint32_t pinned = 0;
    std::vector<std::uint32_t> slot_geometry{};
    std::vector<std::uint32_t> slot_page{};
    std::vector<std::uint32_t> slot_dependents{};
    std::vector<std::uint64_t> slot_used{};
    std::uint64_t upload_used = 0; ///< Page and head bytes this update's uploads used (update() calls upload() twice).
    std::vector<std::uint8_t> slot_flags{};
    std::vector<std::uint32_t> previous{};
    std::vector<std::uint32_t> next{};
    std::uint32_t oldest = NO_INDEX;
    std::uint32_t newest = NO_INDEX;
    std::vector<std::uint32_t> free_slots{};
    std::vector<Retired> quarantine{}; // a ring of capacity entries
    std::size_t quarantine_head = 0;
    std::size_t quarantine_count = 0;
    bool exhausted = false;

    // Requests, feedback, loads.
    std::vector<Request> requests{};
    std::uint64_t request_mask = 0;
    std::uint32_t request_count = 0;
    std::vector<std::uint64_t> feedback_keys{};
    std::vector<std::uint32_t> feedback_counts{};
    std::vector<std::uint32_t> feedback_used{};
    std::uint64_t feedback_mask = 0;
    std::uint32_t feedback_entries = 0;
    std::uint32_t feedback_dropped = 0;
    std::vector<Candidate> chosen{};
    std::vector<std::uint64_t> expired{};
    std::unique_ptr<Load[]> loads{};
    std::uint32_t load_count = 0;
    std::vector<std::uint32_t> free_loads{};
    IndexStack completions{};
    std::vector<std::uint32_t> ready{};
    std::array<std::uint32_t, WALK_CAPACITY> walk_stack{};
    std::array<std::uint32_t, WALK_CAPACITY> walk_pages{};
    std::uint32_t walk_epoch = 0;
    std::uint32_t scratch_needed = 0;  // the largest scratch a geometry's pages need
    std::uint64_t read_needed = 0;     // the largest read buffer an unbuffered geometry's pages need

    // Residency.
    std::uint32_t bias = 0;
    std::uint64_t bias_raised = NO_INDEX;
    std::uint64_t last_pressure = 0;
    std::uint64_t head_bytes = 0;
    GeometryStreamingStatistics statistics{};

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

    /// Marks @p word to be written into every copy at its next turn (a list that is full makes its copy scan every word).
    void touch_word(std::uint32_t word) noexcept
    {
        for (std::uint32_t copy = 0; copy < copies; ++copy)
        {
            const auto bit = static_cast<std::uint8_t>(1U << copy);
            if (unknown[copy] != 0 || dirty_full[copy] != 0 || (dirty_mask[word] & bit) != 0)
            {
                continue;
            }
            std::vector<std::uint32_t>& list = dirty[copy];
            if (list.size() == list.capacity())
            {
                dirty_full[copy] = 1;
                continue;
            }
            list.push_back(word);
            dirty_mask[word] = static_cast<std::uint8_t>(dirty_mask[word] | bit);
        }
    }

    void set_word(std::uint32_t word,
                  std::uint32_t value) noexcept
    {
        if (mirror[word] != value)
        {
            mirror[word] = value;
            touch_word(word);
        }
    }

    /// The geometry and page of entry word @p word (geometry NO_INDEX when it belongs to none).
    [[nodiscard]] auto entry_page(std::uint32_t word) const noexcept -> std::pair<std::uint32_t, std::uint32_t>
    {
        const std::uint32_t owner = entry_owner[word - entries_first];
        return {owner, owner == NO_INDEX ? 0U : word - geometries[owner].base};
    }

    /// Whether every page entry word @p word's page depends on is valid in @p words (a copy's, as decided so far).
    [[nodiscard]] auto dependencies_valid(std::span<const std::uint32_t> words,
                                          std::uint32_t word) const noexcept -> bool
    {
        const auto [owner, page] = entry_page(word);
        if (owner == NO_INDEX)
        {
            return false;
        }
        const Geometry& geometry = geometries[owner];
        const GeometryPage record = geometry.view.page(page);
        for (std::uint32_t entry = record.first_dependency; entry < record.first_dependency + record.dependency_count; ++entry)
        {
            if (!geometry_page_valid(words[geometry.base + geometry.view.dependency(entry)]))
            {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] auto is_root_entry(std::uint32_t word) const noexcept -> bool
    {
        const auto [owner, page] = entry_page(word);
        return owner != NO_INDEX && page < geometries[owner].root_pages;
    }

    /// Writes words [@p first, @p first + @p count) of copy @p copy's words (at most RUN_WORDS) through one staging allocation:
    /// false when staging ran out (nothing written).
    auto write_run(std::uint32_t copy,
                   std::uint32_t first,
                   std::uint32_t count) noexcept -> bool
    {
        GpuSink& sink = *description.sink;
        const std::optional<StagingAllocation> staging = sink.allocate_staging(std::uint64_t{count} * sizeof(std::uint32_t), 16);
        if (!staging)
        {
            return false;
        }
        std::ranges::copy(std::as_bytes(std::span{shadow[copy]}.subspan(first, count)), staging->bytes.begin());
        sink.copy_to_buffer(*staging, tables[copy], std::uint64_t{first} * sizeof(std::uint32_t));
        statistics.page_table_bytes += std::uint64_t{count} * sizeof(std::uint32_t);
        return true;
    }

    /// Writes @p changes into copy @p copy in the order given, in runs of neighboring words (each run one staging allocation,
    /// written whole or not at all): the number of changes written (the first ones).
    auto write_changes(std::uint32_t copy,
                       std::span<const Change> changes) noexcept -> std::size_t
    {
        std::size_t done = 0;
        while (done < changes.size())
        {
            // A run: changes whose words follow each other upwards, or downwards.
            std::size_t end = done + 1;
            if (end < changes.size() && changes[end].word + 1 == changes[done].word)
            {
                while (end < changes.size() && end - done < RUN_WORDS && changes[end].word + 1 == changes[end - 1].word)
                {
                    ++end;
                }
            }
            else
            {
                while (end < changes.size() && end - done < RUN_WORDS && changes[end].word == changes[end - 1].word + 1)
                {
                    ++end;
                }
            }
            const std::uint32_t first = std::min(changes[done].word, changes[end - 1].word);
            if (!write_run(copy, first, static_cast<std::uint32_t>(end - done)))
            {
                return done;
            }
            done = end;
        }
        return done;
    }

    /// The first write of copy @p copy: every word (the buffer's contents are unknown), every resident page (the mirror is
    /// closed under dependencies). Retried whole at the copy's next turn when staging runs out.
    void flush_whole(std::uint32_t copy) noexcept
    {
        std::vector<std::uint32_t>& words = shadow[copy];
        std::ranges::copy(mirror, words.begin());
        for (std::uint32_t first = 0; first < words.size(); first += RUN_WORDS)
        {
            if (!write_run(copy, first, static_cast<std::uint32_t>(std::min<std::size_t>(RUN_WORDS, words.size() - first))))
            {
                return;
            }
        }
        unknown[copy] = 0;
        dirty_full[copy] = 0;
        const auto bit = static_cast<std::uint8_t>(1U << copy);
        for (const std::uint32_t word : dirty[copy])
        {
            dirty_mask[word] = static_cast<std::uint8_t>(dirty_mask[word] & ~bit);
        }
        dirty[copy].clear();
        flushed_through[copy] = updates;
    }

    /// Decides the change of header or record word @p word in copy @p copy's @p words: false when the list is full.
    auto consider_header(std::span<std::uint32_t> words,
                         std::uint32_t word) noexcept -> bool
    {
        if (mirror[word] == words[word])
        {
            return true;
        }
        if (header_changes.size() == header_changes.capacity())
        {
            return false;
        }
        header_changes.push_back(Change{.word = word, .old_value = words[word], .new_value = mirror[word], .required = true});
        words[word] = mirror[word];
        return true;
    }

    /// Decides whether entry @p word is cleared in @p words (the copy names a slot the mirror no longer does): false when the
    /// list is full.
    auto consider_clear(std::span<std::uint32_t> words,
                        std::uint32_t word) noexcept -> bool
    {
        if (!geometry_page_valid(words[word]) || geometry_page_valid(mirror[word]))
        {
            return true;
        }
        if (clear_changes.size() == clear_changes.capacity())
        {
            return false;
        }
        clear_changes.push_back(Change{.word = word, .old_value = words[word], .new_value = 0, .required = true});
        words[word] = 0;
        return true;
    }

    /// Decides whether entry @p word is set in @p words to the slot the mirror names: once every page it depends on is valid
    /// in @p words; root pages and pages moved to another slot always (required), new pages within @p spent of the budget.
    /// False when the list is full.
    auto consider_set(std::span<std::uint32_t> words,
                      std::uint32_t word,
                      std::uint64_t& spent,
                      std::uint64_t budget,
                      bool& complete) noexcept -> bool
    {
        const std::uint32_t wanted = mirror[word];
        if (!geometry_page_valid(wanted) || wanted == words[word])
        {
            return true;
        }
        const bool required = geometry_page_valid(words[word]) || is_root_entry(word);
        if (!dependencies_valid(words, word))
        {
            complete = complete && !required;
            return true; // at a later turn, once the pages it needs are there
        }
        if (!required && spent + sizeof(std::uint32_t) > budget)
        {
            return true;
        }
        if (set_changes.size() == set_changes.capacity())
        {
            return false;
        }
        set_changes.push_back(Change{.word = word, .old_value = words[word], .new_value = wanted, .required = required});
        words[word] = wanted;
        spent += required ? 0 : sizeof(std::uint32_t);
        return true;
    }

    /// Writes copy @p copy's changes: header and records (a record's flags last: a prefix never shows a live record with
    /// missing fields), entries cleared from the finest page down, entries set from the coarsest page up (a page only once
    /// the copy holds every page it depends on; new pages within the budget, root pages and pages moved to another slot
    /// always). Every prefix of that order keeps each page the copy holds with the pages it depends on, so when staging runs
    /// out the rest is undone (kept for the copy's next turn) and the copy stays usable. The words come from the copy's dirty
    /// list, or (when it overflowed) a scan of every word gathering each kind in that order, at most a list's capacity. The
    /// copy counts as written through this update when every required change was written.
    void flush(std::uint32_t copy) noexcept
    {
        PROFILE_SCOPE("Assets: geometry page table");
        if (unknown[copy] != 0)
        {
            flush_whole(copy);
            return;
        }
        const auto bit = static_cast<std::uint8_t>(1U << copy);
        std::span<std::uint32_t> words{shadow[copy]};
        const auto size = static_cast<std::uint32_t>(mirror.size());
        const bool scan = dirty_full[copy] != 0;
        header_changes.clear();
        clear_changes.clear();
        set_changes.clear();
        bool gathered = true;
        bool complete = true;
        const std::uint64_t budget = description.page_table_bytes_per_frame == 0 ? std::numeric_limits<std::uint64_t>::max() : description.page_table_bytes_per_frame;
        std::uint64_t spent = 0;

        // Decisions, applied to the copy's words as made (undone below for changes not written).
        if (scan)
        {
            for (std::uint32_t word = 0; word < entries_first && gathered; ++word)
            {
                gathered = consider_header(words, word);
            }
            for (std::uint32_t word = size; word-- > entries_first && gathered;)
            {
                gathered = consider_clear(words, word);
            }
            for (std::uint32_t word = entries_first; word < size && gathered; ++word)
            {
                gathered = consider_set(words, word, spent, budget, complete);
            }
        }
        else
        {
            candidates.clear();
            candidates.insert(candidates.end(), dirty[copy].begin(), dirty[copy].end()); // capacity: DIRTY_CAPACITY
            std::ranges::sort(candidates);
            const auto entries = std::ranges::lower_bound(candidates, entries_first);
            for (auto word = candidates.begin(); word != entries; ++word)
            {
                static_cast<void>(consider_header(words, *word)); // capacity: DIRTY_CAPACITY
            }
            for (auto word = candidates.end(); word != entries;)
            {
                static_cast<void>(consider_clear(words, *--word));
            }
            for (auto word = entries; word != candidates.end(); ++word)
            {
                static_cast<void>(consider_set(words, *word, spent, budget, complete));
            }
        }
        complete = complete && gathered;

        // Written in that order; what staging cannot hold is undone, last first.
        bool staging_left = true;
        for (const std::span<const Change> changes : {std::span<const Change>{header_changes}, std::span<const Change>{clear_changes}, std::span<const Change>{set_changes}})
        {
            const std::size_t written = staging_left ? write_changes(copy, changes) : 0;
            if (written < changes.size())
            {
                staging_left = false;
                for (std::size_t index = changes.size(); index-- > written;)
                {
                    words[changes[index].word] = changes[index].old_value;
                    complete = complete && !changes[index].required;
                }
                statistics.page_table_deferred += static_cast<std::uint32_t>(changes.size() - written);
                statistics.total_page_table_deferred += changes.size() - written;
            }
        }

        // Words the copy now holds as the mirror says leave its list; the others stay for its next turn.
        std::vector<std::uint32_t>& list = dirty[copy];
        if (scan)
        {
            if (gathered)
            {
                dirty_full[copy] = 0;
                for (std::uint8_t& mask : dirty_mask)
                {
                    mask = static_cast<std::uint8_t>(mask & ~bit);
                }
                list.clear();
                for (std::uint32_t word = 0; word < size; ++word)
                {
                    if (words[word] != mirror[word])
                    {
                        touch_copy(copy, word);
                    }
                }
            }
        }
        else
        {
            list.clear();
            for (const std::uint32_t word : candidates)
            {
                dirty_mask[word] = static_cast<std::uint8_t>(dirty_mask[word] & ~bit);
                if (words[word] != mirror[word])
                {
                    touch_copy(copy, word);
                }
            }
        }
        if (complete)
        {
            flushed_through[copy] = updates;
        }
    }

    /// Marks @p word dirty for copy @p copy only.
    void touch_copy(std::uint32_t copy,
                    std::uint32_t word) noexcept
    {
        const auto bit = static_cast<std::uint8_t>(1U << copy);
        if (dirty_full[copy] != 0 || (dirty_mask[word] & bit) != 0)
        {
            return;
        }
        std::vector<std::uint32_t>& list = dirty[copy];
        if (list.size() == list.capacity())
        {
            dirty_full[copy] = 1;
            return;
        }
        list.push_back(word);
        dirty_mask[word] = static_cast<std::uint8_t>(dirty_mask[word] | bit);
    }

    // --------------------------------------------------------------------------------------------- Pages

    [[nodiscard]] auto is_resident(const Geometry& geometry,
                                   std::uint32_t page) const noexcept -> bool
    {
        return geometry_page_valid(mirror[geometry.base + page]);
    }

    [[nodiscard]] auto slot_of(const Geometry& geometry,
                               std::uint32_t page) const noexcept -> std::uint32_t
    {
        return geometry_page_slot(mirror[geometry.base + page]);
    }

    /// Whether every page @p page depends on is resident.
    [[nodiscard]] auto dependencies_resident(const Geometry& geometry,
                                             std::uint32_t page) const noexcept -> bool
    {
        const GeometryPage record = geometry.view.page(page);
        for (std::uint32_t entry = record.first_dependency; entry < record.first_dependency + record.dependency_count; ++entry)
        {
            if (!is_resident(geometry, geometry.view.dependency(entry)))
            {
                return false;
            }
        }
        return true;
    }

    /// Whether a page @p page depends on, or it, is being read.
    [[nodiscard]] auto dependency_loading(const Geometry& geometry,
                                          std::uint32_t page) const noexcept -> bool
    {
        const GeometryPage record = geometry.view.page(page);
        for (std::uint32_t entry = record.first_dependency; entry < record.first_dependency + record.dependency_count; ++entry)
        {
            if ((geometry.page_flags[geometry.view.dependency(entry)] & PAGE_LOADING) != 0)
            {
                return true;
            }
        }
        return false;
    }

    /// The pages @p page needs that are not resident, @p page included when it is not, in increasing order (into
    /// walk_pages; their count): or NO_INDEX when one of them was given up (the page is blocked).
    auto missing_pages(Geometry& geometry,
                       std::uint32_t page) noexcept -> std::uint32_t
    {
        if (++walk_epoch == 0)
        {
            for (Geometry& each : geometries)
            {
                std::ranges::fill(each.page_mark, 0U);
            }
            walk_epoch = 1;
        }
        std::uint32_t stack_size = 0;
        std::uint32_t found = 0;
        walk_stack[stack_size++] = page;
        geometry.page_mark[page] = walk_epoch;
        while (stack_size > 0)
        {
            const std::uint32_t current = walk_stack[--stack_size];
            if ((geometry.page_flags[current] & PAGE_QUARANTINED) != 0)
            {
                return NO_INDEX;
            }
            if (is_resident(geometry, current))
            {
                continue; // what it depends on is resident too
            }
            if (found < WALK_CAPACITY)
            {
                walk_pages[found++] = current;
            }
            const GeometryPage record = geometry.view.page(current);
            for (std::uint32_t entry = record.first_dependency; entry < record.first_dependency + record.dependency_count; ++entry)
            {
                const std::uint32_t dependency = geometry.view.dependency(entry);
                if (geometry.page_mark[dependency] != walk_epoch && stack_size < WALK_CAPACITY)
                {
                    geometry.page_mark[dependency] = walk_epoch;
                    walk_stack[stack_size++] = dependency;
                }
            }
        }
        std::ranges::sort(std::span{walk_pages}.first(found));
        return found;
    }

    // --------------------------------------------------------------------------------------------- Slots

    void leaf_unlink(std::uint32_t slot) noexcept
    {
        if ((slot_flags[slot] & SLOT_LEAF) == 0)
        {
            return;
        }
        const std::uint32_t before = previous[slot];
        const std::uint32_t after = next[slot];
        (before == NO_INDEX ? oldest : next[before]) = after;
        (after == NO_INDEX ? newest : previous[after]) = before;
        previous[slot] = NO_INDEX;
        next[slot] = NO_INDEX;
        slot_flags[slot] = static_cast<std::uint8_t>(slot_flags[slot] & ~SLOT_LEAF);
    }

    /// Puts @p slot in the leaf list: at the newest end, or the oldest (evicted first).
    void leaf_insert(std::uint32_t slot,
                     bool at_newest) noexcept
    {
        if ((slot_flags[slot] & (SLOT_LEAF | SLOT_PINNED)) != 0)
        {
            return;
        }
        slot_flags[slot] = static_cast<std::uint8_t>(slot_flags[slot] | SLOT_LEAF);
        if (at_newest)
        {
            previous[slot] = newest;
            next[slot] = NO_INDEX;
            (newest == NO_INDEX ? oldest : next[newest]) = slot;
            newest = slot;
        }
        else
        {
            next[slot] = oldest;
            previous[slot] = NO_INDEX;
            (oldest == NO_INDEX ? newest : previous[oldest]) = slot;
            oldest = slot;
        }
    }

    /// Marks the page in @p slot used now.
    void touch(std::uint32_t slot) noexcept
    {
        slot_used[slot] = updates;
        if ((slot_flags[slot] & SLOT_LEAF) != 0 && newest != slot)
        {
            leaf_unlink(slot);
            leaf_insert(slot, true);
        }
    }

    /// Evicts the page in @p slot (no resident page depends on it): its entry cleared, the slot in quarantine.
    void evict(std::uint32_t slot) noexcept
    {
        leaf_unlink(slot);
        Geometry& geometry = geometries[slot_geometry[slot]];
        const std::uint32_t page = slot_page[slot];
        const GeometryPage record = geometry.view.page(page);
        for (std::uint32_t entry = record.first_dependency; entry < record.first_dependency + record.dependency_count; ++entry)
        {
            const std::uint32_t dependency = geometry.view.dependency(entry);
            if (!is_resident(geometry, dependency))
            {
                continue;
            }
            const std::uint32_t dependency_slot = slot_of(geometry, dependency);
            if (slot_dependents[dependency_slot] > 0 && --slot_dependents[dependency_slot] == 0)
            {
                leaf_insert(dependency_slot, slot_used[dependency_slot] + GEOMETRY_PROTECTED_FRAMES > updates);
            }
        }
        if ((slot_flags[slot] & SLOT_PINNED) != 0)
        {
            --pinned;
            --geometry.roots_resident;
        }
        set_word(geometry.base + page, 0);
        slot_flags[slot] = 0;
        slot_geometry[slot] = NO_INDEX;
        slot_dependents[slot] = 0;
        --resident;
        --geometry.resident;
        quarantine[(quarantine_head + quarantine_count) % quarantine.size()] = Retired{.index = slot, .update = change_update()};
        ++quarantine_count;
        ++statistics.pages_evicted;
        ++statistics.total_evicted;
    }

    /// Evicts the least recently used leaf not used within GEOMETRY_PROTECTED_FRAMES: false when there is none.
    auto evict_oldest() noexcept -> bool
    {
        const std::uint32_t slot = oldest;
        if (slot == NO_INDEX || slot_used[slot] + GEOMETRY_PROTECTED_FRAMES > updates)
        {
            return false;
        }
        evict(slot);
        return true;
    }

    /// A free slot within the limit (evicting when at it; root pages may go past it), or NO_INDEX.
    auto acquire_slot(bool root) noexcept -> std::uint32_t
    {
        while (!root && resident >= limit)
        {
            if (!evict_oldest())
            {
                return NO_INDEX;
            }
        }
        if (free_slots.empty() && !evict_oldest())
        {
            return NO_INDEX;
        }
        if (free_slots.empty())
        {
            return NO_INDEX; // evicted into quarantine
        }
        const std::uint32_t slot = free_slots.back();
        free_slots.pop_back();
        return slot;
    }

    /// Returns quarantined slots, geometry indices (and their heads) and entry ranges every copy no longer refers to.
    void release_retired() noexcept
    {
        const std::uint64_t through = flushed_everywhere();
        while (quarantine_count > 0 && quarantine[quarantine_head].update <= through)
        {
            free_slots.push_back(quarantine[quarantine_head].index); // capacity: every slot
            quarantine_head = (quarantine_head + 1) % quarantine.size();
            --quarantine_count;
        }
        std::erase_if(retired_geometries,
                      [&](const Retired& retired)
                      {
                          if (retired.update > through)
                          {
                              return false;
                          }
                          if (retired.head)
                          {
                              description.sink->destroy(retired.head);
                          }
                          free_geometries.push_back(retired.index);
                          return true;
                      });
        std::erase_if(retired_ranges,
                      [&](const Retired& retired)
                      {
                          if (retired.update > through)
                          {
                              return false;
                          }
                          std::fill_n(entry_owner.begin() + (retired.index - entries_first), retired.count, NO_INDEX);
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
        free_ranges.insert(after, Retired{.index = offset, .count = count}); // capacity reserved: at most a range per geometry + 1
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
        for (std::uint64_t following = (cell + 1) & request_mask;; following = (following + 1) & request_mask)
        {
            if (requests[following].key == EMPTY_KEY)
            {
                break;
            }
            const std::uint64_t home = key_hash(requests[following].key) & request_mask;
            if (((following - home) & request_mask) >= ((following - cell) & request_mask))
            {
                requests[cell] = requests[following];
                cell = following;
            }
        }
        requests[cell] = Request{};
        --request_count;
    }

    /// Adds @p count to the demand for a page (new requests start now).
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
        request = Request{.key = key, .demand = static_cast<float>(count), .seen = updates, .since = updates};
        ++request_count;
    }

    // --------------------------------------------------------------------------------------------- Feedback

    /// Turns the feedback taken since the last update into touches and demand.
    void process_feedback() noexcept
    {
        PROFILE_SCOPE("Assets: geometry feedback");
        statistics.feedback_entries = feedback_entries;
        statistics.feedback_dropped = feedback_dropped;
        statistics.unique_pages = static_cast<std::uint32_t>(feedback_used.size());
        feedback_entries = 0;
        feedback_dropped = 0;
        for (const std::uint32_t cell : feedback_used)
        {
            const std::uint64_t key = feedback_keys[cell];
            const std::uint32_t count = feedback_counts[cell];
            feedback_keys[cell] = EMPTY_KEY;
            feedback_counts[cell] = 0;
            const auto geometry_index = static_cast<std::uint32_t>(key >> 32U);
            const auto page = static_cast<std::uint32_t>(key);
            Geometry& geometry = geometries[geometry_index];
            if (!geometry.live || page >= geometry.pages || geometry.state == GeometryState::ROOT_FAILED)
            {
                continue; // removed since it was submitted, or unusable
            }
            if (is_resident(geometry, page))
            {
                touch(slot_of(geometry, page));
                ++statistics.hits;
                continue;
            }
            ++statistics.misses;
            if ((geometry.page_flags[page] & PAGE_QUARANTINED) == 0)
            {
                demand(key, count);
            }
        }
        feedback_used.clear();
        statistics.total_hits += statistics.hits;
        statistics.total_misses += statistics.misses;
    }

    // --------------------------------------------------------------------------------------------- Loads

    /// Reads, checks and decodes load @p index's page (a job, or the caller): only the load's own fields are touched.
    void run_load(std::uint32_t index) noexcept
    {
        PROFILE_SCOPE("Assets: geometry page read");
        Load& load = loads[index];
        load.result = AssetErrorCode::NONE;
        const GeometryPage record = load.view.page(load.page);
        std::span<const std::byte> stored{};
        if (load.root)
        {
            stored = load.view.root_page(load.page);
        }
        else
        {
            const std::uint64_t at = load.range.first + record.offset;
            const std::uint64_t size = record.stored;
            if (at + size > load.range.end)
            {
                load.result = AssetErrorCode::CORRUPT;
                return;
            }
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
                        load.read = AlignedBuffer(static_cast<std::size_t>(align_up(length, GEOMETRY_MAXIMUM_READ_ALIGNMENT)), GEOMETRY_MAXIMUM_READ_ALIGNMENT);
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
        }
        try
        {
            if (load.scratch.size() < load.view.scratch_bytes())
            {
                load.scratch.resize(load.view.scratch_bytes());
            }
        }
        catch (...)
        {
            load.result = AssetErrorCode::OUT_OF_MEMORY;
            return;
        }
        load.decoded_bytes = record.decoded;
        load.result = read_geometry_page(load.view, load.page, stored, std::span{load.decoded}.first(record.decoded), load.scratch);
    }

    /// One of the two arrivals at the end of a load's job (the starter's, the job's); the second hands the load back.
    void arrive(std::uint32_t index) noexcept
    {
        if (loads[index].handoff.fetch_add(1, std::memory_order_acq_rel) == 1)
        {
            completions.push(index, [this](std::uint32_t linked) -> std::atomic<std::uint32_t>& { return loads[linked].link; });
        }
    }

    /// Starts reading page @p page of geometry @p geometry_index.
    void start_load(std::uint32_t geometry_index,
                    std::uint32_t page,
                    std::uint64_t since) noexcept
    {
        Geometry& geometry = geometries[geometry_index];
        const std::uint32_t index = free_loads.back();
        free_loads.pop_back();
        Load& load = loads[index];
        load.in_use = true;
        load.geometry = geometry_index;
        load.generation = geometry.generation;
        load.page = page;
        load.root = page < geometry.root_pages;
        load.since = since;
        load.view = geometry.view;
        load.range = geometry.range;
        load.io = &description.filesystem->io();
        load.ticket = JobTicket{};
        load.result = AssetErrorCode::NONE;
        load.handoff.store(0, std::memory_order_relaxed);
        geometry.page_flags[page] = static_cast<std::uint8_t>(geometry.page_flags[page] | PAGE_LOADING);
        ++geometry.loads;
        ++statistics.loads_started;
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

    /// Grows @p load's buffers to the pages of every geometry added (may throw: out of memory).
    void size_buffers(Load& load) const
    {
        if (load.scratch.size() < scratch_needed)
        {
            load.scratch.resize(scratch_needed);
        }
        if (load.read.size() < read_needed)
        {
            load.read = AlignedBuffer(static_cast<std::size_t>(read_needed), GEOMETRY_MAXIMUM_READ_ALIGNMENT);
        }
    }

    /// Frees load @p index (and clears its page's flag while its geometry is the one it read).
    void release_load(std::uint32_t index) noexcept
    {
        Load& load = loads[index];
        try
        {
            size_buffers(load); // a geometry added while it was in use; else nothing to do
        }
        catch (...)
        {
            // Its next read grows them, or fails out of memory.
        }
        Geometry& geometry = geometries[load.geometry];
        if (geometry.live && geometry.generation == load.generation)
        {
            geometry.page_flags[load.page] = static_cast<std::uint8_t>(geometry.page_flags[load.page] & ~PAGE_LOADING);
            --geometry.loads;
        }
        load.in_use = false;
        load.geometry = NO_INDEX;
        free_loads.push_back(index);
    }

    /// Takes the loads whose jobs finished: failures counted (retried later, given up after GEOMETRY_MAXIMUM_FAILURES), the
    /// others wait for their upload.
    void process_completions() noexcept
    {
        std::uint32_t index = completions.take_all();
        while (index != NO_INDEX)
        {
            Load& load = loads[index];
            const std::uint32_t following = load.link.load(std::memory_order_relaxed);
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
            Geometry& geometry = geometries[load.geometry];
            if (!geometry.live || geometry.generation != load.generation)
            {
                release_load(index);
            }
            else if (load.result != AssetErrorCode::NONE)
            {
                ++statistics.load_failures;
                ++statistics.total_failures;
                std::uint8_t& flags = geometry.page_flags[load.page];
                const std::uint32_t failures = std::min((flags >> PAGE_FAILURE_SHIFT) + 1U, 15U);
                flags = static_cast<std::uint8_t>((flags & 0x0FU) | (failures << PAGE_FAILURE_SHIFT));
                if (failures >= GEOMETRY_MAXIMUM_FAILURES)
                {
                    flags = static_cast<std::uint8_t>(flags | PAGE_QUARANTINED);
                    ++geometry.quarantined;
                    erase_request(page_key(load.geometry, load.page));
                    if (load.root)
                    {
                        geometry.state = GeometryState::ROOT_FAILED;
                    }
                }
                else
                {
                    geometry.page_retry[load.page] = static_cast<std::uint32_t>(std::min<std::uint64_t>(updates + GEOMETRY_RETRY_FRAMES, NO_INDEX));
                }
                release_load(index);
            }
            else
            {
                ++statistics.pages_loaded;
                ready.push_back(index); // capacity: every load
            }
            index = following;
        }
    }

    /// Starts root pages not resident yet, then the requests scoring highest, each with the pages it needs first.
    void start_loads() noexcept
    {
        // Root pages first: a geometry is not usable without them.
        for (std::uint32_t index = 0; index < geometries.size() && !free_loads.empty(); ++index)
        {
            Geometry& geometry = geometries[index];
            if (!geometry.live || geometry.state == GeometryState::ROOT_FAILED || geometry.roots_resident == geometry.root_pages)
            {
                continue;
            }
            for (std::uint32_t page = 0; page < geometry.root_pages && !free_loads.empty(); ++page)
            {
                if (!is_resident(geometry, page) && (geometry.page_flags[page] & (PAGE_LOADING | PAGE_QUARANTINED)) == 0 && geometry.page_retry[page] <= updates)
                {
                    start_load(index, page, updates);
                }
            }
        }
        // Requests: expired ones dropped (unseen too long, resident, given up, of a geometry gone or failed), the rest scored.
        chosen.clear();
        expired.clear();
        for (const Request& request : requests)
        {
            if (request.key == EMPTY_KEY)
            {
                continue;
            }
            const auto geometry_index = static_cast<std::uint32_t>(request.key >> 32U);
            const auto page = static_cast<std::uint32_t>(request.key);
            const Geometry& geometry = geometries[geometry_index];
            const std::uint64_t age = updates - request.seen;
            if (!geometry.live || age > GEOMETRY_REQUEST_FRAMES || geometry.state == GeometryState::ROOT_FAILED || is_resident(geometry, page) ||
                (geometry.page_flags[page] & PAGE_QUARANTINED) != 0)
            {
                expired.push_back(request.key); // capacity: every request
                continue;
            }
            if ((geometry.page_flags[page] & PAGE_LOADING) != 0 || geometry.roots_resident < geometry.root_pages)
            {
                continue; // read, or waiting for its geometry's root pages
            }
            const auto level = static_cast<float>(geometry.view.group(geometry.view.page(page).first_group).level);
            const float score = request.demand * std::pow(description.demand_decay, static_cast<float>(age)) * (1.0F + LEVEL_WEIGHT * level) *
                                (1.0F + AGE_WEIGHT * static_cast<float>(std::min(updates - request.since, AGE_LIMIT)));
            chosen.push_back(Candidate{.score = score, .geometry = geometry_index, .page = page, .since = request.since}); // capacity: every request
        }
        for (const std::uint64_t key : expired)
        {
            erase_request(key);
        }
        const std::size_t allowed = std::min<std::size_t>(description.loads_per_frame, free_loads.size());
        const auto higher = [](const Candidate& left, const Candidate& right) { return left.score > right.score; };
        if (chosen.size() > allowed)
        {
            std::ranges::nth_element(chosen, chosen.begin() + static_cast<std::ptrdiff_t>(allowed), higher);
            chosen.resize(allowed);
        }
        std::ranges::sort(chosen, higher);
        // Each with the pages it needs that are missing (coarse first): a page becomes resident only after them.
        for (const Candidate& candidate : chosen)
        {
            Geometry& geometry = geometries[candidate.geometry];
            const std::uint32_t found = missing_pages(geometry, candidate.page);
            if (found == NO_INDEX)
            {
                ++statistics.requests_blocked;
                erase_request(page_key(candidate.geometry, candidate.page));
                continue;
            }
            for (std::uint32_t at = 0; at < found && !free_loads.empty(); ++at)
            {
                const std::uint32_t page = walk_pages[at];
                if ((geometry.page_flags[page] & PAGE_LOADING) == 0 && geometry.page_retry[page] <= updates)
                {
                    start_load(candidate.geometry, page, candidate.since);
                }
            }
        }
    }

    // --------------------------------------------------------------------------------------------- Uploads

    /// Uploads the parts of the geometries' heads not uploaded yet, within the budget: the bytes used.
    auto upload_heads(std::uint64_t budget) noexcept -> std::uint64_t
    {
        GpuSink& sink = *description.sink;
        std::uint64_t used = 0;
        for (Geometry& geometry : geometries)
        {
            if (!geometry.live || geometry.head_done)
            {
                continue;
            }
            const std::span<const std::byte> head = geometry.view.head();
            while (geometry.head_uploaded < head.size() && used < budget)
            {
                const std::uint64_t chunk = std::min<std::uint64_t>({head.size() - geometry.head_uploaded, RUN_CHUNK_BYTES, budget - used});
                const std::optional<StagingAllocation> staging = sink.allocate_staging(chunk, 16);
                if (!staging)
                {
                    return used;
                }
                std::ranges::copy(head.subspan(static_cast<std::size_t>(geometry.head_uploaded), static_cast<std::size_t>(chunk)), staging->bytes.begin());
                sink.copy_to_buffer(*staging, geometry.head, geometry.head_uploaded);
                geometry.head_uploaded += chunk;
                used += chunk;
                statistics.upload_bytes += chunk;
            }
            if (geometry.head_uploaded == head.size())
            {
                geometry.head_done = true;
                geometry.head_update = updates;
            }
        }
        return used;
    }

    /// The staging this update's page-table flush keeps out of uploads: the whole table while the copy it writes was never
    /// written, else the budget of new entries and room for required changes (or a quarter of the staging).
    [[nodiscard]] auto table_reserve(std::uint64_t staging) const noexcept -> std::uint64_t
    {
        if (unknown[(updates) % copies] != 0)
        {
            return std::uint64_t{mirror.size()} * sizeof(std::uint32_t);
        }
        return description.page_table_bytes_per_frame == 0 ? staging / 4 : description.page_table_bytes_per_frame + REQUIRED_TABLE_BYTES;
    }

    /// Copies the read pages into pool slots, coarse first (a page waits for the pages it needs), within the budgets and the
    /// staging the page-table flush does not need.
    void upload() noexcept
    {
        PROFILE_SCOPE("Assets: geometry uploads");
        exhausted = false;
        // The upload budget lets a first page through however small it is; the staging left beside the page table's is strict.
        const std::uint64_t budget = description.upload_bytes_per_frame == 0 ? std::numeric_limits<std::uint64_t>::max() : description.upload_bytes_per_frame;
        std::uint64_t room = std::numeric_limits<std::uint64_t>::max();
        if (const std::uint64_t staging = description.sink->capabilities().staging_bytes_per_frame; staging != 0)
        {
            const std::uint64_t reserve = table_reserve(staging);
            room = staging > reserve ? staging - reserve : 0;
        }
        std::uint64_t used = upload_used;
        if (used < std::min(budget, room))
        {
            used += upload_heads(std::min(budget, room) - used);
        }
        std::ranges::sort(ready,
                          [this](std::uint32_t left, std::uint32_t right)
                          {
                              return loads[left].geometry != loads[right].geometry ? loads[left].geometry < loads[right].geometry : loads[left].page < loads[right].page;
                          });
        bool staging_left = true;
        std::size_t kept_count = 0;
        GpuSink& sink = *description.sink;
        for (const std::uint32_t index : ready)
        {
            Load& load = loads[index];
            Geometry& geometry = geometries[load.geometry];
            if (!geometry.live || geometry.generation != load.generation || is_resident(geometry, load.page))
            {
                release_load(index);
                continue;
            }
            if (!dependencies_resident(geometry, load.page))
            {
                if (dependency_loading(geometry, load.page))
                {
                    ready[kept_count++] = index; // what it needs is on its way
                }
                else
                {
                    release_load(index); // requested again while wanted
                }
                continue;
            }
            if (!staging_left || exhausted || used + load.decoded_bytes > room || (used != 0 && used + load.decoded_bytes > budget))
            {
                ready[kept_count++] = index;
                continue;
            }
            const std::uint32_t slot = acquire_slot(load.root);
            if (slot == NO_INDEX)
            {
                exhausted = true;
                statistics.pool_exhausted = true;
                ready[kept_count++] = index;
                continue;
            }
            const std::optional<StagingAllocation> staging = sink.allocate_staging(load.decoded_bytes, 16);
            if (!staging)
            {
                free_slots.push_back(slot); // never named: free at once
                staging_left = false;
                ready[kept_count++] = index;
                continue;
            }
            std::ranges::copy(std::span{load.decoded}.first(load.decoded_bytes), staging->bytes.begin());
            sink.copy_to_buffer(*staging, pool, std::uint64_t{slot} * description.slot_bytes);
            install(load, slot);
            used += load.decoded_bytes;
            statistics.upload_bytes += load.decoded_bytes;
            release_load(index);
        }
        ready.resize(kept_count);
        statistics.uploads_waiting = static_cast<std::uint32_t>(ready.size());
        upload_used = used;
    }

    /// Makes load @p load's page resident in @p slot.
    void install(const Load& load,
                 std::uint32_t slot) noexcept
    {
        Geometry& geometry = geometries[load.geometry];
        slot_geometry[slot] = load.geometry;
        slot_page[slot] = load.page;
        slot_dependents[slot] = 0;
        slot_used[slot] = updates;
        slot_flags[slot] = static_cast<std::uint8_t>(SLOT_RESIDENT | (load.root ? SLOT_PINNED : 0));
        ++resident;
        ++geometry.resident;
        const GeometryPage record = geometry.view.page(load.page);
        for (std::uint32_t entry = record.first_dependency; entry < record.first_dependency + record.dependency_count; ++entry)
        {
            const std::uint32_t dependency_slot = slot_of(geometry, geometry.view.dependency(entry));
            ++slot_dependents[dependency_slot];
            leaf_unlink(dependency_slot);
        }
        if (load.root)
        {
            ++pinned;
            if (++geometry.roots_resident == geometry.root_pages)
            {
                geometry.roots_update = updates;
            }
        }
        else
        {
            leaf_insert(slot, true);
        }
        set_word(geometry.base + load.page, make_geometry_page(slot));
        const std::uint64_t key = page_key(load.geometry, load.page);
        if (const Request* request = find_request(key); request != nullptr)
        {
            ++statistics.frames_to_resolve[std::min<std::uint64_t>(updates - request->since, GEOMETRY_RESOLVE_BUCKETS - 1)];
            erase_request(key);
        }
        ++statistics.pages_uploaded;
        ++statistics.total_uploaded;
    }

    // --------------------------------------------------------------------------------------------- Residency

    void set_bias(std::uint32_t bias_now) noexcept
    {
        if (bias_now != bias)
        {
            bias = bias_now;
            set_word(HEADER_LOD_BIAS, bias);
            set_word(HEADER_LOD_SCALE, std::bit_cast<std::uint32_t>(std::ldexp(1.0F, -static_cast<int>(bias))));
        }
    }

    /// After GEOMETRY_RELAX_FRAMES updates without pressure: the bias one lower, the pool an eighth larger.
    void relax() noexcept
    {
        if ((bias == 0 && limit >= capacity) || updates < last_pressure + GEOMETRY_RELAX_FRAMES)
        {
            return;
        }
        last_pressure = updates;
        set_bias(bias > 0 ? bias - 1 : 0);
        limit = std::min(capacity, limit + std::max(1U, capacity / 8));
    }

    /// Slots kept free or on their way: an update's loads, at most an eighth of the pool.
    [[nodiscard]] auto reserve_target() const noexcept -> std::uint32_t
    {
        return std::min(description.loads_per_frame, std::max(1U, capacity / 8));
    }

    /// Keeps a few slots free or on their way (evicting pages unused for GEOMETRY_PROTECTED_FRAMES), so uploads find slots
    /// without waiting for the quarantine.
    void keep_reserve() noexcept
    {
        const std::size_t target = reserve_target();
        while (free_slots.size() + quarantine_count < target && evict_oldest())
        {
        }
    }

    void refresh_states() noexcept
    {
        const std::uint64_t through = flushed_everywhere();
        for (Geometry& geometry : geometries)
        {
            if (geometry.live && geometry.state == GeometryState::LOADING && geometry.head_done && geometry.roots_resident == geometry.root_pages &&
                std::max(geometry.head_update, geometry.roots_update) <= through)
            {
                geometry.state = GeometryState::READY;
            }
        }
    }

    void refresh_statistics() noexcept
    {
        statistics.resident_pages = resident;
        statistics.capacity_pages = limit;
        statistics.resident_bytes = std::uint64_t{resident} * description.slot_bytes;
        statistics.head_bytes = head_bytes;
        statistics.loads_in_flight = load_count - static_cast<std::uint32_t>(free_loads.size());
        statistics.requests = request_count;
        statistics.quarantined_pages = 0;
        for (const Geometry& geometry : geometries)
        {
            statistics.quarantined_pages += geometry.live ? geometry.quarantined : 0;
        }
        statistics.lod_bias = bias;
    }

    /// Waits for every job of the loads of geometry @p geometry (all with NO_INDEX): their completions are processed later.
    void finish_loads(std::uint32_t geometry) noexcept
    {
        if (description.scheduler == nullptr)
        {
            return;
        }
        for (std::uint32_t index = 0; index < load_count; ++index)
        {
            Load& load = loads[index];
            if (load.in_use && (geometry == NO_INDEX || load.geometry == geometry) && load.ticket.generation != 0)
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

    [[nodiscard]] auto find(GeometryHandle handle,
                            HandleKey key) const noexcept -> std::uint32_t
    {
        const std::uint32_t index = handle.index(key);
        if (!handle || index >= geometries.size() || !geometries[index].live || geometries[index].generation != handle.generation(key))
        {
            return NO_INDEX;
        }
        return index;
    }
};

// ================================================================================================= GeometryPageProvider

GeometryPageProvider::GeometryPageProvider(GeometryPageProviderDescription description)
    : m_state{std::make_unique<State>()}
{
    constexpr std::string_view OPERATION = "GeometryPageProvider::GeometryPageProvider";
    State& state = *m_state;
    if (description.filesystem == nullptr || description.sink == nullptr)
    {
        throw problem(OPERATION, "a provider needs a filesystem and a GPU sink", "give the VirtualFilesystem the packs are mounted in and the GpuSink");
    }
    if (description.slot_bytes < MINIMUM_GEOMETRY_PAGE_BYTES || description.slot_bytes > MAXIMUM_GEOMETRY_PAGE_BYTES || description.slot_bytes % 16 != 0 ||
        description.slots == 0 || description.slots > GEOMETRY_PAGE_SLOT_MASK + 1)
    {
        throw problem(OPERATION,
                      std::format("slots of {} bytes, {} slots", description.slot_bytes, description.slots),
                      "slots hold 16 KiB to 1 MiB (a multiple of 16 bytes); 1 to 2^24 slots");
    }
    if (description.maximum_geometries == 0 || description.maximum_geometries > MAXIMUM_STREAMED_GEOMETRIES || description.page_table_entries == 0 ||
        description.loads_in_flight == 0 || description.loads_per_frame == 0 || description.feedback_capacity == 0 || description.request_capacity == 0 ||
        !(description.demand_decay > 0.0F && description.demand_decay <= 1.0F))
    {
        throw problem(OPERATION,
                      "maximum_geometries (1 to 65536), page_table_entries, loads_in_flight, loads_per_frame, feedback_capacity and request_capacity must be "
                      "positive and demand_decay within (0, 1]",
                      "keep the defaults where unsure");
    }
    state.description = std::move(description);
    GeometryPageProviderDescription& settings = state.description;
    GpuSink& sink = *settings.sink;
    state.copies = settings.frames_in_flight != 0 ? settings.frames_in_flight : std::max(1U, sink.capabilities().frames_in_flight);
    if (state.copies > MAXIMUM_COPIES)
    {
        throw problem(OPERATION, std::format("{} copies of the page table", state.copies), "at most 8 frames in flight");
    }
    const std::uint64_t pool_bytes = std::uint64_t{settings.slots} * settings.slot_bytes;

    // The page-table buffer's words: header, records, entries.
    const std::uint64_t records_first = GEOMETRY_TABLE_HEADER_WORDS;
    const std::uint64_t entries_first = records_first + std::uint64_t{settings.maximum_geometries} * GEOMETRY_RECORD_WORDS;
    const std::uint64_t words = entries_first + settings.page_table_entries;
    if (words > std::uint64_t{NO_INDEX} / 2)
    {
        throw problem(OPERATION, std::format("a page table of {} words", words), "lower page_table_entries or maximum_geometries");
    }
    if (const std::uint64_t staging = sink.capabilities().staging_bytes_per_frame; staging != 0)
    {
        // The first write of each copy takes the whole table; later updates keep a reserve for the table beside a page.
        const std::uint64_t reserve = settings.page_table_bytes_per_frame == 0 ? staging / 4 : settings.page_table_bytes_per_frame + REQUIRED_TABLE_BYTES;
        if (staging < words * sizeof(std::uint32_t) || staging < reserve + settings.slot_bytes)
        {
            throw problem(OPERATION,
                          std::format("the sink's {} bytes of staging per frame hold neither a whole page table ({} bytes) nor a page ({} bytes) beside "
                                      "the page table's changes ({} bytes)",
                                      staging, words * sizeof(std::uint32_t), settings.slot_bytes, reserve),
                          "give the sink more staging per frame, or lower page_table_entries, slot_bytes or page_table_bytes_per_frame");
        }
    }
    state.records_first = static_cast<std::uint32_t>(records_first);
    state.entries_first = static_cast<std::uint32_t>(entries_first);
    state.mirror.assign(static_cast<std::size_t>(words), 0);
    state.mirror[HEADER_GEOMETRIES] = settings.maximum_geometries;
    state.mirror[HEADER_RECORDS] = state.records_first;
    state.mirror[HEADER_ENTRIES] = state.entries_first;
    state.mirror[HEADER_SLOT_BYTES] = settings.slot_bytes;
    state.mirror[HEADER_SLOTS] = settings.slots;
    state.mirror[HEADER_LOD_SCALE] = std::bit_cast<std::uint32_t>(1.0F);
    state.mirror[HEADER_LOD_BIAS] = 0;
    state.mirror[HEADER_COPIES] = state.copies;

    // The rest of the state, sized now: updates allocate nothing once read buffers reached their largest pages.
    state.entry_owner.assign(settings.page_table_entries, NO_INDEX);
    state.geometries.resize(settings.maximum_geometries);
    state.free_geometries.reserve(settings.maximum_geometries);
    for (std::uint32_t index = settings.maximum_geometries; index-- > 0;)
    {
        state.free_geometries.push_back(index); // index 0 taken first
    }
    state.retired_geometries.reserve(settings.maximum_geometries);
    state.free_ranges.reserve(std::size_t{settings.maximum_geometries} + 1);
    state.free_ranges.push_back(Retired{.index = state.entries_first, .count = settings.page_table_entries});
    state.retired_ranges.reserve(settings.maximum_geometries);
    const auto dirty_capacity = static_cast<std::size_t>(std::min<std::uint64_t>(words, DIRTY_CAPACITY));
    state.shadow.resize(state.copies);
    state.dirty.resize(state.copies);
    for (std::uint32_t copy = 0; copy < state.copies; ++copy)
    {
        state.shadow[copy].assign(static_cast<std::size_t>(words), 0);
        state.dirty[copy].reserve(dirty_capacity);
    }
    state.dirty_mask.assign(static_cast<std::size_t>(words), 0);
    state.dirty_full.assign(state.copies, 0);
    state.unknown.assign(state.copies, 1);
    state.flushed_through.assign(state.copies, 0);
    state.candidates.reserve(dirty_capacity);
    state.header_changes.reserve(dirty_capacity);
    state.clear_changes.reserve(dirty_capacity);
    state.set_changes.reserve(dirty_capacity);
    state.capacity = settings.slots;
    state.limit = settings.slots;
    state.slot_geometry.assign(state.capacity, NO_INDEX);
    state.slot_page.assign(state.capacity, 0);
    state.slot_dependents.assign(state.capacity, 0);
    state.slot_used.assign(state.capacity, 0);
    state.slot_flags.assign(state.capacity, 0);
    state.previous.assign(state.capacity, NO_INDEX);
    state.next.assign(state.capacity, NO_INDEX);
    state.quarantine.resize(state.capacity);
    state.free_slots.reserve(state.capacity);
    for (std::uint32_t slot = state.capacity; slot-- > 0;)
    {
        state.free_slots.push_back(slot); // slot 0 taken first
    }
    const std::uint64_t request_cells = power_of_two_at_least(std::uint64_t{settings.request_capacity} * 2);
    state.requests.resize(static_cast<std::size_t>(request_cells));
    state.request_mask = request_cells - 1;
    const std::uint64_t feedback_cells = power_of_two_at_least(std::uint64_t{settings.feedback_capacity} * 2);
    state.feedback_keys.assign(static_cast<std::size_t>(feedback_cells), EMPTY_KEY);
    state.feedback_counts.assign(static_cast<std::size_t>(feedback_cells), 0);
    state.feedback_used.reserve(settings.feedback_capacity);
    state.feedback_mask = feedback_cells - 1;
    state.chosen.reserve(settings.request_capacity);
    state.expired.reserve(settings.request_capacity);
    state.load_count = settings.loads_in_flight;
    state.loads = std::make_unique<Load[]>(state.load_count);
    state.free_loads.reserve(state.load_count);
    for (std::uint32_t index = state.load_count; index-- > 0;)
    {
        state.loads[index].decoded.resize(settings.slot_bytes);
        state.free_loads.push_back(index);
    }
    state.ready.reserve(state.load_count);
    if (settings.scheduler != nullptr)
    {
        settings.scheduler->reserve(state.load_count);
    }

    // GPU objects: the pool, then the page-table copies.
    const std::string label = settings.name.empty() ? std::string{"virtualized geometry"} : settings.name;
    const std::string pool_name = std::format("{}: pool", label);
    const auto pool = sink.create_buffer(GpuBufferDescription{.size = pool_bytes, .usage = GpuBufferUsage::STORAGE, .name = pool_name});
    if (!pool)
    {
        throw problem(OPERATION, std::format("a pool of {} bytes: {}", pool_bytes, pool.error().message), "lower slots, or give the sink more memory");
    }
    state.pool = *pool;
    state.mirror[HEADER_POOL] = sink.shader_index(state.pool);
    for (std::uint32_t copy = 0; copy < state.copies; ++copy)
    {
        const std::string name = std::format("{}: page table {}", label, copy);
        const auto table = sink.create_buffer(GpuBufferDescription{.size = std::uint64_t{words} * sizeof(std::uint32_t), .usage = GpuBufferUsage::STORAGE, .name = name});
        if (!table)
        {
            sink.destroy(state.pool);
            for (const GpuBufferHandle made : state.tables)
            {
                sink.destroy(made);
            }
            throw problem(OPERATION, std::format("page table {}: {}", copy, table.error().message), "lower page_table_entries, or give the sink more memory");
        }
        state.tables.push_back(*table);
    }
}

GeometryPageProvider::~GeometryPageProvider()
{
    State& state = *m_state;
    state.finish_loads(NO_INDEX);
    GpuSink& sink = *state.description.sink;
    sink.destroy(state.pool);
    for (const GpuBufferHandle table : state.tables)
    {
        sink.destroy(table);
    }
    for (const Geometry& geometry : state.geometries)
    {
        if (geometry.live && geometry.head)
        {
            sink.destroy(geometry.head);
        }
    }
    for (const Retired& retired : state.retired_geometries)
    {
        if (retired.head)
        {
            sink.destroy(retired.head);
        }
    }
}

auto
GeometryPageProvider::add_geometry(const GeometryView& view) -> std::expected<GeometryHandle, AssetError>
{
    State& state = *m_state;
    const auto refuse = [](AssetErrorCode code, std::string_view message) { return std::unexpected(AssetError{.code = code, .message = message}); };
    if (!view.valid())
    {
        return refuse(AssetErrorCode::CORRUPT, "the virtualized geometry's view is not valid");
    }
    if (view.page_bytes() > state.description.slot_bytes)
    {
        return refuse(AssetErrorCode::WRONG_TYPE, "the virtualized geometry's pages decode to more bytes than a slot of the pool holds");
    }
    const std::optional<VirtualEntry> entry = state.description.filesystem->find(view.pages());
    const std::optional<StoredRange> range = entry ? state.description.filesystem->stored_range(*entry) : std::nullopt;
    if (!entry || !range)
    {
        return refuse(AssetErrorCode::NOT_FOUND, "the virtualized geometry's page data is not in a mounted pack");
    }
    if (entry->size != view.pages_bytes() || range->end - range->first != view.pages_bytes() || !state.description.filesystem->stored_uncompressed(*entry))
    {
        return refuse(AssetErrorCode::CORRUPT, "the virtualized geometry's page data is compressed in its pack, or not of the size its head says");
    }
    if (range->mapped.empty() && range->alignment > GEOMETRY_MAXIMUM_READ_ALIGNMENT)
    {
        return refuse(AssetErrorCode::LIMIT_EXCEEDED, "the pack's read alignment is larger than GEOMETRY_MAXIMUM_READ_ALIGNMENT");
    }
    if (state.free_geometries.empty())
    {
        return refuse(AssetErrorCode::LIMIT_EXCEEDED, "the provider streams maximum_geometries geometries");
    }
    std::uint32_t roots = view.root_page_count();
    for (const Geometry& other : state.geometries)
    {
        roots += other.live ? other.root_pages : 0;
    }
    if (roots >= state.capacity)
    {
        return refuse(AssetErrorCode::LIMIT_EXCEEDED, "the pool cannot hold the root pages of every geometry with a slot to spare");
    }
    const std::uint32_t base = state.take_range(view.page_count());
    if (base == NO_INDEX)
    {
        return refuse(AssetErrorCode::LIMIT_EXCEEDED, "the page table has no room for the virtualized geometry's entries (page_table_entries)");
    }
    const std::uint32_t index = state.free_geometries.back();
    Geometry& geometry = state.geometries[index];
    try
    {
        geometry.page_flags.assign(view.page_count(), 0);
        geometry.page_retry.assign(view.page_count(), 0);
        geometry.page_mark.assign(view.page_count(), 0);
        // Every load's buffers sized for this geometry's pages now: updates allocate nothing.
        std::uint64_t largest = 0;
        for (std::uint32_t page = view.root_page_count(); page < view.page_count(); ++page)
        {
            largest = std::max<std::uint64_t>(largest, view.page(page).stored);
        }
        const std::uint64_t read_bytes = range->mapped.empty() ? align_up(largest + 2 * std::uint64_t{std::max<std::uint32_t>(range->alignment, 1)}, GEOMETRY_MAXIMUM_READ_ALIGNMENT) : 0;
        state.scratch_needed = std::max(state.scratch_needed, view.scratch_bytes());
        state.read_needed = std::max(state.read_needed, read_bytes);
        for (std::uint32_t load = 0; load < state.load_count; ++load)
        {
            if (!state.loads[load].in_use)
            {
                state.size_buffers(state.loads[load]); // loads in use grow when released
            }
        }
    }
    catch (...)
    {
        state.give_range(base, view.page_count());
        return refuse(AssetErrorCode::OUT_OF_MEMORY, "the virtualized geometry's page flags could not be allocated");
    }
    const std::string name = std::format("{}: head {}", state.description.name.empty() ? std::string_view{"virtualized geometry"} : std::string_view{state.description.name}, index);
    const auto head = state.description.sink->create_buffer(GpuBufferDescription{.size = view.head().size(), .usage = GpuBufferUsage::STORAGE, .name = name});
    if (!head)
    {
        state.give_range(base, view.page_count());
        return refuse(head.error().code == AssetErrorCode::NONE ? AssetErrorCode::OUT_OF_MEMORY : head.error().code, "the virtualized geometry's head buffer could not be made");
    }
    state.free_geometries.pop_back();
    geometry.live = true;
    geometry.generation = geometry.generation >= MAXIMUM_HANDLE_GENERATION ? 1 : geometry.generation + 1;
    geometry.view = view;
    geometry.base = base;
    geometry.pages = view.page_count();
    geometry.root_pages = view.root_page_count();
    geometry.range = *range;
    geometry.head = *head;
    geometry.head_uploaded = 0;
    geometry.head_done = false;
    geometry.head_update = 0;
    geometry.roots_resident = 0;
    geometry.roots_update = 0;
    geometry.state = GeometryState::LOADING;
    geometry.resident = 0;
    geometry.loads = 0;
    geometry.quarantined = 0;
    state.head_bytes += view.head().size();
    std::fill_n(state.entry_owner.begin() + (base - state.entries_first), geometry.pages, index);

    // The record, in every copy (the entries are all clear: a range is reused only once every copy cleared it).
    const std::uint32_t record = state.records_first + index * GEOMETRY_RECORD_WORDS;
    state.set_word(record + RECORD_FIRST_ENTRY, base);
    state.set_word(record + RECORD_PAGES, geometry.pages);
    state.set_word(record + RECORD_ROOT_PAGES, geometry.root_pages);
    state.set_word(record + RECORD_MESHES, view.mesh_count());
    state.set_word(record + RECORD_HEAD, state.description.sink->shader_index(geometry.head));
    state.set_word(record + RECORD_HEAD_BYTES, static_cast<std::uint32_t>(view.head().size()));
    state.set_word(record + RECORD_PAGE_BYTES, view.page_bytes());
    state.set_word(record + RECORD_FLAGS, RECORD_LIVE);
    return GeometryHandle::create(handle_key(), index, geometry.generation);
}

void
GeometryPageProvider::remove_geometry(GeometryHandle handle) noexcept
{
    State& state = *m_state;
    const std::uint32_t index = state.find(handle, handle_key());
    if (index == NO_INDEX)
    {
        return;
    }
    Geometry& geometry = state.geometries[index];
    state.finish_loads(index);
    // Its pages evicted, those depending on others first (larger pages depend on smaller ones), its root pages last.
    for (std::uint32_t page = geometry.pages; page-- > 0;)
    {
        if (state.is_resident(geometry, page))
        {
            state.evict(state.slot_of(geometry, page));
        }
    }
    // Its requests, record and entries go; its index, entries and head are given back once every copy has the record cleared.
    state.expired.clear();
    for (const Request& request : state.requests)
    {
        if (request.key != EMPTY_KEY && static_cast<std::uint32_t>(request.key >> 32U) == index)
        {
            state.expired.push_back(request.key);
        }
    }
    for (const std::uint64_t key : state.expired)
    {
        state.erase_request(key);
    }
    // Only the record's flags: its other words keep their values until the index is reused (a copy written partly never
    // shows a live record with missing fields).
    state.set_word(state.records_first + index * GEOMETRY_RECORD_WORDS + RECORD_FLAGS, 0);
    const std::uint64_t update = state.change_update();
    state.retired_geometries.push_back(Retired{.index = index, .update = update, .head = geometry.head});
    state.retired_ranges.push_back(Retired{.index = geometry.base, .count = geometry.pages, .update = update});
    state.head_bytes -= geometry.view.head().size();
    geometry.live = false;
    geometry.state = GeometryState::LOADING;
    geometry.view = GeometryView{};
    geometry.range = StoredRange{};
    geometry.head = GpuBufferHandle{};
}

auto
GeometryPageProvider::information(GeometryHandle handle) const noexcept -> std::optional<GeometryInformation>
{
    const State& state = *m_state;
    const std::uint32_t index = state.find(handle, handle_key());
    if (index == NO_INDEX)
    {
        return std::nullopt;
    }
    const Geometry& geometry = state.geometries[index];
    return GeometryInformation{.index = index,
                               .state = geometry.state,
                               .pages = geometry.pages,
                               .root_pages = geometry.root_pages,
                               .resident_pages = geometry.resident,
                               .quarantined_pages = geometry.quarantined,
                               .first_entry = geometry.base,
                               .head = geometry.head};
}

auto
GeometryPageProvider::state(GeometryHandle geometry) const noexcept -> GeometryState
{
    const std::optional<GeometryInformation> found = information(geometry);
    return found ? found->state : GeometryState::LOADING;
}

auto
GeometryPageProvider::page_state(GeometryHandle handle,
                                 std::uint32_t page) const noexcept -> GeometryPageState
{
    State& state = *m_state;
    const std::uint32_t index = state.find(handle, handle_key());
    if (index == NO_INDEX || page >= state.geometries[index].pages)
    {
        return GeometryPageState::NOT_RESIDENT;
    }
    Geometry& geometry = state.geometries[index];
    if (state.is_resident(geometry, page))
    {
        return GeometryPageState::RESIDENT;
    }
    if ((geometry.page_flags[page] & PAGE_QUARANTINED) != 0)
    {
        return GeometryPageState::QUARANTINED;
    }
    if ((geometry.page_flags[page] & PAGE_LOADING) != 0)
    {
        return GeometryPageState::LOADING;
    }
    return state.missing_pages(geometry, page) == NO_INDEX ? GeometryPageState::BLOCKED : GeometryPageState::NOT_RESIDENT;
}

void
GeometryPageProvider::retry_failed(GeometryHandle handle) noexcept
{
    State& state = *m_state;
    const std::uint32_t index = state.find(handle, handle_key());
    if (index == NO_INDEX)
    {
        return;
    }
    Geometry& geometry = state.geometries[index];
    for (std::uint32_t page = 0; page < geometry.pages; ++page)
    {
        geometry.page_flags[page] = static_cast<std::uint8_t>(geometry.page_flags[page] & PAGE_LOADING);
        geometry.page_retry[page] = 0;
    }
    geometry.quarantined = 0;
    if (geometry.state == GeometryState::ROOT_FAILED)
    {
        geometry.state = GeometryState::LOADING;
    }
}

void
GeometryPageProvider::submit_feedback(std::span<const GeometryFeedback> feedback) noexcept
{
    State& state = *m_state;
    for (const GeometryFeedback entry : feedback)
    {
        ++state.feedback_entries;
        if (entry.geometry >= state.geometries.size() || !state.geometries[entry.geometry].live || entry.page >= state.geometries[entry.geometry].pages)
        {
            ++state.feedback_dropped;
            continue;
        }
        const std::uint64_t key = page_key(entry.geometry, entry.page);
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
GeometryPageProvider::update(std::uint64_t frame) noexcept
{
    PROFILE_SCOPE("Assets: geometry update");
    State& state = *m_state;
    GpuSink& sink = *state.description.sink;
    ++state.updates;
    state.in_update = true;
    GeometryStreamingStatistics& statistics = state.statistics;
    statistics.hits = 0;
    statistics.misses = 0;
    statistics.loads_started = 0;
    statistics.pages_loaded = 0;
    statistics.pages_uploaded = 0;
    statistics.pages_evicted = 0;
    statistics.load_failures = 0;
    statistics.requests_blocked = 0;
    statistics.upload_bytes = 0;
    statistics.page_table_bytes = 0;
    statistics.page_table_deferred = 0;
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
GeometryPageProvider::current_page_table() const noexcept -> GpuBufferHandle
{
    return m_state->tables[m_state->current_copy];
}

auto
GeometryPageProvider::page_table(std::uint32_t copy) const noexcept -> GpuBufferHandle
{
    return copy < m_state->tables.size() ? m_state->tables[copy] : GpuBufferHandle{};
}

auto
GeometryPageProvider::current_copy() const noexcept -> std::uint32_t
{
    return m_state->current_copy;
}

auto
GeometryPageProvider::copies() const noexcept -> std::uint32_t
{
    return m_state->copies;
}

auto
GeometryPageProvider::page_table_bytes() const noexcept -> std::uint64_t
{
    return std::uint64_t{m_state->mirror.size()} * sizeof(std::uint32_t);
}

auto
GeometryPageProvider::page_table_words() const noexcept -> std::span<const std::uint32_t>
{
    return m_state->mirror;
}

auto
GeometryPageProvider::copy_words(std::uint32_t copy) const noexcept -> std::span<const std::uint32_t>
{
    return copy < m_state->shadow.size() ? std::span<const std::uint32_t>{m_state->shadow[copy]} : std::span<const std::uint32_t>{};
}

auto
GeometryPageProvider::page(GeometryHandle handle,
                           std::uint32_t page) const noexcept -> std::uint32_t
{
    const State& state = *m_state;
    const std::uint32_t index = state.find(handle, handle_key());
    if (index == NO_INDEX || page >= state.geometries[index].pages)
    {
        return 0;
    }
    return state.mirror[state.geometries[index].base + page];
}

auto
GeometryPageProvider::pool() const noexcept -> GpuBufferHandle
{
    return m_state->pool;
}

auto
GeometryPageProvider::slot_bytes() const noexcept -> std::uint32_t
{
    return m_state->description.slot_bytes;
}

auto
GeometryPageProvider::slot_count() const noexcept -> std::uint32_t
{
    return m_state->capacity;
}

auto
GeometryPageProvider::head_buffer(GeometryHandle handle) const noexcept -> GpuBufferHandle
{
    const State& state = *m_state;
    const std::uint32_t index = state.find(handle, handle_key());
    return index == NO_INDEX ? GpuBufferHandle{} : state.geometries[index].head;
}

auto
GeometryPageProvider::lod_bias() const noexcept -> std::uint32_t
{
    return m_state->bias;
}

auto
GeometryPageProvider::lod_scale_factor() const noexcept -> float
{
    return std::ldexp(1.0F, -static_cast<int>(m_state->bias));
}

auto
GeometryPageProvider::statistics() const noexcept -> const GeometryStreamingStatistics&
{
    return m_state->statistics;
}

auto
GeometryPageProvider::residency_name() const noexcept -> std::string_view
{
    return m_state->description.name.empty() ? std::string_view{"virtualized geometry"} : std::string_view{m_state->description.name};
}

auto
GeometryPageProvider::usage(MemoryTier tier) const noexcept -> std::uint64_t
{
    const State& state = *m_state;
    if (tier == MemoryTier::GPU)
    {
        return std::uint64_t{state.resident} * state.description.slot_bytes + state.head_bytes;
    }
    std::uint64_t bytes = std::uint64_t{state.mirror.size()} * sizeof(std::uint32_t) * (1 + state.copies) + state.dirty_mask.size() +
                          std::uint64_t{state.requests.size()} * sizeof(Request) + std::uint64_t{state.feedback_keys.size()} * (sizeof(std::uint64_t) + sizeof(std::uint32_t));
    for (std::uint32_t index = 0; index < state.load_count; ++index)
    {
        bytes += state.loads[index].read.size() + state.loads[index].decoded.capacity() + state.loads[index].scratch.capacity();
    }
    for (const Geometry& geometry : state.geometries)
    {
        bytes += geometry.page_flags.capacity() + (geometry.page_retry.capacity() + geometry.page_mark.capacity()) * sizeof(std::uint32_t);
    }
    return bytes;
}

auto
GeometryPageProvider::shrink(MemoryTier tier,
                             std::uint64_t bytes,
                             ResidencyPressure pressure) noexcept -> std::uint64_t
{
    State& state = *m_state;
    if (tier != MemoryTier::GPU)
    {
        return 0;
    }
    // Least recently used pages (unused for a few updates) nothing resident depends on; then the pool kept at that size and,
    // under pressure, the level-of-detail bias raised (once per update).
    std::uint64_t freed = 0;
    while (freed < bytes && state.evict_oldest())
    {
        freed += state.description.slot_bytes;
    }
    state.limit = std::min(state.limit, std::max(state.resident, state.pinned + 1));
    if (pressure != ResidencyPressure::NORMAL && state.bias_raised != state.updates)
    {
        state.bias_raised = state.updates;
        state.set_bias(std::min(state.bias + 1, MAXIMUM_GEOMETRY_LOD_BIAS));
    }
    state.last_pressure = state.updates;
    state.refresh_statistics();
    return freed;
}

// =================================================================================================
// The records' GLSL
// =================================================================================================

auto
geometry_records_glsl() -> std::string
{
    std::string text =
        "// gfx/assets/geometry_records.glsl — generated at build time by gfx_asset_shader_records from the C++ descriptions of the\n"
        "// records virtualized-geometry shaders read (gfx.assets.types: GEOMETRY_GPU_RECORDS; gfx.assets.geometry:\n"
        "// GEOMETRY_TABLE_GPU_RECORDS): do not edit. gfx/assets/geometry.glsl includes it after defining GFX_ASSET_WORD(source, word).\n"
        "#ifndef GFX_ASSETS_GEOMETRY_RECORDS_GLSL\n"
        "#define GFX_ASSETS_GEOMETRY_RECORDS_GLSL\n\n";
    const auto constant = [&text](std::string_view name, std::uint32_t value, std::string_view description)
    { std::format_to(std::back_inserter(text), "#define GFX_{} 0x{:08X}u // {}\n", name, value, description); };
    constant("GEOMETRY_NO_GROUP", GEOMETRY_NO_GROUP, "a cluster of the finest level refines no group");
    constant("GEOMETRY_ERROR_STEPS", GEOMETRY_ERROR_STEPS, "error codes a power of two");
    constant("GEOMETRY_ERROR_OFFSET", GEOMETRY_ERROR_OFFSET, "code c stands for 2^(c / steps - offset)");
    constant("GEOMETRY_ERROR_INFINITE", GEOMETRY_ERROR_INFINITE, "the infinite error's code");
    constant("GEOMETRY_PAGE_VALID", GEOMETRY_PAGE_VALID, "an entry naming a resident page");
    constant("GEOMETRY_PAGE_SLOT_MASK", GEOMETRY_PAGE_SLOT_MASK, "an entry's pool slot");
    constant("GEOMETRY_RECORD_LIVE", GEOMETRY_RECORD_LIVE, "a page-table record's flag: the geometry is streamed");
    constant("GEOMETRY_CHILD_EMPTY", std::to_underlying(GeometryChildKind::EMPTY), "a hierarchy child holding nothing");
    constant("GEOMETRY_CHILD_NODE", std::to_underlying(GeometryChildKind::NODE), "a hierarchy child naming a node");
    constant("GEOMETRY_CHILD_GROUP", std::to_underlying(GeometryChildKind::GROUP), "a hierarchy child naming groups");
    constant("GEOMETRY_ATTRIBUTE_NORMAL", std::to_underlying(GeometryAttribute::NORMAL), "vertices hold an octahedral normal");
    constant("GEOMETRY_ATTRIBUTE_UV0", std::to_underlying(GeometryAttribute::UV0), "vertices hold a texture coordinate");
    for (std::uint32_t kind = 0; kind < ENUMERATOR_COUNT<GeometrySection>; ++kind)
    {
        constant(std::format("GEOMETRY_SECTION_{}", to_string(static_cast<GeometrySection>(kind))), kind, "a section of the head");
    }
    // The error scale's mantissas: geometry_error_value() of the codes of one power of two (the GPU scales them by ldexp(), which
    // is exact, so an error decodes to the CPU's float).
    text += "\n// geometry_error_value(code) = ldexp(mantissa[code % steps], code / steps - offset): the CPU's floats.\n";
    text += "const uint GFX_GEOMETRY_ERROR_MANTISSAS[256] = uint[256](";
    for (std::uint32_t step = 0; step < GEOMETRY_ERROR_STEPS; ++step)
    {
        const float value = geometry_error_value(GEOMETRY_ERROR_OFFSET * GEOMETRY_ERROR_STEPS + step);
        std::format_to(std::back_inserter(text), "{}{}0x{:08X}u", step == 0 ? "" : ",", step % 8 == 0 ? "\n    " : " ", std::bit_cast<std::uint32_t>(value));
    }
    text += ");\n";
    text += gpu_record_glsl(GEOMETRY_GPU_RECORDS);
    text += gpu_record_glsl(GEOMETRY_TABLE_GPU_RECORDS);
    text += "\n#endif // GFX_ASSETS_GEOMETRY_RECORDS_GLSL\n";
    return text;
}

FilesystemGeometryPageReader::FilesystemGeometryPageReader(const VirtualFilesystem& filesystem,
                                                           const GeometryView& view) noexcept
    : m_filesystem{&filesystem}
{
    // The page data's stored range, kept only when its bytes are the page data's.
    const std::optional<VirtualEntry> entry = filesystem.find(view.pages());
    if (!entry || entry->size != view.pages_bytes() || !filesystem.stored_uncompressed(*entry))
    {
        return;
    }
    const std::optional<StoredRange> range = filesystem.stored_range(*entry);
    if (range && range->end - range->first == view.pages_bytes())
    {
        m_range = range;
    }
}

auto
FilesystemGeometryPageReader::read(std::uint64_t offset,
                                   std::span<std::byte> bytes) noexcept -> bool
{
    if (!m_range || offset > m_range->end - m_range->first || m_range->end - m_range->first - offset < bytes.size())
    {
        return false;
    }
    const std::uint64_t at = m_range->first + offset;
    if (!m_range->mapped.empty())
    {
        if (at + bytes.size() > m_range->mapped.size())
        {
            return false;
        }
        std::ranges::copy(m_range->mapped.subspan(static_cast<std::size_t>(at), bytes.size()), bytes.begin());
        return true;
    }

    // A positional read from and to multiples of the pack's alignment.
    const std::uint64_t alignment = std::max<std::uint32_t>(m_range->alignment, 1);
    const std::uint64_t begin = at / alignment * alignment;
    const std::uint64_t length = align_up(at + bytes.size(), alignment) - begin;
    try
    {
        if (m_staging.size() < length)
        {
            m_staging = AlignedBuffer(static_cast<std::size_t>(align_up(length, GEOMETRY_MAXIMUM_READ_ALIGNMENT)),
                                      std::max<std::size_t>(static_cast<std::size_t>(alignment), GEOMETRY_MAXIMUM_READ_ALIGNMENT));
        }
    }
    catch (...)
    {
        return false;
    }
    const auto read = m_filesystem->io().read(m_range->file, begin, m_staging.bytes().first(static_cast<std::size_t>(length)));
    if (!read || *read < (at - begin) + bytes.size())
    {
        return false;
    }
    std::ranges::copy(m_staging.bytes().subspan(static_cast<std::size_t>(at - begin), bytes.size()), bytes.begin());
    return true;
}

} // namespace gfx::assets
