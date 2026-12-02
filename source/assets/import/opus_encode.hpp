// Ogg Opus encoding for the audio cooker (opus_encode.cpp: a plain translation unit over libopus and libogg). C types only.
#pragma once

/// Results of gfx_opus_encode_ogg().
enum
{
    GFX_OPUS_ENCODE_SUCCESS = 0,
    GFX_OPUS_ENCODE_INVALID = 1, ///< Channels, bit rate or complexity out of range.
    GFX_OPUS_ENCODE_FAILED = 2,  ///< libopus refused (its error code in the message is not kept).
};

/// Encodes @p frames frames of @p channels (1 to 8) interleaved float samples at 48 kHz as an Ogg Opus stream: mapping family
/// 0 for one or two channels, 1 (Vorbis order) above; packets of 960 samples; pre-skip = the encoder's lookahead; the last
/// granule position trims the padding, so the stream decodes to exactly @p frames frames. @p input_rate is written to
/// OpusHead, @p comments ("KEY=value") to OpusTags. The bytes go to @p output, page after page. Deterministic.
int gfx_opus_encode_ogg(const float* samples,
                        unsigned long long frames,
                        unsigned channels,
                        unsigned input_rate,
                        int bitrate,
                        int complexity,
                        const char* const* comments,
                        const unsigned long long* comment_lengths,
                        unsigned comment_count,
                        void* context,
                        void (*output)(void* context, const unsigned char* bytes, unsigned long long size));
