// Ogg Vorbis written for the audio tests (audio_writers.cpp: a plain translation unit over libvorbis' encoder, which only the
// tests use). C types only.
#pragma once

/// Encodes @p frames frames of @p channels interleaved float samples at @p sample_rate as Ogg Vorbis (VBR at @p quality,
/// -0.1 to 1), with @p comments ("KEY=value", null-terminated); its bytes through @p output. Returns 0 on success.
int gfx_test_vorbis_encode(const float* samples,
                           unsigned long long frames,
                           unsigned channels,
                           unsigned sample_rate,
                           float quality,
                           const char* const* comments,
                           unsigned comment_count,
                           void* context,
                           void (*output)(void* context, const unsigned char* bytes, unsigned long long size));
