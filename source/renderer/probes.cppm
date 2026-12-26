/// @file
/// @brief The probe volumes' CPU references (render-design.md R10d): the rays a probe traces in a frame and the octahedral maps its
///        irradiance and distances are kept in — gfx/renderer/probes.glsl and renderer_probes.glsl operation by operation.
module;

export module gfx.renderer:probes;

import std;
import gfx.renderer.enums;

export namespace gfx::renderer
{

/// @brief The rotation (unit quaternion x, y, z, w) turning every probe's rays in frame @p frame: a new one each frame, so the rays
///        of successive frames cover the sphere between each other's.
[[nodiscard]] auto probe_ray_rotation(std::uint64_t frame) noexcept -> std::array<float, 4>;

/// @brief Ray @p index of @p count of a probe: the spherical Fibonacci set turned by @p rotation (renderer_probes.glsl's
///        probe_ray_direction(), in float).
[[nodiscard]] auto probe_ray_direction(std::uint32_t index,
                                       std::uint32_t count,
                                       const std::array<float, 4>& rotation) noexcept -> std::array<float, 3>;

/// @brief The octahedral coordinates in [-1, 1]² of unit direction @p direction.
[[nodiscard]] auto probe_octahedral(const std::array<float, 3>& direction) noexcept -> std::array<float, 2>;

/// @brief The unit direction of octahedral coordinates @p uv.
[[nodiscard]] auto probe_direction(const std::array<float, 2>& uv) noexcept -> std::array<float, 3>;

/// @brief The interior texel (1 to @p interior) texel @p x, @p y of a probe's (interior + 2)² block stands for (itself inside; the
///        octahedral border's mirrored source on the border).
[[nodiscard]] auto probe_border_source(std::uint32_t x,
                                       std::uint32_t y,
                                       std::uint32_t interior) noexcept -> std::array<std::uint32_t, 2>;

/// @brief The direction of interior texel @p x, @p y (1 to @p interior) of a probe's block.
[[nodiscard]] auto probe_texel_direction(std::uint32_t x,
                                         std::uint32_t y,
                                         std::uint32_t interior) noexcept -> std::array<float, 3>;

/// @brief The first texel of probe @p probe's block in an atlas of blocks @p block texels wide.
[[nodiscard]] constexpr auto probe_block(std::uint32_t probe,
                                         std::uint32_t block) noexcept -> std::array<std::uint32_t, 2>
{
    return {(probe % RENDERER_PROBE_ATLAS_COLUMNS) * block, (probe / RENDERER_PROBE_ATLAS_COLUMNS) * block};
}

/// @brief The texels of an atlas of @p probes probes' blocks @p block texels wide: width, height.
[[nodiscard]] constexpr auto probe_atlas_extent(std::uint32_t probes,
                                                std::uint32_t block) noexcept -> std::array<std::uint32_t, 2>
{
    const std::uint32_t rows = std::max((probes + RENDERER_PROBE_ATLAS_COLUMNS - 1) / RENDERER_PROBE_ATLAS_COLUMNS, 1U);
    return {RENDERER_PROBE_ATLAS_COLUMNS * block, rows * block};
}

} // namespace gfx::renderer
