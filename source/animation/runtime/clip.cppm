/// @file clip.cppm
/// @brief Animation clips: per joint up to three tracks (translation, rotation, scale), morph-weight tracks, named float
///        curves, events and an extracted root-motion pair of tracks, with STEP, LINEAR or CUBIC_SPLINE keys (glTF's
///        Hermite splines with in and out tangents). Keys are stored exactly (floats) or quantized (rotations "smallest
///        three" in four 16-bit words, translations and scales 16 bits per component over the track's range). ClipView reads
///        a clip in place (from an AnimationClip built in code, or from a `.gfxanim` asset); sampling keeps one key index
///        per track in a cursor the caller owns, so forward playback finds its keys in constant time and allocates nothing.
export module gfx.animation.runtime:clip;

import std;
import gfx.core.math;
import gfx.animation.enums;
import gfx.animation.handles;
import :transform;
import :skeleton;

export namespace gfx::animation
{

// ================================================================================================= Stored records

/// @brief A track as clips store it (read in place: 24 bytes).
struct ClipTrack
{
    std::uint32_t target_index = 0;                     ///< The joint, morph target or curve (0 for root motion).
    TrackTarget target = TrackTarget::TRANSLATION;      ///< What it animates.
    Interpolation interpolation = Interpolation::LINEAR; ///< How values between keys are found.
    KeyEncoding encoding = KeyEncoding::EXACT;          ///< Floats, or 16-bit words.
    std::uint8_t reserved = 0;                          ///< 0.
    std::uint32_t key_count = 0;                        ///< At least 1.
    std::uint32_t first_time = 0;                       ///< Index of its first key's time in the clip's times.
    std::uint32_t first_value = 0;                      ///< Index of its first value in the floats (EXACT) or words (QUANTIZED).
    std::uint32_t range = 0;                            ///< QUANTIZED translations and scales: index of their TrackRange.

    /// @brief Equal members.
    [[nodiscard]] constexpr auto operator==(const ClipTrack&) const noexcept -> bool = default;
};

/// @brief The range quantized translations or scales span: value = minimum + word / 65535 × extent.
struct TrackRange
{
    Vector3 minimum{}; ///< Each component's smallest value.
    Vector3 extent{};  ///< Each component's largest minus smallest.

    /// @brief Equal members.
    [[nodiscard]] constexpr auto operator==(const TrackRange&) const noexcept -> bool = default;
};

/// @brief An event as clips store it.
struct ClipEventRecord
{
    float time = 0.0F;         ///< Seconds from the clip's start.
    std::uint32_t hash = 0;    ///< EventName's value.
    std::uint32_t name = 0;    ///< Index of the name's text in the clip's NameTable.
    std::uint32_t payload = 0; ///< The application's value.

    /// @brief Equal members.
    [[nodiscard]] constexpr auto operator==(const ClipEventRecord&) const noexcept -> bool = default;
};

/// @brief A float curve's name as clips store it.
struct CurveRecord
{
    std::uint32_t hash = 0; ///< CurveName's value.
    std::uint32_t name = 0; ///< Index of the name's text in the clip's NameTable.

    /// @brief Equal members.
    [[nodiscard]] constexpr auto operator==(const CurveRecord&) const noexcept -> bool = default;
};

static_assert(sizeof(ClipTrack) == 24 && sizeof(TrackRange) == 24 && sizeof(ClipEventRecord) == 16 && sizeof(CurveRecord) == 8,
              "records read in place have the sizes docs/animation-format.md gives");

// ================================================================================================= Quantization

/// @brief A component in [-1, 1] as a 16-bit word (0 = -1, 65535 = 1).
[[nodiscard]] constexpr auto
quantize_signed(float value) noexcept -> std::uint16_t
{
    const float clamped = std::clamp(value, -1.0F, 1.0F);
    return static_cast<std::uint16_t>((clamped + 1.0F) * 0.5F * 65535.0F + 0.5F);
}

/// @brief The value in [-1, 1] of a word quantize_signed() wrote.
[[nodiscard]] constexpr auto
dequantize_signed(std::uint16_t word) noexcept -> float
{
    return static_cast<float>(word) * (2.0F / 65535.0F) - 1.0F;
}

/// @brief A component of [0, 1] as a 16-bit word.
[[nodiscard]] constexpr auto
quantize_unit(float value) noexcept -> std::uint16_t
{
    return static_cast<std::uint16_t>(std::clamp(value, 0.0F, 1.0F) * 65535.0F + 0.5F);
}

/// @brief The value in [0, 1] of a word quantize_unit() wrote.
[[nodiscard]] constexpr auto
dequantize_unit(std::uint16_t word) noexcept -> float
{
    return static_cast<float>(word) * (1.0F / 65535.0F);
}

/// @brief The scale smallest-three components are stored at: the three smaller components of a unit quaternion lie in
///        [-1/√2, 1/√2], mapped onto the whole word.
inline constexpr float SMALLEST_THREE_SCALE = 1.41421356F;

/// @brief A unit quaternion as four words: the three components other than the largest (scaled by √2 into [-1, 1]), and
///        the largest one's index (its sign made positive: q and -q are the same rotation).
[[nodiscard]] constexpr auto
quantize_rotation(const Quaternion& rotation) noexcept -> std::array<std::uint16_t, 4>
{
    const std::array<float, 4> components{rotation.x, rotation.y, rotation.z, rotation.w};
    std::size_t largest = 0;
    for (std::size_t index = 1; index < 4; ++index)
    {
        if (std::abs(components[index]) > std::abs(components[largest]))
        {
            largest = index;
        }
    }
    const float sign = components[largest] < 0.0F ? -1.0F : 1.0F;
    std::array<std::uint16_t, 4> words{};
    std::size_t written = 0;
    for (std::size_t index = 0; index < 4; ++index)
    {
        if (index != largest)
        {
            words[written++] = quantize_signed(components[index] * sign * SMALLEST_THREE_SCALE);
        }
    }
    words[3] = static_cast<std::uint16_t>(largest);
    return words;
}

/// @brief The unit quaternion of four words quantize_rotation() wrote.
[[nodiscard]] constexpr auto
dequantize_rotation(std::span<const std::uint16_t, 4> words) noexcept -> Quaternion
{
    std::array<float, 4> components{};
    const std::size_t largest = words[3] & 3U;
    float sum = 0.0F;
    std::size_t read = 0;
    for (std::size_t index = 0; index < 4; ++index)
    {
        if (index != largest)
        {
            const float value = dequantize_signed(words[read++]) * (1.0F / SMALLEST_THREE_SCALE);
            components[index] = value;
            sum += value * value;
        }
    }
    components[largest] = square_root(std::max(0.0F, 1.0F - sum));
    return normalized(Quaternion{.x = components[0], .y = components[1], .z = components[2], .w = components[3]});
}

// ================================================================================================= ClipView

/// @brief A clip's data read in place (spans into an AnimationClip or a `.gfxanim` blob, which must outlive the view).
class ClipView
{
public:
    /// @brief The parts of a view, as their owner lays them out.
    struct Parts
    {
        std::string_view name{};                        ///< The clip's name.
        float duration = 0.0F;                          ///< Seconds, at least the last key's time.
        LoopMode loop = LoopMode::LOOP;                 ///< Played once, or looping.
        RootMotionMode root_motion = RootMotionMode::NONE; ///< What was extracted from the root joint.
        ClipFlag flags = ClipFlag::NONE;                ///< ADDITIVE: values are deltas from a reference pose.
        std::uint64_t skeleton_hash = 0;                ///< The skeleton it animates (skeleton_hash()).
        std::uint32_t joint_count = 0;                  ///< That skeleton's joints.
        std::uint32_t morph_target_count = 0;           ///< Weights its MORPH_WEIGHT tracks animate.
        std::span<const ClipTrack> tracks{};            ///< Joint tracks first (by joint), then the others.
        std::span<const float> times{};                 ///< Every track's key times, track after track.
        std::span<const float> values{};                ///< EXACT values.
        std::span<const std::uint16_t> words{};         ///< QUANTIZED values.
        std::span<const TrackRange> ranges{};           ///< Ranges of QUANTIZED translations and scales.
        std::span<const ClipEventRecord> events{};      ///< Sorted by time.
        std::span<const CurveRecord> curves{};          ///< The CURVE tracks' names, by curve index.
        NameTable names{};                              ///< The clip's, the events' and the curves' texts.
        std::uint32_t root_translation_track = NO_TRACK; ///< The ROOT_TRANSLATION track, or NO_TRACK.
        std::uint32_t root_rotation_track = NO_TRACK;   ///< The ROOT_ROTATION track, or NO_TRACK.
    };

    /// @brief An empty view (no clip).
    constexpr ClipView() noexcept = default;

    /// @brief A view of @p parts (consistent: the owner checked them).
    constexpr explicit ClipView(const Parts& parts) noexcept
        : m_parts{parts}
    {
    }

    /// @brief The clip's name.
    [[nodiscard]] constexpr auto name() const noexcept -> std::string_view
    {
        return m_parts.name;
    }

    /// @brief Seconds.
    [[nodiscard]] constexpr auto duration() const noexcept -> float
    {
        return m_parts.duration;
    }

    /// @brief Played once or looping.
    [[nodiscard]] constexpr auto loop_mode() const noexcept -> LoopMode
    {
        return m_parts.loop;
    }

    /// @brief What was extracted from the root joint.
    [[nodiscard]] constexpr auto root_motion() const noexcept -> RootMotionMode
    {
        return m_parts.root_motion;
    }

    /// @brief Whether its values are deltas from a reference pose (blended with LayerBlendMode::ADDITIVE).
    [[nodiscard]] constexpr auto is_additive() const noexcept -> bool
    {
        return has_any(m_parts.flags, ClipFlag::ADDITIVE);
    }

    /// @brief The hash of the skeleton it animates.
    [[nodiscard]] constexpr auto skeleton_hash() const noexcept -> std::uint64_t
    {
        return m_parts.skeleton_hash;
    }

    /// @brief Tracks (sampling cursors hold one key index per track).
    [[nodiscard]] constexpr auto track_count() const noexcept -> std::uint32_t
    {
        return static_cast<std::uint32_t>(m_parts.tracks.size());
    }

    /// @brief Weights its morph tracks animate.
    [[nodiscard]] constexpr auto morph_target_count() const noexcept -> std::uint32_t
    {
        return m_parts.morph_target_count;
    }

    /// @brief Its events, sorted by time.
    [[nodiscard]] constexpr auto events() const noexcept -> std::span<const ClipEventRecord>
    {
        return m_parts.events;
    }

    /// @brief Event @p index's name.
    [[nodiscard]] constexpr auto event_name(std::size_t index) const noexcept -> std::string_view
    {
        return m_parts.names.name(m_parts.events[index].name);
    }

    /// @brief Float curves.
    [[nodiscard]] constexpr auto curve_count() const noexcept -> std::uint32_t
    {
        return static_cast<std::uint32_t>(m_parts.curves.size());
    }

    /// @brief Curve @p index's name.
    [[nodiscard]] constexpr auto curve_name(std::uint32_t index) const noexcept -> std::string_view
    {
        return m_parts.names.name(m_parts.curves[index].name);
    }

    /// @brief The curve named @p name, or nullopt.
    [[nodiscard]] constexpr auto find_curve(CurveName name) const noexcept -> std::optional<std::uint32_t>
    {
        for (std::size_t index = 0; index < m_parts.curves.size(); ++index)
        {
            if (m_parts.curves[index].hash == name.value())
            {
                return static_cast<std::uint32_t>(index);
            }
        }
        return std::nullopt;
    }

    /// @brief The parts, for samplers, writers and copies.
    [[nodiscard]] constexpr auto parts() const noexcept -> const Parts&
    {
        return m_parts;
    }

private:
    Parts m_parts{};
};

// ================================================================================================= Building clips

/// @brief A track as a description gives it: key times and values (3 components per key for translations and scales, 4
///        for rotations x, y, z, w, 1 for morph weights and curves; for CUBIC_SPLINE each key gives in-tangent, value,
///        out-tangent, as glTF stores them).
struct ClipTrackDescription
{
    TrackTarget target = TrackTarget::TRANSLATION;       ///< TRANSLATION, ROTATION, SCALE, MORPH_WEIGHT or CURVE.
    std::uint32_t target_index = 0;                      ///< The joint, the morph target or the curve (index in curve_names).
    Interpolation interpolation = Interpolation::LINEAR; ///< STEP, LINEAR or CUBIC_SPLINE.
    std::span<const float> times{};                      ///< Strictly increasing, within [0, duration].
    std::span<const float> values{};                     ///< As described above.
};

/// @brief An event as a description gives it.
struct ClipEventDescription
{
    float time = 0.0F;         ///< Seconds, within [0, duration].
    std::string_view name{};   ///< Not empty.
    std::uint32_t payload = 0; ///< The application's value.
};

/// @brief A clip as a description gives it.
struct ClipDescription
{
    std::string_view name{};                            ///< Not empty.
    float duration = 0.0F;                              ///< Seconds, positive.
    LoopMode loop = LoopMode::LOOP;                     ///< Played once or looping.
    std::span<const ClipTrackDescription> tracks{};     ///< At most one per (target, target index).
    std::span<const std::string_view> curve_names{};    ///< Names of the CURVE tracks' indices.
    std::span<const ClipEventDescription> events{};     ///< Any order.
    std::uint32_t morph_target_count = 0;               ///< Weights the MORPH_WEIGHT tracks may animate.
    RootMotionMode root_motion = RootMotionMode::NONE;  ///< What to extract from @ref root_joint into root-motion tracks.
    JointIndex root_joint = 0;                          ///< The joint root motion is taken from (usually the root).
    KeyEncoding encoding = KeyEncoding::QUANTIZED;      ///< QUANTIZED: STEP and LINEAR joint tracks of two keys or more in words.
};

/// @brief A clip built in code (or copied from a view): checks a description, extracts root motion, quantizes keys, and
///        gives a ClipView. Its data lives in vectors (views survive a move).
class AnimationClip
{
public:
    /// @brief The clip @p description describes, for @p skeleton.
    /// @throws AnimationError listing every problem: no name, a non-positive duration, a track without keys, times not
    ///         increasing or outside the clip, values of the wrong count or not finite, a target index out of range, two
    ///         tracks for one target, a curve or event without a name, root motion from a joint whose tracks are cubic.
    AnimationClip(const SkeletonView& skeleton,
                  const ClipDescription& description);

    /// @brief A copy of @p view's data.
    explicit AnimationClip(const ClipView& view);

    /// @brief A view of this clip (valid while it lives).
    [[nodiscard]] auto view() const noexcept -> ClipView;

    /// @brief The view's conversion.
    [[nodiscard]] operator ClipView() const noexcept; // NOLINT(google-explicit-constructor): a view of itself

private:
    friend auto make_additive_clip(const ClipView& clip,
                                   const SkeletonView& skeleton,
                                   std::span<const SoaJointTransform> reference) -> AnimationClip;

    /// Appends @p text to the name table; returns its index.
    auto add_name(std::string_view text) -> std::uint32_t;

private:
    ClipView::Parts m_scalars{}; ///< The parts that are not spans (name, duration, flags, counts, root tracks).
    std::uint32_t m_name = 0;
    std::vector<ClipTrack> m_tracks{};
    std::vector<float> m_times{};
    std::vector<float> m_values{};
    std::vector<std::uint16_t> m_words{};
    std::vector<TrackRange> m_ranges{};
    std::vector<ClipEventRecord> m_events{};
    std::vector<CurveRecord> m_curves{};
    std::vector<std::uint32_t> m_name_entries{};
    std::vector<char> m_name_characters{};
};

/// @brief An additive version of @p clip: each joint key becomes its delta from @p reference (that joint's transform in
///        a pose of @p skeleton, usually the clip's first frame or the rest pose): rotation q ⊗ r⁻¹, translation t − r,
///        scale s / r (tangents transformed alike). Morph weights, curves and events are kept; root motion is not (an
///        additive clip carries none).
/// @throws AnimationError if @p clip is additive already or not for @p skeleton.
[[nodiscard]] auto make_additive_clip(const ClipView& clip,
                                      const SkeletonView& skeleton,
                                      std::span<const SoaJointTransform> reference) -> AnimationClip;

// ================================================================================================= Sampling

/// @brief Where a clip's playback is after advance_time(): its time, how many times it wrapped (negative when playing
///        backward), and whether a ONCE clip reached its end.
struct ClipTime
{
    float time = 0.0F;      ///< Within [0, duration].
    std::int32_t wraps = 0; ///< Loops completed during the advance (LOOP clips).
    bool finished = false;  ///< A ONCE clip stopped at an end.
};

/// @brief @p time advanced by @p seconds (negative: backward): wrapped for LOOP clips, clamped for ONCE clips.
[[nodiscard]] auto advance_time(const ClipView& clip,
                                float time,
                                float seconds) noexcept -> ClipTime;

/// @brief Samples every joint track of @p clip at @p time into @p pose (soa_group_count(skeleton) groups): joints without
///        tracks take @p skeleton's rest pose (an additive clip's take the identity, its "no change"). @p cursor holds one
///        key index per track (track_count(), zeroed for a new playback; any values are correct, near ones fast).
void sample_clip(const ClipView& clip,
                 const SkeletonView& skeleton,
                 float time,
                 std::span<std::uint32_t> cursor,
                 std::span<SoaJointTransform> pose) noexcept;

/// @brief The morph weights @p clip gives at @p time into @p weights (morph_target_count(); targets without a track keep
///        their value).
void sample_morph_weights(const ClipView& clip,
                          float time,
                          std::span<std::uint32_t> cursor,
                          std::span<float> weights) noexcept;

/// @brief Curve @p curve's value at @p time (0 for a curve without keys).
[[nodiscard]] auto sample_curve(const ClipView& clip,
                                std::uint32_t curve,
                                float time) noexcept -> float;

/// @brief The root motion at @p time relative to the clip's start (identity without root motion).
[[nodiscard]] auto sample_root_motion(const ClipView& clip,
                                      float time) noexcept -> Transform;

/// @brief How the character moved from @p from to @p to, wrapping @p wraps times (advance_time()'s), in the character's
///        frame at @p from: M(from)⁻¹ ∘ M(to) for one segment, segments composed across wraps.
[[nodiscard]] auto root_motion_delta(const ClipView& clip,
                                     float from,
                                     float to,
                                     std::int32_t wraps) noexcept -> Transform;

} // namespace gfx::animation
