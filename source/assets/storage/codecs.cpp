// xxHash, zstd and LZ4 behind the std-free interface of codecs.hpp: a plain translation unit (the C headers stay out of the
// modules). zstd decompression reuses one context per thread (ZSTD_decompress would allocate one per call); compression
// (the cooker's) makes its own.
#include "codecs.hpp"

#define XXH_STATIC_LINKING_ONLY
#include <xxhash.h>

#include <lz4.h>
#include <lz4hc.h>
#include <zstd.h>

#include <limits>

namespace gfx::assets::codecs
{

namespace
{

constexpr int NONE = 0;
constexpr int ZSTD = 1;
constexpr int LZ4 = 2;

/// The calling thread's zstd decompression context (made at its first use, freed when the thread ends).
struct DecompressionContext
{
    ZSTD_DCtx* context = ZSTD_createDCtx();
    DecompressionContext() = default;
    DecompressionContext(const DecompressionContext&) = delete;
    auto operator=(const DecompressionContext&) -> DecompressionContext& = delete;
    ~DecompressionContext()
    {
        ZSTD_freeDCtx(context);
    }
};

} // namespace

unsigned long long
xxh3_64(const void* data,
        unsigned long long size) noexcept
{
    return XXH3_64bits(data, static_cast<size_t>(size));
}

void
xxh3_128(const void* data,
         unsigned long long size,
         unsigned long long* high,
         unsigned long long* low) noexcept
{
    const XXH128_hash_t hash = XXH3_128bits(data, static_cast<size_t>(size));
    *high = hash.high64;
    *low = hash.low64;
}

unsigned long long
compress_bound(int kind,
               unsigned long long size) noexcept
{
    switch (kind)
    {
        case NONE:
            return size;
        case ZSTD:
            return ZSTD_compressBound(static_cast<size_t>(size));
        case LZ4:
            return size > static_cast<unsigned long long>(LZ4_MAX_INPUT_SIZE) ? 0 : static_cast<unsigned long long>(LZ4_compressBound(static_cast<int>(size)));
        default:
            return 0;
    }
}

unsigned long long
compress(int kind,
         int level,
         const void* input,
         unsigned long long input_size,
         void* output,
         unsigned long long capacity) noexcept
{
    switch (kind)
    {
        case ZSTD:
        {
            const size_t written = ZSTD_compress(output, static_cast<size_t>(capacity), input, static_cast<size_t>(input_size), level);
            return ZSTD_isError(written) != 0U ? 0 : written;
        }
        case LZ4:
        {
            if (input_size > static_cast<unsigned long long>(LZ4_MAX_INPUT_SIZE) || capacity > static_cast<unsigned long long>(std::numeric_limits<int>::max()))
            {
                return 0;
            }
            const int written = level <= 0
                                    ? LZ4_compress_default(static_cast<const char*>(input), static_cast<char*>(output), static_cast<int>(input_size),
                                                           static_cast<int>(capacity))
                                    : LZ4_compress_HC(static_cast<const char*>(input), static_cast<char*>(output), static_cast<int>(input_size),
                                                      static_cast<int>(capacity), level);
            return written > 0 ? static_cast<unsigned long long>(written) : 0;
        }
        default:
            return 0;
    }
}

bool
decompress(int kind,
           const void* input,
           unsigned long long input_size,
           void* output,
           unsigned long long output_size) noexcept
{
    switch (kind)
    {
        case NONE:
            if (input_size != output_size)
            {
                return false;
            }
            if (output_size != 0)
            {
                __builtin_memcpy(output, input, static_cast<size_t>(output_size));
            }
            return true;
        case ZSTD:
        {
            thread_local const DecompressionContext context;
            if (context.context == nullptr)
            {
                return false;
            }
            const size_t written = ZSTD_decompressDCtx(context.context, output, static_cast<size_t>(output_size), input, static_cast<size_t>(input_size));
            return ZSTD_isError(written) == 0U && written == output_size;
        }
        case LZ4:
        {
            if (input_size > static_cast<unsigned long long>(std::numeric_limits<int>::max()) || output_size > static_cast<unsigned long long>(std::numeric_limits<int>::max()))
            {
                return false;
            }
            const int written = LZ4_decompress_safe(static_cast<const char*>(input), static_cast<char*>(output), static_cast<int>(input_size),
                                                    static_cast<int>(output_size));
            return written >= 0 && static_cast<unsigned long long>(written) == output_size;
        }
        default:
            return false;
    }
}

} // namespace gfx::assets::codecs
