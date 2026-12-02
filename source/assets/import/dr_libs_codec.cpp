// WAV, FLAC and MP3 decoding through dr_wav, dr_flac and dr_mp3 (see dr_libs_codec.hpp). A plain translation unit: the
// libraries' implementations are compiled here, once.
#include "dr_libs_codec.hpp"

#define DR_WAV_IMPLEMENTATION
#define DR_WAV_NO_STDIO
#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_STDIO
#define DR_MP3_IMPLEMENTATION
#define DR_MP3_NO_STDIO
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wcast-qual"
#endif
#include <dr_flac.h>
#include <dr_mp3.h>
#include <dr_wav.h>
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include <cstring>
#include <vector>

namespace
{

/// Frames decoded between checks of keep_going.
constexpr unsigned long long CHUNK_FRAMES = 1ULL << 16U;

/// Checks the shape, gets the storage, decodes in chunks through @p read (frames into a pointer: frames read).
template<class Read>
int
decode(unsigned channels,
       unsigned sample_rate,
       unsigned long long frames,
       unsigned long long maximum_frames,
       const gfx_dr_callbacks* callbacks,
       Read&& read)
{
    if (channels == 0 || channels > 8 || sample_rate == 0)
    {
        return GFX_DR_UNSUPPORTED;
    }
    if (frames > maximum_frames)
    {
        return GFX_DR_TOO_LONG;
    }
    if (callbacks->begin(callbacks->context, channels, sample_rate, frames) != 0)
    {
        return GFX_DR_OUT_OF_MEMORY;
    }
    // Decoded a chunk at a time and handed over: memory follows what the data holds, not what its header claims.
    std::vector<float> chunk(static_cast<size_t>((frames < CHUNK_FRAMES ? frames : CHUNK_FRAMES) * channels));
    unsigned long long done = 0;
    while (done < frames)
    {
        if (callbacks->keep_going(callbacks->context) == 0)
        {
            return GFX_DR_CANCELLED;
        }
        const unsigned long long wanted = frames - done < CHUNK_FRAMES ? frames - done : CHUNK_FRAMES;
        const unsigned long long got = read(chunk.data(), wanted);
        if (got != wanted)
        {
            return GFX_DR_CORRUPT;
        }
        if (callbacks->deliver(callbacks->context, chunk.data(), got) != 0)
        {
            return GFX_DR_OUT_OF_MEMORY;
        }
        done += got;
    }
    return GFX_DR_SUCCESS;
}

/// The comment of a WAV LIST INFO entry of @p type ("TITLE=...").
const char*
info_key(drwav_metadata_type type)
{
    switch (type)
    {
        case drwav_metadata_type_list_info_title: return "TITLE";
        case drwav_metadata_type_list_info_artist: return "ARTIST";
        case drwav_metadata_type_list_info_album: return "ALBUM";
        case drwav_metadata_type_list_info_genre: return "GENRE";
        case drwav_metadata_type_list_info_date: return "DATE";
        case drwav_metadata_type_list_info_comment: return "COMMENT";
        case drwav_metadata_type_list_info_copyright: return "COPYRIGHT";
        case drwav_metadata_type_list_info_tracknumber: return "TRACKNUMBER";
        case drwav_metadata_type_list_info_software: return "ENCODER";
        default: return nullptr;
    }
}

int
decode_wav(const unsigned char* data,
           unsigned long long size,
           unsigned long long maximum_frames,
           const gfx_dr_callbacks* callbacks)
{
    drwav wav{};
    if (drwav_init_memory_with_metadata(&wav, data, static_cast<size_t>(size), 0, nullptr) == DRWAV_FALSE)
    {
        return GFX_DR_NOT_THIS_FORMAT;
    }
    // The first `smpl` loop (its last sample included) and the LIST INFO texts.
    char comment[1024];
    for (drwav_uint32 index = 0; index < wav.metadataCount; ++index)
    {
        const drwav_metadata& metadata = wav.pMetadata[index];
        if (metadata.type == drwav_metadata_type_smpl && metadata.data.smpl.sampleLoopCount > 0 && metadata.data.smpl.pLoops != nullptr)
        {
            const drwav_smpl_loop& loop = metadata.data.smpl.pLoops[0];
            callbacks->loop(callbacks->context, loop.firstSampleOffset, static_cast<unsigned long long>(loop.lastSampleOffset) + 1);
        }
        const char* key = info_key(metadata.type);
        if (key != nullptr && metadata.data.infoText.pString != nullptr)
        {
            const size_t key_length = std::strlen(key);
            size_t length = metadata.data.infoText.stringLength;
            length = length < sizeof(comment) - key_length - 1 ? length : sizeof(comment) - key_length - 1;
            std::memcpy(comment, key, key_length);
            comment[key_length] = '=';
            std::memcpy(comment + key_length + 1, metadata.data.infoText.pString, length);
            callbacks->comment(callbacks->context, comment, key_length + 1 + length);
        }
    }
    const int result = decode(wav.channels, wav.sampleRate, wav.totalPCMFrameCount, maximum_frames, callbacks,
                              [&](float* output, unsigned long long frames) { return drwav_read_pcm_frames_f32(&wav, frames, output); });
    drwav_uninit(&wav);
    return result;
}

/// dr_flac's metadata callback: Vorbis comments.
void
flac_metadata(void* user_data,
              drflac_metadata* metadata)
{
    const auto* callbacks = static_cast<const gfx_dr_callbacks*>(user_data);
    if (metadata->type != DRFLAC_METADATA_BLOCK_TYPE_VORBIS_COMMENT)
    {
        return;
    }
    drflac_vorbis_comment_iterator iterator{};
    drflac_init_vorbis_comment_iterator(&iterator, metadata->data.vorbis_comment.commentCount, metadata->data.vorbis_comment.pComments);
    drflac_uint32 length = 0;
    for (const char* comment = drflac_next_vorbis_comment(&iterator, &length); comment != nullptr; comment = drflac_next_vorbis_comment(&iterator, &length))
    {
        callbacks->comment(callbacks->context, comment, length);
    }
}

int
decode_flac(const unsigned char* data,
            unsigned long long size,
            unsigned long long maximum_frames,
            const gfx_dr_callbacks* callbacks)
{
    drflac* flac = drflac_open_memory_with_metadata(data, static_cast<size_t>(size), &flac_metadata, const_cast<gfx_dr_callbacks*>(callbacks), nullptr);
    if (flac == nullptr)
    {
        return GFX_DR_NOT_THIS_FORMAT;
    }
    // A stream without its length is refused (its samples would need to be decoded twice).
    const int result = flac->totalPCMFrameCount == 0
                           ? GFX_DR_UNSUPPORTED
                           : decode(flac->channels, flac->sampleRate, flac->totalPCMFrameCount, maximum_frames, callbacks,
                                    [&](float* output, unsigned long long frames) { return drflac_read_pcm_frames_f32(flac, frames, output); });
    drflac_close(flac);
    return result;
}

int
decode_mp3(const unsigned char* data,
           unsigned long long size,
           unsigned long long maximum_frames,
           const gfx_dr_callbacks* callbacks)
{
    drmp3 mp3{};
    if (drmp3_init_memory(&mp3, data, static_cast<size_t>(size), nullptr) == DRMP3_FALSE)
    {
        return GFX_DR_NOT_THIS_FORMAT;
    }
    // The length (a pass over the frames), then back to the start.
    const drmp3_uint64 frames = drmp3_get_pcm_frame_count(&mp3);
    int result = GFX_DR_CORRUPT;
    if (drmp3_seek_to_pcm_frame(&mp3, 0) != DRMP3_FALSE)
    {
        result = frames == 0 ? GFX_DR_NOT_THIS_FORMAT
                             : decode(mp3.channels, mp3.sampleRate, frames, maximum_frames, callbacks,
                                      [&](float* output, unsigned long long wanted) { return drmp3_read_pcm_frames_f32(&mp3, wanted, output); });
    }
    drmp3_uninit(&mp3);
    return result;
}

} // namespace

int
gfx_dr_decode(int format,
              const unsigned char* data,
              unsigned long long size,
              unsigned long long maximum_frames,
              const struct gfx_dr_callbacks* callbacks)
{
    switch (format)
    {
        case GFX_DR_WAV:
            return decode_wav(data, size, maximum_frames, callbacks);
        case GFX_DR_FLAC:
            return decode_flac(data, size, maximum_frames, callbacks);
        case GFX_DR_MP3:
            return decode_mp3(data, size, maximum_frames, callbacks);
        default:
            return GFX_DR_NOT_THIS_FORMAT;
    }
}
