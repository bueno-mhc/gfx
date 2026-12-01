/// @file io.cppm
/// @brief How the asset storage layer reads files.
///
/// - **IoBackend**: files opened once (setup), reads submitted in batches and collected as completions — one driving
///   thread submits, polls and waits (the pipeline's IO stage); positional reads that wait (read()) from any thread.
///   CompletionPortIoBackend: overlapped reads on an IO completion port (Windows), unbuffered when the file is opened so
///   (offsets, sizes and buffers aligned to the sector: IoFileInformation::alignment). ThreadPoolIoBackend: positional reads
///   on a pool of threads (portable). FaultInjectingIoBackend: wraps either and injects failures, damage and latency,
///   deterministically from a seed (chaos tests).
/// - **MappedFile**: a file mapped read-only (small, read-mostly packs).
/// - **plan_reads()**: sorts reads by file and offset and merges neighbors (gap and size limits, alignment), so one cell's
///   assets become a few sequential reads.
export module gfx.assets.storage:io;

import std;
import gfx.core.handles;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;

export namespace gfx::assets
{

/// @brief A read: @p destination.size() bytes of @p file at @p offset.
struct IoRequest
{
    IoFile file{};                      ///< The file.
    std::uint64_t offset = 0;           ///< Where (aligned for unbuffered files).
    std::span<std::byte> destination{}; ///< Where to (alive and untouched until its completion; aligned for unbuffered files).
    std::uint64_t tag = 0;              ///< The caller's, given back with the completion.
};

/// @brief A finished read.
struct IoCompletion
{
    std::uint64_t tag = 0;                       ///< The request's tag.
    std::uint32_t bytes = 0;                     ///< Bytes read (fewer at the end of the file).
    AssetErrorCode result = AssetErrorCode::NONE; ///< NONE, or why it failed (READ_FAILED, CANCELLED, ...).
};

/// @brief What an IO backend knows of an open file.
struct IoFileInformation
{
    std::uint64_t size = 0;                ///< Bytes.
    std::uint32_t alignment = 1;           ///< Offsets, sizes and buffers of reads must be multiples of it (unbuffered: the sector).
    IoOpenFlag flags = IoOpenFlag::NONE;   ///< How it was opened.
};

/// @brief Reads files (see the file's description).
class IoBackend : protected HandleIssuer
{
public:
    virtual ~IoBackend();

    IoBackend(const IoBackend&) = delete;
    auto operator=(const IoBackend&) -> IoBackend& = delete;

    /// @brief Which backend.
    [[nodiscard]] virtual auto kind() const noexcept -> IoBackendKind = 0;

    /// @brief Opens @p path (UTF-8) for reading (setup; any thread).
    [[nodiscard]] virtual auto open(std::string_view path,
                                    IoOpenFlag flags = IoOpenFlag::NONE) -> std::expected<IoFile, AssetError> = 0;

    /// @brief Closes @p file (its reads finished first).
    virtual void close(IoFile file) noexcept = 0;

    /// @brief What is known of @p file (std::nullopt when it is not open).
    [[nodiscard]] virtual auto information(IoFile file) const noexcept -> std::optional<IoFileInformation> = 0;

    /// @brief Starts reads, in order, as many as the queue takes (the driving thread): how many were accepted (a read refused
    ///        at once — a closed file, misaligned for an unbuffered file — is accepted and completes with its error).
    [[nodiscard]] virtual auto submit(std::span<const IoRequest> requests) noexcept -> std::size_t = 0;

    /// @brief Takes the completions available now, at most @p completions.size() (the driving thread).
    [[nodiscard]] virtual auto poll(std::span<IoCompletion> completions) noexcept -> std::size_t = 0;

    /// @brief Waits up to @p timeout for at least one completion, then takes those available (the driving thread).
    [[nodiscard]] virtual auto wait(std::span<IoCompletion> completions,
                                    std::chrono::microseconds timeout) noexcept -> std::size_t = 0;

    /// @brief Reads submitted and not yet taken as completions.
    [[nodiscard]] virtual auto in_flight() const noexcept -> std::uint32_t = 0;

    /// @brief Reads in flight at most.
    [[nodiscard]] virtual auto queue_depth() const noexcept -> std::uint32_t = 0;

    /// @brief Reads @p destination.size() bytes of @p file at @p offset now and waits (any thread, besides the queue): the
    ///        bytes read, or why not.
    [[nodiscard]] virtual auto read(IoFile file,
                                    std::uint64_t offset,
                                    std::span<std::byte> destination) noexcept -> std::expected<std::size_t, AssetError> = 0;

protected:
    IoBackend() = default;
};

/// @brief Overlapped reads on an IO completion port (Windows; elsewhere the constructor throws BackendCapabilityError).
class CompletionPortIoBackend final : public IoBackend
{
public:
    /// @param queue_depth Reads in flight at most.
    explicit CompletionPortIoBackend(std::uint32_t queue_depth = DEFAULT_IO_QUEUE_DEPTH);
    ~CompletionPortIoBackend() override;

    [[nodiscard]] auto kind() const noexcept -> IoBackendKind override;
    [[nodiscard]] auto open(std::string_view path,
                            IoOpenFlag flags = IoOpenFlag::NONE) -> std::expected<IoFile, AssetError> override;
    void close(IoFile file) noexcept override;
    [[nodiscard]] auto information(IoFile file) const noexcept -> std::optional<IoFileInformation> override;
    [[nodiscard]] auto submit(std::span<const IoRequest> requests) noexcept -> std::size_t override;
    [[nodiscard]] auto poll(std::span<IoCompletion> completions) noexcept -> std::size_t override;
    [[nodiscard]] auto wait(std::span<IoCompletion> completions,
                            std::chrono::microseconds timeout) noexcept -> std::size_t override;
    [[nodiscard]] auto in_flight() const noexcept -> std::uint32_t override;
    [[nodiscard]] auto queue_depth() const noexcept -> std::uint32_t override;
    [[nodiscard]] auto read(IoFile file,
                            std::uint64_t offset,
                            std::span<std::byte> destination) noexcept -> std::expected<std::size_t, AssetError> override;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

/// @brief Positional reads on a pool of threads (portable).
class ThreadPoolIoBackend final : public IoBackend
{
public:
    /// @param threads     Reading threads.
    /// @param queue_depth Reads in flight at most.
    explicit ThreadPoolIoBackend(std::uint32_t threads = 4,
                                 std::uint32_t queue_depth = DEFAULT_IO_QUEUE_DEPTH);
    ~ThreadPoolIoBackend() override;

    [[nodiscard]] auto kind() const noexcept -> IoBackendKind override;
    [[nodiscard]] auto open(std::string_view path,
                            IoOpenFlag flags = IoOpenFlag::NONE) -> std::expected<IoFile, AssetError> override;
    void close(IoFile file) noexcept override;
    [[nodiscard]] auto information(IoFile file) const noexcept -> std::optional<IoFileInformation> override;
    [[nodiscard]] auto submit(std::span<const IoRequest> requests) noexcept -> std::size_t override;
    [[nodiscard]] auto poll(std::span<IoCompletion> completions) noexcept -> std::size_t override;
    [[nodiscard]] auto wait(std::span<IoCompletion> completions,
                            std::chrono::microseconds timeout) noexcept -> std::size_t override;
    [[nodiscard]] auto in_flight() const noexcept -> std::uint32_t override;
    [[nodiscard]] auto queue_depth() const noexcept -> std::uint32_t override;
    [[nodiscard]] auto read(IoFile file,
                            std::uint64_t offset,
                            std::span<std::byte> destination) noexcept -> std::expected<std::size_t, AssetError> override;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

/// @brief What a FaultInjectingIoBackend injects.
struct FaultInjection
{
    std::uint64_t seed = 1;                ///< The same seed injects into the same reads.
    double failure_probability = 0.0;      ///< Reads that fail (READ_FAILED).
    double damage_probability = 0.0;       ///< Reads whose bytes get one byte changed (the checksum catches it).
    std::chrono::microseconds latency{0};  ///< Added to every completion (held back until it passes).
};

/// @brief Wraps a backend and injects failures, damage and latency (chaos tests). Same thread rules as the wrapped one.
class FaultInjectingIoBackend final : public IoBackend
{
public:
    FaultInjectingIoBackend(IoBackend& inner,
                            FaultInjection injection);
    ~FaultInjectingIoBackend() override;

    [[nodiscard]] auto kind() const noexcept -> IoBackendKind override;
    [[nodiscard]] auto open(std::string_view path,
                            IoOpenFlag flags = IoOpenFlag::NONE) -> std::expected<IoFile, AssetError> override;
    void close(IoFile file) noexcept override;
    [[nodiscard]] auto information(IoFile file) const noexcept -> std::optional<IoFileInformation> override;
    [[nodiscard]] auto submit(std::span<const IoRequest> requests) noexcept -> std::size_t override;
    [[nodiscard]] auto poll(std::span<IoCompletion> completions) noexcept -> std::size_t override;
    [[nodiscard]] auto wait(std::span<IoCompletion> completions,
                            std::chrono::microseconds timeout) noexcept -> std::size_t override;
    [[nodiscard]] auto in_flight() const noexcept -> std::uint32_t override;
    [[nodiscard]] auto queue_depth() const noexcept -> std::uint32_t override;
    [[nodiscard]] auto read(IoFile file,
                            std::uint64_t offset,
                            std::span<std::byte> destination) noexcept -> std::expected<std::size_t, AssetError> override;

    /// @brief Reads failed on purpose so far.
    [[nodiscard]] auto failures() const noexcept -> std::uint64_t;

    /// @brief Reads damaged on purpose so far.
    [[nodiscard]] auto damages() const noexcept -> std::uint64_t;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

/// @brief A file mapped read-only.
class MappedFile
{
public:
    /// @brief Maps @p path (UTF-8).
    [[nodiscard]] static auto open(std::string_view path) -> std::expected<MappedFile, AssetError>;

    MappedFile() = default;
    MappedFile(MappedFile&& other) noexcept;
    auto operator=(MappedFile&& other) noexcept -> MappedFile&;
    MappedFile(const MappedFile&) = delete;
    auto operator=(const MappedFile&) -> MappedFile& = delete;
    ~MappedFile();

    /// @brief Its bytes (valid while it lives).
    [[nodiscard]] auto bytes() const noexcept -> std::span<const std::byte>
    {
        return m_bytes;
    }

private:
    void* m_file = nullptr;
    void* m_mapping = nullptr;
    std::span<const std::byte> m_bytes{};
};

/// @brief A range a caller wants read.
struct ReadRange
{
    IoFile file{};             ///< The file.
    std::uint64_t offset = 0;  ///< First byte.
    std::uint64_t size = 0;    ///< Bytes.
    std::uint32_t index = 0;   ///< The caller's (which request it belongs to).
};

/// @brief A read plan_reads() made: [offset, offset + size) of a file covering ranges [first, first + count) of the sorted
///        ranges.
struct PlannedRead
{
    IoFile file{};            ///< The file.
    std::uint64_t offset = 0; ///< First byte (aligned down).
    std::uint64_t size = 0;   ///< Bytes (the end aligned up).
    std::uint32_t first = 0;  ///< First range it covers (in the sorted ranges).
    std::uint32_t count = 0;  ///< Ranges it covers.
};

/// @brief How plan_reads() merges.
struct ReadPlanOptions
{
    std::uint64_t gap = DEFAULT_READ_COALESCING_GAP;           ///< Largest gap between two ranges merged into one read.
    std::uint64_t maximum_bytes = DEFAULT_MAXIMUM_MERGED_READ; ///< Largest read made by merging (a larger range is read alone).
    std::uint32_t alignment = 1;                               ///< Reads start and end at multiples of it (unbuffered files).
};

/// @brief Sorts @p ranges by file and offset (in place) and writes the reads covering them into @p reads (room for
///        ranges.size() suffices): neighbors closer than the gap merged while the read stays within maximum_bytes.
///        Returns the reads written. Allocates nothing.
[[nodiscard]] auto plan_reads(std::span<ReadRange> ranges,
                              const ReadPlanOptions& options,
                              std::span<PlannedRead> reads) noexcept -> std::size_t;

/// @brief Memory aligned for unbuffered reads: @p size bytes at a multiple of @p alignment.
class AlignedBuffer
{
public:
    AlignedBuffer() = default;
    AlignedBuffer(std::size_t size,
                  std::size_t alignment);
    AlignedBuffer(AlignedBuffer&& other) noexcept;
    auto operator=(AlignedBuffer&& other) noexcept -> AlignedBuffer&;
    AlignedBuffer(const AlignedBuffer&) = delete;
    auto operator=(const AlignedBuffer&) -> AlignedBuffer& = delete;
    ~AlignedBuffer();

    /// @brief Its bytes.
    [[nodiscard]] auto bytes() noexcept -> std::span<std::byte>
    {
        return {m_data, m_size};
    }

    /// @brief Its size.
    [[nodiscard]] auto size() const noexcept -> std::size_t
    {
        return m_size;
    }

private:
    std::byte* m_data = nullptr;
    std::size_t m_size = 0;
    std::size_t m_alignment = 0;
};

} // namespace gfx::assets
