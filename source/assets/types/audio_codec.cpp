// Ogg Opus (opusfile) and Ogg Vorbis (stb_vorbis) decoding from memory (see audio_codec.hpp). A plain translation unit: the
// libraries' C headers stay out of the modules. stb_vorbis' implementation is compiled once by gfx::stb_vorbis.
#include "audio_codec.hpp"

#include <climits>
#include <cstring>
#include <new>

#include <opusfile.h>

#define STB_VORBIS_HEADER_ONLY
#include <stb_vorbis.c>

struct gfx_audio_decoder
{
    int codec = 0;
    OggOpusFile* opus = nullptr;
    stb_vorbis* vorbis = nullptr;
    unsigned channels = 0;
    unsigned sample_rate = 0;
    unsigned long long frames = 0;
    unsigned long long position = 0;
};

namespace
{

/// Whether @p data starts an Ogg page whose first packet starts with @p signature (an identification header).
bool
starts_with_packet(const unsigned char* data,
                   unsigned long long size,
                   const char* signature,
                   unsigned long long signature_size)
{
    // An Ogg page: "OggS", 22 more header bytes, then the segment table (its length at byte 26), then the packet.
    if (size < 27 || std::memcmp(data, "OggS", 4) != 0)
    {
        return false;
    }
    const unsigned long long packet = 27ULL + data[26];
    return size >= packet + signature_size && std::memcmp(data + packet, signature, signature_size) == 0;
}

/// Opens an Ogg Opus stream.
gfx_audio_decoder*
open_opus(const unsigned char* data,
          unsigned long long size,
          int* error)
{
    if (!starts_with_packet(data, size, "OpusHead", 8))
    {
        *error = GFX_AUDIO_DECODER_NOT_THIS_FORMAT;
        return nullptr;
    }
    int result = 0;
    OggOpusFile* file = op_open_memory(data, static_cast<size_t>(size), &result);
    if (file == nullptr)
    {
        *error = result == OP_EFAULT ? GFX_AUDIO_DECODER_OUT_OF_MEMORY : result == OP_EIMPL ? GFX_AUDIO_DECODER_UNSUPPORTED : GFX_AUDIO_DECODER_CORRUPT;
        return nullptr;
    }
    // One link only: chained streams may change their channels between links.
    const ogg_int64_t total = op_pcm_total(file, -1);
    if (op_link_count(file) != 1 || total < 0)
    {
        *error = op_link_count(file) != 1 ? GFX_AUDIO_DECODER_UNSUPPORTED : GFX_AUDIO_DECODER_CORRUPT;
        op_free(file);
        return nullptr;
    }
    auto* decoder = new (std::nothrow) gfx_audio_decoder{};
    if (decoder == nullptr)
    {
        *error = GFX_AUDIO_DECODER_OUT_OF_MEMORY;
        op_free(file);
        return nullptr;
    }
    decoder->codec = GFX_AUDIO_DECODER_OPUS;
    decoder->opus = file;
    decoder->channels = static_cast<unsigned>(op_channel_count(file, -1));
    decoder->sample_rate = 48000;
    decoder->frames = static_cast<unsigned long long>(total);
    return decoder;
}

/// Opens an Ogg Vorbis stream.
gfx_audio_decoder*
open_vorbis(const unsigned char* data,
            unsigned long long size,
            int* error)
{
    if (!starts_with_packet(data, size, "\x01vorbis", 7))
    {
        *error = GFX_AUDIO_DECODER_NOT_THIS_FORMAT;
        return nullptr;
    }
    if (size > static_cast<unsigned long long>(INT_MAX))
    {
        *error = GFX_AUDIO_DECODER_UNSUPPORTED;
        return nullptr;
    }
    int result = 0;
    stb_vorbis* file = stb_vorbis_open_memory(data, static_cast<int>(size), &result, nullptr);
    if (file == nullptr)
    {
        *error = result == VORBIS_outofmem ? GFX_AUDIO_DECODER_OUT_OF_MEMORY : GFX_AUDIO_DECODER_CORRUPT;
        return nullptr;
    }
    const stb_vorbis_info information = stb_vorbis_get_info(file);
    const unsigned int total = stb_vorbis_stream_length_in_samples(file);
    if (information.channels <= 0 || information.sample_rate == 0 || total == 0)
    {
        *error = GFX_AUDIO_DECODER_CORRUPT;
        stb_vorbis_close(file);
        return nullptr;
    }
    // Finding the length read the last page: back to the start.
    if (stb_vorbis_seek_start(file) == 0)
    {
        *error = GFX_AUDIO_DECODER_CORRUPT;
        stb_vorbis_close(file);
        return nullptr;
    }
    auto* decoder = new (std::nothrow) gfx_audio_decoder{};
    if (decoder == nullptr)
    {
        *error = GFX_AUDIO_DECODER_OUT_OF_MEMORY;
        stb_vorbis_close(file);
        return nullptr;
    }
    decoder->codec = GFX_AUDIO_DECODER_VORBIS;
    decoder->vorbis = file;
    decoder->channels = static_cast<unsigned>(information.channels);
    decoder->sample_rate = information.sample_rate;
    decoder->frames = total;
    return decoder;
}

} // namespace

gfx_audio_decoder*
gfx_audio_decoder_open(int codec,
                       const unsigned char* data,
                       unsigned long long size,
                       int* error)
{
    *error = 0;
    if (data == nullptr)
    {
        *error = GFX_AUDIO_DECODER_NOT_THIS_FORMAT;
        return nullptr;
    }
    switch (codec)
    {
        case GFX_AUDIO_DECODER_OPUS:
            return open_opus(data, size, error);
        case GFX_AUDIO_DECODER_VORBIS:
            return open_vorbis(data, size, error);
        default:
            *error = GFX_AUDIO_DECODER_UNSUPPORTED;
            return nullptr;
    }
}

void
gfx_audio_decoder_info(const gfx_audio_decoder* decoder,
                       unsigned* channels,
                       unsigned* sample_rate,
                       unsigned long long* frames)
{
    *channels = decoder->channels;
    *sample_rate = decoder->sample_rate;
    *frames = decoder->frames;
}

long long
gfx_audio_decoder_read(gfx_audio_decoder* decoder,
                       float* output,
                       unsigned long long frames)
{
    // At most what remains, and what an int counts in floats.
    const unsigned long long remaining = decoder->frames - decoder->position;
    unsigned long long wanted = frames < remaining ? frames : remaining;
    const unsigned long long largest = static_cast<unsigned long long>(INT_MAX / 8) / decoder->channels;
    wanted = wanted < largest ? wanted : largest;
    if (wanted == 0)
    {
        return 0;
    }
    long long read = 0;
    if (decoder->codec == GFX_AUDIO_DECODER_OPUS)
    {
        read = op_read_float(decoder->opus, output, static_cast<int>(wanted * decoder->channels), nullptr);
    }
    else
    {
        read = stb_vorbis_get_samples_float_interleaved(decoder->vorbis, static_cast<int>(decoder->channels), output,
                                                        static_cast<int>(wanted * decoder->channels));
    }
    // An error, or the end before the length the stream declared: damaged data.
    if (read <= 0 || static_cast<unsigned long long>(read) > wanted)
    {
        return -1;
    }
    decoder->position += static_cast<unsigned long long>(read);
    return read;
}

int
gfx_audio_decoder_seek(gfx_audio_decoder* decoder,
                       unsigned long long frame)
{
    if (frame > decoder->frames)
    {
        return -1;
    }
    const bool moved = decoder->codec == GFX_AUDIO_DECODER_OPUS
                           ? op_pcm_seek(decoder->opus, static_cast<ogg_int64_t>(frame)) == 0
                           : stb_vorbis_seek(decoder->vorbis, static_cast<unsigned int>(frame)) != 0;
    if (!moved)
    {
        return -1;
    }
    decoder->position = frame;
    return 0;
}

unsigned
gfx_audio_decoder_comment_count(const gfx_audio_decoder* decoder)
{
    if (decoder->codec == GFX_AUDIO_DECODER_OPUS)
    {
        const OpusTags* tags = op_tags(decoder->opus, -1);
        return tags != nullptr && tags->comments > 0 ? static_cast<unsigned>(tags->comments) : 0;
    }
    const stb_vorbis_comment comments = stb_vorbis_get_comment(decoder->vorbis);
    return comments.comment_list_length > 0 ? static_cast<unsigned>(comments.comment_list_length) : 0;
}

const char*
gfx_audio_decoder_comment(const gfx_audio_decoder* decoder,
                          unsigned index,
                          unsigned long long* length)
{
    if (decoder->codec == GFX_AUDIO_DECODER_OPUS)
    {
        const OpusTags* tags = op_tags(decoder->opus, -1);
        *length = static_cast<unsigned long long>(tags->comment_lengths[index]);
        return tags->user_comments[index];
    }
    const stb_vorbis_comment comments = stb_vorbis_get_comment(decoder->vorbis);
    *length = std::strlen(comments.comment_list[index]);
    return comments.comment_list[index];
}

void
gfx_audio_decoder_close(gfx_audio_decoder* decoder)
{
    if (decoder == nullptr)
    {
        return;
    }
    if (decoder->opus != nullptr)
    {
        op_free(decoder->opus);
    }
    if (decoder->vorbis != nullptr)
    {
        stb_vorbis_close(decoder->vorbis);
    }
    delete decoder;
}
