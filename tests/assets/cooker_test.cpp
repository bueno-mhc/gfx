// The cooker side (AM4.3): `.meta` sidecars read and written (unknown or wrong fields named), the derived-data cache (found,
// damaged, written by several threads at once), the cooker (sources cooked once then found in the cache until they, a
// sidecar or an included file change; variants with fewer mip levels; sidecars made on request, refused when missing), packs
// the same on one thread or eight and loaded through the AssetManager, and the pack gfx_add_assets() cooked at build time.
#include <gtest/gtest.h>

import std;
import gfx.core.jobs;
import gfx.assets.import;
import gfx.tests.assets_support;

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::ScratchDirectory;

/// The test's name, for scratch directories.
auto
test_name() -> std::string
{
    const testing::TestInfo* information = testing::UnitTest::GetInstance()->current_test_info();
    return std::format("{}_{}", information->test_suite_name(), information->name());
}

/// The corpus (tests/assets/cook_corpus) copied into @p directory, which the test may change.
void
copy_corpus(const ScratchDirectory& directory)
{
    std::filesystem::copy(std::filesystem::path{GFX_TEST_COOK_CORPUS}, directory.path(), std::filesystem::copy_options::recursive);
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

/// The bytes of @p path.
auto
read_file(const std::filesystem::path& path) -> std::vector<std::byte>
{
    std::ifstream file{path, std::ios::binary};
    std::vector<char> characters{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    std::vector<std::byte> bytes(characters.size());
    std::memcpy(bytes.data(), characters.data(), characters.size());
    return bytes;
}

/// Every source of the corpus at @p root.
auto
corpus_sources(const std::filesystem::path& root) -> std::vector<std::string>
{
    return {utf8(root / "albedo.png"), utf8(root / "glow.frag"), utf8(root / "settings.json")};
}

/// The corpus cooked with @p cooker.
auto
cook_all(AssetCooker& cooker,
         const std::filesystem::path& root) -> std::vector<CookedAsset>
{
    std::vector<CookedAsset> assets;
    for (const std::string& source : corpus_sources(root))
    {
        std::expected<std::vector<CookedAsset>, ImportError> cooked = cooker.cook(source);
        EXPECT_TRUE(cooked) << source << ": " << (cooked ? std::string{} : cooked.error().message);
        if (cooked)
        {
            std::ranges::move(*cooked, std::back_inserter(assets));
        }
    }
    return assets;
}

// ================================================================================================= Sidecars

TEST(AssetMetaTest, SidecarsRoundTripAndNameWhatIsWrong)
{
    // Every field set: written, read back the same; the text the same each time.
    AssetMeta meta{};
    meta.guid = generate_asset_guid();
    meta.importer = "texture.directxtex";
    meta.texture = {.color_space = TextureColorSpace::LINEAR, .keep_channels = true};
    meta.cook = {.encoding = TextureEncoding::BC5, .content = TextureContent::NORMAL_MAP, .generate_mipmaps = false, .filter = MipmapFilter::CUBIC,
                 .quality = BlockCompressionQuality::FAST, .supercompression_level = 19};
    meta.shader = {.stage = ShaderAssetStage::FRAGMENT, .language = ShaderSourceLanguage::HLSL, .entry_point = "pixel",
                   .definitions = {{.name = "A", .value = "1"}, {.name = "B \"quoted\"", .value = "x\\y"}}, .debug_information = true};
    meta.blob = {.schema = "level"};
    meta.variants = {{.variant = 1, .drop_mip_levels = 2}, {.variant = 7, .source = "albedo_fr.png"}};
    const std::string text = format_meta(meta);
    EXPECT_EQ(format_meta(meta), text);
    const std::expected<AssetMeta, ImportError> read = parse_meta(text);
    ASSERT_TRUE(read) << read.error().message << "\n" << text;
    EXPECT_EQ(*read, meta);

    // Defaults only: format, version and GUID; version 4 GUIDs.
    const AssetMeta minimal{.guid = generate_asset_guid()};
    const std::string short_text = format_meta(minimal);
    EXPECT_EQ(std::ranges::count(short_text, '\n'), 5) << short_text;
    EXPECT_EQ(*parse_meta(short_text), minimal);
    const std::string guid = std::format("{}", minimal.guid);
    EXPECT_EQ(guid[14], '4');
    EXPECT_NE(generate_asset_guid(), generate_asset_guid());

    // What is wrong is named by its path.
    const auto refused = [](std::string_view sidecar, std::string_view named)
    {
        const std::expected<AssetMeta, ImportError> result = parse_meta(sidecar);
        ASSERT_FALSE(result) << sidecar;
        EXPECT_NE(result.error().message.find(named), std::string::npos) << result.error().message;
    };
    const std::string head = std::format(R"("format": "gfx.asset.meta", "version": 1, "guid": "{}")", guid);
    refused(std::format("{{{}, \"colour\": 1}}", head), "'colour': unknown field");
    refused(std::format("{{{}, \"cook\": {{\"encoding\": \"BC9\"}}}}", head), "'cook/encoding': one of KEEP");
    refused(std::format("{{{}, \"cook\": {{\"supercompression_level\": 23}}}}", head), "'cook/supercompression_level'");
    refused(std::format("{{{}, \"texture\": {{\"keep_channels\": \"yes\"}}}}", head), "'texture/keep_channels': true or false");
    refused(std::format("{{{}, \"variants\": [{{\"variant\": 2}}, {{\"variant\": 2}}]}}", head), "'variants/1'");
    refused(std::format("{{{}, \"variants\": [{{\"source\": \"x.png\"}}]}}", head), "'variants/0'");
    refused(R"({"format": "gfx.asset.meta", "version": 1})", "'guid'");
    refused(R"({"format": "gfx.asset.meta", "version": 2, "guid": "3f1c9a2e-6b4d-4c8e-9a10-2b3c4d5e6f70"})", "'version'");
    refused(R"({"format": "other", "version": 1, "guid": "3f1c9a2e-6b4d-4c8e-9a10-2b3c4d5e6f70"})", "'format'");
    refused(std::format("{{{}, \"a/b\": 1}}", head), "'/'");
    const std::expected<AssetMeta, ImportError> broken = parse_meta("{\"format\": ");
    ASSERT_FALSE(broken);
    EXPECT_EQ(broken.error().code, ImportErrorCode::CORRUPT);
}

// ================================================================================================= Derived-data cache

TEST(DerivedDataCacheTest, EntriesAreFoundUntilDamagedAndSurviveConcurrentWriters)
{
    const ScratchDirectory directory{test_name()};
    DerivedDataCache cache{utf8(directory.path() / "cache")};
    const std::vector<std::byte> bytes = gfx::tests::noise(5000, 3);
    const Hash128 key = derived_data_key(bytes, "texture.stb_image 1.0.0 stb_image 2.30;", "settings", "variant=0");
    EXPECT_NE(key, derived_data_key(bytes, "texture.stb_image 1.0.1 stb_image 2.30;", "settings", "variant=0"));
    EXPECT_NE(key, derived_data_key(bytes, "texture.stb_image 1.0.0 stb_image 2.30;", "settingz", "variant=0"));
    EXPECT_NE(key, derived_data_key(bytes, "texture.stb_image 1.0.0 stb_image 2.30;", "settings", "variant=1"));
    EXPECT_EQ(hash_text(key).size(), 32U);
    EXPECT_FALSE(cache.find(key));
    const DerivedData data{.bytes = bytes, .dependencies = {{.path = "a/b.glsl", .hash = {.high = 1, .low = 2}}}};
    ASSERT_TRUE(cache.store(key, data));
    const std::optional<DerivedData> found = cache.find(key);
    ASSERT_TRUE(found);
    EXPECT_EQ(*found, data);

    // A damaged entry is a miss, and is removed.
    std::vector<std::byte> entry = read_file(std::filesystem::path{cache.entry_path(key)});
    entry[entry.size() / 2] ^= std::byte{0x40};
    std::ofstream{std::filesystem::path{cache.entry_path(key)}, std::ios::binary | std::ios::trunc}.write(reinterpret_cast<const char*>(entry.data()),
                                                                                                        static_cast<std::streamsize>(entry.size()));
    EXPECT_FALSE(cache.find(key));
    EXPECT_FALSE(std::filesystem::exists(std::filesystem::path{cache.entry_path(key)}));
    EXPECT_EQ(cache.statistics().damaged, 1U);

    // Eight writers of one key at once: readers always see a whole entry.
    {
        std::vector<std::jthread> threads;
        for (std::size_t thread = 0; thread < 8; ++thread)
        {
            threads.emplace_back([&]
                                 {
                                     for (std::size_t round = 0; round < 20; ++round)
                                     {
                                         cache.store(key, data);
                                         const std::optional<DerivedData> read = cache.find(key);
                                         EXPECT_TRUE(!read || *read == data);
                                     }
                                 });
        }
    }
    EXPECT_EQ(cache.find(key), data);
    EXPECT_EQ(cache.statistics().damaged, 1U);
}

// ================================================================================================= Cooker

TEST(AssetCookerTest, SourcesCookOnceThenComeFromTheCacheUntilTheyChange)
{
    const ScratchDirectory directory{test_name()};
    copy_corpus(directory);
    const std::filesystem::path root = directory.path();
    DerivedDataCache cache{utf8(root / "cache")};
    const auto cooker_for = [&] { return AssetCooker{CookerDescription{.cache = &cache, .root = utf8(root)}}; };

    // First: everything cooked (the texture's base and its variant with one level fewer); the include is a dependency.
    AssetCooker first = cooker_for();
    const std::vector<CookedAsset> cooked = cook_all(first, root);
    ASSERT_EQ(cooked.size(), 4U);
    EXPECT_EQ(first.statistics().cooked, 4U);
    EXPECT_EQ(first.statistics().cached, 0U);
    const auto find = [&](const std::vector<CookedAsset>& assets, std::string_view path, std::uint32_t variant) -> const CookedAsset&
    {
        const auto found = std::ranges::find_if(assets, [&](const CookedAsset& asset) { return asset.path == path && asset.variant == variant; });
        EXPECT_NE(found, assets.end()) << path;
        return *found;
    };
    const CookedAsset& albedo = find(cooked, "albedo.png", 0);
    const CookedAsset& smaller = find(cooked, "albedo.png", 1);
    EXPECT_EQ(albedo.type, asset_type_id<TextureAsset>());
    const std::expected<TextureAsset, AssetError> base = TextureAsset::decode(DecodeInput{.bytes = albedo.bytes});
    const std::expected<TextureAsset, AssetError> low = TextureAsset::decode(DecodeInput{.bytes = smaller.bytes});
    ASSERT_TRUE(base);
    ASSERT_TRUE(low);
    EXPECT_EQ(base->format, TextureFormat::BC7_SRGB_BLOCK);
    EXPECT_EQ(base->mip_levels, 5U);
    EXPECT_EQ(low->width, 8U);
    EXPECT_EQ(low->mip_levels, 4U);
    EXPECT_TRUE(std::ranges::equal(low->texels, std::span{base->texels}.subspan(static_cast<std::size_t>(base->level_offset(1)))));
    const CookedAsset& shader = find(cooked, "glow.frag", 0);
    EXPECT_EQ(shader.type, asset_type_id<ShaderAsset>());
    EXPECT_TRUE(std::ranges::any_of(shader.files, [](const std::string& file) { return file.ends_with("includes/common.glsl"); }));
    const std::expected<BlobAsset, AssetError> blob = BlobAsset::decode(DecodeInput{.bytes = find(cooked, "settings.json", 0).bytes});
    ASSERT_TRUE(blob);
    EXPECT_EQ(blob->schema, blob_schema("level"));

    // Second: everything from the cache, the same bytes.
    AssetCooker second = cooker_for();
    const std::vector<CookedAsset> again = cook_all(second, root);
    EXPECT_EQ(second.statistics().cached, 4U);
    EXPECT_EQ(second.statistics().cooked, 0U);
    for (std::size_t index = 0; index < again.size(); ++index)
    {
        EXPECT_EQ(again[index].bytes, cooked[index].bytes);
        EXPECT_TRUE(again[index].cached);
    }

    // The include changed: the shader alone cooked again; a sidecar's settings changed: that asset alone.
    write_text(root / "includes" / "common.glsl", "vec4 glow(vec2 position, float strength) { return vec4(position, strength, 1.0); }\n");
    AssetCooker third = cooker_for();
    const std::vector<CookedAsset> changed = cook_all(third, root);
    EXPECT_EQ(third.statistics().cooked, 1U);
    EXPECT_NE(find(changed, "glow.frag", 0).bytes, shader.bytes);
    write_text(root / "settings.json.meta", R"({"format": "gfx.asset.meta", "version": 1, "guid": "c4d5e6f7-0819-4a2b-9c3d-4e5f60718293", "blob": {"schema": "other"}})");
    AssetCooker fourth = cooker_for();
    const std::vector<CookedAsset> rescheduled = cook_all(fourth, root);
    EXPECT_EQ(fourth.statistics().cooked, 1U);
    EXPECT_EQ(BlobAsset::decode(DecodeInput{.bytes = find(rescheduled, "settings.json", 0).bytes})->schema, blob_schema("other"));
}

TEST(AssetCookerTest, SidecarsAreRequiredUnlessTheCookerMakesThem)
{
    const ScratchDirectory directory{test_name()};
    copy_corpus(directory);
    const std::filesystem::path root = directory.path();
    std::filesystem::remove(root / "settings.json.meta");
    AssetCooker strict{CookerDescription{.root = utf8(root)}};
    const std::expected<std::vector<CookedAsset>, ImportError> refused = strict.cook(utf8(root / "settings.json"));
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, ImportErrorCode::INVALID_CONTENT);
    EXPECT_NE(refused.error().message.find("--create-meta"), std::string::npos);

    // Made once with a new GUID; kept by the next cook.
    AssetCooker making{CookerDescription{.root = utf8(root), .create_missing_meta = true}};
    const std::expected<std::vector<CookedAsset>, ImportError> made = making.cook(utf8(root / "settings.json"));
    ASSERT_TRUE(made) << made.error().message;
    EXPECT_EQ(making.statistics().sidecars_created, 1U);
    const std::vector<std::byte> sidecar = read_file(root / "settings.json.meta");
    const std::expected<AssetMeta, ImportError> meta = parse_meta(std::string_view{reinterpret_cast<const char*>(sidecar.data()), sidecar.size()});
    ASSERT_TRUE(meta);
    EXPECT_EQ(meta->guid, made->front().guid);
    const std::expected<std::vector<CookedAsset>, ImportError> kept = making.cook(utf8(root / "settings.json"));
    ASSERT_TRUE(kept);
    EXPECT_EQ(kept->front().guid, meta->guid);
    EXPECT_EQ(making.statistics().sidecars_created, 1U);

    // A damaged sidecar is refused, naming itself.
    write_text(root / "glow.frag.meta", R"({"format": "gfx.asset.meta", "version": 1})");
    const std::expected<std::vector<CookedAsset>, ImportError> damaged = strict.cook(utf8(root / "glow.frag"));
    ASSERT_FALSE(damaged);
    EXPECT_TRUE(damaged.error().path.ends_with("glow.frag.meta"));
}

/// A blob importer whose source names a file it reads through the FileSource; @p during runs after that read (an editor
/// saving the file while the cook runs). With @p read_again it reads the file once more and keeps those bytes, else the first.
class EditedDuringImport final : public BlobImporter
{
public:
    EditedDuringImport(std::function<void(const std::string&)> during,
                       const bool& read_again)
        : m_during{std::move(during)}
        , m_read_again{&read_again}
    {
    }

    [[nodiscard]] auto information() const noexcept -> const ImporterInformation& override
    {
        static constexpr std::array<std::string_view, 1> EXTENSIONS{".during"};
        static const ImporterInformation INFORMATION{.identifier = "blob.edited_during_import",
                                                     .kind = ImportKind::BLOB,
                                                     .version = {.major = 1},
                                                     .library = "test",
                                                     .library_version = "1",
                                                     .license = "MIT",
                                                     .extensions = EXTENSIONS};
        return INFORMATION;
    }

    [[nodiscard]] auto import(const ByteSource& source,
                              const BlobImportSettings&,
                              const ImportContext& context) const noexcept -> std::expected<ImportedBlob, ImportError> override
    {
        // The first read, the edit, then (when asked) the second read.
        const std::string reference{reinterpret_cast<const char*>(source.bytes.data()), source.bytes.size()};
        std::expected<std::pair<std::string, std::vector<std::byte>>, ImportError> read = context.files->read(reference, source.path, context.limits);
        if (!read)
        {
            return std::unexpected(read.error());
        }
        m_during(read->first);
        if (*m_read_again)
        {
            read = context.files->read(reference, source.path, context.limits);
            if (!read)
            {
                return std::unexpected(read.error());
            }
        }
        return ImportedBlob{.schema = blob_schema("edited"), .bytes = std::move(read->second)};
    }

private:
    std::function<void(const std::string&)> m_during;
    const bool* m_read_again;
};

TEST(AssetCookerTest, FilesWrittenDuringACookAreCookedAgainNextTime)
{
    const ScratchDirectory directory{test_name()};
    const std::filesystem::path root = directory.path();
    write_text(root / "source.during", "data.txt");
    write_text(root / "data.txt", "version 1");
    write_text(root / "source.during.meta", format_meta(AssetMeta{.guid = generate_asset_guid(), .importer = "blob.edited_during_import"}));
    DerivedDataCache cache{utf8(root / "cache")};

    // The importer: the edit it lets in after its first read (none when empty), and whether it reads the file again.
    std::string edit{};
    bool read_again = false;
    ImporterRegistry registry = ImporterRegistry::with_builtins();
    registry.add(std::make_unique<EditedDuringImport>(
        [&](const std::string& path)
        {
            if (!edit.empty())
            {
                write_text(std::filesystem::path{std::u8string{path.begin(), path.end()}}, edit);
            }
        },
        read_again));
    struct Cooked
    {
        std::string text{};
        CookerStatistics statistics{};
    };
    const auto cook = [&]() -> Cooked
    {
        AssetCooker cooker{CookerDescription{.registry = &registry, .cache = &cache, .root = utf8(root)}};
        std::expected<std::vector<CookedAsset>, ImportError> cooked = cooker.cook(utf8(root / "source.during"));
        EXPECT_TRUE(cooked) << (cooked ? std::string{} : cooked.error().message);
        if (!cooked || cooked->size() != 1)
        {
            return {};
        }
        const std::expected<BlobAsset, AssetError> blob = BlobAsset::decode(DecodeInput{.bytes = cooked->front().bytes});
        EXPECT_TRUE(blob);
        return {.text = blob ? std::string{reinterpret_cast<const char*>(blob->bytes.data()), blob->bytes.size()} : std::string{},
                .statistics = cooker.statistics()};
    };

    // Saved while the cook ran: the output is the first version's; the next cook does not take it for the second's.
    edit = "version 2";
    EXPECT_EQ(cook().text, "version 1");
    edit.clear();
    const Cooked second = cook();
    EXPECT_EQ(second.text, "version 2");
    EXPECT_EQ(second.statistics.cooked, 1U);
    const Cooked third = cook();
    EXPECT_EQ(third.text, "version 2");
    EXPECT_EQ(third.statistics.cached, 1U);

    // Read twice with a save between (the bytes kept are the second's): nothing cached, so the file put back to what the first
    // read saw is cooked again rather than matched with output made from the other version.
    write_text(root / "data.txt", "version 3");
    edit = "version 4";
    read_again = true;
    EXPECT_EQ(cook().text, "version 4");
    edit.clear();
    read_again = false;
    write_text(root / "data.txt", "version 3");
    const Cooked put_back = cook();
    EXPECT_EQ(put_back.text, "version 3");
    EXPECT_EQ(put_back.statistics.cooked, 1U);
}

TEST(AssetCookerTest, PacksAreTheSameOnAnyNumberOfThreadsAndLoadThroughTheManager)
{
    const ScratchDirectory directory{test_name()};
    copy_corpus(directory);
    const std::filesystem::path root = directory.path();
    AssetCooker alone{CookerDescription{.root = utf8(root)}};
    const std::vector<CookedAsset> first = cook_all(alone, root);
    ThreadJobScheduler scheduler{8};
    AssetCooker together{CookerDescription{.scheduler = &scheduler, .root = utf8(root)}};
    const std::vector<CookedAsset> second = cook_all(together, root);
    ASSERT_TRUE(write_asset_pack(first, utf8(root / "one.gfxpack")));
    ASSERT_TRUE(write_asset_pack(second, utf8(root / "eight.gfxpack")));
    EXPECT_EQ(read_file(root / "one.gfxpack"), read_file(root / "eight.gfxpack"));

    // Two assets of one GUID and variant are refused.
    std::vector<CookedAsset> twice = first;
    twice.push_back(first.front());
    const std::expected<void, ImportError> refused = write_asset_pack(twice, utf8(root / "twice.gfxpack"));
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, ImportErrorCode::INVALID_CONTENT);

    // Mounted and loaded: the texture (both variants), the shader, the blob.
    ThreadPoolIoBackend io{2};
    VirtualFilesystem filesystem{io};
    ASSERT_TRUE(filesystem.mount({.path = utf8(root / "one.gfxpack"), .unbuffered = false}));
    PackAssetSource packs{filesystem};
    AssetManager manager{AssetManagerDescription{.source = &packs}};
    manager.register_type<TextureAsset>();
    manager.register_type<ShaderAsset>();
    manager.register_type<BlobAsset>();
    const AssetGuid albedo = *AssetGuid::parse("3f1c9a2e-6b4d-4c8e-9a10-2b3c4d5e6f70");
    AssetReference<TextureAsset> texture = manager.request<TextureAsset>(albedo);
    AssetReference<TextureAsset> low = manager.request<TextureAsset>(albedo, {.variant = 1});
    AssetReference<ShaderAsset> shader = manager.request<ShaderAsset>(*AssetGuid::parse("7a2b3c4d-5e6f-4a1b-8c2d-3e4f5a6b7c8d"));
    AssetReference<BlobAsset> blob = manager.request<BlobAsset>(*AssetGuid::parse("c4d5e6f7-0819-4a2b-9c3d-4e5f60718293"));
    std::uint64_t frame = 0;
    while (manager.statistics().ready < 4 && frame < 100000)
    {
        manager.pump(++frame);
    }
    ASSERT_EQ(manager.state(texture), AssetState::READY);
    ASSERT_EQ(manager.state(low), AssetState::READY);
    ASSERT_EQ(manager.state(shader), AssetState::READY);
    ASSERT_EQ(manager.state(blob), AssetState::READY);
    EXPECT_EQ(manager.get(texture).width, 16U);
    EXPECT_EQ(manager.get(low).width, 8U);
    EXPECT_EQ(manager.get(shader).stage, ShaderAssetStage::FRAGMENT);
    EXPECT_EQ(manager.get(blob).schema, blob_schema("level"));
}

TEST(AssetCookerTest, ThePackCookedAtBuildTimeHoldsTheCorpus)
{
    // gfx_add_assets() cooked tests/assets/cook_corpus into GFX_TEST_COOKED_PACK when this executable was built.
    const std::vector<std::byte> bytes = read_file(std::filesystem::path{GFX_TEST_COOKED_PACK});
    const std::expected<PackView, PackReadError> view = PackView::parse(bytes);
    ASSERT_TRUE(view);
    EXPECT_EQ(view->entry_count(), 4U);
    EXPECT_TRUE(view->find({.guid = *AssetGuid::parse("3f1c9a2e-6b4d-4c8e-9a10-2b3c4d5e6f70"), .variant = 1}));
    EXPECT_TRUE(view->find({.guid = *AssetGuid::parse("7a2b3c4d-5e6f-4a1b-8c2d-3e4f5a6b7c8d")}));
}

} // namespace
