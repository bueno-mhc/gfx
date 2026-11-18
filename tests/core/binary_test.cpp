// gfx.core.binary: little-endian loads and stores of every stored type (in constant expressions too), alignment, and
// xxhash64's known values (the UI's tests check it against the reference implementation byte for byte).
#include <gtest/gtest.h>

import std;
import gfx.core.binary;

namespace
{

using namespace gfx;

/// @p value stored then loaded back from a buffer, at compile time or at run time.
template<StoredValue Value>
constexpr auto
round_trip(Value value) -> Value
{
    std::array<std::byte, 16> bytes{};
    store_little_endian(std::span{bytes}, 3, value);
    return load_little_endian<Value>(bytes, 3);
}

static_assert(round_trip(std::uint8_t{0xAB}) == 0xAB);
static_assert(round_trip(std::uint16_t{0xABCD}) == 0xABCD);
static_assert(round_trip(std::uint32_t{0x89ABCDEF}) == 0x89ABCDEF);
static_assert(round_trip(std::uint64_t{0x0123456789ABCDEF}) == 0x0123456789ABCDEF);
static_assert(round_trip(std::int8_t{-5}) == -5);
static_assert(round_trip(std::int16_t{-1234}) == -1234);
static_assert(round_trip(std::int32_t{-123456789}) == -123456789);
static_assert(round_trip(std::int64_t{-1}) == -1);
static_assert(round_trip(-2.5F) == -2.5F);
static_assert(align_up(0, 16) == 0 && align_up(1, 16) == 16 && align_up(16, 16) == 16 && align_up(17, 8) == 24);
static_assert(xxhash64({}) == 0xEF46DB3751D8E999ULL, "XXH64 of nothing with seed 0");

TEST(BinaryTest, ValuesAreStoredLeastSignificantByteFirst)
{
    std::array<std::byte, 8> bytes{};
    store_little_endian(std::span{bytes}, 0, std::uint32_t{0x01020304});
    EXPECT_EQ(bytes[0], std::byte{0x04});
    EXPECT_EQ(bytes[1], std::byte{0x03});
    EXPECT_EQ(bytes[2], std::byte{0x02});
    EXPECT_EQ(bytes[3], std::byte{0x01});
    store_little_endian(std::span{bytes}, 4, 1.0F);
    EXPECT_EQ(load_little_endian<std::uint32_t>(bytes, 4), 0x3F800000U);
}

TEST(BinaryTest, XxHash64IsTheSameAtRunTimeAndCompileTime)
{
    static constexpr std::string_view TEXT = "The quick brown fox jumps over the lazy dog: a text longer than one stripe of 32 bytes.";
    constexpr std::uint64_t AT_COMPILE_TIME = [] {
        std::array<std::byte, TEXT.size()> bytes{};
        std::ranges::transform(TEXT, bytes.begin(), [](char character) { return static_cast<std::byte>(character); });
        return xxhash64(bytes, 7);
    }();
    const std::span<const std::byte> bytes = std::as_bytes(std::span{TEXT});
    EXPECT_EQ(xxhash64(bytes, 7), AT_COMPILE_TIME);
    EXPECT_NE(xxhash64(bytes, 7), xxhash64(bytes, 8)) << "the seed matters";
}

} // namespace
