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

} // namespace gfx::assets
