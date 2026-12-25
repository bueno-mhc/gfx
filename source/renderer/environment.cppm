/// @file environment.cppm
/// @brief The CPU reference of image-based lighting (render-design.md R6), operation by operation as the shaders do it, in
///        double precision: cube map directions and texel solid angles (Vulkan's face conventions), a cube read by hand (bilinear
///        within a face, clamped at its edges, linear between levels), the specular prefilter (GGX importance sampling of the
///        source's levels by each sample's solid angle, Křivánek and Colbert's filtered importance sampling), and the diffuse
///        irradiance as nine spherical-harmonic coefficients convolved with the cosine lobe (Ramamoorthi and Hanrahan).
export module gfx.renderer:environment;

import std;
import gfx.renderer.enums;
import :shading;

export namespace gfx::renderer::environment
{

/// @brief The unit direction through point (@p s, @p t) ∈ [0, 1]² of cube face @p face (+X, −X, +Y, −Y, +Z, −Z: Vulkan's).
[[nodiscard]] auto cube_direction(std::uint32_t face,
                                  double s,
                                  double t) noexcept -> shading::Double3;

/// @brief The face of @p direction (the largest component; ties to x, then y) and its coordinates (s, t) ∈ [0, 1]².
struct CubeCoordinates
{
    std::uint32_t face = 0;
    double s = 0.0;
    double t = 0.0;
};
[[nodiscard]] auto cube_coordinates(shading::Double3 direction) noexcept -> CubeCoordinates;

/// @brief The solid angle of texel (@p x, @p y) of a cube face of @p size texels across.
[[nodiscard]] auto texel_solid_angle(std::uint32_t x,
                                     std::uint32_t y,
                                     std::uint32_t size) noexcept -> double;

/// @brief A cube map's levels: level l is (size >> l)² texels × 6 faces, face-major then row-major, RGB.
struct Cube
{
    std::uint32_t size = 0;
    std::vector<std::vector<shading::Double3>> levels{};

    /// @brief Texel (@p x, @p y) of face @p face at level @p level.
    [[nodiscard]] auto texel(std::uint32_t level,
                             std::uint32_t face,
                             std::uint32_t x,
                             std::uint32_t y) const noexcept -> shading::Double3;

    /// @brief The cube toward @p direction at fractional level @p level: bilinear within the face (clamped at its edges), linear
    ///        between the two levels around it.
    [[nodiscard]] auto sample(shading::Double3 direction,
                              double level) const noexcept -> shading::Double3;
};

/// @brief Level @p level of the cube made from level @p level − 1 by averaging each 2 × 2 block.
[[nodiscard]] auto downsampled(const Cube& cube,
                               std::uint32_t level) -> std::vector<shading::Double3>;

/// @brief The prefiltered radiance toward @p direction for perceptual roughness @p roughness (n = v = r): RENDERER_PREFILTER_SAMPLES
///        GGX samples, each read at the source level matching its solid angle, weighted by n·l; roughness 0 (a mirror) reads the
///        source's level 0 as it is.
[[nodiscard]] auto prefiltered(const Cube& source,
                               shading::Double3 direction,
                               double roughness) noexcept -> shading::Double3;

/// @brief The perceptual roughness of specular level @p level (0 to RENDERER_SPECULAR_LEVELS − 1: level / (levels − 1)).
[[nodiscard]] constexpr auto
level_roughness(std::uint32_t level) noexcept -> double
{
    return static_cast<double>(level) / static_cast<double>(RENDERER_SPECULAR_LEVELS - 1);
}

/// @brief The nine real spherical harmonics at @p direction (order 0, 1, 2; Y00, Y1−1, Y10, Y11, Y2−2, Y2−1, Y20, Y21, Y22).
[[nodiscard]] auto harmonics(shading::Double3 direction) noexcept -> std::array<double, RENDERER_SH_COEFFICIENTS>;

/// @brief The irradiance coefficients of level @p level of @p cube: radiance projected on the harmonics (each texel weighted by its
///        solid angle) and convolved with the clamped cosine (π, 2π/3, π/4 per order).
[[nodiscard]] auto irradiance_coefficients(const Cube& cube,
                                           std::uint32_t level) -> std::array<shading::Double3, RENDERER_SH_COEFFICIENTS>;

/// @brief The irradiance @p coefficients give toward the normal @p normal.
[[nodiscard]] auto irradiance(const std::array<shading::Double3, RENDERER_SH_COEFFICIENTS>& coefficients,
                              shading::Double3 normal) noexcept -> shading::Double3;

} // namespace gfx::renderer::environment
