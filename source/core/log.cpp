// The log's process-wide state (the sink and the minimum severity, atomics), the standard error sink and the ring sink.
module gfx.core.log;

import std;
import gfx.core.enums;

namespace gfx
{

namespace
{

/// The sink records go to when the application set none.
auto
default_sink() noexcept -> StandardErrorLogSink&
{
    static StandardErrorLogSink sink;
    return sink;
}

std::atomic<LogSink*> g_sink{nullptr};
std::atomic<LogSeverity> g_severity{DEFAULT_LOG_SEVERITY};

/// @p text cut to @p capacity bytes, without splitting a UTF-8 sequence.
auto
cut(std::string_view text,
    std::size_t capacity) noexcept -> std::string_view
{
    return text.size() <= capacity ? text : text.substr(0, complete_characters(text.substr(0, capacity)));
}

} // namespace

auto
complete_characters(std::string_view text) noexcept -> std::size_t
{
    // The last character's lead byte (at most three continuation bytes back), and whether its bytes all fit.
    std::size_t lead = text.size();
    while (lead > 0 && text.size() - lead < 4)
    {
        --lead;
        const auto byte = static_cast<unsigned char>(text[lead]);
        if ((byte & 0xC0U) != 0x80U)
        {
            const std::size_t length = byte < 0x80U ? 1 : (byte & 0xE0U) == 0xC0U ? 2 : (byte & 0xF0U) == 0xE0U ? 3 : 4;
            return lead + length > text.size() ? lead : text.size();
        }
    }
    return text.size();
}

void
StandardErrorLogSink::write(const LogRecord& record) noexcept
{
    // One line per record; the stream is shared, so lines are written whole under the lock.
    try
    {
        const std::scoped_lock lock{m_mutex};
        std::cerr << '[' << to_string(record.severity) << "] " << record.origin << ": " << record.text << '\n';
    }
    catch (...)
    {
        // A log that cannot be written is dropped.
    }
}

MemoryLogSink::MemoryLogSink(std::size_t capacity)
    : m_slots(std::max<std::size_t>(1, capacity))
{
}

void
MemoryLogSink::write(const LogRecord& record) noexcept
{
    // Copy into the next slot of the ring (the oldest one once full).
    const std::scoped_lock lock{m_mutex};
    Slot& slot = m_slots[m_written % m_slots.size()];
    const std::string_view origin = cut(record.origin, slot.origin.size());
    const std::string_view text = cut(record.text, slot.text.size());
    slot.severity = record.severity;
    slot.origin_size = static_cast<std::uint16_t>(origin.size());
    slot.text_size = static_cast<std::uint16_t>(text.size());
    std::ranges::copy(origin, slot.origin.begin());
    std::ranges::copy(text, slot.text.begin());
    slot.time = record.time;
    ++m_written;
}

auto
MemoryLogSink::records() const -> std::vector<StoredLogRecord>
{
    // Oldest first: the ring starts after the newest record once it has wrapped.
    const std::scoped_lock lock{m_mutex};
    const std::size_t kept = static_cast<std::size_t>(std::min<std::uint64_t>(m_written, m_slots.size()));
    const std::uint64_t first = m_written - kept;
    std::vector<StoredLogRecord> result;
    result.reserve(kept);
    for (std::uint64_t index = first; index < m_written; ++index)
    {
        const Slot& slot = m_slots[index % m_slots.size()];
        result.push_back({.severity = slot.severity,
                          .origin = std::string{slot.origin.data(), slot.origin_size},
                          .text = std::string{slot.text.data(), slot.text_size},
                          .time = slot.time});
    }
    return result;
}

auto
MemoryLogSink::size() const noexcept -> std::size_t
{
    const std::scoped_lock lock{m_mutex};
    return static_cast<std::size_t>(std::min<std::uint64_t>(m_written, m_slots.size()));
}

auto
MemoryLogSink::written() const noexcept -> std::uint64_t
{
    const std::scoped_lock lock{m_mutex};
    return m_written;
}

void
MemoryLogSink::clear() noexcept
{
    const std::scoped_lock lock{m_mutex};
    m_written = 0;
}

void
set_log_sink(LogSink* sink) noexcept
{
    g_sink.store(sink, std::memory_order_release);
}

auto
log_sink() noexcept -> LogSink&
{
    LogSink* sink = g_sink.load(std::memory_order_acquire);
    return sink != nullptr ? *sink : default_sink();
}

void
set_log_severity(LogSeverity minimum) noexcept
{
    g_severity.store(minimum, std::memory_order_relaxed);
}

auto
log_severity() noexcept -> LogSeverity
{
    return g_severity.load(std::memory_order_relaxed);
}

auto
log_enabled(LogSeverity severity) noexcept -> bool
{
    return std::to_underlying(severity) >= std::to_underlying(log_severity());
}

void
write_log(const LogRecord& record) noexcept
{
    if (log_enabled(record.severity))
    {
        log_sink().write(record);
    }
}

} // namespace gfx
