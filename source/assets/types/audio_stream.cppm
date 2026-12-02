/// @file audio_stream.cppm
/// @brief Streaming sounds: an AudioStreamer decodes the sounds that play on its own thread, each into the ring of its
///        AudioStream (at least AUDIO_STREAM_RING_MILLISECONDS of audio), which the application's audio thread reads without
///        locks or allocations and delivers to an AudioStreamConsumer (its mixer or output device: none ships with gfx).
///
/// When the consumer asks for more than the ring holds — the decode thread fell behind — the rest is silence and the stream
/// counts an underrun; a stream that ended delivers silence without counting one. Streams loop over their sound's loop region
/// (or the whole sound) when asked.
///
/// Threads: AudioStreamer::open(), AudioStream's destructor and set_paused() on any thread; read() and pull() of a stream on
/// one consumer thread at a time; the rest anywhere.
export module gfx.assets.types:audio_stream;

import std;
import gfx.assets.enums;
import gfx.assets.errors;
import :audio;

export namespace gfx::assets
{

/// @brief How an AudioStreamer works.
struct AudioStreamerDescription
{
    std::uint32_t ring_milliseconds = AUDIO_STREAM_RING_MILLISECONDS; ///< Audio each stream's ring holds (at least the default).
    std::uint32_t decode_frames = AUDIO_STREAM_DECODE_FRAMES;         ///< Frames decoded at once.
    std::uint32_t poll_milliseconds = AUDIO_STREAM_POLL_MILLISECONDS; ///< The decode thread's wait when every ring is full.
};

/// @brief How a stream plays.
struct AudioStreamDescription
{
    bool loop = false;             ///< Loop over the sound's loop region (or the whole sound when it has none).
    std::uint64_t start_frame = 0; ///< Where it starts.
};

/// @brief What a stream delivers.
struct AudioStreamFormat
{
    std::uint32_t channels = 0;    ///< Interleaved channels.
    std::uint32_t sample_rate = 0; ///< Frames a second.
};

/// @brief What a read or a pull delivered.
struct AudioPullResult
{
    std::uint64_t frames = 0;   ///< Frames of audio.
    std::uint64_t silence = 0;  ///< Frames of silence after them (an underrun, or the end).
    bool underrun = false;      ///< The ring ran dry before the stream's end.
};

/// @brief What a stream did.
struct AudioStreamStatistics
{
    std::uint64_t frames_decoded = 0;   ///< Frames the decode thread wrote into the ring.
    std::uint64_t frames_delivered = 0; ///< Frames of audio read from it.
    std::uint64_t silence_frames = 0;   ///< Frames of silence delivered (underruns and after the end).
    std::uint64_t underruns = 0;        ///< Reads the ring could not fill before the stream's end.
};

/// @brief What a stream's samples go to: the application's mixer or output device.
class AudioStreamConsumer
{
public:
    virtual ~AudioStreamConsumer() = default;

    /// @brief Receives @p frames (interleaved, in @p format), on the thread that pulled them; called once or more per pull.
    virtual void consume(std::span<const float> frames,
                         AudioStreamFormat format) noexcept = 0;
};

class AudioStreamer;

/// @brief A sound playing (see the file's description). Made by AudioStreamer::open(); its sound must outlive it.
class AudioStream
{
public:
    AudioStream(const AudioStream&) = delete;
    auto operator=(const AudioStream&) -> AudioStream& = delete;

    /// @brief Stops decoding it (waits while the decode thread works on it).
    ~AudioStream();

    /// @brief Its channels and rate.
    [[nodiscard]] auto format() const noexcept -> AudioStreamFormat;

    /// @brief Fills @p output (interleaved; its size a multiple of the channels) from the ring, the rest with silence (an
    ///        underrun counted when the stream has not ended). Consumer thread; no locks, no allocations.
    auto read(std::span<float> output) noexcept -> AudioPullResult;

    /// @brief Reads @p frames frames and hands them to @p consumer in pieces of the stream's scratch (a decode chunk); one
    ///        underrun counted when any piece ran dry. Consumer thread; no locks, no allocations.
    auto pull(AudioStreamConsumer& consumer,
              std::uint64_t frames) noexcept -> AudioPullResult;

    /// @brief PLAYING until every frame was delivered (ENDED), or until its data failed to decode and the ring ran dry
    ///        (DECODE_FAILED).
    [[nodiscard]] auto state() const noexcept -> AudioStreamState;

    /// @brief Frames in its ring now.
    [[nodiscard]] auto buffered_frames() const noexcept -> std::uint64_t;

    /// @brief Frames its ring holds when full.
    [[nodiscard]] auto capacity_frames() const noexcept -> std::uint64_t;

    /// @brief What it did so far.
    [[nodiscard]] auto statistics() const noexcept -> AudioStreamStatistics;

    /// @brief Opaque state (shared with the decode thread).
    struct State;

private:
    friend class AudioStreamer;

    explicit AudioStream(std::unique_ptr<State> state) noexcept;

    /// A read without counting its underrun (pull() counts one for all its pieces).
    auto take(std::span<float> output) noexcept -> AudioPullResult;

    std::unique_ptr<State> m_state;
};

/// @brief The decode thread of a set of streams (see the file's description).
class AudioStreamer
{
public:
    /// @brief Starts its thread.
    explicit AudioStreamer(AudioStreamerDescription description = {});

    AudioStreamer(const AudioStreamer&) = delete;
    auto operator=(const AudioStreamer&) -> AudioStreamer& = delete;

    /// @brief Stops its thread; streams still open stop decoding (their rings drain, then underrun).
    ~AudioStreamer();

    /// @brief A stream of @p sound (which must outlive it), its ring filled by the decode thread from then on: CORRUPT when
    ///        the sound does not decode, LIMIT_EXCEEDED for a start past its end.
    [[nodiscard]] auto open(const AudioAsset& sound,
                            AudioStreamDescription description = {}) -> std::expected<std::unique_ptr<AudioStream>, AssetError>;

    /// @brief Stops (or resumes) decoding: rings drain while paused (loading screens; tests of underruns).
    void set_paused(bool paused) noexcept;

    /// @brief Streams open.
    [[nodiscard]] auto stream_count() const noexcept -> std::size_t;

    /// @brief Opaque state (shared with the streams).
    struct State;

private:
    std::shared_ptr<State> m_state;
};

} // namespace gfx::assets
