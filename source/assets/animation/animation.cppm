/// @file animation.cppm
/// @brief The bridge between the asset manager and the animation library (target gfx::assets_animation): AnimationAsset, a
///        `.gfxanim` file (written by gfx_animation_importer, stored as it is by the asset cooker) loaded and validated by
///        gfx::animation's reader on the asset manager's workers, then added to an AnimationLibrary; AnimationLibraryAssets
///        keeps such assets in a library and hands it their reloads (the asset manager's hot reload: the clips replaced
///        behind their handles). The animation library reads no files itself (asset manager AM9.7).
///
/// @code
/// manager.register_type<gfx::assets::AnimationAsset>();
/// gfx::assets::AnimationLibraryAssets animations{manager, library};
/// auto hero = manager.request<gfx::assets::AnimationAsset>(hero_guid);
/// // ... once READY:
/// const gfx::animation::AssetContents& contents = animations.add(hero);
/// // each frame, after manager.pump(frame) (and the hot reloader's poll() in Debug builds):
/// animations.update();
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

/// @brief Animation assets of an AssetManager kept in an AnimationLibrary, with their reloads: add() puts a READY asset in the
///        library and keeps a reference to it; update(), after each of the manager's pumps, hands the new version of every
///        asset the manager reloaded (AssetManager::reloads(): a reload asked by reload() or by the AssetHotReloader) to
///        AnimationLibrary::reload_asset() — its clips replaced behind their handles, the characters rebinding at their
///        system's next update. A reload the manager could not load keeps the old version (reported UNREADABLE). The
///        manager's owning thread, outside the AnimationSystem's update; both must outlive this object.
class AnimationLibraryAssets
{
public:
    AnimationLibraryAssets(AssetManager& manager,
                           animation::AnimationLibrary& library);

    AnimationLibraryAssets(const AnimationLibraryAssets&) = delete;
    auto operator=(const AnimationLibraryAssets&) -> AnimationLibraryAssets& = delete;

    /// @brief Adds @p asset's file to the library (once: an asset added again returns what it holds) and follows its reloads.
    /// @throws AssetManagerError when @p asset is not READY in this manager.
    /// @throws animation::AnimationError when the library refuses the file.
    auto add(const AssetReference<AnimationAsset>& asset) -> const animation::AssetContents&;

    /// @brief What the library holds of @p asset (its clips grow when a reload adds clips); null when it was not added.
    [[nodiscard]] auto contents(AssetHandle<AnimationAsset> asset) const noexcept -> const animation::AssetContents*;

    /// @brief The reloads of the last pump() for the assets added, each handed to the library, in the manager's order. Valid
    ///        until the next update().
    auto update() -> std::span<const animation::AssetReload>;

private:
    struct Entry
    {
        AssetReference<AnimationAsset> asset{};
        animation::AssetContents contents{};
    };

    AssetManager* m_manager = nullptr;
    animation::AnimationLibrary* m_library = nullptr;
    std::deque<Entry> m_entries{};                  ///< A deque: add() returns references that must stay valid.
    std::vector<animation::AssetReload> m_reloads{};
};

} // namespace gfx::assets
