/// @file
/// @brief The CPU references of the screen-space effects: ground-truth ambient occlusion's horizons and blur
///        (renderer_ambient_occlusion.comp operation by operation), from a view's record and its read-back depth and normals.
module;

export module gfx.renderer:screen_space;

import std;
import gfx.renderer.enums;
import gfx.renderer.records;

export namespace gfx::renderer
{

/// @brief A view's depth and G-buffer normals read back, as the screen-space passes read them.
struct ScreenSpaceImages
{
    std::uint32_t width = 0;         ///< Pixels across.
    std::uint32_t height = 0;        ///< Pixels down.
    std::span<const float> depth{};  ///< One reversed depth per pixel, rows from the top (0: nothing drawn).
    std::span<const float> normal{}; ///< Four floats per pixel (normal xyz, roughness), rows from the top.
};

/// @brief The ambient occlusion's horizons at @p x, @p y of @p view (its first pass, before the blur): 1 where nothing is drawn or the
///        radius projects below a pixel.
[[nodiscard]] auto ambient_occlusion_horizons(const GpuView& view,
                                              const ScreenSpaceImages& images,
                                              std::uint32_t x,
                                              std::uint32_t y) -> float;

/// @brief The blurred ambient occlusion at @p x, @p y: the mean of @p horizons (one per pixel) over the 4 × 4 pixels around it on its
///        plane.
[[nodiscard]] auto ambient_occlusion_blur(const GpuView& view,
                                          const ScreenSpaceImages& images,
                                          std::span<const float> horizons,
                                          std::uint32_t x,
                                          std::uint32_t y) -> float;

} // namespace gfx::renderer
