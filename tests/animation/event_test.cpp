// Events: forward playback fires [from, to) in order, across wraps segment after segment; a ONCE clip's end fires its last
// events; backward playback fires (to, from] downward; a full queue counts what it drops.
#include <gtest/gtest.h>

import std;
import gfx.animation;
import gfx.tests.animation_support;

namespace
{

using namespace gfx;
using namespace gfx::animation;
using namespace gfx::animation::literals;

/// The times of the events in @p queue, in order.
auto
times_of(const AnimationEventQueue& queue) -> std::vector<float>
{
    std::vector<float> times;
    for (const FiredEvent& event : queue.events())
    {
        times.push_back(event.time);
    }
    return times;
}

/// A clip of 2 s with events at 0, 0.5, 1 and 2 (the last named "end").
auto
clip_with_events(const Skeleton& skeleton,
                 LoopMode loop) -> AnimationClip
{
    static const std::array events{ClipEventDescription{.time = 1.0F, .name = "middle", .payload = 7}, ClipEventDescription{.time = 0.0F, .name = "start"},
                                   ClipEventDescription{.time = 0.5F, .name = "step"}, ClipEventDescription{.time = 2.0F, .name = "end"}};
    return AnimationClip{skeleton, {.name = "events", .duration = 2.0F, .loop = loop, .events = events}};
}

TEST(EventTest, ForwardPlaybackFiresHalfOpenSegmentsInOrder)
{
    const Skeleton skeleton = tests::humanoid();
    const AnimationClip clip = clip_with_events(skeleton, LoopMode::LOOP);
    AnimationEventQueue queue{16};
    collect_events(clip, 0.0F, 1.0F, 0, 0.5F, 3, queue);
    EXPECT_EQ(times_of(queue), (std::vector{0.0F, 0.5F})) << "the start included, the end not";
    ASSERT_EQ(queue.events().size(), 2U);
    EXPECT_EQ(queue.events()[0].event, "start"_event);
    EXPECT_EQ(queue.events()[0].weight, 0.5F);
    EXPECT_EQ(queue.events()[0].source, 3U);
    queue.clear();
    collect_events(clip, 1.0F, 1.5F, 0, 1.0F, 0, queue);
    ASSERT_EQ(queue.events().size(), 1U);
    EXPECT_EQ(queue.events()[0].event, "middle"_event);
    EXPECT_EQ(queue.events()[0].payload, 7U);

    // Across wraps: the rest of the cycle, whole cycles, the beginning of the next.
    queue.clear();
    collect_events(clip, 1.5F, 0.75F, 2, 1.0F, 0, queue);
    EXPECT_EQ(times_of(queue), (std::vector{0.0F, 0.5F, 1.0F, 0.0F, 0.5F})) << "an event at the end of a loop is the next cycle's start";
}

TEST(EventTest, AOnceClipFiresItsEndAndBackwardPlaybackFiresDownward)
{
    const Skeleton skeleton = tests::humanoid();
    const AnimationClip once = clip_with_events(skeleton, LoopMode::ONCE);
    AnimationEventQueue queue{16};
    collect_events(once, 1.5F, 2.0F, 0, 1.0F, 0, queue);
    EXPECT_EQ(times_of(queue), (std::vector{2.0F}));
    queue.clear();
    collect_events(once, 1.5F, 0.0F, 0, 1.0F, 0, queue);
    EXPECT_EQ(times_of(queue), (std::vector{1.0F, 0.5F, 0.0F})) << "reaching the start of a ONCE clip backward fires it";

    const AnimationClip looping = clip_with_events(skeleton, LoopMode::LOOP);
    queue.clear();
    collect_events(looping, 0.75F, 1.25F, -1, 1.0F, 0, queue);
    EXPECT_EQ(times_of(queue), (std::vector{0.5F, 2.0F})) << "(0, 0.75] down, then (1.25, 2] down";
}

TEST(EventTest, AFullQueueCountsWhatItDrops)
{
    const Skeleton skeleton = tests::humanoid();
    const AnimationClip clip = clip_with_events(skeleton, LoopMode::LOOP);
    AnimationEventQueue queue{3};
    collect_events(clip, 0.0F, 0.0F, 3, 1.0F, 0, queue); // three whole cycles: nine events
    EXPECT_EQ(queue.events().size(), 3U);
    EXPECT_EQ(queue.dropped(), 6U);
    EXPECT_EQ(queue.capacity(), 3U);
    queue.clear();
    EXPECT_EQ(queue.dropped(), 0U);
    EXPECT_TRUE(queue.events().empty());
}

} // namespace
