// Sounds (AM5.2): audio.dr_libs on WAV (PCM 8, 16 and 24 bits, float; `smpl` loops, LIST INFO tags), FLAC (verbatim frames,
// Vorbis comments) and MP3 (silent frames) written here byte by byte; audio.stb_vorbis on Ogg Vorbis made by libvorbis;
// audio.opus on the cooker's own Ogg Opus; every importer through the conformance harness; the resampler against analytic
// sines; cooking to PCM16, Opus (stereo and 5.1) or the source's stream kept, deterministic; AudioAsset round trips and damage;
// streams delivering exactly what the sound decodes to — looping, underruns counted while decoding is paused, a real-time
// consumer, damaged data, many streams closed while they decode —; sounds cooked into a pack and played after the AssetManager
// loads them.
#include "audio_writers.hpp"

#include <gtest/gtest.h>

import std;
import gfx.core.binary;
import gfx.core.jobs;
import gfx.assets.import;
import gfx.tests.assets_support;

#include "import_conformance.hpp"

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::ScratchDirectory;
using gfx::tests::text_bytes;

auto
test_name() -> std::string
{
    const testing::TestInfo* information = testing::UnitTest::GetInstance()->current_test_info();
    return std::format("{}_{}", information->test_suite_name(), information->name());
}

/// Interleaved sines: channel c at @p frequency × (c + 1) Hz, amplitude @p amplitude.
auto
sines(std::uint64_t frames,
      std::uint32_t channels,
      std::uint32_t rate,
      double frequency = 440.0,
      double amplitude = 0.5) -> std::vector<float>
{
    std::vector<float> samples(static_cast<std::size_t>(frames * channels));
    for (std::uint64_t frame = 0; frame < frames; ++frame)
    {
        for (std::uint32_t channel = 0; channel < channels; ++channel)
        {
            samples[static_cast<std::size_t>(frame * channels + channel)] =
                static_cast<float>(amplitude * std::sin(2.0 * std::numbers::pi * frequency * (channel + 1) * static_cast<double>(frame) / rate));
        }
    }
    return samples;
}

/// The signal-to-noise ratio of @p actual against @p expected, in decibels (over their common length, skipping @p skip frames
/// at each end).
auto
snr(std::span<const float> expected,
    std::span<const float> actual,
    std::size_t skip = 0) -> double
{
    const std::size_t count = std::min(expected.size(), actual.size());
    double signal = 0.0;
    double noise = 0.0;
    for (std::size_t at = skip; at + skip < count; ++at)
    {
        signal += static_cast<double>(expected[at]) * expected[at];
        noise += (static_cast<double>(expected[at]) - actual[at]) * (static_cast<double>(expected[at]) - actual[at]);
    }
    return 10.0 * std::log10(signal / std::max(noise, 1e-30));
}

/// Appends @p value little-endian in @p bytes bytes.
void
put_le(std::vector<std::byte>& output,
       std::uint64_t value,
       unsigned bytes)
{
    for (unsigned at = 0; at < bytes; ++at)
    {
        output.push_back(static_cast<std::byte>((value >> (8U * at)) & 0xFFU));
    }
}

/// Appends @p text.
void
put_text(std::vector<std::byte>& output,
         std::string_view text)
{
    for (const char character : text)
    {
        output.push_back(static_cast<std::byte>(character));
    }
}

// ================================================================================================= Writers

/// A WAV of @p samples (interleaved, in [-1, 1)) in @p bits (8, 16, 24 PCM; 32 float), with a `smpl` loop [@p loop_start,
/// @p loop_end] (inclusive, as `smpl` stores it) when @p loop_end > 0 and a LIST INFO title when @p title is not empty.
auto
write_wav(std::span<const float> samples,
          std::uint32_t channels,
          std::uint32_t rate,
          unsigned bits,
          std::uint32_t loop_start = 0,
          std::uint32_t loop_end = 0,
          std::string_view title = {}) -> std::vector<std::byte>
{
    std::vector<std::byte> data;
    for (const float sample : samples)
    {
        switch (bits)
        {
            case 8:
                put_le(data, static_cast<std::uint64_t>(std::lround(sample * 128.0F) + 128), 1);
                break;
            case 16:
                put_le(data, static_cast<std::uint16_t>(static_cast<std::int16_t>(std::lround(sample * 32768.0F))), 2);
                break;
            case 24:
                put_le(data, static_cast<std::uint32_t>(static_cast<std::int32_t>(std::lround(static_cast<double>(sample) * 8388608.0))) & 0xFFFFFFU, 3);
                break;
            default:
                put_le(data, std::bit_cast<std::uint32_t>(sample), 4);
                break;
        }
    }
    std::vector<std::byte> body;
    put_text(body, "WAVE");
    put_text(body, "fmt ");
    put_le(body, 16, 4);
    put_le(body, bits == 32 ? 3 : 1, 2);
    put_le(body, channels, 2);
    put_le(body, rate, 4);
    put_le(body, std::uint64_t{rate} * channels * (bits / 8), 4);
    put_le(body, channels * (bits / 8), 2);
    put_le(body, bits, 2);
    if (loop_end > 0)
    {
        put_text(body, "smpl");
        put_le(body, 36 + 24, 4);
        for (int field = 0; field < 7; ++field)
        {
            put_le(body, 0, 4);
        }
        put_le(body, 1, 4); // loops
        put_le(body, 0, 4); // sampler data
        put_le(body, 0, 4); // cue point
        put_le(body, 0, 4); // forward loop
        put_le(body, loop_start, 4);
        put_le(body, loop_end, 4);
        put_le(body, 0, 4);
        put_le(body, 0, 4);
    }
    if (!title.empty())
    {
        std::vector<std::byte> info;
        put_text(info, "INFO");
        put_text(info, "INAM");
        const std::size_t length = title.size() + 1;
        put_le(info, length, 4);
        put_text(info, title);
        info.push_back(std::byte{0});
        if (length % 2 != 0)
        {
            info.push_back(std::byte{0});
        }
        put_text(body, "LIST");
        put_le(body, info.size(), 4);
        body.insert(body.end(), info.begin(), info.end());
    }
    put_text(body, "data");
    put_le(body, data.size(), 4);
    body.insert(body.end(), data.begin(), data.end());
    if (data.size() % 2 != 0)
    {
        body.push_back(std::byte{0});
    }
    std::vector<std::byte> wav;
    put_text(wav, "RIFF");
    put_le(wav, body.size(), 4);
    wav.insert(wav.end(), body.begin(), body.end());
    return wav;
}

/// Bits written most significant first (FLAC).
class BitWriter
{
public:
    void put(std::uint64_t value,
             unsigned bits)
    {
        for (unsigned bit = bits; bit-- > 0;)
        {
            m_current = static_cast<std::uint8_t>((m_current << 1U) | ((value >> bit) & 1U));
            if (++m_count == 8)
            {
                m_bytes.push_back(std::byte{m_current});
                m_current = 0;
                m_count = 0;
            }
        }
    }

    void align()
    {
        while (m_count != 0)
        {
            put(0, 1);
        }
    }

    [[nodiscard]] auto bytes() -> std::vector<std::byte>&
    {
        return m_bytes;
    }

private:
    std::vector<std::byte> m_bytes{};
    std::uint8_t m_current = 0;
    unsigned m_count = 0;
};

/// FLAC's CRC-8 (polynomial 0x07) and CRC-16 (0x8005), most significant bit first.
auto
flac_crc(std::span<const std::byte> bytes,
         unsigned bits,
         std::uint32_t polynomial) -> std::uint32_t
{
    std::uint32_t crc = 0;
    const std::uint32_t top = 1U << (bits - 1);
    const std::uint32_t mask = (bits == 32 ? 0U : (1U << bits)) - 1U;
    for (const std::byte byte : bytes)
    {
        crc ^= std::to_integer<std::uint32_t>(byte) << (bits - 8);
        for (int bit = 0; bit < 8; ++bit)
        {
            crc = (crc & top) != 0 ? ((crc << 1U) ^ polynomial) & mask : (crc << 1U) & mask;
        }
    }
    return crc;
}

/// A FLAC of 16-bit @p samples at 44.1 kHz (1 or 2 independent channels, verbatim subframes in blocks of 1024 frames), with
/// @p comments in a VORBIS_COMMENT block.
auto
write_flac(std::span<const std::int16_t> samples,
           std::uint32_t channels,
           std::span<const std::string_view> comments) -> std::vector<std::byte>
{
    constexpr std::uint32_t BLOCK = 1024;
    const std::uint64_t frames = samples.size() / channels;
    std::vector<std::byte> flac;
    put_text(flac, "fLaC");
    // STREAMINFO (34 bytes), not the last block.
    BitWriter information;
    information.put(0, 1);
    information.put(0, 7);
    information.put(34, 24);
    information.put(BLOCK, 16);
    information.put(BLOCK, 16);
    information.put(0, 24);
    information.put(0, 24);
    information.put(44100, 20);
    information.put(channels - 1, 3);
    information.put(15, 5);
    information.put(frames, 36);
    information.put(0, 64);
    information.put(0, 64);
    flac.insert(flac.end(), information.bytes().begin(), information.bytes().end());
    // VORBIS_COMMENT (little-endian lengths), the last metadata block.
    std::vector<std::byte> comment_block;
    put_le(comment_block, 8, 4);
    put_text(comment_block, "gfx test");
    put_le(comment_block, comments.size(), 4);
    for (const std::string_view comment : comments)
    {
        put_le(comment_block, comment.size(), 4);
        put_text(comment_block, comment);
    }
    flac.push_back(std::byte{0x84});
    put_le(flac, 0, 0);
    flac.push_back(static_cast<std::byte>((comment_block.size() >> 16U) & 0xFFU));
    flac.push_back(static_cast<std::byte>((comment_block.size() >> 8U) & 0xFFU));
    flac.push_back(static_cast<std::byte>(comment_block.size() & 0xFFU));
    flac.insert(flac.end(), comment_block.begin(), comment_block.end());
    // Frames: fixed-blocksize, the block size in 16 bits after the frame number, 44.1 kHz, independent channels, 16 bits.
    for (std::uint64_t first = 0, number = 0; first < frames; first += BLOCK, ++number)
    {
        const auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(BLOCK, frames - first));
        BitWriter frame;
        frame.put(0x3FFE, 14);
        frame.put(0, 1);
        frame.put(0, 1);
        frame.put(0b0111, 4);
        frame.put(0b1001, 4);
        frame.put(channels - 1, 4);
        frame.put(0b100, 3);
        frame.put(0, 1);
        // The frame number, UTF-8 coded (below 128 here).
        frame.put(number, 8);
        frame.put(count - 1, 16);
        frame.put(flac_crc(frame.bytes(), 8, 0x07), 8);
        for (std::uint32_t channel = 0; channel < channels; ++channel)
        {
            frame.put(0, 1);
            frame.put(0b000001, 6);
            frame.put(0, 1);
            for (std::uint32_t at = 0; at < count; ++at)
            {
                frame.put(static_cast<std::uint16_t>(samples[static_cast<std::size_t>((first + at) * channels + channel)]), 16);
            }
        }
        frame.align();
        const std::uint32_t crc = flac_crc(frame.bytes(), 16, 0x8005);
        frame.put(crc, 16);
        flac.insert(flac.end(), frame.bytes().begin(), frame.bytes().end());
    }
    return flac;
}

/// @p count silent MPEG-1 Layer III frames (128 kbit/s, 44.1 kHz, mono, no CRC; side information and main data zero).
auto
write_silent_mp3(std::uint32_t count) -> std::vector<std::byte>
{
    std::vector<std::byte> mp3;
    for (std::uint32_t frame = 0; frame < count; ++frame)
    {
        const std::array header{std::byte{0xFF}, std::byte{0xFB}, std::byte{0x90}, std::byte{0xC0}};
        mp3.insert(mp3.end(), header.begin(), header.end());
        mp3.resize(mp3.size() + 417 - 4, std::byte{0});
    }
    return mp3;
}

/// Ogg Vorbis of @p samples (through libvorbis).
auto
write_vorbis(std::span<const float> samples,
             std::uint32_t channels,
             std::uint32_t rate,
             std::vector<const char*> comments = {}) -> std::vector<std::byte>
{
    std::vector<std::byte> ogg;
    const int result = gfx_test_vorbis_encode(samples.data(), samples.size() / channels, channels, rate, 0.6F, comments.data(),
                                              static_cast<unsigned>(comments.size()), &ogg,
                                              [](void* context, const unsigned char* bytes, unsigned long long size)
                                              {
                                                  auto& output = *static_cast<std::vector<std::byte>*>(context);
                                                  const auto* first = reinterpret_cast<const std::byte*>(bytes);
                                                  output.insert(output.end(), first, first + size);
                                              });
    EXPECT_EQ(result, 0);
    return ogg;
}

/// @p samples cooked to Opus (through cook_audio).
auto
write_opus(std::span<const float> samples,
           std::uint32_t channels,
           std::uint32_t rate,
           std::vector<std::string> tags = {}) -> AudioAsset
{
    ImportedAudio sound{.channels = channels, .sample_rate = rate, .samples = {samples.begin(), samples.end()}, .tags = std::move(tags)};
    std::expected<AudioAsset, ImportError> cooked = cook_audio(sound, AudioCookSettings{.encoding = AudioEncoding::OPUS});
    EXPECT_TRUE(cooked) << (cooked ? std::string{} : cooked.error().message);
    return cooked ? std::move(*cooked) : AudioAsset{};
}

// ================================================================================================= Importing

TEST(AudioImportTest, WavFilesOfEveryLayoutAreReadWithTheirLoopsAndTags)
{
    const std::unique_ptr<AudioImporter> importer = make_dr_libs_audio_importer();
    const std::vector<float> stereo = sines(1000, 2, 22050);
    for (const unsigned bits : {8U, 16U, 24U, 32U})
    {
        SCOPED_TRACE(bits);
        const std::vector<std::byte> wav = write_wav(stereo, 2, 22050, bits, 100, 799, "Hum");
        EXPECT_EQ(importer->probe(wav, "x.bin"), ProbeResult::CERTAIN);
        const std::expected<ImportedAudio, ImportError> sound = importer->import({.bytes = wav, .path = "hum.wav"}, {}, {});
        ASSERT_TRUE(sound) << sound.error().message;
        EXPECT_EQ(sound->channels, 2U);
        EXPECT_EQ(sound->sample_rate, 22050U);
        ASSERT_EQ(sound->frames(), 1000U);
        // Each sample as the WAV stored it, read back by dr_wav's conversions (8 bits: x / 127.5 - 1, about a step off).
        const double step = bits == 8 ? 2.0 / 128 : bits == 16 ? 1.0 / 32768 : bits == 24 ? 1.0 / 8388608 : 0.0;
        for (std::size_t at = 0; at < stereo.size(); ++at)
        {
            ASSERT_NEAR(sound->samples[at], stereo[at], step * 0.51 + 1e-7) << at;
        }
        EXPECT_EQ(sound->loop_start, 100U);
        EXPECT_EQ(sound->loop_end, 800U) << "smpl stores the last frame";
        EXPECT_EQ(sound->tags, (std::vector<std::string>{"TITLE=Hum"}));
        EXPECT_FALSE(sound->stream_codec);
    }
    // Downmixed: the average of the channels.
    const std::vector<std::byte> wav = write_wav(stereo, 2, 22050, 32);
    const std::expected<ImportedAudio, ImportError> mono = importer->import({.bytes = wav, .path = "hum.wav"}, {.downmix = true}, {});
    ASSERT_TRUE(mono);
    EXPECT_EQ(mono->channels, 1U);
    EXPECT_FLOAT_EQ(mono->samples[10], (stereo[20] + stereo[21]) / 2.0F);
    // Longer than the limit: refused before decoding.
    const std::expected<ImportedAudio, ImportError> long_sound =
        importer->import({.bytes = wav, .path = "hum.wav"}, {}, ImportContext{.limits = {.maximum_audio_frames = 999}});
    ASSERT_FALSE(long_sound);
    EXPECT_EQ(long_sound.error().code, ImportErrorCode::LIMIT_EXCEEDED);
}

TEST(AudioImportTest, FlacFilesAreReadWithTheirCommentsAndLoopPoints)
{
    std::vector<std::int16_t> samples(2 * 3000);
    for (std::size_t at = 0; at < samples.size(); ++at)
    {
        samples[at] = static_cast<std::int16_t>((static_cast<int>(at) * 37 % 65536) - 32768);
    }
    const std::array<std::string_view, 3> comments{"ARTIST=gfx", "LOOPSTART=1000", "LOOPLENGTH=1500"};
    const std::vector<std::byte> flac = write_flac(samples, 2, comments);
    const std::unique_ptr<AudioImporter> importer = make_dr_libs_audio_importer();
    EXPECT_EQ(importer->probe(flac, "x"), ProbeResult::CERTAIN);
    const std::expected<ImportedAudio, ImportError> sound = importer->import({.bytes = flac, .path = "noise.flac"}, {}, {});
    ASSERT_TRUE(sound) << sound.error().message;
    EXPECT_EQ(sound->channels, 2U);
    EXPECT_EQ(sound->sample_rate, 44100U);
    ASSERT_EQ(sound->frames(), 3000U);
    for (std::size_t at = 0; at < samples.size(); ++at)
    {
        ASSERT_EQ(sound->samples[at], static_cast<float>(samples[at]) / 32768.0F) << at;
    }
    EXPECT_EQ(sound->tags, (std::vector<std::string>{"ARTIST=gfx", "LOOPSTART=1000", "LOOPLENGTH=1500"}));
    EXPECT_EQ(sound->loop_start, 1000U);
    EXPECT_EQ(sound->loop_end, 2500U);
    // A loop past the end is dropped with a warning.
    const std::array<std::string_view, 2> outside{"LOOPSTART=2000", "LOOPEND=9000"};
    Diagnostics diagnostics;
    const std::vector<std::byte> second = write_flac(samples, 2, outside);
    const std::expected<ImportedAudio, ImportError> dropped = importer->import({.bytes = second, .path = "noise.flac"}, {}, ImportContext{.diagnostics = &diagnostics});
    ASSERT_TRUE(dropped);
    EXPECT_FALSE(dropped->loop_end > dropped->loop_start);
    EXPECT_EQ(diagnostics.count(LogSeverity::WARNING), 1U);
}

TEST(AudioImportTest, Mp3FramesAreRead)
{
    const std::vector<std::byte> mp3 = write_silent_mp3(24);
    const std::unique_ptr<AudioImporter> importer = make_dr_libs_audio_importer();
    EXPECT_EQ(importer->probe(mp3, "quiet.mp3"), ProbeResult::POSSIBLE);
    EXPECT_EQ(importer->probe(mp3, "quiet.bin"), ProbeResult::NOT_THIS_FORMAT);
    const std::expected<ImportedAudio, ImportError> sound = importer->import({.bytes = mp3, .path = "quiet.mp3"}, {}, {});
    ASSERT_TRUE(sound) << sound.error().message;
    EXPECT_EQ(sound->channels, 1U);
    EXPECT_EQ(sound->sample_rate, 44100U);
    EXPECT_GE(sound->frames(), 20U * 1152U);
    EXPECT_EQ(sound->frames() % 1152U, 0U);
    EXPECT_TRUE(std::ranges::all_of(sound->samples, [](float sample) { return sample == 0.0F; }));
}

TEST(AudioImportTest, OggVorbisAndOpusStreamsAreReadAndKept)
{
    // Vorbis from libvorbis: close to the input, its comments' loop region, its stream kept.
    const std::vector<float> input = sines(24000, 2, 24000);
    const std::vector<std::byte> vorbis = write_vorbis(input, 2, 24000, {"LOOPSTART=6000", "LOOPEND=18000", "TITLE=Two tones"});
    const std::unique_ptr<AudioImporter> vorbis_importer = make_vorbis_audio_importer();
    EXPECT_EQ(vorbis_importer->probe(vorbis, "a.bin"), ProbeResult::CERTAIN);
    const std::expected<ImportedAudio, ImportError> decoded = vorbis_importer->import({.bytes = vorbis, .path = "tones.ogg"}, {}, {});
    ASSERT_TRUE(decoded) << decoded.error().message;
    EXPECT_EQ(decoded->channels, 2U);
    EXPECT_EQ(decoded->sample_rate, 24000U);
    ASSERT_EQ(decoded->frames(), 24000U);
    EXPECT_GT(snr(input, decoded->samples), 20.0);
    EXPECT_EQ(decoded->loop_start, 6000U);
    EXPECT_EQ(decoded->loop_end, 18000U);
    EXPECT_EQ(decoded->stream_codec, AudioCodec::VORBIS);
    EXPECT_EQ(decoded->stream, vorbis);
    EXPECT_NE(std::ranges::find(decoded->tags, "TITLE=Two tones"), decoded->tags.end());

    // Opus from the cooker: exactly what the cooked sound decodes to, 48 kHz.
    const AudioAsset cooked = write_opus(input, 2, 24000, {"TITLE=Cooked"});
    ASSERT_EQ(cooked.codec, AudioCodec::OPUS);
    const std::unique_ptr<AudioImporter> opus_importer = make_opus_audio_importer();
    EXPECT_EQ(opus_importer->probe(cooked.data, "a.ogg"), ProbeResult::CERTAIN);
    EXPECT_EQ(vorbis_importer->probe(cooked.data, "a.ogg"), ProbeResult::NOT_THIS_FORMAT);
    const std::expected<ImportedAudio, ImportError> opus = opus_importer->import({.bytes = cooked.data, .path = "cooked.opus"}, {}, {});
    ASSERT_TRUE(opus) << opus.error().message;
    EXPECT_EQ(opus->sample_rate, 48000U);
    EXPECT_EQ(opus->frames(), 48000U);
    EXPECT_EQ(opus->samples, *decode_audio(cooked));
    EXPECT_EQ(opus->stream_codec, AudioCodec::OPUS);
    EXPECT_EQ(opus->tags, (std::vector<std::string>{"TITLE=Cooked"}));

    // The registry picks each by its first packet.
    const ImporterRegistry registry = ImporterRegistry::with_builtins();
    EXPECT_EQ(registry.kind_of({.bytes = vorbis, .path = "x.ogg"}), ImportKind::AUDIO);
    EXPECT_TRUE(registry.import_audio({.bytes = cooked.data, .path = "x.ogg"}, {}, {}));
}

TEST(AudioImportTest, AudioImportersPassTheConformanceHarness)
{
    const std::vector<float> input = sines(4000, 2, 16000);
    std::vector<std::int16_t> pcm(input.size());
    std::ranges::transform(input, pcm.begin(), [](float sample) { return static_cast<std::int16_t>(sample * 30000.0F); });
    const std::array<std::string_view, 1> comments{"TITLE=x"};
    std::vector<std::pair<std::string, std::vector<std::byte>>> dr_corpus;
    dr_corpus.emplace_back("a.wav", write_wav(input, 2, 16000, 16, 10, 3000, "Title"));
    dr_corpus.emplace_back("b.wav", write_wav(input, 2, 16000, 32));
    dr_corpus.emplace_back("c.flac", write_flac(pcm, 2, comments));
    dr_corpus.emplace_back("d.mp3", write_silent_mp3(8));
    gfx::tests::check_conformance(*make_dr_libs_audio_importer(), std::span{dr_corpus}, AudioImportSettings{});

    std::vector<std::pair<std::string, std::vector<std::byte>>> vorbis_corpus;
    vorbis_corpus.emplace_back("a.ogg", write_vorbis(input, 2, 16000, {"LOOPSTART=5"}));
    gfx::tests::check_conformance(*make_vorbis_audio_importer(), std::span{vorbis_corpus}, AudioImportSettings{});

    std::vector<std::pair<std::string, std::vector<std::byte>>> opus_corpus;
    opus_corpus.emplace_back("a.opus", write_opus(input, 2, 16000).data);
    gfx::tests::check_conformance(*make_opus_audio_importer(), std::span{opus_corpus}, AudioImportSettings{});
}

// ================================================================================================= Cooking

TEST(AudioCookTest, TheResamplerKeepsTonesAndRemovesWhatTheNewRateCannotHold)
{
    // 1 kHz at 44.1 kHz to 48 kHz: the analytic sine at 48 kHz (away from the edges).
    const std::vector<float> tone = sines(44100, 1, 44100, 1000.0, 0.8);
    const std::vector<float> up = resample_audio(tone, 1, 44100, 48000);
    ASSERT_EQ(up.size(), 48000U);
    const std::vector<float> expected = sines(48000, 1, 48000, 1000.0, 0.8);
    EXPECT_GT(snr(expected, up, 64), 70.0);
    // Down to 22.05 kHz: 1 kHz kept, 15 kHz (above the new Nyquist frequency) removed.
    const std::vector<float> down = resample_audio(tone, 1, 44100, 22050);
    EXPECT_GT(snr(sines(22050, 1, 22050, 1000.0, 0.8), down, 64), 70.0);
    const std::vector<float> high = sines(44100, 1, 44100, 15000.0, 0.8);
    const std::vector<float> removed = resample_audio(high, 1, 44100, 22050);
    const float peak = std::ranges::max(std::span{removed}.subspan(64, removed.size() - 128), {}, [](float sample) { return std::abs(sample); });
    EXPECT_LT(std::abs(peak), 1e-3F);
    // Stereo at an awkward ratio, the same on eight threads.
    const std::vector<float> stereo = sines(30011, 2, 37000);
    ThreadJobScheduler scheduler{8};
    EXPECT_EQ(resample_audio(stereo, 2, 37000, 48000, &scheduler), resample_audio(stereo, 2, 37000, 48000));
    EXPECT_EQ(resample_audio(stereo, 2, 37000, 48000).size(), 2U * 38933U);
}

TEST(AudioCookTest, SoundsCookToPcmOpusOrTheirStream)
{
    // PCM16: rounded to the nearest step, clamped.
    ImportedAudio levels{.channels = 1, .sample_rate = 8000, .samples = {0.0F, 0.5F, -0.5F, 1.0F, -1.0F, 1.5F, -1.5F, 1.0F / 65536.0F}};
    const std::expected<AudioAsset, ImportError> pcm = cook_audio(levels, AudioCookSettings{.encoding = AudioEncoding::PCM16});
    ASSERT_TRUE(pcm);
    EXPECT_EQ(pcm->codec, AudioCodec::PCM16);
    const std::array<float, 8> expected{0.0F, 0.5F, -0.5F, 32767.0F / 32768.0F, -1.0F, 32767.0F / 32768.0F, -1.0F, 1.0F / 32768.0F};
    for (std::uint64_t frame = 0; frame < 8; ++frame)
    {
        EXPECT_EQ(pcm->sample(frame, 0), expected[frame]) << frame;
    }

    // AUTOMATIC: short as PCM16; long as Opus (a WAV) or kept (a Vorbis stream).
    const std::vector<float> seconds = sines(48000 * 6, 2, 48000);
    ImportedAudio long_sound{.channels = 2, .sample_rate = 48000, .samples = seconds};
    EXPECT_EQ(cook_audio(ImportedAudio{.channels = 2, .sample_rate = 48000, .samples = sines(4800, 2, 48000)}, {})->codec, AudioCodec::PCM16);
    const std::expected<AudioAsset, ImportError> opus = cook_audio(long_sound, {});
    ASSERT_TRUE(opus);
    EXPECT_EQ(opus->codec, AudioCodec::OPUS);
    EXPECT_EQ(opus->frames, seconds.size() / 2);
    EXPECT_GT(snr(seconds, *decode_audio(*opus)), 15.0);
    EXPECT_EQ(*cook_audio(long_sound, {}), *opus) << "deterministic";
    EXPECT_LT(opus->data.size(), seconds.size()) << "about 16 KB a second";
    ImportedAudio kept = long_sound;
    kept.stream_codec = AudioCodec::VORBIS;
    kept.stream = write_vorbis(seconds, 2, 48000);
    const std::expected<AudioAsset, ImportError> keep = cook_audio(kept, {});
    ASSERT_TRUE(keep);
    EXPECT_EQ(keep->codec, AudioCodec::VORBIS);
    EXPECT_EQ(keep->data, kept.stream);
    const std::expected<AudioAsset, ImportError> refused = cook_audio(long_sound, AudioCookSettings{.encoding = AudioEncoding::KEEP});
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, ImportErrorCode::INVALID_CONTENT);

    // Opus from 22.05 kHz with a loop region: resampled, the region scaled; 5.1 in surround streams.
    ImportedAudio looped{.channels = 1, .sample_rate = 22050, .samples = sines(22050, 1, 22050), .loop_start = 2205, .loop_end = 11025};
    const std::expected<AudioAsset, ImportError> scaled = cook_audio(looped, AudioCookSettings{.encoding = AudioEncoding::OPUS});
    ASSERT_TRUE(scaled);
    EXPECT_EQ(scaled->frames, 48000U);
    EXPECT_EQ(scaled->loop_start, 4800U);
    EXPECT_EQ(scaled->loop_end, 24000U);
    const std::vector<float> surround = sines(9600, 6, 48000);
    const std::expected<AudioAsset, ImportError> six = cook_audio(ImportedAudio{.channels = 6, .sample_rate = 48000, .samples = surround},
                                                                  AudioCookSettings{.encoding = AudioEncoding::OPUS, .bitrate = 384000});
    ASSERT_TRUE(six) << six.error().message;
    EXPECT_EQ(six->channels, 6U);
    const std::expected<std::vector<float>, AssetError> six_decoded = decode_audio(*six);
    ASSERT_TRUE(six_decoded);
    ASSERT_EQ(six_decoded->size(), surround.size());
    // Each channel but the low-frequency one (Vorbis order: the sixth, coded with a narrow band) close to its input.
    for (std::uint32_t channel = 0; channel < 6; ++channel)
    {
        if (channel == 5)
        {
            continue;
        }
        std::vector<float> expected_channel;
        std::vector<float> decoded_channel;
        for (std::size_t frame = 0; frame < 9600; ++frame)
        {
            expected_channel.push_back(surround[frame * 6 + channel]);
            decoded_channel.push_back((*six_decoded)[frame * 6 + channel]);
        }
        EXPECT_GT(snr(expected_channel, decoded_channel), 10.0) << "channel " << channel;
    }
}

// ================================================================================================= The cooked format

TEST(AudioAssetTest, SoundsRoundTripAndDamagedOnesAreRefused)
{
    const std::vector<float> samples = sines(12000, 2, 48000);
    std::vector<AudioAsset> sounds;
    ImportedAudio imported{.channels = 2, .sample_rate = 48000, .samples = samples, .loop_start = 100, .loop_end = 9000};
    sounds.push_back(*cook_audio(imported, AudioCookSettings{.encoding = AudioEncoding::PCM16}));
    sounds.push_back(*cook_audio(imported, AudioCookSettings{.encoding = AudioEncoding::OPUS}));
    imported.stream_codec = AudioCodec::VORBIS;
    imported.stream = write_vorbis(samples, 2, 48000);
    sounds.push_back(*cook_audio(imported, AudioCookSettings{.encoding = AudioEncoding::KEEP}));
    for (const AudioAsset& sound : sounds)
    {
        SCOPED_TRACE(to_string(sound.codec));
        const std::expected<std::vector<std::byte>, AssetError> bytes = write_audio(sound);
        ASSERT_TRUE(bytes);
        const std::expected<AudioAsset, AssetError> read = AudioAsset::decode({.bytes = *bytes});
        ASSERT_TRUE(read) << read.error().message;
        EXPECT_EQ(read->codec, sound.codec);
        EXPECT_EQ(read->frames, sound.frames);
        EXPECT_EQ(read->loop_start, sound.loop_start);
        EXPECT_EQ(read->loop_end, sound.loop_end);
        EXPECT_EQ(read->data, sound.data);
        // Truncated or mutated: refused, or read and decoded (to an error or to samples), never a crash.
        for (std::size_t length = 0; length < bytes->size(); length += std::max<std::size_t>(1, bytes->size() / 61))
        {
            EXPECT_FALSE(AudioAsset::decode({.bytes = std::span{*bytes}.first(length)})) << length;
        }
        std::mt19937 random{static_cast<std::uint32_t>(sound.codec) + 3};
        for (int mutation = 0; mutation < 400; ++mutation)
        {
            std::vector<std::byte> damaged = *bytes;
            damaged[random() % damaged.size()] = static_cast<std::byte>(random() & 0xFFU);
            const std::expected<AudioAsset, AssetError> result = AudioAsset::decode({.bytes = damaged});
            if (result)
            {
                (void)decode_audio(*result);
            }
        }
    }
    AudioAsset wrong = sounds[0];
    wrong.data.pop_back();
    EXPECT_FALSE(write_audio(wrong));
    wrong = sounds[0];
    wrong.loop_end = wrong.frames + 1;
    EXPECT_FALSE(write_audio(wrong));
}

// ================================================================================================= Streams

/// A consumer that keeps every frame it receives.
class Recorder final : public AudioStreamConsumer
{
public:
    void consume(std::span<const float> frames,
                 AudioStreamFormat format) noexcept override
    {
        m_format = format;
        m_samples.insert(m_samples.end(), frames.begin(), frames.end());
    }

    [[nodiscard]] auto samples() const -> const std::vector<float>&
    {
        return m_samples;
    }

    [[nodiscard]] auto format() const -> AudioStreamFormat
    {
        return m_format;
    }

private:
    std::vector<float> m_samples{};
    AudioStreamFormat m_format{};
};

/// Waits until @p stream holds at least @p frames frames (or has nothing more coming).
void
wait_for_frames(const AudioStream& stream,
                std::uint64_t frames)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{30};
    while (stream.buffered_frames() < frames && stream.state() == AudioStreamState::PLAYING && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
}

/// The sounds the stream tests play: PCM16 at 22.05 kHz, Opus and Vorbis at 48 kHz, each with a loop region.
auto
stream_sounds() -> std::vector<AudioAsset>
{
    std::vector<AudioAsset> sounds;
    ImportedAudio pcm{.channels = 2, .sample_rate = 22050, .samples = sines(22050, 2, 22050), .loop_start = 5000, .loop_end = 12000};
    sounds.push_back(*cook_audio(pcm, AudioCookSettings{.encoding = AudioEncoding::PCM16}));
    ImportedAudio opus{.channels = 2, .sample_rate = 48000, .samples = sines(48000, 2, 48000), .loop_start = 10000, .loop_end = 30000};
    sounds.push_back(*cook_audio(opus, AudioCookSettings{.encoding = AudioEncoding::OPUS}));
    opus.stream_codec = AudioCodec::VORBIS;
    opus.stream = write_vorbis(opus.samples, 2, 48000);
    sounds.push_back(*cook_audio(opus, AudioCookSettings{.encoding = AudioEncoding::KEEP}));
    return sounds;
}

TEST(AudioStreamTest, StreamsDeliverExactlyWhatTheirSoundDecodesTo)
{
    AudioStreamer streamer;
    std::mt19937 random{7};
    for (const AudioAsset& sound : stream_sounds())
    {
        SCOPED_TRACE(to_string(sound.codec));
        const std::vector<float> whole = *decode_audio(sound);
        std::expected<std::unique_ptr<AudioStream>, AssetError> stream = streamer.open(sound);
        ASSERT_TRUE(stream);
        EXPECT_GE((*stream)->capacity_frames(), std::uint64_t{sound.sample_rate} / 4) << "at least 250 ms";
        EXPECT_EQ((*stream)->format().channels, sound.channels);
        Recorder recorder;
        std::uint64_t delivered = 0;
        while (delivered < sound.frames)
        {
            // Pieces of any size, each read once the ring holds it: no underrun.
            const std::uint64_t piece = std::min<std::uint64_t>(1 + random() % 5000, sound.frames - delivered);
            wait_for_frames(**stream, piece);
            const AudioPullResult result = (*stream)->pull(recorder, piece);
            ASSERT_FALSE(result.underrun);
            ASSERT_EQ(result.frames, piece);
            delivered += piece;
        }
        EXPECT_EQ(recorder.samples(), whole);
        EXPECT_EQ(recorder.format().sample_rate, sound.sample_rate);
        // The end: silence, no underrun, ENDED.
        const AudioPullResult after = (*stream)->pull(recorder, 100);
        EXPECT_EQ(after.frames, 0U);
        EXPECT_EQ(after.silence, 100U);
        EXPECT_FALSE(after.underrun);
        EXPECT_EQ((*stream)->state(), AudioStreamState::ENDED);
        const AudioStreamStatistics statistics = (*stream)->statistics();
        EXPECT_EQ(statistics.frames_delivered, sound.frames);
        EXPECT_EQ(statistics.underruns, 0U);
    }
}

TEST(AudioStreamTest, LoopingStreamsRepeatTheLoopRegion)
{
    AudioStreamer streamer;
    for (const AudioAsset& sound : stream_sounds())
    {
        SCOPED_TRACE(to_string(sound.codec));
        const std::vector<float> whole = *decode_audio(sound);
        const std::size_t channels = sound.channels;
        std::vector<float> expected(whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(sound.loop_end * channels));
        for (int pass = 0; pass < 3; ++pass)
        {
            expected.insert(expected.end(), whole.begin() + static_cast<std::ptrdiff_t>(sound.loop_start * channels),
                            whole.begin() + static_cast<std::ptrdiff_t>(sound.loop_end * channels));
        }
        std::expected<std::unique_ptr<AudioStream>, AssetError> stream = streamer.open(sound, {.loop = true});
        ASSERT_TRUE(stream);
        Recorder recorder;
        const std::uint64_t frames = expected.size() / channels;
        for (std::uint64_t delivered = 0; delivered < frames;)
        {
            const std::uint64_t piece = std::min<std::uint64_t>(1500, frames - delivered);
            wait_for_frames(**stream, piece);
            ASSERT_FALSE((*stream)->pull(recorder, piece).underrun);
            delivered += piece;
        }
        // Every codec seeks to the exact frame: the repeats are the region's samples (PCM16 bit for bit; Opus and Vorbis decode
        // again from a pre-roll, within their quantization: measured 36.5 dB for Opus).
        ASSERT_EQ(recorder.samples().size(), expected.size());
        if (sound.codec == AudioCodec::PCM16)
        {
            EXPECT_EQ(recorder.samples(), expected);
        }
        else
        {
            EXPECT_GT(snr(expected, recorder.samples()), 30.0);
        }
        EXPECT_EQ((*stream)->state(), AudioStreamState::PLAYING);
    }
}

TEST(AudioStreamTest, UnderrunsAreCountedWhileDecodingFallsBehind)
{
    // The ring filled, then decoding paused: the consumer drains it, the rest is silence and an underrun; resumed, the audio
    // goes on from where it stopped.
    const AudioAsset sound = stream_sounds()[1];
    const std::vector<float> whole = *decode_audio(sound);
    AudioStreamer streamer;
    std::expected<std::unique_ptr<AudioStream>, AssetError> stream = streamer.open(sound);
    ASSERT_TRUE(stream);
    AudioStream& playing = **stream;
    wait_for_frames(playing, playing.capacity_frames());
    streamer.set_paused(true);
    const std::uint64_t buffered = playing.buffered_frames();
    ASSERT_EQ(buffered, playing.capacity_frames());
    Recorder recorder;
    const AudioPullResult starved = playing.pull(recorder, buffered + 500);
    EXPECT_TRUE(starved.underrun);
    EXPECT_EQ(starved.frames, buffered);
    EXPECT_EQ(starved.silence, 500U);
    EXPECT_EQ(playing.statistics().underruns, 1U);
    EXPECT_TRUE(std::ranges::all_of(std::span{recorder.samples()}.last(500 * 2), [](float sample) { return sample == 0.0F; }));
    streamer.set_paused(false);
    wait_for_frames(playing, 4000);
    Recorder after;
    ASSERT_FALSE(playing.pull(after, 4000).underrun);
    const auto resumed = static_cast<std::ptrdiff_t>(buffered * 2);
    EXPECT_TRUE(std::ranges::equal(after.samples(), std::span{whole}.subspan(static_cast<std::size_t>(resumed), 8000)));
    EXPECT_EQ(playing.statistics().underruns, 1U);
}

TEST(AudioStreamTest, ARealTimeConsumerHearsNoUnderruns)
{
    // A consumer pulling 5 ms every 5 ms for a second, as an output device would, from four streams at once (rings of a
    // second: the test shares the machine with the whole suite).
    const std::vector<AudioAsset> sounds = stream_sounds();
    AudioStreamer streamer{AudioStreamerDescription{.ring_milliseconds = 1000}};
    std::vector<std::unique_ptr<AudioStream>> streams;
    for (int copy = 0; copy < 2; ++copy)
    {
        streams.push_back(*streamer.open(sounds[1], {.loop = true}));
        streams.push_back(*streamer.open(sounds[2], {.loop = true}));
    }
    for (const auto& stream : streams)
    {
        wait_for_frames(*stream, stream->capacity_frames());
    }
    std::vector<Recorder> recorders(streams.size());
    const auto start = std::chrono::steady_clock::now();
    for (int tick = 1; tick <= 200; ++tick)
    {
        for (std::size_t index = 0; index < streams.size(); ++index)
        {
            streams[index]->pull(recorders[index], 240);
        }
        std::this_thread::sleep_until(start + std::chrono::milliseconds{5 * tick});
    }
    for (const auto& stream : streams)
    {
        EXPECT_EQ(stream->statistics().underruns, 0U);
        EXPECT_EQ(stream->statistics().frames_delivered, 200U * 240U);
    }
    EXPECT_EQ(streamer.stream_count(), 4U);
}

TEST(AudioStreamTest, DamagedDataFailsTheStreamAndManyStreamsCloseWhileDecoding)
{
    // An Opus sound whose later pages are damaged (its header pages and the last one intact, so it opens): it plays what decodes,
    // then DECODE_FAILED with silence (no underruns after that).
    AudioAsset damaged = stream_sounds()[1];
    for (std::size_t at = damaged.data.size() / 3; at < damaged.data.size() * 2 / 3; at += 7)
    {
        damaged.data[at] ^= std::byte{0x55};
    }
    AudioStreamer streamer;
    std::expected<std::unique_ptr<AudioStream>, AssetError> stream = streamer.open(damaged);
    if (stream)
    {
        Recorder recorder;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{30};
        while ((*stream)->state() == AudioStreamState::PLAYING && std::chrono::steady_clock::now() < deadline)
        {
            wait_for_frames(**stream, 1000);
            (*stream)->pull(recorder, (*stream)->buffered_frames());
        }
        EXPECT_NE((*stream)->state(), AudioStreamState::PLAYING);
        const std::uint64_t underruns = (*stream)->statistics().underruns;
        EXPECT_EQ((*stream)->pull(recorder, 100).silence, 100U);
        EXPECT_EQ((*stream)->statistics().underruns, underruns);
    }

    // Sixteen streams opened and closed in a shuffled order while the thread decodes them.
    const std::vector<AudioAsset> sounds = stream_sounds();
    std::vector<std::unique_ptr<AudioStream>> many;
    for (int index = 0; index < 16; ++index)
    {
        many.push_back(*streamer.open(sounds[static_cast<std::size_t>(index) % sounds.size()], {.loop = index % 2 == 0, .start_frame = 100}));
    }
    EXPECT_EQ(streamer.stream_count(), 16U + (stream ? 1U : 0U));
    std::mt19937 random{3};
    std::ranges::shuffle(many, random);
    while (!many.empty())
    {
        many.pop_back();
        std::this_thread::yield();
    }
    EXPECT_EQ(streamer.stream_count(), stream ? 1U : 0U);
    const std::expected<std::unique_ptr<AudioStream>, AssetError> past = streamer.open(sounds[0], {.start_frame = sounds[0].frames + 1});
    ASSERT_FALSE(past);
    EXPECT_EQ(past.error().code, AssetErrorCode::LIMIT_EXCEEDED);
}

// ================================================================================================= Cooker and manager

TEST(AudioCookTest, SoundsCookIntoPacksAndPlayAfterTheManagerLoadsThem)
{
    // A short WAV (PCM16) and a long one forced to Opus by its sidecar, cooked into a pack, loaded, streamed.
    const ScratchDirectory directory{test_name()};
    const std::vector<float> beep = sines(4410, 1, 44100);
    const std::vector<float> music = sines(44100 * 3, 2, 44100, 220.0);
    gfx::tests::write_file(directory.file("beep.wav"), write_wav(beep, 1, 44100, 16));
    gfx::tests::write_file(directory.file("music.wav"), write_wav(music, 2, 44100, 16, 44100, 88199));
    AssetMeta beep_meta{.guid = generate_asset_guid()};
    AssetMeta music_meta{.guid = generate_asset_guid()};
    music_meta.audio_cook.encoding = AudioEncoding::OPUS;
    music_meta.audio_cook.bitrate = 96000;
    gfx::tests::write_file(directory.file("beep.wav.meta"), text_bytes(format_meta(beep_meta)));
    gfx::tests::write_file(directory.file("music.wav.meta"), text_bytes(format_meta(music_meta)));
    const std::expected<AssetMeta, ImportError> parsed = parse_meta(format_meta(music_meta));
    ASSERT_TRUE(parsed);
    EXPECT_EQ(*parsed, music_meta) << format_meta(music_meta);
    AssetCooker cooker{CookerDescription{.root = directory.file("")}};
    std::vector<CookedAsset> cooked;
    for (const std::string_view name : {"beep.wav", "music.wav"})
    {
        std::expected<std::vector<CookedAsset>, ImportError> assets = cooker.cook(directory.file(name));
        ASSERT_TRUE(assets) << assets.error().message;
        std::ranges::move(*assets, std::back_inserter(cooked));
    }
    ASSERT_TRUE(write_asset_pack(cooked, directory.file("sounds.gfxpack")));

    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    ASSERT_TRUE(filesystem.mount({.path = directory.file("sounds.gfxpack"), .unbuffered = false}));
    PackAssetSource packs{filesystem};
    AssetManager manager{AssetManagerDescription{.source = &packs}};
    manager.register_type<AudioAsset>();
    AssetReference<AudioAsset> short_sound = manager.request<AudioAsset>(beep_meta.guid);
    AssetReference<AudioAsset> long_sound = manager.request<AudioAsset>(music_meta.guid);
    std::uint64_t frame = 0;
    while (manager.statistics().ready < 2 && frame < 100000)
    {
        manager.pump(++frame);
    }
    ASSERT_EQ(manager.state(short_sound), AssetState::READY) << manager.error(short_sound).message;
    ASSERT_EQ(manager.state(long_sound), AssetState::READY) << manager.error(long_sound).message;
    const AudioAsset& pcm = manager.get(short_sound);
    EXPECT_EQ(pcm.codec, AudioCodec::PCM16);
    EXPECT_EQ(pcm.frames, 4410U);
    const AudioAsset& opus = manager.get(long_sound);
    EXPECT_EQ(opus.codec, AudioCodec::OPUS);
    EXPECT_EQ(opus.frames, 48000U * 3);
    EXPECT_EQ(opus.loop_start, 48000U);
    EXPECT_EQ(opus.loop_end, 96000U);
    AudioStreamer streamer;
    std::expected<std::unique_ptr<AudioStream>, AssetError> stream = streamer.open(opus);
    ASSERT_TRUE(stream);
    Recorder recorder;
    wait_for_frames(**stream, 4800);
    EXPECT_EQ((*stream)->pull(recorder, 4800).frames, 4800U);
}

} // namespace
