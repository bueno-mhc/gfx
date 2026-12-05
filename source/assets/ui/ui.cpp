// UiAtlasAsset: `.uiatlas` files loaded by the UI library (see ui.cppm).
module gfx.assets.ui;

import std;
import gfx.core.errors;

namespace gfx::assets
{

// The cooker recognizes `.uiatlas` files by the asset library's copy of their magic.
static_assert(std::ranges::equal(UI_ATLAS_FILE_MAGIC, ui::UI_ATLAS_MAGIC), "UI_ATLAS_FILE_MAGIC disagrees with gfx::ui");

auto
UiAtlasAsset::decode(const DecodeInput& input) -> std::expected<UiAtlasAsset, AssetError>
{
    // Validated first (no exception for a damaged file), then loaded: the atlas keeps its copy of the bytes.
    std::vector<std::byte> blob(input.bytes.begin(), input.bytes.end());
    const std::expected<ui::AtlasView, ui::AtlasReadError> view = ui::AtlasView::parse(std::span<const std::byte>{blob}, ui::AtlasVerification::CHECKSUMS);
    if (!view)
    {
        const bool version = view.error().problem == ui::AtlasProblem::UNSUPPORTED_VERSION;
        return std::unexpected(AssetError{.code = version ? AssetErrorCode::UNSUPPORTED_VERSION : AssetErrorCode::CORRUPT,
                                          .message = version ? "a .uiatlas file of another major version" : "gfx::ui refused the .uiatlas file"});
    }
    try
    {
        return UiAtlasAsset{.atlas = ui::FontAtlas::load(std::move(blob), ui::AtlasVerification::STRUCTURE)};
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::OUT_OF_MEMORY, .message = "no memory for the atlas's pages"});
    }
    catch (const Error&)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::CORRUPT, .message = "gfx::ui could not decompress the atlas"});
    }
}

} // namespace gfx::assets
