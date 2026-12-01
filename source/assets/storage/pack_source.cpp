// PackAssetSource: lookups in the virtual filesystem; synchronous reads into per-thread memory; asynchronous fetches —
// fixed tables of fetches and reads (indices recycled through free lists under one mutex: the IO stage takes, workers give
// back), reads planned per batch (sorted, merged), staging buffers pooled by power-of-two size, completions handed out in
// order through a ring only the IO stage touches. Each thread keeps, per source, a staging scratch and an output buffer (a
// thread_local in this implementation unit: never reached across modules).
module gfx.assets.storage;

import std;
import gfx.assets.enums;
import gfx.assets.errors;
import gfx.assets.core;

namespace gfx::assets
{

namespace
{

/// A thread's memory for one source.
struct ThreadBuffers
{
    std::uint64_t source = 0;
    ReadScratch scratch{};
    std::vector<std::byte> output{};
};

std::atomic<std::uint64_t> g_next_source{1};

/// This thread's buffers for the source numbered @p source (made at its first read from it).
auto
thread_buffers(std::uint64_t source) -> ThreadBuffers&
{
    thread_local std::vector<std::unique_ptr<ThreadBuffers>> buffers;
    for (const std::unique_ptr<ThreadBuffers>& held : buffers)
    {
        if (held->source == source)
        {
            return *held;
        }
    }
    buffers.push_back(std::make_unique<ThreadBuffers>());
    buffers.back()->source = source;
    return *buffers.back();
}

/// This thread's output memory for @p source, at least @p size bytes.
auto
output_memory(std::uint64_t source,
              std::uint64_t size) -> std::span<std::byte>
{
    ThreadBuffers& buffers = thread_buffers(source);
    if (buffers.output.size() < size)
    {
        buffers.output.resize(std::bit_ceil(static_cast<std::size_t>(size)));
    }
    return std::span{buffers.output}.first(static_cast<std::size_t>(size));
}

/// Smallest staging buffer: 2^MINIMUM_STAGING_CLASS bytes.
constexpr std::uint32_t MINIMUM_STAGING_CLASS = 16;

/// Size classes of staging buffers (powers of two up to 2^63).
constexpr std::uint32_t STAGING_CLASSES = 64;

/// Alignment of staging buffers (the sector size of unbuffered reads).
constexpr std::size_t STAGING_ALIGNMENT = DEFAULT_IO_SECTOR_BYTES;

/// Completions taken from the IO backend per call.
constexpr std::size_t IO_COMPLETIONS = 64;

auto
failure(AssetErrorCode code,
        AssetGuid guid) -> AssetError
{
    const std::string_view message = code == AssetErrorCode::CORRUPT     ? "a chunk of the pack is damaged"
                                     : code == AssetErrorCode::NOT_FOUND ? "no mounted pack holds the asset"
                                     : code == AssetErrorCode::OUT_OF_MEMORY ? "no memory to read the asset"
                                                                             : "the pack could not be read";
    return AssetError{.code = code, .message = message, .guid = guid};
}

} // namespace

struct PackAssetSource::State
{
    /// A fetch: what it reads, where its stored bytes land, how it ended.
    struct Fetch
    {
        VirtualEntry entry{};
        std::uint64_t tag = 0;
        std::uint32_t generation = 0;
        std::uint32_t read = NO_ASSET_INDEX;
        std::uint32_t next = NO_ASSET_INDEX;
        std::span<const std::byte> stored{};
        std::uint64_t base = 0;
        std::uint64_t end = 0;
        AssetErrorCode error = AssetErrorCode::NONE;
        bool live = false;
    };

    /// A read covering one or more fetches (merged neighbors).
    struct Read
    {
        std::uint64_t offset = 0;
        std::uint32_t buffer = NO_ASSET_INDEX;
        std::uint32_t first_fetch = NO_ASSET_INDEX;
        std::uint32_t users = 0;
    };

    PackAssetSourceDescription description{};

    // Shared by the IO stage and the workers (under mutex).
    std::mutex mutex{};
    std::vector<Fetch> fetches{};
    std::vector<Read> reads{};
    std::vector<std::uint32_t> free_fetches{};
    std::vector<std::uint32_t> free_reads{};
    std::vector<std::unique_ptr<AlignedBuffer>> buffers{};
    std::vector<std::uint8_t> buffer_classes{};
    std::array<std::vector<std::uint32_t>, STAGING_CLASSES> free_buffers{};

    // The IO stage alone.
    std::vector<std::uint32_t> ready{};
    std::size_t ready_head = 0;
    std::size_t ready_count = 0;
    std::uint32_t in_flight = 0;
    std::uint32_t reads_in_flight = 0;
    std::vector<ReadRange> ranges{};
    std::vector<PlannedRead> planned{};
    std::vector<IoRequest> io_requests{};
    std::array<IoCompletion, IO_COMPLETIONS> io_completions{};

    // Counters.
    std::atomic<std::uint64_t> entries{0};
    std::atomic<std::uint64_t> bytes{0};
    std::atomic<std::uint64_t> io_reads{0};
    std::atomic<std::uint64_t> io_bytes{0};
    std::atomic<std::uint64_t> merged{0};
    std::atomic<std::uint64_t> in_place{0};
    std::atomic<std::uint64_t> failures{0};
    std::atomic<std::uint32_t> staging_buffers{0};
    std::atomic<std::uint64_t> staging_bytes{0};

    explicit State(const PackAssetSourceDescription& wanted)
        : description{wanted}
    {
        const std::uint32_t capacity = std::max(1U, wanted.fetch_capacity);
        fetches.resize(capacity);
        reads.resize(capacity);
        free_fetches.reserve(capacity);
        free_reads.reserve(capacity);
        for (std::uint32_t index = capacity; index-- > 0;)
        {
            free_fetches.push_back(index);
            free_reads.push_back(index);
        }
        ready.resize(capacity);
        ranges.reserve(capacity);
        planned.resize(capacity);
        io_requests.reserve(capacity);
    }

    /// A staging buffer of at least @p size bytes (pooled by size class), or NO_ASSET_INDEX when out of memory. Under mutex.
    auto take_buffer(std::uint64_t size) noexcept -> std::uint32_t
    {
        const auto size_class = std::max(MINIMUM_STAGING_CLASS, static_cast<std::uint32_t>(std::bit_width(std::max<std::uint64_t>(size, 1) - 1)));
        if (size_class >= STAGING_CLASSES)
        {
            return NO_ASSET_INDEX;
        }
        std::vector<std::uint32_t>& free = free_buffers[size_class];
        if (!free.empty())
        {
            const std::uint32_t buffer = free.back();
            free.pop_back();
            return buffer;
        }
        try
        {
            // A new buffer, and room in its class's free list for every buffer of the class (returning it allocates nothing).
            buffers.push_back(std::make_unique<AlignedBuffer>(std::size_t{1} << size_class, STAGING_ALIGNMENT));
            buffer_classes.push_back(static_cast<std::uint8_t>(size_class));
            free.reserve(static_cast<std::size_t>(std::ranges::count(buffer_classes, static_cast<std::uint8_t>(size_class))));
        }
        catch (...)
        {
            if (buffers.size() > buffer_classes.size())
            {
                buffers.pop_back();
            }
            return NO_ASSET_INDEX;
        }
        staging_buffers.fetch_add(1, std::memory_order_relaxed);
        staging_bytes.fetch_add(std::uint64_t{1} << size_class, std::memory_order_relaxed);
        return static_cast<std::uint32_t>(buffers.size() - 1);
    }

    /// Gives back read @p read and its buffer. Under mutex.
    void free_read(std::uint32_t read) noexcept
    {
        Read& record = reads[read];
        if (record.buffer != NO_ASSET_INDEX)
        {
            free_buffers[buffer_classes[record.buffer]].push_back(record.buffer);
        }
        record = Read{};
        free_reads.push_back(read);
    }

    /// Gives back fetch @p fetch (its read when it was the last user). Under mutex.
    void free_fetch(std::uint32_t fetch) noexcept
    {
        Fetch& record = fetches[fetch];
        if (record.read != NO_ASSET_INDEX && --reads[record.read].users == 0)
        {
            free_read(record.read);
        }
        record.live = false;
        record.read = NO_ASSET_INDEX;
        record.stored = {};
        free_fetches.push_back(fetch);
    }

    /// Queues fetch @p fetch's completion (the IO stage).
    void push_ready(std::uint32_t fetch) noexcept
    {
        ready[(ready_head + ready_count) % ready.size()] = fetch;
        ++ready_count;
    }

    /// Hands out queued completions (a failed fetch is given back at once: the manager never releases it).
    auto drain_ready(std::span<FetchCompletion> completions) noexcept -> std::size_t
    {
        std::size_t emitted = 0;
        while (ready_count > 0 && emitted < completions.size())
        {
            const std::uint32_t fetch = ready[ready_head];
            ready_head = (ready_head + 1) % ready.size();
            --ready_count;
            --in_flight;
            Fetch& record = fetches[fetch];
            completions[emitted] = FetchCompletion{.tag = record.tag};
            if (record.error != AssetErrorCode::NONE)
            {
                completions[emitted].error = failure(record.error, record.entry.key.guid);
                failures.fetch_add(1, std::memory_order_relaxed);
                const std::scoped_lock lock{mutex};
                free_fetch(fetch);
            }
            ++emitted;
        }
        return emitted;
    }

    /// A read finished: each fetch it covers completes (with READ_FAILED when the read failed or ended before its bytes).
    void finish_read(const IoCompletion& completion) noexcept
    {
        const std::scoped_lock lock{mutex};
        finish_read_locked(completion);
    }

    /// finish_read() under mutex.
    void finish_read_locked(const IoCompletion& completion) noexcept
    {
        --reads_in_flight;
        const auto read = static_cast<std::uint32_t>(completion.tag);
        Read& record = reads[read];
        const std::uint64_t read_end = record.offset + completion.bytes;
        std::uint32_t fetch = record.first_fetch;
        std::uint32_t failed = 0;
        while (fetch != NO_ASSET_INDEX)
        {
            Fetch& member = fetches[fetch];
            const std::uint32_t next = member.next;
            if (completion.result != AssetErrorCode::NONE || member.end > read_end)
            {
                member.error = completion.result == AssetErrorCode::CORRUPT ? AssetErrorCode::CORRUPT : AssetErrorCode::READ_FAILED;
                member.read = NO_ASSET_INDEX;
                ++failed;
            }
            push_ready(fetch);
            fetch = next;
        }
        record.users -= failed;
        if (record.users == 0)
        {
            free_read(read);
        }
    }

    /// The fetch @p token names, if it is live.
    [[nodiscard]] auto fetch_of(std::uint64_t token) noexcept -> Fetch*
    {
        const auto index = static_cast<std::uint32_t>(token & 0xFFFFFFFFULL);
        if (index >= fetches.size() || fetches[index].generation != static_cast<std::uint32_t>(token >> 32U) || !fetches[index].live)
        {
            return nullptr;
        }
        return &fetches[index];
    }
};

PackAssetSource::PackAssetSource(VirtualFilesystem& filesystem,
                                 PackAssetSourceDescription description)
    : m_filesystem{&filesystem}
    , m_identity{g_next_source.fetch_add(1)}
    , m_state{std::make_unique<State>(description)}
{
}

PackAssetSource::~PackAssetSource() = default;

auto
PackAssetSource::locate(const AssetKey& key) const noexcept -> std::expected<SourceLocation, AssetError>
{
    const std::optional<VirtualEntry> entry = m_filesystem->find(key);
    if (!entry)
    {
        return std::unexpected(failure(AssetErrorCode::NOT_FOUND, key.guid));
    }
    return SourceLocation{.type = entry->type, .version = entry->version, .size = entry->size, .position = entry->pack_entry, .entry = entry->entry};
}

auto
PackAssetSource::read(const AssetKey& key,
                      [[maybe_unused]] const SourceLocation& location) noexcept -> std::expected<std::span<const std::byte>, AssetError>
{
    // Looked up again (the winner may have changed since locate()), read into this thread's memory.
    const std::optional<VirtualEntry> entry = m_filesystem->find(key);
    if (!entry)
    {
        return std::unexpected(failure(AssetErrorCode::NOT_FOUND, key.guid));
    }
    try
    {
        ThreadBuffers& buffers = thread_buffers(m_identity);
        const std::span<std::byte> output = output_memory(m_identity, entry->size);
        const AssetErrorCode result = m_filesystem->read(*entry, buffers.scratch, output);
        if (result != AssetErrorCode::NONE)
        {
            return std::unexpected(failure(result, key.guid));
        }
        m_state->entries.fetch_add(1, std::memory_order_relaxed);
        m_state->bytes.fetch_add(entry->size, std::memory_order_relaxed);
        return std::span<const std::byte>{output};
    }
    catch (...)
    {
        return std::unexpected(failure(AssetErrorCode::OUT_OF_MEMORY, key.guid));
    }
}

auto
PackAssetSource::dependencies(const AssetKey& key,
                              [[maybe_unused]] const SourceLocation& location,
                              std::span<AssetDependency> dependencies) const noexcept -> std::uint32_t
{
    const std::optional<VirtualEntry> entry = m_filesystem->find(key);
    return entry ? m_filesystem->dependencies(*entry, dependencies) : 0;
}

auto
PackAssetSource::fetches_asynchronously() const noexcept -> bool
{
    return m_state->description.asynchronous;
}

auto
PackAssetSource::submit_fetches(std::span<FetchRequest> requests) noexcept -> std::size_t
{
    // As many requests as fetch records and the backend's queue allow (merging only shrinks the reads), each located; the
    // reads planned over the batch, staged in pooled buffers and submitted together.
    State& state = *m_state;
    IoBackend& io = m_filesystem->io();
    const std::scoped_lock lock{state.mutex};
    const std::uint32_t queue_room = io.queue_depth() > io.in_flight() ? io.queue_depth() - io.in_flight() : 0;
    const std::size_t count = std::min({requests.size(), state.free_fetches.size(), std::size_t{queue_room}});
    state.ranges.clear();
    std::uint32_t alignment = 1;
    for (std::size_t request = 0; request < count; ++request)
    {
        const std::uint32_t fetch = state.free_fetches.back();
        state.free_fetches.pop_back();
        State::Fetch& record = state.fetches[fetch];
        record.generation = record.generation == std::numeric_limits<std::uint32_t>::max() ? 1 : record.generation + 1;
        record.live = true;
        record.tag = requests[request].tag;
        record.read = NO_ASSET_INDEX;
        record.next = NO_ASSET_INDEX;
        record.stored = {};
        record.error = AssetErrorCode::NONE;
        requests[request].token = (std::uint64_t{record.generation} << 32U) | fetch;

        // Unknown now, or mapped, or empty: complete at once; else a range to read.
        const std::optional<VirtualEntry> entry = m_filesystem->find(requests[request].key);
        const std::optional<StoredRange> range = entry ? m_filesystem->stored_range(*entry) : std::nullopt;
        record.entry = entry.value_or(VirtualEntry{.key = requests[request].key});
        if (!range)
        {
            record.error = entry ? AssetErrorCode::READ_FAILED : AssetErrorCode::NOT_FOUND;
            state.push_ready(fetch);
            continue;
        }
        record.base = range->first;
        record.end = range->end;
        if (!range->mapped.empty() || range->end == range->first)
        {
            record.stored = range->mapped.empty() ? std::span<const std::byte>{}
                                                  : range->mapped.subspan(static_cast<std::size_t>(range->first), static_cast<std::size_t>(range->end - range->first));
            state.push_ready(fetch);
            continue;
        }
        state.ranges.push_back(ReadRange{.file = range->file, .offset = range->first, .size = range->end - range->first, .index = fetch});
        alignment = std::max(alignment, range->alignment);
    }
    state.in_flight += static_cast<std::uint32_t>(count);

    // The reads: each in a staging buffer, covering its fetches (their stored bytes at their place in it).
    const std::size_t planned = plan_reads(state.ranges, ReadPlanOptions{.gap = state.description.merge_gap, .maximum_bytes = state.description.maximum_merged_read, .alignment = alignment},
                                           state.planned);
    state.io_requests.clear();
    for (std::size_t plan = 0; plan < planned; ++plan)
    {
        const PlannedRead& read = state.planned[plan];
        const std::uint32_t buffer = state.take_buffer(read.size);
        const std::uint32_t read_index = state.free_reads.back();
        state.free_reads.pop_back();
        State::Read& record = state.reads[read_index];
        record = State::Read{.offset = read.offset, .buffer = buffer, .users = read.count};
        for (std::uint32_t covered = read.first; covered < read.first + read.count; ++covered)
        {
            const ReadRange& range = state.ranges[covered];
            State::Fetch& fetch = state.fetches[range.index];
            fetch.read = read_index;
            fetch.next = record.first_fetch;
            record.first_fetch = range.index;
            if (buffer != NO_ASSET_INDEX)
            {
                fetch.stored = std::span<const std::byte>{state.buffers[buffer]->bytes()}.subspan(static_cast<std::size_t>(range.offset - read.offset),
                                                                                                  static_cast<std::size_t>(range.size));
            }
        }
        if (buffer == NO_ASSET_INDEX)
        {
            // No memory for its staging: its fetches fail.
            state.reads_in_flight += 1;
            state.finish_read_locked(IoCompletion{.tag = read_index, .bytes = 0, .result = AssetErrorCode::OUT_OF_MEMORY});
            continue;
        }
        if (read.count > 1)
        {
            state.merged.fetch_add(read.count, std::memory_order_relaxed);
        }
        state.io_requests.push_back(IoRequest{.file = read.file, .offset = read.offset, .destination = state.buffers[buffer]->bytes().first(static_cast<std::size_t>(read.size)),
                                              .tag = read_index});
    }
    const std::size_t submitted = io.submit(state.io_requests);
    state.reads_in_flight += static_cast<std::uint32_t>(state.io_requests.size());
    for (std::size_t refused = submitted; refused < state.io_requests.size(); ++refused)
    {
        // The queue had room by construction; were it full after all, the read fails rather than waiting forever.
        state.finish_read_locked(IoCompletion{.tag = state.io_requests[refused].tag, .bytes = 0, .result = AssetErrorCode::READ_FAILED});
    }
    for (std::size_t accepted = 0; accepted < submitted; ++accepted)
    {
        state.io_reads.fetch_add(1, std::memory_order_relaxed);
        state.io_bytes.fetch_add(state.io_requests[accepted].destination.size(), std::memory_order_relaxed);
    }
    return count;
}

auto
PackAssetSource::wait_fetches(std::span<FetchCompletion> completions,
                              std::chrono::microseconds timeout) noexcept -> std::size_t
{
    // Completions queued already first; then the backend's (waiting only when none was queued).
    State& state = *m_state;
    std::size_t emitted = state.drain_ready(completions);
    if (emitted < completions.size() && state.reads_in_flight > 0)
    {
        IoBackend& io = m_filesystem->io();
        const std::size_t taken = emitted == 0 && timeout.count() > 0 ? io.wait(state.io_completions, timeout) : io.poll(state.io_completions);
        for (std::size_t completion = 0; completion < taken; ++completion)
        {
            state.finish_read(state.io_completions[completion]);
        }
        emitted += state.drain_ready(completions.subspan(emitted));
    }
    return emitted;
}

auto
PackAssetSource::expand(const FetchRequest& request) noexcept -> std::expected<std::span<const std::byte>, AssetError>
{
    // Stored uncompressed: checked and handed over in its staging buffer; else checked and decompressed into this thread's
    // memory.
    State& state = *m_state;
    const State::Fetch* fetch = state.fetch_of(request.token);
    if (fetch == nullptr)
    {
        return std::unexpected(failure(AssetErrorCode::READ_FAILED, request.key.guid));
    }
    const VirtualEntry& entry = fetch->entry;
    try
    {
        if (m_filesystem->stored_uncompressed(entry))
        {
            const AssetErrorCode checked = m_filesystem->verify(entry, fetch->stored, fetch->base);
            if (checked != AssetErrorCode::NONE)
            {
                return std::unexpected(failure(checked, request.key.guid));
            }
            state.in_place.fetch_add(1, std::memory_order_relaxed);
            state.entries.fetch_add(1, std::memory_order_relaxed);
            state.bytes.fetch_add(entry.size, std::memory_order_relaxed);
            return fetch->stored;
        }
        const std::span<std::byte> output = output_memory(m_identity, entry.size);
        const AssetErrorCode expanded = m_filesystem->expand(entry, fetch->stored, fetch->base, output);
        if (expanded != AssetErrorCode::NONE)
        {
            return std::unexpected(failure(expanded, request.key.guid));
        }
        state.entries.fetch_add(1, std::memory_order_relaxed);
        state.bytes.fetch_add(entry.size, std::memory_order_relaxed);
        return std::span<const std::byte>{output};
    }
    catch (...)
    {
        return std::unexpected(failure(AssetErrorCode::OUT_OF_MEMORY, request.key.guid));
    }
}

void
PackAssetSource::release_fetch(const FetchRequest& request) noexcept
{
    State& state = *m_state;
    const std::scoped_lock lock{state.mutex};
    if (state.fetch_of(request.token) != nullptr)
    {
        state.free_fetch(static_cast<std::uint32_t>(request.token & 0xFFFFFFFFULL));
    }
}

auto
PackAssetSource::fetches_in_flight() const noexcept -> std::uint32_t
{
    return m_state->in_flight;
}

auto
PackAssetSource::reads() const noexcept -> std::uint64_t
{
    return m_state->entries.load(std::memory_order_relaxed);
}

auto
PackAssetSource::bytes_read() const noexcept -> std::uint64_t
{
    return m_state->bytes.load(std::memory_order_relaxed);
}

auto
PackAssetSource::statistics() const noexcept -> PackAssetSourceStatistics
{
    const State& state = *m_state;
    return PackAssetSourceStatistics{
        .entries = state.entries.load(std::memory_order_relaxed),
        .bytes = state.bytes.load(std::memory_order_relaxed),
        .reads = state.io_reads.load(std::memory_order_relaxed),
        .bytes_read = state.io_bytes.load(std::memory_order_relaxed),
        .merged_entries = state.merged.load(std::memory_order_relaxed),
        .in_place = state.in_place.load(std::memory_order_relaxed),
        .failures = state.failures.load(std::memory_order_relaxed),
        .staging_buffers = state.staging_buffers.load(std::memory_order_relaxed),
        .staging_bytes = state.staging_bytes.load(std::memory_order_relaxed),
    };
}

} // namespace gfx::assets
