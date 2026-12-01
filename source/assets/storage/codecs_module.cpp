// The storage layer's checksums and compression: forwards to the plain translation unit codecs.cpp (xxHash, zstd, LZ4).
module;

#include "codecs.hpp"

module gfx.assets.storage;

import std;
import gfx.assets.enums;

namespace gfx::assets
{

auto
xxh3_64(std::span<const std::byte> bytes) noexcept -> std::uint64_t
{
    return codecs::xxh3_64(bytes.data(), bytes.size());
}

auto
xxh3_128(std::span<const std::byte> bytes) noexcept -> Hash128
{
    Hash128 hash{};
    codecs::xxh3_128(bytes.data(), bytes.size(), &hash.high, &hash.low);
    return hash;
}

auto
compress_bound(CompressionKind kind,
               std::size_t size) noexcept -> std::size_t
{
    return static_cast<std::size_t>(codecs::compress_bound(std::to_underlying(kind), size));
}

auto
compress(CompressionKind kind,
         int level,
         std::span<const std::byte> input,
         std::span<std::byte> output) noexcept -> std::size_t
{
    if (kind == CompressionKind::NONE)
    {
        if (output.size() < input.size())
        {
            return 0;
        }
        std::ranges::copy(input, output.begin());
        return input.size();
    }
    return static_cast<std::size_t>(codecs::compress(std::to_underlying(kind), level, input.data(), input.size(), output.data(), output.size()));
}

auto
decompress(CompressionKind kind,
           std::span<const std::byte> input,
           std::span<std::byte> output) noexcept -> bool
{
    return codecs::decompress(std::to_underlying(kind), input.data(), input.size(), output.data(), output.size());
}

} // namespace gfx::assets
