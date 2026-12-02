// Ogg Vorbis through libvorbis' encoder (see audio_writers.hpp): the canonical encoding loop of libvorbis' examples.
#include "audio_writers.hpp"

#include <vorbis/vorbisenc.h>

int
gfx_test_vorbis_encode(const float* samples,
                       unsigned long long frames,
                       unsigned channels,
                       unsigned sample_rate,
                       float quality,
                       const char* const* comments,
                       unsigned comment_count,
                       void* context,
                       void (*output)(void* context, const unsigned char* bytes, unsigned long long size))
{
    vorbis_info information;
    vorbis_info_init(&information);
    if (vorbis_encode_init_vbr(&information, static_cast<long>(channels), static_cast<long>(sample_rate), quality) != 0)
    {
        vorbis_info_clear(&information);
        return 1;
    }
    vorbis_comment comment;
    vorbis_comment_init(&comment);
    for (unsigned index = 0; index < comment_count; ++index)
    {
        vorbis_comment_add(&comment, comments[index]);
    }
    vorbis_dsp_state dsp;
    vorbis_block block;
    vorbis_analysis_init(&dsp, &information);
    vorbis_block_init(&dsp, &block);
    ogg_stream_state stream;
    ogg_stream_init(&stream, 0x47465802);
    ogg_page page;
    const auto write_page = [&]
    {
        output(context, page.header, static_cast<unsigned long long>(page.header_len));
        output(context, page.body, static_cast<unsigned long long>(page.body_len));
    };

    // The three header packets, flushed so the audio starts on its own page.
    ogg_packet identification;
    ogg_packet comments_packet;
    ogg_packet codebooks;
    vorbis_analysis_headerout(&dsp, &comment, &identification, &comments_packet, &codebooks);
    ogg_stream_packetin(&stream, &identification);
    ogg_stream_packetin(&stream, &comments_packet);
    ogg_stream_packetin(&stream, &codebooks);
    while (ogg_stream_flush(&stream, &page) != 0)
    {
        write_page();
    }

    // The samples in blocks of 1024 frames, then the end.
    constexpr unsigned long long BLOCK = 1024;
    unsigned long long done = 0;
    bool finished = false;
    while (!finished)
    {
        const unsigned long long count = frames - done < BLOCK ? frames - done : BLOCK;
        if (count == 0)
        {
            vorbis_analysis_wrote(&dsp, 0);
        }
        else
        {
            float** buffer = vorbis_analysis_buffer(&dsp, static_cast<int>(count));
            for (unsigned long long frame = 0; frame < count; ++frame)
            {
                for (unsigned channel = 0; channel < channels; ++channel)
                {
                    buffer[channel][frame] = samples[(done + frame) * channels + channel];
                }
            }
            vorbis_analysis_wrote(&dsp, static_cast<int>(count));
            done += count;
        }
        while (vorbis_analysis_blockout(&dsp, &block) == 1)
        {
            vorbis_analysis(&block, nullptr);
            vorbis_bitrate_addblock(&block);
            ogg_packet packet;
            while (vorbis_bitrate_flushpacket(&dsp, &packet) != 0)
            {
                ogg_stream_packetin(&stream, &packet);
                while (!finished && ogg_stream_pageout(&stream, &page) != 0)
                {
                    write_page();
                    finished = ogg_page_eos(&page) != 0;
                }
            }
        }
    }
    ogg_stream_clear(&stream);
    vorbis_block_clear(&block);
    vorbis_dsp_clear(&dsp);
    vorbis_comment_clear(&comment);
    vorbis_info_clear(&information);
    return 0;
}
