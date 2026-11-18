/// @file binary.cppm
/// @brief What the libraries' binary formats share (the UI's `.uiatlas`, the animation library's `.gfxanim`): little-endian
///        loads and stores of fixed-size values, alignment, and the xxHash64 checksum (Yann Collet's XXH64), all usable in
///        constant expressions so that embedded assets are verified by the compiler. Moved here from gfx.ui.atlas_format,
///        which re-exports xxhash64 under its old name.
export module gfx.core.binary;

import std;

export namespace gfx
{

/// @brief A value the formats store: unsigned and signed integers of 8 to 64 bits, and 32-bit floats.
template<class Value>
concept StoredValue = std::same_as<Value, std::uint8_t> || std::same_as<Value, std::uint16_t> || std::same_as<Value, std::uint32_t>
                      || std::same_as<Value, std::uint64_t> || std::same_as<Value, std::int8_t> || std::same_as<Value, std::int16_t>
                      || std::same_as<Value, std::int32_t> || std::same_as<Value, std::int64_t> || std::same_as<Value, float>;

/// @brief The little-endian value at @p offset of @p bytes (which must hold it).
template<StoredValue Value>
[[nodiscard]] constexpr auto
load_little_endian(std::span<const std::byte> bytes,
                   std::size_t offset) noexcept -> Value
{
    if constexpr (std::same_as<Value, float>)
    {
        return std::bit_cast<float>(load_little_endian<std::uint32_t>(bytes, offset));
    }
    else if constexpr (std::is_signed_v<Value>)
    {
        return std::bit_cast<Value>(load_little_endian<std::make_unsigned_t<Value>>(bytes, offset));
    }
    else
    {
        // Assemble the bytes, least significant first.
        Value value = 0;
        for (std::size_t index = 0; index < sizeof(Value); ++index)
        {
            value |= static_cast<Value>(static_cast<Value>(std::to_integer<std::uint8_t>(bytes[offset + index])) << (8 * index));
        }
        return value;
    }
}

/// @brief Stores @p value little-endian at @p offset of @p bytes (which must have room for it).
template<StoredValue Value>
constexpr void
store_little_endian(std::span<std::byte> bytes,
                    std::size_t offset,
                    Value value) noexcept
{
    if constexpr (std::same_as<Value, float>)
    {
        store_little_endian(bytes, offset, std::bit_cast<std::uint32_t>(value));
    }
    else if constexpr (std::is_signed_v<Value>)
    {
        store_little_endian(bytes, offset, std::bit_cast<std::make_unsigned_t<Value>>(value));
    }
    else
    {
        // Least significant byte first.
        for (std::size_t index = 0; index < sizeof(Value); ++index)
        {
            bytes[offset + index] = static_cast<std::byte>((value >> (8 * index)) & 0xFFU);
        }
    }
}

/// @brief @p size rounded up to a multiple of @p alignment (a power of two or any positive value).
[[nodiscard]] constexpr auto
align_up(std::uint64_t size,
         std::uint64_t alignment) noexcept -> std::uint64_t
{
    return (size + alignment - 1) / alignment * alignment;
}

/// @brief XXH64 of @p bytes with @p seed (the xxHash algorithm by Yann Collet): the checksum of the binary formats,
///        computed at run time by writers and readers, and in constant expressions.
[[nodiscard]] constexpr auto
xxhash64(std::span<const std::byte> bytes,
         std::uint64_t seed = 0) noexcept -> std::uint64_t
{
    constexpr std::uint64_t PRIME_1 = 0x9E3779B185EBCA87ULL;
    constexpr std::uint64_t PRIME_2 = 0xC2B2AE3D27D4EB4FULL;
    constexpr std::uint64_t PRIME_3 = 0x165667B19E3779F9ULL;
    constexpr std::uint64_t PRIME_4 = 0x85EBCA77C2B2AE63ULL;
    constexpr std::uint64_t PRIME_5 = 0x27D4EB2F165667C5ULL;
    const auto round = [](std::uint64_t accumulator, std::uint64_t input) constexpr
    {
        accumulator += input * PRIME_2;
        return std::rotl(accumulator, 31) * PRIME_1;
    };
    const auto merge = [&](std::uint64_t accumulator, std::uint64_t value) constexpr
    {
        accumulator ^= round(0, value);
        return accumulator * PRIME_1 + PRIME_4;
    };
    const std::size_t size = bytes.size();
    std::size_t offset = 0;
    std::uint64_t hash = 0;

    // Stripes of 32 bytes into four lanes.
    if (size >= 32)
    {
        std::uint64_t lane_1 = seed + PRIME_1 + PRIME_2;
        std::uint64_t lane_2 = seed + PRIME_2;
        std::uint64_t lane_3 = seed;
        std::uint64_t lane_4 = seed - PRIME_1;
        for (; offset + 32 <= size; offset += 32)
        {
            lane_1 = round(lane_1, load_little_endian<std::uint64_t>(bytes, offset));
            lane_2 = round(lane_2, load_little_endian<std::uint64_t>(bytes, offset + 8));
            lane_3 = round(lane_3, load_little_endian<std::uint64_t>(bytes, offset + 16));
            lane_4 = round(lane_4, load_little_endian<std::uint64_t>(bytes, offset + 24));
        }
        hash = std::rotl(lane_1, 1) + std::rotl(lane_2, 7) + std::rotl(lane_3, 12) + std::rotl(lane_4, 18);
        hash = merge(hash, lane_1);
        hash = merge(hash, lane_2);
        hash = merge(hash, lane_3);
        hash = merge(hash, lane_4);
    }
    else
    {
        hash = seed + PRIME_5;
    }
    hash += size;

    // The remaining bytes: 8, then 4, then 1 at a time.
    for (; offset + 8 <= size; offset += 8)
    {
        hash ^= round(0, load_little_endian<std::uint64_t>(bytes, offset));
        hash = std::rotl(hash, 27) * PRIME_1 + PRIME_4;
    }
    if (offset + 4 <= size)
    {
        hash ^= static_cast<std::uint64_t>(load_little_endian<std::uint32_t>(bytes, offset)) * PRIME_1;
        hash = std::rotl(hash, 23) * PRIME_2 + PRIME_3;
        offset += 4;
    }
    for (; offset < size; ++offset)
    {
        hash ^= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(bytes[offset])) * PRIME_5;
        hash = std::rotl(hash, 11) * PRIME_1;
    }

    // Avalanche.
    hash ^= hash >> 33;
    hash *= PRIME_2;
    hash ^= hash >> 29;
    hash *= PRIME_3;
    hash ^= hash >> 32;
    return hash;
}

} // namespace gfx
