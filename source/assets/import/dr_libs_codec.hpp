// WAV, FLAC and MP3 decoding for audio.dr_libs (dr_libs_codec.cpp: a plain translation unit over dr_wav, dr_flac and
// dr_mp3). C types only.
#pragma once

/// Formats gfx_dr_decode() reads.
enum
{
    GFX_DR_WAV = 1,
    GFX_DR_FLAC = 2,
    GFX_DR_MP3 = 3,
};

/// Results of gfx_dr_decode().
enum
{
    GFX_DR_SUCCESS = 0,
    GFX_DR_NOT_THIS_FORMAT = 1, ///< The library does not recognize it.
    GFX_DR_CORRUPT = 2,         ///< It ended or broke before its declared length.
    GFX_DR_TOO_LONG = 3,        ///< More frames than allowed.
    GFX_DR_UNSUPPORTED = 4,     ///< An unknown length (a FLAC stream without one), or channels out of range.
    GFX_DR_OUT_OF_MEMORY = 5,   ///< The samples could not be stored.
    GFX_DR_CANCELLED = 6,       ///< The caller asked to stop.
};

/// What gfx_dr_decode() reports through.
struct gfx_dr_callbacks
{
    void* context;
    /// The shape, once known (frames: the declared length, which damaged data may not reach): 0 to go on.
    int (*begin)(void* context, unsigned channels, unsigned sample_rate, unsigned long long frames);
    /// The next decoded frames (interleaved): 0 to go on (else: out of memory).
    int (*deliver)(void* context, const float* samples, unsigned long long frames);
    /// A loop region of the container (WAV `smpl`): first frame, one past the last.
    void (*loop)(void* context, unsigned long long start, unsigned long long end);
    /// A comment, "KEY=value".
    void (*comment)(void* context, const char* text, unsigned long long length);
    /// Whether to go on (checked between chunks).
    int (*keep_going)(void* context);
};

/// Decodes @p data (@p size bytes) as @p format, at most @p maximum_frames frames.
int gfx_dr_decode(int format,
                  const unsigned char* data,
                  unsigned long long size,
                  unsigned long long maximum_frames,
                  const struct gfx_dr_callbacks* callbacks);
