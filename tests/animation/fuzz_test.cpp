// The importers and the asset compiler under a deterministic mutation fuzzer (MinGW GCC has neither libFuzzer nor
// sanitizers): each source the import tests write (glTF, FBX, OBJ, BVH, Collada) mutated — bits flipped, bytes overwritten
// with boundary values, ranges deleted, duplicated or moved, the end cut — and given to every importer that reads its
// format; whatever imports is compiled, and whatever compiles must read back as a valid asset. Nothing may crash; refusals
// are the expected outcome. The `.gfxanim` reader's own fuzzing is AnimationAssetSectionsTest's random damage.
// GFX_FUZZ_ITERATIONS sets the mutations per source (default 200: a CTest run; a long campaign runs tens of thousands);
// GFX_FUZZ_ONLY="<source> by <importer>" (or a part of it) runs the matching campaigns only; long campaigns print their
// progress every 1 000 mutations (where a crash or a hang happened).
#include <gtest/gtest.h>

import std;
import gfx.animation;
import gfx.animation.import;
import gfx.tests.animation_import_support;

namespace
{

using namespace gfx;
using namespace gfx::animation;

/// Mutations per source: GFX_FUZZ_ITERATIONS, else 200.
auto
iterations() -> std::uint32_t
{
    if (const char* text = std::getenv("GFX_FUZZ_ITERATIONS"))
    {
        std::uint32_t value = 0;
        if (std::from_chars(text, text + std::strlen(text), value).ec == std::errc{} && value > 0)
        {
            return value;
        }
    }
    return 200;
}

/// @p source with one to four random mutations.
auto
mutated(std::span<const std::byte> source,
        std::mt19937& generator) -> std::vector<std::byte>
{
    std::vector<std::byte> bytes(source.begin(), source.end());
    const auto random_index = [&](std::size_t size) {
        return std::uniform_int_distribution<std::size_t>{0, size == 0 ? 0 : size - 1}(generator);
    };
    constexpr std::array<std::uint8_t, 10> BOUNDARIES{0x00, 0x01, 0x7F, 0x80, 0xFF, 0xFE, '"', '{', '}', '-'};
    const int count = std::uniform_int_distribution<int>{1, 4}(generator);
    for (int mutation = 0; mutation < count && !bytes.empty(); ++mutation)
    {
        switch (std::uniform_int_distribution<int>{0, 5}(generator))
        {
            case 0:
            {
                // A bit flipped.
                std::byte& target = bytes[random_index(bytes.size())];
                target ^= static_cast<std::byte>(1U << std::uniform_int_distribution<unsigned>{0, 7}(generator));
                break;
            }
            case 1:
            {
                // A byte replaced by a boundary value.
                bytes[random_index(bytes.size())] = static_cast<std::byte>(BOUNDARIES[random_index(BOUNDARIES.size())]);
                break;
            }
            case 2:
            {
                // A range deleted.
                const std::size_t first = random_index(bytes.size());
                const std::size_t length = std::min(bytes.size() - first, std::uniform_int_distribution<std::size_t>{1, 64}(generator));
                bytes.erase(bytes.begin() + static_cast<std::ptrdiff_t>(first), bytes.begin() + static_cast<std::ptrdiff_t>(first + length));
                break;
            }
            case 3:
            {
                // A range duplicated in place.
                const std::size_t first = random_index(bytes.size());
                const std::size_t length = std::min(bytes.size() - first, std::uniform_int_distribution<std::size_t>{1, 64}(generator));
                const std::vector<std::byte> copy(bytes.begin() + static_cast<std::ptrdiff_t>(first), bytes.begin() + static_cast<std::ptrdiff_t>(first + length));
                bytes.insert(bytes.begin() + static_cast<std::ptrdiff_t>(first), copy.begin(), copy.end());
                break;
            }
            case 4:
            {
                // A range copied over another place.
                const std::size_t from = random_index(bytes.size());
                const std::size_t to = random_index(bytes.size());
                const std::size_t length = std::min({bytes.size() - from, bytes.size() - to, std::uniform_int_distribution<std::size_t>{1, 32}(generator)});
                std::copy_n(bytes.begin() + static_cast<std::ptrdiff_t>(from), length, bytes.begin() + static_cast<std::ptrdiff_t>(to));
                break;
            }
            default:
            {
                // The end cut.
                bytes.resize(random_index(bytes.size()));
                break;
            }
        }
    }
    return bytes;
}

/// What a campaign saw.
struct Outcomes
{
    std::uint32_t refused = 0;
    std::uint32_t imported = 0;
    std::uint32_t compiled = 0;
};

/// @p count mutations of @p source (named @p name) given to @p importer; every compiled asset read back.
auto
campaign(const ImporterPlugin& importer,
         std::string_view name,
         std::span<const std::byte> source,
         std::uint32_t count,
         std::uint32_t seed) -> Outcomes
{
    Outcomes outcomes;
    std::mt19937 generator{seed};
    for (std::uint32_t iteration = 0; iteration < count; ++iteration)
    {
        if (count > 1000 && iteration % 1000 == 0)
        {
            std::println("  {} by {}: mutation {}", name, importer.name(), iteration);
            std::fflush(stdout);
        }
        const std::vector<std::byte> bytes = mutated(source, generator);
        std::expected<ImportedScene, ImportError> scene = importer.import({.path = std::string{name}, .bytes = bytes});
        if (!scene)
        {
            ++outcomes.refused;
            continue;
        }
        ++outcomes.imported;
        AnimationAssetWriter writer;
        const std::array scenes{std::move(*scene)};
        try
        {
            if (!compile_asset(scenes, {}, writer, iteration))
            {
                continue;
            }
        }
        catch (const AnimationError&)
        {
            // A scene the compiler finds inconsistent: refused by name, not a crash.
            continue;
        }
        const std::vector<std::byte> blob = writer.write();
        const std::expected<AnimationAssetView, AssetReadError> view = AnimationAssetView::parse(blob);
        EXPECT_TRUE(view.has_value()) << importer.name() << " on " << name << ", mutation " << iteration << ": a compiled asset that does not read back: "
                                      << (view ? std::string{} : describe_asset_error(view.error()));
        outcomes.compiled += view ? 1U : 0U;
    }
    return outcomes;
}

/// The sources, each with the importers of its format.
struct Source
{
    std::string_view name;
    std::vector<std::byte> bytes;
    std::vector<std::unique_ptr<ImporterPlugin>> importers;
};

auto
sources() -> std::vector<Source>
{
    std::vector<Source> list;
    const auto add = [&](std::string_view name, std::string text, bool own_importer) {
        Source& source = list.emplace_back(Source{.name = name, .bytes = gfx::tests::as_bytes(text), .importers = {}});
        if (own_importer && name.ends_with(".gltf"))
        {
            source.importers.push_back(make_gltf_importer());
        }
        if (own_importer && (name.ends_with(".fbx") || name.ends_with(".obj")))
        {
            source.importers.push_back(make_fbx_importer());
        }
        source.importers.push_back(make_assimp_importer());
    };
    add("fuzz.gltf", gfx::tests::test_gltf(), true);
    add("fuzz.fbx", gfx::tests::test_fbx(), true);
    add("fuzz.obj", gfx::tests::test_obj(), true);
    add("fuzz.bvh", gfx::tests::test_bvh(), false);
    add("fuzz.dae", gfx::tests::test_collada(), false);
    return list;
}

} // namespace

TEST(AnimationFuzzTest, MutatedSourcesAreRefusedOrImportedIntoAssetsThatReadBack)
{
    const std::uint32_t count = iterations();
    std::uint32_t seed = 1;
    for (const Source& source : sources())
    {
        for (const std::unique_ptr<ImporterPlugin>& importer : source.importers)
        {
            const std::uint32_t campaign_seed = seed++;
            const std::string title = std::format("{} by {}", source.name, importer->name());
            const char* only = std::getenv("GFX_FUZZ_ONLY");
            if (only != nullptr && !title.contains(only))
            {
                continue;
            }
            const Outcomes outcomes = campaign(*importer, source.name, source.bytes, count, campaign_seed);
            std::println("{} by {}: {} mutations, {} refused, {} imported, {} compiled and read back", source.name, importer->name(), count,
                         outcomes.refused, outcomes.imported, outcomes.compiled);
            EXPECT_EQ(outcomes.refused + outcomes.imported, count);
        }
    }
}
