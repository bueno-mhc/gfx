// Hot reload, the cook side (AM5.4): the FileWatcher (native notifications and scans: files made, changed and removed, in
// directories made after it started, reported once they settled) and the AssetHotReloader over a copy of the cooking corpus
// (sources changed, rewritten the same, broken, fixed, an include changed, a new source with its sidecar): each change
// cooked, written to a patch pack mounted above the shipped pack, and reloaded by the AssetManager behind the same handles;
// a source that does not cook keeps its assets as they were. Both on the reloader's own thread and in poll().
#include <gtest/gtest.h>

import std;
import gfx.core.file_stamp;
import gfx.assets.import;
import gfx.tests.assets_support;

namespace
{

using namespace gfx;
using namespace gfx::assets;
using namespace std::chrono_literals;
using gfx::tests::ScratchDirectory;

const AssetGuid ALBEDO = *AssetGuid::parse("3f1c9a2e-6b4d-4c8e-9a10-2b3c4d5e6f70");
const AssetGuid GLOW = *AssetGuid::parse("7a2b3c4d-5e6f-4a1b-8c2d-3e4f5a6b7c8d");
const AssetGuid SETTINGS = *AssetGuid::parse("c4d5e6f7-0819-4a2b-9c3d-4e5f60718293");
const AssetGuid EXTRA = *AssetGuid::parse("0d1e2f30-4152-4637-8899-aabbccddeeff");

/// The test's name, for scratch directories ('/' of parameterized names replaced).
auto
scratch_name() -> std::string
{
    const testing::TestInfo* information = testing::UnitTest::GetInstance()->current_test_info();
    std::string name = std::format("{}_{}", information->test_suite_name(), information->name());
    std::ranges::replace(name, '/', '_');
    return name;
}

/// UTF-8 text of @p path ('/' separators).
auto
utf8(const std::filesystem::path& path) -> std::string
{
    const std::u8string text = path.generic_u8string();
    return std::string{text.begin(), text.end()};
}

/// Rewrites @p path with @p text.
void
write_text(const std::filesystem::path& path,
           std::string_view text)
{
    std::ofstream file{path, std::ios::binary | std::ios::trunc};
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
}

/// The text of @p path.
auto
read_text(const std::filesystem::path& path) -> std::string
{
    std::ifstream file{path, std::ios::binary};
    return std::string{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

/// A blob's bytes as text.
auto
text_of(const BlobAsset& blob) -> std::string
{
    std::string text(blob.bytes.size(), '\0');
    std::memcpy(text.data(), blob.bytes.data(), blob.bytes.size());
    return text;
}

// ================================================================================================= FileWatcher

class FileWatcherTest : public testing::TestWithParam<bool>
{
};

INSTANTIATE_TEST_SUITE_P(Watching, FileWatcherTest, testing::Values(true, false),
                         [](const testing::TestParamInfo<bool>& parameter) { return parameter.param ? "NATIVE" : "SCANS"; });

TEST_P(FileWatcherTest, ChangesAreReportedOnceTheySettle)
{
    const ScratchDirectory directory{scratch_name()};
    const std::filesystem::path root = directory.path();
    std::filesystem::create_directories(root / "kept");
    write_text(root / "a.txt", "one");
    write_text(root / "gone.txt", "bye");
    FileWatcher watcher{{.directories = {utf8(root)}, .settle = 50ms, .scan_interval = 20ms, .native = GetParam()}};
#if defined(_WIN32)
    EXPECT_EQ(watcher.statistics().native_watches, GetParam() ? 1U : 0U);
#endif
    EXPECT_EQ(watcher.statistics().files, 2U);

    // Nothing changed: nothing reported.
    std::vector<std::string> changed;
    for (int round = 0; round < 10; ++round)
    {
        watcher.poll(changed);
        std::this_thread::sleep_for(5ms);
    }
    EXPECT_TRUE(changed.empty());

    // A file changed, one made, one removed, one in directories made after the watcher started: reported once they settled
    // (not by a poll right after the changes), each once, in path order.
    write_text(root / "a.txt", "one two");
    write_text(root / "kept" / "b.txt", "new");
    std::filesystem::remove(root / "gone.txt");
    std::filesystem::create_directories(root / "made" / "deeper");
    write_text(root / "made" / "deeper" / "c.txt", "made");
    watcher.poll(changed);
    EXPECT_TRUE(changed.empty()) << "reported before it settled: " << changed.front();
    std::vector<std::string> expected{watched_path(root / "a.txt"), watched_path(root / "gone.txt"), watched_path(root / "kept" / "b.txt"),
                                      watched_path(root / "made" / "deeper" / "c.txt")};
    std::ranges::sort(expected);
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (changed.size() < expected.size() && std::chrono::steady_clock::now() < deadline)
    {
        watcher.poll(changed);
        std::this_thread::sleep_for(5ms);
    }
    for (int round = 0; round < 20; ++round)
    {
        watcher.poll(changed);
        std::this_thread::sleep_for(5ms);
    }
    EXPECT_EQ(changed, expected);
    EXPECT_EQ(watcher.statistics().files, 3U) << "a.txt, kept/b.txt, made/deeper/c.txt";
    if (GetParam())
    {
#if defined(_WIN32)
        EXPECT_GT(watcher.statistics().notifications, 0U);
#endif
    }
    else
    {
        EXPECT_GT(watcher.statistics().scans, 1U);
    }
}

TEST_P(FileWatcherTest, QuickEditsOfTheSameSizeAreEachReported)
{
    // Edits of one size within a second (an example's script, an editor saving twice): each reported once it settled. With
    // std::filesystem::last_write_time (whole seconds on MinGW) the second and third looked like the first and were missed.
    const ScratchDirectory directory{scratch_name()};
    const std::filesystem::path root = directory.path();
    write_text(root / "settings.json", "0.6");
    FileWatcher watcher{{.directories = {utf8(root)}, .settle = 50ms, .scan_interval = 20ms, .native = GetParam()}};
    std::vector<std::string> changed;
    for (const std::string_view text : {"2.5", "0.6", "2.5"})
    {
        write_text(root / "settings.json", text);
        const std::size_t before = changed.size();
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (changed.size() == before && std::chrono::steady_clock::now() < deadline)
        {
            watcher.poll(changed);
            std::this_thread::sleep_for(5ms);
        }
        ASSERT_EQ(changed.size(), before + 1) << "the edit to '" << text << "' was not reported";
    }
    EXPECT_EQ(changed, std::vector<std::string>(3, watched_path(root / "settings.json")));
}

TEST_P(FileWatcherTest, EditsThatKeepTheStampAreReportedWhileItIsRacy)
{
    // A file rewritten within the same tick of the file system's clock, with the same size, keeps its whole stamp (seen in a
    // full parallel test run: the edit after the watcher's first scan was never reported). Made deterministic by giving both
    // writes one time: while that time is recent (racy) the watcher hashes the file, and the edit is reported.
    const ScratchDirectory directory{scratch_name()};
    const std::filesystem::path root = directory.path();
    const std::filesystem::path file = root / "settings.json";
    const std::filesystem::path old_file = root / "old.json";
    write_text(old_file, "kept");
    std::filesystem::last_write_time(old_file, std::filesystem::file_time_type::clock::now() - 60s);
    const std::filesystem::file_time_type time = std::filesystem::file_time_type::clock::now();
    write_text(file, "0.6");
    std::filesystem::last_write_time(file, time);
    const std::optional<FileStamp> first = file_stamp(file);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(is_racy(*first, file_stamp_now()));

    FileWatcher watcher{{.directories = {utf8(root)}, .settle = 50ms, .scan_interval = 20ms, .native = GetParam()}};
    EXPECT_EQ(watcher.statistics().hashed, 1U) << "the racy file only (old.json is not)";
    write_text(file, "2.5");
    std::filesystem::last_write_time(file, time);
    ASSERT_EQ(file_stamp(file), first) << "the edit must keep the stamp for this test";
    std::vector<std::string> changed;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (changed.empty() && std::chrono::steady_clock::now() < deadline)
    {
        watcher.poll(changed);
        std::this_thread::sleep_for(5ms);
    }
    for (int round = 0; round < 20; ++round)
    {
        watcher.poll(changed);
        std::this_thread::sleep_for(5ms);
    }
    EXPECT_EQ(changed, std::vector<std::string>{watched_path(file)}) << "the edit, reported once";
}

TEST(FileWatcherTest, DirectoriesThatDoNotExistAreRefused)
{
    const ScratchDirectory directory{scratch_name()};
    EXPECT_THROW((FileWatcher{{.directories = {utf8(directory.path() / "missing")}}}), InvalidUsageError);
}

// ================================================================================================= AssetHotReloader

/// Polls the reloader and pumps the manager, keeping what they report.
struct Session
{
    AssetManager& manager;
    AssetHotReloader& reloader;
    std::uint64_t frame = 0;
    std::vector<AssetKey> changed{};
    std::vector<AssetKey> added{};
    std::vector<HotReloadFailure> failures{};
    std::uint32_t sources_cooked = 0;
    std::vector<AssetReload> reloads{};

    /// One frame.
    void step()
    {
        HotReloadReport report = reloader.poll();
        std::ranges::move(report.changed, std::back_inserter(changed));
        std::ranges::move(report.added, std::back_inserter(added));
        std::ranges::move(report.failures, std::back_inserter(failures));
        sources_cooked += report.sources_cooked;
        manager.pump(++frame);
        std::ranges::copy(manager.reloads(), std::back_inserter(reloads));
    }

    /// Frames until @p done (false after 60 s).
    auto run_until(const std::function<bool()>& done) -> bool
    {
        const auto deadline = std::chrono::steady_clock::now() + 60s;
        while (std::chrono::steady_clock::now() < deadline)
        {
            step();
            if (done())
            {
                return true;
            }
            std::this_thread::sleep_for(2ms);
        }
        return false;
    }

    /// Frames for @p duration.
    void run_for(std::chrono::milliseconds duration)
    {
        const auto deadline = std::chrono::steady_clock::now() + duration;
        while (std::chrono::steady_clock::now() < deadline)
        {
            step();
            std::this_thread::sleep_for(2ms);
        }
    }

    /// Whether a reload of @p guid ended.
    [[nodiscard]] auto reloaded(const AssetGuid& guid) const -> bool
    {
        return std::ranges::any_of(reloads, [&](const AssetReload& reload) { return reload.guid == guid; });
    }

    void clear()
    {
        changed.clear();
        added.clear();
        failures.clear();
        sources_cooked = 0;
        reloads.clear();
    }
};

class AssetHotReloaderTest : public testing::TestWithParam<bool>
{
};

INSTANTIATE_TEST_SUITE_P(Cooking, AssetHotReloaderTest, testing::Values(true, false),
                         [](const testing::TestParamInfo<bool>& parameter) { return parameter.param ? "BACKGROUND" : "IN_POLL"; });

TEST_P(AssetHotReloaderTest, ChangedSourcesReloadBehindTheSameHandles)
{
    const ScratchDirectory directory{scratch_name()};
    const std::filesystem::path root = directory.path() / "assets";
    std::filesystem::copy(std::filesystem::path{GFX_TEST_COOK_CORPUS}, root, std::filesystem::copy_options::recursive);
    DerivedDataCache cache{utf8(directory.path() / "cache")};

    // The shipped pack, cooked as gfx_asset_cooker would (the reloader's first cook then finds every source in the cache).
    {
        AssetCooker cooker{CookerDescription{.cache = &cache, .root = utf8(root)}};
        std::vector<CookedAsset> assets;
        for (const char* source : {"albedo.png", "glow.frag", "settings.json"})
        {
            std::expected<std::vector<CookedAsset>, ImportError> cooked = cooker.cook(utf8(root / source));
            ASSERT_TRUE(cooked) << cooked.error().message;
            std::ranges::move(*cooked, std::back_inserter(assets));
        }
        ASSERT_TRUE(write_asset_pack(assets, utf8(directory.path() / "shipped.gfxpack")));
    }
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    ASSERT_TRUE(filesystem.mount({.path = utf8(directory.path() / "shipped.gfxpack"), .unbuffered = false}));
    PackAssetSource packs{filesystem};
    AssetManager manager{AssetManagerDescription{.source = &packs}};
    manager.register_type<TextureAsset>();
    manager.register_type<ShaderAsset>();
    manager.register_type<BlobAsset>();
    AssetHotReloader reloader{{.cooker = {.cache = &cache, .root = utf8(root)},
                               .filesystem = &filesystem,
                               .manager = &manager,
                               .sources = {utf8(root)},
                               .patch_directory = utf8(directory.path() / "patches"),
                               .background = GetParam(),
                               .watcher = {.settle = 50ms, .scan_interval = 20ms}}};
    Session session{.manager = manager, .reloader = reloader};

    AssetReference<TextureAsset> texture = manager.request<TextureAsset>(ALBEDO);
    AssetReference<ShaderAsset> shader = manager.request<ShaderAsset>(GLOW);
    AssetReference<BlobAsset> settings = manager.request<BlobAsset>(SETTINGS);
    AssetReference<BlobAsset> extra = manager.request<BlobAsset>(EXTRA);
    ASSERT_TRUE(session.run_until([&] { return reloader.ready() && !reloader.busy() && manager.statistics().ready == 3; }));
    EXPECT_EQ(manager.state(extra), AssetState::LOAD_FAILED) << "no source yet";
    EXPECT_NE(text_of(manager.get(settings)).find("level one"), std::string::npos);
    EXPECT_EQ(reloader.statistics().sources, 3U) << "the corpus' three sources with a sidecar (its include has none)";
    session.run_for(100ms);
    EXPECT_TRUE(session.changed.empty() && session.added.empty() && session.failures.empty() && session.reloads.empty())
        << "the first cook is the reference: nothing changed";

    // A source changed: cooked, patched, reloaded behind the same reference.
    write_text(root / "settings.json", R"({"speed": 5, "name": "level two"})");
    ASSERT_TRUE(session.run_until([&] { return session.reloaded(SETTINGS); }));
    ASSERT_EQ(session.changed.size(), 1U);
    EXPECT_EQ(session.changed[0], (AssetKey{.guid = SETTINGS}));
    EXPECT_TRUE(session.failures.empty());
    ASSERT_EQ(session.reloads.size(), 1U);
    EXPECT_EQ(session.reloads[0].error.code, AssetErrorCode::NONE);
    EXPECT_EQ(session.reloads[0].version, 1U);
    EXPECT_EQ(session.reloads[0].handle, settings.untyped().handle());
    EXPECT_EQ(manager.state(settings), AssetState::READY);
    EXPECT_NE(text_of(manager.get(settings)).find("level two"), std::string::npos);
    EXPECT_EQ(manager.information(settings.untyped().handle())->version, 1U);

    // The same content written again (other spacing and order): cooked, the same bytes, nothing reloaded.
    session.clear();
    write_text(root / "settings.json", R"({ "name": "level two",  "speed": 5 })");
    ASSERT_TRUE(session.run_until([&] { return session.sources_cooked > 0; }));
    session.run_for(100ms);
    EXPECT_TRUE(session.changed.empty());
    EXPECT_TRUE(session.reloads.empty());

    // A source that does not cook: reported, its asset kept as it was; fixed, reloaded.
    session.clear();
    write_text(root / "settings.json", R"({"speed": )");
    ASSERT_TRUE(session.run_until([&] { return !session.failures.empty(); }));
    EXPECT_TRUE(session.failures[0].source.ends_with("settings.json")) << session.failures[0].source;
    EXPECT_NE(session.failures[0].error.code, ImportErrorCode::NONE);
    session.run_for(100ms);
    EXPECT_TRUE(session.reloads.empty());
    EXPECT_EQ(manager.state(settings), AssetState::READY);
    EXPECT_NE(text_of(manager.get(settings)).find("level two"), std::string::npos);
    write_text(root / "settings.json", R"({"speed": 6})");
    ASSERT_TRUE(session.run_until([&] { return session.reloaded(SETTINGS); }));
    EXPECT_EQ(session.reloads.back().version, 2U);
    EXPECT_EQ(text_of(manager.get(settings)).find("level"), std::string::npos);
    EXPECT_NE(text_of(manager.get(settings)).find('6'), std::string::npos);

    // A file a source's import read (the shader's include): the shader recooked and reloaded, the others not.
    session.clear();
    const std::vector<std::uint32_t> before = manager.get(shader).spirv;
    std::string include = read_text(root / "includes" / "common.glsl");
    const std::size_t half = include.find("0.5");
    ASSERT_NE(half, std::string::npos);
    include.replace(half, 3, "0.25");
    write_text(root / "includes" / "common.glsl", include);
    ASSERT_TRUE(session.run_until([&] { return session.reloaded(GLOW); }));
    EXPECT_EQ(session.changed, (std::vector<AssetKey>{{.guid = GLOW}}));
    EXPECT_EQ(session.reloads.size(), 1U);
    EXPECT_NE(manager.get(shader).spirv, before);
    EXPECT_EQ(manager.state(texture), AssetState::READY);

    // A new source with its sidecar: cooked and added; the reference that failed before it existed reloads it.
    session.clear();
    write_text(root / "extra.json", R"({"extra": true})");
    write_text(root / "extra.json.meta", format_meta(AssetMeta{.guid = EXTRA, .blob = {.schema = "level"}}));
    ASSERT_TRUE(session.run_until([&] { return !session.added.empty(); }));
    EXPECT_EQ(session.added, (std::vector<AssetKey>{{.guid = EXTRA}}));
    EXPECT_EQ(reloader.statistics().sources, 4U);
    EXPECT_TRUE(manager.reload(extra.untyped().handle()));
    ASSERT_TRUE(session.run_until([&] { return session.reloaded(EXTRA); }));
    EXPECT_EQ(session.reloads.back().error.code, AssetErrorCode::NONE);
    EXPECT_EQ(manager.state(extra), AssetState::READY);
    EXPECT_NE(text_of(manager.get(extra)).find("extra"), std::string::npos);

    // The patch packs: one mounted at a time, above the shipped pack.
    const HotReloadStatistics statistics = reloader.statistics();
    EXPECT_EQ(statistics.patches, 4U);
    EXPECT_EQ(statistics.assets_changed, 3U);
    EXPECT_EQ(statistics.assets_added, 1U);
    EXPECT_EQ(statistics.failures, 1U);
    std::uint32_t mounted = 0;
    for (const MountInformation& mount : filesystem.mounts())
    {
        mounted += mount.mounted && mount.path.find("patch_") != std::string::npos ? 1U : 0U;
    }
    EXPECT_EQ(mounted, 1U);
}

TEST(AssetHotReloaderTest, WhatItCannotWorkWithIsRefused)
{
    const ScratchDirectory directory{scratch_name()};
    ThreadPoolIoBackend io{1};
    VirtualFilesystem filesystem{io};
    EXPECT_THROW((AssetHotReloader{{.sources = {utf8(directory.path())}, .patch_directory = utf8(directory.path() / "patches")}}), InvalidUsageError)
        << "no filesystem";
    EXPECT_THROW((AssetHotReloader{{.filesystem = &filesystem, .sources = {utf8(directory.path())}}}), InvalidUsageError) << "no patch directory";
    EXPECT_THROW((AssetHotReloader{{.filesystem = &filesystem, .sources = {utf8(directory.path() / "missing")}, .patch_directory = utf8(directory.path() / "patches")}}),
                 InvalidUsageError)
        << "a source that does not exist";
}

} // namespace
