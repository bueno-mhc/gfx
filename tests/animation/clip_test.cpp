// Clips: sampling against a double-precision evaluation of the keys (STEP, LINEAR with the shorter-way rotation, glTF's
// cubic Hermite splines), quantized keys within their precision, cursors that give the same bits whatever the order of
// the times asked for, morph weights and curves, every problem of a description at once, playback times with wraps, root
// motion extracted so that M(t) ∘ J'(t) = J(t) and composed across wraps, additive clips that rebuild their source.
#include <gtest/gtest.h>

import std;
import gfx.animation;
import gfx.tests.animation_support;

namespace
{

using namespace gfx;
using namespace gfx::animation;
using namespace gfx::animation::literals;

/// A track's keys kept by the test, to evaluate in double precision.
struct ReferenceTrack
{
    std::vector<float> times;
    std::vector<float> values;
};

/// Random keys: @p count times in [0, duration] (the first at 0), @p components per value (unit quaternions when 4).
auto
random_track(std::mt19937& generator,
             std::size_t count,
             std::uint32_t components,
             float duration,
             bool cubic) -> ReferenceTrack
{
    ReferenceTrack track;
    std::uniform_real_distribution<float> unit{0.0F, 1.0F};
    for (std::size_t key = 0; key < count; ++key)
    {
        track.times.push_back(duration * static_cast<float>(key) / static_cast<float>(count - 1) * (key == 0 || key + 1 == count ? 1.0F : 0.9F + 0.1F * unit(generator)));
    }
    std::ranges::sort(track.times);
    for (std::size_t key = 0; key < count; ++key)
    {
        for (int part = 0; part < (cubic ? 3 : 1); ++part)
        {
            if (components == 4 && (!cubic || part == 1))
            {
                const Quaternion rotation = tests::random_rotation(generator);
                track.values.insert(track.values.end(), {rotation.x, rotation.y, rotation.z, rotation.w});
            }
            else
            {
                for (std::uint32_t component = 0; component < components; ++component)
                {
                    track.values.push_back(unit(generator) * 2.0F - 1.0F);
                }
            }
        }
    }
    return track;
}

/// The value of @p track at @p time in double precision.
auto
reference_value(const ReferenceTrack& track,
                Interpolation interpolation,
                std::uint32_t components,
                double time) -> std::vector<double>
{
    const std::size_t stride = components * (interpolation == Interpolation::CUBIC_SPLINE ? 3 : 1);
    const std::size_t offset = interpolation == Interpolation::CUBIC_SPLINE ? components : 0;
    const auto next = std::ranges::upper_bound(track.times, static_cast<float>(time));
    const auto key = static_cast<std::size_t>(std::max<std::ptrdiff_t>(0, next - track.times.begin() - 1));
    const auto value = [&](std::size_t index, std::size_t part) {
        std::vector<double> result(components);
        for (std::uint32_t component = 0; component < components; ++component)
        {
            result[component] = track.values[index * stride + part + component];
        }
        return result;
    };
    std::vector<double> first = value(key, offset);
    if (interpolation == Interpolation::STEP || key + 1 >= track.times.size() || time <= track.times[key])
    {
        return first;
    }
    std::vector<double> second = value(key + 1, offset);
    const double span = track.times[key + 1] - track.times[key];
    const double fraction = (time - track.times[key]) / span;
    std::vector<double> result(components);
    if (interpolation == Interpolation::LINEAR)
    {
        double dot = 0;
        for (std::uint32_t component = 0; component < components; ++component)
        {
            dot += first[component] * second[component];
        }
        for (std::uint32_t component = 0; component < components; ++component)
        {
            const double target = components == 4 && dot < 0 ? -second[component] : second[component];
            result[component] = first[component] + (target - first[component]) * fraction;
        }
    }
    else
    {
        const double square = fraction * fraction;
        const double cube = square * fraction;
        const std::vector<double> out_tangent = value(key, 2 * components);
        const std::vector<double> in_tangent = value(key + 1, 0);
        for (std::uint32_t component = 0; component < components; ++component)
        {
            result[component] = (2 * cube - 3 * square + 1) * first[component] + (cube - 2 * square + fraction) * span * out_tangent[component]
                                 + (-2 * cube + 3 * square) * second[component] + (cube - square) * span * in_tangent[component];
        }
    }
    if (components == 4)
    {
        const double length = std::sqrt(result[0] * result[0] + result[1] * result[1] + result[2] * result[2] + result[3] * result[3]);
        for (double& component : result)
        {
            component /= length;
        }
    }
    return result;
}

/// The largest difference between @p joint of @p pose's @p target and @p expected (rotations up to sign).
auto
difference(std::span<const SoaJointTransform> pose,
           JointIndex joint,
           TrackTarget target,
           const std::vector<double>& expected) -> double
{
    const JointTransform transform = pose_joint(pose, joint);
    std::vector<double> actual;
    if (target == TrackTarget::TRANSLATION)
    {
        actual = {transform.translation.x, transform.translation.y, transform.translation.z};
    }
    else if (target == TrackTarget::SCALE)
    {
        actual = {transform.scale.x, transform.scale.y, transform.scale.z};
    }
    else
    {
        actual = {transform.rotation.x, transform.rotation.y, transform.rotation.z, transform.rotation.w};
        double dot = 0;
        for (std::size_t component = 0; component < 4; ++component)
        {
            dot += actual[component] * expected[component];
        }
        if (dot < 0)
        {
            for (double& component : actual)
            {
                component = -component;
            }
        }
    }
    double largest = 0;
    for (std::size_t component = 0; component < actual.size(); ++component)
    {
        largest = std::max(largest, std::abs(actual[component] - expected[component]));
    }
    return largest;
}

/// The angle of the rotation between @p first and @p second, in double precision: 2 atan2(|v|, |w|) of first⁻¹ ⊗ second
/// (an acos of their dot product turns the last bits of two separately normalized floats into ten-thousandths of a radian).
auto
rotation_angle(const Quaternion& first,
               const Quaternion& second) -> double
{
    const double aw = first.w, ax = first.x, ay = first.y, az = first.z;
    const double bw = second.w, bx = second.x, by = second.y, bz = second.z;
    const double w = aw * bw + ax * bx + ay * by + az * bz;
    const double x = aw * bx - bw * ax - (ay * bz - az * by);
    const double y = aw * by - bw * ay - (az * bx - ax * bz);
    const double z = aw * bz - bw * az - (ax * by - ay * bx);
    return 2.0 * std::atan2(std::sqrt(x * x + y * y + z * z), std::abs(w));
}

/// A clip of random tracks on the humanoid: per interpolation, a translation, rotation and scale track on its own joint.
struct RandomClip
{
    std::vector<ReferenceTrack> references;
    std::vector<ClipTrackDescription> tracks;
};

auto
random_clip(std::mt19937& generator) -> RandomClip
{
    RandomClip clip;
    const std::array interpolations{Interpolation::STEP, Interpolation::LINEAR, Interpolation::CUBIC_SPLINE};
    const std::array targets{TrackTarget::TRANSLATION, TrackTarget::ROTATION, TrackTarget::SCALE};
    clip.references.reserve(9);
    JointIndex joint = 1;
    for (const Interpolation interpolation : interpolations)
    {
        for (const TrackTarget target : targets)
        {
            const std::uint32_t components = target == TrackTarget::ROTATION ? 4 : 3;
            clip.references.push_back(random_track(generator, 7, components, 2.0F, interpolation == Interpolation::CUBIC_SPLINE));
            clip.tracks.push_back({.target = target, .target_index = joint++, .interpolation = interpolation, .times = clip.references.back().times,
                                   .values = clip.references.back().values});
        }
    }
    return clip;
}

TEST(ClipTest, ExactKeysMatchTheirDefinitionForEveryInterpolation)
{
    std::mt19937 generator{11};
    const Skeleton skeleton = tests::humanoid();
    const RandomClip random = random_clip(generator);
    const AnimationClip clip{skeleton, {.name = "random", .duration = 2.0F, .tracks = random.tracks, .encoding = KeyEncoding::EXACT}};
    std::vector<std::uint32_t> cursor(clip.view().track_count());
    std::vector<SoaJointTransform> pose(soa_group_count(skeleton.joint_count()));
    for (int step = 0; step <= 400; ++step)
    {
        const float time = -0.1F + 2.2F * static_cast<float>(step) / 400.0F; // past both ends too
        sample_clip(clip, skeleton, time, cursor, pose);
        for (std::size_t index = 0; index < random.tracks.size(); ++index)
        {
            const ClipTrackDescription& track = random.tracks[index];
            const std::uint32_t components = track.target == TrackTarget::ROTATION ? 4 : 3;
            const std::vector<double> expected = reference_value(random.references[index], track.interpolation, components, std::clamp(time, 0.0F, 2.0F));
            EXPECT_LT(difference(pose, static_cast<JointIndex>(track.target_index), track.target, expected), 2.0e-6)
                << to_string(track.interpolation) << ' ' << to_string(track.target) << " at " << time;
        }
        EXPECT_EQ(pose_joint(pose, 20), skeleton.view().rest_transform(20)) << "joints without tracks keep the rest pose";
    }
}

TEST(ClipTest, QuantizedKeysStayWithinTheirPrecision)
{
    std::mt19937 generator{12};
    const Skeleton skeleton = tests::humanoid();
    RandomClip random = random_clip(generator);
    std::erase_if(random.tracks, [](const ClipTrackDescription& track) { return track.interpolation == Interpolation::CUBIC_SPLINE; });
    const AnimationClip exact{skeleton, {.name = "exact", .duration = 2.0F, .tracks = random.tracks, .encoding = KeyEncoding::EXACT}};
    const AnimationClip quantized{skeleton, {.name = "quantized", .duration = 2.0F, .tracks = random.tracks}};
    EXPECT_FALSE(quantized.view().parts().words.empty());
    EXPECT_LT(quantized.view().parts().values.size(), exact.view().parts().values.size());
    std::vector<std::uint32_t> exact_cursor(exact.view().track_count());
    std::vector<std::uint32_t> quantized_cursor(quantized.view().track_count());
    std::vector<SoaJointTransform> exact_pose(soa_group_count(skeleton.joint_count()));
    std::vector<SoaJointTransform> quantized_pose(exact_pose.size());
    double largest_translation = 0;
    double largest_angle = 0;
    for (int step = 0; step <= 200; ++step)
    {
        const float time = 2.0F * static_cast<float>(step) / 200.0F;
        sample_clip(exact, skeleton, time, exact_cursor, exact_pose);
        sample_clip(quantized, skeleton, time, quantized_cursor, quantized_pose);
        for (const ClipTrackDescription& track : random.tracks)
        {
            const JointTransform a = pose_joint(exact_pose, static_cast<JointIndex>(track.target_index));
            const JointTransform b = pose_joint(quantized_pose, static_cast<JointIndex>(track.target_index));
            largest_translation = std::max({largest_translation, static_cast<double>(std::abs(a.translation.x - b.translation.x)),
                                            static_cast<double>(std::abs(a.scale.y - b.scale.y))});
            largest_angle = std::max(largest_angle, rotation_angle(a.rotation, b.rotation));
        }
    }
    EXPECT_LT(largest_translation, 2.0 / 65535.0 + 1.0e-6) << "a range of at most 2 in 16 bits";
    EXPECT_LT(largest_angle, 1.0e-4) << "smallest three in 16 bits: about 0.003 degrees";
}

TEST(ClipTest, CursorsGiveTheSameBitsWhateverTheOrderOfTheTimes)
{
    std::mt19937 generator{13};
    const Skeleton skeleton = tests::humanoid();
    const RandomClip random = random_clip(generator);
    const AnimationClip clip{skeleton, {.name = "random", .duration = 2.0F, .tracks = random.tracks}};
    std::vector<std::uint32_t> kept(clip.view().track_count());
    std::vector<SoaJointTransform> pose(soa_group_count(skeleton.joint_count()));
    std::vector<SoaJointTransform> fresh_pose(pose.size());
    std::uniform_real_distribution<float> any_time{0.0F, 2.0F};
    std::vector<float> times;
    for (int step = 0; step <= 100; ++step)
    {
        times.push_back(2.0F * static_cast<float>(step) / 100.0F); // forward
    }
    for (int step = 100; step >= 0; --step)
    {
        times.push_back(2.0F * static_cast<float>(step) / 100.0F); // backward
    }
    for (int step = 0; step < 200; ++step)
    {
        times.push_back(any_time(generator)); // anywhere
    }
    for (const float time : times)
    {
        std::vector<std::uint32_t> fresh(clip.view().track_count());
        sample_clip(clip, skeleton, time, kept, pose);
        sample_clip(clip, skeleton, time, fresh, fresh_pose);
        ASSERT_EQ(std::memcmp(pose.data(), fresh_pose.data(), pose.size() * sizeof(SoaJointTransform)), 0) << time;
    }
}

TEST(ClipTest, MorphWeightsAndCurvesAreSampled)
{
    const Skeleton skeleton = tests::humanoid();
    const std::array morph_times{0.0F, 1.0F};
    const std::array morph_values{0.0F, 1.0F};
    const std::array curve_times{0.0F, 0.5F, 1.0F};
    const std::array curve_values{1.0F, 0.0F, 1.0F};
    const std::array tracks{ClipTrackDescription{.target = TrackTarget::MORPH_WEIGHT, .target_index = 1, .times = morph_times, .values = morph_values},
                            ClipTrackDescription{.target = TrackTarget::CURVE, .target_index = 0, .interpolation = Interpolation::STEP, .times = curve_times,
                                                 .values = curve_values}};
    const std::array<std::string_view, 1> curves{"foot_contact_l"};
    const AnimationClip clip{skeleton, {.name = "blink", .duration = 1.0F, .tracks = tracks, .curve_names = curves, .morph_target_count = 2}};
    std::vector<std::uint32_t> cursor(clip.view().track_count());
    std::array<float, 2> weights{0.25F, 9.0F};
    sample_morph_weights(clip, 0.25F, cursor, weights);
    EXPECT_EQ(weights[0], 0.25F) << "a target without a track keeps its value";
    EXPECT_FLOAT_EQ(weights[1], 0.25F);
    EXPECT_EQ(clip.view().find_curve("foot_contact_l"_curve), 0U);
    EXPECT_EQ(clip.view().curve_name(0), "foot_contact_l");
    EXPECT_EQ(sample_curve(clip, 0, 0.4F), 1.0F);
    EXPECT_EQ(sample_curve(clip, 0, 0.6F), 0.0F);
    EXPECT_EQ(sample_curve(clip, 5, 0.6F), 0.0F) << "no such curve";
}

TEST(ClipTest, EveryProblemOfADescriptionIsReportedAtOnce)
{
    const Skeleton skeleton = tests::humanoid();
    const std::array good_times{0.0F, 1.0F};
    const std::array bad_times{0.5F, 0.5F};
    const std::array three{0.0F, 0.0F, 0.0F, 1.0F, 1.0F, 1.0F};
    const std::array tracks{
        ClipTrackDescription{.target = TrackTarget::TRANSLATION, .target_index = 99, .times = good_times, .values = three},  // no joint 99
        ClipTrackDescription{.target = TrackTarget::TRANSLATION, .target_index = 1, .times = bad_times, .values = three},    // times not increasing
        ClipTrackDescription{.target = TrackTarget::SCALE, .target_index = 2, .times = good_times, .values = good_times},    // too few values
        ClipTrackDescription{.target = TrackTarget::TRANSLATION, .target_index = 1, .times = good_times, .values = three},   // a second track for joint 1
    };
    try
    {
        const AnimationClip clip{skeleton, {.name = "", .duration = std::numeric_limits<float>::quiet_NaN(), .tracks = tracks}};
        FAIL() << "accepted";
    }
    catch (const AnimationError& error)
    {
        EXPECT_EQ(error.problems().size(), 6U) << error.what();
    }
}

TEST(ClipTest, PlaybackTimesWrapOrStopAtTheEnds)
{
    const Skeleton skeleton = tests::humanoid();
    const AnimationClip looping{skeleton, {.name = "loop", .duration = 2.0F}};
    const AnimationClip once{skeleton, {.name = "once", .duration = 2.0F, .loop = LoopMode::ONCE}};
    EXPECT_EQ(advance_time(looping, 1.5F, 0.25F).time, 1.75F);
    const ClipTime wrapped = advance_time(looping, 1.5F, 1.0F);
    EXPECT_FLOAT_EQ(wrapped.time, 0.5F);
    EXPECT_EQ(wrapped.wraps, 1);
    const ClipTime many = advance_time(looping, 0.0F, 7.0F);
    EXPECT_FLOAT_EQ(many.time, 1.0F);
    EXPECT_EQ(many.wraps, 3);
    const ClipTime backward = advance_time(looping, 0.5F, -1.0F);
    EXPECT_FLOAT_EQ(backward.time, 1.5F);
    EXPECT_EQ(backward.wraps, -1);
    EXPECT_EQ(advance_time(looping, 1.0F, 1.0F).time, 0.0F) << "the end is the start of the next cycle";
    const ClipTime ended = advance_time(once, 1.5F, 1.0F);
    EXPECT_EQ(ended.time, 2.0F);
    EXPECT_TRUE(ended.finished);
    EXPECT_EQ(ended.wraps, 0);
    EXPECT_FALSE(advance_time(once, 0.5F, 1.0F).finished);
    EXPECT_TRUE(advance_time(once, 0.5F, -1.0F).finished);
}

/// A walk of 2 s on the humanoid: the pelvis, 0.3 m off the vertical axis, moves 2 m forward (+z), turns a quarter turn
/// about +y and bobs.
auto
walk(const Skeleton& skeleton,
     RootMotionMode mode) -> AnimationClip
{
    static const std::array times{0.0F, 0.5F, 1.0F, 1.5F, 2.0F};
    static const std::array translations{0.3F, 1.0F, 0.0F, 0.3F, 0.95F, 0.5F, 0.3F, 1.0F, 1.0F, 0.3F, 0.95F, 1.5F, 0.3F, 1.0F, 2.0F};
    static const std::vector<float> rotations = [] {
        std::vector<float> values;
        for (const float time : times)
        {
            const Quaternion yaw = Quaternion::from_axis_angle({.y = 1.0F}, 0.25F * std::numbers::pi_v<float> * time);
            values.insert(values.end(), {yaw.x, yaw.y, yaw.z, yaw.w});
        }
        return values;
    }();
    static const std::array tracks{ClipTrackDescription{.target = TrackTarget::TRANSLATION, .target_index = 0, .times = times, .values = translations},
                                   ClipTrackDescription{.target = TrackTarget::ROTATION, .target_index = 0, .times = times, .values = rotations}};
    return AnimationClip{skeleton, {.name = "walk", .duration = 2.0F, .tracks = tracks, .root_motion = mode, .root_joint = 0, .encoding = KeyEncoding::EXACT}};
}

TEST(ClipTest, RootMotionTimesTheInPlaceRootGivesTheAnimatedRoot)
{
    const Skeleton skeleton = tests::humanoid();
    const AnimationClip original = walk(skeleton, RootMotionMode::NONE);
    for (const RootMotionMode mode : {RootMotionMode::TRANSLATION, RootMotionMode::TRANSLATION_AND_YAW, RootMotionMode::FULL})
    {
        const AnimationClip clip = walk(skeleton, mode);
        std::vector<std::uint32_t> cursor(clip.view().track_count());
        std::vector<std::uint32_t> original_cursor(original.view().track_count());
        std::vector<SoaJointTransform> pose(soa_group_count(skeleton.joint_count()));
        std::vector<SoaJointTransform> original_pose(pose.size());
        for (const float time : {0.0F, 0.5F, 1.0F, 1.5F, 2.0F})
        {
            sample_clip(clip, skeleton, time, cursor, pose);
            sample_clip(original, skeleton, time, original_cursor, original_pose);
            const JointTransform in_place = pose_joint(pose, 0);
            const JointTransform animated = pose_joint(original_pose, 0);
            const Transform motion = sample_root_motion(clip, time);
            const Transform rebuilt = motion * Transform{.position = in_place.translation, .orientation = in_place.rotation};
            EXPECT_NEAR(rebuilt.position.x, animated.translation.x, 1.0e-5F) << to_string(mode) << " at " << time;
            EXPECT_NEAR(rebuilt.position.y, animated.translation.y, 1.0e-5F) << to_string(mode) << " at " << time;
            EXPECT_NEAR(rebuilt.position.z, animated.translation.z, 1.0e-5F) << to_string(mode) << " at " << time;
            EXPECT_TRUE(same_rotation(rebuilt.orientation, animated.rotation, 1.0e-5F)) << to_string(mode) << " at " << time;
            if (mode != RootMotionMode::FULL)
            {
                // In place horizontally (turned about the vertical axis when the yaw is taken out), the bob kept.
                EXPECT_NEAR(std::hypot(in_place.translation.x, in_place.translation.z), 0.3F, 1.0e-5F);
                EXPECT_NEAR(in_place.translation.y, animated.translation.y, 1.0e-5F) << "the bob stays";
                EXPECT_EQ(motion.position.y, 0.0F);
            }
            if (mode == RootMotionMode::TRANSLATION)
            {
                EXPECT_NEAR(in_place.translation.z, 0.0F, 1.0e-5F);
                EXPECT_EQ(in_place.rotation, animated.rotation) << "the rotation is not taken";
            }
        }
    }
}

TEST(ClipTest, RootMotionDeltasComposeAcrossWraps)
{
    const Skeleton skeleton = tests::humanoid();
    const AnimationClip clip = walk(skeleton, RootMotionMode::TRANSLATION_AND_YAW);
    const Transform cycle = sample_root_motion(clip, 2.0F);
    EXPECT_NEAR(cycle.position.z, 2.0F, 1.0e-5F);

    // Within a cycle; then across one wrap; then three whole cycles: the cycle three times.
    const Transform inside = root_motion_delta(clip, 0.5F, 1.5F, 0);
    const Transform expected_inside = inverse(sample_root_motion(clip, 0.5F)) * sample_root_motion(clip, 1.5F);
    EXPECT_NEAR(inside.position.z, expected_inside.position.z, 1.0e-6F);
    const Transform across = root_motion_delta(clip, 1.5F, 0.5F, 1);
    const Transform expected_across = inverse(sample_root_motion(clip, 1.5F)) * cycle * sample_root_motion(clip, 0.5F);
    EXPECT_NEAR(across.position.x, expected_across.position.x, 1.0e-5F);
    EXPECT_NEAR(across.position.z, expected_across.position.z, 1.0e-5F);
    const Transform three = root_motion_delta(clip, 0.0F, 0.0F, 3);
    const Transform expected_three = cycle * cycle * cycle;
    EXPECT_NEAR(three.position.x, expected_three.position.x, 1.0e-4F);
    EXPECT_NEAR(three.position.z, expected_three.position.z, 1.0e-4F);
    EXPECT_TRUE(same_rotation(three.orientation, expected_three.orientation, 1.0e-5F));

    // Backward across a wrap undoes forward across it.
    const Transform back = root_motion_delta(clip, 0.5F, 1.5F, -1);
    const Transform round_trip = across * back;
    EXPECT_NEAR(round_trip.position.x, 0.0F, 1.0e-5F);
    EXPECT_NEAR(round_trip.position.z, 0.0F, 1.0e-5F);
    EXPECT_EQ(root_motion_delta(walk(skeleton, RootMotionMode::NONE), 0.0F, 1.0F, 0), Transform{}) << "no root motion: none moves";
}

TEST(ClipTest, AdditiveClipsRebuildTheirSourceOnTheirReference)
{
    std::mt19937 generator{14};
    const Skeleton skeleton = tests::humanoid();
    const RandomClip random = random_clip(generator);
    const AnimationClip clip{skeleton, {.name = "random", .duration = 2.0F, .tracks = random.tracks, .encoding = KeyEncoding::EXACT}};
    const std::vector<SoaJointTransform> reference = tests::random_pose(skeleton, generator);
    const AnimationClip additive = make_additive_clip(clip, skeleton, reference);
    EXPECT_TRUE(additive.view().is_additive());
    EXPECT_THROW((void)make_additive_clip(additive, skeleton, reference), AnimationError);
    std::vector<std::uint32_t> cursor(clip.view().track_count());
    std::vector<std::uint32_t> additive_cursor(additive.view().track_count());
    std::vector<SoaJointTransform> pose(reference.size());
    std::vector<SoaJointTransform> delta(reference.size());
    for (const float time : {0.0F, 0.3F, 1.1F, 2.0F})
    {
        sample_clip(clip, skeleton, time, cursor, pose);
        sample_clip(additive, skeleton, time, additive_cursor, delta);
        EXPECT_EQ(pose_joint(delta, 20), JointTransform{}) << "untracked joints of an additive clip: no change";
        for (const ClipTrackDescription& track : random.tracks)
        {
            const auto joint = static_cast<JointIndex>(track.target_index);
            const JointTransform rebuilt = apply_additive(pose_joint(reference, joint), pose_joint(delta, joint), 1.0F);
            const JointTransform expected = pose_joint(pose, joint);
            // Only the component the track animates: the others are "no change" in the additive clip (the reference's).
            if (track.target == TrackTarget::TRANSLATION)
            {
                EXPECT_NEAR(length(rebuilt.translation - expected.translation), 0.0F, 1.0e-5F) << time;
            }
            else if (track.target == TrackTarget::SCALE)
            {
                EXPECT_NEAR(length(rebuilt.scale - expected.scale), 0.0F, 1.0e-5F) << time;
            }
            else
            {
                EXPECT_TRUE(same_rotation(rebuilt.rotation, expected.rotation, 1.0e-5F)) << time;
            }
        }
    }
}

TEST(ClipTest, ACopyOfAViewHasTheSameData)
{
    std::mt19937 generator{15};
    const Skeleton skeleton = tests::humanoid();
    const RandomClip random = random_clip(generator);
    const std::array events{ClipEventDescription{.time = 1.0F, .name = "footstep", .payload = 3}};
    const std::array<std::string_view, 1> curves{"weight"};
    const AnimationClip clip{skeleton, {.name = "random", .duration = 2.0F, .tracks = random.tracks, .curve_names = curves, .events = events}};
    const AnimationClip copy{clip.view()};
    EXPECT_EQ(copy.view().name(), "random");
    EXPECT_TRUE(std::ranges::equal(copy.view().parts().tracks, clip.view().parts().tracks));
    EXPECT_TRUE(std::ranges::equal(copy.view().parts().words, clip.view().parts().words));
    EXPECT_EQ(copy.view().event_name(0), "footstep");
    EXPECT_EQ(copy.view().curve_name(0), "weight");
    EXPECT_EQ(copy.view().skeleton_hash(), skeleton.view().hash());
}

} // namespace
