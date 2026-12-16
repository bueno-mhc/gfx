// The AssetManager: the asset table (chunks of slots, structure of arrays; one 64-bit hot word per slot), the entry words
// (one per source entry: the slot of the asset loaded from it, swapped with one compare-and-swap — deduplication), the
// pending and completion stacks, the IO stage (an IO thread, or the pump, driving an asynchronous source's fetches), the
// decoding jobs, and the owning thread's work in pump(): reclamation, publication, filing, cancellation, dispatch under
// budgets, dependencies, uploads and fences, coroutine resumption, stall detection. Profiler scopes "Assets: ...".
module;

#define GFX_PROFILE_CATEGORY ::gfx::profiler::ProfilerCategory::ASSETS
#include <gfx/profiler.hpp>

module gfx.assets.core;

import std;
import gfx.core.enums;
import gfx.core.errors;
import gfx.core.handles;
import gfx.core.jobs;
import gfx.core.log;
import gfx.profiler;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.foundation;

namespace gfx::assets
{

namespace
{

// ================================================================================================= Encodings

// The hot word of a slot: generation in bits 56–63, state in 48–55, type index in 40–47, payload index in 0–31. One
// acquire load of it resolves a handle: generation compared, state read, payload found.
constexpr auto
make_hot(std::uint32_t generation,
         AssetState state,
         std::uint8_t type,
         std::uint32_t payload) noexcept -> std::uint64_t
{
    return (std::uint64_t{generation} << 56U) | (std::uint64_t{std::to_underlying(state)} << 48U) | (std::uint64_t{type} << 40U) | payload;
}

constexpr auto
hot_generation(std::uint64_t hot) noexcept -> std::uint32_t
{
    return static_cast<std::uint32_t>(hot >> 56U);
}

constexpr auto
hot_state(std::uint64_t hot) noexcept -> AssetState
{
    return static_cast<AssetState>((hot >> 48U) & 0xFFU);
}

constexpr auto
hot_type(std::uint64_t hot) noexcept -> std::uint8_t
{
    return static_cast<std::uint8_t>((hot >> 40U) & 0xFFU);
}

constexpr auto
hot_payload(std::uint64_t hot) noexcept -> std::uint32_t
{
    return static_cast<std::uint32_t>(hot & 0xFFFFFFFFULL);
}

/// The hot word @p hot with state @p state.
constexpr auto
with_state(std::uint64_t hot,
           AssetState state) noexcept -> std::uint64_t
{
    return make_hot(hot_generation(hot), state, hot_type(hot), hot_payload(hot));
}

/// A handle's value (as entry words store it): generation << 24 | slot index; 0 for none.
constexpr auto
handle_value(std::uint32_t index,
             std::uint32_t generation) noexcept -> std::uint32_t
{
    return (generation << HANDLE_INDEX_BITS) | index;
}

constexpr auto
value_index(std::uint32_t value) noexcept -> std::uint32_t
{
    return value & MAXIMUM_HANDLE_INDEX;
}

constexpr auto
value_generation(std::uint32_t value) noexcept -> std::uint32_t
{
    return value >> HANDLE_INDEX_BITS;
}

/// The generation after @p generation (1 to MAXIMUM_HANDLE_GENERATION, then 1 again).
constexpr auto
next_generation(std::uint32_t generation) noexcept -> std::uint32_t
{
    return generation >= MAXIMUM_HANDLE_GENERATION ? 1 : generation + 1;
}

/// Reference counts: bit 31 marks a slot being freed (no reference may be taken any more).
constexpr std::uint32_t DEAD_REFERENCES = 1U << 31U;

/// A frame as slots keep it (requests, deadlines, publication, retirement): the low 32 bits of the pump count, compared as
/// serial numbers — exact while the frames compared are less than 2^31 pumps apart.
constexpr auto
frame_word(std::uint64_t frame) noexcept -> std::uint32_t
{
    return static_cast<std::uint32_t>(frame);
}

/// Whether frame word @p first comes before frame word @p second.
constexpr auto
frame_before(std::uint32_t first,
             std::uint32_t second) noexcept -> bool
{
    return static_cast<std::int32_t>(first - second) < 0;
}

/// The frame frame word @p word stands for: the last one at or before @p now with those low bits.
constexpr auto
frame_of(std::uint32_t word,
         std::uint64_t now) noexcept -> std::uint64_t
{
    const std::uint32_t behind = frame_word(now) - word;
    return behind <= now ? now - behind : 0;
}

static_assert(frame_before(0xFFFFFFF0U, 0x10U) && !frame_before(0x10U, 0xFFFFFFF0U), "serial order across the wrap");
static_assert(frame_of(0xFFFFFFFFU, std::uint64_t{1} << 32U) == 0xFFFFFFFFU && frame_of(5, 7) == 5);

/// "No deadline": a request without RequestOptions::deadline_frames is due this many frames after it was made — after every
/// real deadline (at most MAXIMUM_DEADLINE_FRAMES away), and missed only after waiting 2^31 pumps.
constexpr std::uint32_t NO_DEADLINE_FRAMES = (1U << 31U) - 1U;

/// Deadlines further away are clamped to this (serial comparisons stay exact).
constexpr std::uint32_t MAXIMUM_DEADLINE_FRAMES = 1U << 30U;

/// The distinct error messages a manager keeps (slots name theirs with 16 bits); more share the last entry's text.
constexpr std::uint32_t ERROR_MESSAGES = 1024;

/// Load records per chunk of the pool (a chunk is made when every record is in use).
constexpr std::uint32_t RECORD_CHUNK_SHIFT = 8;
constexpr std::uint32_t RECORD_CHUNK_RECORDS = 1U << RECORD_CHUNK_SHIFT;
constexpr std::uint32_t RECORD_CHUNK_MASK = RECORD_CHUNK_RECORDS - 1;

/// The owning thread's lists of slots: one per request priority (QUEUED slots, by deadline then request order), the
/// cached unreferenced slots (those only ever requested at PREFETCH, evicted first, then the others; least recently
/// released first), the decoded slots waiting for their hard dependencies, for their upload, for their copies' fence,
/// and the retired slots (oldest first).
constexpr std::uint8_t LIST_UNREFERENCED_PREFETCH = static_cast<std::uint8_t>(ENUMERATOR_COUNT<RequestPriority>);
constexpr std::uint8_t LIST_UNREFERENCED = LIST_UNREFERENCED_PREFETCH + 1;
constexpr std::uint8_t LIST_DEPENDENCIES = LIST_UNREFERENCED + 1;
constexpr std::uint8_t LIST_UPLOAD = LIST_DEPENDENCIES + 1;
constexpr std::uint8_t LIST_FENCE = LIST_UPLOAD + 1;
constexpr std::uint8_t LIST_RETIRED = LIST_FENCE + 1;
constexpr std::uint8_t LIST_COUNT = LIST_RETIRED + 1;
constexpr std::uint8_t NO_LIST = 0xFF;

constexpr std::uint32_t CHUNK_SHIFT = 12;
static_assert((1U << CHUNK_SHIFT) == ASSET_TABLE_CHUNK_SLOTS);
constexpr std::uint32_t CHUNK_MASK = ASSET_TABLE_CHUNK_SLOTS - 1;

constexpr std::uint32_t PAYLOAD_SHIFT = 8;
static_assert((1U << PAYLOAD_SHIFT) == ASSET_PAYLOAD_CHUNK_ITEMS);
constexpr std::uint32_t PAYLOAD_MASK = ASSET_PAYLOAD_CHUNK_ITEMS - 1;

/// Fetches handed to an asynchronous source, and completions taken from it, per call.
constexpr std::size_t FETCH_BATCH = 64;

/// How long the IO thread waits for fetch completions before it looks for new fetches again.
constexpr std::chrono::microseconds IO_WAIT{250};

/// Unreferenced assets inspected at most per budget eviction (a pump stays short whatever the cache holds).
constexpr std::uint32_t EVICTION_INSPECTIONS = 1024;

/// Queued assets skipped at most per pump because their type is over its budget.
constexpr std::uint32_t BUDGET_SKIPS = 64;

// ================================================================================================= Storage

/// Fields of a slot only the owning thread touches (create_slot() writes requested_time before the owning thread can see
/// the slot). Two words change meaning with the slot's state; the transitions are explicit (start_load(), publish()).
struct SlotOwned
{
    std::uint32_t previous = NO_ASSET_INDEX;
    std::uint32_t next = NO_ASSET_INDEX;
    std::uint8_t list = NO_LIST;
    std::uint8_t depth = 0;
    std::uint8_t dependency_count = 0;
    bool depth_exceeded : 1 = false;
    bool uploaded : 1 = false;
    bool reload_wanted : 1 = false; // a reload asked for while it loaded or reloaded: started after
    bool shadow : 1 = false;        // a reload's slot: loads the new version of its asset (State::reload_links)
    bool reloading : 1 = false;     // an asset whose reload's slot loads (State::reload_links)
    std::uint32_t pins = 0;
    std::uint32_t internal_references = 0;
    std::uint32_t dependencies = NO_ASSET_INDEX;
    std::uint32_t requested_frame = 0; // a frame word
    union
    {
        std::uint32_t filed_deadline;  // QUEUED: the deadline (a frame word) it is filed under
        std::uint32_t version = 0;     // dispatched: the reloads that replaced the asset
    };
    union
    {
        std::uint32_t requested_time = 0; // until published: when it was requested (now_microseconds())
        std::uint32_t ready_frame;        // published: the frame word it was published in; retired: the one it was retired in
    };
};

static_assert(sizeof(SlotOwned) == 36);

/// What a load needs from its dispatch until it is published: where its bytes are (located again at dispatch), its job,
/// its fetch, the times of its stages and its copies' fence. Records come from a pool of chunks the owning thread grows:
/// there are as many as loads between dispatch and publication, not as assets.
struct LoadRecord
{
    SourceLocation location{};
    JobTicket ticket{};
    std::uint64_t token = 0;
    std::uint64_t upload_fence = 0;
    std::uint32_t dispatched_time = 0;
    std::uint32_t fetched_time = 0;
    std::uint32_t decoded_time = 0;
    std::atomic<std::uint32_t> link{NO_ASSET_INDEX}; // the IO queue's, then the completion stack's
    std::atomic<std::uint8_t> handoff{0};
};

struct LoadRecordChunk
{
    std::array<LoadRecord, RECORD_CHUNK_RECORDS> records{};
};

/// The slots of one chunk, structure of arrays: what resolution reads (hot words) apart from what requests, releases, the
/// IO stage, the jobs and the pump touch. 114 bytes a slot (AM10: the prompt's 128 with the entry word).
struct SlotChunk
{
    std::array<std::atomic<std::uint64_t>, ASSET_TABLE_CHUNK_SLOTS> hot{};
    std::array<std::atomic<std::uint32_t>, ASSET_TABLE_CHUNK_SLOTS> references{};
    std::array<std::atomic<std::uint32_t>, ASSET_TABLE_CHUNK_SLOTS> pending_next{}; // a free slot's: the free list's link
    std::array<std::atomic<std::uint32_t>, ASSET_TABLE_CHUNK_SLOTS> deadline{};     // a frame word
    std::array<std::atomic<std::uint64_t>, ASSET_TABLE_CHUNK_SLOTS> bytes{};
    std::array<AssetGuid, ASSET_TABLE_CHUNK_SLOTS> guid{};
    std::array<std::uint32_t, ASSET_TABLE_CHUNK_SLOTS> variant{};
    std::array<std::uint32_t, ASSET_TABLE_CHUNK_SLOTS> entry{};
    std::array<std::uint32_t, ASSET_TABLE_CHUNK_SLOTS> record{};        // its load record (NO_ASSET_INDEX: none)
    std::array<std::uint64_t, ASSET_TABLE_CHUNK_SLOTS> cpu_bytes{};     // owning thread
    std::array<std::uint64_t, ASSET_TABLE_CHUNK_SLOTS> gpu_bytes{};     // owning thread
    std::array<std::uint16_t, ASSET_TABLE_CHUNK_SLOTS> error_message{}; // ErrorMessages' index
    std::array<std::atomic<std::uint8_t>, ASSET_TABLE_CHUNK_SLOTS> pending{};
    std::array<std::atomic<std::uint8_t>, ASSET_TABLE_CHUNK_SLOTS> priority{};
    std::array<std::uint8_t, ASSET_TABLE_CHUNK_SLOTS> constructed{};
    std::array<AssetErrorCode, ASSET_TABLE_CHUNK_SLOTS> error_code{};
    std::array<SlotOwned, ASSET_TABLE_CHUNK_SLOTS> owned{};
};

static_assert(sizeof(SlotChunk) == 114 * ASSET_TABLE_CHUNK_SLOTS);

/// A lock held for a few instructions (the free list's), usable where nothing may throw.
class SpinLock
{
public:
    void lock() noexcept
    {
        while (m_locked.exchange(true, std::memory_order_acquire))
        {
            while (m_locked.load(std::memory_order_relaxed))
            {
                std::this_thread::yield();
            }
        }
    }

    void unlock() noexcept
    {
        m_locked.store(false, std::memory_order_release);
    }

private:
    std::atomic<bool> m_locked{false};
};

/// The error messages slots name: AssetError messages are static strings, each interned once (slots keep 16 bits). Entries
/// are only appended, each published by the count's release; lookups compare the text.
class ErrorMessages
{
public:
    /// The index of @p message (0: empty; when the table is full, the last entry, whose text says so).
    [[nodiscard]] auto intern(std::string_view message) noexcept -> std::uint16_t
    {
        if (message.empty())
        {
            return 0;
        }
        const std::uint32_t known = m_count.load(std::memory_order_acquire);
        if (const std::optional<std::uint16_t> found = find(message, 1, known))
        {
            return *found;
        }
        const std::scoped_lock guard{m_lock};
        const std::uint32_t count = m_count.load(std::memory_order_relaxed);
        if (const std::optional<std::uint16_t> found = find(message, known, count))
        {
            return *found;
        }
        if (count == ERROR_MESSAGES - 1)
        {
            m_messages[count] = "(more distinct error messages than the manager keeps)";
            m_count.store(ERROR_MESSAGES, std::memory_order_release);
            return static_cast<std::uint16_t>(count);
        }
        if (count == ERROR_MESSAGES)
        {
            return static_cast<std::uint16_t>(ERROR_MESSAGES - 1);
        }
        m_messages[count] = message;
        m_count.store(count + 1, std::memory_order_release);
        return static_cast<std::uint16_t>(count);
    }

    /// The text of @p index (an index intern() gave).
    [[nodiscard]] auto message(std::uint16_t index) const noexcept -> std::string_view
    {
        return m_messages[index];
    }

private:
    [[nodiscard]] auto find(std::string_view message,
                            std::uint32_t first,
                            std::uint32_t end) const noexcept -> std::optional<std::uint16_t>
    {
        for (std::uint32_t index = first; index < end; ++index)
        {
            if (m_messages[index] == message)
            {
                return static_cast<std::uint16_t>(index);
            }
        }
        return std::nullopt;
    }

    std::array<std::string_view, ERROR_MESSAGES> m_messages{};
    std::atomic<std::uint32_t> m_count{1};
    SpinLock m_lock{};
};

/// The entry words of ASSET_TABLE_CHUNK_SLOTS source entries: each the handle value of the slot holding the asset loaded
/// from that entry, or 0.
struct EntryChunk
{
    std::array<std::atomic<std::uint32_t>, ASSET_TABLE_CHUNK_SLOTS> slot{};
};

/// A registered asset type: its operations, its payloads (chunks that never move), placeholder, memory and latencies.
struct TypeRecord
{
    AssetTypeOperations operations{};
    AssetTypeOptions options{};
    std::size_t stride = 0;
    std::size_t chunk_bytes = 0;
    std::uint32_t chunk_capacity = 0;
    std::unique_ptr<std::atomic<std::byte*>[]> chunks{};
    std::byte* placeholder = nullptr;
    std::vector<std::uint32_t> free_payloads{}; // owning thread
    std::uint32_t fresh_payloads = 0;          // owning thread
    std::atomic<std::uint64_t> cpu_bytes{0};
    std::atomic<std::uint64_t> gpu_bytes{0};
    std::unique_ptr<LatencyHistogram> latency{};

    [[nodiscard]] auto payload(std::uint32_t index) const noexcept -> std::byte*
    {
        return chunks[index >> PAYLOAD_SHIFT].load(std::memory_order_acquire) + std::size_t{index & PAYLOAD_MASK} * stride;
    }

    /// A payload index (allocating its chunk the first time), or NO_ASSET_PAYLOAD when out of memory or capacity.
    [[nodiscard]] auto allocate_payload() noexcept -> std::uint32_t
    {
        if (!free_payloads.empty())
        {
            const std::uint32_t index = free_payloads.back();
            free_payloads.pop_back();
            return index;
        }
        const std::uint32_t chunk = fresh_payloads >> PAYLOAD_SHIFT;
        if (chunk >= chunk_capacity)
        {
            return NO_ASSET_PAYLOAD;
        }
        if (chunks[chunk].load(std::memory_order_relaxed) == nullptr)
        {
            // A new chunk, and room in the free list for every payload allocated so far (it never needs more: freeing
            // then allocates nothing, whatever the timing of releases).
            auto* memory = static_cast<std::byte*>(::operator new(chunk_bytes, std::align_val_t{operations.alignment}, std::nothrow));
            if (memory == nullptr)
            {
                return NO_ASSET_PAYLOAD;
            }
            try
            {
                free_payloads.reserve(std::size_t{chunk + 1} * ASSET_PAYLOAD_CHUNK_ITEMS);
            }
            catch (...)
            {
                ::operator delete(memory, std::align_val_t{operations.alignment});
                return NO_ASSET_PAYLOAD;
            }
            chunks[chunk].store(memory, std::memory_order_release);
        }
        return fresh_payloads++;
    }

    /// Returns @p index (its payload destroyed or never constructed). Allocates nothing: the free list has room for every
    /// payload allocated.
    void free_payload(std::uint32_t index) noexcept
    {
        free_payloads.push_back(index);
    }

    void release_memory() noexcept
    {
        for (std::uint32_t chunk = 0; chunk < chunk_capacity; ++chunk)
        {
            if (std::byte* memory = chunks[chunk].exchange(nullptr, std::memory_order_relaxed); memory != nullptr)
            {
                ::operator delete(memory, std::align_val_t{operations.alignment});
            }
        }
        if (placeholder != nullptr)
        {
            operations.destroy(placeholder);
            ::operator delete(placeholder, std::align_val_t{operations.alignment});
            placeholder = nullptr;
        }
    }
};

/// A list of slots of the owning thread (links in SlotOwned).
struct SlotList
{
    std::uint32_t head = NO_ASSET_INDEX;
    std::uint32_t tail = NO_ASSET_INDEX;
    std::uint32_t size = 0;
};

/// New slots of one request call, chained through their pending links, pushed at once.
struct PendingChain
{
    std::uint32_t first = NO_ASSET_INDEX;
    std::uint32_t last = NO_ASSET_INDEX;
};

/// The dependencies of a loading asset: its dependencies' handles (each holding a reference) and which are hard. Blocks of
/// three sizes, in chunks that never move (decoders read the handles through a span).
struct DependencyBlocks
{
    static constexpr std::array<std::uint32_t, 3> CAPACITIES{4, 16, MAXIMUM_ASSET_DEPENDENCIES};
    static constexpr std::uint32_t BLOCKS_PER_CHUNK = 256;
    static constexpr std::uint32_t CLASS_SHIFT = 30;
    static constexpr std::uint32_t INDEX_MASK = (1U << CLASS_SHIFT) - 1;

    struct Size
    {
        std::vector<std::unique_ptr<UntypedAssetHandle[]>> chunks{};
        std::vector<std::uint64_t> hard{};
        std::vector<std::uint32_t> free{};
        std::uint32_t fresh = 0;
    };

    std::array<Size, CAPACITIES.size()> sizes{};

    /// A block for @p count handles (filled with null handles), or NO_ASSET_INDEX when out of memory.
    [[nodiscard]] auto allocate(std::uint32_t count) noexcept -> std::uint32_t
    {
        const auto size_class = static_cast<std::uint32_t>(std::ranges::find_if(CAPACITIES, [&](std::uint32_t capacity) { return count <= capacity; }) - CAPACITIES.begin());
        Size& size = sizes[size_class];
        std::uint32_t index = 0;
        if (!size.free.empty())
        {
            index = size.free.back();
            size.free.pop_back();
        }
        else
        {
            try
            {
                if (size.fresh % BLOCKS_PER_CHUNK == 0 && size.fresh / BLOCKS_PER_CHUNK == size.chunks.size())
                {
                    size.chunks.push_back(std::make_unique<UntypedAssetHandle[]>(std::size_t{BLOCKS_PER_CHUNK} * CAPACITIES[size_class]));
                    size.hard.resize(size.chunks.size() * BLOCKS_PER_CHUNK);
                    size.free.reserve(size.chunks.size() * BLOCKS_PER_CHUNK);
                }
            }
            catch (...)
            {
                return NO_ASSET_INDEX;
            }
            index = size.fresh++;
        }
        const std::uint32_t block = (size_class << CLASS_SHIFT) | index;
        std::ranges::fill(handles(block), UntypedAssetHandle{});
        size.hard[index] = 0;
        return block;
    }

    void release(std::uint32_t block) noexcept
    {
        sizes[block >> CLASS_SHIFT].free.push_back(block & INDEX_MASK);
    }

    [[nodiscard]] auto handles(std::uint32_t block) const noexcept -> std::span<UntypedAssetHandle>
    {
        const std::uint32_t size_class = block >> CLASS_SHIFT;
        const std::uint32_t index = block & INDEX_MASK;
        const std::uint32_t capacity = CAPACITIES[size_class];
        return {sizes[size_class].chunks[index / BLOCKS_PER_CHUNK].get() + std::size_t{index % BLOCKS_PER_CHUNK} * capacity, capacity};
    }

    [[nodiscard]] auto hard(std::uint32_t block) noexcept -> std::uint64_t&
    {
        return sizes[block >> CLASS_SHIFT].hard[block & INDEX_MASK];
    }

    [[nodiscard]] auto hard(std::uint32_t block) const noexcept -> std::uint64_t
    {
        return sizes[block >> CLASS_SHIFT].hard[block & INDEX_MASK];
    }
};

constexpr std::string_view ORIGIN = "gfx::assets::CORE";

/// The GUID formatted 8-4-4-4-12 into a log line's arguments.
struct GuidText
{
    AssetGuid guid;
};

} // namespace

} // namespace gfx::assets

template<>
struct std::formatter<gfx::assets::GuidText, char> : std::formatter<std::string_view, char>
{
    auto format(const gfx::assets::GuidText& text,
                std::format_context& context) const
    {
        const gfx::assets::AssetGuid guid = text.guid;
        return std::format_to(context.out(), "{:08x}-{:04x}-{:04x}-{:04x}-{:012x}", guid.high() >> 32U, (guid.high() >> 16U) & 0xFFFFU, guid.high() & 0xFFFFU,
                              guid.low() >> 48U, guid.low() & 0xFFFFFFFFFFFFULL);
    }
};

namespace gfx::assets
{

// ================================================================================================= State

struct AssetManager::State : private HandleIssuer
{
    State(const AssetManagerDescription& description,
          AssetManagerConfiguration resolved)
        : configuration{resolved}
        , source{description.source}
        , jobs{description.jobs}
        , sink{description.gpu}
        , asynchronous{description.source->fetches_asynchronously()}
        , in_flight_limit{resolved.jobs_in_flight + (asynchronous ? resolved.fetches_in_flight : 0)}
        , chunk_capacity{(resolved.maximum_assets + CHUNK_MASK) >> CHUNK_SHIFT}
        , chunks{std::make_unique<std::atomic<SlotChunk*>[]>(chunk_capacity)}
        , entry_chunks{std::make_unique<std::atomic<EntryChunk*>[]>(MAXIMUM_ASSET_SOURCE_ENTRIES >> CHUNK_SHIFT)}
        , record_chunk_capacity{(resolved.maximum_assets + RECORD_CHUNK_MASK) >> RECORD_CHUNK_SHIFT}
        , record_chunks{std::make_unique<std::atomic<LoadRecordChunk*>[]>(record_chunk_capacity)}
        , start{std::chrono::steady_clock::now()}
    {
        io_waiting.reserve(in_flight_limit);
        reload_links.reserve(RELOAD_LINKS_RESERVED);
    }

    ~State()
    {
        for (std::uint32_t chunk = 0; chunk < (MAXIMUM_ASSET_SOURCE_ENTRIES >> CHUNK_SHIFT); ++chunk)
        {
            delete entry_chunks[chunk].exchange(nullptr, std::memory_order_relaxed);
        }
        for (std::uint32_t chunk = 0; chunk < record_chunk_capacity; ++chunk)
        {
            delete record_chunks[chunk].exchange(nullptr, std::memory_order_relaxed);
        }
    }

    State(const State&) = delete;
    auto operator=(const State&) -> State& = delete;

    /// Reload links kept without allocating (more reloads at once allocate).
    static constexpr std::size_t RELOAD_LINKS_RESERVED = 64;

    // ------------------------------------------------------------------------------------------------- Configuration

    AssetManagerConfiguration configuration;
    AssetSource* source = nullptr;
    JobScheduler* jobs = nullptr;
    GpuSink* sink = nullptr;
    bool asynchronous = false;
    std::uint32_t in_flight_limit = 0;
    std::vector<JobTicket> unfinished_tickets{}; ///< Tickets of jobs that pushed their completion but had not returned yet.

    // ------------------------------------------------------------------------------------------------- Table

    std::uint32_t chunk_capacity = 0;
    std::unique_ptr<std::atomic<SlotChunk*>[]> chunks;
    std::atomic<std::uint32_t> fresh{0};
    SpinLock free_lock{};                        // the free list: freed slots oldest first, linked through pending_next
    std::uint32_t free_head = NO_ASSET_INDEX;    // free_lock
    std::uint32_t free_tail = NO_ASSET_INDEX;    // free_lock
    std::atomic<std::uint32_t> free_count{0};
    std::unique_ptr<std::atomic<EntryChunk*>[]> entry_chunks;
    std::uint32_t record_chunk_capacity = 0;
    std::unique_ptr<std::atomic<LoadRecordChunk*>[]> record_chunks;
    std::atomic<std::uint32_t> record_chunk_count{0};
    std::uint32_t fresh_records = 0;             // owning thread
    std::vector<std::uint32_t> free_records{};   // owning thread: room for every record made, reserved with each chunk
    ErrorMessages messages{};
    std::array<TypeRecord, MAXIMUM_ASSET_TYPES> types{};
    std::atomic<std::uint32_t> type_count{0};
    std::chrono::steady_clock::time_point start;

    // ------------------------------------------------------------------------------------------------- Stacks

    IndexStack pending{};
    IndexStack completions{};

    // ------------------------------------------------------------------------------------------------- IO stage

    IndexStack io_queue{};                       // dispatched slots to fetch (links: their load records')
    std::atomic<std::uint32_t> io_signal{0};     // bumped when the queue gets work or the stage must stop
    std::atomic<bool> io_stopping{false};
    std::vector<std::uint32_t> io_waiting{};     // IO stage: taken, not yet accepted by the source
    std::size_t io_waiting_first = 0;            // IO stage
    std::uint32_t io_in_flight = 0;              // IO stage: accepted, completion not taken
    std::atomic<std::uint32_t> fetching{0};
    std::array<FetchRequest, FETCH_BATCH> io_batch{};
    std::array<FetchCompletion, FETCH_BATCH> io_done{};
    std::jthread io_thread{};

    // ------------------------------------------------------------------------------------------------- Owning thread

    std::array<SlotList, LIST_COUNT> lists{};
    std::uint32_t in_flight = 0;
    std::thread::id owner{};
    bool pumping = false;
    std::atomic<std::uint64_t> frame{0};
    AssetCompletion* waiting_head = nullptr;
    AssetCompletion* waiting_tail = nullptr;
    AssetCompletion* ready_head = nullptr;
    AssetCompletion* ready_tail = nullptr;
    std::atomic<std::uint32_t> waiting_count{0};
    std::atomic<const AssetRedirects*> redirects{nullptr};
    std::unique_ptr<AssetRedirects> current_redirects{};
    std::vector<std::pair<std::uint64_t, std::unique_ptr<AssetRedirects>>> retired_redirects{};
    DependencyBlocks dependency_blocks{};
    std::array<AssetDependency, MAXIMUM_ASSET_DEPENDENCIES> declared{};
    std::vector<AssetReload> reload_events{};    // the reloads that ended in the last pump
    std::vector<std::pair<std::uint32_t, std::uint32_t>> reload_links{}; // (asset, its reload's slot) for each reload running
    std::uint64_t last_fence = 0;
    bool fence_contract_reported = false;

    // ------------------------------------------------------------------------------------------------- Counters

    mutable ShardedCounter requests{};
    mutable ShardedCounter deduplicated{};
    mutable ShardedCounter capacity_failures{};
    mutable ShardedCounter stale_handles{};
    mutable ShardedCounter placeholders_served{};
    mutable ShardedCounter request_stalls{};
    std::atomic<std::uint64_t> started{0};
    std::atomic<std::uint64_t> ready{0};
    std::atomic<std::uint64_t> failed{0};
    std::atomic<std::uint64_t> cancelled{0};
    std::atomic<std::uint64_t> evicted{0};
    std::atomic<std::uint64_t> deadlines_missed{0};
    std::atomic<std::uint64_t> bytes_dispatched{0};
    std::atomic<std::uint64_t> dependency_requests{0};
    std::atomic<std::uint64_t> dependency_failures{0};
    std::atomic<std::uint64_t> uploads{0};
    std::atomic<std::uint64_t> upload_deferrals{0};
    std::atomic<std::uint64_t> budget_deferrals{0};
    std::atomic<std::uint64_t> overcommits{0};
    std::atomic<std::uint64_t> budget_evictions{0};
    std::atomic<std::uint64_t> stalls{0};
    std::atomic<std::uint64_t> reloads_started{0};
    std::atomic<std::uint64_t> reloads_done{0};
    std::atomic<std::uint64_t> reload_failures{0};
    std::atomic<std::uint32_t> reloading{0};
    std::atomic<std::int64_t> longest_pump{0};
    std::atomic<std::uint64_t> cpu_bytes{0};
    std::atomic<std::uint64_t> gpu_bytes{0};
    std::atomic<std::uint32_t> live{0};
    std::atomic<std::uint32_t> queued{0};
    std::atomic<std::uint32_t> in_flight_count{0};
    std::atomic<std::uint32_t> unreferenced{0};
    std::atomic<std::uint32_t> waiting_dependencies{0};
    std::atomic<std::uint32_t> uploading{0};
    std::atomic<std::uint32_t> fenced{0};
    std::atomic<std::uint32_t> pinned{0};
    std::atomic<std::uint32_t> slot_chunk_count{0};
    std::atomic<std::uint32_t> entry_chunk_count{0};
    std::array<LatencyHistogram, ENUMERATOR_COUNT<LatencyStage>> stage_latency{};
    std::array<LatencyHistogram, ENUMERATOR_COUNT<RequestPriority>> priority_latency{};

    /// Bytes of metadata allocated: slot chunks, entry chunks, load-record chunks with their free list's room, the chunk
    /// pointer arrays and the error messages.
    [[nodiscard]] auto metadata_bytes() const noexcept -> std::uint64_t
    {
        const std::uint64_t record_chunk_total = record_chunk_count.load(std::memory_order_relaxed);
        return std::uint64_t{slot_chunk_count.load(std::memory_order_relaxed)} * sizeof(SlotChunk)
               + std::uint64_t{entry_chunk_count.load(std::memory_order_relaxed)} * sizeof(EntryChunk)
               + record_chunk_total * (sizeof(LoadRecordChunk) + RECORD_CHUNK_RECORDS * sizeof(std::uint32_t))
               + std::uint64_t{chunk_capacity} * sizeof(std::atomic<SlotChunk*>)
               + std::uint64_t{MAXIMUM_ASSET_SOURCE_ENTRIES >> CHUNK_SHIFT} * sizeof(std::atomic<EntryChunk*>)
               + std::uint64_t{record_chunk_capacity} * sizeof(std::atomic<LoadRecordChunk*>) + sizeof(ErrorMessages);
    }

    /// Microseconds since the manager was made (32 bits: differences stay exact for 71 minutes).
    [[nodiscard]] auto now_microseconds() const noexcept -> std::uint32_t
    {
        return static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
    }

    // ------------------------------------------------------------------------------------------------- Slots

    [[nodiscard]] auto chunk_of(std::uint32_t index) const noexcept -> SlotChunk*
    {
        return chunks[index >> CHUNK_SHIFT].load(std::memory_order_acquire);
    }

    [[nodiscard]] auto owned(std::uint32_t index) const noexcept -> SlotOwned&
    {
        return chunk_of(index)->owned[index & CHUNK_MASK];
    }

    [[nodiscard]] auto type_of(std::uint32_t index) noexcept -> TypeRecord&
    {
        return types[hot_type(chunk_of(index)->hot[index & CHUNK_MASK].load(std::memory_order_relaxed))];
    }

    // ------------------------------------------------------------------------------------------------- Load records

    /// The load record of @p index (dispatched, not yet published).
    [[nodiscard]] auto record_of(std::uint32_t index) const noexcept -> LoadRecord&
    {
        const std::uint32_t record = chunk_of(index)->record[index & CHUNK_MASK];
        return record_chunks[record >> RECORD_CHUNK_SHIFT].load(std::memory_order_acquire)->records[record & RECORD_CHUNK_MASK];
    }

    /// Gives @p index a load record, reset (owning thread); false when memory runs out. A new chunk reserves room in the free
    /// list for its records, so records going back never allocate.
    auto take_record(std::uint32_t index) noexcept -> bool
    {
        std::uint32_t record = NO_ASSET_INDEX;
        if (!free_records.empty())
        {
            record = free_records.back();
            free_records.pop_back();
        }
        else
        {
            const std::uint32_t chunk = fresh_records >> RECORD_CHUNK_SHIFT;
            if ((fresh_records & RECORD_CHUNK_MASK) == 0)
            {
                if (chunk >= record_chunk_capacity)
                {
                    return false;
                }
                try
                {
                    free_records.reserve(std::size_t{fresh_records} + RECORD_CHUNK_RECORDS);
                    record_chunks[chunk].store(new LoadRecordChunk{}, std::memory_order_release);
                }
                catch (...)
                {
                    return false;
                }
                record_chunk_count.fetch_add(1, std::memory_order_relaxed);
            }
            record = fresh_records++;
        }
        chunk_of(index)->record[index & CHUNK_MASK] = record;
        LoadRecord& load = record_of(index);
        load.location = SourceLocation{};
        load.ticket = JobTicket{};
        load.token = 0;
        load.upload_fence = 0;
        load.dispatched_time = 0;
        load.fetched_time = 0;
        load.decoded_time = 0;
        load.link.store(NO_ASSET_INDEX, std::memory_order_relaxed);
        load.handoff.store(0, std::memory_order_relaxed);
        return true;
    }

    /// Returns @p index's load record, if it has one (owning thread; never allocates).
    void give_back_record(std::uint32_t index) noexcept
    {
        std::uint32_t& record = chunk_of(index)->record[index & CHUNK_MASK];
        if (record != NO_ASSET_INDEX)
        {
            free_records.push_back(record);
            record = NO_ASSET_INDEX;
        }
    }

    // ------------------------------------------------------------------------------------------------- Free list

    /// The slot freed longest ago, or NO_ASSET_INDEX (any thread).
    auto take_free_slot() noexcept -> std::uint32_t
    {
        if (free_count.load(std::memory_order_acquire) == 0)
        {
            return NO_ASSET_INDEX;
        }
        const std::scoped_lock guard{free_lock};
        const std::uint32_t index = free_head;
        if (index != NO_ASSET_INDEX)
        {
            free_head = pending_link(index).load(std::memory_order_relaxed);
            if (free_head == NO_ASSET_INDEX)
            {
                free_tail = NO_ASSET_INDEX;
            }
            free_count.fetch_sub(1, std::memory_order_relaxed);
        }
        return index;
    }

    /// Puts @p index (its chunk made, nothing linked through it) at the end of the free list (any thread).
    void give_free_slot(std::uint32_t index) noexcept
    {
        pending_link(index).store(NO_ASSET_INDEX, std::memory_order_relaxed);
        const std::scoped_lock guard{free_lock};
        if (free_tail != NO_ASSET_INDEX)
        {
            pending_link(free_tail).store(index, std::memory_order_relaxed);
        }
        else
        {
            free_head = index;
        }
        free_tail = index;
        free_count.fetch_add(1, std::memory_order_release);
    }

    /// The frame word a request with @p deadline_frames (0: none) made now is due by.
    [[nodiscard]] auto deadline_after(std::uint32_t deadline_frames) const noexcept -> std::uint32_t
    {
        return frame_word(frame.load(std::memory_order_relaxed)) + (deadline_frames == 0 ? NO_DEADLINE_FRAMES : std::min(deadline_frames, MAXIMUM_DEADLINE_FRAMES));
    }

    /// The chunk of @p index, allocated by the first thread that needs it; nullptr when memory runs out.
    auto ensure_chunk(std::uint32_t index) noexcept -> SlotChunk*
    {
        std::atomic<SlotChunk*>& pointer = chunks[index >> CHUNK_SHIFT];
        SlotChunk* chunk = pointer.load(std::memory_order_acquire);
        if (chunk != nullptr)
        {
            return chunk;
        }
        auto* created = new (std::nothrow) SlotChunk();
        if (created == nullptr)
        {
            return nullptr;
        }
        if (pointer.compare_exchange_strong(chunk, created, std::memory_order_acq_rel, std::memory_order_acquire))
        {
            slot_chunk_count.fetch_add(1, std::memory_order_relaxed);
            return created;
        }
        delete created;
        return chunk;
    }

    /// The word of source entry @p entry (its chunk allocated by the first thread that needs it); nullptr when out of range
    /// or out of memory (requests of it are then not deduplicated).
    auto entry_word(std::uint32_t entry) noexcept -> std::atomic<std::uint32_t>*
    {
        if (entry >= MAXIMUM_ASSET_SOURCE_ENTRIES)
        {
            return nullptr;
        }
        std::atomic<EntryChunk*>& pointer = entry_chunks[entry >> CHUNK_SHIFT];
        EntryChunk* chunk = pointer.load(std::memory_order_acquire);
        if (chunk == nullptr)
        {
            auto* created = new (std::nothrow) EntryChunk();
            if (created == nullptr)
            {
                return nullptr;
            }
            if (pointer.compare_exchange_strong(chunk, created, std::memory_order_acq_rel, std::memory_order_acquire))
            {
                chunk = created;
                entry_chunk_count.fetch_add(1, std::memory_order_relaxed);
            }
            else
            {
                delete created;
            }
        }
        return &chunk->slot[entry & CHUNK_MASK];
    }

    /// A slot holding a new QUEUED asset with one reference (the caller's), or 0 when the table is full. Its pending flag
    /// is set: the caller pushes it. @p refusal (when set) fails it at its dispatch.
    auto create_slot(std::uint8_t type,
                     const AssetKey& key,
                     const SourceLocation& location,
                     const AssetError& refusal,
                     RequestPriority priority,
                     std::uint32_t deadline) noexcept -> std::uint32_t
    {
        // A freed slot first (the one freed longest ago: its generation wraps late), else one never used.
        std::uint32_t index = take_free_slot();
        if (index == NO_ASSET_INDEX)
        {
            std::uint32_t next = fresh.load(std::memory_order_relaxed);
            do
            {
                if (next >= configuration.maximum_assets)
                {
                    return 0;
                }
            } while (!fresh.compare_exchange_weak(next, next + 1, std::memory_order_relaxed));
            index = next;
        }
        SlotChunk* chunk = ensure_chunk(index);
        if (chunk == nullptr)
        {
            // Out of memory for a new chunk (a freed slot's chunk exists): this index is lost, the table holds one slot fewer.
            return 0;
        }

        // A reused slot keeps the generation its reclamation bumped to; a fresh one starts at 1. Where its bytes are is found
        // again at its dispatch: the slot keeps its entry (deduplication) and size (progress, budgets).
        const std::uint32_t at = index & CHUNK_MASK;
        const std::uint32_t generation = std::max(1U, hot_generation(chunk->hot[at].load(std::memory_order_relaxed)));
        chunk->guid[at] = key.guid;
        chunk->variant[at] = key.variant;
        chunk->entry[at] = refusal ? NO_ASSET_INDEX : location.entry;
        chunk->record[at] = NO_ASSET_INDEX;
        chunk->priority[at].store(std::to_underlying(priority), std::memory_order_relaxed);
        chunk->deadline[at].store(deadline, std::memory_order_relaxed);
        chunk->bytes[at].store(refusal ? 0 : location.size, std::memory_order_relaxed);
        chunk->error_code[at] = refusal.code;
        chunk->error_message[at] = messages.intern(refusal.message);
        chunk->constructed[at] = 0;
        chunk->owned[at].requested_time = now_microseconds();
        chunk->pending[at].store(1, std::memory_order_relaxed);
        chunk->hot[at].store(make_hot(generation, AssetState::QUEUED, type, NO_ASSET_PAYLOAD), std::memory_order_release);
        chunk->references[at].store(1, std::memory_order_release);
        live.fetch_add(1, std::memory_order_relaxed);
        return handle_value(index, generation);
    }

    /// Returns a slot create_slot() made that lost the race to be published (its handle never escaped).
    void discard_slot(std::uint32_t value) noexcept
    {
        const std::uint32_t index = value_index(value);
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        chunk.references[at].store(DEAD_REFERENCES, std::memory_order_relaxed);
        chunk.pending[at].store(0, std::memory_order_relaxed);
        chunk.hot[at].store(make_hot(value_generation(value), AssetState::UNLOADED, NO_ASSET_TYPE, NO_ASSET_PAYLOAD), std::memory_order_release);
        live.fetch_sub(1, std::memory_order_relaxed);
        give_free_slot(index);
    }

    /// Takes a reference on @p value's slot unless it is being freed or holds another asset now.
    auto try_acquire(std::uint32_t value) noexcept -> bool
    {
        const std::uint32_t index = value_index(value);
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        std::uint32_t count = chunk.references[at].load(std::memory_order_relaxed);
        do
        {
            if ((count & DEAD_REFERENCES) != 0)
            {
                return false;
            }
        } while (!chunk.references[at].compare_exchange_weak(count, count + 1, std::memory_order_acquire, std::memory_order_relaxed));

        // Reclaimed and reused for another asset meanwhile: the reference taken goes back.
        if (hot_generation(chunk.hot[at].load(std::memory_order_acquire)) != value_generation(value))
        {
            release_index(index);
            return false;
        }
        return true;
    }

    /// Drops a reference; the last one tells the owning thread (a queued request is cancelled, a cached asset becomes
    /// evictable).
    void release_index(std::uint32_t index) noexcept
    {
        SlotChunk& chunk = *chunk_of(index);
        if (chunk.references[index & CHUNK_MASK].fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            push_pending(index);
        }
    }

    /// Tells the owning thread to look at @p index again (once: a slot already pending is not pushed twice).
    void push_pending(std::uint32_t index) noexcept
    {
        SlotChunk& chunk = *chunk_of(index);
        if (chunk.pending[index & CHUNK_MASK].exchange(1, std::memory_order_acq_rel) == 0)
        {
            pending.push(index, [this](std::uint32_t linked) -> std::atomic<std::uint32_t>& { return pending_link(linked); });
        }
    }

    [[nodiscard]] auto pending_link(std::uint32_t index) const noexcept -> std::atomic<std::uint32_t>&
    {
        return chunk_of(index)->pending_next[index & CHUNK_MASK];
    }

    [[nodiscard]] auto completion_link(std::uint32_t index) const noexcept -> std::atomic<std::uint32_t>&
    {
        return record_of(index).link;
    }

    /// Makes the request more urgent when @p priority or @p deadline is (atomic minimums, deadlines in serial order), and
    /// tells the owning thread.
    void raise(std::uint32_t index,
               RequestPriority priority,
               std::uint32_t deadline) noexcept
    {
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        bool raised = false;
        std::uint8_t current = chunk.priority[at].load(std::memory_order_relaxed);
        while (std::to_underlying(priority) < current)
        {
            if (chunk.priority[at].compare_exchange_weak(current, std::to_underlying(priority), std::memory_order_relaxed))
            {
                raised = true;
                break;
            }
        }
        std::uint32_t current_deadline = chunk.deadline[at].load(std::memory_order_relaxed);
        while (frame_before(deadline, current_deadline))
        {
            if (chunk.deadline[at].compare_exchange_weak(current_deadline, deadline, std::memory_order_relaxed))
            {
                raised = true;
                break;
            }
        }
        if (raised)
        {
            push_pending(index);
        }
    }

    // ------------------------------------------------------------------------------------------------- Requests

    /// The slot of (@p key, @p type): the source locates the key (or @p known gives where), the asset of its entry gets a
    /// reference (raised to @p priority and @p deadline), or a new slot takes the entry's word and joins @p chain; 0 when
    /// the table is full. A key the source does not know, or of another type, gets a slot of its own that fails at its
    /// dispatch (no entry: not deduplicated).
    auto request(std::uint8_t type,
                 const AssetKey& key,
                 RequestPriority priority,
                 std::uint32_t deadline,
                 PendingChain& chain,
                 const std::expected<SourceLocation, AssetError>* known = nullptr) noexcept -> std::uint32_t
    {
        // Where it is, and whether it is what is asked for.
        requests.add();
        const std::expected<SourceLocation, AssetError> located = known != nullptr ? *known : source->locate(key);
        AssetError refusal{};
        if (!located)
        {
            refusal = located.error();
            if (refusal.code == AssetErrorCode::NONE)
            {
                refusal.code = AssetErrorCode::NOT_FOUND;
            }
        }
        else if (located->type != types[type].operations.id)
        {
            refusal = AssetError{.code = AssetErrorCode::WRONG_TYPE, .message = "the source holds an asset of another type"};
        }
        std::atomic<std::uint32_t>* word = !refusal ? entry_word(located->entry) : nullptr;

        // Without an entry: a slot of its own.
        const SourceLocation location = located ? *located : SourceLocation{};
        if (word == nullptr)
        {
            const std::uint32_t value = create_slot(type, key, location, refusal, priority, deadline);
            if (value == 0)
            {
                capacity_failures.add();
                return 0;
            }
            append(chain, value_index(value));
            return value;
        }

        // The entry's asset with a reference taken, or a new slot in the entry's word (replacing one being freed).
        while (true)
        {
            std::uint32_t value = word->load(std::memory_order_acquire);
            if (value != 0 && try_acquire(value))
            {
                deduplicated.add();
                raise(value_index(value), priority, deadline);
                return value;
            }
            const std::uint32_t created = create_slot(type, key, location, refusal, priority, deadline);
            if (created == 0)
            {
                capacity_failures.add();
                return 0;
            }
            if (word->compare_exchange_strong(value, created, std::memory_order_acq_rel, std::memory_order_acquire))
            {
                append(chain, value_index(created));
                return created;
            }
            discard_slot(created);
        }
    }

    void append(PendingChain& chain,
                std::uint32_t index) noexcept
    {
        if (chain.last != NO_ASSET_INDEX)
        {
            pending_link(chain.last).store(index, std::memory_order_relaxed);
        }
        else
        {
            chain.first = index;
        }
        chain.last = index;
    }

    /// Pushes the new slots of one request call with one atomic operation.
    void push(const PendingChain& chain) noexcept
    {
        if (chain.first != NO_ASSET_INDEX)
        {
            pending.push_chain(chain.first, chain.last, [this](std::uint32_t linked) -> std::atomic<std::uint32_t>& { return pending_link(linked); });
        }
    }

    [[nodiscard]] auto resolve_guid(AssetGuid guid) const noexcept -> AssetGuid
    {
        const AssetRedirects* table = redirects.load(std::memory_order_acquire);
        return table != nullptr ? table->resolve(guid) : guid;
    }

    [[nodiscard]] auto deadline_of(const RequestOptions& options) const noexcept -> std::uint32_t
    {
        return deadline_after(options.deadline_frames);
    }

    [[nodiscard]] auto handle_of(std::uint32_t value) const -> UntypedAssetHandle
    {
        return value == 0 ? UntypedAssetHandle{} : UntypedAssetHandle::create(handle_key(), value_index(value), value_generation(value));
    }

    [[nodiscard]] auto value_of(UntypedAssetHandle handle) const noexcept -> std::uint32_t
    {
        return handle ? handle_value(handle.index(handle_key()), handle.generation(handle_key())) : 0;
    }

    [[nodiscard]] static auto index_of(UntypedAssetHandle handle) noexcept -> std::uint32_t
    {
        return handle.index(handle_key());
    }

    /// The hot word of @p handle's slot when the handle is current; std::nullopt when null, out of range or stale.
    [[nodiscard]] auto current_hot(UntypedAssetHandle handle) const noexcept -> std::optional<std::uint64_t>
    {
        if (!handle)
        {
            return std::nullopt;
        }
        const std::uint32_t index = handle.index(handle_key());
        if (index >= configuration.maximum_assets)
        {
            return std::nullopt;
        }
        const SlotChunk* chunk = chunk_of(index);
        if (chunk == nullptr)
        {
            return std::nullopt;
        }
        const std::uint64_t hot = chunk->hot[index & CHUNK_MASK].load(std::memory_order_acquire);
        if (hot_generation(hot) != handle.generation(handle_key()))
        {
            return std::nullopt;
        }
        return hot;
    }

    // ------------------------------------------------------------------------------------------------- Lists (owning thread)

    void link_back(std::uint8_t list,
                   std::uint32_t index) noexcept
    {
        SlotOwned& slot = owned(index);
        SlotList& target = lists[list];
        slot.list = list;
        slot.next = NO_ASSET_INDEX;
        slot.previous = target.tail;
        if (target.tail != NO_ASSET_INDEX)
        {
            owned(target.tail).next = index;
        }
        else
        {
            target.head = index;
        }
        target.tail = index;
        ++target.size;
    }

    /// Inserts @p index into priority list @p list by deadline (equal deadlines in request order).
    void insert_by_deadline(std::uint8_t list,
                            std::uint32_t index,
                            std::uint32_t deadline) noexcept
    {
        SlotList& target = lists[list];
        std::uint32_t after = target.tail;
        while (after != NO_ASSET_INDEX && frame_before(deadline, owned(after).filed_deadline))
        {
            after = owned(after).previous;
        }
        SlotOwned& slot = owned(index);
        slot.list = list;
        slot.filed_deadline = deadline;
        slot.previous = after;
        slot.next = after != NO_ASSET_INDEX ? owned(after).next : target.head;
        if (slot.next != NO_ASSET_INDEX)
        {
            owned(slot.next).previous = index;
        }
        else
        {
            target.tail = index;
        }
        if (after != NO_ASSET_INDEX)
        {
            owned(after).next = index;
        }
        else
        {
            target.head = index;
        }
        ++target.size;
    }

    void unlink(std::uint32_t index) noexcept
    {
        SlotOwned& slot = owned(index);
        if (slot.list == NO_LIST)
        {
            return;
        }
        SlotList& source_list = lists[slot.list];
        if (slot.previous != NO_ASSET_INDEX)
        {
            owned(slot.previous).next = slot.next;
        }
        else
        {
            source_list.head = slot.next;
        }
        if (slot.next != NO_ASSET_INDEX)
        {
            owned(slot.next).previous = slot.previous;
        }
        else
        {
            source_list.tail = slot.previous;
        }
        --source_list.size;
        slot.list = NO_LIST;
        slot.previous = NO_ASSET_INDEX;
        slot.next = NO_ASSET_INDEX;
    }

    /// Files @p index (published, nobody references it) among the cached assets: those only ever requested at PREFETCH
    /// apart (evicted first).
    void link_unreferenced(std::uint32_t index) noexcept
    {
        unlink(index);
        const bool prefetch = chunk_of(index)->priority[index & CHUNK_MASK].load(std::memory_order_relaxed) == std::to_underlying(RequestPriority::PREFETCH);
        link_back(prefetch ? LIST_UNREFERENCED_PREFETCH : LIST_UNREFERENCED, index);
    }

    [[nodiscard]] static constexpr auto is_unreferenced_list(std::uint8_t list) noexcept -> bool
    {
        return list == LIST_UNREFERENCED || list == LIST_UNREFERENCED_PREFETCH;
    }

    // ------------------------------------------------------------------------------------------------- Memory accounting (owning thread)

    /// Counts @p bytes of @p tier for @p index (its type's and the manager's totals follow).
    void account(std::uint32_t index,
                 MemoryTier tier,
                 std::uint64_t bytes) noexcept
    {
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        TypeRecord& type = type_of(index);
        std::uint64_t& held = tier == MemoryTier::CPU ? chunk.cpu_bytes[at] : chunk.gpu_bytes[at];
        std::atomic<std::uint64_t>& type_total = tier == MemoryTier::CPU ? type.cpu_bytes : type.gpu_bytes;
        std::atomic<std::uint64_t>& total = tier == MemoryTier::CPU ? cpu_bytes : gpu_bytes;
        type_total.fetch_add(bytes - held, std::memory_order_relaxed);
        total.fetch_add(bytes - held, std::memory_order_relaxed);
        held = bytes;
    }

    /// Whether @p bytes more of @p tier for an asset of @p type stay within the budgets.
    [[nodiscard]] auto fits(MemoryTier tier,
                            const TypeRecord& type,
                            std::uint64_t bytes) const noexcept -> bool
    {
        const std::uint64_t budget = tier == MemoryTier::CPU ? configuration.budgets.cpu_bytes : configuration.budgets.gpu_bytes;
        const std::uint64_t type_budget = tier == MemoryTier::CPU ? type.options.cpu_budget : type.options.gpu_budget;
        const std::uint64_t used = (tier == MemoryTier::CPU ? cpu_bytes : gpu_bytes).load(std::memory_order_relaxed);
        const std::uint64_t type_used = (tier == MemoryTier::CPU ? type.cpu_bytes : type.gpu_bytes).load(std::memory_order_relaxed);
        return (budget == 0 || used + bytes <= budget) && (type_budget == 0 || type_used + bytes <= type_budget);
    }

    /// Room for @p bytes of @p tier for an asset of type @p type: cached unreferenced assets evicted first; whether it fits.
    auto make_room(MemoryTier tier,
                   std::uint8_t type,
                   std::uint64_t bytes,
                   std::uint64_t now) noexcept -> bool
    {
        if (fits(tier, types[type], bytes))
        {
            return true;
        }
        // Evict whatever holds that tier's memory when the manager's budget is exceeded, the type's own assets when only its
        // budget is (one pass each: assets of other types do not help a type's budget).
        const std::uint64_t budget = tier == MemoryTier::CPU ? configuration.budgets.cpu_bytes : configuration.budgets.gpu_bytes;
        const std::uint64_t used = (tier == MemoryTier::CPU ? cpu_bytes : gpu_bytes).load(std::memory_order_relaxed);
        if (budget != 0 && used + bytes > budget)
        {
            evict_for(tier, NO_ASSET_TYPE, used + bytes - budget, now);
        }
        const TypeRecord& record = types[type];
        const std::uint64_t type_budget = tier == MemoryTier::CPU ? record.options.cpu_budget : record.options.gpu_budget;
        const std::uint64_t type_used = (tier == MemoryTier::CPU ? record.cpu_bytes : record.gpu_bytes).load(std::memory_order_relaxed);
        if (type_budget != 0 && type_used + bytes > type_budget)
        {
            evict_for(tier, type, type_used + bytes - type_budget, now);
        }
        return fits(tier, types[type], bytes);
    }

    /// Evicts cached unreferenced assets holding @p tier memory (of @p type, or any: NO_ASSET_TYPE) until @p bytes are
    /// given back or EVICTION_INSPECTIONS were looked at; the bytes given back.
    auto evict_for(MemoryTier tier,
                   std::uint8_t type,
                   std::uint64_t bytes,
                   std::uint64_t now) noexcept -> std::uint64_t
    {
        std::uint64_t freed = 0;
        std::uint32_t inspected = 0;
        for (const std::uint8_t list : {LIST_UNREFERENCED_PREFETCH, LIST_UNREFERENCED})
        {
            std::uint32_t index = lists[list].head;
            while (index != NO_ASSET_INDEX && freed < bytes && inspected < EVICTION_INSPECTIONS)
            {
                const std::uint32_t next = owned(index).next;
                ++inspected;
                const std::uint64_t held = tier == MemoryTier::CPU ? chunk_of(index)->cpu_bytes[index & CHUNK_MASK] : chunk_of(index)->gpu_bytes[index & CHUNK_MASK];
                if (held > 0 && (type == NO_ASSET_TYPE || hot_type(chunk_of(index)->hot[index & CHUNK_MASK].load(std::memory_order_relaxed)) == type)
                    && evict_one(index, now))
                {
                    freed += held;
                    budget_evictions.fetch_add(1, std::memory_order_relaxed);
                }
                index = next;
            }
        }
        return freed;
    }

    /// Evicts @p index (in an unreferenced list) unless it was referenced meanwhile; whether it was.
    auto evict_one(std::uint32_t index,
                   std::uint64_t now) noexcept -> bool
    {
        unlink(index);
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        std::uint32_t expected = 0;
        if (!chunk.references[at].compare_exchange_strong(expected, DEAD_REFERENCES, std::memory_order_acq_rel))
        {
            return false;
        }
        chunk.hot[at].store(with_state(chunk.hot[at].load(std::memory_order_relaxed), AssetState::EVICTING), std::memory_order_release);
        retire(index, now);
        evicted.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // ------------------------------------------------------------------------------------------------- Retirement (owning thread)

    /// Frees what was retired reclamation_frames ago: GPU parts released, payloads destroyed, generations bumped, slots back
    /// on the free list.
    void reclaim(std::uint64_t now) noexcept
    {
        while (lists[LIST_RETIRED].head != NO_ASSET_INDEX)
        {
            const std::uint32_t index = lists[LIST_RETIRED].head;
            SlotOwned& slot = owned(index);
            if (frame_word(now) - slot.ready_frame < configuration.reclamation_frames) // the frame it was retired
            {
                break;
            }
            unlink(index);
            SlotChunk& chunk = *chunk_of(index);
            const std::uint32_t at = index & CHUNK_MASK;
            const std::uint64_t hot = chunk.hot[at].load(std::memory_order_relaxed);
            if (hot_payload(hot) != NO_ASSET_PAYLOAD)
            {
                TypeRecord& type = types[hot_type(hot)];
                if (chunk.constructed[at] != 0)
                {
                    destroy_payload(index);
                }
                type.free_payload(hot_payload(hot));
            }
            chunk.hot[at].store(make_hot(next_generation(hot_generation(hot)), AssetState::UNLOADED, NO_ASSET_TYPE, NO_ASSET_PAYLOAD),
                                std::memory_order_release);
            slot = SlotOwned{};
            live.fetch_sub(1, std::memory_order_relaxed);
            give_free_slot(index);
        }
        std::erase_if(retired_redirects, [&](const auto& retired) { return retired.first + configuration.reclamation_frames <= now; });
    }

    /// Destroys @p index's constructed payload (its GPU part released first through the sink, which defers the GPU's own
    /// destruction until its copies are done). The payload index stays allocated.
    void destroy_payload(std::uint32_t index) noexcept
    {
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        const std::uint64_t hot = chunk.hot[at].load(std::memory_order_relaxed);
        TypeRecord& type = types[hot_type(hot)];
        std::byte* payload = type.payload(hot_payload(hot));
        SlotOwned& slot = chunk.owned[at];
        if (slot.uploaded && type.operations.release_gpu != nullptr && sink != nullptr)
        {
            type.operations.release_gpu(payload, *sink);
        }
        slot.uploaded = false;
        type.operations.destroy(payload);
        chunk.constructed[at] = 0;
    }

    /// Retires @p index (its entry's word cleared, its references dead): its memory uncounted now, its dependencies
    /// released, reclaimed reclamation_frames frames later.
    void retire(std::uint32_t index,
                std::uint64_t now) noexcept
    {
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        if (chunk.entry[at] != NO_ASSET_INDEX)
        {
            std::uint32_t value = handle_value(index, hot_generation(chunk.hot[at].load(std::memory_order_relaxed)));
            entry_word(chunk.entry[at])->compare_exchange_strong(value, 0, std::memory_order_acq_rel, std::memory_order_relaxed);
        }
        account(index, MemoryTier::CPU, 0);
        account(index, MemoryTier::GPU, 0);
        release_dependencies(index);
        unlink(index);
        give_back_record(index);
        owned(index).ready_frame = frame_word(now); // a retired slot keeps the frame it was retired in its ready frame
        link_back(LIST_RETIRED, index);
    }

    // ------------------------------------------------------------------------------------------------- Dependencies (owning thread)

    /// Releases the references @p index holds on its dependencies (its block goes back).
    void release_dependencies(std::uint32_t index) noexcept
    {
        SlotOwned& slot = owned(index);
        if (slot.dependencies == NO_ASSET_INDEX)
        {
            return;
        }
        for (const UntypedAssetHandle dependency : dependency_blocks.handles(slot.dependencies).first(slot.dependency_count))
        {
            if (dependency)
            {
                --owned(index_of(dependency)).internal_references;
                release_index(index_of(dependency));
            }
        }
        dependency_blocks.release(slot.dependencies);
        slot.dependencies = NO_ASSET_INDEX;
        slot.dependency_count = 0;
    }

    /// Raises @p index's depth in the dependency graph to @p depth, and its dependencies' below it; beyond
    /// MAXIMUM_DEPENDENCY_DEPTH (a cycle, or a chain too deep) it is marked to fail.
    void raise_depth(std::uint32_t index,
                     std::uint32_t depth) noexcept
    {
        SlotOwned& slot = owned(index);
        if (depth <= slot.depth || slot.depth_exceeded)
        {
            return;
        }
        if (depth > MAXIMUM_DEPENDENCY_DEPTH)
        {
            slot.depth_exceeded = true;
            return;
        }
        slot.depth = static_cast<std::uint8_t>(depth);
        if (slot.dependencies != NO_ASSET_INDEX)
        {
            for (const UntypedAssetHandle dependency : dependency_blocks.handles(slot.dependencies).first(slot.dependency_count))
            {
                if (dependency)
                {
                    raise_depth(index_of(dependency), depth + 1);
                }
            }
        }
    }

    /// Requests what @p index declares (its priority and deadline for hard dependencies, LOW at most for soft ones): the
    /// handles held in its block. An error when a hard dependency cannot be requested (unknown, of an unregistered type,
    /// the table full) or the declaration is out of bounds.
    auto request_dependencies(std::uint32_t index) noexcept -> AssetError
    {
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        const AssetKey key{.guid = chunk.guid[at], .variant = chunk.variant[at]};
        const std::uint32_t count = source->dependencies(key, record_of(index).location, declared);
        if (count == 0)
        {
            return AssetError{};
        }
        if (count > MAXIMUM_ASSET_DEPENDENCIES)
        {
            return AssetError{.code = AssetErrorCode::DEPENDENCY_FAILED, .message = "the asset declares more than MAXIMUM_ASSET_DEPENDENCIES dependencies"};
        }
        const std::uint32_t block = dependency_blocks.allocate(count);
        if (block == NO_ASSET_INDEX)
        {
            return AssetError{.code = AssetErrorCode::OUT_OF_MEMORY, .message = "no memory for the asset's dependencies"};
        }
        SlotOwned& slot = chunk.owned[at];
        slot.dependencies = block;
        slot.dependency_count = static_cast<std::uint8_t>(count);
        const std::span<UntypedAssetHandle> handles = dependency_blocks.handles(block);
        const auto priority = static_cast<RequestPriority>(chunk.priority[at].load(std::memory_order_relaxed));
        const std::uint32_t deadline = chunk.deadline[at].load(std::memory_order_relaxed);
        PendingChain chain{};
        AssetError error{};
        for (std::uint32_t dependency = 0; dependency < count; ++dependency)
        {
            const bool hard = has_any(declared[dependency].flags, AssetDependencyFlag::HARD);
            const AssetKey wanted{.guid = resolve_guid(declared[dependency].guid), .variant = declared[dependency].variant};
            const std::expected<SourceLocation, AssetError> located = source->locate(wanted);
            const std::uint8_t type = located ? find_type(located->type) : NO_ASSET_TYPE;
            std::uint32_t value = 0;
            if (type != NO_ASSET_TYPE)
            {
                const RequestPriority wanted_priority = hard ? priority : std::max(priority, RequestPriority::LOW);
                value = request(type, wanted, wanted_priority, hard ? deadline : deadline_after(0), chain, &located);
                dependency_requests.fetch_add(1, std::memory_order_relaxed);
            }
            if (value == 0)
            {
                if (hard && !error)
                {
                    error = AssetError{.code = AssetErrorCode::DEPENDENCY_FAILED,
                                       .message = type == NO_ASSET_TYPE ? "a hard dependency is unknown or of an unregistered type" : "a hard dependency was refused: the table is full"};
                }
                continue;
            }
            handles[dependency] = handle_of(value);
            ++owned(value_index(value)).internal_references;
            if (hard)
            {
                dependency_blocks.hard(block) |= std::uint64_t{1} << dependency;
            }
            raise_depth(value_index(value), std::uint32_t{slot.depth} + 1);
        }
        push(chain);
        return error;
    }

    /// The type index of type id @p type, or NO_ASSET_TYPE.
    [[nodiscard]] auto find_type(AssetTypeId type) const noexcept -> std::uint8_t
    {
        const std::uint32_t count = type_count.load(std::memory_order_acquire);
        for (std::uint32_t index = 0; index < count; ++index)
        {
            if (types[index].operations.id == type)
            {
                return static_cast<std::uint8_t>(index);
            }
        }
        return NO_ASSET_TYPE;
    }

    /// Whether @p index's hard dependencies are all READY (std::nullopt while some load; false when one failed).
    [[nodiscard]] auto dependencies_ready(std::uint32_t index) const noexcept -> std::optional<bool>
    {
        const SlotOwned& slot = owned(index);
        if (slot.dependencies == NO_ASSET_INDEX)
        {
            return true;
        }
        const std::span<UntypedAssetHandle> handles = dependency_blocks.handles(slot.dependencies);
        const std::uint64_t hard = dependency_blocks.hard(slot.dependencies);
        bool waiting = false;
        for (std::uint32_t dependency = 0; dependency < slot.dependency_count; ++dependency)
        {
            if ((hard & (std::uint64_t{1} << dependency)) == 0)
            {
                continue;
            }
            const std::optional<std::uint64_t> hot = current_hot(handles[dependency]);
            if (!hot || hot_state(*hot) == AssetState::LOAD_FAILED || hot_state(*hot) == AssetState::UNLOADED)
            {
                return false;
            }
            waiting = waiting || hot_state(*hot) != AssetState::READY;
        }
        return waiting ? std::nullopt : std::optional<bool>{true};
    }

    // ------------------------------------------------------------------------------------------------- Publication (owning thread)

    /// Publishes @p index: READY with its payload (latencies recorded), or LOAD_FAILED (its payload, never constructed or
    /// destroyed already, freed; its dependencies released). Cached when nobody references it.
    void publish(std::uint32_t index,
                 std::uint64_t now)
    {
        unlink(index);
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        const std::uint64_t hot = chunk.hot[at].load(std::memory_order_acquire);
        TypeRecord& type = types[hot_type(hot)];
        SlotOwned& slot = chunk.owned[at];
        if (slot.shadow)
        {
            give_back_record(index);
            finish_reload(index, now);
            return;
        }
        if (chunk.error_code[at] == AssetErrorCode::NONE)
        {
            record_latencies(index);
            chunk.hot[at].store(with_state(hot, AssetState::READY), std::memory_order_release);
            ready.fetch_add(1, std::memory_order_relaxed);
            if (frame_before(chunk.deadline[at].load(std::memory_order_relaxed), frame_word(now)))
            {
                deadlines_missed.fetch_add(1, std::memory_order_relaxed);
            }
        }
        else
        {
            if (hot_payload(hot) != NO_ASSET_PAYLOAD)
            {
                type.free_payload(hot_payload(hot));
            }
            chunk.hot[at].store(make_hot(hot_generation(hot), AssetState::LOAD_FAILED, hot_type(hot), NO_ASSET_PAYLOAD), std::memory_order_release);
            failed.fetch_add(1, std::memory_order_relaxed);
            account(index, MemoryTier::CPU, 0);
            account(index, MemoryTier::GPU, 0);
            release_dependencies(index);
            if (chunk.error_code[at] == AssetErrorCode::DEPENDENCY_FAILED || chunk.error_code[at] == AssetErrorCode::DEPENDENCY_DEPTH)
            {
                dependency_failures.fetch_add(1, std::memory_order_relaxed);
            }
            if (chunk.error_code[at] != AssetErrorCode::CANCELLED)
            {
                log_message(LogSeverity::WARNING, ORIGIN, "asset {} ({}) failed: {}: {}", GuidText{chunk.guid[at]}, type.operations.name,
                            to_string(chunk.error_code[at]), messages.message(chunk.error_message[at]));
            }
        }
        give_back_record(index);
        slot.ready_frame = frame_word(now);

        // Nobody wants it any more: cached, evictable.
        if (chunk.references[at].load(std::memory_order_acquire) == 0)
        {
            link_unreferenced(index);
        }

        // A reload asked for while it loaded (its bytes may have changed meanwhile).
        if (slot.reload_wanted)
        {
            slot.reload_wanted = false;
            start_reload(index);
        }
    }

    // ------------------------------------------------------------------------------------------------- Reloads (owning thread)

    /// Starts reloading @p index (READY or LOAD_FAILED): a slot of its own loads the new version, holding a reference on
    /// @p index meanwhile; one already loading or reloading reloads after that. Whether there is something to reload.
    auto start_reload(std::uint32_t index) noexcept -> bool
    {
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        const std::uint64_t hot = chunk.hot[at].load(std::memory_order_relaxed);
        SlotOwned& slot = chunk.owned[at];
        const AssetState asset = hot_state(hot);
        if (slot.shadow || asset == AssetState::UNLOADED || asset == AssetState::EVICTING)
        {
            return false;
        }
        if (slot.reloading || (asset != AssetState::READY && asset != AssetState::LOAD_FAILED))
        {
            slot.reload_wanted = true;
            return true;
        }

        // The asset kept while its reload runs (out of the cached lists: it is referenced).
        if (!try_acquire(handle_value(index, hot_generation(hot))))
        {
            return false;
        }
        if (is_unreferenced_list(slot.list))
        {
            unlink(index);
        }
        ++slot.internal_references;

        // Where its bytes are now; a slot for the new version, outside the entry's word (requests keep finding the asset).
        const AssetKey key{.guid = chunk.guid[at], .variant = chunk.variant[at]};
        const std::expected<SourceLocation, AssetError> located = source->locate(key);
        AssetError refusal{};
        if (!located)
        {
            refusal = located.error();
            if (refusal.code == AssetErrorCode::NONE)
            {
                refusal.code = AssetErrorCode::NOT_FOUND;
            }
        }
        else if (located->type != types[hot_type(hot)].operations.id)
        {
            refusal = AssetError{.code = AssetErrorCode::WRONG_TYPE, .message = "the source now holds an asset of another type"};
        }
        const auto priority = static_cast<RequestPriority>(chunk.priority[at].load(std::memory_order_relaxed));
        const std::uint32_t value = create_slot(hot_type(hot), key, located ? *located : SourceLocation{}, refusal, priority, deadline_after(0));
        if (value == 0)
        {
            capacity_failures.add();
            --slot.internal_references;
            release_index(index);
            log_message(LogSeverity::WARNING, ORIGIN, "asset {} ({}) not reloaded: the table is full", GuidText{chunk.guid[at]}, types[hot_type(hot)].operations.name);
            return false;
        }
        const std::uint32_t shadow = value_index(value);
        chunk_of(shadow)->entry[shadow & CHUNK_MASK] = NO_ASSET_INDEX;
        try
        {
            reload_links.emplace_back(index, shadow);
        }
        catch (...)
        {
            // No memory to link them (more reloads at once than RELOAD_LINKS_RESERVED): the reload's slot goes back.
            discard_slot(value);
            --slot.internal_references;
            release_index(index);
            log_message(LogSeverity::WARNING, ORIGIN, "asset {} ({}) not reloaded: no memory", GuidText{chunk.guid[at]}, types[hot_type(hot)].operations.name);
            return false;
        }
        SlotOwned& shadow_slot = owned(shadow);
        shadow_slot.shadow = true;
        shadow_slot.depth = slot.depth;
        shadow_slot.internal_references = 1; // the reference create_slot() gave: the reload's own
        slot.reloading = true;
        slot.reload_wanted = false;
        reloads_started.fetch_add(1, std::memory_order_relaxed);
        reloading.fetch_add(1, std::memory_order_relaxed);
        PendingChain chain{};
        append(chain, shadow);
        push(chain);
        return true;
    }

    /// A reload's slot @p shadow is published: READY → its payload, memory, GPU part, dependencies and location take the
    /// asset's place (the old ones go with the reload's slot, retired); LOAD_FAILED → the asset keeps its version. Either
    /// way the event is recorded and the asset let go (reloaded again when that was asked meanwhile).
    void finish_reload(std::uint32_t shadow,
                       std::uint64_t now) noexcept
    {
        SlotChunk& shadow_chunk = *chunk_of(shadow);
        const std::uint32_t shadow_at = shadow & CHUNK_MASK;
        SlotOwned& shadow_slot = shadow_chunk.owned[shadow_at];
        const auto link = std::ranges::find(reload_links, shadow, &std::pair<std::uint32_t, std::uint32_t>::second);
        const std::uint32_t index = link->first;
        reload_links.erase(link);
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        SlotOwned& slot = chunk.owned[at];
        const std::uint64_t shadow_hot = shadow_chunk.hot[shadow_at].load(std::memory_order_relaxed);
        const std::uint64_t hot = chunk.hot[at].load(std::memory_order_relaxed);
        const TypeRecord& type = types[hot_type(hot)];
        AssetReload event{.handle = handle_of(handle_value(index, hot_generation(hot))),
                          .guid = chunk.guid[at],
                          .variant = chunk.variant[at],
                          .type = type.operations.id,
                          .version = slot.version};
        if (shadow_chunk.error_code[shadow_at] == AssetErrorCode::NONE)
        {
            // The new version in place with one store: get() returns it from now on; the old one stays readable until
            // it is reclaimed with the reload's slot.
            chunk.hot[at].store(make_hot(hot_generation(hot), AssetState::READY, hot_type(hot), hot_payload(shadow_hot)), std::memory_order_release);
            shadow_chunk.hot[shadow_at].store(make_hot(hot_generation(shadow_hot), AssetState::EVICTING, hot_type(shadow_hot), hot_payload(hot)),
                                              std::memory_order_release);
            std::swap(chunk.constructed[at], shadow_chunk.constructed[shadow_at]);
            const bool uploaded = slot.uploaded;
            slot.uploaded = shadow_slot.uploaded;
            shadow_slot.uploaded = uploaded;
            std::swap(chunk.cpu_bytes[at], shadow_chunk.cpu_bytes[shadow_at]);
            std::swap(chunk.gpu_bytes[at], shadow_chunk.gpu_bytes[shadow_at]);
            std::swap(slot.dependencies, shadow_slot.dependencies);
            std::swap(slot.dependency_count, shadow_slot.dependency_count);
            const std::uint64_t bytes = shadow_chunk.bytes[shadow_at].load(std::memory_order_relaxed);
            shadow_chunk.bytes[shadow_at].store(chunk.bytes[at].load(std::memory_order_relaxed), std::memory_order_relaxed);
            chunk.bytes[at].store(bytes, std::memory_order_relaxed);
            chunk.error_code[at] = AssetErrorCode::NONE;
            chunk.error_message[at] = 0;
            slot.ready_frame = frame_word(now);
            event.version = ++slot.version;
            reloads_done.fetch_add(1, std::memory_order_relaxed);
            log_message(LogSeverity::INFORMATION, ORIGIN, "asset {} ({}) reloaded: version {}", GuidText{chunk.guid[at]}, type.operations.name, slot.version);
        }
        else
        {
            // The asset keeps its version; the reload's payload (never constructed, or destroyed when it failed) goes back.
            event.error = AssetError{.code = shadow_chunk.error_code[shadow_at], .message = messages.message(shadow_chunk.error_message[shadow_at]), .guid = chunk.guid[at]};
            if (hot_payload(shadow_hot) != NO_ASSET_PAYLOAD)
            {
                types[hot_type(shadow_hot)].free_payload(hot_payload(shadow_hot));
            }
            shadow_chunk.hot[shadow_at].store(make_hot(hot_generation(shadow_hot), AssetState::EVICTING, hot_type(shadow_hot), NO_ASSET_PAYLOAD),
                                              std::memory_order_release);
            reload_failures.fetch_add(1, std::memory_order_relaxed);
            log_message(LogSeverity::WARNING, ORIGIN, "reload of asset {} ({}) failed: {}: {} (version {} stays)", GuidText{chunk.guid[at]}, type.operations.name,
                        to_string(event.error.code), event.error.message, slot.version);
        }

        // The reload's slot retired with what the asset no longer uses (destroyed reclamation_frames later).
        shadow_chunk.references[shadow_at].store(DEAD_REFERENCES, std::memory_order_release);
        shadow_slot.internal_references = 0;
        retire(shadow, now);
        slot.reloading = false;
        reloading.fetch_sub(1, std::memory_order_relaxed);
        try
        {
            reload_events.push_back(event);
        }
        catch (...)
        {
            log_message(LogSeverity::WARNING, ORIGIN, "no memory to list the reload of asset {}", GuidText{chunk.guid[at]});
        }

        // Again when asked meanwhile; then the asset let go.
        if (slot.reload_wanted)
        {
            slot.reload_wanted = false;
            start_reload(index);
        }
        --slot.internal_references;
        release_index(index);
    }

    /// Records the stages of @p index's load (now READY) in the histograms.
    void record_latencies(std::uint32_t index) noexcept
    {
        const SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        const SlotOwned& slot = chunk.owned[at];
        const LoadRecord& load = record_of(index);
        const std::uint32_t now = now_microseconds();
        const auto microseconds = [](std::uint32_t from, std::uint32_t to) { return std::chrono::microseconds{static_cast<std::uint32_t>(to - from)}; };
        const std::chrono::nanoseconds total = microseconds(slot.requested_time, now);
        stage_latency[std::to_underlying(LatencyStage::QUEUE)].record(microseconds(slot.requested_time, load.dispatched_time));
        stage_latency[std::to_underlying(LatencyStage::IO)].record(microseconds(load.dispatched_time, load.fetched_time));
        stage_latency[std::to_underlying(LatencyStage::DECODE)].record(microseconds(load.fetched_time, load.decoded_time));
        stage_latency[std::to_underlying(LatencyStage::UPLOAD)].record(microseconds(load.decoded_time, now));
        stage_latency[std::to_underlying(LatencyStage::TOTAL)].record(total);
        priority_latency[std::min<std::size_t>(chunk.priority[at].load(std::memory_order_relaxed), priority_latency.size() - 1)].record(total);
        const TypeRecord& type = types[hot_type(chunk.hot[at].load(std::memory_order_relaxed))];
        if (type.latency)
        {
            type.latency->record(total);
        }
    }

    /// Fails @p index with @p error (before its load started, or after: a constructed payload is destroyed first).
    void fail(std::uint32_t index,
              const AssetError& error,
              std::uint64_t now)
    {
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        if (chunk.constructed[at] != 0)
        {
            destroy_payload(index);
        }
        chunk.error_code[at] = error.code == AssetErrorCode::NONE ? AssetErrorCode::READ_FAILED : error.code;
        chunk.error_message[at] = messages.intern(error.message);
        publish(index, now);
    }

    // ------------------------------------------------------------------------------------------------- Completions (owning thread)

    void process_completions(std::uint64_t now)
    {
        // A job pushes its completion just before it returns: its ticket is finished when the job is done, else kept for the
        // next pump (finish() would run other queued jobs — other assets' decoding — on this thread while it waits).
        if (jobs != nullptr && !unfinished_tickets.empty())
        {
            std::erase_if(unfinished_tickets, [this](JobTicket ticket) { return jobs->try_finish(ticket); });
        }
        std::uint32_t index = completions.take_all();
        while (index != NO_ASSET_INDEX)
        {
            const std::uint32_t next = completion_link(index).load(std::memory_order_relaxed);
            LoadRecord& load = record_of(index);
            if (jobs != nullptr && load.ticket.generation != 0 && !jobs->try_finish(load.ticket))
            {
                unfinished_tickets.push_back(load.ticket);
            }
            load.ticket = JobTicket{};
            --in_flight;
            finish_load(index, now);
            index = next;
        }
    }

    /// A decoded (or failed) load: failed, or counted at its real CPU memory and routed: dependencies, upload, READY.
    void finish_load(std::uint32_t index,
                     std::uint64_t now)
    {
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        if (chunk.error_code[at] != AssetErrorCode::NONE)
        {
            fail(index, AssetError{.code = chunk.error_code[at], .message = messages.message(chunk.error_message[at])}, now);
            return;
        }
        const std::uint64_t hot = chunk.hot[at].load(std::memory_order_relaxed);
        const TypeRecord& type = types[hot_type(hot)];
        account(index, MemoryTier::CPU,
                type.operations.memory_bytes != nullptr ? type.operations.memory_bytes(type.payload(hot_payload(hot))) : record_of(index).location.size);
        chunk.hot[at].store(with_state(hot, AssetState::UPLOADING), std::memory_order_release);
        if (owned(index).dependencies != NO_ASSET_INDEX || owned(index).depth_exceeded)
        {
            link_back(LIST_DEPENDENCIES, index);
            advance_dependencies_of(index, now);
            return;
        }
        after_dependencies(index, now);
    }

    /// A decoded asset whose hard dependencies are READY: to the upload list, or READY.
    void after_dependencies(std::uint32_t index,
                            std::uint64_t now)
    {
        unlink(index);
        if (sink != nullptr && type_of(index).operations.upload != nullptr)
        {
            link_back(LIST_UPLOAD, index);
            return;
        }
        publish(index, now);
    }

    /// Moves @p index (in LIST_DEPENDENCIES) on when its hard dependencies are READY, fails it when one failed or its depth
    /// was exceeded.
    void advance_dependencies_of(std::uint32_t index,
                                 std::uint64_t now)
    {
        if (owned(index).depth_exceeded)
        {
            fail(index, AssetError{.code = AssetErrorCode::DEPENDENCY_DEPTH, .message = "its hard dependencies chain deeper than MAXIMUM_DEPENDENCY_DEPTH (a cycle?)"}, now);
            return;
        }
        const std::optional<bool> ready_now = dependencies_ready(index);
        if (!ready_now)
        {
            return;
        }
        if (!*ready_now)
        {
            fail(index, AssetError{.code = AssetErrorCode::DEPENDENCY_FAILED, .message = "a hard dependency failed"}, now);
            return;
        }
        after_dependencies(index, now);
    }

    void advance_dependencies(std::uint64_t now)
    {
        std::uint32_t index = lists[LIST_DEPENDENCIES].head;
        while (index != NO_ASSET_INDEX)
        {
            const std::uint32_t next = owned(index).next;
            advance_dependencies_of(index, now);
            index = next;
        }
    }

    // ------------------------------------------------------------------------------------------------- Uploads and fences (owning thread)

    /// Calls upload() of the assets waiting for it, within the frame's budgets; submits the copies recorded once.
    void process_uploads(std::uint64_t now)
    {
        if (sink == nullptr || lists[LIST_UPLOAD].head == NO_ASSET_INDEX)
        {
            return;
        }
        PROFILE_SCOPE("Assets: upload");
        GpuUploadContext context{*sink, now, configuration.budgets.upload_bytes_per_frame};
        // Another user of the sink (a VirtualTextureProvider) may have submitted since: the next fence follows the sink's.
        const std::uint64_t expected_fence = sink->submitted().value + 1;
        bool recorded = false;
        std::uint32_t calls = 0;
        std::uint32_t index = lists[LIST_UPLOAD].head;
        while (index != NO_ASSET_INDEX && (configuration.budgets.uploads_per_frame == 0 || calls < configuration.budgets.uploads_per_frame))
        {
            const std::uint32_t next = owned(index).next;
            SlotChunk& chunk = *chunk_of(index);
            const std::uint32_t at = index & CHUNK_MASK;
            const std::uint64_t hot = chunk.hot[at].load(std::memory_order_relaxed);
            TypeRecord& type = types[hot_type(hot)];
            SlotOwned& slot = chunk.owned[at];

            // Room in the GPU budgets (its cooked size as the estimate until it reports its own), else put off unless CRITICAL.
            if (chunk.gpu_bytes[at] == 0 && !make_room(MemoryTier::GPU, hot_type(hot), record_of(index).location.size, now))
            {
                if (chunk.priority[at].load(std::memory_order_relaxed) != std::to_underlying(RequestPriority::CRITICAL))
                {
                    upload_deferrals.fetch_add(1, std::memory_order_relaxed);
                    index = next;
                    continue;
                }
                overcommits.fetch_add(1, std::memory_order_relaxed);
            }

            context.begin_asset(chunk.guid[at]);
            const UploadResult result = type.operations.upload(type.payload(hot_payload(hot)), context);
            ++calls;
            uploads.fetch_add(1, std::memory_order_relaxed);
            slot.uploaded = true;
            if (context.recorded())
            {
                record_of(index).upload_fence = expected_fence;
                recorded = true;
            }
            account(index, MemoryTier::GPU, result.gpu_bytes);
            switch (result.status)
            {
                case UploadStatus::DONE:
                    unlink(index);
                    if (record_of(index).upload_fence > last_fence)
                    {
                        link_back(LIST_FENCE, index);
                    }
                    else
                    {
                        publish(index, now);
                    }
                    break;
                case UploadStatus::DEFERRED:
                    upload_deferrals.fetch_add(1, std::memory_order_relaxed);
                    break;
                case UploadStatus::FAILURE:
                {
                    AssetError error = result.error;
                    if (error.code == AssetErrorCode::NONE)
                    {
                        error.code = AssetErrorCode::UPLOAD_FAILED;
                    }
                    if (error.message.empty())
                    {
                        error.message = "the asset's upload failed";
                    }
                    fail(index, error, now);
                    break;
                }
            }
            if (context.refused())
            {
                break;
            }
            index = next;
        }
        if (recorded)
        {
            const GpuFence fence = sink->submit();
            if (fence.value != expected_fence && !fence_contract_reported)
            {
                fence_contract_reported = true;
                log_message(LogSeverity::CRITICAL, ORIGIN, "the GPU sink's submit() returned fence {} where {} was expected (the previous fence plus one): "
                            "assets may be published before their copies are done", fence.value, expected_fence);
            }
            last_fence = std::max(last_fence, fence.value);
        }
    }

    /// Publishes the uploaded assets whose copies the GPU finished (the list is in fence order).
    void process_fences(std::uint64_t now)
    {
        if (sink == nullptr)
        {
            return;
        }
        const std::uint64_t completed = sink->completed().value;
        while (lists[LIST_FENCE].head != NO_ASSET_INDEX && record_of(lists[LIST_FENCE].head).upload_fence <= completed)
        {
            publish(lists[LIST_FENCE].head, now);
        }
    }

    // ------------------------------------------------------------------------------------------------- Filing (owning thread)

    /// Looks again at every slot pushed since the last pump, in request order.
    void process_pending(std::uint64_t now)
    {
        // The stack holds the most recent first: reversed, so equal requests are served in the order they came.
        std::uint32_t index = pending.take_all();
        std::uint32_t reversed = NO_ASSET_INDEX;
        while (index != NO_ASSET_INDEX)
        {
            const std::uint32_t next = pending_link(index).load(std::memory_order_relaxed);
            pending_link(index).store(reversed, std::memory_order_relaxed);
            reversed = index;
            index = next;
        }
        index = reversed;
        while (index != NO_ASSET_INDEX)
        {
            // Its next link read before the flag clears: a push after that may relink it.
            const std::uint32_t next = pending_link(index).load(std::memory_order_relaxed);
            chunk_of(index)->pending[index & CHUNK_MASK].exchange(0, std::memory_order_acq_rel);
            evaluate(index, now);
            index = next;
        }
    }

    /// Files a queued request (or drops it when nobody wants it any more); moves a published asset into or out of the
    /// unreferenced lists.
    void evaluate(std::uint32_t index,
                  std::uint64_t now)
    {
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        const std::uint64_t hot = chunk.hot[at].load(std::memory_order_acquire);
        const std::uint32_t references = chunk.references[at].load(std::memory_order_acquire);
        SlotOwned& slot = chunk.owned[at];
        switch (hot_state(hot))
        {
            case AssetState::QUEUED:
            {
                // Dropped before its load started: cancelled, at no cost.
                std::uint32_t expected = 0;
                if (references == 0 && chunk.references[at].compare_exchange_strong(expected, DEAD_REFERENCES, std::memory_order_acq_rel))
                {
                    chunk.hot[at].store(with_state(hot, AssetState::UNLOADED), std::memory_order_release);
                    cancelled.fetch_add(1, std::memory_order_relaxed);
                    retire(index, now);
                    return;
                }

                // Filed (again) under its current priority and deadline.
                const std::uint8_t list = chunk.priority[at].load(std::memory_order_relaxed);
                const std::uint32_t deadline = chunk.deadline[at].load(std::memory_order_relaxed);
                if (slot.list == list && slot.filed_deadline == deadline)
                {
                    return;
                }
                if (slot.list == NO_LIST)
                {
                    slot.requested_frame = frame_word(now);
                }
                unlink(index);
                insert_by_deadline(list, index, deadline);
                return;
            }
            case AssetState::READY:
            case AssetState::LOAD_FAILED:
                if (references == 0)
                {
                    link_unreferenced(index);
                }
                else if (is_unreferenced_list(slot.list))
                {
                    unlink(index);
                }
                return;
            default:
                return;
        }
    }

    // ------------------------------------------------------------------------------------------------- Dispatch (owning thread)

    /// Starts loads, most urgent first, within the loads in flight, the loads per frame, the IO bytes per frame and the CPU
    /// budgets; whether a load started (its dependencies may wait to be filed).
    auto dispatch(std::uint64_t now) -> bool
    {
        std::uint32_t dispatched = 0;
        std::uint64_t dispatched_bytes = 0;
        std::uint32_t skipped = 0;
        bool queued_io = false;
        for (std::uint8_t list = 0; list < LIST_UNREFERENCED_PREFETCH; ++list)
        {
            std::uint32_t index = lists[list].head;
            while (index != NO_ASSET_INDEX)
            {
                if (in_flight >= in_flight_limit || (configuration.dispatches_per_frame != 0 && dispatched >= configuration.dispatches_per_frame))
                {
                    return finish_dispatch(dispatched, queued_io);
                }
                const std::uint32_t next = owned(index).next;
                SlotChunk& chunk = *chunk_of(index);
                const std::uint32_t at = index & CHUNK_MASK;
                const std::uint64_t size = chunk.error_code[at] == AssetErrorCode::NONE ? chunk.bytes[at].load(std::memory_order_relaxed) : 0;

                // The frame's IO bytes (at least one load a frame), then the CPU budgets (cached assets evicted first; else
                // the load waits, unless CRITICAL).
                if (configuration.budgets.io_bytes_per_frame != 0 && dispatched > 0 && dispatched_bytes + size > configuration.budgets.io_bytes_per_frame)
                {
                    budget_deferrals.fetch_add(1, std::memory_order_relaxed);
                    return finish_dispatch(dispatched, queued_io);
                }
                const std::uint8_t type = hot_type(chunk.hot[at].load(std::memory_order_relaxed));
                if (size > 0 && !make_room(MemoryTier::CPU, type, size, now))
                {
                    if (list != std::to_underlying(RequestPriority::CRITICAL))
                    {
                        budget_deferrals.fetch_add(1, std::memory_order_relaxed);
                        if (++skipped >= BUDGET_SKIPS)
                        {
                            return finish_dispatch(dispatched, queued_io);
                        }
                        index = next;
                        continue;
                    }
                    overcommits.fetch_add(1, std::memory_order_relaxed);
                }
                unlink(index);
                queued_io = start_load(index, now) || queued_io;
                dispatched_bytes += size;
                ++dispatched;
                index = next;
            }
        }
        return finish_dispatch(dispatched, queued_io);
    }

    /// Wakes the IO thread when loads were queued for it; whether loads started.
    auto finish_dispatch(std::uint32_t dispatched,
                         bool queued_io) noexcept -> bool
    {
        if (queued_io && io_thread.joinable())
        {
            io_signal.fetch_add(1, std::memory_order_release);
            io_signal.notify_one();
        }
        return dispatched > 0;
    }

    /// Fails a request its source refused (unknown, another type), whose version the type does not accept, or whose hard
    /// dependencies cannot be requested; else takes its payload, requests its dependencies and starts its load: queued for
    /// the IO stage (true), or its job (read and decode) started. Its cooked size is reserved against the CPU budgets.
    auto start_load(std::uint32_t index,
                    std::uint64_t now) -> bool
    {
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        const std::uint64_t hot = chunk.hot[at].load(std::memory_order_relaxed);
        TypeRecord& type = types[hot_type(hot)];
        owned(index).version = 0; // out of the queue: the word that held its filed deadline counts its reloads from now on
        if (chunk.error_code[at] != AssetErrorCode::NONE)
        {
            publish(index, now);
            return false;
        }

        // A load record, and where its bytes are now (the source may have changed since the request: a patch mounted).
        if (!take_record(index))
        {
            fail(index, {.code = AssetErrorCode::OUT_OF_MEMORY, .message = "no memory for the load's record"}, now);
            return false;
        }
        const std::expected<SourceLocation, AssetError> found = source->locate(AssetKey{.guid = chunk.guid[at], .variant = chunk.variant[at]});
        if (!found)
        {
            AssetError error = found.error();
            error.code = error.code == AssetErrorCode::NONE ? AssetErrorCode::NOT_FOUND : error.code;
            fail(index, error, now);
            return false;
        }
        if (found->type != type.operations.id)
        {
            fail(index, {.code = AssetErrorCode::WRONG_TYPE, .message = "the source now holds an asset of another type"}, now);
            return false;
        }
        LoadRecord& load = record_of(index);
        load.location = *found;
        chunk.bytes[at].store(found->size, std::memory_order_relaxed);
        const SourceLocation& located = load.location;
        if (located.version < type.options.minimum_version || located.version > type.options.maximum_version)
        {
            fail(index, {.code = AssetErrorCode::UNSUPPORTED_VERSION, .message = "the cooked format version is outside the type's range"}, now);
            return false;
        }
        if (const AssetError refused = request_dependencies(index); refused)
        {
            fail(index, refused, now);
            return false;
        }
        if (owned(index).depth_exceeded)
        {
            fail(index, {.code = AssetErrorCode::DEPENDENCY_DEPTH, .message = "its hard dependencies chain deeper than MAXIMUM_DEPENDENCY_DEPTH (a cycle?)"}, now);
            return false;
        }
        const std::uint32_t payload = type.allocate_payload();
        if (payload == NO_ASSET_PAYLOAD)
        {
            fail(index, {.code = AssetErrorCode::OUT_OF_MEMORY, .message = "no memory for the asset's payload"}, now);
            return false;
        }

        // READING: its cooked size reserved, then queued for the IO stage or its job started.
        chunk.hot[at].store(make_hot(hot_generation(hot), AssetState::READING, hot_type(hot), payload), std::memory_order_release);
        account(index, MemoryTier::CPU, located.size);
        load.dispatched_time = now_microseconds();
        ++in_flight;
        started.fetch_add(1, std::memory_order_relaxed);
        bytes_dispatched.fetch_add(located.size, std::memory_order_relaxed);
        if (asynchronous)
        {
            fetching.fetch_add(1, std::memory_order_relaxed);
            io_queue.push(index, [this](std::uint32_t linked) -> std::atomic<std::uint32_t>& { return completion_link(linked); });
            return true;
        }
        start_decode(index);
        if (jobs == nullptr)
        {
            process_completions(now);
        }
        return false;
    }

    // ------------------------------------------------------------------------------------------------- Jobs (any thread)

    /// Starts @p index's decoding job (the IO stage, or the dispatch for a synchronous source), or decodes here without a
    /// scheduler. The completion is pushed by whichever of the starter and the job arrives second, so the ticket is stored
    /// before the owning thread reads it.
    void start_decode(std::uint32_t index) noexcept
    {
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        LoadRecord& load = record_of(index);
        load.handoff.store(0, std::memory_order_relaxed);
        load.ticket = JobTicket{};
        if (jobs == nullptr)
        {
            run_decode(index);
            arrive(index);
            return;
        }
        try
        {
            load.ticket = jobs->start([state = this, index] { state->run_decode(index); });
        }
        catch (...)
        {
            // The scheduler refused (out of memory): the load fails here, as if its job had run.
            load.ticket = JobTicket{};
            if (asynchronous)
            {
                source->release_fetch(fetch_request(index));
            }
            chunk.error_code[at] = AssetErrorCode::OUT_OF_MEMORY;
            chunk.error_message[at] = messages.intern("the job scheduler could not start the decoding job");
            load.decoded_time = now_microseconds();
            load.handoff.store(1, std::memory_order_relaxed);
        }
        arrive(index);
    }

    /// One of the two arrivals at the end of a load's job; the second pushes the completion.
    void arrive(std::uint32_t index) noexcept
    {
        if (record_of(index).handoff.fetch_add(1, std::memory_order_acq_rel) == 1)
        {
            push_completion(index);
        }
    }

    void push_completion(std::uint32_t index) noexcept
    {
        completions.push(index, [this](std::uint32_t linked) -> std::atomic<std::uint32_t>& { return completion_link(linked); });
    }

    /// The fetch request of @p index (what the IO stage submitted).
    [[nodiscard]] auto fetch_request(std::uint32_t index) const noexcept -> FetchRequest
    {
        const SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        const LoadRecord& load = record_of(index);
        return FetchRequest{.key = AssetKey{.guid = chunk.guid[at], .variant = chunk.variant[at]}, .location = load.location, .tag = index, .token = load.token};
    }

    /// A job (any thread): gets the bytes (expanded from the fetch, or read), decodes them into the payload (its dependencies'
    /// handles given), records the outcome and arrives.
    void run_decode(std::uint32_t index) noexcept
    {
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        const std::uint64_t hot = chunk.hot[at].load(std::memory_order_acquire);
        const TypeRecord& type = types[hot_type(hot)];
        const AssetKey key{.guid = chunk.guid[at], .variant = chunk.variant[at]};
        LoadRecord& load = record_of(index);
        const SourceLocation location = load.location;
        const SlotOwned& slot = chunk.owned[at];
        const std::span<const UntypedAssetHandle> dependencies =
            slot.dependencies != NO_ASSET_INDEX ? std::span<const UntypedAssetHandle>{dependency_blocks.handles(slot.dependencies).first(slot.dependency_count)}
                                                : std::span<const UntypedAssetHandle>{};
        AssetError error{};
        {
            PROFILE_SCOPE("Assets: decode");
            const FetchRequest request = asynchronous ? fetch_request(index) : FetchRequest{};
            const std::expected<std::span<const std::byte>, AssetError> bytes = asynchronous ? source->expand(request) : source->read(key, location);
            if (!asynchronous)
            {
                load.fetched_time = now_microseconds();
            }
            if (!bytes)
            {
                error = bytes.error();
                if (error.code == AssetErrorCode::NONE)
                {
                    error.code = AssetErrorCode::READ_FAILED;
                }
            }
            else
            {
                chunk.hot[at].store(with_state(hot, AssetState::DECODING), std::memory_order_release);
                const DecodeInput input{.bytes = *bytes, .guid = key.guid, .variant = key.variant, .version = location.version, .dependencies = dependencies};
                error = type.operations.decode(input, type.payload(hot_payload(hot)));
                chunk.constructed[at] = error.code == AssetErrorCode::NONE ? 1 : 0;
            }
            if (asynchronous)
            {
                source->release_fetch(request);
            }
            else if (bytes)
            {
                source->release(key, location);
            }
        }
        chunk.error_code[at] = error.code;
        chunk.error_message[at] = messages.intern(error.message);
        load.decoded_time = now_microseconds();
        arrive(index);
    }

    // ------------------------------------------------------------------------------------------------- IO stage (one thread)

    /// One round of the IO stage: takes the slots dispatched since the last round, submits what the source accepts (in
    /// dispatch order, batches of FETCH_BATCH), waits up to @p timeout for completions (not at all when nothing is in flight)
    /// and starts the decoding of each fetched asset (a failed fetch completes the load with its error).
    void io_step(std::chrono::microseconds timeout) noexcept
    {
        take_io_queue();
        submit_waiting();
        if (io_in_flight == 0)
        {
            return;
        }
        const std::size_t taken = source->wait_fetches(io_done, timeout);
        for (std::size_t completion = 0; completion < taken; ++completion)
        {
            --io_in_flight;
            const auto index = static_cast<std::uint32_t>(io_done[completion].tag);
            record_of(index).fetched_time = now_microseconds();
            fetching.fetch_sub(1, std::memory_order_relaxed);
            if (io_done[completion].error)
            {
                complete_without_job(index, io_done[completion].error);
                continue;
            }
            start_decode(index);
        }
        if (taken > 0)
        {
            submit_waiting();
        }
    }

    /// Moves the queued slots to the waiting list, in dispatch order.
    void take_io_queue() noexcept
    {
        std::uint32_t index = io_queue.take_all();
        if (index == NO_ASSET_INDEX)
        {
            return;
        }
        if (io_waiting_first > 0)
        {
            io_waiting.erase(io_waiting.begin(), io_waiting.begin() + static_cast<std::ptrdiff_t>(io_waiting_first));
            io_waiting_first = 0;
        }
        const std::size_t first = io_waiting.size();
        while (index != NO_ASSET_INDEX)
        {
            // Room was reserved for every load in flight: never grows.
            io_waiting.push_back(index);
            index = completion_link(index).load(std::memory_order_relaxed);
        }
        std::reverse(io_waiting.begin() + static_cast<std::ptrdiff_t>(first), io_waiting.end());
    }

    /// Submits waiting slots while the source accepts them.
    void submit_waiting() noexcept
    {
        while (io_waiting_first < io_waiting.size())
        {
            const std::size_t count = std::min(FETCH_BATCH, io_waiting.size() - io_waiting_first);
            for (std::size_t request = 0; request < count; ++request)
            {
                io_batch[request] = fetch_request(io_waiting[io_waiting_first + request]);
            }
            const std::size_t accepted = std::min(count, source->submit_fetches(std::span{io_batch}.first(count)));
            for (std::size_t request = 0; request < accepted; ++request)
            {
                const auto index = static_cast<std::uint32_t>(io_batch[request].tag);
                record_of(index).token = io_batch[request].token;
            }
            io_waiting_first += accepted;
            io_in_flight += static_cast<std::uint32_t>(accepted);
            if (accepted < count)
            {
                break;
            }
        }
        if (io_waiting_first == io_waiting.size())
        {
            io_waiting.clear();
            io_waiting_first = 0;
        }
    }

    /// Completes @p index's load with @p error without a job (a failed or cancelled fetch).
    void complete_without_job(std::uint32_t index,
                              const AssetError& error) noexcept
    {
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        chunk.error_code[at] = error.code == AssetErrorCode::NONE ? AssetErrorCode::READ_FAILED : error.code;
        chunk.error_message[at] = messages.intern(error.message);
        LoadRecord& load = record_of(index);
        load.ticket = JobTicket{};
        load.decoded_time = now_microseconds();
        push_completion(index);
    }

    /// The IO thread: rounds of the IO stage, asleep while nothing is queued or in flight; at stop, drains.
    void io_loop() noexcept
    {
        profiler::set_thread_name("asset io");
        while (true)
        {
            const std::uint32_t seen = io_signal.load(std::memory_order_acquire);
            if (io_stopping.load(std::memory_order_acquire))
            {
                drain_io();
                return;
            }
            {
                PROFILE_SCOPE("Assets: fetch");
                io_step(IO_WAIT);
            }
            if (io_in_flight == 0 && io_waiting_first == io_waiting.size())
            {
                io_signal.wait(seen, std::memory_order_acquire);
            }
        }
    }

    /// Ends the IO stage: loads not submitted yet and fetches in flight (once completed) end CANCELLED.
    void drain_io() noexcept
    {
        take_io_queue();
        for (std::size_t waiting = io_waiting_first; waiting < io_waiting.size(); ++waiting)
        {
            fetching.fetch_sub(1, std::memory_order_relaxed);
            complete_without_job(io_waiting[waiting], AssetError{.code = AssetErrorCode::CANCELLED, .message = "the manager was destroyed during the load"});
        }
        io_waiting.clear();
        io_waiting_first = 0;
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds{30};
        while (io_in_flight > 0 && std::chrono::steady_clock::now() < give_up)
        {
            const std::size_t taken = source->wait_fetches(io_done, std::chrono::milliseconds{10});
            for (std::size_t completion = 0; completion < taken; ++completion)
            {
                --io_in_flight;
                const auto index = static_cast<std::uint32_t>(io_done[completion].tag);
                fetching.fetch_sub(1, std::memory_order_relaxed);
                if (!io_done[completion].error)
                {
                    source->release_fetch(fetch_request(index));
                }
                complete_without_job(index, AssetError{.code = AssetErrorCode::CANCELLED, .message = "the manager was destroyed during the load"});
            }
        }
        if (io_in_flight > 0)
        {
            log_message(LogSeverity::CRITICAL, ORIGIN, "{} fetches never completed while the manager was destroyed", io_in_flight);
        }
    }

    /// Stops the IO thread (or drains the pump's IO stage).
    void stop_io() noexcept
    {
        if (!asynchronous)
        {
            return;
        }
        if (io_thread.joinable())
        {
            io_stopping.store(true, std::memory_order_release);
            io_signal.fetch_add(1, std::memory_order_release);
            io_signal.notify_one();
            io_thread.join();
            return;
        }
        drain_io();
    }

    // ------------------------------------------------------------------------------------------------- Waiters (owning thread)

    static void link(AssetCompletion*& head,
                     AssetCompletion*& tail,
                     AssetCompletion& completion) noexcept
    {
        completion.m_previous = tail;
        completion.m_next = nullptr;
        if (tail != nullptr)
        {
            tail->m_next = &completion;
        }
        else
        {
            head = &completion;
        }
        tail = &completion;
    }

    static void unlink(AssetCompletion*& head,
                       AssetCompletion*& tail,
                       AssetCompletion& completion) noexcept
    {
        if (completion.m_previous != nullptr)
        {
            completion.m_previous->m_next = completion.m_next;
        }
        else
        {
            head = completion.m_next;
        }
        if (completion.m_next != nullptr)
        {
            completion.m_next->m_previous = completion.m_previous;
        }
        else
        {
            tail = completion.m_previous;
        }
        completion.m_previous = nullptr;
        completion.m_next = nullptr;
    }

    [[nodiscard]] auto is_done(UntypedAssetHandle handle) const noexcept -> bool
    {
        const std::optional<std::uint64_t> hot = current_hot(handle);
        return !hot || hot_state(*hot) == AssetState::READY || hot_state(*hot) == AssetState::LOAD_FAILED || hot_state(*hot) == AssetState::UNLOADED;
    }

    /// Resumes the coroutines whose assets are done: moved to the ready list first, then resumed one at a time (a resumed
    /// coroutine may destroy others: they leave whichever list they are in).
    void resume_waiters()
    {
        AssetCompletion* completion = waiting_head;
        while (completion != nullptr)
        {
            AssetCompletion* next = completion->m_next;
            if (is_done(completion->m_handle))
            {
                unlink(waiting_head, waiting_tail, *completion);
                link(ready_head, ready_tail, *completion);
                completion->m_ready = true;
            }
            completion = next;
        }
        while (ready_head != nullptr)
        {
            AssetCompletion& resumed = *ready_head;
            unlink(ready_head, ready_tail, resumed);
            resumed.m_ready = false;
            resumed.m_waiting = false;
            waiting_count.fetch_sub(1, std::memory_order_relaxed);
            resumed.m_coroutine.resume();
        }
    }

    void update_counts() noexcept
    {
        std::uint32_t queued_now = 0;
        for (std::uint8_t list = 0; list < LIST_UNREFERENCED_PREFETCH; ++list)
        {
            queued_now += lists[list].size;
        }
        queued.store(queued_now, std::memory_order_relaxed);
        in_flight_count.store(in_flight, std::memory_order_relaxed);
        unreferenced.store(lists[LIST_UNREFERENCED].size + lists[LIST_UNREFERENCED_PREFETCH].size, std::memory_order_relaxed);
        waiting_dependencies.store(lists[LIST_DEPENDENCIES].size, std::memory_order_relaxed);
        uploading.store(lists[LIST_UPLOAD].size, std::memory_order_relaxed);
        fenced.store(lists[LIST_FENCE].size, std::memory_order_relaxed);
    }

    /// Throws when the caller is not the owning thread (once one has pumped).
    void require_owner(std::string_view operation) const
    {
        if (!is_owner())
        {
            throw InvalidUsageError({.backend = BackendIdentity{AssetSubsystem::CORE},
                                     .operation = std::string{operation},
                                     .problem = "called from another thread than the owning thread (the first to call pump())",
                                     .suggestion = "call pump(), evict_unreferenced(), set_redirects(), pin(), unpin(), information() and load_async() on one thread"});
        }
    }

    [[nodiscard]] auto is_owner() const noexcept -> bool
    {
        return owner == std::thread::id{} || owner == std::this_thread::get_id();
    }
};

// ================================================================================================= AssetManager

namespace
{

/// The configuration with jobs_in_flight resolved, checked.
auto
resolved_configuration(const AssetManagerDescription& description) -> AssetManagerConfiguration
{
    AssetManagerConfiguration configuration = description.configuration;
    std::vector<std::string> problems;
    if (description.source == nullptr)
    {
        problems.emplace_back("no source (AssetManagerDescription::source is nullptr)");
    }
    if (configuration.maximum_assets == 0 || configuration.maximum_assets > MAXIMUM_ASSET_SLOTS)
    {
        problems.push_back(std::format("maximum_assets {} is outside [1, {}]", configuration.maximum_assets, MAXIMUM_ASSET_SLOTS));
    }
    if (configuration.reclamation_frames == 0)
    {
        problems.emplace_back("reclamation_frames is 0 (a pointer get() returned must stay valid until the end of its frame)");
    }
    if (description.source != nullptr && description.source->fetches_asynchronously() && configuration.fetches_in_flight == 0)
    {
        problems.emplace_back("fetches_in_flight is 0 with an asynchronous source (nothing would ever be fetched)");
    }
    if (!problems.empty())
    {
        throw AssetManagerError({.subsystem = AssetSubsystem::CORE,
                                 .operation = "AssetManager::AssetManager",
                                 .problems = std::move(problems),
                                 .suggestion = "give the manager a source, at most MAXIMUM_ASSET_SLOTS assets, reclamation_frames >= 1 and fetches_in_flight >= 1"});
    }
    if (configuration.jobs_in_flight == 0)
    {
        configuration.jobs_in_flight = description.jobs != nullptr ? std::max(2U, 2 * description.jobs->concurrency()) : 1;
    }
    return configuration;
}

} // namespace

AssetManager::AssetManager(AssetManagerDescription description)
    : m_state{std::make_unique<State>(description, resolved_configuration(description))}
{
    // The scheduler gets room for every load in flight now (each may become a job): starting them allocates nothing later,
    // whatever the timing. The IO thread starts last.
    State& state = *m_state;
    if (state.jobs != nullptr)
    {
        // Twice the loads in flight: a job that pushed its completion holds its slot until the next pump finishes it.
        state.jobs->reserve(2 * state.in_flight_limit);
        state.unfinished_tickets.reserve(state.in_flight_limit);
    }
    if (state.asynchronous && state.configuration.io_thread)
    {
        state.io_thread = std::jthread{[&state] { state.io_loop(); }};
    }
}

AssetManager::~AssetManager()
{
    State& state = *m_state;

    // The IO stage first (loads not fetched end CANCELLED), then the jobs in flight: their completions name payloads being
    // constructed.
    state.stop_io();
    const std::uint32_t allocated = std::min(state.fresh.load(std::memory_order_acquire), state.configuration.maximum_assets);
    if (state.jobs != nullptr)
    {
        for (std::uint32_t index = 0; index < allocated; ++index)
        {
            SlotChunk* chunk = state.chunk_of(index);
            if (chunk == nullptr)
            {
                continue;
            }
            const std::uint32_t at = index & CHUNK_MASK;
            const AssetState asset = hot_state(chunk->hot[at].load(std::memory_order_acquire));
            if ((asset != AssetState::READING && asset != AssetState::DECODING) || chunk->record[at] == NO_ASSET_INDEX)
            {
                continue;
            }
            LoadRecord& load = state.record_of(index);
            if (load.ticket.generation != 0)
            {
                try
                {
                    state.jobs->finish(load.ticket);
                }
                catch (...)
                {
                    // run_decode() throws nothing; a scheduler failing to wait is ignored here.
                }
                load.ticket = JobTicket{};
            }
        }
    }
    try
    {
        state.process_completions(state.frame.load(std::memory_order_relaxed));
        for (const JobTicket ticket : state.unfinished_tickets)
        {
            state.jobs->finish(ticket);
        }
        state.unfinished_tickets.clear();
    }
    catch (...)
    {
    }

    // Coroutines still waiting are detached (their tasks destroy them later, without calling back).
    for (AssetCompletion* head : {state.waiting_head, state.ready_head})
    {
        for (AssetCompletion* completion = head; completion != nullptr;)
        {
            AssetCompletion* next = completion->m_next;
            completion->m_waiting = false;
            completion->m_ready = false;
            completion->m_previous = nullptr;
            completion->m_next = nullptr;
            completion = next;
        }
    }

    // Leaks reported (references the manager holds itself — dependencies, pins — excepted), GPU parts released, payloads
    // destroyed, memory freed.
    std::uint32_t leaked = 0;
    for (std::uint32_t index = 0; index < allocated; ++index)
    {
        // A chunk whose allocation failed holds nothing (its index went back to the free list).
        if (state.chunk_of(index) == nullptr)
        {
            continue;
        }
        SlotChunk& chunk = *state.chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        const std::uint64_t hot = chunk.hot[at].load(std::memory_order_relaxed);
        const std::uint32_t references = chunk.references[at].load(std::memory_order_relaxed);
        if (hot_type(hot) == NO_ASSET_TYPE)
        {
            continue;
        }
        const SlotOwned& slot = chunk.owned[at];
        if ((references & DEAD_REFERENCES) == 0 && references > slot.internal_references + slot.pins)
        {
            if (++leaked <= 10)
            {
                log_message(LogSeverity::WARNING, ORIGIN, "asset {} ({}) still has {} references at shutdown", GuidText{chunk.guid[at]},
                            state.types[hot_type(hot)].operations.name, references - slot.internal_references - slot.pins);
            }
        }
        if (hot_payload(hot) != NO_ASSET_PAYLOAD && chunk.constructed[at] != 0)
        {
            state.destroy_payload(index);
        }
    }
    if (leaked > 0)
    {
        log_message(LogSeverity::WARNING, ORIGIN, "{} assets still referenced when their manager was destroyed: references must not outlive it", leaked);
    }
    const std::uint32_t types = state.type_count.load(std::memory_order_relaxed);
    for (std::uint32_t type = 0; type < types; ++type)
    {
        state.types[type].release_memory();
    }
    for (std::uint32_t chunk = 0; chunk < state.chunk_capacity; ++chunk)
    {
        delete state.chunks[chunk].exchange(nullptr, std::memory_order_relaxed);
    }
}

void
AssetManager::register_type_operations(const AssetTypeOperations& operations,
                                       const AssetTypeOptions& options)
{
    // One registration per type id, at most MAXIMUM_ASSET_TYPES.
    State& state = *m_state;
    const std::uint32_t count = state.type_count.load(std::memory_order_acquire);
    std::vector<std::string> problems;
    for (std::uint32_t type = 0; type < count; ++type)
    {
        if (state.types[type].operations.id == operations.id)
        {
            problems.push_back(state.types[type].operations.name == operations.name
                                   ? std::format("'{}' is registered already", operations.name)
                                   : std::format("'{}' and '{}' have the same type id {:#018x}", operations.name, state.types[type].operations.name,
                                                 operations.id.value()));
        }
    }
    if (count >= MAXIMUM_ASSET_TYPES)
    {
        problems.push_back(std::format("{} types are registered already (MAXIMUM_ASSET_TYPES)", count));
    }
    if (options.minimum_version > options.maximum_version)
    {
        problems.push_back(std::format("its version range [{}, {}] is empty", options.minimum_version, options.maximum_version));
    }
    if (!problems.empty())
    {
        throw AssetManagerError({.subsystem = AssetSubsystem::CORE,
                                 .operation = "AssetManager::register_type",
                                 .problems = std::move(problems),
                                 .suggestion = "register each asset type once, before the first request, and give types distinct names"});
    }

    // Its record: payload chunks reserved for the configured maximum, the placeholder made now, its latency histogram.
    TypeRecord& record = state.types[count];
    record.operations = operations;
    record.options = options;
    record.stride = (std::size_t{operations.size} + operations.alignment - 1) / operations.alignment * operations.alignment;
    record.chunk_bytes = record.stride * ASSET_PAYLOAD_CHUNK_ITEMS;
    record.chunk_capacity = (state.configuration.maximum_assets + PAYLOAD_MASK) >> PAYLOAD_SHIFT;
    record.chunks = std::make_unique<std::atomic<std::byte*>[]>(record.chunk_capacity);
    record.latency = std::make_unique<LatencyHistogram>();
    auto* placeholder = static_cast<std::byte*>(::operator new(std::max<std::size_t>(operations.size, 1), std::align_val_t{operations.alignment}));
    try
    {
        operations.make_placeholder(placeholder);
    }
    catch (...)
    {
        ::operator delete(placeholder, std::align_val_t{operations.alignment});
        record.operations = AssetTypeOperations{};
        record.chunks.reset();
        record.latency.reset();
        throw;
    }
    record.placeholder = placeholder;
    const std::uint32_t initial_chunks = std::min(record.chunk_capacity, (options.initial_capacity + PAYLOAD_MASK) >> PAYLOAD_SHIFT);
    for (std::uint32_t chunk = 0; chunk < initial_chunks; ++chunk)
    {
        record.chunks[chunk].store(static_cast<std::byte*>(::operator new(record.chunk_bytes, std::align_val_t{operations.alignment})),
                                   std::memory_order_relaxed);
    }
    record.free_payloads.reserve(std::size_t{initial_chunks} * ASSET_PAYLOAD_CHUNK_ITEMS);
    state.type_count.store(count + 1, std::memory_order_release);
}

auto
AssetManager::find_type(AssetTypeId type) const noexcept -> std::uint8_t
{
    return m_state->find_type(type);
}

auto
AssetManager::registered_type(AssetTypeId type,
                              std::string_view operation) const -> std::uint8_t
{
    const std::uint8_t index = find_type(type);
    if (index == NO_ASSET_TYPE)
    {
        throw AssetManagerError({.subsystem = AssetSubsystem::CORE,
                                 .operation = std::string{operation},
                                 .problems = {std::format("asset type {:#018x} is not registered", type.value())},
                                 .suggestion = "register the type (AssetManager::register_type<Type>()) before requesting it"});
    }
    return index;
}

auto
AssetManager::request_one(std::uint8_t type,
                          AssetGuid guid,
                          const RequestOptions& options) noexcept -> UntypedAssetHandle
{
    State& state = *m_state;
    const bool timed = state.configuration.measure_requests;
    const auto began = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    PendingChain chain{};
    const std::uint32_t value =
        state.request(type, AssetKey{.guid = state.resolve_guid(guid), .variant = options.variant}, options.priority, state.deadline_of(options), chain);
    state.push(chain);
    if (timed && std::chrono::steady_clock::now() - began > state.configuration.stall_threshold)
    {
        state.request_stalls.add();
    }
    return state.handle_of(value);
}

void
AssetManager::request_many(std::uint8_t type,
                           std::span<const AssetGuid> guids,
                           const RequestOptions& options,
                           std::span<UntypedAssetHandle> handles) noexcept
{
    State& state = *m_state;
    PendingChain chain{};
    const std::uint32_t deadline = state.deadline_of(options);
    for (std::size_t index = 0; index < guids.size(); ++index)
    {
        const std::uint32_t value =
            state.request(type, AssetKey{.guid = state.resolve_guid(guids[index]), .variant = options.variant}, options.priority, deadline, chain);
        handles[index] = state.handle_of(value);
    }
    state.push(chain);
}

void
AssetManager::check_batch_size(std::size_t guids,
                               std::size_t references)
{
    if (guids != references)
    {
        throw AssetManagerError({.subsystem = AssetSubsystem::CORE,
                                 .operation = "AssetManager::request_batch",
                                 .problems = {std::format("{} GUIDs for {} references", guids, references)},
                                 .suggestion = "give one reference per GUID"});
    }
}

auto
AssetManager::request_bundle(std::span<const AssetGuid> guids,
                             RequestPriority priority,
                             std::uint32_t variant) -> Bundle
{
    Bundle bundle;
    request_bundle(guids, bundle, priority, variant);
    return bundle;
}

void
AssetManager::request_bundle(std::span<const AssetGuid> guids,
                             Bundle& bundle,
                             RequestPriority priority,
                             std::uint32_t variant)
{
    // Each member located for its type (refused when unknown or unregistered), requested, its size recorded for progress;
    // appended after the old members, which go last.
    State& state = *m_state;
    const std::size_t previous = bundle.m_references.size();
    bundle.m_references.reserve(previous + guids.size());
    PendingChain chain{};
    for (const AssetGuid guid : guids)
    {
        const AssetKey key{.guid = state.resolve_guid(guid), .variant = variant};
        const std::expected<SourceLocation, AssetError> located = state.source->locate(key);
        const std::uint8_t type = located ? find_type(located->type) : NO_ASSET_TYPE;
        if (type == NO_ASSET_TYPE)
        {
            state.requests.add();
            bundle.m_references.push_back(UntypedAssetReference{});
            continue;
        }
        const std::uint32_t value = state.request(type, key, priority, state.deadline_after(0), chain, &located);
        bundle.m_references.push_back(UntypedAssetReference{this, state.handle_of(value)});
    }
    state.push(chain);
    bundle.m_references.erase(bundle.m_references.begin(), bundle.m_references.begin() + static_cast<std::ptrdiff_t>(previous));
}

auto
AssetManager::progress(const Bundle& bundle) const noexcept -> BundleProgress
{
    const State& state = *m_state;
    BundleProgress progress{.total = static_cast<std::uint32_t>(bundle.size())};
    for (const UntypedAssetReference& reference : bundle.references())
    {
        const std::optional<std::uint64_t> hot = state.current_hot(reference.handle());
        if (!hot)
        {
            ++progress.failed;
            continue;
        }
        const std::uint32_t index = reference.handle().index(handle_key());
        const std::uint64_t bytes = state.chunk_of(index)->bytes[index & CHUNK_MASK].load(std::memory_order_relaxed);
        progress.bytes_total += bytes;
        if (hot_state(*hot) == AssetState::READY)
        {
            ++progress.ready;
            progress.bytes_ready += bytes;
        }
        else if (hot_state(*hot) == AssetState::LOAD_FAILED)
        {
            ++progress.failed;
        }
    }
    return progress;
}

auto
AssetManager::resolve(UntypedAssetHandle handle) const noexcept -> const void*
{
    // One acquire load of the hot word: the generation compared, the state read, the payload found.
    const State& state = *m_state;
    const std::optional<std::uint64_t> hot = state.current_hot(handle);
    if (!hot)
    {
        (handle ? state.stale_handles : state.placeholders_served).add();
        return nullptr;
    }
    const TypeRecord& type = state.types[hot_type(*hot)];
    if (hot_state(*hot) == AssetState::READY)
    {
        return type.payload(hot_payload(*hot));
    }
    state.placeholders_served.add();
    return type.placeholder;
}

auto
AssetManager::placeholder_of(AssetTypeId type) const noexcept -> const void*
{
    const std::uint8_t index = find_type(type);
    return index == NO_ASSET_TYPE ? nullptr : m_state->types[index].placeholder;
}

auto
AssetManager::type_latency(AssetTypeId type) const noexcept -> LatencySummary
{
    const std::uint8_t index = find_type(type);
    return index == NO_ASSET_TYPE || !m_state->types[index].latency ? LatencySummary{} : m_state->types[index].latency->summary();
}

auto
AssetManager::holds_type(UntypedAssetHandle handle,
                         AssetTypeId type) const noexcept -> bool
{
    const std::uint8_t index = find_type(type);
    const std::optional<std::uint64_t> hot = m_state->current_hot(handle);
    return index != NO_ASSET_TYPE && hot && hot_type(*hot) == index;
}

auto
AssetManager::state(UntypedAssetHandle handle) const noexcept -> AssetState
{
    const std::optional<std::uint64_t> hot = m_state->current_hot(handle);
    return hot ? hot_state(*hot) : AssetState::UNLOADED;
}

auto
AssetManager::error(UntypedAssetHandle handle) const noexcept -> AssetError
{
    const State& state = *m_state;
    if (!handle)
    {
        return AssetError{.code = AssetErrorCode::CAPACITY_EXCEEDED, .message = "the request was refused: the asset table is full"};
    }
    const std::optional<std::uint64_t> hot = state.current_hot(handle);
    if (!hot || hot_state(*hot) != AssetState::LOAD_FAILED)
    {
        return AssetError{};
    }
    const std::uint32_t index = handle.index(handle_key());
    const SlotChunk& chunk = *state.chunk_of(index);
    const std::uint32_t at = index & CHUNK_MASK;
    return AssetError{.code = chunk.error_code[at], .message = state.messages.message(chunk.error_message[at]), .guid = chunk.guid[at]};
}

void
AssetManager::add_reference(UntypedAssetHandle handle) noexcept
{
    const std::uint32_t index = handle.index(handle_key());
    m_state->chunk_of(index)->references[index & CHUNK_MASK].fetch_add(1, std::memory_order_relaxed);
}

void
AssetManager::release_reference(UntypedAssetHandle handle) noexcept
{
    m_state->release_index(handle.index(handle_key()));
}

void
AssetManager::pump(std::uint64_t frame)
{
    // One owning thread; not re-entered from a coroutine it resumes.
    State& state = *m_state;
    if (state.owner == std::thread::id{})
    {
        state.owner = std::this_thread::get_id();
    }
    state.require_owner("AssetManager::pump");
    if (state.pumping)
    {
        throw InvalidUsageError({.backend = BackendIdentity{AssetSubsystem::CORE},
                                 .operation = "AssetManager::pump",
                                 .problem = "called again while it runs (from a coroutine it resumed)",
                                 .suggestion = "pump once per frame, outside the coroutines it resumes"});
    }
    struct Pumping
    {
        bool& flag;
        ~Pumping()
        {
            flag = false;
        }
    } pumping{state.pumping};
    state.pumping = true;
    const auto began = std::chrono::steady_clock::now();

    {
        PROFILE_SCOPE("Assets: pump");
        state.frame.store(frame, std::memory_order_relaxed);
        state.reload_events.clear();
        state.reclaim(frame);
        if (state.sink != nullptr)
        {
            state.sink->begin_frame(frame);
        }
        const bool pump_io = state.asynchronous && !state.io_thread.joinable();
        if (pump_io)
        {
            state.io_step(std::chrono::microseconds{0});
        }
        state.process_completions(frame);
        state.process_pending(frame);
        {
            // Loads started request their dependencies: filed and dispatched in the same pump, level after level.
            PROFILE_SCOPE("Assets: dispatch");
            for (std::uint32_t round = 0; round <= MAXIMUM_DEPENDENCY_DEPTH; ++round)
            {
                if (!state.dispatch(frame) || state.pending.empty())
                {
                    break;
                }
                state.process_pending(frame);
            }
        }
        if (pump_io)
        {
            state.io_step(std::chrono::microseconds{0});
        }
        state.process_completions(frame);
        state.advance_dependencies(frame);
        state.process_uploads(frame);
        state.process_fences(frame);
        state.update_counts();
        state.resume_waiters();
        PROFILE_COUNTER("Assets: queued", state.queued.load(std::memory_order_relaxed));
        PROFILE_COUNTER("Assets: in flight", state.in_flight);
        PROFILE_COUNTER("Assets: live", state.live.load(std::memory_order_relaxed));
        PROFILE_COUNTER("Assets: CPU bytes", state.cpu_bytes.load(std::memory_order_relaxed));
        PROFILE_COUNTER("Assets: GPU bytes", state.gpu_bytes.load(std::memory_order_relaxed));
    }

    // Stall detection: counted; logged (INFORMATION) when a pump is the longest yet, then every 1024th stall.
    const auto took = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began);
    if (took > state.configuration.stall_threshold)
    {
        const std::uint64_t stalls = state.stalls.fetch_add(1, std::memory_order_relaxed) + 1;
        if (took.count() > state.longest_pump.load(std::memory_order_relaxed) || stalls % 1024 == 0)
        {
            log_message(LogSeverity::INFORMATION, ORIGIN, "pump() of frame {} took {} µs (stall threshold {} µs; {} stalls so far)", frame, took.count() / 1000,
                        state.configuration.stall_threshold.count(), stalls);
        }
    }
    state.longest_pump.store(std::max(state.longest_pump.load(std::memory_order_relaxed), took.count()), std::memory_order_relaxed);
}

auto
AssetManager::evict_unreferenced(std::uint32_t maximum) -> std::uint32_t
{
    // PREFETCH-only assets first, then least recently released; a slot referenced again meanwhile only leaves the list.
    State& state = *m_state;
    state.require_owner("AssetManager::evict_unreferenced");
    const std::uint64_t now = state.frame.load(std::memory_order_relaxed);
    std::uint32_t evicted = 0;
    for (const std::uint8_t list : {LIST_UNREFERENCED_PREFETCH, LIST_UNREFERENCED})
    {
        std::uint32_t index = state.lists[list].head;
        while (index != NO_ASSET_INDEX && evicted < maximum)
        {
            const std::uint32_t next = state.owned(index).next;
            evicted += state.evict_one(index, now) ? 1U : 0U;
            index = next;
        }
    }
    state.update_counts();
    return evicted;
}

void
AssetManager::set_redirects(AssetRedirects redirects)
{
    State& state = *m_state;
    state.require_owner("AssetManager::set_redirects");
    auto table = std::make_unique<AssetRedirects>(std::move(redirects));
    state.redirects.store(table.get(), std::memory_order_release);
    if (state.current_redirects)
    {
        state.retired_redirects.emplace_back(state.frame.load(std::memory_order_relaxed), std::move(state.current_redirects));
    }
    state.current_redirects = std::move(table);
}

auto
AssetManager::pin(UntypedAssetHandle handle) -> bool
{
    // A pin is a reference the manager holds itself.
    State& state = *m_state;
    state.require_owner("AssetManager::pin");
    const std::uint32_t value = state.value_of(handle);
    if (!state.current_hot(handle) || !state.try_acquire(value))
    {
        return false;
    }
    if (state.owned(value_index(value)).pins++ == 0)
    {
        state.pinned.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
}

auto
AssetManager::unpin(UntypedAssetHandle handle) -> bool
{
    State& state = *m_state;
    state.require_owner("AssetManager::unpin");
    if (!state.current_hot(handle))
    {
        return false;
    }
    const std::uint32_t index = handle.index(handle_key());
    SlotOwned& slot = state.owned(index);
    if (slot.pins == 0)
    {
        return false;
    }
    if (--slot.pins == 0)
    {
        state.pinned.fetch_sub(1, std::memory_order_relaxed);
    }
    state.release_index(index);
    return true;
}

auto
AssetManager::reload(UntypedAssetHandle handle) -> bool
{
    State& state = *m_state;
    state.require_owner("AssetManager::reload");
    if (!state.current_hot(handle))
    {
        return false;
    }
    return state.start_reload(handle.index(handle_key()));
}

auto
AssetManager::reload(AssetGuid guid,
                     std::uint32_t variant) -> bool
{
    // The slot in the entry's word, if any (the asset the manager holds for that key).
    State& state = *m_state;
    state.require_owner("AssetManager::reload");
    const std::expected<SourceLocation, AssetError> located = state.source->locate(AssetKey{.guid = state.resolve_guid(guid), .variant = variant});
    if (!located)
    {
        return false;
    }
    const std::atomic<std::uint32_t>* word = state.entry_word(located->entry);
    const std::uint32_t value = word != nullptr ? word->load(std::memory_order_acquire) : 0;
    if (value == 0)
    {
        return false;
    }
    return reload(state.handle_of(value));
}

auto
AssetManager::reloads() const noexcept -> std::span<const AssetReload>
{
    return m_state->reload_events;
}

auto
AssetManager::latency(LatencyStage stage) const noexcept -> LatencySummary
{
    return m_state->stage_latency[std::to_underlying(stage)].summary();
}

auto
AssetManager::latency(RequestPriority priority) const noexcept -> LatencySummary
{
    return m_state->priority_latency[std::to_underlying(priority)].summary();
}

void
AssetManager::clear_latencies() noexcept
{
    State& state = *m_state;
    for (LatencyHistogram& histogram : state.stage_latency)
    {
        histogram.clear();
    }
    for (LatencyHistogram& histogram : state.priority_latency)
    {
        histogram.clear();
    }
    const std::uint32_t types = state.type_count.load(std::memory_order_acquire);
    for (std::uint32_t type = 0; type < types; ++type)
    {
        if (state.types[type].latency)
        {
            state.types[type].latency->clear();
        }
    }
}

auto
AssetManager::residency_name() const noexcept -> std::string_view
{
    return "assets";
}

auto
AssetManager::usage(MemoryTier tier) const noexcept -> std::uint64_t
{
    return (tier == MemoryTier::CPU ? m_state->cpu_bytes : m_state->gpu_bytes).load(std::memory_order_relaxed);
}

auto
AssetManager::shrink(MemoryTier tier,
                     std::uint64_t bytes,
                     [[maybe_unused]] ResidencyPressure pressure) noexcept -> std::uint64_t
{
    State& state = *m_state;
    if (!state.is_owner() || state.pumping)
    {
        return 0;
    }
    const std::uint64_t freed = state.evict_for(tier, NO_ASSET_TYPE, bytes, state.frame.load(std::memory_order_relaxed));
    state.update_counts();
    return freed;
}

auto
AssetManager::statistics() const noexcept -> AssetManagerStatistics
{
    const State& state = *m_state;
    return AssetManagerStatistics{
        .frame = state.frame.load(std::memory_order_relaxed),
        .requests = state.requests.total(),
        .deduplicated = state.deduplicated.total(),
        .capacity_failures = state.capacity_failures.total(),
        .stale_handles = state.stale_handles.total(),
        .placeholders_served = state.placeholders_served.total(),
        .started = state.started.load(std::memory_order_relaxed),
        .ready = state.ready.load(std::memory_order_relaxed),
        .failed = state.failed.load(std::memory_order_relaxed),
        .cancelled = state.cancelled.load(std::memory_order_relaxed),
        .evicted = state.evicted.load(std::memory_order_relaxed),
        .deadlines_missed = state.deadlines_missed.load(std::memory_order_relaxed),
        .live_assets = state.live.load(std::memory_order_relaxed),
        .queued = state.queued.load(std::memory_order_relaxed),
        .in_flight = state.in_flight_count.load(std::memory_order_relaxed),
        .unreferenced = state.unreferenced.load(std::memory_order_relaxed),
        .waiting_coroutines = state.waiting_count.load(std::memory_order_relaxed),
        .slots_allocated = state.slot_chunk_count.load(std::memory_order_relaxed) * ASSET_TABLE_CHUNK_SLOTS,
        .metadata_bytes = state.metadata_bytes(),
        .bytes_dispatched = state.bytes_dispatched.load(std::memory_order_relaxed),
        .dependency_requests = state.dependency_requests.load(std::memory_order_relaxed),
        .dependency_failures = state.dependency_failures.load(std::memory_order_relaxed),
        .uploads = state.uploads.load(std::memory_order_relaxed),
        .upload_deferrals = state.upload_deferrals.load(std::memory_order_relaxed),
        .budget_deferrals = state.budget_deferrals.load(std::memory_order_relaxed),
        .overcommits = state.overcommits.load(std::memory_order_relaxed),
        .budget_evictions = state.budget_evictions.load(std::memory_order_relaxed),
        .stalls = state.stalls.load(std::memory_order_relaxed) + state.request_stalls.total(),
        .longest_pump = std::chrono::nanoseconds{state.longest_pump.load(std::memory_order_relaxed)},
        .cpu_bytes = state.cpu_bytes.load(std::memory_order_relaxed),
        .gpu_bytes = state.gpu_bytes.load(std::memory_order_relaxed),
        .fetching = state.fetching.load(std::memory_order_relaxed),
        .waiting_dependencies = state.waiting_dependencies.load(std::memory_order_relaxed),
        .uploading = state.uploading.load(std::memory_order_relaxed),
        .fenced = state.fenced.load(std::memory_order_relaxed),
        .pinned = state.pinned.load(std::memory_order_relaxed),
        .reloads_started = state.reloads_started.load(std::memory_order_relaxed),
        .reloads = state.reloads_done.load(std::memory_order_relaxed),
        .reload_failures = state.reload_failures.load(std::memory_order_relaxed),
        .reloading = state.reloading.load(std::memory_order_relaxed),
    };
}

auto
AssetManager::information(UntypedAssetHandle handle) const -> std::optional<AssetInformation>
{
    const State& state = *m_state;
    state.require_owner("AssetManager::information");
    const std::optional<std::uint64_t> hot = state.current_hot(handle);
    if (!hot)
    {
        return std::nullopt;
    }
    const std::uint32_t index = handle.index(handle_key());
    const SlotChunk& chunk = *state.chunk_of(index);
    const std::uint32_t at = index & CHUNK_MASK;
    const std::uint32_t references = chunk.references[at].load(std::memory_order_relaxed);
    const SlotOwned& slot = chunk.owned[at];
    const std::uint64_t now = state.frame.load(std::memory_order_relaxed);
    const bool failed = hot_state(*hot) == AssetState::LOAD_FAILED;
    const bool published = failed || hot_state(*hot) == AssetState::READY;
    return AssetInformation{
        .guid = chunk.guid[at],
        .variant = chunk.variant[at],
        .type = hot_type(*hot) != NO_ASSET_TYPE ? state.types[hot_type(*hot)].operations.name : std::string_view{},
        .state = hot_state(*hot),
        .priority = static_cast<RequestPriority>(chunk.priority[at].load(std::memory_order_relaxed)),
        .references = (references & DEAD_REFERENCES) != 0 ? 0 : references,
        .bytes = chunk.bytes[at].load(std::memory_order_relaxed),
        .error = failed ? AssetError{.code = chunk.error_code[at], .message = state.messages.message(chunk.error_message[at]), .guid = chunk.guid[at]}
                        : AssetError{},
        .requested_frame = frame_of(slot.requested_frame, now),
        .ready_frame = published ? frame_of(slot.ready_frame, now) : 0,
        .cpu_bytes = chunk.cpu_bytes[at],
        .gpu_bytes = chunk.gpu_bytes[at],
        .dependencies = slot.dependency_count,
        .depth = slot.depth,
        .pinned = slot.pins > 0,
        .version = hot_state(*hot) == AssetState::QUEUED ? 0 : slot.version,
        .reloading = slot.reloading,
    };
}

auto
AssetManager::frame() const noexcept -> std::uint64_t
{
    return m_state->frame.load(std::memory_order_relaxed);
}

auto
AssetManager::configuration() const noexcept -> const AssetManagerConfiguration&
{
    return m_state->configuration;
}

void
AssetManager::wait(AssetCompletion& completion)
{
    State& state = *m_state;
    state.require_owner("AssetCompletion::await_suspend");
    State::link(state.waiting_head, state.waiting_tail, completion);
    completion.m_waiting = true;
    completion.m_ready = false;
    state.waiting_count.fetch_add(1, std::memory_order_relaxed);
}

void
AssetManager::stop_waiting(AssetCompletion& completion) noexcept
{
    State& state = *m_state;
    if (completion.m_ready)
    {
        State::unlink(state.ready_head, state.ready_tail, completion);
    }
    else
    {
        State::unlink(state.waiting_head, state.waiting_tail, completion);
    }
    completion.m_waiting = false;
    completion.m_ready = false;
    state.waiting_count.fetch_sub(1, std::memory_order_relaxed);
}

// ================================================================================================= References, completions

UntypedAssetReference::UntypedAssetReference(const UntypedAssetReference& other) noexcept
    : m_manager{other.m_manager}
    , m_handle{other.m_handle}
{
    if (m_manager != nullptr && m_handle)
    {
        m_manager->add_reference(m_handle);
    }
}

UntypedAssetReference::UntypedAssetReference(UntypedAssetReference&& other) noexcept
    : m_manager{std::exchange(other.m_manager, nullptr)}
    , m_handle{std::exchange(other.m_handle, UntypedAssetHandle{})}
{
}

auto
UntypedAssetReference::operator=(const UntypedAssetReference& other) noexcept -> UntypedAssetReference&
{
    if (this != &other)
    {
        UntypedAssetReference copy{other};
        *this = std::move(copy);
    }
    return *this;
}

auto
UntypedAssetReference::operator=(UntypedAssetReference&& other) noexcept -> UntypedAssetReference&
{
    if (this != &other)
    {
        reset();
        m_manager = std::exchange(other.m_manager, nullptr);
        m_handle = std::exchange(other.m_handle, UntypedAssetHandle{});
    }
    return *this;
}

UntypedAssetReference::~UntypedAssetReference()
{
    reset();
}

void
UntypedAssetReference::reset() noexcept
{
    if (m_manager != nullptr && m_handle)
    {
        m_manager->release_reference(m_handle);
    }
    m_manager = nullptr;
    m_handle = UntypedAssetHandle{};
}

AssetCompletion::~AssetCompletion()
{
    if (m_waiting)
    {
        m_manager->stop_waiting(*this);
    }
}

auto
AssetCompletion::await_ready() const noexcept -> bool
{
    return m_manager->m_state->is_done(m_handle);
}

void
AssetCompletion::await_suspend(std::coroutine_handle<> coroutine)
{
    m_coroutine = coroutine;
    m_manager->wait(*this);
}

} // namespace gfx::assets
