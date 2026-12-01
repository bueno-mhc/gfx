// IO backends (completion port, thread pool, fault injection), mapped files, aligned buffers and the read planner. Files
// live in a handle table per backend (lock-free lookups); the native work goes through native_files.hpp.
module;

#include "native_files.hpp"

module gfx.assets.storage;

import std;
import gfx.core.enums;
import gfx.core.errors;
import gfx.core.handles;
import gfx.core.handle_table;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.foundation;

namespace gfx::assets
{

namespace
{

/// An open file of a backend.
struct FileRecord
{
    void* native = nullptr;
    IoFileInformation information{};
};

using FileTable = backends::HandleTable<IoFileTag, FileRecord>;

/// The asset error of a native result.
auto
error_of(int result,
         std::string_view message) noexcept -> AssetError
{
    return AssetError{.code = result == native_files::NATIVE_NOT_FOUND ? AssetErrorCode::NOT_FOUND : AssetErrorCode::READ_FAILED, .message = message};
}

/// Opens @p path natively and records it.
auto
open_file(FileTable& files,
          std::string_view path,
          IoOpenFlag flags) -> std::expected<std::pair<IoFile, FileRecord>, AssetError>
{
    void* native = nullptr;
    native_files::FileInformation information{};
    const bool unbuffered = has_any(flags, IoOpenFlag::UNBUFFERED);
    const int result = native_files::open_file(path.data(), path.size(), unbuffered, &native, &information);
    if (result != native_files::NATIVE_SUCCESS)
    {
        return std::unexpected(error_of(result, "the file could not be opened"));
    }
    const FileRecord record{.native = native,
                            .information = IoFileInformation{.size = information.size,
                                                             .alignment = unbuffered ? std::max(information.sector_bytes == 0 ? DEFAULT_IO_SECTOR_BYTES : information.sector_bytes, 512U) : 1U,
                                                             .flags = flags}};
    return std::pair{files.insert(record), record};
}

/// Whether a read of @p size bytes at @p offset into @p destination respects @p alignment.
auto
aligned(std::uint64_t offset,
        const std::byte* destination,
        std::size_t size,
        std::uint32_t alignment) noexcept -> bool
{
    return alignment <= 1
           || (offset % alignment == 0 && size % alignment == 0 && reinterpret_cast<std::uintptr_t>(destination) % alignment == 0);
}

/// A positional read that waits, in pieces of at most 1 GiB.
auto
read_now(const FileRecord& record,
         std::uint64_t offset,
         std::span<std::byte> destination) noexcept -> std::expected<std::size_t, AssetError>
{
    if (!aligned(offset, destination.data(), destination.size(), record.information.alignment))
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::READ_FAILED, .message = "an unbuffered read must be aligned to the sector"});
    }
    std::size_t total = 0;
    while (total < destination.size())
    {
        const auto piece = static_cast<unsigned int>(std::min<std::size_t>(destination.size() - total, std::size_t{1} << 30U));
        unsigned int read = 0;
        const int result = native_files::read_at(record.native, offset + total, destination.data() + total, piece, &read);
        if (result != native_files::NATIVE_SUCCESS)
        {
            return std::unexpected(error_of(result, "the read failed"));
        }
        total += read;
        if (read < piece)
        {
            break;
        }
    }
    return total;
}

constexpr std::string_view NOT_OPEN = "the file is not open";

} // namespace

IoBackend::~IoBackend() = default;

// ================================================================================================= Completion port

struct CompletionPortIoBackend::State
{
    explicit State(std::uint32_t depth)
        : queue_depth{std::max(1U, depth)}
    {
    }

    FileTable files{BackendIdentity{AssetSubsystem::STORAGE}};
    void* port = nullptr;
    std::uint32_t queue_depth = 0;
    std::uint32_t overlapped_bytes = 0;
    std::unique_ptr<std::uint64_t[]> overlapped{};
    std::vector<std::uint64_t> tags{};
    std::vector<std::uint32_t> free_slots{};
    std::vector<IoCompletion> immediate{};
    std::uint32_t in_flight = 0;

    [[nodiscard]] auto slot_record(std::uint32_t slot) const noexcept -> void*
    {
        return reinterpret_cast<std::byte*>(overlapped.get()) + std::size_t{slot} * overlapped_bytes;
    }

    [[nodiscard]] auto slot_of(void* record) const noexcept -> std::uint32_t
    {
        return static_cast<std::uint32_t>((static_cast<std::byte*>(record) - reinterpret_cast<std::byte*>(overlapped.get())) / overlapped_bytes);
    }

    /// Completions taken from the port (immediate failures first), waiting up to @p milliseconds for the first.
    auto take(std::span<IoCompletion> completions,
              unsigned int milliseconds) noexcept -> std::size_t
    {
        std::size_t taken = 0;
        while (!immediate.empty() && taken < completions.size())
        {
            completions[taken++] = immediate.back();
            immediate.pop_back();
            --in_flight;
        }
        if (taken == completions.size() || in_flight == static_cast<std::uint32_t>(immediate.size()))
        {
            return taken;
        }
        std::array<native_files::NativeCompletion, 64> native{};
        unsigned int count = 0;
        const unsigned int capacity = static_cast<unsigned int>(std::min<std::size_t>(native.size(), completions.size() - taken));
        native_files::take_completions(port, native.data(), capacity, taken == 0 ? milliseconds : 0U, &count);
        for (unsigned int index = 0; index < count; ++index)
        {
            const std::uint32_t slot = slot_of(native[index].overlapped);
            completions[taken++] = IoCompletion{.tag = tags[slot],
                                                .bytes = native[index].bytes,
                                                .result = native[index].result == native_files::NATIVE_SUCCESS ? AssetErrorCode::NONE : AssetErrorCode::READ_FAILED};
            free_slots.push_back(slot);
            --in_flight;
        }
        return taken;
    }
};

CompletionPortIoBackend::CompletionPortIoBackend(std::uint32_t queue_depth)
    : m_state{std::make_unique<State>(queue_depth)}
{
    // The port, and one OVERLAPPED record per read in flight (8-aligned).
    State& state = *m_state;
    if (native_files::create_completion_port(&state.port) != native_files::NATIVE_SUCCESS)
    {
        throw_unsupported(AssetSubsystem::STORAGE, "CompletionPortIoBackend::CompletionPortIoBackend", "IO completion ports",
                          "this platform has no IO completion port (or it could not be made)", "use ThreadPoolIoBackend");
    }
    state.overlapped_bytes = (native_files::overlapped_bytes() + 7U) / 8U * 8U;
    state.overlapped = std::make_unique<std::uint64_t[]>(std::size_t{state.queue_depth} * state.overlapped_bytes / 8U);
    state.tags.resize(state.queue_depth);
    state.immediate.reserve(state.queue_depth);
    state.free_slots.reserve(state.queue_depth);
    for (std::uint32_t slot = state.queue_depth; slot > 0; --slot)
    {
        state.free_slots.push_back(slot - 1);
    }
}

CompletionPortIoBackend::~CompletionPortIoBackend()
{
    // Reads in flight cancelled and collected (their OVERLAPPED records must outlive them), then files and port closed.
    State& state = *m_state;
    state.files.for_each([](IoFile, const FileRecord& record) { native_files::cancel_reads(record.native); });
    std::array<IoCompletion, 64> drained{};
    for (std::uint32_t attempt = 0; state.in_flight > 0 && attempt < 1000; ++attempt)
    {
        static_cast<void>(state.take(drained, 10));
    }
    state.files.for_each([](IoFile, const FileRecord& record) { native_files::close_file(record.native); });
    native_files::close_completion_port(state.port);
}

auto
CompletionPortIoBackend::kind() const noexcept -> IoBackendKind
{
    return IoBackendKind::COMPLETION_PORT;
}

auto
CompletionPortIoBackend::open(std::string_view path,
                              IoOpenFlag flags) -> std::expected<IoFile, AssetError>
{
    State& state = *m_state;
    auto opened = open_file(state.files, path, flags);
    if (!opened)
    {
        return std::unexpected(opened.error());
    }
    if (native_files::associate(state.port, opened->second.native) != native_files::NATIVE_SUCCESS)
    {
        close(opened->first);
        return std::unexpected(AssetError{.code = AssetErrorCode::READ_FAILED, .message = "the file could not join the completion port"});
    }
    return opened->first;
}

void
CompletionPortIoBackend::close(IoFile file) noexcept
{
    try
    {
        if (const std::optional<FileRecord> record = m_state->files.remove(file))
        {
            native_files::close_file(record->native);
        }
    }
    catch (...)
    {
    }
}

auto
CompletionPortIoBackend::information(IoFile file) const noexcept -> std::optional<IoFileInformation>
{
    const FileRecord* record = m_state->files.find(file);
    return record != nullptr ? std::optional{record->information} : std::nullopt;
}

auto
CompletionPortIoBackend::submit(std::span<const IoRequest> requests) noexcept -> std::size_t
{
    // One slot per read; a read refused at once completes with its error (polled first).
    State& state = *m_state;
    std::size_t accepted = 0;
    for (const IoRequest& request : requests)
    {
        if (state.free_slots.empty())
        {
            break;
        }
        ++accepted;
        ++state.in_flight;
        const FileRecord* record = state.files.find(request.file);
        if (record == nullptr || request.destination.size() > std::numeric_limits<unsigned int>::max()
            || !aligned(request.offset, request.destination.data(), request.destination.size(), record->information.alignment))
        {
            state.immediate.push_back(IoCompletion{.tag = request.tag, .bytes = 0, .result = AssetErrorCode::READ_FAILED});
            continue;
        }
        const std::uint32_t slot = state.free_slots.back();
        state.free_slots.pop_back();
        state.tags[slot] = request.tag;
        const int result = native_files::start_read(record->native, request.offset, request.destination.data(),
                                                    static_cast<unsigned int>(request.destination.size()), state.slot_record(slot));
        if (result != native_files::NATIVE_PENDING)
        {
            state.free_slots.push_back(slot);
            state.immediate.push_back(IoCompletion{.tag = request.tag, .bytes = 0, .result = AssetErrorCode::READ_FAILED});
        }
    }
    return accepted;
}

auto
CompletionPortIoBackend::poll(std::span<IoCompletion> completions) noexcept -> std::size_t
{
    return m_state->take(completions, 0);
}

auto
CompletionPortIoBackend::wait(std::span<IoCompletion> completions,
                              std::chrono::microseconds timeout) noexcept -> std::size_t
{
    const auto milliseconds = static_cast<unsigned int>(std::min<std::int64_t>((timeout.count() + 999) / 1000, 0x7FFFFFFF));
    return m_state->take(completions, milliseconds);
}

auto
CompletionPortIoBackend::in_flight() const noexcept -> std::uint32_t
{
    return m_state->in_flight;
}

auto
CompletionPortIoBackend::queue_depth() const noexcept -> std::uint32_t
{
    return m_state->queue_depth;
}

auto
CompletionPortIoBackend::read(IoFile file,
                              std::uint64_t offset,
                              std::span<std::byte> destination) noexcept -> std::expected<std::size_t, AssetError>
{
    const FileRecord* record = m_state->files.find(file);
    if (record == nullptr)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::READ_FAILED, .message = NOT_OPEN});
    }
    return read_now(*record, offset, destination);
}

// ================================================================================================= Thread pool

struct ThreadPoolIoBackend::State
{
    /// A read handed to a reading thread.
    struct Pending
    {
        void* native = nullptr;
        std::uint64_t offset = 0;
        std::byte* destination = nullptr;
        std::uint32_t size = 0;
        std::uint32_t alignment = 1;
        std::uint64_t tag = 0;
    };

    State(std::uint32_t threads,
          std::uint32_t depth)
        : queue_depth{std::max(1U, depth)}
        , requests{queue_depth}
        , completions{queue_depth}
    {
        for (std::uint32_t thread = 0; thread < std::max(1U, threads); ++thread)
        {
            workers.emplace_back([this] { work(); });
        }
    }

    ~State()
    {
        stopping.store(true);
        work_available.release(static_cast<std::ptrdiff_t>(workers.size()));
        workers.clear();
    }

    State(const State&) = delete;
    auto operator=(const State&) -> State& = delete;

    void work() noexcept
    {
        while (true)
        {
            work_available.acquire();
            if (stopping.load())
            {
                return;
            }
            const std::optional<Pending> pending = requests.try_pop();
            if (!pending)
            {
                continue;
            }
            unsigned int read = 0;
            const int result = native_files::read_at(pending->native, pending->offset, pending->destination, pending->size, &read);
            finish(IoCompletion{.tag = pending->tag, .bytes = read, .result = result == native_files::NATIVE_SUCCESS ? AssetErrorCode::NONE : AssetErrorCode::READ_FAILED});
        }
    }

    void finish(const IoCompletion& completion) noexcept
    {
        while (!completions.try_push(completion))
        {
            std::this_thread::yield();
        }
        done.release();
    }

    /// Pops @p count completions known to be there (their semaphore counts taken), then any others available.
    auto take(std::span<IoCompletion> output,
              std::size_t known) noexcept -> std::size_t
    {
        std::size_t taken = 0;
        while (taken < output.size() && (taken < known || done.try_acquire()))
        {
            std::optional<IoCompletion> completion = completions.try_pop();
            while (!completion)
            {
                std::this_thread::yield();
                completion = completions.try_pop();
            }
            output[taken++] = *completion;
            in_flight.fetch_sub(1, std::memory_order_relaxed);
        }
        return taken;
    }

    FileTable files{BackendIdentity{AssetSubsystem::STORAGE}};
    std::uint32_t queue_depth = 0;
    BoundedQueue<Pending> requests;
    BoundedQueue<IoCompletion> completions;
    std::counting_semaphore<> work_available{0};
    std::counting_semaphore<> done{0};
    std::atomic<std::uint32_t> in_flight{0};
    std::atomic<bool> stopping{false};
    std::vector<std::jthread> workers{};
};

ThreadPoolIoBackend::ThreadPoolIoBackend(std::uint32_t threads,
                                         std::uint32_t queue_depth)
    : m_state{std::make_unique<State>(threads, queue_depth)}
{
}

ThreadPoolIoBackend::~ThreadPoolIoBackend()
{
    // The workers finish what they took and stop; then the files close.
    std::array<IoCompletion, 64> drained{};
    while (m_state->in_flight.load() > 0)
    {
        static_cast<void>(wait(drained, std::chrono::milliseconds{10}));
    }
    std::vector<void*> handles;
    m_state->files.for_each([&](IoFile, const FileRecord& record) { handles.push_back(record.native); });
    m_state.reset();
    for (void* handle : handles)
    {
        native_files::close_file(handle);
    }
}

auto
ThreadPoolIoBackend::kind() const noexcept -> IoBackendKind
{
    return IoBackendKind::THREAD_POOL;
}

auto
ThreadPoolIoBackend::open(std::string_view path,
                          IoOpenFlag flags) -> std::expected<IoFile, AssetError>
{
    return open_file(m_state->files, path, flags).transform([](const auto& opened) { return opened.first; });
}

void
ThreadPoolIoBackend::close(IoFile file) noexcept
{
    try
    {
        if (const std::optional<FileRecord> record = m_state->files.remove(file))
        {
            native_files::close_file(record->native);
        }
    }
    catch (...)
    {
    }
}

auto
ThreadPoolIoBackend::information(IoFile file) const noexcept -> std::optional<IoFileInformation>
{
    const FileRecord* record = m_state->files.find(file);
    return record != nullptr ? std::optional{record->information} : std::nullopt;
}

auto
ThreadPoolIoBackend::submit(std::span<const IoRequest> requests) noexcept -> std::size_t
{
    State& state = *m_state;
    std::size_t accepted = 0;
    for (const IoRequest& request : requests)
    {
        if (state.in_flight.load(std::memory_order_relaxed) >= state.queue_depth)
        {
            break;
        }
        ++accepted;
        state.in_flight.fetch_add(1, std::memory_order_relaxed);
        const FileRecord* record = state.files.find(request.file);
        if (record == nullptr || request.destination.size() > std::numeric_limits<std::uint32_t>::max()
            || !aligned(request.offset, request.destination.data(), request.destination.size(), record->information.alignment))
        {
            state.finish(IoCompletion{.tag = request.tag, .bytes = 0, .result = AssetErrorCode::READ_FAILED});
            continue;
        }
        const State::Pending pending{.native = record->native,
                                     .offset = request.offset,
                                     .destination = request.destination.data(),
                                     .size = static_cast<std::uint32_t>(request.destination.size()),
                                     .alignment = record->information.alignment,
                                     .tag = request.tag};
        while (!state.requests.try_push(pending))
        {
            std::this_thread::yield();
        }
        state.work_available.release();
    }
    return accepted;
}

auto
ThreadPoolIoBackend::poll(std::span<IoCompletion> completions) noexcept -> std::size_t
{
    return m_state->take(completions, 0);
}

auto
ThreadPoolIoBackend::wait(std::span<IoCompletion> completions,
                          std::chrono::microseconds timeout) noexcept -> std::size_t
{
    State& state = *m_state;
    if (completions.empty())
    {
        return 0;
    }
    if (!state.done.try_acquire_for(timeout))
    {
        return 0;
    }
    return state.take(completions, 1);
}

auto
ThreadPoolIoBackend::in_flight() const noexcept -> std::uint32_t
{
    return m_state->in_flight.load(std::memory_order_relaxed);
}

auto
ThreadPoolIoBackend::queue_depth() const noexcept -> std::uint32_t
{
    return m_state->queue_depth;
}

auto
ThreadPoolIoBackend::read(IoFile file,
                          std::uint64_t offset,
                          std::span<std::byte> destination) noexcept -> std::expected<std::size_t, AssetError>
{
    const FileRecord* record = m_state->files.find(file);
    if (record == nullptr)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::READ_FAILED, .message = NOT_OPEN});
    }
    return read_now(*record, offset, destination);
}

// ================================================================================================= Fault injection

struct FaultInjectingIoBackend::State
{
    /// What was decided for a read when it was submitted (decisions in submission order: the seed fixes them).
    struct Decision
    {
        std::span<std::byte> destination{};
        bool fail = false;
        bool damage = false;
        std::size_t damaged_byte = 0;
    };

    IoBackend* inner = nullptr;
    FaultInjection injection{};
    std::mt19937_64 random{};
    std::mutex mutex{};
    std::unordered_map<std::uint64_t, Decision> decisions{};
    std::vector<std::pair<std::chrono::steady_clock::time_point, IoCompletion>> held{};
    std::atomic<std::uint64_t> failures{0};
    std::atomic<std::uint64_t> damages{0};

    auto decide(std::span<std::byte> destination) -> Decision
    {
        std::uniform_real_distribution<double> chance{0.0, 1.0};
        Decision decision{.destination = destination};
        decision.fail = chance(random) < injection.failure_probability;
        decision.damage = !decision.fail && !destination.empty() && chance(random) < injection.damage_probability;
        decision.damaged_byte = destination.empty() ? 0 : static_cast<std::size_t>(random() % destination.size());
        return decision;
    }

    /// Applies @p decision to a completed read.
    void apply(const Decision& decision,
               IoCompletion& completion) noexcept
    {
        if (completion.result != AssetErrorCode::NONE)
        {
            return;
        }
        if (decision.fail)
        {
            completion.result = AssetErrorCode::READ_FAILED;
            completion.bytes = 0;
            failures.fetch_add(1);
        }
        else if (decision.damage && decision.damaged_byte < completion.bytes)
        {
            decision.destination[decision.damaged_byte] ^= std::byte{0x5A};
            damages.fetch_add(1);
        }
    }

    /// Releases held completions whose latency passed into @p output.
    auto release(std::span<IoCompletion> output) -> std::size_t
    {
        const auto now = std::chrono::steady_clock::now();
        std::size_t released = 0;
        for (auto held_completion = held.begin(); held_completion != held.end() && released < output.size();)
        {
            if (held_completion->first <= now)
            {
                output[released++] = held_completion->second;
                held_completion = held.erase(held_completion);
            }
            else
            {
                ++held_completion;
            }
        }
        return released;
    }

    /// Takes the inner backend's completions (through @p take), applies the decisions, holds them for the latency.
    template<class Take>
    auto collect(std::span<IoCompletion> output,
                 Take&& take) -> std::size_t
    {
        std::size_t released = release(output);
        if (released == output.size())
        {
            return released;
        }
        std::array<IoCompletion, 64> taken{};
        const std::size_t count = take(std::span{taken}.first(std::min(taken.size(), output.size() - released)));
        const auto ready = std::chrono::steady_clock::now() + injection.latency;
        for (std::size_t index = 0; index < count; ++index)
        {
            IoCompletion completion = taken[index];
            {
                const std::scoped_lock lock{mutex};
                const auto found = decisions.find(completion.tag);
                if (found != decisions.end())
                {
                    apply(found->second, completion);
                    decisions.erase(found);
                }
            }
            if (injection.latency.count() > 0)
            {
                held.emplace_back(ready, completion);
            }
            else
            {
                output[released++] = completion;
            }
        }
        return released + release(output.subspan(released));
    }
};

FaultInjectingIoBackend::FaultInjectingIoBackend(IoBackend& inner,
                                                 FaultInjection injection)
    : m_state{std::make_unique<State>()}
{
    m_state->inner = &inner;
    m_state->injection = injection;
    m_state->random.seed(injection.seed);
}

FaultInjectingIoBackend::~FaultInjectingIoBackend() = default;

auto
FaultInjectingIoBackend::kind() const noexcept -> IoBackendKind
{
    return IoBackendKind::FAULT_INJECTING;
}

auto
FaultInjectingIoBackend::open(std::string_view path,
                              IoOpenFlag flags) -> std::expected<IoFile, AssetError>
{
    return m_state->inner->open(path, flags);
}

void
FaultInjectingIoBackend::close(IoFile file) noexcept
{
    m_state->inner->close(file);
}

auto
FaultInjectingIoBackend::information(IoFile file) const noexcept -> std::optional<IoFileInformation>
{
    return m_state->inner->information(file);
}

auto
FaultInjectingIoBackend::submit(std::span<const IoRequest> requests) noexcept -> std::size_t
{
    // Decisions made in submission order, then the reads handed on.
    State& state = *m_state;
    try
    {
        const std::scoped_lock lock{state.mutex};
        for (const IoRequest& request : requests)
        {
            state.decisions[request.tag] = state.decide(request.destination);
        }
    }
    catch (...)
    {
    }
    return state.inner->submit(requests);
}

auto
FaultInjectingIoBackend::poll(std::span<IoCompletion> completions) noexcept -> std::size_t
{
    try
    {
        return m_state->collect(completions, [&](std::span<IoCompletion> taken) { return m_state->inner->poll(taken); });
    }
    catch (...)
    {
        return 0;
    }
}

auto
FaultInjectingIoBackend::wait(std::span<IoCompletion> completions,
                              std::chrono::microseconds timeout) noexcept -> std::size_t
{
    try
    {
        // Held completions count: wait no longer than until the first one is due.
        State& state = *m_state;
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (true)
        {
            const std::size_t taken = state.collect(completions, [&](std::span<IoCompletion> into) { return state.inner->wait(into, std::chrono::microseconds{1000}); });
            if (taken > 0 || std::chrono::steady_clock::now() >= deadline || (state.held.empty() && state.inner->in_flight() == 0))
            {
                return taken;
            }
        }
    }
    catch (...)
    {
        return 0;
    }
}

auto
FaultInjectingIoBackend::in_flight() const noexcept -> std::uint32_t
{
    return m_state->inner->in_flight() + static_cast<std::uint32_t>(m_state->held.size());
}

auto
FaultInjectingIoBackend::queue_depth() const noexcept -> std::uint32_t
{
    return m_state->inner->queue_depth();
}

auto
FaultInjectingIoBackend::read(IoFile file,
                              std::uint64_t offset,
                              std::span<std::byte> destination) noexcept -> std::expected<std::size_t, AssetError>
{
    State& state = *m_state;
    State::Decision decision{};
    {
        const std::scoped_lock lock{state.mutex};
        decision = state.decide(destination);
    }
    if (state.injection.latency.count() > 0)
    {
        std::this_thread::sleep_for(state.injection.latency);
    }
    std::expected<std::size_t, AssetError> read = state.inner->read(file, offset, destination);
    if (!read)
    {
        return read;
    }
    IoCompletion completion{.bytes = static_cast<std::uint32_t>(*read)};
    state.apply(decision, completion);
    if (completion.result != AssetErrorCode::NONE)
    {
        return std::unexpected(AssetError{.code = completion.result, .message = "an injected read failure"});
    }
    return read;
}

auto
FaultInjectingIoBackend::failures() const noexcept -> std::uint64_t
{
    return m_state->failures.load();
}

auto
FaultInjectingIoBackend::damages() const noexcept -> std::uint64_t
{
    return m_state->damages.load();
}

// ================================================================================================= Mapped files, buffers

auto
MappedFile::open(std::string_view path) -> std::expected<MappedFile, AssetError>
{
    MappedFile mapped;
    const void* view = nullptr;
    unsigned long long size = 0;
    const int result = native_files::map_file(path.data(), path.size(), &mapped.m_file, &mapped.m_mapping, &view, &size);
    if (result != native_files::NATIVE_SUCCESS)
    {
        return std::unexpected(error_of(result, "the file could not be mapped"));
    }
    mapped.m_bytes = std::span{static_cast<const std::byte*>(view), static_cast<std::size_t>(size)};
    return mapped;
}

MappedFile::MappedFile(MappedFile&& other) noexcept
    : m_file{std::exchange(other.m_file, nullptr)}
    , m_mapping{std::exchange(other.m_mapping, nullptr)}
    , m_bytes{std::exchange(other.m_bytes, {})}
{
}

auto
MappedFile::operator=(MappedFile&& other) noexcept -> MappedFile&
{
    if (this != &other)
    {
        native_files::unmap_file(m_file, m_mapping, m_bytes.data(), m_bytes.size());
        m_file = std::exchange(other.m_file, nullptr);
        m_mapping = std::exchange(other.m_mapping, nullptr);
        m_bytes = std::exchange(other.m_bytes, {});
    }
    return *this;
}

MappedFile::~MappedFile()
{
    native_files::unmap_file(m_file, m_mapping, m_bytes.data(), m_bytes.size());
}

AlignedBuffer::AlignedBuffer(std::size_t size,
                             std::size_t alignment)
    : m_data{static_cast<std::byte*>(::operator new(std::max<std::size_t>(size, 1), std::align_val_t{std::max<std::size_t>(alignment, alignof(std::max_align_t))}))}
    , m_size{size}
    , m_alignment{std::max<std::size_t>(alignment, alignof(std::max_align_t))}
{
}

AlignedBuffer::AlignedBuffer(AlignedBuffer&& other) noexcept
    : m_data{std::exchange(other.m_data, nullptr)}
    , m_size{std::exchange(other.m_size, 0)}
    , m_alignment{std::exchange(other.m_alignment, 0)}
{
}

auto
AlignedBuffer::operator=(AlignedBuffer&& other) noexcept -> AlignedBuffer&
{
    if (this != &other)
    {
        if (m_data != nullptr)
        {
            ::operator delete(m_data, std::align_val_t{m_alignment});
        }
        m_data = std::exchange(other.m_data, nullptr);
        m_size = std::exchange(other.m_size, 0);
        m_alignment = std::exchange(other.m_alignment, 0);
    }
    return *this;
}

AlignedBuffer::~AlignedBuffer()
{
    if (m_data != nullptr)
    {
        ::operator delete(m_data, std::align_val_t{m_alignment});
    }
}

// ================================================================================================= Read planner

auto
plan_reads(std::span<ReadRange> ranges,
           const ReadPlanOptions& options,
           std::span<PlannedRead> reads) noexcept -> std::size_t
{
    // Sorted by file then offset; each read grows over the next range while the gap and the size allow.
    std::ranges::sort(ranges, [](const ReadRange& left, const ReadRange& right)
                      { return std::tuple{left.file, left.offset, left.size} < std::tuple{right.file, right.offset, right.size}; });
    const std::uint64_t alignment = std::max(1U, options.alignment);
    const auto down = [&](std::uint64_t value) { return value / alignment * alignment; };
    const auto up = [&](std::uint64_t value) { return (value + alignment - 1) / alignment * alignment; };
    std::size_t written = 0;
    for (std::uint32_t index = 0; index < ranges.size() && written < reads.size();)
    {
        PlannedRead read{.file = ranges[index].file, .offset = down(ranges[index].offset), .first = index, .count = 1};
        std::uint64_t end = ranges[index].offset + ranges[index].size;
        std::uint32_t next = index + 1;
        while (next < ranges.size() && ranges[next].file == read.file && ranges[next].offset <= end + options.gap
               && up(std::max(end, ranges[next].offset + ranges[next].size)) - read.offset <= options.maximum_bytes)
        {
            end = std::max(end, ranges[next].offset + ranges[next].size);
            ++read.count;
            ++next;
        }
        read.size = up(end) - read.offset;
        reads[written++] = read;
        index = next;
    }
    return written;
}

} // namespace gfx::assets
