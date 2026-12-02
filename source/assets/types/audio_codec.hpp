// Ogg Opus and Ogg Vorbis decoding from memory for AudioAsset, its streams and the cooker's audio importers (audio_codec.cpp:
// a plain translation unit over opusfile and stb_vorbis). C types only.
#pragma once

/// A decoder over one Ogg stream (opaque).
struct gfx_audio_decoder;

/// Codecs gfx_audio_decoder_open() reads.
enum
{
    GFX_AUDIO_DECODER_OPUS = 1,   ///< Ogg Opus (opusfile; decoded at 48 kHz).
    GFX_AUDIO_DECODER_VORBIS = 2, ///< Ogg Vorbis (stb_vorbis).
};

/// Why gfx_audio_decoder_open() failed.
enum
{
    GFX_AUDIO_DECODER_NOT_THIS_FORMAT = 1, ///< Not a stream of that codec.
    GFX_AUDIO_DECODER_CORRUPT = 2,         ///< A stream of that codec, damaged.
    GFX_AUDIO_DECODER_UNSUPPORTED = 3,     ///< Chained streams, or channels the library does not map.
    GFX_AUDIO_DECODER_OUT_OF_MEMORY = 4,   ///< An allocation failed.
};

/// Opens the stream @p data (@p size bytes; kept by the caller while the decoder lives) as @p codec: null on failure, the
/// reason in @p error.
gfx_audio_decoder* gfx_audio_decoder_open(int codec,
                                          const unsigned char* data,
                                          unsigned long long size,
                                          int* error);

/// Its channels, sample rate and length in frames (samples per channel).
void gfx_audio_decoder_info(const gfx_audio_decoder* decoder,
                            unsigned* channels,
                            unsigned* sample_rate,
                            unsigned long long* frames);

/// Decodes up to @p frames frames, interleaved, into @p output: the frames decoded (0 at the end), or -1 for damaged data.
long long gfx_audio_decoder_read(gfx_audio_decoder* decoder,
                                 float* output,
                                 unsigned long long frames);

/// Moves to frame @p frame: 0, or -1 when it cannot.
int gfx_audio_decoder_seek(gfx_audio_decoder* decoder,
                           unsigned long long frame);

/// The stream's comments ("KEY=value", Vorbis comment style): their count.
unsigned gfx_audio_decoder_comment_count(const gfx_audio_decoder* decoder);

/// Comment @p index (its bytes, not terminated; @p length set).
const char* gfx_audio_decoder_comment(const gfx_audio_decoder* decoder,
                                      unsigned index,
                                      unsigned long long* length);

/// Closes the decoder.
void gfx_audio_decoder_close(gfx_audio_decoder* decoder);
