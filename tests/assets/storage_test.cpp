// The storage layer: checksums, compression, paths, the pack format (round trips, determinism, every validation), chunk
// damage, IO backends (completion port and thread pool, buffered and unbuffered), fault injection, the read planner,
// mapped files, the virtual filesystem (overlays, unmounting, paths, directories, damaged packs) and PackAssetSource
// under the asset manager.
#include <gtest/gtest.h>

import std;
import gfx.core.binary;
import gfx.assets;
import gfx.tests.assets_support;

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::guid;
using gfx::tests::noise;
using gfx::tests::prose;
using gfx::tests::ScratchDirectory;
using gfx::tests::TestBlob;
using gfx::tests::TestNumber;

/// The current test's name, for its scratch directory.
auto
test_name() -> std::string
{
    const ::testing::TestInfo* info = ::testing::UnitTest::GetInstance()->current_test_info();
    return std::format("{}_{}", info->test_suite_name(), info->name());
}

// ================================================================================================= Checksums, compression

TEST(AssetStorageTest, ChecksumsAreXxh3)
{
    // The empty input's XXH3 (published test vector), and inputs one bit apart hashing far apart.
    EXPECT_EQ(xxh3_64({}), 0x2D06800538D394C2ULL);
    const std::vector<std::byte> bytes = noise(1000, 1);
    std::vector<std::byte> flipped = bytes;
    flipped[500] ^= std::byte{1};
    EXPECT_NE(xxh3_64(bytes), xxh3_64(flipped));
    EXPECT_EQ(xxh3_64(bytes), xxh3_64(bytes));
    EXPECT_NE(xxh3_128(bytes), xxh3_128(flipped));
    EXPECT_EQ(std::popcount(xxh3_64(bytes) ^ xxh3_64(flipped)) > 16, true);
}

TEST(AssetStorageTest, CompressionRoundTripsAndRefusesDamage)
{
    for (const CompressionKind kind : {CompressionKind::NONE, CompressionKind::ZSTD, CompressionKind::LZ4})
    {
        for (const std::size_t size : {std::size_t{1}, std::size_t{1000}, std::size_t{128 * 1024}, std::size_t{1024 * 1024}})
        {
            for (const bool compressible : {false, true})
            {
                const std::vector<std::byte> input = compressible ? prose(size, size) : noise(size, size);
                std::vector<std::byte> stored(compress_bound(kind, size));
                const std::size_t written = compress(kind, kind == CompressionKind::ZSTD ? 3 : 0, input, stored);
                ASSERT_GT(written, 0U) << to_string(kind) << " " << size;
                stored.resize(written);
                if (compressible && kind != CompressionKind::NONE && size >= 1000)
                {
                    EXPECT_LT(written, size / 2) << to_string(kind) << " " << size;
                }
                std::vector<std::byte> output(size);
                ASSERT_TRUE(decompress(kind, stored, output)) << to_string(kind) << " " << size;
                EXPECT_EQ(output, input);

                // Another expected size, or damaged bytes, refused (or, for stored bytes, a mismatch detected later by the checksum).
                std::vector<std::byte> wrong(size + 1);
                EXPECT_FALSE(decompress(kind, stored, wrong));
                if (kind != CompressionKind::NONE)
                {
                    std::vector<std::byte> damaged = stored;
                    damaged.resize(damaged.size() / 2);
                    EXPECT_FALSE(decompress(kind, damaged, output)) << to_string(kind) << " " << size;
                }
            }
        }
    }
    std::vector<std::byte> stored(compress_bound(CompressionKind::LZ4, 100000));
    const std::vector<std::byte> input = prose(100000, 9);
    const std::size_t fast = compress(CompressionKind::LZ4, 0, input, stored);
    const std::size_t high = compress(CompressionKind::LZ4, 9, input, stored);
    EXPECT_LE(high, fast);
}

// ================================================================================================= Paths

TEST(AssetStorageTest, PathsAreNormalizedOrRefused)
{
    const auto normalized = [](std::string_view path) { return normalize_path(path); };
    EXPECT_EQ(normalized("Textures\\Rock.PNG"), "textures/rock.png");
    EXPECT_EQ(normalized("a//B/./c/"), "a/b/c");
    EXPECT_EQ(normalized("./x"), "x");
    EXPECT_EQ(normalized("Écran/Ünïcode.TXT"), "Écran/Ünïcode.txt");
    EXPECT_EQ(normalized("../a").error_or(PathProblem::EMPTY), PathProblem::PARENT_REFERENCE);
    EXPECT_EQ(normalized("a/../b").error_or(PathProblem::EMPTY), PathProblem::PARENT_REFERENCE);
    EXPECT_EQ(normalized("a\\..\\b").error_or(PathProblem::EMPTY), PathProblem::PARENT_REFERENCE);
    EXPECT_EQ(normalized("/a").error_or(PathProblem::EMPTY), PathProblem::ROOTED);
    EXPECT_EQ(normalized("\\\\server\\share").error_or(PathProblem::EMPTY), PathProblem::ROOTED);
    EXPECT_EQ(normalized("C:/windows").error_or(PathProblem::EMPTY), PathProblem::DRIVE_LETTER);
    EXPECT_EQ(normalized("a:b").error_or(PathProblem::EMPTY), PathProblem::DRIVE_LETTER); // drive-relative on Windows
    EXPECT_EQ(normalized("ab:c").error_or(PathProblem::EMPTY), PathProblem::CONTROL_CHARACTER);
    EXPECT_EQ(normalized("a\x01").error_or(PathProblem::EMPTY), PathProblem::CONTROL_CHARACTER);
    EXPECT_EQ(normalized("what?").error_or(PathProblem::EMPTY), PathProblem::CONTROL_CHARACTER);
    EXPECT_EQ(normalized("").error_or(PathProblem::ROOTED), PathProblem::EMPTY);
    EXPECT_EQ(normalized("./").error_or(PathProblem::ROOTED), PathProblem::EMPTY);
    EXPECT_EQ(normalized("\xC3\x28").error_or(PathProblem::EMPTY), PathProblem::INVALID_UTF8);
    EXPECT_EQ(normalized("\xC0\xAF").error_or(PathProblem::EMPTY), PathProblem::INVALID_UTF8);
    EXPECT_EQ(normalized("\xED\xA0\x80").error_or(PathProblem::EMPTY), PathProblem::INVALID_UTF8);
    EXPECT_EQ(normalized(std::string(MAXIMUM_ASSET_PATH_BYTES + 1, 'a')).error_or(PathProblem::EMPTY), PathProblem::TOO_LONG);
    EXPECT_TRUE(normalized(std::string(MAXIMUM_ASSET_PATH_BYTES, 'a')));
    EXPECT_EQ(path_hash("a/b"), xxh3_64(std::as_bytes(std::span{std::string_view{"a/b"}})));
}

// ================================================================================================= Packs

/// Entries of every shape: empty, one byte, a chunk exactly, a chunk and one byte, compressible and not, three
/// compressions, paths, variants.
struct PackFixture
{
    PackFixture()
    {
        const std::array<std::size_t, 6> sizes{0, 1, 64 * 1024, 64 * 1024 + 1, 300 * 1024, 1000};
        const std::array<CompressionKind, 3> kinds{CompressionKind::NONE, CompressionKind::ZSTD, CompressionKind::LZ4};
        for (std::uint64_t index = 0; index < 18; ++index)
        {
            const std::size_t size = sizes[index % sizes.size()];
            contents.push_back(index % 2 == 0 ? prose(size, index) : noise(size, index));
            descriptions.push_back(PackEntryDescription{.guid = guid(17 - index),
                                                        .variant = static_cast<std::uint32_t>(index % 3),
                                                        .type = asset_type_id<TestBlob>(),
                                                        .version = static_cast<std::uint16_t>(index),
                                                        .path = paths.emplace_back(std::format("Assets/Entry_{:02}.BIN", index)),
                                                        .compression = kinds[index % kinds.size()],
                                                        .level = index % 6 == 2 ? 9 : 1,
                                                        .bytes = {},
                                                        .prefetch_bytes = index});
        }
        for (std::size_t index = 0; index < descriptions.size(); ++index)
        {
            descriptions[index].bytes = contents[index];
        }
    }

    auto write(std::vector<std::byte>& pack,
               PackWriterOptions options = {.chunk_bytes = 64 * 1024}) const -> PackWriteSummary
    {
        PackWriter writer{pack, options};
        for (const PackEntryDescription& description : descriptions)
        {
            writer.add(description);
        }
        return writer.finish();
    }

    std::vector<std::vector<std::byte>> contents{};
    std::deque<std::string> paths{};
    std::vector<PackEntryDescription> descriptions{};
};

/// Every entry of @p view (a whole pack in @p pack) decoded.
auto
decode_entry(const PackView& view,
             std::span<const std::byte> pack,
             std::uint32_t index) -> std::optional<std::vector<std::byte>>
{
    const PackEntry entry = view.entry(index);
    std::vector<std::byte> output(static_cast<std::size_t>(entry.size));
    std::size_t cursor = 0;
    for (std::uint32_t chunk = entry.first_chunk; chunk < entry.first_chunk + entry.chunk_count; ++chunk)
    {
        const PackChunk piece = view.chunk(chunk);
        if (decode_chunk(piece, pack.subspan(static_cast<std::size_t>(piece.offset), piece.stored_bytes), std::span{output}.subspan(cursor, piece.bytes))
            != AssetErrorCode::NONE)
        {
            return std::nullopt;
        }
        cursor += piece.bytes;
    }
    return output;
}

TEST(AssetPackTest, PacksRoundTripEveryEntryAndAreDeterministic)
{
    const PackFixture fixture;
    std::vector<std::byte> pack;
    const PackWriteSummary summary = fixture.write(pack);
    EXPECT_EQ(summary.entries, 18U);
    EXPECT_EQ(summary.bytes, pack.size());
    EXPECT_LT(summary.stored_bytes, summary.input_bytes);

    // Parsed; every entry found by key and by path (any case), its bytes decoded back, its first chunk aligned.
    const std::expected<PackView, PackReadError> view = PackView::parse(pack);
    ASSERT_TRUE(view) << to_string(view.error().problem) << ": " << view.error().detail;
    ASSERT_EQ(view->entry_count(), 18U);
    for (std::size_t index = 0; index < fixture.descriptions.size(); ++index)
    {
        const PackEntryDescription& description = fixture.descriptions[index];
        const std::optional<std::uint32_t> found = view->find({.guid = description.guid, .variant = description.variant});
        ASSERT_TRUE(found) << index;
        const PackEntry entry = view->entry(*found);
        EXPECT_EQ(entry.type, description.type);
        EXPECT_EQ(entry.version, description.version);
        EXPECT_EQ(entry.size, description.bytes.size());
        EXPECT_EQ(entry.prefetch_bytes, description.prefetch_bytes);
        EXPECT_EQ(entry.path, *normalize_path(description.path));
        EXPECT_EQ(view->find_path(*normalize_path(std::format("ASSETS/entry_{:02}.bin", index))), found);
        if (entry.chunk_count > 0)
        {
            EXPECT_EQ(view->chunk(entry.first_chunk).offset % DEFAULT_PACK_ENTRY_ALIGNMENT, 0U);
        }
        EXPECT_EQ(decode_entry(*view, pack, *found), fixture.contents[index]) << index;
    }
    EXPECT_FALSE(view->find({.guid = guid(99)}));
    EXPECT_FALSE(view->find({.guid = guid(0), .variant = 7}));
    EXPECT_FALSE(view->find_path("assets/missing.bin"));

    // The same entries give the same bytes; to a file too.
    std::vector<std::byte> again;
    fixture.write(again);
    EXPECT_EQ(again, pack);
    const ScratchDirectory directory{test_name()};
    {
        PackWriter writer{std::filesystem::path{directory.path() / "a.gfxpack"}, {.chunk_bytes = 64 * 1024}};
        for (const PackEntryDescription& description : fixture.descriptions)
        {
            writer.add(description);
        }
        static_cast<void>(writer.finish());
    }
    std::ifstream file{directory.path() / "a.gfxpack", std::ios::binary};
    const std::vector<char> on_disk{std::istreambuf_iterator<char>{file}, {}};
    ASSERT_EQ(on_disk.size(), pack.size());
    EXPECT_TRUE(std::equal(on_disk.begin(), on_disk.end(), reinterpret_cast<const char*>(pack.data())));
}

TEST(AssetPackTest, WritersRefuseWhatAPackCannotHold)
{
    std::vector<std::byte> pack;
    const std::array<std::byte, 4> bytes{};
    {
        PackWriter writer{pack};
        writer.add({.guid = guid(1), .type = asset_type_id<TestBlob>(), .bytes = bytes});
        writer.add({.guid = guid(1), .type = asset_type_id<TestBlob>(), .bytes = bytes});
        EXPECT_THROW(static_cast<void>(writer.finish()), AssetManagerError);
    }
    PackWriter writer{pack};
    EXPECT_THROW(writer.add({.guid = AssetGuid{}, .type = asset_type_id<TestBlob>(), .bytes = bytes}), AssetManagerError);
    EXPECT_THROW(writer.add({.guid = guid(2), .type = AssetTypeId{}, .bytes = bytes}), AssetManagerError);
    EXPECT_THROW(writer.add({.guid = guid(3), .type = asset_type_id<TestBlob>(), .path = "../escape", .bytes = bytes}), AssetManagerError);
    EXPECT_THROW((PackWriter{pack, {.chunk_bytes = 0}}), AssetManagerError);
    EXPECT_THROW((PackWriter{pack, {.entry_alignment = 3}}), AssetManagerError);
}

TEST(AssetPackTest, DamagedPacksAreRefusedWithTheProblemFound)
{
    const PackFixture fixture;
    std::vector<std::byte> pack;
    fixture.write(pack);
    const auto problem_of = [](std::vector<std::byte> damaged, bool reseal) -> std::optional<PackProblem>
    {
        if (reseal)
        {
            gfx::tests::reseal_pack(damaged);
        }
        const std::expected<PackView, PackReadError> view = PackView::parse(damaged);
        return view ? std::nullopt : std::optional{view.error().problem};
    };
    const std::uint64_t metadata = load_little_endian<std::uint64_t>(pack, 24);
    const auto changed = [&](std::size_t offset, auto value)
    {
        std::vector<std::byte> copy = pack;
        store_little_endian(std::span{copy}, offset, value);
        return copy;
    };

    // Header damage.
    EXPECT_EQ(problem_of(std::vector<std::byte>(pack.begin(), pack.begin() + 63), false), PackProblem::TRUNCATED);
    EXPECT_EQ(problem_of(changed(0, std::uint8_t{'X'}), false), PackProblem::BAD_MAGIC);
    EXPECT_EQ(problem_of(changed(8, std::uint16_t{2}), false), PackProblem::UNSUPPORTED_VERSION);
    EXPECT_EQ(problem_of(changed(12, std::uint32_t{0x04030201}), false), PackProblem::WRONG_ENDIANNESS);
    EXPECT_EQ(problem_of(changed(44, std::uint32_t{1}), false), PackProblem::HEADER_CHECKSUM_MISMATCH);
    EXPECT_EQ(problem_of(std::vector<std::byte>(pack.begin(), pack.end() - 1), false), PackProblem::TRUNCATED);
    std::vector<std::byte> damaged_metadata = pack;
    damaged_metadata[static_cast<std::size_t>(metadata) + 200] ^= std::byte{1};
    EXPECT_EQ(problem_of(damaged_metadata, false), PackProblem::METADATA_CHECKSUM_MISMATCH);

    // Structural damage behind valid checksums: entries out of order, a chunk outside the data, an expansion beyond the
    // limit, a section duplicated, a required section unknown (an unknown optional one is skipped), a path out of bounds.
    const std::size_t entries = static_cast<std::size_t>(metadata) + static_cast<std::size_t>(load_little_endian<std::uint64_t>(pack, static_cast<std::size_t>(metadata) + 8));
    {
        std::vector<std::byte> unsorted = pack;
        std::copy_n(unsorted.begin() + static_cast<std::ptrdiff_t>(entries), 20, unsorted.begin() + static_cast<std::ptrdiff_t>(entries + 64));
        EXPECT_EQ(problem_of(unsorted, true), PackProblem::MALFORMED_SECTION);
    }
    const std::size_t chunks = static_cast<std::size_t>(metadata) + static_cast<std::size_t>(load_little_endian<std::uint64_t>(pack, static_cast<std::size_t>(metadata) + 32 + 8));
    EXPECT_EQ(problem_of(changed(chunks, metadata), true), PackProblem::MALFORMED_SECTION);
    EXPECT_EQ(problem_of(changed(chunks + 12, std::uint32_t{MAXIMUM_PACK_CHUNK_BYTES + 1}), true), PackProblem::MALFORMED_SECTION);
    {
        std::vector<std::byte> bomb = pack;
        for (std::uint32_t index = 0; index < 64; ++index)
        {
            const std::size_t record = chunks + index * PACK_CHUNK_RECORD_BYTES;
            if (std::to_integer<std::uint8_t>(bomb[record + 24]) != 0)
            {
                store_little_endian<std::uint32_t>(bomb, record + 8, 1);
                break;
            }
        }
        EXPECT_EQ(problem_of(bomb, true), PackProblem::MALFORMED_SECTION);
    }
    EXPECT_EQ(problem_of(changed(static_cast<std::size_t>(metadata) + 32, std::uint32_t{0}), true), PackProblem::DUPLICATE_SECTION);
    {
        std::vector<std::byte> unknown = changed(static_cast<std::size_t>(metadata) + 96, std::uint32_t{40});
        EXPECT_EQ(problem_of(unknown, true), std::nullopt);
        store_little_endian<std::uint32_t>(unknown, static_cast<std::size_t>(metadata) + 96 + 4, 1);
        EXPECT_EQ(problem_of(unknown, true), PackProblem::UNKNOWN_REQUIRED_SECTION);
    }
    EXPECT_EQ(problem_of(changed(static_cast<std::size_t>(metadata), std::uint32_t{40}), true), PackProblem::UNKNOWN_REQUIRED_SECTION);
    EXPECT_EQ(problem_of(changed(entries + 44, std::uint32_t{0xFFFFFFF0}), true), PackProblem::MALFORMED_SECTION);
    EXPECT_EQ(problem_of(changed(static_cast<std::size_t>(metadata) + 16, std::uint64_t{1} << 40U), true), PackProblem::SECTION_OUT_OF_BOUNDS);
}

TEST(AssetPackTest, DamagedChunksAreCaughtByTheirChecksums)
{
    const PackFixture fixture;
    std::vector<std::byte> pack;
    fixture.write(pack);
    const PackView view = *PackView::parse(pack);
    for (std::uint32_t index = 0; index < view.chunk_count(); ++index)
    {
        const PackChunk chunk = view.chunk(index);
        std::vector<std::byte> stored{pack.begin() + static_cast<std::ptrdiff_t>(chunk.offset), pack.begin() + static_cast<std::ptrdiff_t>(chunk.offset + chunk.stored_bytes)};
        std::vector<std::byte> output(chunk.bytes);
        ASSERT_EQ(decode_chunk(chunk, stored, output), AssetErrorCode::NONE);
        stored[stored.size() / 2] ^= std::byte{0x10};
        EXPECT_EQ(decode_chunk(chunk, stored, output), AssetErrorCode::CORRUPT) << index;
        stored.pop_back();
        EXPECT_EQ(decode_chunk(chunk, stored, output), AssetErrorCode::CORRUPT) << index;
    }
}

// ================================================================================================= IO

/// A file of known bytes (its offset modulo 251, mixed with a pattern) in a scratch directory.
struct IoFixture
{
    explicit IoFixture(std::size_t size = 8 * 1024 * 1024)
        : directory{test_name()}
        , bytes(size)
    {
        for (std::size_t index = 0; index < size; ++index)
        {
            bytes[index] = static_cast<std::byte>((index % 251) ^ (index >> 12U));
        }
        path = directory.file("data.bin");
        gfx::tests::write_file(path, bytes);
    }

    ScratchDirectory directory;
    std::vector<std::byte> bytes;
    std::string path{};
};

/// Every backend this platform has.
auto
backends() -> std::vector<std::unique_ptr<IoBackend>>
{
    std::vector<std::unique_ptr<IoBackend>> made;
    made.push_back(std::make_unique<ThreadPoolIoBackend>(4, 16));
    try
    {
        made.push_back(std::make_unique<CompletionPortIoBackend>(16));
    }
    catch (const BackendCapabilityError&)
    {
    }
    return made;
}

TEST(AssetIoTest, BackendsReadWhatTheFileHoldsBufferedAndUnbuffered)
{
    const IoFixture fixture;
    for (const std::unique_ptr<IoBackend>& backend : backends())
    {
        for (const bool unbuffered : {false, true})
        {
            const std::string label = std::format("{} {}", to_string(backend->kind()), unbuffered ? "unbuffered" : "buffered");
            const std::expected<IoFile, AssetError> file = backend->open(fixture.path, unbuffered ? IoOpenFlag::UNBUFFERED : IoOpenFlag::NONE);
            ASSERT_TRUE(file) << label;
            const IoFileInformation information = backend->information(*file).value();
            EXPECT_EQ(information.size, fixture.bytes.size());
            EXPECT_EQ(information.alignment > 1, unbuffered) << label;
            const std::uint64_t alignment = information.alignment;

            // 200 reads of 4–256 KiB at aligned random places, through the queue (never more than its depth at once).
            std::mt19937_64 random{7};
            struct Read
            {
                std::uint64_t offset;
                AlignedBuffer buffer;
            };
            std::vector<Read> reads;
            const std::uint64_t unit = std::max<std::uint64_t>(alignment, 4096);
            for (std::uint32_t index = 0; index < 200; ++index)
            {
                const std::uint64_t size = (1 + random() % 64) * unit;
                const std::uint64_t offset = random() % (fixture.bytes.size() / alignment) * alignment;
                reads.push_back(Read{.offset = offset, .buffer = AlignedBuffer{static_cast<std::size_t>(size), static_cast<std::size_t>(unit)}});
            }
            std::size_t next = 0;
            std::size_t finished = 0;
            std::array<IoCompletion, 32> completions{};
            while (finished < reads.size())
            {
                std::vector<IoRequest> batch;
                for (std::size_t index = next; index < reads.size() && batch.size() < 8; ++index)
                {
                    batch.push_back(IoRequest{.file = *file, .offset = reads[index].offset, .destination = reads[index].buffer.bytes(), .tag = index});
                }
                next += backend->submit(batch);
                EXPECT_LE(backend->in_flight(), backend->queue_depth()) << label;
                const std::size_t taken = backend->wait(completions, std::chrono::milliseconds{1000});
                for (std::size_t index = 0; index < taken; ++index)
                {
                    const IoCompletion& completion = completions[index];
                    const Read& read = reads[static_cast<std::size_t>(completion.tag)];
                    ASSERT_EQ(completion.result, AssetErrorCode::NONE) << label;
                    const std::uint64_t expected = std::min<std::uint64_t>(read.buffer.size(), fixture.bytes.size() - read.offset);
                    ASSERT_EQ(completion.bytes, expected) << label;
                    ASSERT_TRUE(std::equal(fixture.bytes.begin() + static_cast<std::ptrdiff_t>(read.offset),
                                           fixture.bytes.begin() + static_cast<std::ptrdiff_t>(read.offset + expected), const_cast<AlignedBuffer&>(read.buffer).bytes().begin()))
                        << label << " at " << read.offset;
                }
                finished += taken;
            }
            EXPECT_EQ(backend->in_flight(), 0U);

            // A synchronous read; a read refused (misaligned when unbuffered, a closed file) completes with its error.
            AlignedBuffer buffer{8192, 4096};
            ASSERT_EQ(backend->read(*file, 8192, buffer.bytes()), 8192U) << label;
            EXPECT_TRUE(std::equal(buffer.bytes().begin(), buffer.bytes().end(), fixture.bytes.begin() + 8192));
            if (unbuffered)
            {
                EXPECT_FALSE(backend->read(*file, 100, buffer.bytes())) << label;
            }
            backend->close(*file);
            const std::array refused{IoRequest{.file = *file, .offset = 0, .destination = buffer.bytes(), .tag = 77}};
            ASSERT_EQ(backend->submit(refused), 1U);
            ASSERT_EQ(backend->wait(completions, std::chrono::milliseconds{1000}), 1U);
            EXPECT_EQ(completions[0].tag, 77U);
            EXPECT_EQ(completions[0].result, AssetErrorCode::READ_FAILED);
        }
        EXPECT_EQ(backend->open(fixture.directory.file("missing.bin")).error().code, AssetErrorCode::NOT_FOUND);
    }
}

TEST(AssetIoTest, InjectedFaultsFollowTheirSeed)
{
    // 300 reads through a thread pool with failures and damage: the same reads fail and are damaged for the same seed.
    const IoFixture fixture{1024 * 1024};
    const auto run = [&](std::uint64_t seed) -> std::pair<std::vector<std::uint64_t>, std::uint64_t>
    {
        ThreadPoolIoBackend inner{4, 8};
        FaultInjectingIoBackend backend{inner, {.seed = seed, .failure_probability = 0.2, .damage_probability = 0.2, .latency = std::chrono::microseconds{200}}};
        const IoFile file = *backend.open(fixture.path);
        std::vector<std::vector<std::byte>> buffers(300, std::vector<std::byte>(4096));
        std::vector<std::uint64_t> failed;
        std::uint64_t damaged = 0;
        std::size_t next = 0;
        std::size_t finished = 0;
        std::array<IoCompletion, 16> completions{};
        const auto started = std::chrono::steady_clock::now();
        while (finished < buffers.size())
        {
            if (next < buffers.size())
            {
                const std::array request{IoRequest{.file = file, .offset = next * 1024, .destination = buffers[next], .tag = next}};
                next += backend.submit(request);
            }
            const std::size_t taken = backend.wait(completions, std::chrono::milliseconds{100});
            for (std::size_t index = 0; index < taken; ++index)
            {
                const std::size_t read = static_cast<std::size_t>(completions[index].tag);
                if (completions[index].result != AssetErrorCode::NONE)
                {
                    failed.push_back(read);
                }
                else if (!std::equal(buffers[read].begin(), buffers[read].end(), fixture.bytes.begin() + static_cast<std::ptrdiff_t>(read * 1024)))
                {
                    ++damaged;
                }
            }
            finished += taken;
        }
        EXPECT_GE(std::chrono::steady_clock::now() - started, std::chrono::microseconds{200});
        EXPECT_EQ(backend.failures(), failed.size());
        EXPECT_EQ(backend.damages(), damaged);
        std::ranges::sort(failed);
        return {failed, damaged};
    };
    const auto first = run(42);
    const auto second = run(42);
    const auto other = run(43);
    EXPECT_GT(first.first.size(), 20U);
    EXPECT_GT(first.second, 20U);
    EXPECT_EQ(first, second);
    EXPECT_NE(first.first, other.first);
}

TEST(AssetIoTest, ThePlannerMergesNeighborsWithinTheGapAndSize)
{
    // Unsorted ranges of two files: neighbors within 64 KiB merged (up to 2 MiB a read), aligned to 4 KiB.
    const IoFile a = IoFile{};
    std::vector<ReadRange> ranges{
        {.file = a, .offset = 300000, .size = 1000, .index = 0},
        {.file = a, .offset = 0, .size = 1000, .index = 1},
        {.file = a, .offset = 2000, .size = 1000, .index = 2},
        {.file = a, .offset = 60000, .size = 1000, .index = 3},
        {.file = a, .offset = 5000000, .size = 3000000, .index = 4},
        {.file = a, .offset = 8100000, .size = 100, .index = 5},
    };
    std::vector<PlannedRead> reads(ranges.size());
    const std::size_t count = plan_reads(ranges, {.alignment = 4096}, reads);
    ASSERT_EQ(count, 4U);
    EXPECT_EQ(reads[0].offset, 0U);
    EXPECT_EQ(reads[0].size, 61440U); // [0, 61000) aligned: the ranges at 0, 2000 and 60000 (each within 64 KiB of the last)
    EXPECT_EQ(reads[0].count, 3U);
    EXPECT_EQ(reads[1].offset, 299008U);
    EXPECT_EQ(reads[1].count, 1U);
    EXPECT_EQ(reads[2].count, 1U); // 3 MB: beyond the merge limit, read alone (and its neighbor too)
    EXPECT_EQ(reads[3].count, 1U);
    EXPECT_EQ(ranges[reads[0].first].index, 1U);
    EXPECT_EQ(ranges[reads[0].first + 2].index, 3U);
    for (std::size_t index = 0; index < count; ++index)
    {
        EXPECT_EQ(reads[index].offset % 4096, 0U);
        EXPECT_EQ(reads[index].size % 4096, 0U);
    }
}

TEST(AssetIoTest, MappedFilesShowTheFilesBytes)
{
    const IoFixture fixture{100000};
    const std::expected<MappedFile, AssetError> mapped = MappedFile::open(fixture.path);
    ASSERT_TRUE(mapped);
    EXPECT_TRUE(std::ranges::equal(mapped->bytes(), fixture.bytes));
    EXPECT_EQ(MappedFile::open(fixture.directory.file("missing.bin")).error().code, AssetErrorCode::NOT_FOUND);
}

// ================================================================================================= Virtual filesystem

/// Writes a pack of TestNumber entries (number → value) at @p path.
void
write_number_pack(const std::string& path,
                  std::span<const std::pair<std::uint64_t, std::uint64_t>> numbers,
                  std::uint32_t variant = 0)
{
    PackWriter writer{std::filesystem::path{std::u8string{path.begin(), path.end()}}};
    for (const auto& [number, value] : numbers)
    {
        const std::array<std::byte, 8> bytes = gfx::tests::number_bytes(value);
        writer.add({.guid = guid(number), .variant = variant, .type = asset_type_id<TestNumber>(), .path = std::format("numbers/N{}.num", number),
                    .compression = number % 2 == 0 ? CompressionKind::ZSTD : CompressionKind::LZ4, .bytes = bytes});
    }
    static_cast<void>(writer.finish());
}

/// The value of @p entry read through @p filesystem.
auto
value_of(const VirtualFilesystem& filesystem,
         const VirtualEntry& entry) -> std::optional<std::uint64_t>
{
    ReadScratch scratch;
    std::vector<std::byte> bytes(static_cast<std::size_t>(entry.size));
    if (filesystem.read(entry, scratch, bytes) != AssetErrorCode::NONE || bytes.size() != 8)
    {
        return std::nullopt;
    }
    return load_little_endian<std::uint64_t>(bytes, 0);
}

TEST(AssetFilesystemTest, OverlaysPickTheHighestPriorityAndUnmountingRestoresTheOthers)
{
    const ScratchDirectory directory{test_name()};
    write_number_pack(directory.file("base.gfxpack"), std::array{std::pair{1ULL, 100ULL}, std::pair{2ULL, 200ULL}, std::pair{3ULL, 300ULL}});
    write_number_pack(directory.file("patch.gfxpack"), std::array{std::pair{2ULL, 201ULL}, std::pair{4ULL, 400ULL}});
    write_number_pack(directory.file("mod.gfxpack"), std::array{std::pair{3ULL, 302ULL}});
    for (const MountAccess access : {MountAccess::READ, MountAccess::MAPPED})
    {
        for (const bool unbuffered : {false, true})
        {
            ThreadPoolIoBackend io{2};
            VirtualFilesystem filesystem{io};
            const MountHandle base = *filesystem.mount({.path = directory.file("base.gfxpack"), .access = access, .priority = 0, .unbuffered = unbuffered});
            const MountHandle patch = *filesystem.mount({.path = directory.file("patch.gfxpack"), .access = access, .priority = 1, .unbuffered = unbuffered});
            const MountHandle mod = *filesystem.mount({.path = directory.file("mod.gfxpack"), .access = access, .priority = 2, .unbuffered = unbuffered, .mount_point = "Mods/One"});

            // Winners: 1 from base, 2 from the patch, 3 from the mod, 4 from the patch; entry numbers given once per key.
            EXPECT_EQ(value_of(filesystem, *filesystem.find({.guid = guid(1)})), 100U);
            EXPECT_EQ(value_of(filesystem, *filesystem.find({.guid = guid(2)})), 201U);
            EXPECT_EQ(value_of(filesystem, *filesystem.find({.guid = guid(3)})), 302U);
            EXPECT_EQ(value_of(filesystem, *filesystem.find({.guid = guid(4)})), 400U);
            EXPECT_EQ(filesystem.find({.guid = guid(3)})->mount, mod);
            EXPECT_FALSE(filesystem.find({.guid = guid(5)}));
            EXPECT_EQ(filesystem.entry_count(), 4U);
            const std::uint32_t entry_two = filesystem.find({.guid = guid(2)})->entry;

            // Paths (any case, the mount point first for the mod).
            EXPECT_EQ(value_of(filesystem, *filesystem.find_path("NUMBERS/n2.NUM")), 201U);
            EXPECT_EQ(value_of(filesystem, *filesystem.find_path("mods/one/numbers/n3.num")), 302U);
            EXPECT_EQ(value_of(filesystem, *filesystem.find_path("numbers/n3.num")), 300U);
            EXPECT_FALSE(filesystem.find_path("../numbers/n3.num"));

            // Unmounting the patch: 2 comes from base again, with the same entry number; 4 is gone.
            filesystem.unmount(patch);
            EXPECT_EQ(value_of(filesystem, *filesystem.find({.guid = guid(2)})), 200U);
            EXPECT_EQ(filesystem.find({.guid = guid(2)})->entry, entry_two);
            EXPECT_FALSE(filesystem.find({.guid = guid(4)}));
            const std::vector<MountInformation> mounts = filesystem.mounts();
            ASSERT_EQ(mounts.size(), 3U);
            EXPECT_FALSE(mounts[1].mounted);
            EXPECT_EQ(mounts[0].handle, base);
            EXPECT_EQ(mounts[0].entries, 3U);
        }
    }
}

TEST(AssetFilesystemTest, DamagedOrMissingPacksAreRefusedAndChunkDamageIsCaughtWhenRead)
{
    const ScratchDirectory directory{test_name()};
    write_number_pack(directory.file("good.gfxpack"), std::array{std::pair{1ULL, 100ULL}, std::pair{2ULL, 200ULL}});
    std::ifstream good_file{directory.path() / "good.gfxpack", std::ios::binary};
    std::vector<std::byte> good;
    for (char character; good_file.get(character);)
    {
        good.push_back(static_cast<std::byte>(character));
    }
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};

    // Missing; header damaged; metadata damaged; truncated.
    EXPECT_EQ(filesystem.mount({.path = directory.file("missing.gfxpack")}).error().code, AssetErrorCode::NOT_FOUND);
    std::vector<std::byte> header = good;
    header[0] = std::byte{'Z'};
    gfx::tests::write_file(directory.file("header.gfxpack"), header);
    const MountError header_error = filesystem.mount({.path = directory.file("header.gfxpack")}).error();
    EXPECT_EQ(header_error.code, AssetErrorCode::CORRUPT);
    EXPECT_EQ(header_error.problem, PackProblem::BAD_MAGIC);
    std::vector<std::byte> metadata = good;
    metadata[metadata.size() - 5] ^= std::byte{1};
    gfx::tests::write_file(directory.file("metadata.gfxpack"), metadata);
    EXPECT_EQ(filesystem.mount({.path = directory.file("metadata.gfxpack"), .unbuffered = false}).error().problem, PackProblem::METADATA_CHECKSUM_MISMATCH);
    gfx::tests::write_file(directory.file("short.gfxpack"), std::span{good}.first(good.size() - 10));
    EXPECT_EQ(filesystem.mount({.path = directory.file("short.gfxpack")}).error().problem, PackProblem::TRUNCATED);

    // Chunk damage passes the mount (metadata intact) and is caught when the entry is read.
    const PackView view = *PackView::parse(good);
    std::vector<std::byte> chunk = good;
    chunk[static_cast<std::size_t>(view.chunk(0).offset)] ^= std::byte{0x40};
    gfx::tests::write_file(directory.file("chunk.gfxpack"), chunk);
    ASSERT_TRUE(filesystem.mount({.path = directory.file("chunk.gfxpack")}));
    const VirtualEntry damaged = *filesystem.find({.guid = view.entry(0).guid});
    ReadScratch scratch;
    std::vector<std::byte> bytes(8);
    EXPECT_EQ(filesystem.read(damaged, scratch, bytes), AssetErrorCode::CORRUPT);
}

TEST(AssetFilesystemTest, DirectoriesServeLooseFilesByPath)
{
    const ScratchDirectory directory{test_name()};
    std::filesystem::create_directories(directory.path() / "loose" / "Sub Dir");
    const std::vector<std::byte> first = prose(5000, 1);
    const std::vector<std::byte> second = noise(123, 2);
    gfx::tests::write_file(directory.file("loose/Readme.TXT"), first);
    gfx::tests::write_file(directory.file("loose/Sub Dir/data.bin"), second);
    ThreadPoolIoBackend io{1};
    VirtualFilesystem filesystem{io};
    ASSERT_TRUE(filesystem.mount({.path = directory.file("loose"), .kind = MountKind::DIRECTORY, .mount_point = "dev"}));
    const std::optional<VirtualFile> readme = filesystem.find_file("DEV/readme.txt");
    ASSERT_TRUE(readme);
    std::vector<std::byte> bytes(static_cast<std::size_t>(readme->size));
    ASSERT_EQ(filesystem.read_file(*readme, bytes), AssetErrorCode::NONE);
    EXPECT_EQ(bytes, first);
    const std::optional<VirtualFile> data = filesystem.find_file("dev\\sub dir\\DATA.bin");
    ASSERT_TRUE(data);
    bytes.resize(static_cast<std::size_t>(data->size));
    ASSERT_EQ(filesystem.read_file(*data, bytes), AssetErrorCode::NONE);
    EXPECT_EQ(bytes, second);
    EXPECT_FALSE(filesystem.find_file("readme.txt"));
    EXPECT_EQ(filesystem.mount({.path = directory.file("nowhere"), .kind = MountKind::DIRECTORY}).error().code, AssetErrorCode::NOT_FOUND);
}

TEST(AssetFilesystemTest, LookupsFromManyThreadsWhileMountsChange)
{
    // Eight threads look up while the owning thread mounts and unmounts a patch 200 times: every answer is base's or the
    // patch's, never anything else.
    const ScratchDirectory directory{test_name()};
    write_number_pack(directory.file("base.gfxpack"), std::array{std::pair{1ULL, 100ULL}, std::pair{2ULL, 200ULL}});
    write_number_pack(directory.file("patch.gfxpack"), std::array{std::pair{2ULL, 201ULL}});
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    ASSERT_TRUE(filesystem.mount({.path = directory.file("base.gfxpack"), .unbuffered = false}));
    std::atomic<bool> done{false};
    std::atomic<std::uint64_t> wrong{0};
    std::atomic<std::uint64_t> lookups{0};
    {
        std::vector<std::jthread> readers;
        for (std::uint32_t thread = 0; thread < 8; ++thread)
        {
            readers.emplace_back([&]
                                 {
                                     while (!done.load())
                                     {
                                         const std::optional<std::uint64_t> value = value_of(filesystem, *filesystem.find({.guid = guid(2)}));
                                         wrong.fetch_add(value != 200U && value != 201U ? 1 : 0);
                                         lookups.fetch_add(1);
                                     }
                                 });
        }
        for (std::uint32_t round = 0; round < 200; ++round)
        {
            const MountHandle patch = *filesystem.mount({.path = directory.file("patch.gfxpack"), .priority = 1, .unbuffered = false});
            filesystem.unmount(patch);
        }
        done = true;
    }
    EXPECT_EQ(wrong.load(), 0U);
    EXPECT_GT(lookups.load(), 100U);
}

// ================================================================================================= PackAssetSource

TEST(AssetPackSourceTest, TheManagerLoadsFromMountedPacksAndFailsDamagedChunks)
{
    // 500 numbers in one pack, a damaged one in another; requests through the manager on four threads.
    const ScratchDirectory directory{test_name()};
    std::vector<std::pair<std::uint64_t, std::uint64_t>> numbers;
    for (std::uint64_t number = 0; number < 500; ++number)
    {
        numbers.emplace_back(number, 1000 + number);
    }
    write_number_pack(directory.file("numbers.gfxpack"), numbers);
    write_number_pack(directory.file("damaged.gfxpack"), std::array{std::pair{900ULL, 9900ULL}});
    std::ifstream damaged_file{directory.path() / "damaged.gfxpack", std::ios::binary};
    std::vector<std::byte> damaged;
    for (char character; damaged_file.get(character);)
    {
        damaged.push_back(static_cast<std::byte>(character));
    }
    damaged_file.close();
    damaged[static_cast<std::size_t>(PackView::parse(damaged)->chunk(0).offset)] ^= std::byte{1};
    gfx::tests::write_file(directory.file("damaged.gfxpack"), damaged);

    ThreadPoolIoBackend io{4};
    VirtualFilesystem filesystem{io};
    ASSERT_TRUE(filesystem.mount({.path = directory.file("numbers.gfxpack")}));
    ASSERT_TRUE(filesystem.mount({.path = directory.file("damaged.gfxpack")}));
    PackAssetSource source{filesystem};
    ThreadJobScheduler scheduler{4};
    AssetManager manager{AssetManagerDescription{.source = &source, .jobs = &scheduler}};
    manager.register_type<TestNumber>();
    std::vector<AssetReference<TestNumber>> references;
    for (std::uint64_t number = 0; number < 500; ++number)
    {
        references.push_back(manager.request<TestNumber>(guid(number)));
    }
    AssetReference<TestNumber> broken = manager.request<TestNumber>(guid(900));
    AssetReference<TestNumber> missing = manager.request<TestNumber>(guid(901));
    std::uint64_t frame = 0;
    // Waited for by time: the reads run on the IO backend's threads (100 000 pumps ran out once under a full parallel suite).
    gfx::tests::pump_until_time(manager, frame, [&] { return manager.statistics().ready + manager.statistics().failed == 502; });
    for (std::uint64_t number = 0; number < 500; ++number)
    {
        ASSERT_EQ(manager.get(references[number]).value, 1000 + number);
    }
    EXPECT_EQ(manager.error(broken).code, AssetErrorCode::CORRUPT);
    EXPECT_EQ(manager.error(missing).code, AssetErrorCode::NOT_FOUND);
    EXPECT_EQ(source.reads(), 500U);
    EXPECT_EQ(source.bytes_read(), 500U * 8U);
}

TEST(AssetPackSourceTest, InjectedFaultsFailTheirAssetsAndSpareTheOthers)
{
    // Reads through a fault-injecting backend: every asset is READY with its value or failed (READ_FAILED or CORRUPT),
    // never wrong; a second request after eviction loads what failed.
    const ScratchDirectory directory{test_name()};
    std::vector<std::pair<std::uint64_t, std::uint64_t>> numbers;
    for (std::uint64_t number = 0; number < 300; ++number)
    {
        numbers.emplace_back(number, 1000 + number);
    }
    write_number_pack(directory.file("numbers.gfxpack"), numbers);
    ThreadPoolIoBackend inner{2};
    FaultInjectingIoBackend io{inner, {.seed = 5, .failure_probability = 0.1, .damage_probability = 0.1}};
    VirtualFilesystem filesystem{io};
    // The mount's own reads (header, metadata) go through the injection too: mounted again until it succeeds.
    for (std::uint32_t attempt = 0; attempt < 20 && !filesystem.find({.guid = guid(0)}); ++attempt)
    {
        static_cast<void>(filesystem.mount({.path = directory.file("numbers.gfxpack"), .unbuffered = false}));
    }
    ASSERT_TRUE(filesystem.find({.guid = guid(0)}));
    // Entries read one by one (no merging): each injected fault touches one asset.
    PackAssetSource source{filesystem, {.merge_gap = 0}};
    ThreadJobScheduler scheduler{4};
    AssetManager manager{AssetManagerDescription{.source = &source, .jobs = &scheduler}};
    manager.register_type<TestNumber>();
    std::vector<AssetReference<TestNumber>> references;
    for (std::uint64_t number = 0; number < 300; ++number)
    {
        references.push_back(manager.request<TestNumber>(guid(number)));
    }
    std::uint64_t frame = 0;
    gfx::tests::pump_until(manager, frame, [&] { return manager.statistics().ready + manager.statistics().failed == 300; }, 100000);
    std::uint32_t failed = 0;
    for (std::uint64_t number = 0; number < 300; ++number)
    {
        if (manager.state(references[number]) == AssetState::READY)
        {
            ASSERT_EQ(manager.get(references[number]).value, 1000 + number);
        }
        else
        {
            ASSERT_EQ(manager.state(references[number]), AssetState::LOAD_FAILED);
            const AssetErrorCode code = manager.error(references[number]).code;
            EXPECT_TRUE(code == AssetErrorCode::READ_FAILED || code == AssetErrorCode::CORRUPT) << gfx::to_string(code);
            ++failed;
        }
    }
    EXPECT_GT(failed, 20U);
    EXPECT_GE(io.failures() + io.damages(), failed);
}

} // namespace
