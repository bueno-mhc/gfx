/// @file shadowing.cppm
/// @brief Cascaded shadow maps' geometry (render-design.md R7), in double precision: where the cascades split the first view's
///        depth (Zhang's practical split scheme), the smallest sphere around each slice of the view's frustum (a sphere's
///        projection does not change as the camera turns, so a cascade's texels keep their size), a basis along the light fixed in
///        the world, the sphere's center snapped to that basis's texel grid (a static scene's shadow map is the same texels
///        wherever the camera is: edges do not crawl), and each cascade's record and culling planes relative to the frame's origin.
///        The Renderer builds its cascades with these functions; tests check them and use them to know what the shaders read.
export module gfx.renderer:shadowing;

import std;
import gfx.renderer.enums;
import gfx.renderer.records;
import :shading;

export namespace gfx::renderer::shadowing
{

/// @brief The view depths bounding each cascade: entry k is where cascade k starts, entry @p cascades where the last one ends
///        (@p far_depth); a blend by @p blend of uniform (0) and logarithmic (1) splits between @p near_depth and @p far_depth.
[[nodiscard]] auto cascade_splits(double near_depth,
                                  double far_depth,
                                  std::uint32_t cascades,
                                  double blend) noexcept -> std::array<double, RENDERER_MAXIMUM_CASCADES + 1>;

/// @brief A sphere around a slice of a view's frustum: its center's depth along the view's axis and its radius.
struct SliceSphere
{
    double depth = 0.0;
    double radius = 0.0;
};

/// @brief The smallest sphere around the slice between view depths @p near_depth and @p far_depth of a perspective frustum whose
///        sides lean by @p tangent_x and @p tangent_y (the tangents of the half-angles); its center lies on the view's axis.
[[nodiscard]] auto perspective_slice_sphere(double near_depth,
                                            double far_depth,
                                            double tangent_x,
                                            double tangent_y) noexcept -> SliceSphere;

/// @brief The smallest sphere around the slice between @p near_depth and @p far_depth of an orthographic view of half-extents
///        @p half_width and @p half_height (centered on the view's axis).
[[nodiscard]] auto orthographic_slice_sphere(double near_depth,
                                             double far_depth,
                                             double half_width,
                                             double half_height) noexcept -> SliceSphere;

/// @brief An orthonormal basis along a light, fixed in the world: @p toward the light, @p right and @p up across it (up leans
///        toward the world's +Y, or −Z when the light comes from straight above or below).
struct LightBasis
{
    shading::Double3 right{};
    shading::Double3 up{};
    shading::Double3 toward{};
};

/// @brief The basis along a light whose rays come from @p toward_light (unit, toward the light).
[[nodiscard]] auto light_basis(shading::Double3 toward_light) noexcept -> LightBasis;

/// @brief A cascade: the sphere it covers, its center on the texel grid of the light's basis, and its texels' size.
struct CascadeFit
{
    WorldPoint center{};
    double radius = 0.0;
    double texel_size = 0.0;
};

/// @brief The cascade covering the sphere of @p center and @p radius with @p resolution texels across: the radius R grown so that
///        the snapped sphere still holds the given one with @p margin_texels texels to spare (R = radius × resolution /
///        (resolution − 2 (margin_texels + 1)): the snap moves the center by less than a texel), texels of 2R / resolution, the
///        center moved to the nearest multiple of a texel along each axis of @p basis (in world coordinates). The shading reads a
///        point from a cascade only when the filter and the biases (the margin) stay inside it: every point of the given sphere is.
/// @pre resolution > 2 (margin_texels + 1).
[[nodiscard]] auto fit_cascade(const WorldPoint& center,
                               double radius,
                               const LightBasis& basis,
                               std::uint32_t resolution,
                               double margin_texels = 0.0) noexcept -> CascadeFit;

/// @brief The cascade's record relative to @p origin: the orthographic view-projection along the light (x across the basis's
///        right, y down the basis's up, depth 1 at the sphere's side toward the light and 0 at the far side), the sphere, the
///        texel size and the clip depth per meter toward the light.
[[nodiscard]] auto cascade_record(const CascadeFit& fit,
                                  const LightBasis& basis,
                                  const WorldPoint& origin) noexcept -> GpuShadowCascade;

/// @brief The cascade's culling planes relative to @p origin (inward normal xyz, w: inside when dot(n, p) + w ≥ 0): the four sides,
///        the far side, and no near side (casters between the sphere and the light shadow it: depth clamping keeps them).
[[nodiscard]] auto cascade_planes(const CascadeFit& fit,
                                  const LightBasis& basis,
                                  const WorldPoint& origin) noexcept -> std::array<float, 24>;

} // namespace gfx::renderer::shadowing
