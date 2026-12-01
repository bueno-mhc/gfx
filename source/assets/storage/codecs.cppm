/// @file codecs.cppm
/// @brief Checksums and compression of the asset storage layer: XXH3 (64 and 128 bits; xxHash), zstd and LZ4 block
///        compression. Decompression writes exactly the size the caller expects (the pack's chunk table says it) straight
///        into the caller's memory, and allocates nothing after a thread's first zstd chunk.
export module gfx.assets.storage:codecs;

import std;
import gfx.assets.enums;

export namespace gfx::assets
{

/// @brief A 128-bit hash.
struct Hash128
{
    std::uint64_t high = 0; ///< The first 64 bits.
    std::uint64_t low = 0;  ///< The last 64 bits.

    [[nodiscard]] constexpr auto operator<=>(const Hash128&) const noexcept = default;
};

/// @brief XXH3 (64 bits) of @p bytes: pack chunk and metadata checksums, path hashes.
[[nodiscard]] auto xxh3_64(std::span<const std::byte> bytes) noexcept -> std::uint64_t;

/// @brief XXH3 (128 bits) of @p bytes: content addresses (derived-data cache keys).
[[nodiscard]] auto xxh3_128(std::span<const std::byte> bytes) noexcept -> Hash128;

/// @brief Largest output compress() may write for @p size bytes (0 for a kind that cannot take that many).
[[nodiscard]] auto compress_bound(CompressionKind kind,
                                  std::size_t size) noexcept -> std::size_t;

/// @brief Compresses @p input into @p output (at least compress_bound() bytes) at @p level (zstd 1–22, LZ4 0 fast or 1–12
///        high compression); returns the bytes written, 0 on failure. Deterministic for a kind, a level and an input.
[[nodiscard]] auto compress(CompressionKind kind,
                            int level,
                            std::span<const std::byte> input,
                            std::span<std::byte> output) noexcept -> std::size_t;

/// @brief Decompresses @p input into exactly @p output.size() bytes; false when the input is damaged or does not
///        decompress to exactly that size (NONE copies, and needs equal sizes).
[[nodiscard]] auto decompress(CompressionKind kind,
                              std::span<const std::byte> input,
                              std::span<std::byte> output) noexcept -> bool;

} // namespace gfx::assets
