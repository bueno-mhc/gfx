// AnimationAsset: `.gfxanim` files validated by the animation library's reader (see animation.cppm).
module gfx.assets.animation;

import std;

namespace gfx::assets
{

// The cooker recognizes `.gfxanim` files by the asset library's copy of their magic.
static_assert(std::ranges::equal(ANIMATION_FILE_MAGIC, animation::ANIMATION_ASSET_MAGIC), "ANIMATION_FILE_MAGIC disagrees with gfx::animation");
static_assert(alignof(std::max_align_t) >= animation::ANIMATION_ASSET_ALIGNMENT, "the allocator's alignment does not cover .gfxanim's");

auto
AnimationAsset::decode(const DecodeInput& input) -> std::expected<AnimationAsset, AssetError>
{
    AnimationAsset asset{};
    asset.blob.assign(input.bytes.begin(), input.bytes.end());
    const std::expected<animation::AnimationAssetView, animation::AssetReadError> view =
        animation::AnimationAssetView::parse(std::span<const std::byte>{asset.blob}, animation::AssetVerification::CHECKSUMS);
    if (!view)
    {
        const bool version = view.error().problem == animation::AssetProblem::UNSUPPORTED_VERSION;
        return std::unexpected(AssetError{.code = version ? AssetErrorCode::UNSUPPORTED_VERSION : AssetErrorCode::CORRUPT,
                                          .message = version ? "a .gfxanim file of another major version" : "gfx::animation refused the .gfxanim file"});
    }
    return asset;
}

auto
AnimationAsset::view() const -> animation::AnimationAssetView
{
    return *animation::AnimationAssetView::parse(std::span<const std::byte>{blob}, animation::AssetVerification::STRUCTURE);
}

auto
AnimationAsset::add_to(animation::AnimationLibrary& library) const -> animation::AssetContents
{
    return library.add_asset(blob);
}

// ================================================================================================= AnimationLibraryAssets

AnimationLibraryAssets::AnimationLibraryAssets(AssetManager& manager,
                                               animation::AnimationLibrary& library)
    : m_manager{&manager}
    , m_library{&library}
{
}

auto
AnimationLibraryAssets::add(const AssetReference<AnimationAsset>& asset) -> const animation::AssetContents&
{
    // Once per asset; READY in this manager, or refused.
    const auto existing = std::ranges::find_if(m_entries, [&](const Entry& entry) { return entry.asset.handle() == asset.handle(); });
    if (existing != m_entries.end())
    {
        return existing->contents;
    }
    if (!asset.is_valid() || asset.untyped().manager() != m_manager || m_manager->state(asset) != AssetState::READY)
    {
        throw AssetManagerError({.subsystem = AssetSubsystem::CORE,
                                 .operation = "AnimationLibraryAssets::add",
                                 .problems = {"the animation asset is not READY in this object's asset manager"},
                                 .suggestion = "pump the manager until the asset is READY (AssetManager::state), then add it"});
    }
    Entry& entry = m_entries.emplace_back(Entry{.asset = asset, .contents = m_manager->get(asset).add_to(*m_library)});
    return entry.contents;
}

auto
AnimationLibraryAssets::contents(AssetHandle<AnimationAsset> asset) const noexcept -> const animation::AssetContents*
{
    const auto found = std::ranges::find_if(m_entries, [&](const Entry& entry) { return entry.asset.handle() == asset; });
    return found == m_entries.end() ? nullptr : &found->contents;
}

auto
AnimationLibraryAssets::update() -> std::span<const animation::AssetReload>
{
    // Each reload of an asset added: its new version to the library, or the failure reported (the old version stays).
    m_reloads.clear();
    for (const AssetReload& reload : m_manager->reloads())
    {
        const auto entry = std::ranges::find_if(m_entries, [&](const Entry& candidate) { return candidate.asset.untyped().handle() == reload.handle; });
        if (entry == m_entries.end())
        {
            continue;
        }
        if (reload.error)
        {
            m_reloads.push_back({.result = animation::AssetReloadResult::UNREADABLE,
                                 .message = std::format("the asset manager could not load the new version: {}", reload.error.message)});
            continue;
        }
        m_reloads.push_back(m_library->reload_asset(entry->contents, m_manager->get(entry->asset).blob));
    }
    return m_reloads;
}

} // namespace gfx::assets
