/// @file log.cppm
/// @brief A small process-wide log for the gfx libraries: records (a severity, an origin such as
///        "gfx::animation::RAGDOLL", a text) go to the current LogSink when their severity reaches the minimum. Logging
///        allocates nothing: log_message() formats into fixed storage of LOG_MESSAGE_CAPACITY bytes (longer texts are cut)
///        and the sink gets a view of it. The default sink writes to the standard error stream; MemoryLogSink keeps the
///        latest records in a bounded ring (tests, in-application consoles). Errors stay exceptions: the log is for what a
///        library substitutes, drops or decides on its own (a fallback path, a refusal noted, a queue that overflowed).
/// @code
/// gfx::MemoryLogSink console{512};
/// gfx::set_log_sink(&console);
/// gfx::set_log_severity(gfx::LogSeverity::INFORMATION);
/// gfx::log_message(gfx::LogSeverity::WARNING, "gfx::animation::GPU_RESOLVER", "no GPU resolver: {} characters skinned on the CPU", count);
/// @endcode
export module gfx.core.log;

import std;
export import gfx.core.enums;

export namespace gfx
{

/// @brief A record as a sink receives it: its text is valid during LogSink::write() only.
struct LogRecord
{
    LogSeverity severity = LogSeverity::INFORMATION;   ///< How much it matters.
    std::string_view origin{};                         ///< The library or subsystem ("gfx::animation::RAGDOLL").
    std::string_view text{};                           ///< The message (at most LOG_MESSAGE_CAPACITY bytes).
    std::chrono::steady_clock::time_point time{};      ///< When it was logged.
};

/// @brief Where records go. write() may be called from several threads at once: implementations synchronize.
class LogSink
{
public:
    virtual ~LogSink() = default;

    /// @brief Takes @p record (copy what must outlive the call).
    virtual void write(const LogRecord& record) noexcept = 0;
};

/// @brief Writes each record as one line to the standard error stream ("[WARNING] gfx::animation: text").
class StandardErrorLogSink final : public LogSink
{
public:
    void write(const LogRecord& record) noexcept override;

private:
    std::mutex m_mutex;
};

/// @brief A record a MemoryLogSink kept (its text copied).
struct StoredLogRecord
{
    LogSeverity severity = LogSeverity::INFORMATION; ///< How much it matters.
    std::string origin{};                            ///< The library or subsystem.
    std::string text{};                              ///< The message.
    std::chrono::steady_clock::time_point time{};    ///< When it was logged.
};

/// @brief Keeps the latest records in a ring of fixed capacity (storage allocated at construction; writes allocate
///        nothing and overwrite the oldest record when full).
class MemoryLogSink final : public LogSink
{
public:
    /// @param capacity Records kept (at least 1).
    explicit MemoryLogSink(std::size_t capacity = 256);

    void write(const LogRecord& record) noexcept override;

    /// @brief The records kept, oldest first (copies: allocates).
    [[nodiscard]] auto records() const -> std::vector<StoredLogRecord>;

    /// @brief Records kept now.
    [[nodiscard]] auto size() const noexcept -> std::size_t;

    /// @brief Records written since construction or clear(), kept or overwritten.
    [[nodiscard]] auto written() const noexcept -> std::uint64_t;

    /// @brief Forgets every record.
    void clear() noexcept;

private:
    /// A record's fixed storage.
    struct Slot
    {
        LogSeverity severity = LogSeverity::INFORMATION;
        std::uint16_t origin_size = 0;
        std::uint16_t text_size = 0;
        std::array<char, 64> origin{};
        std::array<char, LOG_MESSAGE_CAPACITY> text{};
        std::chrono::steady_clock::time_point time{};
    };

    mutable std::mutex m_mutex;
    std::vector<Slot> m_slots;
    std::uint64_t m_written = 0;
};

/// @brief Makes @p sink the log's destination (not owned: it must outlive its use; null: the default standard error sink).
void set_log_sink(LogSink* sink) noexcept;

/// @brief The current destination (the default sink when none was set).
[[nodiscard]] auto log_sink() noexcept -> LogSink&;

/// @brief Keeps records of @p minimum and above (DEFAULT_LOG_SEVERITY until set).
void set_log_severity(LogSeverity minimum) noexcept;

/// @brief The minimum severity kept.
[[nodiscard]] auto log_severity() noexcept -> LogSeverity;

/// @brief Whether a record of @p severity would be kept (test it before preparing costly arguments).
[[nodiscard]] auto log_enabled(LogSeverity severity) noexcept -> bool;

/// @brief Sends @p record to the current sink if its severity is kept.
void write_log(const LogRecord& record) noexcept;

/// @brief The size of @p text without a UTF-8 character its end cuts short (the size itself when the last character is
///        whole): where a text cut at a byte count should end.
[[nodiscard]] auto complete_characters(std::string_view text) noexcept -> std::size_t;

/// @brief Formats a record into fixed storage and sends it to the current sink, if @p severity is kept. Allocates nothing
///        for the standard formatters of numbers, strings and enumerations; a formatter that throws gives the text
///        "<log formatting failed>".
template<class... Arguments>
void
log_message(LogSeverity severity,
            std::string_view origin,
            std::format_string<Arguments...> format,
            Arguments&&... arguments) noexcept
{
    if (!log_enabled(severity))
    {
        return;
    }
    std::array<char, LOG_MESSAGE_CAPACITY> text{};
    std::size_t size = 0;
    try
    {
        const auto result = std::format_to_n(text.data(), static_cast<std::ptrdiff_t>(text.size()), format, std::forward<Arguments>(arguments)...);
        size = std::min(text.size(), static_cast<std::size_t>(result.size));
        if (static_cast<std::size_t>(result.size) > text.size())
        {
            // Cut: not inside a character.
            size = complete_characters(std::string_view{text.data(), size});
        }
    }
    catch (...)
    {
        constexpr std::string_view FAILED = "<log formatting failed>";
        std::ranges::copy(FAILED, text.begin());
        size = FAILED.size();
    }
    write_log({.severity = severity, .origin = origin, .text = std::string_view{text.data(), size}, .time = std::chrono::steady_clock::now()});
}

} // namespace gfx
