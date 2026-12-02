// Ogg Opus encoding through libopus and libogg (see opus_encode.hpp). A plain translation unit: the libraries' C headers stay
// out of the modules. The stream follows RFC 7845: OpusHead alone on the first page, OpusTags on the next, then audio pages.
#include "opus_encode.hpp"

#include <cstring>
#include <vector>

#include <ogg/ogg.h>
#include <opus_multistream.h>

namespace
{

/// The rate Opus encodes at, and the samples of each packet (20 ms).
constexpr opus_int32 SAMPLE_RATE = 48000;
constexpr int FRAME_SAMPLES = 960;

/// The Ogg stream's serial number (fixed: the same input gives the same bytes).
constexpr int SERIAL = 0x47465801;

/// Appends @p value little-endian in @p bytes bytes.
void
put(std::vector<unsigned char>& output,
    unsigned long long value,
    unsigned bytes)
{
    for (unsigned at = 0; at < bytes; ++at)
    {
        output.push_back(static_cast<unsigned char>((value >> (8U * at)) & 0xFFU));
    }
}

/// Appends @p text.
void
put_text(std::vector<unsigned char>& output,
         const char* text,
         unsigned long long length)
{
    output.insert(output.end(), text, text + length);
}

/// The Ogg stream and where its pages go.
struct PageWriter
{
    ogg_stream_state stream{};
    void* context = nullptr;
    void (*output)(void* context, const unsigned char* bytes, unsigned long long size) = nullptr;

    /// Adds @p bytes as packet @p number (with its flags and granule position), then writes the pages that are complete (all
    /// of them when @p flush).
    void packet(std::vector<unsigned char>& bytes,
                long long number,
                long long granule,
                bool first,
                bool last,
                bool flush)
    {
        ogg_packet packet{};
        packet.packet = bytes.data();
        packet.bytes = static_cast<long>(bytes.size());
        packet.b_o_s = first ? 1 : 0;
        packet.e_o_s = last ? 1 : 0;
        packet.granulepos = granule;
        packet.packetno = number;
        ogg_stream_packetin(&stream, &packet);
        ogg_page page{};
        while ((flush ? ogg_stream_flush(&stream, &page) : ogg_stream_pageout(&stream, &page)) != 0)
        {
            output(context, page.header, static_cast<unsigned long long>(page.header_len));
            output(context, page.body, static_cast<unsigned long long>(page.body_len));
        }
    }
};

} // namespace

int
gfx_opus_encode_ogg(const float* samples,
                    unsigned long long frames,
                    unsigned channels,
                    unsigned input_rate,
                    int bitrate,
                    int complexity,
                    const char* const* comments,
                    const unsigned long long* comment_lengths,
                    unsigned comment_count,
                    void* context,
                    void (*output)(void* context, const unsigned char* bytes, unsigned long long size))
{
    if (channels < 1 || channels > 8 || bitrate < 6000 || bitrate > 256000 * static_cast<int>(channels) || complexity < 0 || complexity > 10)
    {
        return GFX_OPUS_ENCODE_INVALID;
    }
    // The encoder: one or two channels in one stream (family 0), more as surround streams in Vorbis order (family 1).
    const int family = channels > 2 ? 1 : 0;
    int streams = 0;
    int coupled = 0;
    unsigned char mapping[8] = {};
    int error = OPUS_OK;
    OpusMSEncoder* encoder = opus_multistream_surround_encoder_create(SAMPLE_RATE, static_cast<int>(channels), family, &streams, &coupled, mapping,
                                                                      OPUS_APPLICATION_AUDIO, &error);
    if (encoder == nullptr || error != OPUS_OK)
    {
        return GFX_OPUS_ENCODE_FAILED;
    }
    opus_int32 lookahead = 0;
    if (opus_multistream_encoder_ctl(encoder, OPUS_SET_BITRATE(bitrate)) != OPUS_OK || opus_multistream_encoder_ctl(encoder, OPUS_SET_COMPLEXITY(complexity)) != OPUS_OK
        || opus_multistream_encoder_ctl(encoder, OPUS_SET_VBR(1)) != OPUS_OK || opus_multistream_encoder_ctl(encoder, OPUS_GET_LOOKAHEAD(&lookahead)) != OPUS_OK)
    {
        opus_multistream_encoder_destroy(encoder);
        return GFX_OPUS_ENCODE_FAILED;
    }

    // OpusHead: version 1, channels, pre-skip (the lookahead), the input's rate, no gain, the mapping.
    std::vector<unsigned char> head;
    put_text(head, "OpusHead", 8);
    put(head, 1, 1);
    put(head, channels, 1);
    put(head, static_cast<unsigned long long>(lookahead), 2);
    put(head, input_rate, 4);
    put(head, 0, 2);
    put(head, static_cast<unsigned long long>(family), 1);
    if (family != 0)
    {
        put(head, static_cast<unsigned long long>(streams), 1);
        put(head, static_cast<unsigned long long>(coupled), 1);
        head.insert(head.end(), mapping, mapping + channels);
    }
    // OpusTags: libopus' version as the vendor, then the comments.
    std::vector<unsigned char> tags;
    const char* vendor = opus_get_version_string();
    put_text(tags, "OpusTags", 8);
    put(tags, std::strlen(vendor), 4);
    put_text(tags, vendor, std::strlen(vendor));
    put(tags, comment_count, 4);
    for (unsigned index = 0; index < comment_count; ++index)
    {
        put(tags, comment_lengths[index], 4);
        put_text(tags, comments[index], comment_lengths[index]);
    }

    PageWriter writer{.context = context, .output = output};
    ogg_stream_init(&writer.stream, SERIAL);
    writer.packet(head, 0, 0, true, false, true);
    writer.packet(tags, 1, 0, false, false, true);

    // The audio: the decoder drops `lookahead` samples first, so the input runs that much longer (zeros); each packet's
    // granule position counts the samples decodable up to its end, the last one exactly frames + lookahead.
    const unsigned long long total = frames + static_cast<unsigned long long>(lookahead);
    const unsigned long long packets = total == 0 ? 1 : (total + FRAME_SAMPLES - 1) / FRAME_SAMPLES;
    std::vector<float> pcm(static_cast<size_t>(FRAME_SAMPLES) * channels);
    std::vector<unsigned char> packet(static_cast<size_t>(1275) * 3 * channels + 7 * channels);
    int result = GFX_OPUS_ENCODE_SUCCESS;
    for (unsigned long long index = 0; index < packets; ++index)
    {
        const unsigned long long first = index * FRAME_SAMPLES;
        for (unsigned long long frame = 0; frame < FRAME_SAMPLES; ++frame)
        {
            for (unsigned channel = 0; channel < channels; ++channel)
            {
                pcm[static_cast<size_t>(frame * channels + channel)] = first + frame < frames ? samples[(first + frame) * channels + channel] : 0.0F;
            }
        }
        const opus_int32 bytes = opus_multistream_encode_float(encoder, pcm.data(), FRAME_SAMPLES, packet.data(), static_cast<opus_int32>(packet.size()));
        if (bytes < 0)
        {
            result = GFX_OPUS_ENCODE_FAILED;
            break;
        }
        std::vector<unsigned char> encoded(packet.begin(), packet.begin() + bytes);
        const bool last = index + 1 == packets;
        const unsigned long long end = first + FRAME_SAMPLES < total ? first + FRAME_SAMPLES : total;
        writer.packet(encoded, static_cast<long long>(index + 2), static_cast<long long>(end), false, last, last);
    }
    ogg_stream_clear(&writer.stream);
    opus_multistream_encoder_destroy(encoder);
    return result;
}
