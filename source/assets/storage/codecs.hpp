/// @file codecs.hpp
/// @brief A std-free interface to the third-party codecs of the asset storage layer (codecs.cpp, a plain translation unit:
///        their headers stay out of the modules): XXH3 hashes (xxHash), zstd and LZ4 block compression. Compression kinds are
///        CompressionKind's values (0 none, 1 zstd, 2 LZ4).
#pragma once

namespace gfx::assets::codecs
{

/// XXH3, 64 bits, of @p size bytes at @p data.
unsigned long long xxh3_64(const void* data, unsigned long long size) noexcept;

/// XXH3, 128 bits, of @p size bytes at @p data.
void xxh3_128(const void* data, unsigned long long size, unsigned long long* high, unsigned long long* low) noexcept;

/// Largest size compress() may write for @p size bytes of kind @p kind (0: unknown kind).
unsigned long long compress_bound(int kind, unsigned long long size) noexcept;

/// Compresses @p input_size bytes into @p output (@p capacity bytes) with kind @p kind at @p level (zstd: 1–22; LZ4: 0 fast,
/// 1–12 high compression); returns the bytes written, 0 on failure. Deterministic for a kind, a level and an input.
unsigned long long compress(int kind, int level, const void* input, unsigned long long input_size, void* output,
                            unsigned long long capacity) noexcept;

/// Decompresses @p input_size bytes of kind @p kind into exactly @p output_size bytes at @p output: true on success, false
/// when the input is damaged or does not decompress to exactly that size. Allocates nothing after a thread's first zstd
/// decompression (each thread keeps its context).
bool decompress(int kind, const void* input, unsigned long long input_size, void* output, unsigned long long output_size) noexcept;

} // namespace gfx::assets::codecs
