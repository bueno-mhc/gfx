/// @file ui.cppm
/// @brief The bridge between the asset manager and the UI library (target gfx::assets_ui): UiAtlasAsset, a `.uiatlas` file
///        (written by gfx_ui_atlas_builder, stored as it is by the asset cooker) loaded as a gfx::ui::FontAtlas on the asset
///        manager's workers — its tables validated, its pages and shaping font decompressed — ready for
///        FontLibrary::add_atlas(). It replaces FontAtlas::load_file() for applications that load through the asset manager.
///
/// @code
/// manager.register_type<gfx::assets::UiAtlasAsset>();
/// auto fonts = manager.request<gfx::assets::UiAtlasAsset>(fonts_guid);
/// // ... once READY:
/// const gfx::ui::FontAtlasHandle atlas = context.fonts().add_atlas(manager.get(fonts).atlas);
/// @endcode
export module gfx.assets.ui;

export import gfx.assets;
export import gfx.ui.enums;
export import gfx.ui.handles;
export import gfx.ui.atlas_format;
export import gfx.ui.text;

import std;

export namespace gfx::assets
{

/// @brief A `.uiatlas` file loaded (see the file's description).
struct UiAtlasAsset
{
    static constexpr std::string_view ASSET_TYPE_NAME = UI_ATLAS_ASSET_TYPE_NAME;

    std::shared_ptr<const ui::FontAtlas> atlas{}; ///< The atlas (it keeps the file's bytes).

    /// @brief Validates the file with every checksum and loads it: CORRUPT (or UNSUPPORTED_VERSION for another major
    ///        version) when gfx::ui's reader refuses it.
    static auto decode(const DecodeInput& input) -> std::expected<UiAtlasAsset, AssetError>;

    /// @brief No atlas.
    static auto placeholder() -> UiAtlasAsset
    {
        return UiAtlasAsset{};
    }

    /// @brief The memory its file holds (the decompressed pages besides).
    [[nodiscard]] auto memory_bytes() const noexcept -> std::uint64_t
    {
        return sizeof(UiAtlasAsset) + (atlas ? atlas->view().blob().size() : 0);
    }
};

} // namespace gfx::assets
