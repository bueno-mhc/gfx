// audio.dr_libs (WAV, FLAC, MP3 through dr_libs_codec.cpp), audio.stb_vorbis and audio.opus (Ogg Vorbis and Ogg Opus through
// the runtime's decoders, types/audio_codec.cpp): samples as floats, loop regions and comments, Ogg streams kept.
module;

#include "../types/audio_codec.hpp"
#include "dr_libs_codec.hpp"

module gfx.assets.import;

import std;
import gfx.core.types;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

constexpr std::array<std::string_view, 5> DR_LIBS_EXTENSIONS{".wav", ".wave", ".flac", ".mp3", ".rf64"};
constexpr std::array<MagicBytes, 3> DR_LIBS_MAGICS{
    MagicBytes{.offset = 8, .bytes = std::string_view{"WAVE", 4}},
    MagicBytes{.offset = 0, .bytes = std::string_view{"fLaC", 4}},
    MagicBytes{.offset = 0, .bytes = std::string_view{"ID3", 3}},
};
constexpr ImporterInformation DR_LIBS_INFORMATION{
    .identifier = "audio.dr_libs",
    .kind = ImportKind::AUDIO,
    .version = Version{.major = 1, .minor = 0, .patch = 0},
    .library = "dr_libs",
    .library_version = "dr_wav 0.14.6, dr_flac 0.13.4, dr_mp3 0.7.4",
    .license = "Unlicense OR MIT-0",
    .extensions = DR_LIBS_EXTENSIONS,
    .magics = DR_LIBS_MAGICS,
    .capabilities = ImporterCapability::THREAD_SAFE | ImporterCapability::CANCELLATION,
};

constexpr std::array<std::string_view, 2> VORBIS_EXTENSIONS{".ogg", ".oga"};
constexpr std::array<MagicBytes, 1> VORBIS_MAGICS{
    MagicBytes{.offset = 28, .bytes = std::string_view{"\x01vorbis", 7}},
};
constexpr ImporterInformation VORBIS_INFORMATION{
    .identifier = "audio.stb_vorbis",
    .kind = ImportKind::AUDIO,
    .version = Version{.major = 1, .minor = 0, .patch = 0},
    .library = "stb_vorbis",
    .library_version = "1.22",
    .license = "MIT OR Unlicense",
    .extensions = VORBIS_EXTENSIONS,
    .magics = VORBIS_MAGICS,
    .capabilities = ImporterCapability::THREAD_SAFE | ImporterCapability::CANCELLATION,
};

constexpr std::array<std::string_view, 2> OPUS_EXTENSIONS{".opus", ".ogg"};
constexpr std::array<MagicBytes, 1> OPUS_MAGICS{
    MagicBytes{.offset = 28, .bytes = std::string_view{"OpusHead", 8}},
};
constexpr ImporterInformation OPUS_INFORMATION{
    .identifier = "audio.opus",
    .kind = ImportKind::AUDIO,
    .version = Version{.major = 1, .minor = 0, .patch = 0},
    .library = "opusfile",
    .library_version = "0.12 (libopus 1.6.1, libogg 1.3.6)",
    .license = "BSD-3-Clause",
    .extensions = OPUS_EXTENSIONS,
    .magics = OPUS_MAGICS,
    .capabilities = ImporterCapability::THREAD_SAFE | ImporterCapability::CANCELLATION,
};

/// Frames decoded between checks for cancellation (Ogg streams).
constexpr std::uint64_t OGG_CHUNK_FRAMES = 1ULL << 16U;

/// Whether @p bytes hold @p text at @p offset.
[[nodiscard]] auto
has_bytes(std::span<const std::byte> bytes,
          std::size_t offset,
          std::string_view text) noexcept -> bool
{
    return bytes.size() >= offset + text.size() && std::memcmp(bytes.data() + offset, text.data(), text.size()) == 0;
}

/// Whether @p bytes start an Ogg page whose first packet starts with @p signature.
[[nodiscard]] auto
ogg_packet_starts(std::span<const std::byte> bytes,
                  std::string_view signature) noexcept -> bool
{
    if (bytes.size() < 27 || !has_bytes(bytes, 0, "OggS"))
    {
        return false;
    }
    return has_bytes(bytes, 27 + std::to_integer<std::size_t>(bytes[26]), signature);
}

/// The value of comment @p tag when its key is @p key (upper case; the tag's compared ignoring case), as a whole number.
[[nodiscard]] auto
comment_number(std::string_view tag,
               std::string_view key) noexcept -> std::optional<std::uint64_t>
{
    if (tag.size() <= key.size() || tag[key.size()] != '='
        || !std::ranges::equal(tag.substr(0, key.size()), key, [](char a, char b) { return std::toupper(static_cast<unsigned char>(a)) == b; }))
    {
        return std::nullopt;
    }
    const std::string_view value = tag.substr(key.size() + 1);
    std::uint64_t number = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
    if (error != std::errc{} || end != value.data() + value.size())
    {
        return std::nullopt;
    }
    return number;
}

/// What every audio importer does after decoding: the loop region (the container's when it had one, else from LOOPSTART with
/// LOOPEND or LOOPLENGTH comments; dropped with a warning when it is not within the sound), then the downmix.
void
finish(ImportedAudio& sound,
       const AudioImportSettings& settings,
       const ImportContext& context,
       std::string_view path)
{
    const std::uint64_t frames = sound.frames();
    if (sound.loop_end <= sound.loop_start)
    {
        std::optional<std::uint64_t> start{};
        std::optional<std::uint64_t> end{};
        for (const std::string& tag : sound.tags)
        {
            start = start ? start : comment_number(tag, "LOOPSTART");
            end = end ? end : comment_number(tag, "LOOPEND");
            if (const std::optional<std::uint64_t> length = comment_number(tag, "LOOPLENGTH"); length && !end)
            {
                end = start ? std::optional{*start + *length} : std::nullopt;
            }
        }
        if (start)
        {
            sound.loop_start = *start;
            sound.loop_end = end.value_or(frames);
        }
    }
    if ((sound.loop_end > sound.loop_start || sound.loop_start != 0) && (sound.loop_end > frames || sound.loop_start >= sound.loop_end))
    {
        context.warn(std::format("'{}': a loop region [{}, {}) outside the sound's {} frames (dropped)", path, sound.loop_start, sound.loop_end, frames));
        sound.loop_start = 0;
        sound.loop_end = 0;
    }
    if (settings.downmix && sound.channels > 1)
    {
        // Every channel mixed into one (the average); the source's stream no longer matches.
        std::vector<float> mono(static_cast<std::size_t>(frames));
        for (std::uint64_t frame = 0; frame < frames; ++frame)
        {
            float sum = 0.0F;
            for (std::uint32_t channel = 0; channel < sound.channels; ++channel)
            {
                sum += sound.samples[static_cast<std::size_t>(frame * sound.channels + channel)];
            }
            mono[static_cast<std::size_t>(frame)] = sum / static_cast<float>(sound.channels);
        }
        sound.samples = std::move(mono);
        sound.channels = 1;
        sound.stream_codec.reset();
        sound.stream.clear();
    }
}

/// The importer's common checks before decoding.
[[nodiscard]] auto
check_source(const ByteSource& source,
             const ImportContext& context) -> std::optional<ImportError>
{
    if (context.cancelled())
    {
        return ImportError{.code = ImportErrorCode::CANCELLED, .message = "cancelled", .path = source.path};
    }
    if (source.bytes.size() > context.limits.maximum_bytes)
    {
        return ImportError{.code = ImportErrorCode::LIMIT_EXCEEDED,
                           .message = std::format("{} bytes, more than the limit of {}", source.bytes.size(), context.limits.maximum_bytes),
                           .path = source.path};
    }
    return std::nullopt;
}

/// What dr_libs_codec.cpp reports to.
struct DrLibsReceiver
{
    ImportedAudio sound{};
    const ImportContext* context = nullptr;
    bool out_of_memory = false;

    static auto begin(void* self,
                      unsigned channels,
                      unsigned sample_rate,
                      unsigned long long /*frames*/) -> int
    {
        auto& receiver = *static_cast<DrLibsReceiver*>(self);
        receiver.sound.channels = channels;
        receiver.sound.sample_rate = sample_rate;
        return 0;
    }

    static auto deliver(void* self,
                        const float* samples,
                        unsigned long long frames) -> int
    {
        auto& receiver = *static_cast<DrLibsReceiver*>(self);
        try
        {
            receiver.sound.samples.insert(receiver.sound.samples.end(), samples, samples + frames * receiver.sound.channels);
            return 0;
        }
        catch (const std::bad_alloc&)
        {
            receiver.out_of_memory = true;
            return 1;
        }
    }

    static void loop(void* self,
                     unsigned long long start,
                     unsigned long long end)
    {
        auto& receiver = *static_cast<DrLibsReceiver*>(self);
        receiver.sound.loop_start = start;
        receiver.sound.loop_end = end;
    }

    static void comment(void* self,
                        const char* text,
                        unsigned long long length)
    {
        static_cast<DrLibsReceiver*>(self)->sound.tags.emplace_back(text, static_cast<std::size_t>(length));
    }

    static auto keep_going(void* self) -> int
    {
        return static_cast<DrLibsReceiver*>(self)->context->cancelled() ? 0 : 1;
    }
};

/// Reads WAV, FLAC and MP3.
class DrLibsAudioImporter final : public AudioImporter
{
public:
    [[nodiscard]] auto information() const noexcept -> const ImporterInformation& override
    {
        return DR_LIBS_INFORMATION;
    }

    [[nodiscard]] auto probe(std::span<const std::byte> head,
                             std::string_view path) const noexcept -> ProbeResult override
    {
        // WAV, FLAC and tagged MP3 by their signatures; an untagged .mp3 by a frame's sync word.
        const ProbeResult result = probe_by_information(DR_LIBS_INFORMATION, head, path);
        if (result != ProbeResult::POSSIBLE)
        {
            return result;
        }
        const bool sync = head.size() >= 2 && head[0] == std::byte{0xFF} && (std::to_integer<unsigned>(head[1]) & 0xE0U) == 0xE0U;
        return path_extension(path) == ".mp3" && sync ? ProbeResult::POSSIBLE : ProbeResult::NOT_THIS_FORMAT;
    }

    [[nodiscard]] auto import(const ByteSource& source,
                              const AudioImportSettings& settings,
                              const ImportContext& context) const noexcept -> std::expected<ImportedAudio, ImportError> override
    {
        try
        {
            return read(source, settings, context);
        }
        catch (const std::bad_alloc&)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, "no memory for the sound", source.path);
        }
        catch (...)
        {
            return import_failure(ImportErrorCode::INTERNAL, "the sound could not be imported", source.path);
        }
    }

private:
    [[nodiscard]] static auto read(const ByteSource& source,
                                   const AudioImportSettings& settings,
                                   const ImportContext& context) -> std::expected<ImportedAudio, ImportError>
    {
        if (const std::optional<ImportError> refused = check_source(source, context))
        {
            return std::unexpected(*refused);
        }
        const int format = has_bytes(source.bytes, 8, "WAVE") ? GFX_DR_WAV : has_bytes(source.bytes, 0, "fLaC") ? GFX_DR_FLAC : GFX_DR_MP3;
        DrLibsReceiver receiver{.context = &context};
        const gfx_dr_callbacks callbacks{.context = &receiver,
                                         .begin = &DrLibsReceiver::begin,
                                         .deliver = &DrLibsReceiver::deliver,
                                         .loop = &DrLibsReceiver::loop,
                                         .comment = &DrLibsReceiver::comment,
                                         .keep_going = &DrLibsReceiver::keep_going};
        const int result = gfx_dr_decode(format, reinterpret_cast<const unsigned char*>(source.bytes.data()), source.bytes.size(),
                                         context.limits.maximum_audio_frames, &callbacks);
        switch (result)
        {
            case GFX_DR_SUCCESS:
                break;
            case GFX_DR_NOT_THIS_FORMAT:
            {
                const bool certain = probe_by_information(DR_LIBS_INFORMATION, source.bytes, source.path) == ProbeResult::CERTAIN;
                return import_failure(certain ? ImportErrorCode::CORRUPT : ImportErrorCode::NOT_THIS_FORMAT, "dr_libs does not read it", source.path);
            }
            case GFX_DR_CORRUPT:
                return import_failure(ImportErrorCode::CORRUPT, "the sound ends or breaks before its declared length", source.path);
            case GFX_DR_TOO_LONG:
                return import_failure(ImportErrorCode::LIMIT_EXCEEDED, std::format("more than {} frames", context.limits.maximum_audio_frames), source.path);
            case GFX_DR_UNSUPPORTED:
                return import_failure(ImportErrorCode::UNSUPPORTED, "a FLAC stream without its length, or more than 8 channels", source.path);
            case GFX_DR_CANCELLED:
                return import_failure(ImportErrorCode::CANCELLED, "cancelled", source.path);
            default:
                return import_failure(ImportErrorCode::LIMIT_EXCEEDED, "no memory for the sound", source.path);
        }
        finish(receiver.sound, settings, context, source.path);
        return std::move(receiver.sound);
    }
};

/// Reads an Ogg Vorbis or Ogg Opus stream through the runtime's decoder.
class OggAudioImporter final : public AudioImporter
{
public:
    explicit OggAudioImporter(AudioCodec codec) noexcept
        : m_codec{codec}
    {
    }

    [[nodiscard]] auto information() const noexcept -> const ImporterInformation& override
    {
        return m_codec == AudioCodec::OPUS ? OPUS_INFORMATION : VORBIS_INFORMATION;
    }

    [[nodiscard]] auto probe(std::span<const std::byte> head,
                             std::string_view path) const noexcept -> ProbeResult override
    {
        // The first packet decides, whatever the extension (an .ogg may hold either codec).
        (void)path;
        return ogg_packet_starts(head, m_codec == AudioCodec::OPUS ? std::string_view{"OpusHead", 8} : std::string_view{"\x01vorbis", 7})
                   ? ProbeResult::CERTAIN
                   : ProbeResult::NOT_THIS_FORMAT;
    }

    [[nodiscard]] auto import(const ByteSource& source,
                              const AudioImportSettings& settings,
                              const ImportContext& context) const noexcept -> std::expected<ImportedAudio, ImportError> override
    {
        try
        {
            return read(source, settings, context);
        }
        catch (const std::bad_alloc&)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, "no memory for the sound", source.path);
        }
        catch (...)
        {
            return import_failure(ImportErrorCode::INTERNAL, "the sound could not be imported", source.path);
        }
    }

private:
    [[nodiscard]] auto read(const ByteSource& source,
                            const AudioImportSettings& settings,
                            const ImportContext& context) const -> std::expected<ImportedAudio, ImportError>
    {
        if (const std::optional<ImportError> refused = check_source(source, context))
        {
            return std::unexpected(*refused);
        }
        int error = 0;
        gfx_audio_decoder* decoder = gfx_audio_decoder_open(m_codec == AudioCodec::OPUS ? GFX_AUDIO_DECODER_OPUS : GFX_AUDIO_DECODER_VORBIS,
                                                            reinterpret_cast<const unsigned char*>(source.bytes.data()), source.bytes.size(), &error);
        if (decoder == nullptr)
        {
            const ImportErrorCode code = error == GFX_AUDIO_DECODER_NOT_THIS_FORMAT ? ImportErrorCode::NOT_THIS_FORMAT
                                         : error == GFX_AUDIO_DECODER_UNSUPPORTED  ? ImportErrorCode::UNSUPPORTED
                                         : error == GFX_AUDIO_DECODER_OUT_OF_MEMORY ? ImportErrorCode::LIMIT_EXCEEDED
                                                                                    : ImportErrorCode::CORRUPT;
            return import_failure(code, std::format("{} does not open the stream", information().library), source.path);
        }
        const std::unique_ptr<gfx_audio_decoder, decltype(&gfx_audio_decoder_close)> owned{decoder, &gfx_audio_decoder_close};
        ImportedAudio sound{};
        unsigned channels = 0;
        unsigned rate = 0;
        unsigned long long frames = 0;
        gfx_audio_decoder_info(decoder, &channels, &rate, &frames);
        if (channels == 0 || channels > MAXIMUM_AUDIO_CHANNELS || rate < MINIMUM_AUDIO_SAMPLE_RATE || rate > MAXIMUM_AUDIO_SAMPLE_RATE)
        {
            return import_failure(ImportErrorCode::UNSUPPORTED, std::format("{} channels at {} Hz", channels, rate), source.path);
        }
        if (frames > context.limits.maximum_audio_frames)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, std::format("more than {} frames", context.limits.maximum_audio_frames), source.path);
        }
        sound.channels = channels;
        sound.sample_rate = rate;
        // Decoded a chunk at a time: memory follows what the stream holds, not the length its last page claims.
        std::vector<float> chunk(static_cast<std::size_t>(std::min<std::uint64_t>(frames, OGG_CHUNK_FRAMES) * channels));
        std::uint64_t done = 0;
        while (done < frames)
        {
            if (context.cancelled())
            {
                return import_failure(ImportErrorCode::CANCELLED, "cancelled", source.path);
            }
            const long long read = gfx_audio_decoder_read(decoder, chunk.data(), std::min<std::uint64_t>(frames - done, OGG_CHUNK_FRAMES));
            if (read <= 0)
            {
                return import_failure(ImportErrorCode::CORRUPT, "the stream is damaged or ends before its length", source.path);
            }
            sound.samples.insert(sound.samples.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(static_cast<std::uint64_t>(read) * channels));
            done += static_cast<std::uint64_t>(read);
        }
        const unsigned count = gfx_audio_decoder_comment_count(decoder);
        for (unsigned index = 0; index < count; ++index)
        {
            unsigned long long length = 0;
            const char* text = gfx_audio_decoder_comment(decoder, index, &length);
            sound.tags.emplace_back(text, static_cast<std::size_t>(length));
        }
        sound.stream_codec = m_codec;
        sound.stream.assign(source.bytes.begin(), source.bytes.end());
        finish(sound, settings, context, source.path);
        return sound;
    }

    AudioCodec m_codec = AudioCodec::VORBIS;
};

} // namespace

auto
make_dr_libs_audio_importer() -> std::unique_ptr<AudioImporter>
{
    return std::make_unique<DrLibsAudioImporter>();
}

auto
make_vorbis_audio_importer() -> std::unique_ptr<AudioImporter>
{
    return std::make_unique<OggAudioImporter>(AudioCodec::VORBIS);
}

auto
make_opus_audio_importer() -> std::unique_ptr<AudioImporter>
{
    return std::make_unique<OggAudioImporter>(AudioCodec::OPUS);
}

} // namespace gfx::assets
