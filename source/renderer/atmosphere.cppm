/// @file atmosphere.cppm
/// @brief The sky (render-design.md A27): an atmosphere described physically (Rayleigh and Mie scattering, ozone absorption,
///        a ground albedo; Earth's by default), the sun's direction from a time of day, and the CPU reference of the passes that
///        render it — Hillaire's method ("A Scalable and Production Ready Sky and Atmosphere Rendering Technique", 2020) with
///        Bruneton's parameterization of the transmittance table: the transmittance table, the multiple-scattering table, the
///        sky-view table around a camera and the aerial perspective volume, each integrated as the shaders integrate it (the same
///        sample positions and steps, in double precision here). The tests compare the GPU's tables with these.
///
/// Distances are in kilometers and coefficients per kilometer (the scene's meters are converted where the renderer meets the
/// atmosphere); the planet's center lies below the scene's origin, its surface at y = 0.
export module gfx.renderer:atmosphere;

import std;
import gfx.renderer.enums;
import :shading;

export namespace gfx::renderer
{

/// @brief An atmosphere around a planet (Hillaire 2020's parameters; the defaults are Earth's). Coefficients per kilometer,
///        linear RGB.
struct AtmosphereDescription
{
    double bottom_radius = 6360.0;                                        ///< The planet's radius (km).
    double top_radius = 6460.0;                                           ///< Where the atmosphere ends (km).
    shading::Double3 rayleigh_scattering{.x = 5.802e-3, .y = 13.558e-3, .z = 33.1e-3}; ///< Rayleigh scattering at the ground (/km).
    double rayleigh_scale_height = 8.0;                                   ///< Rayleigh density falls by e every this many km.
    shading::Double3 mie_scattering{.x = 3.996e-3, .y = 3.996e-3, .z = 3.996e-3}; ///< Mie scattering at the ground (/km).
    shading::Double3 mie_absorption{.x = 0.444e-3, .y = 0.444e-3, .z = 0.444e-3}; ///< Mie absorption at the ground (/km).
    double mie_scale_height = 1.2;                                        ///< Mie density falls by e every this many km.
    double mie_anisotropy = 0.8;                                          ///< The Mie phase function's g (Cornette–Shanks).
    shading::Double3 ozone_absorption{.x = 0.650e-3, .y = 1.881e-3, .z = 0.085e-3}; ///< Ozone absorption at its densest (/km).
    double ozone_center = 25.0;                                           ///< Altitude of the ozone layer's peak (km).
    double ozone_half_width = 15.0;                                       ///< The layer's density falls linearly to 0 this far from it.
    shading::Double3 ground_albedo{.x = 0.4, .y = 0.4, .z = 0.4};          ///< The ground's diffuse albedo (multiple scattering, IBL).
    double multiple_scattering_factor = 1.0;                              ///< Scales the multiple-scattering term (1: physical).
};

/// @brief The sun's direction (toward it, unit; y up, x east, z south) at a time of day: the solar declination of @p day_of_year
///        (1 to 365, Spencer's series) and the hour angle of @p solar_hour (local solar time, 12 at noon) at @p latitude
///        (radians, positive north).
[[nodiscard]] auto sun_direction(double latitude,
                                 double day_of_year,
                                 double solar_hour) noexcept -> shading::Double3;

} // namespace gfx::renderer

export namespace gfx::renderer::atmosphere
{

/// @brief The medium at an altitude: scattering and extinction of each constituent.
struct Medium
{
    shading::Double3 rayleigh_scattering{};
    shading::Double3 mie_scattering{};
    shading::Double3 scattering{};  ///< Rayleigh + Mie.
    shading::Double3 extinction{};  ///< Rayleigh + Mie scattering and absorption + ozone absorption.
};

/// @brief The medium @p altitude km above the ground.
[[nodiscard]] auto medium_at(const AtmosphereDescription& atmosphere,
                             double altitude) noexcept -> Medium;

/// @brief The distance along a ray from radius @p radius at zenith cosine @p mu to the sphere of radius @p sphere (the far
///        intersection when the ray starts inside it, the near one from outside), or a negative value when it misses.
[[nodiscard]] auto distance_to_sphere(double radius,
                                      double mu,
                                      double sphere) noexcept -> double;

/// @brief Whether a ray from radius @p radius at zenith cosine @p mu meets the ground.
[[nodiscard]] auto meets_ground(const AtmosphereDescription& atmosphere,
                                double radius,
                                double mu) noexcept -> bool;

/// @brief The transmittance table's (radius, zenith cosine) at the unit coordinates (x for mu, y for radius) of its entries
///        (Bruneton: the entry i of n at i / (n − 1)).
[[nodiscard]] auto transmittance_parameters(const AtmosphereDescription& atmosphere,
                                            double x,
                                            double y) noexcept -> std::pair<double, double>;

/// @brief The unit coordinates of (@p radius, @p mu) in the transmittance table (the inverse of transmittance_parameters()).
[[nodiscard]] auto transmittance_coordinates(const AtmosphereDescription& atmosphere,
                                             double radius,
                                             double mu) noexcept -> std::pair<double, double>;

/// @brief The transmittance from radius @p radius along zenith cosine @p mu to the top of the atmosphere (the ground ignored),
///        RENDERER_TRANSMITTANCE_STEPS midpoint steps.
[[nodiscard]] auto integrate_transmittance(const AtmosphereDescription& atmosphere,
                                           double radius,
                                           double mu) noexcept -> shading::Double3;

/// @brief A table of RGB values, row-major (width × height).
struct Table
{
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<shading::Double3> values{};

    /// @brief The value at unit coordinates (@p x, @p y) where the entry i of n lies at i / (n − 1), bilinear between entries.
    [[nodiscard]] auto lookup(double x,
                              double y) const noexcept -> shading::Double3;
};

/// @brief The transmittance table (RENDERER_TRANSMITTANCE_WIDTH × RENDERER_TRANSMITTANCE_HEIGHT).
[[nodiscard]] auto transmittance_table(const AtmosphereDescription& atmosphere) -> Table;

/// @brief The transmittance from radius @p radius along @p mu to the top, looked up in @p table.
[[nodiscard]] auto transmittance(const AtmosphereDescription& atmosphere,
                                 const Table& table,
                                 double radius,
                                 double mu) noexcept -> shading::Double3;

/// @brief Hillaire's multiple-scattering transfer Ψ at radius @p radius for a sun at zenith cosine @p sun_mu: second-order light
///        from RENDERER_MULTIPLE_SCATTERING_DIRECTIONS directions (an isotropic phase, the ground lit by the sun) divided by
///        1 − the transfer of every further order.
[[nodiscard]] auto multiple_scattering(const AtmosphereDescription& atmosphere,
                                       const Table& transmittance_table,
                                       double radius,
                                       double sun_mu) noexcept -> shading::Double3;

/// @brief The multiple-scattering table (RENDERER_MULTIPLE_SCATTERING_SIZE²: x = sun zenith cosine from −1 to 1, y = altitude
///        from the ground to the top).
[[nodiscard]] auto multiple_scattering_table(const AtmosphereDescription& atmosphere,
                                             const Table& transmittance_table) -> Table;

/// @brief Ψ looked up in @p table at radius @p radius for a sun at zenith cosine @p sun_mu.
[[nodiscard]] auto multiple_scattering_lookup(const AtmosphereDescription& atmosphere,
                                              const Table& table,
                                              double radius,
                                              double sun_mu) noexcept -> shading::Double3;

/// @brief The Rayleigh phase function at the scattering angle's cosine @p cosine.
[[nodiscard]] auto rayleigh_phase(double cosine) noexcept -> double;

/// @brief The Cornette–Shanks phase function of anisotropy @p g at @p cosine.
[[nodiscard]] auto mie_phase(double g,
                             double cosine) noexcept -> double;

/// @brief Scattering along a ray, advanced segment by segment (scattered_light() is one segment from the camera; an aerial
///        perspective column one segment per slice).
struct ScatteringMarch
{
    shading::Double3 light{};                                    ///< Light gathered so far (per unit of sun illuminance).
    shading::Double3 throughput{.x = 1.0, .y = 1.0, .z = 1.0};   ///< Transmittance from the camera so far.
};

/// @brief Advances @p march along the ray from @p position (km from the planet's center) along @p direction (unit) over
///        [@p start, @p end] km clipped to where the ray leaves the air (the top or the ground), in @p steps midpoint steps, for a
///        sun of illuminance 1 along @p sun.
void advance_scattering(const AtmosphereDescription& atmosphere,
                        const Table& transmittance_table,
                        const Table& multiple_scattering_table,
                        shading::Double3 position,
                        shading::Double3 direction,
                        shading::Double3 sun,
                        double start,
                        double end,
                        std::uint32_t steps,
                        ScatteringMarch& march) noexcept;

/// @brief Light scattered toward a camera at @p position (km from the planet's center) looking along @p direction (unit) by the
///        air up to @p maximum_distance km (or the top or the ground), for a sun of illuminance 1 along @p sun (unit, toward the
///        sun), in @p steps steps; the transmittance along the way in @p path_transmittance.
[[nodiscard]] auto scattered_light(const AtmosphereDescription& atmosphere,
                                   const Table& transmittance_table,
                                   const Table& multiple_scattering_table,
                                   shading::Double3 position,
                                   shading::Double3 direction,
                                   shading::Double3 sun,
                                   double maximum_distance,
                                   std::uint32_t steps,
                                   shading::Double3* path_transmittance = nullptr) noexcept -> shading::Double3;

/// @brief The sky-view table's (view zenith angle, azimuth from the sun) at its unit coordinates for a camera at radius
///        @p radius: Hillaire's, rows denser near the horizon, azimuth squared from 0 (toward the sun) to π.
[[nodiscard]] auto sky_view_parameters(const AtmosphereDescription& atmosphere,
                                       double radius,
                                       double x,
                                       double y) noexcept -> std::pair<double, double>;

/// @brief The unit coordinates of a view (zenith angle, azimuth from the sun) in the sky-view table (the inverse).
[[nodiscard]] auto sky_view_coordinates(const AtmosphereDescription& atmosphere,
                                        double radius,
                                        double zenith,
                                        double azimuth) noexcept -> std::pair<double, double>;

/// @brief The sky-view table (RENDERER_SKY_VIEW_WIDTH × RENDERER_SKY_VIEW_HEIGHT) of a camera at radius @p radius under a sun at
///        zenith cosine @p sun_mu: what environment_radiance() sees (the air's light and, below the horizon, the lit ground), per
///        unit of sun illuminance.
[[nodiscard]] auto sky_view_table(const AtmosphereDescription& atmosphere,
                                  const Table& transmittance_table,
                                  const Table& multiple_scattering_table,
                                  double radius,
                                  double sun_mu) -> Table;

/// @brief The view depth (km) where aerial perspective slice @p slice (fractional: 0.5 is the first slice's center) lies:
///        quadratic, RENDERER_AERIAL_PERSPECTIVE_DEPTH km at the last slice's far edge.
[[nodiscard]] auto aerial_perspective_depth(double slice) noexcept -> double;

/// @brief The environment's radiance toward @p direction (unit) seen from @p position (km from the planet's center), per unit
///        of sun illuminance toward @p sun: the air's light (RENDERER_SKY_VIEW_STEPS steps) and, where the ray meets the ground,
///        the ground lit by the sun (diffuse, the ground albedo) dimmed by the air between.
[[nodiscard]] auto environment_radiance(const AtmosphereDescription& atmosphere,
                                        const Table& transmittance_table,
                                        const Table& multiple_scattering_table,
                                        shading::Double3 position,
                                        shading::Double3 direction,
                                        shading::Double3 sun) noexcept -> shading::Double3;

/// @brief An entry of the aerial perspective volume: the air's light between the camera and the entry's depth (per unit of sun
///        illuminance) and the mean of the three channels' transmittance there.
struct AerialPerspective
{
    shading::Double3 light{};
    double transmittance = 1.0;
};

/// @brief The aerial perspective column along the ray from @p position (km from the planet's center) along @p direction (unit),
///        whose cosine with the view's forward axis is @p forward_cosine: the ray marched once, entry k after the segment from view
///        depth aerial_perspective_depth(k) to aerial_perspective_depth(k + 1) in RENDERER_AERIAL_PERSPECTIVE_SEGMENT_STEPS steps.
[[nodiscard]] auto aerial_perspective_column(const AtmosphereDescription& atmosphere,
                                             const Table& transmittance_table,
                                             const Table& multiple_scattering_table,
                                             shading::Double3 position,
                                             shading::Double3 direction,
                                             shading::Double3 sun,
                                             double forward_cosine) noexcept
    -> std::array<AerialPerspective, RENDERER_AERIAL_PERSPECTIVE_SLICES>;

} // namespace gfx::renderer::atmosphere
