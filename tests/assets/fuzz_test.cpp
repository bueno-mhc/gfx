// A deterministic mutation fuzzer of the storage layer's readers (libFuzzer needs Clang; MinGW GCC has no sanitizers:
// docs/asset-manager-design.md Q4). Mutated packs — bit flips, byte changes, truncations, insertions, section-table and
// record edits — are parsed as they are and resealed (checksums recomputed, so the structure checks are reached), and a
// pack accepted is read whole: every lookup and chunk must stay in bounds and every chunk decode either succeed with the
// exact size or report CORRUPT. Paths: random bytes normalized, the result normalized again unchanged. GFX_FUZZ_ITERATIONS
// sets the mutations per seed (default 400), GFX_FUZZ_SEED the first seed.
#include <gtest/gtest.h>

import std;
import gfx.core.binary;
import gfx.assets;
import gfx.tests.assets_support;

namespace
{

using namespace gfx;
using namespace gfx::assets;

auto
environment_number(const char* name,
                   std::uint64_t fallback) -> std::uint64_t
{
    const char* value = std::getenv(name);
    if (value == nullptr)
    {
        return fallback;
    }
    std::uint64_t number = fallback;
    std::from_chars(value, value + std::strlen(value), number);
    return number;
}

/// A valid pack of a few entries of every compression, with paths.
auto
seed_pack(std::uint64_t seed) -> std::vector<std::byte>
{
    std::vector<std::byte> pack;
    PackWriter writer{pack, {.chunk_bytes = 4096, .entry_alignment = 64}};
    std::vector<std::vector<std::byte>> contents;
    for (std::uint64_t index = 0; index < 6; ++index)
    {
        contents.push_back(index % 2 == 0 ? gfx::tests::prose(500 + index * 3000, seed + index) : gfx::tests::noise(100 + index * 700, seed + index));
    }
    for (std::uint64_t index = 0; index < contents.size(); ++index)
    {
        writer.add({.guid = gfx::tests::guid(index, seed),
                    .variant = static_cast<std::uint32_t>(index % 2),
                    .type = asset_type_id<gfx::tests::TestBlob>(),
                    .path = index % 3 == 2 ? std::string_view{} : std::string_view{index % 2 == 0 ? "a/b.bin" : "c/d.bin"},
                    .compression = static_cast<CompressionKind>(index % 3),
                    .bytes = contents[index]});
    }
    // Paths must be unique per pack only within a mount's lookups: the writer accepts repeats; the index keeps both.
    static_cast<void>(writer.finish());
    return pack;
}

/// One random change to @p pack.
void
mutate(std::vector<std::byte>& pack,
       std::mt19937_64& random)
{
    if (pack.empty())
    {
        pack.push_back(std::byte{0});
        return;
    }
    const std::uint64_t metadata = pack.size() >= 32 ? load_little_endian<std::uint64_t>(pack, 24) : 0;
    const auto position = [&] { return static_cast<std::size_t>(random() % pack.size()); };
    const auto metadata_position = [&]
    {
        return metadata < pack.size() ? static_cast<std::size_t>(metadata + random() % (pack.size() - metadata)) : position();
    };
    switch (random() % 9)
    {
        case 0:
            pack[position()] ^= static_cast<std::byte>(1U << (random() % 8));
            break;
        case 1:
            pack[metadata_position()] = static_cast<std::byte>(random() & 0xFFU);
            break;
        case 2:
            pack.resize(static_cast<std::size_t>(random() % pack.size()));
            break;
        case 3:
            pack.insert(pack.begin() + static_cast<std::ptrdiff_t>(position()), static_cast<std::byte>(random() & 0xFFU));
            break;
        case 4:
        {
            // A 32-bit field of the metadata set to an extreme.
            const std::size_t at = metadata_position() & ~std::size_t{3};
            if (at + 4 <= pack.size())
            {
                constexpr std::array<std::uint32_t, 6> EXTREMES{0, 1, 0x7FFFFFFF, 0xFFFFFFFF, 0x10000, 0xFFFFFFF0};
                store_little_endian<std::uint32_t>(pack, at, EXTREMES[random() % EXTREMES.size()]);
            }
            break;
        }
        case 5:
        {
            // A 64-bit field of the metadata set to an extreme.
            const std::size_t at = metadata_position() & ~std::size_t{7};
            if (at + 8 <= pack.size())
            {
                constexpr std::array<std::uint64_t, 5> EXTREMES{0, 1, 0xFFFFFFFFFFFFFFFFULL, 1ULL << 40U, 0x8000000000000000ULL};
                store_little_endian<std::uint64_t>(pack, at, EXTREMES[random() % EXTREMES.size()]);
            }
            break;
        }
        case 6:
        {
            // A header field set at random.
            const std::size_t at = static_cast<std::size_t>(random() % 7) * 8;
            if (at + 8 <= pack.size())
            {
                store_little_endian<std::uint64_t>(pack, at, random());
            }
            break;
        }
        case 7:
        {
            // A range of the metadata copied over another (records duplicated, shifted).
            const std::size_t from = metadata_position();
            const std::size_t to = metadata_position();
            const std::size_t length = std::min<std::size_t>({static_cast<std::size_t>(random() % 64), pack.size() - from, pack.size() - to});
            std::copy_n(pack.begin() + static_cast<std::ptrdiff_t>(from), length, pack.begin() + static_cast<std::ptrdiff_t>(to));
            break;
        }
        default:
            pack[position()] = std::byte{0};
            break;
    }
}

/// Uses a pack that parsed: every entry, chunk and path lookup, every chunk decoded.
auto
exercise(const PackView& view,
         std::span<const std::byte> pack) -> std::uint64_t
{
    std::uint64_t decoded = 0;
    for (std::uint32_t index = 0; index < view.entry_count(); ++index)
    {
        const PackEntry entry = view.entry(index);
        EXPECT_EQ(view.find({.guid = entry.guid, .variant = entry.variant}), index);
        if (!entry.path.empty())
        {
            // The path index is optional (an entry may have a path nothing indexes); what a lookup finds has that path.
            if (const std::optional<std::uint32_t> found = view.find_path(entry.path))
            {
                EXPECT_EQ(view.entry(*found).path, entry.path);
            }
        }
        const auto [first, end] = view.data_range(index);
        EXPECT_LE(first, end);
        EXPECT_LE(end, pack.size());
        for (std::uint32_t chunk = entry.first_chunk; chunk < entry.first_chunk + entry.chunk_count; ++chunk)
        {
            const PackChunk piece = view.chunk(chunk);
            EXPECT_LE(piece.offset + piece.stored_bytes, pack.size());
            std::vector<std::byte> output(piece.bytes);
            const AssetErrorCode result = decode_chunk(piece, pack.subspan(static_cast<std::size_t>(piece.offset), piece.stored_bytes), output);
            EXPECT_TRUE(result == AssetErrorCode::NONE || result == AssetErrorCode::CORRUPT);
            decoded += result == AssetErrorCode::NONE ? 1 : 0;
        }
    }
    return decoded;
}

TEST(AssetFuzzTest, MutatedPacksAreRefusedOrReadSafely)
{
    const std::uint64_t iterations = environment_number("GFX_FUZZ_ITERATIONS", 400);
    const std::uint64_t first_seed = environment_number("GFX_FUZZ_SEED", 1);
    std::uint64_t accepted = 0;
    std::uint64_t refused = 0;
    std::uint64_t decoded = 0;
    std::map<PackProblem, std::uint64_t> problems;
    for (std::uint64_t seed = first_seed; seed < first_seed + 8; ++seed)
    {
        const std::vector<std::byte> original = seed_pack(seed);
        ASSERT_TRUE(PackView::parse(original));
        std::mt19937_64 random{seed};
        for (std::uint64_t iteration = 0; iteration < iterations; ++iteration)
        {
            std::vector<std::byte> pack = original;
            const std::uint64_t mutations = 1 + random() % 4;
            for (std::uint64_t count = 0; count < mutations; ++count)
            {
                mutate(pack, random);
            }
            for (const bool reseal : {false, true})
            {
                if (reseal)
                {
                    gfx::tests::reseal_pack(pack);
                }
                const std::expected<PackView, PackReadError> view = PackView::parse(pack);
                if (view)
                {
                    ++accepted;
                    decoded += exercise(*view, pack);
                }
                else
                {
                    ++refused;
                    ++problems[view.error().problem];
                }
            }
        }
        std::cout << std::format("seed {} done ({} accepted, {} refused)\n", seed, accepted, refused) << std::flush;
    }
    std::cout << std::format("{} accepted ({} chunks decoded), {} refused\n", accepted, decoded, refused);
    for (const auto& [problem, count] : problems)
    {
        std::cout << std::format("  {}: {}\n", gfx::to_string(problem), count);
    }
    EXPECT_GT(refused, 0U);
    EXPECT_GT(problems.size(), 5U);
}

TEST(AssetFuzzTest, RandomPathsNormalizeToAFixedPoint)
{
    // Random bytes (biased towards separators, dots, letters): a normalized path normalizes to itself, never holds what
    // normalization refuses, and fits the limit.
    const std::uint64_t iterations = environment_number("GFX_FUZZ_ITERATIONS", 400) * 50;
    std::mt19937_64 random{environment_number("GFX_FUZZ_SEED", 1)};
    constexpr std::string_view ALPHABET = "abcXYZ/\\.:.. *?\x01\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80\xFF";
    std::uint64_t accepted = 0;
    for (std::uint64_t iteration = 0; iteration < iterations; ++iteration)
    {
        std::string path;
        const std::uint64_t length = random() % 40;
        for (std::uint64_t index = 0; index < length; ++index)
        {
            path.push_back(ALPHABET[random() % ALPHABET.size()]);
        }
        const std::expected<std::string, PathProblem> normalized = normalize_path(path);
        if (!normalized)
        {
            continue;
        }
        ++accepted;
        ASSERT_EQ(normalize_path(*normalized), *normalized) << path;
        EXPECT_FALSE(normalized->starts_with('/'));
        EXPECT_EQ(normalized->find('\\'), std::string::npos);
        EXPECT_EQ(normalized->find("//"), std::string::npos);
        EXPECT_LE(normalized->size(), MAXIMUM_ASSET_PATH_BYTES);
    }
    EXPECT_GT(accepted, iterations / 200);
}

} // namespace
