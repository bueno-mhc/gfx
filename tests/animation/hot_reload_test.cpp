// Hot reload and frame problems: an asset file changed on disk reloads its clips behind their handles in Debug builds and the
// characters playing them rebind at the next update (Release builds do not look at the files); a changed skeleton is refused
// and an unreadable file fails, each logged; problems of an update are flagged in the report and logged when they start.
#include <gtest/gtest.h>

import std;
import gfx.core.log;
import gfx.core.math;
import gfx.animation;
import gfx.tests.animation_support;

namespace
{

using namespace gfx;
using namespace gfx::animation;
using namespace gfx::animation::literals;
using namespace std::chrono_literals;

constexpr AnimationGraphDefinition SWING = make_animation_graph([](GraphBuilder& graph) {
    return graph.clip("swing");
});

/// A clip of @p skeleton turning joint 14 about +x by @p amplitude (one sine over a second), with an event at its middle.
auto
swing_clip(const SkeletonView& skeleton,
           float amplitude) -> AnimationClip
{
    std::vector<float> times;
    std::vector<float> rotations;
    for (int key = 0; key <= 8; ++key)
    {
        const float fraction = static_cast<float>(key) / 8.0F;
        times.push_back(fraction);
        const Quaternion rotation = Quaternion::from_axis_angle({.x = 1.0F}, amplitude * std::sin(fraction * 6.2831853F));
        rotations.insert(rotations.end(), {rotation.x, rotation.y, rotation.z, rotation.w});
    }
    const std::array tracks{ClipTrackDescription{.target = TrackTarget::ROTATION, .target_index = 14, .times = times, .values = rotations}};
    const std::array events{ClipEventDescription{.time = 0.5F, .name = "middle"}};
    return AnimationClip{skeleton, {.name = "swing", .duration = 1.0F, .tracks = tracks, .events = events}};
}

/// The asset of @p skeleton with the swing clip of @p amplitude.
auto
asset(const SkeletonView& skeleton,
      float amplitude) -> std::vector<std::byte>
{
    const AnimationClip clip = swing_clip(skeleton, amplitude);
    AnimationAssetWriter writer;
    writer.add_clip(writer.add_skeleton(skeleton), clip.view());
    return writer.write();
}

/// Writes @p bytes to @p path and dates it @p seconds after the epoch of the file clock's now (so a rewrite is always newer).
void
write_file(const std::filesystem::path& path,
           std::span<const std::byte> bytes,
           std::chrono::seconds later)
{
    {
        std::ofstream file{path, std::ios::binary | std::ios::trunc};
        file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now() + later);
}

/// The largest rotation of joint 14 over @p frames updates of @p system.
auto
largest_swing(AnimationSystem& system,
              const Character& character,
              std::uint64_t& frame,
              int frames) -> float
{
    float largest = 0.0F;
    for (int count = 0; count < frames; ++count)
    {
        system.update({.delta_seconds = 1.0F / 60.0F, .frame = ++frame});
        const Quaternion rotation = pose_joint(character.local_pose(), 14).rotation;
        largest = std::max(largest, 2.0F * std::atan2(length(Vector3{.x = rotation.x, .y = rotation.y, .z = rotation.z}), std::abs(rotation.w)));
    }
    return largest;
}

/// A log sink for the test's duration.
struct CapturedLog
{
    MemoryLogSink sink{64};
    LogSink* previous = &log_sink();
    LogSeverity previous_severity = log_severity();

    CapturedLog()
    {
        set_log_sink(&sink);
        set_log_severity(LogSeverity::INFORMATION);
    }

    CapturedLog(const CapturedLog&) = delete;
    auto operator=(const CapturedLog&) -> CapturedLog& = delete;

    ~CapturedLog()
    {
        set_log_severity(previous_severity);
        set_log_sink(previous);
    }

    [[nodiscard]] auto count(LogSeverity severity,
                             std::string_view words) const -> std::size_t
    {
        return static_cast<std::size_t>(std::ranges::count_if(sink.records(), [&](const StoredLogRecord& record) {
            return record.severity == severity && std::string_view{record.text}.find(words) != std::string_view::npos;
        }));
    }
};

} // namespace

TEST(HotReloadTest, ChangedClipsReplaceTheOldOnesBehindTheirHandlesAndCharactersRebind)
{
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / "gfx_animation_hot_reload_test";
    std::filesystem::create_directories(directory);
    const std::filesystem::path path = directory / "hero.gfxanim";
    const Skeleton humanoid = gfx::tests::humanoid();
    write_file(path, asset(humanoid.view(), 0.3F), 0s);

    // A character playing the file's clip.
    AnimationLibrary library;
    const AssetContents contents = library.add_asset_file(path);
    ASSERT_EQ(contents.clips.size(), 1U);
    ASSERT_NE(library.watched_contents(path), nullptr);
    const AnimationGraphHandle graph = library.add_graph(AnimationGraph{SWING});
    AnimationSystem system{library};
    const std::array clips{ClipSlotBinding{.slot = "swing"_clip_slot, .clip = contents.clips[0]}};
    const Character hero = system.create_character({.graph = graph, .skeleton = contents.skeletons[0], .clips = clips});
    std::uint64_t frame = 0;
    EXPECT_NEAR(largest_swing(system, hero, frame, 70), 0.3F, 0.02F);

    // Nothing changed: nothing reloaded.
    EXPECT_TRUE(library.poll_changes().empty());
    const std::uint64_t generation = library.generation();

    // The clip rewritten with a larger swing.
    CapturedLog log;
    write_file(path, asset(humanoid.view(), 0.9F), 2s);
    const std::vector<AssetReload> reloads = library.poll_changes();
    if constexpr (!DEBUG_BUILD)
    {
        EXPECT_TRUE(reloads.empty()) << "Release builds do not look at the files";
        EXPECT_EQ(library.generation(), generation);
        return;
    }
    ASSERT_EQ(reloads.size(), 1U);
    EXPECT_EQ(reloads[0].result, AssetReloadResult::RELOADED) << reloads[0].message;
    EXPECT_EQ(reloads[0].clips, 1U);
    EXPECT_NE(library.generation(), generation);
    EXPECT_EQ(log.count(LogSeverity::INFORMATION, "reloaded"), 1U);
    const AnimationFrameReport& report = system.update({.delta_seconds = 1.0F / 60.0F, .frame = ++frame});
    EXPECT_EQ(report.rebound, 1U);
    EXPECT_TRUE((report.problems & AnimationFrameProblem::CLIPS_REBOUND) != AnimationFrameProblem::NONE);
    EXPECT_NEAR(largest_swing(system, hero, frame, 70), 0.9F, 0.02F) << "the character plays the new clip behind the same handle";

    // Another skeleton: refused, nothing replaced.
    std::vector<JointDescription> joints = gfx::tests::humanoid_joints();
    joints.push_back({.name = "tail", .parent = 0});
    const Skeleton other{"other", joints};
    write_file(path, asset(other.view(), 0.1F), 4s);
    const std::vector<AssetReload> refused = library.poll_changes();
    ASSERT_EQ(refused.size(), 1U);
    EXPECT_EQ(refused[0].result, AssetReloadResult::REFUSED);
    EXPECT_FALSE(refused[0].message.empty());
    EXPECT_NEAR(largest_swing(system, hero, frame, 70), 0.9F, 0.02F) << "still the reloaded clip";

    // Not an asset: failed, logged.
    const std::array<std::byte, 16> garbage{};
    write_file(path, garbage, 6s);
    const std::vector<AssetReload> failed = library.poll_changes();
    ASSERT_EQ(failed.size(), 1U);
    EXPECT_EQ(failed[0].result, AssetReloadResult::UNREADABLE);
    EXPECT_EQ(log.count(LogSeverity::WARNING, "not reloaded"), 2U);
    std::filesystem::remove_all(directory);
}

TEST(AnimationFrameProblemTest, ProblemsAreFlaggedEveryFrameAndLoggedWhenTheyStart)
{
    // Twelve characters each sending an event at 0.5 s into a system holding four: events dropped once (80 frames).
    AnimationLibrary library;
    Skeleton humanoid = gfx::tests::humanoid();
    const ClipHandle clip = library.add_clip(swing_clip(humanoid.view(), 0.2F));
    const SkeletonHandle skeleton = library.add_skeleton(std::move(humanoid));
    const AnimationGraphHandle graph = library.add_graph(AnimationGraph{SWING});
    AnimationSystem system{library, {.event_capacity = 4}};
    const std::array clips{ClipSlotBinding{.slot = "swing"_clip_slot, .clip = clip}};
    std::vector<Character> characters;
    for (int index = 0; index < 12; ++index)
    {
        characters.push_back(system.create_character({.graph = graph, .skeleton = skeleton, .clips = clips}));
    }

    CapturedLog log;
    AnimationFrameProblem seen = AnimationFrameProblem::NONE;
    for (std::uint64_t frame = 1; frame <= 80; ++frame)
    {
        const AnimationFrameReport& report = system.update({.delta_seconds = 1.0F / 60.0F, .frame = frame});
        seen = seen | report.problems;
        EXPECT_EQ((report.problems & AnimationFrameProblem::EVENTS_DROPPED) != AnimationFrameProblem::NONE, report.events_dropped > 0);
    }
    EXPECT_TRUE((seen & AnimationFrameProblem::EVENTS_DROPPED) != AnimationFrameProblem::NONE);
    EXPECT_EQ(log.count(LogSeverity::WARNING, "events dropped"), 1U) << "logged when the problem starts, not each frame it lasts";
}
