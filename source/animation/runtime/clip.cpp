// Clips: built from descriptions (every problem reported at once, root motion extracted, keys quantized), copied from
// views, made additive; sampled with per-track cursors (forward playback finds its keys in constant time), times
// advanced with wraps, root motion composed across wraps.
module gfx.animation.runtime;

import std;
import gfx.core.math;
import gfx.animation.enums;
import gfx.animation.errors;
import gfx.animation.handles;

namespace gfx::animation
{

namespace
{

// ------------------------------------------------------------------------------------------------ descriptions

/// Floats per key of @p target (one value, without tangents).
constexpr auto
component_count(TrackTarget target) noexcept -> std::uint32_t
{
    switch (target)
    {
        case TrackTarget::TRANSLATION:
        case TrackTarget::SCALE:
        case TrackTarget::ROOT_TRANSLATION:
            return 3;
        case TrackTarget::ROTATION:
        case TrackTarget::ROOT_ROTATION:
            return 4;
        case TrackTarget::MORPH_WEIGHT:
        case TrackTarget::CURVE:
            return 1;
    }
    return 0;
}

/// Floats a key takes: its value, or in-tangent, value and out-tangent for cubic splines.
constexpr auto
floats_per_key(TrackTarget target,
               Interpolation interpolation) noexcept -> std::uint32_t
{
    return component_count(target) * (interpolation == Interpolation::CUBIC_SPLINE ? 3U : 1U);
}

/// Whether @p target animates a joint.
constexpr auto
is_joint_target(TrackTarget target) noexcept -> bool
{
    return target == TrackTarget::TRANSLATION || target == TrackTarget::ROTATION || target == TrackTarget::SCALE;
}

/// A track decoded to floats: times and values (tangents included for cubic splines).
struct DecodedTrack
{
    TrackTarget target = TrackTarget::TRANSLATION;
    std::uint32_t target_index = 0;
    Interpolation interpolation = Interpolation::LINEAR;
    std::vector<float> times{};
    std::vector<float> values{};
};

/// The problems of @p description, one text each.
auto
problems_of(const SkeletonView& skeleton,
            const ClipDescription& description) -> std::vector<std::string>
{
    std::vector<std::string> problems;
    if (description.name.empty())
    {
        problems.emplace_back("the clip has no name");
    }
    if (!is_finite(description.duration) || description.duration <= 0.0F)
    {
        problems.push_back(std::format("the duration {} is not a positive number of seconds", description.duration));
    }
    std::set<std::pair<TrackTarget, std::uint32_t>> seen;
    for (std::size_t index = 0; index < description.tracks.size(); ++index)
    {
        const ClipTrackDescription& track = description.tracks[index];
        const std::string label = std::format("track {} ({} {})", index, to_string(track.target), track.target_index);

        // What it animates.
        if (track.target == TrackTarget::ROOT_TRANSLATION || track.target == TrackTarget::ROOT_ROTATION)
        {
            problems.push_back(std::format("{}: root-motion tracks are extracted (ClipDescription::root_motion), not given", label));
            continue;
        }
        const std::uint32_t limit = is_joint_target(track.target) ? skeleton.joint_count()
                                    : track.target == TrackTarget::MORPH_WEIGHT ? description.morph_target_count
                                                                                 : static_cast<std::uint32_t>(description.curve_names.size());
        if (track.target_index >= limit)
        {
            problems.push_back(std::format("{}: the index is not below {}", label, limit));
        }
        if (!seen.insert({track.target, track.target_index}).second)
        {
            problems.push_back(std::format("{}: another track animates the same target", label));
        }

        // Its keys.
        if (track.times.empty())
        {
            problems.push_back(std::format("{}: it has no key", label));
            continue;
        }
        for (std::size_t key = 0; key < track.times.size(); ++key)
        {
            const float time = track.times[key];
            if (!is_finite(time) || time < 0.0F || time > description.duration || (key > 0 && time <= track.times[key - 1]))
            {
                problems.push_back(std::format("{}: key {}'s time {} is not after the previous one within [0, {}]", label, key, time, description.duration));
                break;
            }
        }
        const std::size_t expected = track.times.size() * floats_per_key(track.target, track.interpolation);
        if (track.values.size() != expected)
        {
            problems.push_back(std::format("{}: {} values for {} keys ({} expected)", label, track.values.size(), track.times.size(), expected));
            continue;
        }
        if (!std::ranges::all_of(track.values, [](float value) { return is_finite(value); }))
        {
            problems.push_back(std::format("{}: a value is not finite", label));
            continue;
        }
        if (track.target == TrackTarget::ROTATION)
        {
            const std::uint32_t stride = floats_per_key(track.target, track.interpolation);
            const std::uint32_t offset = track.interpolation == Interpolation::CUBIC_SPLINE ? 4 : 0;
            for (std::size_t key = 0; key < track.times.size(); ++key)
            {
                const float* value = track.values.data() + key * stride + offset;
                const float squared = value[0] * value[0] + value[1] * value[1] + value[2] * value[2] + value[3] * value[3];
                if (squared < 0.5F || squared > 2.0F)
                {
                    problems.push_back(std::format("{}: key {}'s rotation is far from unit length (length² {})", label, key, squared));
                    break;
                }
            }
        }
    }

    // Names, events, root motion.
    for (std::size_t index = 0; index < description.curve_names.size(); ++index)
    {
        if (description.curve_names[index].empty())
        {
            problems.push_back(std::format("curve {} has no name", index));
        }
        for (std::size_t other = 0; other < index; ++other)
        {
            if (description.curve_names[other] == description.curve_names[index])
            {
                problems.push_back(std::format("curve {} ('{}'): the name is used by curve {} too", index, description.curve_names[index], other));
            }
        }
    }
    for (std::size_t index = 0; index < description.events.size(); ++index)
    {
        const ClipEventDescription& event = description.events[index];
        if (event.name.empty() || !is_finite(event.time) || event.time < 0.0F || event.time > description.duration)
        {
            problems.push_back(std::format("event {} ('{}'): it needs a name and a time within [0, {}]", index, event.name, description.duration));
        }
    }
    if (description.root_motion != RootMotionMode::NONE)
    {
        if (description.root_joint >= skeleton.joint_count())
        {
            problems.push_back(std::format("the root-motion joint {} is not a joint of the skeleton", description.root_joint));
        }
        for (const ClipTrackDescription& track : description.tracks)
        {
            if (track.target_index == description.root_joint && (track.target == TrackTarget::TRANSLATION || track.target == TrackTarget::ROTATION)
                && track.interpolation == Interpolation::CUBIC_SPLINE)
            {
                problems.push_back(std::format("root motion from joint {}: its {} keys are cubic (resample them to LINEAR first)", description.root_joint,
                                               to_string(track.target)));
            }
        }
    }
    return problems;
}

/// The value of a LINEAR or STEP track of floats at @p time (components @p count), for root-motion extraction.
auto
evaluate_floats(const DecodedTrack& track,
                float time,
                std::uint32_t count) -> std::vector<float>
{
    const auto next = std::ranges::upper_bound(track.times, time);
    const auto key = static_cast<std::size_t>(std::max<std::ptrdiff_t>(0, next - track.times.begin() - 1));
    std::vector<float> value(track.values.begin() + static_cast<std::ptrdiff_t>(key * count),
                             track.values.begin() + static_cast<std::ptrdiff_t>((key + 1) * count));
    if (track.interpolation == Interpolation::STEP || key + 1 >= track.times.size() || time <= track.times[key])
    {
        return value;
    }
    const float fraction = (time - track.times[key]) / (track.times[key + 1] - track.times[key]);
    std::vector<float> following(track.values.begin() + static_cast<std::ptrdiff_t>((key + 1) * count),
                                 track.values.begin() + static_cast<std::ptrdiff_t>((key + 2) * count));
    if (count == 4 && value[0] * following[0] + value[1] * following[1] + value[2] * following[2] + value[3] * following[3] < 0.0F)
    {
        for (float& component : following)
        {
            component = -component;
        }
    }
    for (std::uint32_t component = 0; component < count; ++component)
    {
        value[component] += (following[component] - value[component]) * fraction;
    }
    if (count == 4)
    {
        const Quaternion rotation = normalized(Quaternion{.x = value[0], .y = value[1], .z = value[2], .w = value[3]});
        value = {rotation.x, rotation.y, rotation.z, rotation.w};
    }
    return value;
}

/// The rotation about the vertical axis in @p rotation (its twist about +Y), or the identity when there is none.
auto
yaw_of(const Quaternion& rotation) -> Quaternion
{
    const Quaternion twist{.y = rotation.y, .w = rotation.w};
    return dot(twist, twist) > 1.0e-12F ? normalized(twist) : Quaternion{};
}

/// Extracts root motion from the root joint's tracks (decoded) in @p tracks: the root joint's translation and rotation
/// tracks become in place (J' = M⁻¹ ∘ J, exact at every key) and the root-motion tracks M are appended.
void
extract_root_motion(const SkeletonView& skeleton,
                    const ClipDescription& description,
                    std::vector<DecodedTrack>& tracks)
{
    const JointIndex joint = description.root_joint;
    const RootMotionMode mode = description.root_motion;
    const JointTransform rest = skeleton.rest_transform(joint);
    const auto find = [&](TrackTarget target) {
        return std::ranges::find_if(tracks, [&](const DecodedTrack& track) { return track.target == target && track.target_index == joint; });
    };

    // The root joint's translation and rotation (tracks, or the rest pose as one key), at the union of their key times.
    const auto translation_track = find(TrackTarget::TRANSLATION);
    const auto rotation_track = find(TrackTarget::ROTATION);
    const DecodedTrack translation = translation_track != tracks.end()
                                         ? *translation_track
                                         : DecodedTrack{.target = TrackTarget::TRANSLATION, .target_index = joint, .times = {0.0F},
                                                        .values = {rest.translation.x, rest.translation.y, rest.translation.z}};
    const DecodedTrack rotation = rotation_track != tracks.end()
                                      ? *rotation_track
                                      : DecodedTrack{.target = TrackTarget::ROTATION, .target_index = joint, .times = {0.0F},
                                                     .values = {rest.rotation.x, rest.rotation.y, rest.rotation.z, rest.rotation.w}};
    std::vector<float> times;
    std::ranges::merge(translation.times, rotation.times, std::back_inserter(times));
    const auto [last, end] = std::ranges::unique(times);
    times.erase(last, end);
    const bool step = translation.interpolation == Interpolation::STEP && rotation.interpolation == Interpolation::STEP;
    const Interpolation interpolation = step ? Interpolation::STEP : Interpolation::LINEAR;

    // M(t) = (d, r) relative to the first key; J' = M⁻¹ ∘ J.
    const std::vector<float> first_translation = evaluate_floats(translation, times.front(), 3);
    const std::vector<float> first_rotation = evaluate_floats(rotation, times.front(), 4);
    const Vector3 start{.x = first_translation[0], .y = first_translation[1], .z = first_translation[2]};
    const Quaternion start_rotation{.x = first_rotation[0], .y = first_rotation[1], .z = first_rotation[2], .w = first_rotation[3]};
    DecodedTrack in_place_translation{.target = TrackTarget::TRANSLATION, .target_index = joint, .interpolation = interpolation, .times = times};
    DecodedTrack in_place_rotation{.target = TrackTarget::ROTATION, .target_index = joint, .interpolation = interpolation, .times = times};
    DecodedTrack root_translation{.target = TrackTarget::ROOT_TRANSLATION, .interpolation = interpolation, .times = times};
    DecodedTrack root_rotation{.target = TrackTarget::ROOT_ROTATION, .interpolation = interpolation, .times = times};
    for (const float time : times)
    {
        const std::vector<float> position_values = evaluate_floats(translation, time, 3);
        const std::vector<float> rotation_values = evaluate_floats(rotation, time, 4);
        const Vector3 position{.x = position_values[0], .y = position_values[1], .z = position_values[2]};
        const Quaternion orientation{.x = rotation_values[0], .y = rotation_values[1], .z = rotation_values[2], .w = rotation_values[3]};
        Vector3 moved = position - start;
        Quaternion turned{};
        if (mode != RootMotionMode::FULL)
        {
            moved.y = 0.0F;
        }
        if (mode == RootMotionMode::TRANSLATION_AND_YAW)
        {
            turned = normalized(yaw_of(orientation) * conjugate(yaw_of(start_rotation)));
        }
        else if (mode == RootMotionMode::FULL)
        {
            turned = normalized(orientation * conjugate(start_rotation));
        }
        const Quaternion back = conjugate(turned);
        const Vector3 kept = rotate(back, position - moved);
        const Quaternion kept_rotation = normalized(back * orientation);
        in_place_translation.values.insert(in_place_translation.values.end(), {kept.x, kept.y, kept.z});
        in_place_rotation.values.insert(in_place_rotation.values.end(), {kept_rotation.x, kept_rotation.y, kept_rotation.z, kept_rotation.w});
        root_translation.values.insert(root_translation.values.end(), {moved.x, moved.y, moved.z});
        root_rotation.values.insert(root_rotation.values.end(), {turned.x, turned.y, turned.z, turned.w});
    }

    // The root joint's tracks replaced (its rotation only when the motion turns), the root-motion tracks appended.
    std::erase_if(tracks, [&](const DecodedTrack& track) {
        return track.target_index == joint && (track.target == TrackTarget::TRANSLATION || (track.target == TrackTarget::ROTATION && mode != RootMotionMode::TRANSLATION));
    });
    tracks.push_back(std::move(in_place_translation));
    if (mode != RootMotionMode::TRANSLATION)
    {
        tracks.push_back(std::move(in_place_rotation));
        tracks.push_back(std::move(root_translation));
        tracks.push_back(std::move(root_rotation));
    }
    else
    {
        tracks.push_back(std::move(root_translation));
    }
}

/// Order of stored tracks: joint tracks by joint then target, then morph weights, curves, root motion.
auto
track_order(const DecodedTrack& track) -> std::tuple<int, std::uint32_t, int>
{
    const int group = is_joint_target(track.target) ? 0 : track.target == TrackTarget::MORPH_WEIGHT ? 1 : track.target == TrackTarget::CURVE ? 2 : 3;
    return {group, track.target_index, static_cast<int>(track.target)};
}

// ------------------------------------------------------------------------------------------------ sampling

/// The key @p time falls in: k with times[k] <= time < times[k + 1] (0 before the first key, the last after it),
/// starting from @p cursor (updated): constant time for forward playback.
auto
find_key(std::span<const float> times,
         std::uint32_t& cursor,
         float time) noexcept -> std::uint32_t
{
    const auto count = static_cast<std::uint32_t>(times.size());
    std::uint32_t key = std::min(cursor, count - 1);
    if (count == 1)
    {
        cursor = 0;
        return 0;
    }
    if (time >= times[key])
    {
        if (key + 1 < count && time >= times[key + 1])
        {
            if (key + 2 >= count || time < times[key + 2])
            {
                ++key;
            }
            else
            {
                key = static_cast<std::uint32_t>(std::upper_bound(times.begin() + key + 2, times.end(), time) - times.begin()) - 1;
            }
        }
    }
    else if (key > 0 && time >= times[key - 1])
    {
        --key;
    }
    else
    {
        const auto next = std::upper_bound(times.begin(), times.begin() + key, time);
        key = next == times.begin() ? 0 : static_cast<std::uint32_t>(next - times.begin()) - 1;
    }
    cursor = key;
    return key;
}

/// Where between two keys @p time is: the first key and the fraction toward the next (0 at or past either end).
struct KeyPosition
{
    std::uint32_t key = 0;
    float fraction = 0.0F;
    float span = 0.0F; ///< Seconds between the two keys (cubic splines scale tangents by it).
};

auto
locate(const ClipView::Parts& parts,
       const ClipTrack& track,
       std::uint32_t& cursor,
       float time) noexcept -> KeyPosition
{
    const std::span<const float> times = parts.times.subspan(track.first_time, track.key_count);
    const std::uint32_t key = find_key(times, cursor, time);
    if (key + 1 >= track.key_count || time <= times[key])
    {
        return {.key = key};
    }
    const float span = times[key + 1] - times[key];
    return {.key = key, .fraction = std::min(1.0F, (time - times[key]) / span), .span = span};
}

/// Component @p component of part @p part (0 in-tangent, 1 value, 2 out-tangent) of key @p key of an EXACT track.
auto
exact_value(const ClipView::Parts& parts,
            const ClipTrack& track,
            std::uint32_t key,
            std::uint32_t part) noexcept -> const float*
{
    const std::uint32_t count = component_count(track.target);
    if (track.interpolation == Interpolation::CUBIC_SPLINE)
    {
        return parts.values.data() + track.first_value + key * count * 3 + part * count;
    }
    return parts.values.data() + track.first_value + key * count;
}

/// The vector of key @p key (part @p part) of a translation, scale or root translation track.
auto
vector_key(const ClipView::Parts& parts,
           const ClipTrack& track,
           std::uint32_t key,
           std::uint32_t part = 1) noexcept -> Vector3
{
    if (track.encoding == KeyEncoding::QUANTIZED)
    {
        const std::uint16_t* words = parts.words.data() + track.first_value + key * 3;
        const TrackRange& range = parts.ranges[track.range];
        return {.x = range.minimum.x + range.extent.x * dequantize_unit(words[0]),
                .y = range.minimum.y + range.extent.y * dequantize_unit(words[1]),
                .z = range.minimum.z + range.extent.z * dequantize_unit(words[2])};
    }
    const float* value = exact_value(parts, track, key, part);
    return {.x = value[0], .y = value[1], .z = value[2]};
}

/// The quaternion of key @p key (part @p part) of a rotation track (tangents are not unit length).
auto
rotation_key(const ClipView::Parts& parts,
             const ClipTrack& track,
             std::uint32_t key,
             std::uint32_t part = 1) noexcept -> Quaternion
{
    if (track.encoding == KeyEncoding::QUANTIZED)
    {
        return dequantize_rotation(std::span<const std::uint16_t, 4>{parts.words.data() + track.first_value + key * 4, 4});
    }
    const float* value = exact_value(parts, track, key, part);
    return {.x = value[0], .y = value[1], .z = value[2], .w = value[3]};
}

/// The Hermite basis at @p fraction: h00, h10, h01, h11.
auto
hermite(float fraction) noexcept -> std::array<float, 4>
{
    const float square = fraction * fraction;
    const float cube = square * fraction;
    return {2.0F * cube - 3.0F * square + 1.0F, cube - 2.0F * square + fraction, -2.0F * cube + 3.0F * square, cube - square};
}

auto
evaluate_vector(const ClipView::Parts& parts,
                const ClipTrack& track,
                std::uint32_t& cursor,
                float time) noexcept -> Vector3
{
    const KeyPosition position = locate(parts, track, cursor, time);
    const Vector3 first = vector_key(parts, track, position.key);
    if (position.fraction <= 0.0F || track.interpolation == Interpolation::STEP)
    {
        return first;
    }
    const Vector3 second = vector_key(parts, track, position.key + 1);
    if (track.interpolation == Interpolation::LINEAR)
    {
        return first + (second - first) * position.fraction;
    }
    const std::array<float, 4> basis = hermite(position.fraction);
    const Vector3 out_tangent = vector_key(parts, track, position.key, 2);
    const Vector3 in_tangent = vector_key(parts, track, position.key + 1, 0);
    return first * basis[0] + out_tangent * (basis[1] * position.span) + second * basis[2] + in_tangent * (basis[3] * position.span);
}

auto
evaluate_rotation(const ClipView::Parts& parts,
                  const ClipTrack& track,
                  std::uint32_t& cursor,
                  float time) noexcept -> Quaternion
{
    const KeyPosition position = locate(parts, track, cursor, time);
    const Quaternion first = rotation_key(parts, track, position.key);
    if (position.fraction <= 0.0F || track.interpolation == Interpolation::STEP)
    {
        return track.encoding == KeyEncoding::EXACT ? normalized(first) : first;
    }
    Quaternion second = rotation_key(parts, track, position.key + 1);
    const auto blend = [](const Quaternion& a, const Quaternion& b, float fraction) {
        return Quaternion{.x = a.x + (b.x - a.x) * fraction, .y = a.y + (b.y - a.y) * fraction, .z = a.z + (b.z - a.z) * fraction,
                          .w = a.w + (b.w - a.w) * fraction};
    };
    if (track.interpolation == Interpolation::LINEAR)
    {
        if (dot(first, second) < 0.0F)
        {
            // The shorter way: -q is the same rotation.
            second = {.x = -second.x, .y = -second.y, .z = -second.z, .w = -second.w};
        }
        return normalized(blend(first, second, position.fraction));
    }
    const std::array<float, 4> basis = hermite(position.fraction);
    const Quaternion out_tangent = rotation_key(parts, track, position.key, 2);
    const Quaternion in_tangent = rotation_key(parts, track, position.key + 1, 0);
    const float out_factor = basis[1] * position.span;
    const float in_factor = basis[3] * position.span;
    return normalized(Quaternion{.x = first.x * basis[0] + out_tangent.x * out_factor + second.x * basis[2] + in_tangent.x * in_factor,
                                 .y = first.y * basis[0] + out_tangent.y * out_factor + second.y * basis[2] + in_tangent.y * in_factor,
                                 .z = first.z * basis[0] + out_tangent.z * out_factor + second.z * basis[2] + in_tangent.z * in_factor,
                                 .w = first.w * basis[0] + out_tangent.w * out_factor + second.w * basis[2] + in_tangent.w * in_factor});
}

auto
evaluate_scalar(const ClipView::Parts& parts,
                const ClipTrack& track,
                std::uint32_t& cursor,
                float time) noexcept -> float
{
    const KeyPosition position = locate(parts, track, cursor, time);
    const float first = *exact_value(parts, track, position.key, 1);
    if (position.fraction <= 0.0F || track.interpolation == Interpolation::STEP)
    {
        return first;
    }
    const float second = *exact_value(parts, track, position.key + 1, 1);
    if (track.interpolation == Interpolation::LINEAR)
    {
        return first + (second - first) * position.fraction;
    }
    const std::array<float, 4> basis = hermite(position.fraction);
    return first * basis[0] + *exact_value(parts, track, position.key, 2) * (basis[1] * position.span) + second * basis[2]
           + *exact_value(parts, track, position.key + 1, 0) * (basis[3] * position.span);
}

/// Decodes every track of @p view into floats (quantized ones dequantized).
auto
decode_tracks(const ClipView& view) -> std::vector<DecodedTrack>
{
    const ClipView::Parts& parts = view.parts();
    std::vector<DecodedTrack> decoded;
    for (const ClipTrack& track : parts.tracks)
    {
        DecodedTrack result{.target = track.target, .target_index = track.target_index, .interpolation = track.interpolation};
        result.times.assign(parts.times.begin() + track.first_time, parts.times.begin() + track.first_time + track.key_count);
        const std::uint32_t parts_per_key = track.interpolation == Interpolation::CUBIC_SPLINE ? 3 : 1;
        for (std::uint32_t key = 0; key < track.key_count; ++key)
        {
            for (std::uint32_t part = (parts_per_key == 3 ? 0U : 1U); part < (parts_per_key == 3 ? 3U : 2U); ++part)
            {
                if (component_count(track.target) == 4)
                {
                    const Quaternion value = rotation_key(parts, track, key, part);
                    result.values.insert(result.values.end(), {value.x, value.y, value.z, value.w});
                }
                else if (component_count(track.target) == 3)
                {
                    const Vector3 value = vector_key(parts, track, key, part);
                    result.values.insert(result.values.end(), {value.x, value.y, value.z});
                }
                else
                {
                    result.values.push_back(*exact_value(parts, track, key, part));
                }
            }
        }
        decoded.push_back(std::move(result));
    }
    return decoded;
}

} // namespace

// ================================================================================================= AnimationClip

AnimationClip::AnimationClip(const SkeletonView& skeleton,
                             const ClipDescription& description)
{
    // Every problem at once.
    std::vector<std::string> problems = problems_of(skeleton, description);
    if (!problems.empty())
    {
        throw AnimationError({.subsystem = AnimationSubsystem::SAMPLING,
                              .operation = "AnimationClip::AnimationClip",
                              .problems = std::move(problems),
                              .suggestion = "give each track strictly increasing times within the clip and the values its keys need"});
    }

    // Decoded tracks (rotations normalized), root motion extracted, stored in a fixed order.
    std::vector<DecodedTrack> tracks;
    for (const ClipTrackDescription& track : description.tracks)
    {
        DecodedTrack decoded{.target = track.target, .target_index = track.target_index, .interpolation = track.interpolation,
                             .times = {track.times.begin(), track.times.end()}, .values = {track.values.begin(), track.values.end()}};
        if (track.target == TrackTarget::ROTATION)
        {
            const std::uint32_t stride = floats_per_key(track.target, track.interpolation);
            const std::uint32_t offset = track.interpolation == Interpolation::CUBIC_SPLINE ? 4 : 0;
            for (std::size_t key = 0; key < track.times.size(); ++key)
            {
                float* value = decoded.values.data() + key * stride + offset;
                const Quaternion unit = normalized(Quaternion{.x = value[0], .y = value[1], .z = value[2], .w = value[3]});
                value[0] = unit.x;
                value[1] = unit.y;
                value[2] = unit.z;
                value[3] = unit.w;
            }
        }
        tracks.push_back(std::move(decoded));
    }
    if (description.root_motion != RootMotionMode::NONE)
    {
        extract_root_motion(skeleton, description, tracks);
    }
    std::ranges::stable_sort(tracks, std::less{}, track_order);

    // Each track's keys, quantized where asked and possible.
    m_name = add_name(description.name);
    for (const DecodedTrack& decoded : tracks)
    {
        ClipTrack track{.target_index = decoded.target_index,
                        .target = decoded.target,
                        .interpolation = decoded.interpolation,
                        .key_count = static_cast<std::uint32_t>(decoded.times.size()),
                        .first_time = static_cast<std::uint32_t>(m_times.size())};
        m_times.insert(m_times.end(), decoded.times.begin(), decoded.times.end());
        const bool quantize = description.encoding == KeyEncoding::QUANTIZED && is_joint_target(decoded.target)
                              && decoded.interpolation != Interpolation::CUBIC_SPLINE && decoded.times.size() >= 2;
        if (!quantize)
        {
            track.first_value = static_cast<std::uint32_t>(m_values.size());
            m_values.insert(m_values.end(), decoded.values.begin(), decoded.values.end());
        }
        else if (decoded.target == TrackTarget::ROTATION)
        {
            track.encoding = KeyEncoding::QUANTIZED;
            track.first_value = static_cast<std::uint32_t>(m_words.size());
            for (std::size_t key = 0; key < decoded.times.size(); ++key)
            {
                const float* value = decoded.values.data() + key * 4;
                const std::array<std::uint16_t, 4> words = quantize_rotation({.x = value[0], .y = value[1], .z = value[2], .w = value[3]});
                m_words.insert(m_words.end(), words.begin(), words.end());
            }
        }
        else
        {
            // The range of each component, then each component's fraction of it.
            track.encoding = KeyEncoding::QUANTIZED;
            track.first_value = static_cast<std::uint32_t>(m_words.size());
            track.range = static_cast<std::uint32_t>(m_ranges.size());
            std::array<float, 3> minimum{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
            std::array<float, 3> maximum{-std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max()};
            for (std::size_t key = 0; key < decoded.times.size(); ++key)
            {
                for (std::size_t component = 0; component < 3; ++component)
                {
                    minimum[component] = std::min(minimum[component], decoded.values[key * 3 + component]);
                    maximum[component] = std::max(maximum[component], decoded.values[key * 3 + component]);
                }
            }
            const TrackRange range{.minimum = {.x = minimum[0], .y = minimum[1], .z = minimum[2]},
                                   .extent = {.x = maximum[0] - minimum[0], .y = maximum[1] - minimum[1], .z = maximum[2] - minimum[2]}};
            m_ranges.push_back(range);
            const std::array<float, 3> extent{range.extent.x, range.extent.y, range.extent.z};
            for (std::size_t key = 0; key < decoded.times.size(); ++key)
            {
                for (std::size_t component = 0; component < 3; ++component)
                {
                    const float value = decoded.values[key * 3 + component] - minimum[component];
                    m_words.push_back(extent[component] > 0.0F ? quantize_unit(value / extent[component]) : std::uint16_t{0});
                }
            }
        }
        m_tracks.push_back(track);
    }

    // Curves, events (sorted by time), scalars.
    for (const std::string_view name : description.curve_names)
    {
        m_curves.push_back({.hash = CurveName::from_name(name).value(), .name = add_name(name)});
    }
    for (const ClipEventDescription& event : description.events)
    {
        m_events.push_back({.time = event.time, .hash = EventName::from_name(event.name).value(), .name = add_name(event.name), .payload = event.payload});
    }
    std::ranges::stable_sort(m_events, std::less{}, &ClipEventRecord::time);
    m_scalars = {.duration = description.duration,
                 .loop = description.loop,
                 .root_motion = description.root_motion,
                 .skeleton_hash = skeleton.hash(),
                 .joint_count = skeleton.joint_count(),
                 .morph_target_count = description.morph_target_count};
    for (std::size_t index = 0; index < m_tracks.size(); ++index)
    {
        if (m_tracks[index].target == TrackTarget::ROOT_TRANSLATION)
        {
            m_scalars.root_translation_track = static_cast<std::uint32_t>(index);
        }
        if (m_tracks[index].target == TrackTarget::ROOT_ROTATION)
        {
            m_scalars.root_rotation_track = static_cast<std::uint32_t>(index);
        }
    }
}

AnimationClip::AnimationClip(const ClipView& view)
    : m_scalars{view.parts()}
    , m_tracks{view.parts().tracks.begin(), view.parts().tracks.end()}
    , m_times{view.parts().times.begin(), view.parts().times.end()}
    , m_values{view.parts().values.begin(), view.parts().values.end()}
    , m_words{view.parts().words.begin(), view.parts().words.end()}
    , m_ranges{view.parts().ranges.begin(), view.parts().ranges.end()}
    , m_events{view.parts().events.begin(), view.parts().events.end()}
    , m_curves{view.parts().curves.begin(), view.parts().curves.end()}
{
    // Every name copied at its index (events and curves refer to them), the clip's own name after them.
    for (std::size_t index = 0; index < view.parts().names.count(); ++index)
    {
        add_name(view.parts().names.name(index));
    }
    m_name = add_name(view.name());
    m_scalars.tracks = {};
    m_scalars.times = {};
    m_scalars.values = {};
    m_scalars.words = {};
    m_scalars.ranges = {};
    m_scalars.events = {};
    m_scalars.curves = {};
    m_scalars.names = {};
}

auto
AnimationClip::add_name(std::string_view text) -> std::uint32_t
{
    const auto index = static_cast<std::uint32_t>(m_name_entries.size() / 2);
    m_name_entries.push_back(static_cast<std::uint32_t>(m_name_characters.size()));
    m_name_entries.push_back(static_cast<std::uint32_t>(text.size()));
    m_name_characters.insert(m_name_characters.end(), text.begin(), text.end());
    return index;
}

auto
AnimationClip::view() const noexcept -> ClipView
{
    ClipView::Parts parts = m_scalars;
    parts.names = NameTable{m_name_entries, m_name_characters};
    parts.name = parts.names.name(m_name);
    parts.tracks = m_tracks;
    parts.times = m_times;
    parts.values = m_values;
    parts.words = m_words;
    parts.ranges = m_ranges;
    parts.events = m_events;
    parts.curves = m_curves;
    return ClipView{parts};
}

AnimationClip::operator ClipView() const noexcept
{
    return view();
}

auto
make_additive_clip(const ClipView& clip,
                   const SkeletonView& skeleton,
                   std::span<const SoaJointTransform> reference) -> AnimationClip
{
    if (clip.is_additive() || clip.skeleton_hash() != skeleton.hash())
    {
        throw AnimationError({.subsystem = AnimationSubsystem::SAMPLING,
                              .operation = "make_additive_clip",
                              .problems = {std::format("clip '{}' is additive already or not for skeleton '{}'", clip.name(), skeleton.name())},
                              .suggestion = "make an additive clip from a clip of this skeleton, once"});
    }

    // Each joint key as its delta from the reference joint (tangents transformed alike: the maps are linear in the key).
    std::vector<DecodedTrack> tracks = decode_tracks(clip);
    std::erase_if(tracks, [](const DecodedTrack& track) { return track.target == TrackTarget::ROOT_TRANSLATION || track.target == TrackTarget::ROOT_ROTATION; });
    for (DecodedTrack& track : tracks)
    {
        if (!is_joint_target(track.target))
        {
            continue;
        }
        const JointTransform base = soa_joint(reference[track.target_index / SOA_JOINTS], track.target_index % SOA_JOINTS);
        const std::uint32_t count = component_count(track.target);
        const std::uint32_t parts_per_key = track.interpolation == Interpolation::CUBIC_SPLINE ? 3 : 1;
        for (std::size_t item = 0; item < track.times.size() * parts_per_key; ++item)
        {
            float* value = track.values.data() + item * count;
            const bool is_value = parts_per_key == 1 || item % 3 == 1;
            if (track.target == TrackTarget::TRANSLATION)
            {
                if (is_value)
                {
                    value[0] -= base.translation.x;
                    value[1] -= base.translation.y;
                    value[2] -= base.translation.z;
                }
            }
            else if (track.target == TrackTarget::SCALE)
            {
                value[0] /= base.scale.x;
                value[1] /= base.scale.y;
                value[2] /= base.scale.z;
            }
            else
            {
                const Quaternion delta = Quaternion{.x = value[0], .y = value[1], .z = value[2], .w = value[3]} * conjugate(base.rotation);
                value[0] = delta.x;
                value[1] = delta.y;
                value[2] = delta.z;
                value[3] = delta.w;
            }
        }
    }

    // Rebuilt as a clip of the same skeleton (exact keys), flagged additive.
    std::vector<ClipTrackDescription> descriptions;
    for (const DecodedTrack& track : tracks)
    {
        descriptions.push_back({.target = track.target, .target_index = track.target_index, .interpolation = track.interpolation,
                                .times = track.times, .values = track.values});
    }
    std::vector<std::string_view> curve_names;
    for (std::uint32_t curve = 0; curve < clip.curve_count(); ++curve)
    {
        curve_names.push_back(clip.curve_name(curve));
    }
    std::vector<ClipEventDescription> events;
    for (std::size_t index = 0; index < clip.events().size(); ++index)
    {
        events.push_back({.time = clip.events()[index].time, .name = clip.event_name(index), .payload = clip.events()[index].payload});
    }
    AnimationClip additive{skeleton,
                           ClipDescription{.name = clip.name(),
                                           .duration = clip.duration(),
                                           .loop = clip.loop_mode(),
                                           .tracks = descriptions,
                                           .curve_names = curve_names,
                                           .events = events,
                                           .morph_target_count = clip.morph_target_count(),
                                           .encoding = KeyEncoding::EXACT}};
    additive.m_scalars.flags = ClipFlag::ADDITIVE;
    return additive;
}

// ================================================================================================= Playback

auto
advance_time(const ClipView& clip,
             float time,
             float seconds) noexcept -> ClipTime
{
    const float duration = clip.duration();
    const float moved = time + seconds;
    if (clip.loop_mode() == LoopMode::ONCE || duration <= 0.0F)
    {
        if (moved >= duration)
        {
            return {.time = duration, .finished = seconds > 0.0F || moved > duration};
        }
        if (moved <= 0.0F)
        {
            return {.time = 0.0F, .finished = seconds < 0.0F || moved < 0.0F};
        }
        return {.time = moved};
    }

    // Wrapped into [0, duration), counting the wraps.
    const double cycles = std::floor(static_cast<double>(moved) / duration);
    float wrapped = static_cast<float>(static_cast<double>(moved) - cycles * duration);
    auto wraps = static_cast<std::int32_t>(cycles);
    if (wrapped >= duration)
    {
        wrapped = 0.0F;
        ++wraps;
    }
    if (wrapped < 0.0F)
    {
        wrapped = 0.0F;
    }
    return {.time = wrapped, .wraps = wraps};
}

void
sample_clip(const ClipView& clip,
            const SkeletonView& skeleton,
            float time,
            std::span<std::uint32_t> cursor,
            std::span<SoaJointTransform> pose) noexcept
{
    // The base: the rest pose, or the identity for an additive clip.
    const ClipView::Parts& parts = clip.parts();
    if (clip.is_additive())
    {
        std::ranges::fill(pose.first(skeleton.rest_pose().size()), SoaJointTransform{});
    }
    else
    {
        std::ranges::copy(skeleton.rest_pose(), pose.begin());
    }

    // Each joint track's value into its lane.
    for (std::uint32_t index = 0; index < parts.tracks.size(); ++index)
    {
        const ClipTrack& track = parts.tracks[index];
        if (!is_joint_target(track.target))
        {
            break; // joint tracks come first
        }
        SoaJointTransform& group = pose[track.target_index / SOA_JOINTS];
        const std::uint32_t lane = track.target_index % SOA_JOINTS;
        if (track.target == TrackTarget::ROTATION)
        {
            const Quaternion value = evaluate_rotation(parts, track, cursor[index], time);
            group.rotation_x[lane] = value.x;
            group.rotation_y[lane] = value.y;
            group.rotation_z[lane] = value.z;
            group.rotation_w[lane] = value.w;
        }
        else
        {
            const Vector3 value = evaluate_vector(parts, track, cursor[index], time);
            if (track.target == TrackTarget::TRANSLATION)
            {
                group.translation_x[lane] = value.x;
                group.translation_y[lane] = value.y;
                group.translation_z[lane] = value.z;
            }
            else
            {
                group.scale_x[lane] = value.x;
                group.scale_y[lane] = value.y;
                group.scale_z[lane] = value.z;
            }
        }
    }
}

void
sample_morph_weights(const ClipView& clip,
                     float time,
                     std::span<std::uint32_t> cursor,
                     std::span<float> weights) noexcept
{
    const ClipView::Parts& parts = clip.parts();
    for (std::uint32_t index = 0; index < parts.tracks.size(); ++index)
    {
        const ClipTrack& track = parts.tracks[index];
        if (track.target == TrackTarget::MORPH_WEIGHT && track.target_index < weights.size())
        {
            weights[track.target_index] = evaluate_scalar(parts, track, cursor[index], time);
        }
    }
}

auto
sample_curve(const ClipView& clip,
             std::uint32_t curve,
             float time) noexcept -> float
{
    const ClipView::Parts& parts = clip.parts();
    for (const ClipTrack& track : parts.tracks)
    {
        if (track.target == TrackTarget::CURVE && track.target_index == curve)
        {
            std::uint32_t cursor = 0;
            return evaluate_scalar(parts, track, cursor, time);
        }
    }
    return 0.0F;
}

auto
sample_root_motion(const ClipView& clip,
                   float time) noexcept -> Transform
{
    const ClipView::Parts& parts = clip.parts();
    Transform motion{};
    std::uint32_t cursor = 0;
    if (parts.root_translation_track != NO_TRACK)
    {
        motion.position = evaluate_vector(parts, parts.tracks[parts.root_translation_track], cursor, time);
    }
    cursor = 0;
    if (parts.root_rotation_track != NO_TRACK)
    {
        motion.orientation = evaluate_rotation(parts, parts.tracks[parts.root_rotation_track], cursor, time);
    }
    return motion;
}

auto
root_motion_delta(const ClipView& clip,
                  float from,
                  float to,
                  std::int32_t wraps) noexcept -> Transform
{
    // One segment: M(from)⁻¹ ∘ M(to). Across wraps: to the end (or start), whole cycles, then from the start (or end).
    if (clip.parts().root_translation_track == NO_TRACK)
    {
        return {};
    }
    const Transform start = sample_root_motion(clip, from);
    const Transform finish = sample_root_motion(clip, to);
    if (wraps == 0)
    {
        return inverse(start) * finish;
    }
    const Transform cycle = sample_root_motion(clip, clip.duration());
    if (wraps > 0)
    {
        Transform delta = inverse(start) * cycle;
        for (std::int32_t index = 1; index < wraps; ++index)
        {
            delta = delta * cycle;
        }
        return delta * finish;
    }
    Transform delta = inverse(start);
    const Transform backward = inverse(cycle);
    for (std::int32_t index = 1; index < -wraps; ++index)
    {
        delta = delta * backward;
    }
    return delta * backward * finish;
}

} // namespace gfx::animation
