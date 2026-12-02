// AudioAsset: its cooked format read and written (docs/asset-formats.md "Cooked sounds"), AudioDecoder over PCM16 samples
// and Ogg Opus or Vorbis streams (opusfile and stb_vorbis in audio_codec.cpp).
module;

#include "audio_codec.hpp"

module gfx.assets.types;

import std;
import gfx.core.binary;
import gfx.assets.enums;
import gfx.assets.errors;
import gfx.assets.core;

namespace gfx::assets
{

// Header (AUDIO_HEADER_BYTES): magic[4] (0), version u16 (4), codec u8 (6), channels u8 (7), sample rate u32 (8),
// reserved u32 (12), frames u64 (16), loop start u64 (24), loop end u64 (32), data bytes u64 (40). Then the data.

struct AudioDecoder::Native
{
    gfx_audio_decoder* decoder = nullptr;
};

namespace
{

/// An error with static text.
[[nodiscard]] auto
failure(AssetErrorCode code,
        std::string_view message) -> std::unexpected<AssetError>
{
    return std::unexpected(AssetError{.code = code, .message = message});
}

/// The C decoder's codec for @p codec.
[[nodiscard]] constexpr auto
native_codec(AudioCodec codec) noexcept -> int
{
    return codec == AudioCodec::OPUS ? GFX_AUDIO_DECODER_OPUS : GFX_AUDIO_DECODER_VORBIS;
}

/// Why @p sound's fields disagree, or nothing (the Ogg stream not looked at).
[[nodiscard]] auto
audio_problem(const AudioAsset& sound) noexcept -> std::optional<std::string_view>
{
    if (sound.channels == 0 || sound.channels > MAXIMUM_AUDIO_CHANNELS)
    {
        return "a sound has 1 to 8 channels";
    }
    if (sound.sample_rate < MINIMUM_AUDIO_SAMPLE_RATE || sound.sample_rate > MAXIMUM_AUDIO_SAMPLE_RATE)
    {
        return "a sound's sample rate is 8 to 192 kHz";
    }
    if (std::to_underlying(sound.codec) > std::to_underlying(AudioCodec::VORBIS))
    {
        return "unknown audio codec";
    }
    if (sound.codec == AudioCodec::OPUS && sound.sample_rate != OPUS_SAMPLE_RATE)
    {
        return "Opus sounds are 48 kHz";
    }
    if (sound.codec == AudioCodec::PCM16 && (sound.frames > std::numeric_limits<std::uint64_t>::max() / 16
                                             || sound.data.size() != sound.frames * sound.channels * 2))
    {
        return "a PCM16 sound holds frames x channels x 2 bytes";
    }
    if (sound.codec != AudioCodec::PCM16 && sound.data.empty())
    {
        return "an Ogg sound holds its stream";
    }
    if (sound.has_loop() && sound.loop_end > sound.frames)
    {
        return "a sound's loop region ends past its end";
    }
    return std::nullopt;
}

/// Opens the stream of @p sound and checks it against its fields.
[[nodiscard]] auto
open_native(const AudioAsset& sound) -> std::expected<gfx_audio_decoder*, AssetError>
{
    int error = 0;
    gfx_audio_decoder* decoder = gfx_audio_decoder_open(native_codec(sound.codec), reinterpret_cast<const unsigned char*>(sound.data.data()),
                                                        sound.data.size(), &error);
    if (decoder == nullptr)
    {
        return failure(error == GFX_AUDIO_DECODER_OUT_OF_MEMORY ? AssetErrorCode::OUT_OF_MEMORY
                       : error == GFX_AUDIO_DECODER_UNSUPPORTED ? AssetErrorCode::DECODE_FAILED
                                                                : AssetErrorCode::CORRUPT,
                       error == GFX_AUDIO_DECODER_UNSUPPORTED ? "a chained Ogg stream, or channels the codec does not map"
                                                              : "the sound's Ogg stream does not open");
    }
    unsigned channels = 0;
    unsigned rate = 0;
    unsigned long long frames = 0;
    gfx_audio_decoder_info(decoder, &channels, &rate, &frames);
    if (channels != sound.channels || rate != sound.sample_rate || frames != sound.frames)
    {
        gfx_audio_decoder_close(decoder);
        return failure(AssetErrorCode::CORRUPT, "the sound's Ogg stream disagrees with its header");
    }
    return decoder;
}

} // namespace

// ================================================================================================= AudioAsset

auto
AudioAsset::sample(std::uint64_t frame,
                   std::uint32_t channel) const noexcept -> float
{
    if (codec != AudioCodec::PCM16 || frame >= frames || channel >= channels)
    {
        return 0.0F;
    }
    return static_cast<float>(load_little_endian<std::int16_t>(data, static_cast<std::size_t>((frame * channels + channel) * 2))) / 32768.0F;
}

auto
AudioAsset::decode(const DecodeInput& input) -> std::expected<AudioAsset, AssetError>
{
    // The header, then the data it names; an Ogg stream opened and checked against the header.
    const std::span<const std::byte> bytes = input.bytes;
    if (bytes.size() < AUDIO_HEADER_BYTES || std::memcmp(bytes.data(), AUDIO_MAGIC.data(), AUDIO_MAGIC.size()) != 0
        || load_little_endian<std::uint16_t>(bytes, 4) != AUDIO_FORMAT_VERSION)
    {
        return failure(AssetErrorCode::CORRUPT, "not a cooked sound (magic GAUD, version 1)");
    }
    AudioAsset sound{};
    const auto codec = std::to_integer<std::uint8_t>(bytes[6]);
    if (codec > std::to_underlying(AudioCodec::VORBIS))
    {
        return failure(AssetErrorCode::CORRUPT, "unknown audio codec");
    }
    sound.codec = static_cast<AudioCodec>(codec);
    sound.channels = std::to_integer<std::uint8_t>(bytes[7]);
    sound.sample_rate = load_little_endian<std::uint32_t>(bytes, 8);
    sound.frames = load_little_endian<std::uint64_t>(bytes, 16);
    sound.loop_start = load_little_endian<std::uint64_t>(bytes, 24);
    sound.loop_end = load_little_endian<std::uint64_t>(bytes, 32);
    const auto data_bytes = load_little_endian<std::uint64_t>(bytes, 40);
    if (load_little_endian<std::uint32_t>(bytes, 12) != 0 || data_bytes != bytes.size() - AUDIO_HEADER_BYTES)
    {
        return failure(AssetErrorCode::CORRUPT, "a cooked sound's size disagrees with its header");
    }
    sound.data.assign(bytes.begin() + AUDIO_HEADER_BYTES, bytes.end());
    if (const std::optional<std::string_view> problem = audio_problem(sound))
    {
        return failure(AssetErrorCode::CORRUPT, *problem);
    }
    if (sound.codec != AudioCodec::PCM16)
    {
        const std::expected<gfx_audio_decoder*, AssetError> decoder = open_native(sound);
        if (!decoder)
        {
            return std::unexpected(decoder.error());
        }
        gfx_audio_decoder_close(*decoder);
    }
    return sound;
}

auto
write_audio(const AudioAsset& sound) -> std::expected<std::vector<std::byte>, AssetError>
{
    if (const std::optional<std::string_view> problem = audio_problem(sound))
    {
        return failure(AssetErrorCode::DECODE_FAILED, *problem);
    }
    std::vector<std::byte> bytes(AUDIO_HEADER_BYTES);
    std::memcpy(bytes.data(), AUDIO_MAGIC.data(), AUDIO_MAGIC.size());
    store_little_endian<std::uint16_t>(bytes, 4, AUDIO_FORMAT_VERSION);
    bytes[6] = static_cast<std::byte>(std::to_underlying(sound.codec));
    bytes[7] = static_cast<std::byte>(sound.channels);
    store_little_endian<std::uint32_t>(bytes, 8, sound.sample_rate);
    store_little_endian<std::uint64_t>(bytes, 16, sound.frames);
    store_little_endian<std::uint64_t>(bytes, 24, sound.loop_start);
    store_little_endian<std::uint64_t>(bytes, 32, sound.loop_end);
    store_little_endian<std::uint64_t>(bytes, 40, sound.data.size());
    bytes.insert(bytes.end(), sound.data.begin(), sound.data.end());
    return bytes;
}

// ================================================================================================= AudioDecoder

AudioDecoder::AudioDecoder(const AudioAsset& sound,
                           Native* native) noexcept
    : m_sound{&sound}
    , m_native{native}
{
}

AudioDecoder::AudioDecoder(AudioDecoder&& other) noexcept
    : m_sound{std::exchange(other.m_sound, nullptr)}
    , m_native{std::exchange(other.m_native, nullptr)}
    , m_position{std::exchange(other.m_position, 0)}
{
}

auto
AudioDecoder::operator=(AudioDecoder&& other) noexcept -> AudioDecoder&
{
    if (this != &other)
    {
        std::swap(m_sound, other.m_sound);
        std::swap(m_native, other.m_native);
        std::swap(m_position, other.m_position);
    }
    return *this;
}

AudioDecoder::~AudioDecoder()
{
    if (m_native != nullptr)
    {
        gfx_audio_decoder_close(m_native->decoder);
        delete m_native;
    }
}

auto
AudioDecoder::open(const AudioAsset& sound) -> std::expected<AudioDecoder, AssetError>
{
    if (const std::optional<std::string_view> problem = audio_problem(sound))
    {
        return failure(AssetErrorCode::CORRUPT, *problem);
    }
    if (sound.codec == AudioCodec::PCM16)
    {
        return AudioDecoder{sound, nullptr};
    }
    const std::expected<gfx_audio_decoder*, AssetError> decoder = open_native(sound);
    if (!decoder)
    {
        return std::unexpected(decoder.error());
    }
    return AudioDecoder{sound, new Native{.decoder = *decoder}};
}

auto
AudioDecoder::read(std::span<float> output) noexcept -> std::expected<std::uint64_t, AssetError>
{
    const std::uint64_t wanted = std::min<std::uint64_t>(output.size() / m_sound->channels, m_sound->frames - m_position);
    if (wanted == 0)
    {
        return 0;
    }
    if (m_sound->codec == AudioCodec::PCM16)
    {
        // Samples converted in order (frames × channels from the position).
        const std::uint64_t first = m_position * m_sound->channels;
        const std::uint64_t count = wanted * m_sound->channels;
        for (std::uint64_t at = 0; at < count; ++at)
        {
            output[static_cast<std::size_t>(at)] =
                static_cast<float>(load_little_endian<std::int16_t>(m_sound->data, static_cast<std::size_t>((first + at) * 2))) / 32768.0F;
        }
        m_position += wanted;
        return wanted;
    }
    const long long read = gfx_audio_decoder_read(m_native->decoder, output.data(), wanted);
    if (read < 0)
    {
        return failure(AssetErrorCode::CORRUPT, "the sound's Ogg stream is damaged");
    }
    m_position += static_cast<std::uint64_t>(read);
    return static_cast<std::uint64_t>(read);
}

auto
AudioDecoder::seek(std::uint64_t frame) noexcept -> std::expected<void, AssetError>
{
    if (frame > m_sound->frames)
    {
        return failure(AssetErrorCode::CORRUPT, "a seek past the sound's end");
    }
    if (m_sound->codec != AudioCodec::PCM16 && gfx_audio_decoder_seek(m_native->decoder, frame) != 0)
    {
        return failure(AssetErrorCode::CORRUPT, "the sound's Ogg stream cannot seek there");
    }
    m_position = frame;
    return {};
}

auto
decode_audio(const AudioAsset& sound) -> std::expected<std::vector<float>, AssetError>
{
    std::expected<AudioDecoder, AssetError> decoder = AudioDecoder::open(sound);
    if (!decoder)
    {
        return std::unexpected(decoder.error());
    }
    std::vector<float> samples(static_cast<std::size_t>(sound.frames * sound.channels));
    std::uint64_t done = 0;
    while (done < sound.frames)
    {
        const std::expected<std::uint64_t, AssetError> read =
            decoder->read(std::span{samples}.subspan(static_cast<std::size_t>(done * sound.channels)));
        if (!read)
        {
            return std::unexpected(read.error());
        }
        if (*read == 0)
        {
            return failure(AssetErrorCode::CORRUPT, "the sound's stream ended before its length");
        }
        done += *read;
    }
    return samples;
}

auto
audio_stream_comments(AudioCodec codec,
                      std::span<const std::byte> stream) -> std::expected<std::vector<std::string>, AssetError>
{
    if (codec == AudioCodec::PCM16)
    {
        return std::vector<std::string>{};
    }
    int error = 0;
    gfx_audio_decoder* decoder = gfx_audio_decoder_open(native_codec(codec), reinterpret_cast<const unsigned char*>(stream.data()), stream.size(), &error);
    if (decoder == nullptr)
    {
        return failure(AssetErrorCode::CORRUPT, "the Ogg stream does not open");
    }
    std::vector<std::string> comments;
    const unsigned count = gfx_audio_decoder_comment_count(decoder);
    for (unsigned index = 0; index < count; ++index)
    {
        unsigned long long length = 0;
        const char* text = gfx_audio_decoder_comment(decoder, index, &length);
        comments.emplace_back(text, static_cast<std::size_t>(length));
    }
    gfx_audio_decoder_close(decoder);
    return comments;
}

} // namespace gfx::assets
