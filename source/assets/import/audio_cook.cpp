// Cooking sounds: PCM16, Opus (resampled to 48 kHz by a windowed-sinc filter, encoded by opus_encode.cpp) or the source's Ogg
// stream kept (see cook.cppm).
module;

#include "opus_encode.hpp"

module gfx.assets.import;

import std;
import gfx.core.binary;
import gfx.core.jobs;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

/// Output frames a job of the resampler computes.
constexpr std::uint64_t RESAMPLE_BLOCK_FRAMES = 4096;

/// Phases above which the resampler computes its weights for each frame instead of keeping a table.
constexpr std::uint64_t MAXIMUM_RESAMPLER_PHASES = 4096;

/// The Kaiser window's shape: about 90 dB of stop-band attenuation.
constexpr double KAISER_BETA = 8.6;

/// The cut-off relative to the lower Nyquist frequency: a transition band below it.
constexpr double CUTOFF_MARGIN = 0.95;

/// The zeroth-order modified Bessel function of the first kind (its series, to double precision).
[[nodiscard]] auto
bessel_i0(double x) noexcept -> double
{
    double sum = 1.0;
    double term = 1.0;
    const double quarter = x * x / 4.0;
    for (int k = 1; k < 64; ++k)
    {
        term *= quarter / (static_cast<double>(k) * k);
        sum += term;
        if (term < sum * 1e-17)
        {
            break;
        }
    }
    return sum;
}

/// The windowed-sinc weights of the 2 × AUDIO_RESAMPLER_HALF_TAPS input frames around a position @p fraction past an input
/// frame, normalized to sum to 1.
void
resampler_weights(double fraction,
                  double cutoff,
                  std::span<double> weights) noexcept
{
    constexpr auto HALF = static_cast<double>(AUDIO_RESAMPLER_HALF_TAPS);
    const double normalization = bessel_i0(KAISER_BETA);
    double sum = 0.0;
    for (std::size_t tap = 0; tap < weights.size(); ++tap)
    {
        // The distance from the position to input frame (floor - HALF + 1 + tap).
        const double x = fraction + HALF - 1.0 - static_cast<double>(tap);
        const double u = x / HALF;
        const double window = std::abs(u) >= 1.0 ? 0.0 : bessel_i0(KAISER_BETA * std::sqrt(1.0 - u * u)) / normalization;
        const double argument = std::numbers::pi * cutoff * x;
        const double sinc = x == 0.0 ? 1.0 : std::sin(argument) / argument;
        weights[tap] = sinc * window;
        sum += weights[tap];
    }
    for (double& weight : weights)
    {
        weight /= sum;
    }
}

/// Interleaved floats as PCM16 bytes (rounded to the nearest step of 1/32768, clamped).
[[nodiscard]] auto
to_pcm16(std::span<const float> samples) -> std::vector<std::byte>
{
    std::vector<std::byte> bytes(samples.size() * 2);
    for (std::size_t at = 0; at < samples.size(); ++at)
    {
        const double scaled = std::round(static_cast<double>(samples[at]) * 32768.0);
        const auto value = static_cast<std::int16_t>(std::clamp(scaled, -32768.0, 32767.0));
        store_little_endian<std::int16_t>(bytes, at * 2, value);
    }
    return bytes;
}

/// Frame @p frame of a sound of @p from_rate at @p to_rate (rounded to the nearest frame).
[[nodiscard]] constexpr auto
scale_frame(std::uint64_t frame,
            std::uint32_t from_rate,
            std::uint32_t to_rate) noexcept -> std::uint64_t
{
    return (frame * to_rate + from_rate / 2) / from_rate;
}

} // namespace

auto
resample_audio(std::span<const float> samples,
               std::uint32_t channels,
               std::uint32_t from_rate,
               std::uint32_t to_rate,
               JobScheduler* scheduler) -> std::vector<float>
{
    if (channels == 0 || from_rate == 0 || to_rate == 0 || from_rate == to_rate)
    {
        return {samples.begin(), samples.end()};
    }
    const std::uint64_t input_frames = samples.size() / channels;
    const std::uint64_t output_frames = scale_frame(input_frames, from_rate, to_rate);
    std::vector<float> output(static_cast<std::size_t>(output_frames * channels));
    // Output frame n sits at input position n × from / to: its whole part and a fraction (k × gcd) / to, so the weights repeat
    // over to / gcd phases (kept in a table when there are few).
    const std::uint64_t common = std::gcd(from_rate, to_rate);
    const std::uint64_t phases = to_rate / common;
    const double cutoff = std::min(1.0, static_cast<double>(to_rate) / from_rate) * CUTOFF_MARGIN;
    constexpr std::size_t TAPS = 2 * AUDIO_RESAMPLER_HALF_TAPS;
    std::vector<double> table;
    if (phases <= MAXIMUM_RESAMPLER_PHASES)
    {
        table.resize(static_cast<std::size_t>(phases) * TAPS);
        for (std::uint64_t phase = 0; phase < phases; ++phase)
        {
            resampler_weights(static_cast<double>(phase * common) / to_rate, cutoff, std::span{table}.subspan(static_cast<std::size_t>(phase) * TAPS, TAPS));
        }
    }
    const std::uint64_t blocks = (output_frames + RESAMPLE_BLOCK_FRAMES - 1) / RESAMPLE_BLOCK_FRAMES;
    for_each_range(scheduler, static_cast<std::size_t>(blocks), 1, [&](std::uint32_t first_block, std::uint32_t end_block) {
        std::array<double, TAPS> computed{};
        std::vector<double> accumulators(channels);
        for (std::uint64_t frame = std::uint64_t{first_block} * RESAMPLE_BLOCK_FRAMES;
             frame < std::min<std::uint64_t>(std::uint64_t{end_block} * RESAMPLE_BLOCK_FRAMES, output_frames); ++frame)
        {
            const std::uint64_t position = frame * from_rate;
            const std::uint64_t whole = position / to_rate;
            const std::uint64_t remainder = position % to_rate;
            std::span<const double> weights{};
            if (table.empty())
            {
                resampler_weights(static_cast<double>(remainder) / to_rate, cutoff, computed);
                weights = computed;
            }
            else
            {
                weights = std::span{table}.subspan(static_cast<std::size_t>(remainder / common) * TAPS, TAPS);
            }
            std::ranges::fill(accumulators, 0.0);
            for (std::size_t tap = 0; tap < TAPS; ++tap)
            {
                const auto input = static_cast<std::int64_t>(whole) - static_cast<std::int64_t>(AUDIO_RESAMPLER_HALF_TAPS) + 1 + static_cast<std::int64_t>(tap);
                if (input < 0 || input >= static_cast<std::int64_t>(input_frames))
                {
                    continue;
                }
                for (std::uint32_t channel = 0; channel < channels; ++channel)
                {
                    accumulators[channel] += weights[tap] * samples[static_cast<std::size_t>(static_cast<std::uint64_t>(input) * channels + channel)];
                }
            }
            for (std::uint32_t channel = 0; channel < channels; ++channel)
            {
                output[static_cast<std::size_t>(frame * channels + channel)] = static_cast<float>(accumulators[channel]);
            }
        }
    });
    return output;
}

auto
cook_audio(const ImportedAudio& sound,
           const AudioCookSettings& settings,
           JobScheduler* scheduler) -> std::expected<AudioAsset, ImportError>
{
    if (sound.channels == 0 || sound.channels > MAXIMUM_AUDIO_CHANNELS || sound.sample_rate < MINIMUM_AUDIO_SAMPLE_RATE
        || sound.sample_rate > MAXIMUM_AUDIO_SAMPLE_RATE || sound.samples.size() % sound.channels != 0)
    {
        return import_failure(ImportErrorCode::INVALID_CONTENT, "a sound of 1 to 8 channels at 8 to 192 kHz, whole frames", {});
    }
    if (settings.complexity > 10 || !(settings.streaming_seconds >= 0.0))
    {
        return import_failure(ImportErrorCode::INVALID_CONTENT, "an Opus complexity of 0 to 10 and a streaming threshold of 0 or more seconds", {});
    }
    // AUTOMATIC: short sounds as PCM16; long ones kept when they are Opus or Vorbis, else Opus.
    const std::uint64_t frames = sound.frames();
    AudioEncoding encoding = settings.encoding;
    if (encoding == AudioEncoding::AUTOMATIC)
    {
        const double seconds = static_cast<double>(frames) / sound.sample_rate;
        encoding = seconds < settings.streaming_seconds ? AudioEncoding::PCM16 : sound.stream_codec ? AudioEncoding::KEEP : AudioEncoding::OPUS;
    }
    AudioAsset cooked{};
    cooked.channels = sound.channels;
    switch (encoding)
    {
        case AudioEncoding::KEEP:
        {
            if (!sound.stream_codec || sound.stream.empty())
            {
                return import_failure(ImportErrorCode::INVALID_CONTENT, "KEEP needs an Opus or Vorbis source", {});
            }
            cooked.codec = *sound.stream_codec;
            cooked.sample_rate = sound.sample_rate;
            cooked.frames = frames;
            cooked.loop_start = sound.loop_start;
            cooked.loop_end = sound.loop_end;
            cooked.data = sound.stream;
            break;
        }
        case AudioEncoding::OPUS:
        {
            // At 48 kHz (resampled when needed, the loop region scaled), 20 ms packets.
            const std::vector<float> resampled = resample_audio(sound.samples, sound.channels, sound.sample_rate, OPUS_SAMPLE_RATE, scheduler);
            const std::uint64_t encoded_frames = resampled.size() / sound.channels;
            const std::uint32_t bitrate = settings.bitrate != 0 ? settings.bitrate : DEFAULT_OPUS_BITRATE_PER_CHANNEL * sound.channels;
            std::vector<const char*> comments;
            std::vector<unsigned long long> lengths;
            for (const std::string& tag : sound.tags)
            {
                comments.push_back(tag.data());
                lengths.push_back(tag.size());
            }
            std::vector<std::byte> stream;
            const int result = gfx_opus_encode_ogg(resampled.data(), encoded_frames, sound.channels, sound.sample_rate, static_cast<int>(bitrate),
                                                   static_cast<int>(settings.complexity), comments.data(), lengths.data(),
                                                   static_cast<unsigned>(comments.size()), &stream,
                                                   [](void* context, const unsigned char* bytes, unsigned long long size)
                                                   {
                                                       auto& output = *static_cast<std::vector<std::byte>*>(context);
                                                       const auto* first = reinterpret_cast<const std::byte*>(bytes);
                                                       output.insert(output.end(), first, first + size);
                                                   });
            if (result != GFX_OPUS_ENCODE_SUCCESS)
            {
                return import_failure(result == GFX_OPUS_ENCODE_INVALID ? ImportErrorCode::INVALID_CONTENT : ImportErrorCode::INTERNAL,
                                      std::format("libopus refused {} channels at {} bits a second", sound.channels, bitrate), {});
            }
            cooked.codec = AudioCodec::OPUS;
            cooked.sample_rate = OPUS_SAMPLE_RATE;
            cooked.frames = encoded_frames;
            if (sound.loop_end > sound.loop_start)
            {
                cooked.loop_start = std::min(scale_frame(sound.loop_start, sound.sample_rate, OPUS_SAMPLE_RATE), encoded_frames);
                cooked.loop_end = std::min(scale_frame(sound.loop_end, sound.sample_rate, OPUS_SAMPLE_RATE), encoded_frames);
            }
            cooked.data = std::move(stream);
            break;
        }
        default:
        {
            cooked.codec = AudioCodec::PCM16;
            cooked.sample_rate = sound.sample_rate;
            cooked.frames = frames;
            cooked.loop_start = sound.loop_start;
            cooked.loop_end = sound.loop_end;
            cooked.data = to_pcm16(sound.samples);
            break;
        }
    }
    if (cooked.loop_end > cooked.frames || (cooked.loop_end <= cooked.loop_start && cooked.loop_end != 0))
    {
        cooked.loop_start = 0;
        cooked.loop_end = 0;
    }
    return cooked;
}

} // namespace gfx::assets
