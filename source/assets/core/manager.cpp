// The AssetManager: the asset table (chunks of slots, structure of arrays; one 64-bit hot word per slot), the entry words
// (one per source entry: the slot of the asset loaded from it, swapped with one compare-and-swap — deduplication), the
// pending and completion stacks, and the owning thread's work in pump(): reclamation, publication, filing, cancellation,
// dispatch, coroutine resumption. Profiler scopes "Assets: ...".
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

/// "No deadline": the frame a request without RequestOptions::deadline_frames is due by.
constexpr std::uint64_t NO_DEADLINE = std::numeric_limits<std::uint64_t>::max();

/// The owning thread's lists of slots: one per request priority (QUEUED slots, by deadline then request order), the
/// cached unreferenced slots (least recently released first), the retired slots (oldest first).
constexpr std::uint8_t LIST_UNREFERENCED = static_cast<std::uint8_t>(ENUMERATOR_COUNT<RequestPriority>);
constexpr std::uint8_t LIST_RETIRED = LIST_UNREFERENCED + 1;
constexpr std::uint8_t LIST_COUNT = LIST_RETIRED + 1;
constexpr std::uint8_t NO_LIST = 0xFF;

constexpr std::uint32_t CHUNK_SHIFT = 12;
static_assert((1U << CHUNK_SHIFT) == ASSET_TABLE_CHUNK_SLOTS);
constexpr std::uint32_t CHUNK_MASK = ASSET_TABLE_CHUNK_SLOTS - 1;

constexpr std::uint32_t PAYLOAD_SHIFT = 8;
static_assert((1U << PAYLOAD_SHIFT) == ASSET_PAYLOAD_CHUNK_ITEMS);
constexpr std::uint32_t PAYLOAD_MASK = ASSET_PAYLOAD_CHUNK_ITEMS - 1;

// ================================================================================================= Storage

/// Fields of a slot only the owning thread touches.
struct SlotOwned
{
    std::uint32_t previous = NO_ASSET_INDEX;
    std::uint32_t next = NO_ASSET_INDEX;
    std::uint8_t list = NO_LIST;
    std::uint64_t filed_deadline = NO_DEADLINE;
    JobTicket ticket{};
    std::uint64_t requested_frame = 0;
    std::uint64_t ready_frame = 0;
    std::uint64_t retired_frame = 0;
};

/// The slots of one chunk, structure of arrays: what resolution reads (hot words) apart from what requests, releases and
/// the pump touch.
struct SlotChunk
{
    std::array<std::atomic<std::uint64_t>, ASSET_TABLE_CHUNK_SLOTS> hot{};
    std::array<std::atomic<std::uint32_t>, ASSET_TABLE_CHUNK_SLOTS> references{};
    std::array<std::atomic<std::uint32_t>, ASSET_TABLE_CHUNK_SLOTS> pending_next{};
    std::array<std::atomic<std::uint8_t>, ASSET_TABLE_CHUNK_SLOTS> pending{};
    std::array<std::atomic<std::uint32_t>, ASSET_TABLE_CHUNK_SLOTS> completion_next{};
    std::array<std::atomic<std::uint8_t>, ASSET_TABLE_CHUNK_SLOTS> priority{};
    std::array<std::atomic<std::uint64_t>, ASSET_TABLE_CHUNK_SLOTS> deadline{};
    std::array<std::atomic<std::uint64_t>, ASSET_TABLE_CHUNK_SLOTS> bytes{};
    std::array<AssetGuid, ASSET_TABLE_CHUNK_SLOTS> guid{};
    std::array<std::uint32_t, ASSET_TABLE_CHUNK_SLOTS> variant{};
    std::array<std::uint32_t, ASSET_TABLE_CHUNK_SLOTS> entry{};
    std::array<SourceLocation, ASSET_TABLE_CHUNK_SLOTS> location{};
    std::array<AssetErrorCode, ASSET_TABLE_CHUNK_SLOTS> error_code{};
    std::array<std::string_view, ASSET_TABLE_CHUNK_SLOTS> error_message{};
    std::array<SlotOwned, ASSET_TABLE_CHUNK_SLOTS> owned{};
};

/// The entry words of ASSET_TABLE_CHUNK_SLOTS source entries: each the handle value of the slot holding the asset loaded
/// from that entry, or 0.
struct EntryChunk
{
    std::array<std::atomic<std::uint32_t>, ASSET_TABLE_CHUNK_SLOTS> slot{};
};

/// A registered asset type: its operations, its payloads (chunks that never move) and placeholder.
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

constexpr std::string_view ORIGIN = "gfx::assets::CORE";

} // namespace

// ================================================================================================= State

struct AssetManager::State : private HandleIssuer
{
    State(const AssetManagerDescription& description,
          AssetManagerConfiguration resolved)
        : configuration{resolved}
        , source{description.source}
        , jobs{description.jobs}
        , chunk_capacity{(resolved.maximum_assets + CHUNK_MASK) >> CHUNK_SHIFT}
        , chunks{std::make_unique<std::atomic<SlotChunk*>[]>(chunk_capacity)}
        , free_slots{resolved.maximum_assets}
        , entry_chunks{std::make_unique<std::atomic<EntryChunk*>[]>(MAXIMUM_ASSET_SOURCE_ENTRIES >> CHUNK_SHIFT)}
    {
    }

    // ------------------------------------------------------------------------------------------------- Configuration

    AssetManagerConfiguration configuration;
    AssetSource* source = nullptr;
    JobScheduler* jobs = nullptr;

    // ------------------------------------------------------------------------------------------------- Table

    std::uint32_t chunk_capacity = 0;
    std::unique_ptr<std::atomic<SlotChunk*>[]> chunks;
    std::atomic<std::uint32_t> fresh{0};
    BoundedQueue<std::uint32_t> free_slots;
    std::unique_ptr<std::atomic<EntryChunk*>[]> entry_chunks;
    std::array<TypeRecord, MAXIMUM_ASSET_TYPES> types{};
    std::atomic<std::uint32_t> type_count{0};

    // ------------------------------------------------------------------------------------------------- Stacks

    IndexStack pending{};
    IndexStack completions{};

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

    // ------------------------------------------------------------------------------------------------- Counters

    mutable ShardedCounter requests{};
    mutable ShardedCounter deduplicated{};
    mutable ShardedCounter capacity_failures{};
    mutable ShardedCounter stale_handles{};
    mutable ShardedCounter placeholders_served{};
    std::atomic<std::uint64_t> started{0};
    std::atomic<std::uint64_t> ready{0};
    std::atomic<std::uint64_t> failed{0};
    std::atomic<std::uint64_t> cancelled{0};
    std::atomic<std::uint64_t> evicted{0};
    std::atomic<std::uint64_t> deadlines_missed{0};
    std::atomic<std::uint32_t> live{0};
    std::atomic<std::uint32_t> queued{0};
    std::atomic<std::uint32_t> in_flight_count{0};
    std::atomic<std::uint32_t> unreferenced{0};
    std::atomic<std::uint32_t> slot_chunk_count{0};
    std::atomic<std::uint32_t> entry_chunk_count{0};

    /// Bytes of metadata allocated: slot chunks, entry chunks, the chunk pointer arrays and the free list.
    [[nodiscard]] auto metadata_bytes() const noexcept -> std::uint64_t
    {
        return std::uint64_t{slot_chunk_count.load(std::memory_order_relaxed)} * sizeof(SlotChunk)
               + std::uint64_t{entry_chunk_count.load(std::memory_order_relaxed)} * sizeof(EntryChunk)
               + std::uint64_t{chunk_capacity} * sizeof(std::atomic<SlotChunk*>)
               + std::uint64_t{MAXIMUM_ASSET_SOURCE_ENTRIES >> CHUNK_SHIFT} * sizeof(std::atomic<EntryChunk*>)
               + free_slots.capacity() * (sizeof(std::atomic<std::size_t>) + sizeof(std::uint32_t));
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
                     std::uint64_t deadline) noexcept -> std::uint32_t
    {
        // A freed slot first, else one never used.
        std::uint32_t index = NO_ASSET_INDEX;
        if (const std::optional<std::uint32_t> reused = free_slots.try_pop())
        {
            index = *reused;
        }
        else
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
            // Out of memory for the chunk: the index goes back (its slot was never initialized).
            [[maybe_unused]] const bool returned = free_slots.try_push(index);
            return 0;
        }

        // A reused slot keeps the generation its reclamation bumped to; a fresh one starts at 1.
        const std::uint32_t at = index & CHUNK_MASK;
        const std::uint32_t generation = std::max(1U, hot_generation(chunk->hot[at].load(std::memory_order_relaxed)));
        chunk->guid[at] = key.guid;
        chunk->variant[at] = key.variant;
        chunk->entry[at] = refusal ? NO_ASSET_INDEX : location.entry;
        chunk->location[at] = location;
        chunk->priority[at].store(std::to_underlying(priority), std::memory_order_relaxed);
        chunk->deadline[at].store(deadline, std::memory_order_relaxed);
        chunk->bytes[at].store(refusal ? 0 : location.size, std::memory_order_relaxed);
        chunk->error_code[at] = refusal.code;
        chunk->error_message[at] = refusal.message;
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
        [[maybe_unused]] const bool returned = free_slots.try_push(index);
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
        return chunk_of(index)->completion_next[index & CHUNK_MASK];
    }

    /// Makes the request more urgent when @p priority or @p deadline is (atomic minimums), and tells the owning thread.
    void raise(std::uint32_t index,
               RequestPriority priority,
               std::uint64_t deadline) noexcept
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
        std::uint64_t current_deadline = chunk.deadline[at].load(std::memory_order_relaxed);
        while (deadline < current_deadline)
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
                 std::uint64_t deadline,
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

    [[nodiscard]] auto deadline_of(const RequestOptions& options) const noexcept -> std::uint64_t
    {
        return options.deadline_frames == 0 ? NO_DEADLINE : frame.load(std::memory_order_relaxed) + options.deadline_frames;
    }

    [[nodiscard]] auto handle_of(std::uint32_t value) const -> UntypedAssetHandle
    {
        return value == 0 ? UntypedAssetHandle{} : UntypedAssetHandle::create(handle_key(), value_index(value), value_generation(value));
    }

    [[nodiscard]] auto value_of(UntypedAssetHandle handle) const noexcept -> std::uint32_t
    {
        return handle ? handle_value(handle.index(handle_key()), handle.generation(handle_key())) : 0;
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
                            std::uint64_t deadline) noexcept
    {
        SlotList& target = lists[list];
        std::uint32_t after = target.tail;
        while (after != NO_ASSET_INDEX && owned(after).filed_deadline > deadline)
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

    // ------------------------------------------------------------------------------------------------- Pump (owning thread)

    /// Frees what was retired reclamation_frames ago: payloads destroyed, generations bumped, slots back on the free list.
    void reclaim(std::uint64_t now) noexcept
    {
        while (lists[LIST_RETIRED].head != NO_ASSET_INDEX)
        {
            const std::uint32_t index = lists[LIST_RETIRED].head;
            SlotOwned& slot = owned(index);
            if (slot.retired_frame + configuration.reclamation_frames > now)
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
                type.operations.destroy(type.payload(hot_payload(hot)));
                type.free_payload(hot_payload(hot));
            }
            chunk.hot[at].store(make_hot(next_generation(hot_generation(hot)), AssetState::UNLOADED, NO_ASSET_TYPE, NO_ASSET_PAYLOAD),
                                std::memory_order_release);
            slot = SlotOwned{};
            live.fetch_sub(1, std::memory_order_relaxed);
            [[maybe_unused]] const bool returned = free_slots.try_push(index);
        }
        std::erase_if(retired_redirects, [&](const auto& retired) { return retired.first + configuration.reclamation_frames <= now; });
    }

    /// Retires @p index (its entry's word cleared, its references dead): reclaimed reclamation_frames frames later.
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
        unlink(index);
        owned(index).retired_frame = now;
        link_back(LIST_RETIRED, index);
    }

    /// Publishes a finished job's asset: READY with its payload, or LOAD_FAILED (the payload, never constructed, freed).
    void publish(std::uint32_t index,
                 std::uint64_t now)
    {
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        const std::uint64_t hot = chunk.hot[at].load(std::memory_order_acquire);
        TypeRecord& type = types[hot_type(hot)];
        SlotOwned& slot = chunk.owned[at];
        slot.ready_frame = now;
        if (chunk.error_code[at] == AssetErrorCode::NONE)
        {
            chunk.hot[at].store(make_hot(hot_generation(hot), AssetState::READY, hot_type(hot), hot_payload(hot)), std::memory_order_release);
            ready.fetch_add(1, std::memory_order_relaxed);
            if (chunk.deadline[at].load(std::memory_order_relaxed) < now)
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
            const AssetGuid guid = chunk.guid[at];
            log_message(LogSeverity::WARNING, ORIGIN, "asset {:08x}-{:04x}-{:04x}-{:04x}-{:012x} ({}) failed: {}: {}", guid.high() >> 32U,
                        (guid.high() >> 16U) & 0xFFFFU, guid.high() & 0xFFFFU, guid.low() >> 48U, guid.low() & 0xFFFFFFFFFFFFULL,
                        type.operations.name, to_string(chunk.error_code[at]), chunk.error_message[at]);
        }

        // Nobody wants it any more: cached, evictable.
        if (chunk.references[at].load(std::memory_order_acquire) == 0)
        {
            unlink(index);
            link_back(LIST_UNREFERENCED, index);
        }
    }

    /// Fails @p index at once (before its job starts).
    void fail_now(std::uint32_t index,
                  const AssetError& error,
                  std::uint64_t now)
    {
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        chunk.error_code[at] = error.code == AssetErrorCode::NONE ? AssetErrorCode::READ_FAILED : error.code;
        chunk.error_message[at] = error.message;
        publish(index, now);
    }

    void process_completions(std::uint64_t now)
    {
        std::uint32_t index = completions.take_all();
        while (index != NO_ASSET_INDEX)
        {
            const std::uint32_t next = completion_link(index).load(std::memory_order_relaxed);
            SlotOwned& slot = owned(index);
            if (jobs != nullptr && slot.ticket.generation != 0)
            {
                jobs->finish(slot.ticket);
            }
            slot.ticket = JobTicket{};
            --in_flight;
            publish(index, now);
            index = next;
        }
    }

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
    /// unreferenced list.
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
                // Dropped before its job started: cancelled, at no cost.
                std::uint32_t expected = 0;
                if (references == 0 && chunk.references[at].compare_exchange_strong(expected, DEAD_REFERENCES, std::memory_order_acq_rel))
                {
                    chunk.hot[at].store(make_hot(hot_generation(hot), AssetState::UNLOADED, hot_type(hot), NO_ASSET_PAYLOAD), std::memory_order_release);
                    cancelled.fetch_add(1, std::memory_order_relaxed);
                    retire(index, now);
                    return;
                }

                // Filed (again) under its current priority and deadline.
                const std::uint8_t list = chunk.priority[at].load(std::memory_order_relaxed);
                const std::uint64_t deadline = chunk.deadline[at].load(std::memory_order_relaxed);
                if (slot.list == list && slot.filed_deadline == deadline)
                {
                    return;
                }
                if (slot.list == NO_LIST)
                {
                    slot.requested_frame = now;
                }
                unlink(index);
                insert_by_deadline(list, index, deadline);
                return;
            }
            case AssetState::READY:
            case AssetState::LOAD_FAILED:
                if (references == 0)
                {
                    unlink(index);
                    link_back(LIST_UNREFERENCED, index);
                }
                else if (slot.list == LIST_UNREFERENCED)
                {
                    unlink(index);
                }
                return;
            default:
                return;
        }
    }

    /// Starts jobs, most urgent first, within jobs_in_flight and dispatches_per_frame.
    void dispatch(std::uint64_t now)
    {
        std::uint32_t dispatched = 0;
        for (std::uint8_t list = 0; list < LIST_UNREFERENCED; ++list)
        {
            while (lists[list].head != NO_ASSET_INDEX)
            {
                if (in_flight >= configuration.jobs_in_flight
                    || (configuration.dispatches_per_frame != 0 && dispatched >= configuration.dispatches_per_frame))
                {
                    return;
                }
                const std::uint32_t index = lists[list].head;
                unlink(index);
                start_job(index, now);
                ++dispatched;
            }
        }
    }

    /// Fails a request its source refused (unknown, another type) or whose version the type does not accept; else takes
    /// its payload and starts its job (or runs it here).
    void start_job(std::uint32_t index,
                   std::uint64_t now)
    {
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        const std::uint64_t hot = chunk.hot[at].load(std::memory_order_relaxed);
        TypeRecord& type = types[hot_type(hot)];
        const SourceLocation& located = chunk.location[at];
        if (chunk.error_code[at] != AssetErrorCode::NONE)
        {
            publish(index, now);
            return;
        }
        if (located.version < type.options.minimum_version || located.version > type.options.maximum_version)
        {
            fail_now(index, {.code = AssetErrorCode::UNSUPPORTED_VERSION, .message = "the cooked format version is outside the type's range"}, now);
            return;
        }
        const std::uint32_t payload = type.allocate_payload();
        if (payload == NO_ASSET_PAYLOAD)
        {
            fail_now(index, {.code = AssetErrorCode::OUT_OF_MEMORY, .message = "no memory for the asset's payload"}, now);
            return;
        }

        // READING, then the job (a worker's, or this thread's when there is no scheduler).
        SlotOwned& slot = chunk.owned[at];
        chunk.hot[at].store(make_hot(hot_generation(hot), AssetState::READING, hot_type(hot), payload), std::memory_order_release);
        ++in_flight;
        started.fetch_add(1, std::memory_order_relaxed);
        if (jobs == nullptr)
        {
            run_job(index);
            process_completions(now);
            return;
        }
        try
        {
            slot.ticket = jobs->start([state = this, index] { state->run_job(index); });
        }
        catch (...)
        {
            // The scheduler refused (out of memory): the asset fails, its payload goes back.
            --in_flight;
            chunk.hot[at].store(make_hot(hot_generation(hot), AssetState::QUEUED, hot_type(hot), payload), std::memory_order_relaxed);
            fail_now(index, {.code = AssetErrorCode::OUT_OF_MEMORY, .message = "the job scheduler could not start the job"}, now);
        }
    }

    /// A job (any thread): reads the bytes, decodes them into the payload, records the outcome, pushes the completion.
    void run_job(std::uint32_t index) noexcept
    {
        SlotChunk& chunk = *chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        const std::uint64_t hot = chunk.hot[at].load(std::memory_order_acquire);
        const TypeRecord& type = types[hot_type(hot)];
        const AssetKey key{.guid = chunk.guid[at], .variant = chunk.variant[at]};
        const SourceLocation location = chunk.location[at];
        AssetError error{};
        {
            PROFILE_SCOPE("Assets: read");
            const std::expected<std::span<const std::byte>, AssetError> bytes = source->read(key, location);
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
                chunk.hot[at].store(make_hot(hot_generation(hot), AssetState::DECODING, hot_type(hot), hot_payload(hot)), std::memory_order_release);
                PROFILE_SCOPE("Assets: decode");
                const DecodeInput input{.bytes = *bytes, .guid = key.guid, .variant = key.variant, .version = location.version};
                error = type.operations.decode(input, type.payload(hot_payload(hot)));
                source->release(key, location);
            }
        }
        chunk.error_code[at] = error.code;
        chunk.error_message[at] = error.message;
        completions.push(index, [this](std::uint32_t linked) -> std::atomic<std::uint32_t>& { return completion_link(linked); });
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
        for (std::uint8_t list = 0; list < LIST_UNREFERENCED; ++list)
        {
            queued_now += lists[list].size;
        }
        queued.store(queued_now, std::memory_order_relaxed);
        in_flight_count.store(in_flight, std::memory_order_relaxed);
        unreferenced.store(lists[LIST_UNREFERENCED].size, std::memory_order_relaxed);
    }

    /// Throws when the caller is not the owning thread (once one has pumped).
    void require_owner(std::string_view operation) const
    {
        if (owner != std::thread::id{} && owner != std::this_thread::get_id())
        {
            throw InvalidUsageError({.backend = BackendIdentity{AssetSubsystem::CORE},
                                     .operation = std::string{operation},
                                     .problem = "called from another thread than the owning thread (the first to call pump())",
                                     .suggestion = "call pump(), evict_unreferenced(), set_redirects(), information() and load_async() on one thread"});
        }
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
    if (!problems.empty())
    {
        throw AssetManagerError({.subsystem = AssetSubsystem::CORE,
                                 .operation = "AssetManager::AssetManager",
                                 .problems = std::move(problems),
                                 .suggestion = "give the manager a source, at most MAXIMUM_ASSET_SLOTS assets and reclamation_frames >= 1"});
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
    // The scheduler gets room for every job in flight now: starting them allocates nothing later, whatever the timing.
    if (m_state->jobs != nullptr)
    {
        m_state->jobs->reserve(m_state->configuration.jobs_in_flight);
    }
}

AssetManager::~AssetManager()
{
    State& state = *m_state;

    // Jobs in flight first: their completions name payloads being constructed.
    const std::uint32_t allocated = std::min(state.fresh.load(std::memory_order_acquire), state.configuration.maximum_assets);
    if (state.jobs != nullptr)
    {
        for (std::uint32_t index = 0; index < allocated; ++index)
        {
            const SlotChunk* chunk = state.chunk_of(index);
            if (chunk == nullptr)
            {
                continue;
            }
            const AssetState asset = hot_state(chunk->hot[index & CHUNK_MASK].load(std::memory_order_acquire));
            if (asset == AssetState::READING || asset == AssetState::DECODING)
            {
                try
                {
                    state.jobs->finish(state.owned(index).ticket);
                }
                catch (...)
                {
                    // run_job() throws nothing; a scheduler failing to wait is ignored here.
                }
            }
        }
    }
    try
    {
        state.process_completions(state.frame.load(std::memory_order_relaxed));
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

    // Leaks reported, payloads destroyed, memory freed.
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
        if ((references & DEAD_REFERENCES) == 0 && references != 0)
        {
            if (++leaked <= 10)
            {
                const AssetGuid guid = chunk.guid[at];
                log_message(LogSeverity::WARNING, ORIGIN, "asset {:08x}-{:04x}-{:04x}-{:04x}-{:012x} ({}) still has {} references at shutdown",
                            guid.high() >> 32U, (guid.high() >> 16U) & 0xFFFFU, guid.high() & 0xFFFFU, guid.low() >> 48U,
                            guid.low() & 0xFFFFFFFFFFFFULL, state.types[hot_type(hot)].operations.name, references);
            }
        }
        if (hot_payload(hot) != NO_ASSET_PAYLOAD && (hot_state(hot) == AssetState::READY || hot_state(hot) == AssetState::EVICTING))
        {
            TypeRecord& type = state.types[hot_type(hot)];
            type.operations.destroy(type.payload(hot_payload(hot)));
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

    // Its record: payload chunks reserved for the configured maximum, the placeholder made now.
    TypeRecord& record = state.types[count];
    record.operations = operations;
    record.options = options;
    record.stride = (std::size_t{operations.size} + operations.alignment - 1) / operations.alignment * operations.alignment;
    record.chunk_bytes = record.stride * ASSET_PAYLOAD_CHUNK_ITEMS;
    record.chunk_capacity = (state.configuration.maximum_assets + PAYLOAD_MASK) >> PAYLOAD_SHIFT;
    record.chunks = std::make_unique<std::atomic<std::byte*>[]>(record.chunk_capacity);
    auto* placeholder = static_cast<std::byte*>(::operator new(std::max<std::size_t>(operations.size, 1), std::align_val_t{operations.alignment}));
    try
    {
        operations.make_placeholder(placeholder);
    }
    catch (...)
    {
        ::operator delete(placeholder, std::align_val_t{operations.alignment});
        record = TypeRecord{};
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
    const State& state = *m_state;
    const std::uint32_t count = state.type_count.load(std::memory_order_acquire);
    for (std::uint32_t index = 0; index < count; ++index)
    {
        if (state.types[index].operations.id == type)
        {
            return static_cast<std::uint8_t>(index);
        }
    }
    return NO_ASSET_TYPE;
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
    PendingChain chain{};
    const std::uint32_t value =
        state.request(type, AssetKey{.guid = state.resolve_guid(guid), .variant = options.variant}, options.priority, state.deadline_of(options), chain);
    state.push(chain);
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
    const std::uint64_t deadline = state.deadline_of(options);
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
    // Each member located for its type (refused when unknown or unregistered), requested, its size recorded for progress.
    State& state = *m_state;
    Bundle bundle;
    bundle.m_references.reserve(guids.size());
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
        const std::uint32_t value = state.request(type, key, priority, NO_DEADLINE, chain, &located);
        bundle.m_references.push_back(UntypedAssetReference{this, state.handle_of(value)});
    }
    state.push(chain);
    return bundle;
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
    return AssetError{.code = chunk.error_code[at], .message = chunk.error_message[at], .guid = chunk.guid[at]};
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

    PROFILE_SCOPE("Assets: pump");
    state.frame.store(frame, std::memory_order_relaxed);
    state.reclaim(frame);
    state.process_completions(frame);
    state.process_pending(frame);
    {
        PROFILE_SCOPE("Assets: dispatch");
        state.dispatch(frame);
    }
    state.process_completions(frame);
    state.update_counts();
    state.resume_waiters();
    PROFILE_COUNTER("Assets: queued", state.queued.load(std::memory_order_relaxed));
    PROFILE_COUNTER("Assets: in flight", state.in_flight);
    PROFILE_COUNTER("Assets: live", state.live.load(std::memory_order_relaxed));
}

auto
AssetManager::evict_unreferenced(std::uint32_t maximum) -> std::uint32_t
{
    // Least recently released first; a slot referenced again meanwhile only leaves the list.
    State& state = *m_state;
    state.require_owner("AssetManager::evict_unreferenced");
    const std::uint64_t now = state.frame.load(std::memory_order_relaxed);
    std::uint32_t evicted = 0;
    std::uint32_t index = state.lists[LIST_UNREFERENCED].head;
    while (index != NO_ASSET_INDEX && evicted < maximum)
    {
        const std::uint32_t next = state.owned(index).next;
        state.unlink(index);
        SlotChunk& chunk = *state.chunk_of(index);
        const std::uint32_t at = index & CHUNK_MASK;
        std::uint32_t expected = 0;
        if (chunk.references[at].compare_exchange_strong(expected, DEAD_REFERENCES, std::memory_order_acq_rel))
        {
            const std::uint64_t hot = chunk.hot[at].load(std::memory_order_relaxed);
            chunk.hot[at].store(make_hot(hot_generation(hot), AssetState::EVICTING, hot_type(hot), hot_payload(hot)), std::memory_order_release);
            state.retire(index, now);
            ++evicted;
        }
        index = next;
    }
    state.evicted.fetch_add(evicted, std::memory_order_relaxed);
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
    return AssetInformation{
        .guid = chunk.guid[at],
        .variant = chunk.variant[at],
        .type = hot_type(*hot) != NO_ASSET_TYPE ? state.types[hot_type(*hot)].operations.name : std::string_view{},
        .state = hot_state(*hot),
        .priority = static_cast<RequestPriority>(chunk.priority[at].load(std::memory_order_relaxed)),
        .references = (references & DEAD_REFERENCES) != 0 ? 0 : references,
        .bytes = chunk.bytes[at].load(std::memory_order_relaxed),
        .error = hot_state(*hot) == AssetState::LOAD_FAILED ? AssetError{.code = chunk.error_code[at], .message = chunk.error_message[at], .guid = chunk.guid[at]}
                                                      : AssetError{},
        .requested_frame = chunk.owned[at].requested_frame,
        .ready_frame = chunk.owned[at].ready_frame,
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
