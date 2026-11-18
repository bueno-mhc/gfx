// Events: a fixed queue, and the segments of a playback (forward [from, to), wrapping; backward (to, from]) searched in the
// clip's events sorted by time.
module gfx.animation.runtime;

import std;
import gfx.animation.enums;
import gfx.animation.handles;

namespace gfx::animation
{

namespace
{

/// Pushes the events of [@p low, @p high) (@p include_high: [low, high]) in increasing time.
void
fire_forward(const ClipView& clip,
             float low,
             float high,
             bool include_high,
             float weight,
             std::uint32_t source,
             AnimationEventQueue& queue) noexcept
{
    const std::span<const ClipEventRecord> events = clip.events();
    auto event = std::ranges::lower_bound(events, low, std::less{}, &ClipEventRecord::time);
    for (; event != events.end() && (event->time < high || (include_high && event->time == high)); ++event)
    {
        queue.push({.event = EventName::from_value(event->hash), .payload = event->payload, .time = event->time, .weight = weight, .source = source,
                    .index = static_cast<std::uint32_t>(event - events.begin())});
    }
}

/// Pushes the events of (@p low, @p high] (@p include_low: [low, high]) in decreasing time.
void
fire_backward(const ClipView& clip,
              float low,
              float high,
              bool include_low,
              float weight,
              std::uint32_t source,
              AnimationEventQueue& queue) noexcept
{
    const std::span<const ClipEventRecord> events = clip.events();
    auto event = std::ranges::upper_bound(events, high, std::less{}, &ClipEventRecord::time);
    while (event != events.begin())
    {
        --event;
        if (event->time < low || (!include_low && event->time == low))
        {
            break;
        }
        queue.push({.event = EventName::from_value(event->hash), .payload = event->payload, .time = event->time, .weight = weight, .source = source,
                    .index = static_cast<std::uint32_t>(event - events.begin())});
    }
}

} // namespace

AnimationEventQueue::AnimationEventQueue(std::size_t capacity)
    : m_events(capacity)
{
}

auto
AnimationEventQueue::push(const FiredEvent& event) noexcept -> bool
{
    if (m_size == m_events.size())
    {
        ++m_dropped;
        return false;
    }
    m_events[m_size++] = event;
    return true;
}

auto
AnimationEventQueue::events() const noexcept -> std::span<const FiredEvent>
{
    return std::span<const FiredEvent>{m_events}.first(m_size);
}

auto
AnimationEventQueue::dropped() const noexcept -> std::uint32_t
{
    return m_dropped;
}

auto
AnimationEventQueue::capacity() const noexcept -> std::size_t
{
    return m_events.size();
}

void
AnimationEventQueue::clear() noexcept
{
    m_size = 0;
    m_dropped = 0;
}

void
collect_events(const ClipView& clip,
               float from,
               float to,
               std::int32_t wraps,
               float weight,
               std::uint32_t source,
               AnimationEventQueue& queue) noexcept
{
    const float duration = clip.duration();
    const bool once = clip.loop_mode() == LoopMode::ONCE;
    if (wraps > 0 || (wraps == 0 && to >= from))
    {
        // Forward: [from, end) then whole cycles then [0, to) — a ONCE clip reaching its end includes it.
        if (wraps == 0)
        {
            fire_forward(clip, from, to, once && to >= duration, weight, source, queue);
            return;
        }
        fire_forward(clip, from, duration, false, weight, source, queue);
        for (std::int32_t cycle = 1; cycle < wraps; ++cycle)
        {
            fire_forward(clip, 0.0F, duration, false, weight, source, queue);
        }
        fire_forward(clip, 0.0F, to, false, weight, source, queue);
        return;
    }

    // Backward: (to, from] down, then (0, end] cycles, then (to, end] — a ONCE clip reaching its start includes it.
    if (wraps == 0)
    {
        fire_backward(clip, to, from, once && to <= 0.0F, weight, source, queue);
        return;
    }
    fire_backward(clip, 0.0F, from, false, weight, source, queue);
    for (std::int32_t cycle = 1; cycle < -wraps; ++cycle)
    {
        fire_backward(clip, 0.0F, duration, false, weight, source, queue);
    }
    fire_backward(clip, to, duration, false, weight, source, queue);
}

} // namespace gfx::animation
