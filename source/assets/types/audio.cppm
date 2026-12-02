/// @file audio.cppm
/// @brief AudioAsset: a sound cooked as interleaved 16-bit samples (short sounds, played from memory) or as an Ogg Opus or Ogg
///        Vorbis stream (music and ambience, decoded while they play) with its loop region (docs/asset-formats.md "Cooked
///        sounds"); AudioDecoder reads any of them as interleaved float frames, from any frame.
///
/// The asset holds its whole cooked data on the CPU (an Opus stream is about 16 KB a second for stereo at the default bit
/// rate); AudioStreamer (:audio_stream) decodes it on its own thread into the ring of each stream that plays it.
export module gfx.assets.types:audio;

import std;
import gfx.assets.enums;
import gfx.assets.errors;
import gfx.assets.core;

export namespace gfx::assets
{

/// @brief A sound (see the file's description).
struct AudioAsset
{
    static constexpr std::string_view ASSET_TYPE_NAME = "AudioAsset";

    AudioCodec codec = AudioCodec::PCM16;            ///< How its samples are stored.
    std::uint32_t channels = 1;                      ///< 1 to MAXIMUM_AUDIO_CHANNELS, interleaved.
    std::uint32_t sample_rate = OPUS_SAMPLE_RATE;    ///< Frames a second (48 000 for Opus).
    std::uint64_t frames = 0;                        ///< Its length in frames (samples per channel).
    std::uint64_t loop_start = 0;                    ///< The first frame of its loop region.
    std::uint64_t loop_end = 0;                      ///< One past its loop region's last frame (no region when not past loop_start).
    std::vector<std::byte> data{};                   ///< PCM16: frames × channels little-endian samples; else the Ogg stream.

    /// @brief Reads a cooked sound: CORRUPT for damaged ones (an Ogg stream that does not open, or whose channels, rate or
    ///        length disagree with the header, included), DECODE_FAILED for chained Ogg streams.
    static auto decode(const DecodeInput& input) -> std::expected<AudioAsset, AssetError>;

    /// @brief Silence: no frames.
    static auto placeholder() -> AudioAsset
    {
        return AudioAsset{};
    }

    /// @brief The memory it holds.
    [[nodiscard]] auto memory_bytes() const noexcept -> std::uint64_t
    {
        return sizeof(AudioAsset) + data.capacity();
    }

    /// @brief Whether it has a loop region.
    [[nodiscard]] auto has_loop() const noexcept -> bool
    {
        return loop_end > loop_start;
    }

    /// @brief Its length in seconds.
    [[nodiscard]] auto seconds() const noexcept -> double
    {
        return sample_rate == 0 ? 0.0 : static_cast<double>(frames) / sample_rate;
    }

    /// @brief Sample @p channel of frame @p frame in [-1, 1) for PCM16 sounds (0 otherwise, or out of range).
    [[nodiscard]] auto sample(std::uint64_t frame,
                              std::uint32_t channel) const noexcept -> float;

    [[nodiscard]] auto operator==(const AudioAsset&) const -> bool = default;
};

/// @brief The cooked bytes of @p sound: DECODE_FAILED when its fields disagree (channels or rate out of range, a PCM16
///        size that is not frames × channels × 2, a loop region past the end), the Ogg stream itself not checked.
[[nodiscard]] auto write_audio(const AudioAsset& sound) -> std::expected<std::vector<std::byte>, AssetError>;

/// @brief Reads a sound's frames as interleaved floats, from any frame. Opus and Vorbis are decoded by opusfile and
///        stb_vorbis; PCM16 is converted. The sound must outlive the decoder. One thread at a time.
class AudioDecoder
{
public:
    /// @brief A decoder at frame 0: CORRUPT when the stream does not open or disagrees with the sound's fields.
    static auto open(const AudioAsset& sound) -> std::expected<AudioDecoder, AssetError>;

    AudioDecoder(AudioDecoder&& other) noexcept;
    auto operator=(AudioDecoder&& other) noexcept -> AudioDecoder&;
    AudioDecoder(const AudioDecoder&) = delete;
    auto operator=(const AudioDecoder&) -> AudioDecoder& = delete;
    ~AudioDecoder();

    /// @brief Decodes up to output.size() / channels frames into @p output (interleaved): the frames decoded (0 at the end);
    ///        CORRUPT when the data is damaged.
    auto read(std::span<float> output) noexcept -> std::expected<std::uint64_t, AssetError>;

    /// @brief Moves to frame @p frame (at most the length): CORRUPT when the stream cannot seek there.
    auto seek(std::uint64_t frame) noexcept -> std::expected<void, AssetError>;

    /// @brief The frame the next read starts at.
    [[nodiscard]] auto position() const noexcept -> std::uint64_t
    {
        return m_position;
    }

    /// @brief The sound it decodes.
    [[nodiscard]] auto sound() const noexcept -> const AudioAsset&
    {
        return *m_sound;
    }

private:
    struct Native;

    AudioDecoder(const AudioAsset& sound,
                 Native* native) noexcept;

    const AudioAsset* m_sound = nullptr;
    Native* m_native = nullptr;
    std::uint64_t m_position = 0;
};

/// @brief Every frame of @p sound, interleaved (for short sounds, tests and tools).
[[nodiscard]] auto decode_audio(const AudioAsset& sound) -> std::expected<std::vector<float>, AssetError>;

/// @brief The comments ("KEY=value") of an Ogg Opus or Vorbis stream, in order: CORRUPT when it does not open.
[[nodiscard]] auto audio_stream_comments(AudioCodec codec,
                                         std::span<const std::byte> stream) -> std::expected<std::vector<std::string>, AssetError>;

} // namespace gfx::assets
