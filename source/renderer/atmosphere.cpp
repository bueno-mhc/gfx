/// @file atmosphere.cpp
/// @brief The CPU reference of the sky's tables (gfx.renderer:atmosphere), step for step as the shaders compute them.
module gfx.renderer;

import std;
import gfx.renderer.enums;

namespace gfx::renderer
{

namespace
{

using shading::Double3;

[[nodiscard]] constexpr auto
add(Double3 a,
    Double3 b) noexcept -> Double3
{
    return {.x = a.x + b.x, .y = a.y + b.y, .z = a.z + b.z};
}

[[nodiscard]] constexpr auto
scale(Double3 a,
      double factor) noexcept -> Double3
{
    return {.x = a.x * factor, .y = a.y * factor, .z = a.z * factor};
}

[[nodiscard]] constexpr auto
multiply(Double3 a,
         Double3 b) noexcept -> Double3
{
    return {.x = a.x * b.x, .y = a.y * b.y, .z = a.z * b.z};
}

[[nodiscard]] inline auto
exponential(Double3 a) noexcept -> Double3
{
    return {.x = std::exp(a.x), .y = std::exp(a.y), .z = std::exp(a.z)};
}

[[nodiscard]] inline auto
length(Double3 a) noexcept -> double
{
    return std::sqrt(shading::dot(a, a));
}

/// The light a segment of air adds, integrated analytically over the segment (Hillaire): (S − S·Tₛ) / σₜ per channel.
[[nodiscard]] inline auto
segment_integral(Double3 source,
                 Double3 extinction,
                 Double3 segment_transmittance) noexcept -> Double3
{
    return {.x = (source.x - source.x * segment_transmittance.x) / extinction.x,
            .y = (source.y - source.y * segment_transmittance.y) / extinction.y,
            .z = (source.z - source.z * segment_transmittance.z) / extinction.z};
}

} // namespace

auto
sun_direction(double latitude,
              double day_of_year,
              double solar_hour) noexcept -> shading::Double3
{
    // Spencer's (1971) series for the solar declination; the hour angle turns 15° an hour from local solar noon.
    const double year_angle = 2.0 * shading::PI * (day_of_year - 1.0) / 365.0;
    const double declination = 0.006918 - 0.399912 * std::cos(year_angle) + 0.070257 * std::sin(year_angle) - 0.006758 * std::cos(2.0 * year_angle) +
                               0.000907 * std::sin(2.0 * year_angle) - 0.002697 * std::cos(3.0 * year_angle) + 0.00148 * std::sin(3.0 * year_angle);
    const double hour_angle = (solar_hour - 12.0) * shading::PI / 12.0;
    const double up = std::sin(latitude) * std::sin(declination) + std::cos(latitude) * std::cos(declination) * std::cos(hour_angle);
    const double east = -std::cos(declination) * std::sin(hour_angle);
    const double north = std::cos(latitude) * std::sin(declination) - std::sin(latitude) * std::cos(declination) * std::cos(hour_angle);
    return shading::normalized({.x = east, .y = up, .z = -north});
}

} // namespace gfx::renderer

namespace gfx::renderer::atmosphere
{

auto
medium_at(const AtmosphereDescription& atmosphere,
          double altitude) noexcept -> Medium
{
    const double rayleigh = std::exp(-std::max(altitude, 0.0) / atmosphere.rayleigh_scale_height);
    const double mie = std::exp(-std::max(altitude, 0.0) / atmosphere.mie_scale_height);
    const double ozone = std::max(0.0, 1.0 - std::abs(altitude - atmosphere.ozone_center) / atmosphere.ozone_half_width);
    Medium medium{};
    medium.rayleigh_scattering = scale(atmosphere.rayleigh_scattering, rayleigh);
    medium.mie_scattering = scale(atmosphere.mie_scattering, mie);
    medium.scattering = add(medium.rayleigh_scattering, medium.mie_scattering);
    medium.extinction = add(add(medium.scattering, scale(atmosphere.mie_absorption, mie)), scale(atmosphere.ozone_absorption, ozone));
    return medium;
}

auto
distance_to_sphere(double radius,
                   double mu,
                   double sphere) noexcept -> double
{
    const double discriminant = radius * radius * (mu * mu - 1.0) + sphere * sphere;
    if (discriminant < 0.0)
    {
        return -1.0;
    }
    const double root = std::sqrt(discriminant);
    if (radius <= sphere)
    {
        return -radius * mu + root;
    }
    const double nearest_hit = -radius * mu - root;
    return nearest_hit >= 0.0 ? nearest_hit : -1.0;
}

auto
meets_ground(const AtmosphereDescription& atmosphere,
             double radius,
             double mu) noexcept -> bool
{
    return mu < 0.0 && radius * radius * (mu * mu - 1.0) + atmosphere.bottom_radius * atmosphere.bottom_radius >= 0.0;
}

auto
transmittance_parameters(const AtmosphereDescription& atmosphere,
                         double x,
                         double y) noexcept -> std::pair<double, double>
{
    // Bruneton (2017): y the distance to the horizon over its largest value, x the distance to the top between its bounds.
    const double horizon = std::sqrt(atmosphere.top_radius * atmosphere.top_radius - atmosphere.bottom_radius * atmosphere.bottom_radius);
    const double rho = horizon * y;
    const double radius = std::sqrt(rho * rho + atmosphere.bottom_radius * atmosphere.bottom_radius);
    const double nearest = atmosphere.top_radius - radius;
    const double farthest = rho + horizon;
    const double distance = nearest + x * (farthest - nearest);
    const double mu = distance == 0.0 ? 1.0 : (horizon * horizon - rho * rho - distance * distance) / (2.0 * radius * distance);
    return {radius, std::clamp(mu, -1.0, 1.0)};
}

auto
transmittance_coordinates(const AtmosphereDescription& atmosphere,
                          double radius,
                          double mu) noexcept -> std::pair<double, double>
{
    const double horizon = std::sqrt(atmosphere.top_radius * atmosphere.top_radius - atmosphere.bottom_radius * atmosphere.bottom_radius);
    const double rho = std::sqrt(std::max(radius * radius - atmosphere.bottom_radius * atmosphere.bottom_radius, 0.0));
    const double discriminant = radius * radius * (mu * mu - 1.0) + atmosphere.top_radius * atmosphere.top_radius;
    const double distance = std::max(-radius * mu + std::sqrt(std::max(discriminant, 0.0)), 0.0);
    const double nearest = atmosphere.top_radius - radius;
    const double farthest = rho + horizon;
    const double x = farthest > nearest ? (distance - nearest) / (farthest - nearest) : 0.0;
    return {std::clamp(x, 0.0, 1.0), std::clamp(rho / horizon, 0.0, 1.0)};
}

auto
integrate_transmittance(const AtmosphereDescription& atmosphere,
                        double radius,
                        double mu) noexcept -> shading::Double3
{
    const double total = std::max(distance_to_sphere(radius, mu, atmosphere.top_radius), 0.0);
    const double step = total / static_cast<double>(RENDERER_TRANSMITTANCE_STEPS);
    Double3 depth{};
    for (std::uint32_t index = 0; index < RENDERER_TRANSMITTANCE_STEPS; ++index)
    {
        const double distance = (static_cast<double>(index) + 0.5) * step;
        const double at = std::sqrt(radius * radius + distance * distance + 2.0 * radius * mu * distance);
        depth = add(depth, scale(medium_at(atmosphere, at - atmosphere.bottom_radius).extinction, step));
    }
    return exponential(scale(depth, -1.0));
}

auto
Table::lookup(double x,
              double y) const noexcept -> shading::Double3
{
    const auto axis = [](double unit, std::uint32_t count) -> std::pair<std::uint32_t, double>
    {
        const double position = std::clamp(unit, 0.0, 1.0) * static_cast<double>(count - 1);
        const auto first = std::min(static_cast<std::uint32_t>(position), count - 2);
        return {first, position - static_cast<double>(first)};
    };
    const auto [column, across] = axis(x, width);
    const auto [row, down] = axis(y, height);
    const auto at = [this](std::uint32_t c, std::uint32_t r) { return values[static_cast<std::size_t>(r) * width + c]; };
    const Double3 top = add(scale(at(column, row), 1.0 - across), scale(at(column + 1, row), across));
    const Double3 bottom = add(scale(at(column, row + 1), 1.0 - across), scale(at(column + 1, row + 1), across));
    return add(scale(top, 1.0 - down), scale(bottom, down));
}

auto
transmittance_table(const AtmosphereDescription& atmosphere) -> Table
{
    Table table{.width = RENDERER_TRANSMITTANCE_WIDTH, .height = RENDERER_TRANSMITTANCE_HEIGHT};
    table.values.resize(static_cast<std::size_t>(table.width) * table.height);
    for (std::uint32_t row = 0; row < table.height; ++row)
    {
        for (std::uint32_t column = 0; column < table.width; ++column)
        {
            const auto [radius, mu] = transmittance_parameters(atmosphere, static_cast<double>(column) / static_cast<double>(table.width - 1),
                                                               static_cast<double>(row) / static_cast<double>(table.height - 1));
            table.values[static_cast<std::size_t>(row) * table.width + column] = integrate_transmittance(atmosphere, radius, mu);
        }
    }
    return table;
}

auto
transmittance(const AtmosphereDescription& atmosphere,
              const Table& table,
              double radius,
              double mu) noexcept -> shading::Double3
{
    const auto [x, y] = transmittance_coordinates(atmosphere, radius, mu);
    return table.lookup(x, y);
}

auto
multiple_scattering(const AtmosphereDescription& atmosphere,
                    const Table& transmittance_table,
                    double radius,
                    double sun_mu) noexcept -> shading::Double3
{
    const Double3 position{.y = radius};
    const Double3 sun{.x = std::sqrt(std::max(1.0 - sun_mu * sun_mu, 0.0)), .y = sun_mu};
    constexpr std::uint32_t side = RENDERER_MULTIPLE_SCATTERING_DIRECTION_SIDE;
    Double3 second_order{};
    Double3 transfer{};
    for (std::uint32_t index = 0; index < RENDERER_MULTIPLE_SCATTERING_DIRECTIONS; ++index)
    {
        // Directions spread evenly over the sphere: θ around the up axis, φ from it with cos φ uniform.
        const double theta = 2.0 * shading::PI * (static_cast<double>(index % side) + 0.5) / static_cast<double>(side);
        const double cos_phi = 1.0 - 2.0 * (static_cast<double>(index / side) + 0.5) / static_cast<double>(side);
        const double sin_phi = std::sqrt(std::max(1.0 - cos_phi * cos_phi, 0.0));
        const Double3 direction{.x = std::cos(theta) * sin_phi, .y = cos_phi, .z = std::sin(theta) * sin_phi};
        const double mu = direction.y;
        const bool ground = meets_ground(atmosphere, radius, mu);
        const double total = std::max(distance_to_sphere(radius, mu, ground ? atmosphere.bottom_radius : atmosphere.top_radius), 0.0);
        const double step = total / static_cast<double>(RENDERER_MULTIPLE_SCATTERING_STEPS);
        Double3 throughput{.x = 1.0, .y = 1.0, .z = 1.0};
        Double3 light{};
        Double3 scattered{};
        for (std::uint32_t sample = 0; sample < RENDERER_MULTIPLE_SCATTERING_STEPS; ++sample)
        {
            const double distance = (static_cast<double>(sample) + 0.5) * step;
            const Double3 point = add(position, scale(direction, distance));
            const double at = length(point);
            const Medium medium = medium_at(atmosphere, at - atmosphere.bottom_radius);
            const double point_sun_mu = shading::dot(point, sun) / at;
            const double lit = meets_ground(atmosphere, at, point_sun_mu) ? 0.0 : 1.0;
            const Double3 sunlight = scale(atmosphere::transmittance(atmosphere, transmittance_table, at, point_sun_mu), lit / (4.0 * shading::PI));
            const Double3 source = multiply(sunlight, medium.scattering);
            const Double3 segment = exponential(scale(medium.extinction, -step));
            light = add(light, multiply(throughput, segment_integral(source, medium.extinction, segment)));
            scattered = add(scattered, multiply(throughput, segment_integral(medium.scattering, medium.extinction, segment)));
            throughput = multiply(throughput, segment);
        }
        if (ground)
        {
            // The ground where the ray ends, lit by the sun through the air, reflecting diffusely.
            const Double3 point = add(position, scale(direction, total));
            const double ground_sun_mu = shading::dot(point, sun) / length(point);
            const Double3 sunlight = atmosphere::transmittance(atmosphere, transmittance_table, atmosphere.bottom_radius, ground_sun_mu);
            light = add(light, scale(multiply(multiply(throughput, sunlight), atmosphere.ground_albedo), std::max(ground_sun_mu, 0.0) / shading::PI));
        }
        second_order = add(second_order, light);
        transfer = add(transfer, scattered);
    }
    const double count = static_cast<double>(RENDERER_MULTIPLE_SCATTERING_DIRECTIONS);
    second_order = scale(second_order, 1.0 / count);
    transfer = scale(transfer, 1.0 / count);
    return {.x = second_order.x / (1.0 - transfer.x), .y = second_order.y / (1.0 - transfer.y), .z = second_order.z / (1.0 - transfer.z)};
}

namespace
{

/// The radius of the multiple-scattering table's row at unit coordinate @p y (just above the ground at 0).
[[nodiscard]] auto
multiple_scattering_radius(const AtmosphereDescription& atmosphere,
                           double y) noexcept -> double
{
    const double offset = RENDERER_PLANET_RADIUS_OFFSET;
    return atmosphere.bottom_radius + offset + y * (atmosphere.top_radius - atmosphere.bottom_radius - offset);
}

} // namespace

auto
multiple_scattering_table(const AtmosphereDescription& atmosphere,
                          const Table& transmittance_table) -> Table
{
    Table table{.width = RENDERER_MULTIPLE_SCATTERING_SIZE, .height = RENDERER_MULTIPLE_SCATTERING_SIZE};
    table.values.resize(static_cast<std::size_t>(table.width) * table.height);
    for (std::uint32_t row = 0; row < table.height; ++row)
    {
        for (std::uint32_t column = 0; column < table.width; ++column)
        {
            const double sun_mu = 2.0 * static_cast<double>(column) / static_cast<double>(table.width - 1) - 1.0;
            const double radius = multiple_scattering_radius(atmosphere, static_cast<double>(row) / static_cast<double>(table.height - 1));
            table.values[static_cast<std::size_t>(row) * table.width + column] = multiple_scattering(atmosphere, transmittance_table, radius, sun_mu);
        }
    }
    return table;
}

auto
multiple_scattering_lookup(const AtmosphereDescription& atmosphere,
                           const Table& table,
                           double radius,
                           double sun_mu) noexcept -> shading::Double3
{
    const double offset = RENDERER_PLANET_RADIUS_OFFSET;
    const double y = (radius - atmosphere.bottom_radius - offset) / (atmosphere.top_radius - atmosphere.bottom_radius - offset);
    return table.lookup(0.5 * (sun_mu + 1.0), y);
}

auto
rayleigh_phase(double cosine) noexcept -> double
{
    return 3.0 / (16.0 * shading::PI) * (1.0 + cosine * cosine);
}

auto
mie_phase(double g,
          double cosine) noexcept -> double
{
    const double factor = 3.0 / (8.0 * shading::PI) * (1.0 - g * g) / (2.0 + g * g);
    const double denominator = 1.0 + g * g - 2.0 * g * cosine;
    return factor * (1.0 + cosine * cosine) / (denominator * std::sqrt(denominator));
}

void
advance_scattering(const AtmosphereDescription& atmosphere,
                   const Table& transmittance_table,
                   const Table& multiple_scattering_table,
                   shading::Double3 position,
                   shading::Double3 direction,
                   shading::Double3 sun,
                   double start,
                   double end,
                   std::uint32_t steps,
                   ScatteringMarch& march) noexcept
{
    const double radius = length(position);
    const double mu = shading::dot(position, direction) / radius;
    const bool ground = meets_ground(atmosphere, radius, mu);
    const double boundary = std::max(distance_to_sphere(radius, mu, ground ? atmosphere.bottom_radius : atmosphere.top_radius), 0.0);
    const double first = std::min(start, boundary);
    const double step = (std::min(end, boundary) - first) / static_cast<double>(steps);
    const double cosine = shading::dot(direction, sun);
    const double rayleigh = rayleigh_phase(cosine);
    const double mie = mie_phase(atmosphere.mie_anisotropy, cosine);
    Double3 throughput = march.throughput;
    Double3 light = march.light;
    for (std::uint32_t sample = 0; sample < steps; ++sample)
    {
        const double distance = first + (static_cast<double>(sample) + 0.5) * step;
        const Double3 point = add(position, scale(direction, distance));
        const double at = length(point);
        const Medium medium = medium_at(atmosphere, at - atmosphere.bottom_radius);
        const double point_sun_mu = shading::dot(point, sun) / at;
        const double lit = meets_ground(atmosphere, at, point_sun_mu) ? 0.0 : 1.0;
        const Double3 sunlight = scale(atmosphere::transmittance(atmosphere, transmittance_table, at, point_sun_mu), lit);
        const Double3 single = multiply(sunlight, add(scale(medium.rayleigh_scattering, rayleigh), scale(medium.mie_scattering, mie)));
        const Double3 multiple = scale(multiply(multiple_scattering_lookup(atmosphere, multiple_scattering_table, at, point_sun_mu), medium.scattering),
                                       atmosphere.multiple_scattering_factor);
        const Double3 segment = exponential(scale(medium.extinction, -step));
        light = add(light, multiply(throughput, segment_integral(add(single, multiple), medium.extinction, segment)));
        throughput = multiply(throughput, segment);
    }
    march = {.light = light, .throughput = throughput};
}

auto
scattered_light(const AtmosphereDescription& atmosphere,
                const Table& transmittance_table,
                const Table& multiple_scattering_table,
                shading::Double3 position,
                shading::Double3 direction,
                shading::Double3 sun,
                double maximum_distance,
                std::uint32_t steps,
                shading::Double3* path_transmittance) noexcept -> shading::Double3
{
    ScatteringMarch march{};
    advance_scattering(atmosphere, transmittance_table, multiple_scattering_table, position, direction, sun, 0.0, maximum_distance, steps, march);
    if (path_transmittance != nullptr)
    {
        *path_transmittance = march.throughput;
    }
    return march.light;
}

auto
sky_view_parameters(const AtmosphereDescription& atmosphere,
                    double radius,
                    double x,
                    double y) noexcept -> std::pair<double, double>
{
    const double horizon = std::sqrt(std::max(radius * radius - atmosphere.bottom_radius * atmosphere.bottom_radius, 0.0));
    const double beta = std::acos(std::clamp(horizon / radius, -1.0, 1.0));
    const double zenith_horizon = shading::PI - beta;
    double zenith = 0.0;
    if (y < 0.5)
    {
        double coordinate = 1.0 - 2.0 * y;
        coordinate = 1.0 - coordinate * coordinate;
        zenith = zenith_horizon * coordinate;
    }
    else
    {
        double coordinate = 2.0 * y - 1.0;
        coordinate *= coordinate;
        zenith = zenith_horizon + beta * coordinate;
    }
    return {zenith, x * x * shading::PI};
}

auto
sky_view_coordinates(const AtmosphereDescription& atmosphere,
                     double radius,
                     double zenith,
                     double azimuth) noexcept -> std::pair<double, double>
{
    const double horizon = std::sqrt(std::max(radius * radius - atmosphere.bottom_radius * atmosphere.bottom_radius, 0.0));
    const double beta = std::acos(std::clamp(horizon / radius, -1.0, 1.0));
    const double zenith_horizon = shading::PI - beta;
    double y = 0.0;
    if (zenith < zenith_horizon)
    {
        const double coordinate = std::sqrt(std::max(1.0 - zenith / zenith_horizon, 0.0));
        y = 0.5 * (1.0 - coordinate);
    }
    else
    {
        const double coordinate = std::sqrt(std::max((zenith - zenith_horizon) / beta, 0.0));
        y = 0.5 + 0.5 * coordinate;
    }
    return {std::sqrt(std::clamp(azimuth / shading::PI, 0.0, 1.0)), std::clamp(y, 0.0, 1.0)};
}

auto
sky_view_table(const AtmosphereDescription& atmosphere,
               const Table& transmittance_table,
               const Table& multiple_scattering_table,
               double radius,
               double sun_mu) -> Table
{
    Table table{.width = RENDERER_SKY_VIEW_WIDTH, .height = RENDERER_SKY_VIEW_HEIGHT};
    table.values.resize(static_cast<std::size_t>(table.width) * table.height);
    const Double3 sun{.x = std::sqrt(std::max(1.0 - sun_mu * sun_mu, 0.0)), .y = sun_mu};
    for (std::uint32_t row = 0; row < table.height; ++row)
    {
        for (std::uint32_t column = 0; column < table.width; ++column)
        {
            const auto [zenith, azimuth] = sky_view_parameters(atmosphere, radius, static_cast<double>(column) / static_cast<double>(table.width - 1),
                                                               static_cast<double>(row) / static_cast<double>(table.height - 1));
            const Double3 direction{.x = std::sin(zenith) * std::cos(azimuth), .y = std::cos(zenith), .z = std::sin(zenith) * std::sin(azimuth)};
            table.values[static_cast<std::size_t>(row) * table.width + column] =
                environment_radiance(atmosphere, transmittance_table, multiple_scattering_table, Double3{.y = radius}, direction, sun);
        }
    }
    return table;
}

auto
aerial_perspective_depth(double slice) noexcept -> double
{
    const double unit = slice / static_cast<double>(RENDERER_AERIAL_PERSPECTIVE_SLICES);
    return unit * unit * RENDERER_AERIAL_PERSPECTIVE_DEPTH;
}

auto
environment_radiance(const AtmosphereDescription& atmosphere,
                     const Table& transmittance_table,
                     const Table& multiple_scattering_table,
                     shading::Double3 position,
                     shading::Double3 direction,
                     shading::Double3 sun) noexcept -> shading::Double3
{
    Double3 path{};
    Double3 light = scattered_light(atmosphere, transmittance_table, multiple_scattering_table, position, direction, sun,
                                    std::numeric_limits<double>::max(), RENDERER_SKY_VIEW_STEPS, &path);
    const double radius = length(position);
    const double mu = shading::dot(position, direction) / radius;
    if (meets_ground(atmosphere, radius, mu))
    {
        // The ground where the ray meets it, lit by the sun through the air above it (Lambert, the ground's albedo).
        const Double3 point = add(position, scale(direction, std::max(distance_to_sphere(radius, mu, atmosphere.bottom_radius), 0.0)));
        const double ground_sun_mu = shading::dot(point, sun) / length(point);
        const Double3 sunlight = atmosphere::transmittance(atmosphere, transmittance_table, atmosphere.bottom_radius, ground_sun_mu);
        light = add(light, scale(multiply(multiply(path, sunlight), atmosphere.ground_albedo), std::max(ground_sun_mu, 0.0) / std::numbers::pi));
    }
    return light;
}

auto
aerial_perspective_column(const AtmosphereDescription& atmosphere,
                          const Table& transmittance_table,
                          const Table& multiple_scattering_table,
                          shading::Double3 position,
                          shading::Double3 direction,
                          shading::Double3 sun,
                          double forward_cosine) noexcept -> std::array<AerialPerspective, RENDERER_AERIAL_PERSPECTIVE_SLICES>
{
    const double stretch = 1.0 / std::max(forward_cosine, 1e-4);
    std::array<AerialPerspective, RENDERER_AERIAL_PERSPECTIVE_SLICES> column{};
    ScatteringMarch march{};
    double start = 0.0;
    for (std::uint32_t entry = 0; entry < RENDERER_AERIAL_PERSPECTIVE_SLICES; ++entry)
    {
        const double end = aerial_perspective_depth(static_cast<double>(entry) + 1.0) * stretch;
        advance_scattering(atmosphere, transmittance_table, multiple_scattering_table, position, direction, sun, start, end,
                           RENDERER_AERIAL_PERSPECTIVE_SEGMENT_STEPS, march);
        column[entry] = {.light = march.light, .transmittance = (march.throughput.x + march.throughput.y + march.throughput.z) / 3.0};
        start = end;
    }
    return column;
}

} // namespace gfx::renderer::atmosphere
