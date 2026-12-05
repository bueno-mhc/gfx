/// @file animation.cppm
/// @brief The bridge between the asset manager and the animation library (target gfx::assets_animation): AnimationAsset, a
///        `.gfxanim` file (written by gfx_animation_importer, stored as it is by the asset cooker) loaded and validated by
///        gfx::animation's reader on the asset manager's workers, then added to an AnimationLibrary — which replaces
///        AnimationLibrary::add_asset_file() for applications that load through the asset manager.
///
/// @code
/// manager.register_type<gfx::assets::AnimationAsset>();
/// auto hero = manager.request<gfx::assets::AnimationAsset>(hero_guid);
/// // ... once READY:
/// const gfx::animation::AssetContents contents = manager.get(hero).add_to(library);
/// @endcode
export module gfx.assets.animation;

export import gfx.assets;
export import gfx.animation;

import std;

export namespace gfx::assets
{

/// @brief A `.gfxanim` file loaded (see the file's description).
struct AnimationAsset
{
    static constexpr std::string_view ASSET_TYPE_NAME = ANIMATION_ASSET_TYPE_NAME;

    std::vector<std::byte> blob{}; ///< The file, validated (aligned to ANIMATION_ASSET_ALIGNMENT: the allocator's alignment).

    /// @brief Validates the file with every checksum: CORRUPT (or UNSUPPORTED_VERSION for another major version) when
    ///        gfx::animation's reader refuses it.
    static auto decode(const DecodeInput& input) -> std::expected<AnimationAsset, AssetError>;

    /// @brief No file.
    static auto placeholder() -> AnimationAsset
    {
        return AnimationAsset{};
    }

    /// @brief The memory it holds.
    [[nodiscard]] auto memory_bytes() const noexcept -> std::uint64_t
    {
        return sizeof(AnimationAsset) + blob.capacity();
    }

    /// @brief A view of the file (structure checked again, cheaply; its checksums were checked when it was decoded).
    [[nodiscard]] auto view() const -> animation::AnimationAssetView;

    /// @brief Adds the file to @p library (which keeps its own copy): its skeletons, clips, skins and meshes by handle.
    auto add_to(animation::AnimationLibrary& library) const -> animation::AssetContents;
};

} // namespace gfx::assets
