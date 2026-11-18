/// @file events.cppm
/// @brief Animation events: the events a clip's playback passes are collected into an AnimationEventQueue of fixed
///        capacity (made once; pushing allocates nothing; what does not fit is counted as dropped). Forward playback fires
///        the events in [from, to) (a ONCE clip reaching its end includes the end), wrapping segments in order; backward
///        playback fires (to, from] from the latest down.
export module gfx.animation.runtime:events;

import std;
import gfx.animation.enums;
import gfx.animation.handles;
import :clip;

export namespace gfx::animation
{

/// @brief An event a playback passed.
struct FiredEvent
{
    EventName event{};         ///< Its name.
    std::uint32_t payload = 0; ///< The clip's value for it.
    float time = 0.0F;         ///< Its time in the clip.
    float weight = 0.0F;       ///< The playing clip's weight in the blend.
    std::uint32_t source = 0;  ///< The caller's (a character's index).
    std::uint32_t index = 0;   ///< Its index in the clip's events.
};

/// @brief Events collected in a frame: fixed capacity, filled in order, read, cleared.
class AnimationEventQueue
{
public:
    /// @brief A queue holding @p capacity events (allocates once).
    explicit AnimationEventQueue(std::size_t capacity);

    /// @brief Appends @p event; false (counted as dropped) when the queue is full.
    auto push(const FiredEvent& event) noexcept -> bool;

    /// @brief The events in the order they were pushed.
    [[nodiscard]] auto events() const noexcept -> std::span<const FiredEvent>;

    /// @brief Events that did not fit since the last clear().
    [[nodiscard]] auto dropped() const noexcept -> std::uint32_t;

    /// @brief The queue's capacity.
    [[nodiscard]] auto capacity() const noexcept -> std::size_t;

    /// @brief Empties the queue (storage kept).
    void clear() noexcept;

private:
    std::vector<FiredEvent> m_events{};
    std::size_t m_size = 0;
    std::uint32_t m_dropped = 0;
};

/// @brief Pushes into @p queue the events of @p clip that a playback from @p from to @p to with @p wraps passes
///        (advance_time()'s wraps), with @p weight and @p source. Allocates nothing.
void collect_events(const ClipView& clip,
                    float from,
                    float to,
                    std::int32_t wraps,
                    float weight,
                    std::uint32_t source,
                    AnimationEventQueue& queue) noexcept;

} // namespace gfx::animation
