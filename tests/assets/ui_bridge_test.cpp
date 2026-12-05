// `.uiatlas` files through the asset manager (AM5.3): an atlas gfx_add_ui_atlas() built at build time, stored as it is by
// precooked.gfx, loaded by gfx::assets_ui's UiAtlasAsset into a gfx::ui::FontAtlas on the manager's workers and added to a
// FontLibrary; damaged atlases fail to load.
#include <gtest/gtest.h>

import std;
import gfx.assets.ui;
import gfx.assets.import;
import gfx.tests.assets_support;

#include "bridge_test_support.hpp"

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::ScratchDirectory;

auto
test_name() -> std::string
{
    const testing::TestInfo* information = testing::UnitTest::GetInstance()->current_test_info();
    return std::format("{}_{}", information->test_suite_name(), information->name());
}

/// The atlas built for this test (Noto Sans, Basic Latin).
auto
built_atlas() -> std::vector<std::byte>
{
    std::ifstream file{std::filesystem::path{GFX_TEST_UI_ATLAS}, std::ios::binary};
    std::vector<char> characters{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    const auto* first = reinterpret_cast<const std::byte*>(characters.data());
    return {first, first + characters.size()};
}

TEST(UiAtlasBridgeTest, AtlasesLoadThroughTheManagerIntoAFontLibrary)
{
    const std::vector<std::byte> atlas = built_atlas();
    ASSERT_GT(atlas.size(), 64U);
    const ScratchDirectory directory{test_name()};
    gfx::tests::write_file(directory.file("latin.uiatlas"), atlas);
    const AssetMeta meta{.guid = generate_asset_guid()};
    gfx::tests::write_sidecar(directory, "latin.uiatlas", meta);

    const ImporterRegistry registry = ImporterRegistry::with_builtins();
    EXPECT_EQ(registry.kind_of({.bytes = atlas, .path = "x.bin"}), ImportKind::PRECOOKED);
    const std::vector<CookedAsset> cooked = gfx::tests::cook_into_pack(directory, {"latin.uiatlas"}, "fonts.gfxpack");
    ASSERT_EQ(cooked.size(), 1U);
    EXPECT_EQ(cooked[0].type, asset_type_id<UiAtlasAsset>());
    EXPECT_EQ(cooked[0].bytes, atlas);

    gfx::tests::PackManager packs{directory.file("fonts.gfxpack")};
    AssetManager& manager = packs.manager();
    manager.register_type<UiAtlasAsset>();
    AssetReference<UiAtlasAsset> fonts = manager.request<UiAtlasAsset>(meta.guid);
    ASSERT_EQ(packs.settle(fonts), AssetState::READY) << manager.error(fonts).message;
    const std::shared_ptr<const ui::FontAtlas>& loaded = manager.get(fonts).atlas;
    ASSERT_NE(loaded, nullptr);
    const std::expected<ui::AtlasView, ui::AtlasReadError> view = ui::AtlasView::parse(std::span<const std::byte>{atlas});
    ASSERT_TRUE(view);
    EXPECT_EQ(loaded->view().glyph_count(), view->glyph_count());
    EXPECT_GE(manager.get(fonts).memory_bytes(), atlas.size());
    ui::FontLibrary library;
    const ui::FontAtlasHandle handle = library.add_atlas(loaded);
    EXPECT_EQ(library.atlas(handle), loaded);
}

TEST(UiAtlasBridgeTest, DamagedAtlasesAreRefused)
{
    std::vector<std::byte> damaged = built_atlas();
    damaged[damaged.size() / 2] ^= std::byte{0x10};
    const std::expected<UiAtlasAsset, AssetError> refused = UiAtlasAsset::decode({.bytes = damaged});
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, AssetErrorCode::CORRUPT);
    std::vector<std::byte> truncated = built_atlas();
    truncated.resize(truncated.size() - 32);
    EXPECT_FALSE(UiAtlasAsset::decode({.bytes = truncated}));
    EXPECT_TRUE(UiAtlasAsset::decode({.bytes = built_atlas()}));
}

} // namespace
