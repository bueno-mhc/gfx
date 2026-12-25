/// @file culling.cppm
/// @brief The culling's decisions on the CPU: the same operations, in the same order, as the culling pass
///        (shaders/renderer_cull.comp), so tests check the GPU's decisions against them and applications can predict them.
///
/// - Frustum: an instance's bounding sphere (the mesh's sphere through the model matrix, its radius times the largest scale) is
///   outside when it lies wholly behind one of the six planes.
/// - Occlusion: the eight corners of the instance's bounding box are projected; if any is at or behind the camera the instance
///   is visible. Otherwise their screen rectangle selects the finest level of the hierarchical depth at which it covers at most
///   RENDERER_OCCLUSION_TEXELS texels per axis; the instance is occluded when its nearest depth (the largest: depth is reversed)
///   is smaller than the farthest depth (the smallest) of those texels.
/// - The hierarchical depth's level k has Vulkan's mip size, max(1, size >> k); a level-0 texel i lies in texel
///   min(i >> k, size_k − 1) of level k, and each texel of level k is the minimum of the level k − 1 texels it covers.
export module gfx.renderer:culling;

import std;
import gfx.core.math;
import gfx.renderer.enums;
export import gfx.renderer.records;

export namespace gfx::renderer
{

/// @brief An instance's bounding sphere relative to the frame's origin.
struct CullingSphere
{
    Vector3 center{};  ///< Its center.
    float radius = 0;  ///< Its radius.
};

/// @brief The bounding sphere of @p instance drawing @p mesh.
[[nodiscard]] constexpr auto
instance_sphere(const GpuInstance& instance,
                const GpuMesh& mesh) noexcept -> CullingSphere
{
    return {.center = apply_model_rows(instance.model, {.x = mesh.center[0], .y = mesh.center[1], .z = mesh.center[2]}),
            .radius = mesh.radius * instance.maximum_scale};
}

/// @brief How far inside the view volume @p sphere is: the smallest of (distance to a plane + radius) over the six planes of
///        @p planes (GpuView::planes). Negative: outside; near 0: on the edge (decisions there may differ by rounding).
[[nodiscard]] constexpr auto
frustum_margin(const std::array<float, 24>& planes,
               const CullingSphere& sphere) noexcept -> float
{
    float margin = std::numeric_limits<float>::max();
    for (std::size_t plane = 0; plane < 6; ++plane)
    {
        const float distance = planes[plane * 4] * sphere.center.x + planes[plane * 4 + 1] * sphere.center.y + planes[plane * 4 + 2] * sphere.center.z +
                               planes[plane * 4 + 3];
        margin = std::min(margin, distance + sphere.radius);
    }
    return margin;
}

/// @brief Whether @p sphere is (at least partly) inside the view volume of @p planes.
[[nodiscard]] constexpr auto
sphere_in_frustum(const std::array<float, 24>& planes,
                  const CullingSphere& sphere) noexcept -> bool
{
    return frustum_margin(planes, sphere) >= 0.0F;
}

/// @brief An instance's bounding box on the screen.
struct ProjectedBox
{
    bool in_front = false;     ///< Every corner is in front of the camera (else the box is never occluded).
    float minimum_u = 0.0F;    ///< Left edge, in [0, 1] of the image's width before clamping.
    float minimum_v = 0.0F;    ///< Top edge.
    float maximum_u = 0.0F;    ///< Right edge.
    float maximum_v = 0.0F;    ///< Bottom edge.
    float nearest_depth = 0.0F;///< The largest depth of its corners (reversed depth: the nearest).
};

/// @brief The screen rectangle and nearest depth of @p instance's bounding box (from @p mesh) under the column-major
///        @p view_projection (GpuView::view_projection).
[[nodiscard]] constexpr auto
project_box(const std::array<float, 16>& view_projection,
            const GpuInstance& instance,
            const GpuMesh& mesh) noexcept -> ProjectedBox
{
    ProjectedBox box{.in_front = true,
                     .minimum_u = std::numeric_limits<float>::max(),
                     .minimum_v = std::numeric_limits<float>::max(),
                     .maximum_u = std::numeric_limits<float>::lowest(),
                     .maximum_v = std::numeric_limits<float>::lowest(),
                     .nearest_depth = 0.0F};
    for (std::uint32_t corner = 0; corner < 8; ++corner)
    {
        const Vector3 local{.x = (corner & 1U) != 0 ? mesh.box_maximum[0] : mesh.box_minimum[0],
                            .y = (corner & 2U) != 0 ? mesh.box_maximum[1] : mesh.box_minimum[1],
                            .z = (corner & 4U) != 0 ? mesh.box_maximum[2] : mesh.box_minimum[2]};
        const Vector3 world = apply_model_rows(instance.model, local);
        const auto clip = [&](std::size_t row)
        {
            return view_projection[row] * world.x + view_projection[4 + row] * world.y + view_projection[8 + row] * world.z + view_projection[12 + row];
        };
        const float w = clip(3);
        if (w <= RENDERER_NEAR_W)
        {
            box.in_front = false;
            return box;
        }
        const float u = clip(0) / w * 0.5F + 0.5F;
        const float v = clip(1) / w * 0.5F + 0.5F;
        const float depth = clip(2) / w;
        box.minimum_u = std::min(box.minimum_u, u);
        box.maximum_u = std::max(box.maximum_u, u);
        box.minimum_v = std::min(box.minimum_v, v);
        box.maximum_v = std::max(box.maximum_v, v);
        box.nearest_depth = std::max(box.nearest_depth, depth);
    }
    return box;
}

/// @brief The texels of one level of the hierarchical depth an occlusion test reads.
struct OcclusionRegion
{
    std::uint32_t level = 0;   ///< The level.
    std::uint32_t minimum_x = 0; ///< First texel column at that level.
    std::uint32_t minimum_y = 0; ///< First texel row.
    std::uint32_t maximum_x = 0; ///< Last texel column (included).
    std::uint32_t maximum_y = 0; ///< Last texel row (included).
};

/// @brief The size of level @p level of an image of size @p size.
[[nodiscard]] constexpr auto
level_size(std::uint32_t size,
           std::uint32_t level) noexcept -> std::uint32_t
{
    const std::uint32_t shifted = size >> level;
    return shifted == 0 ? 1U : shifted;
}

/// @brief The region of the hierarchical depth (of @p width × @p height level-0 texels and @p levels levels) the occlusion test
///        of @p box reads; std::nullopt when the box is never occluded (a corner at or behind the camera, or off the screen).
[[nodiscard]] constexpr auto
occlusion_region(const ProjectedBox& box,
                 std::uint32_t width,
                 std::uint32_t height,
                 std::uint32_t levels) noexcept -> std::optional<OcclusionRegion>
{
    if (!box.in_front || box.maximum_u < 0.0F || box.minimum_u > 1.0F || box.maximum_v < 0.0F || box.minimum_v > 1.0F)
    {
        return std::nullopt;
    }
    const auto texel = [](float coordinate, std::uint32_t size) -> std::uint32_t
    {
        const float clamped = coordinate < 0.0F ? 0.0F : coordinate > 1.0F ? 1.0F : coordinate;
        const auto index = static_cast<std::uint32_t>(clamped * static_cast<float>(size));
        return index < size ? index : size - 1;
    };
    const std::uint32_t x0 = texel(box.minimum_u, width);
    const std::uint32_t x1 = texel(box.maximum_u, width);
    const std::uint32_t y0 = texel(box.minimum_v, height);
    const std::uint32_t y1 = texel(box.maximum_v, height);
    for (std::uint32_t level = 0; level < levels; ++level)
    {
        const std::uint32_t level_width = level_size(width, level);
        const std::uint32_t level_height = level_size(height, level);
        const OcclusionRegion region{.level = level,
                                     .minimum_x = std::min(x0 >> level, level_width - 1),
                                     .minimum_y = std::min(y0 >> level, level_height - 1),
                                     .maximum_x = std::min(x1 >> level, level_width - 1),
                                     .maximum_y = std::min(y1 >> level, level_height - 1)};
        if (region.maximum_x - region.minimum_x < RENDERER_OCCLUSION_TEXELS && region.maximum_y - region.minimum_y < RENDERER_OCCLUSION_TEXELS)
        {
            return region;
        }
    }
    return std::nullopt;
}

/// @brief Whether @p box is occluded by the hierarchical depth whose texel (level, x, y) @p texel returns.
template<class Texel>
[[nodiscard]] constexpr auto
occluded(const ProjectedBox& box,
         std::uint32_t width,
         std::uint32_t height,
         std::uint32_t levels,
         Texel&& texel) -> bool
{
    const std::optional<OcclusionRegion> region = occlusion_region(box, width, height, levels);
    if (!region)
    {
        return false;
    }
    float farthest = std::numeric_limits<float>::max();
    for (std::uint32_t y = region->minimum_y; y <= region->maximum_y; ++y)
    {
        for (std::uint32_t x = region->minimum_x; x <= region->maximum_x; ++x)
        {
            farthest = std::min(farthest, static_cast<float>(texel(region->level, x, y)));
        }
    }
    return box.nearest_depth < farthest;
}

} // namespace gfx::renderer
