// The sky's CPU references (gfx.renderer:atmosphere, gfx.renderer:environment) against closed forms: the sun's position, the
// transmittance of a vertical column, the tables' parameterizations, cube maps' directions and solid angles, the prefilter of
// uniform and smooth environments, the irradiance's spherical harmonics; and the scene's sky and reflection probe API.
#include <gtest/gtest.h>

import std;
import gfx;
import gfx.core.math;
import gfx.renderer;

namespace
{

using namespace gfx;
using namespace gfx::renderer;
namespace shading = gfx::renderer::shading;
using shading::Double3;

constexpr double PI = 3.14159265358979323846;

auto
degrees(double value) -> double
{
    return value * PI / 180.0;
}

TEST(SkyTest, TheSunRisesInTheEastAndCulminatesOverTheEquatorAtTheEquinox)
{
    // Spencer's declination is about 0 on the 80th day (the March equinox, within a fraction of a degree).
    constexpr double EQUINOX = 80.0;
    const Double3 noon = sun_direction(0.0, EQUINOX, 12.0);
    EXPECT_GT(noon.y, std::cos(degrees(1.0)));
    const Double3 sunrise = sun_direction(0.0, EQUINOX, 6.0);
    EXPECT_NEAR(sunrise.y, 0.0, 0.02);
    EXPECT_GT(sunrise.x, 0.99); // east
    const Double3 sunset = sun_direction(0.0, EQUINOX, 18.0);
    EXPECT_LT(sunset.x, -0.99); // west

    // At 45° north the noon sun stands 45° high, in the south (+z).
    const Double3 north = sun_direction(degrees(45.0), EQUINOX, 12.0);
    EXPECT_NEAR(std::asin(north.y), degrees(45.0), degrees(1.0));
    EXPECT_GT(north.z, 0.6);
    EXPECT_NEAR(north.x, 0.0, 1e-9);

    // At the June solstice the noon sun stands over the Tropic of Cancer.
    const Double3 solstice = sun_direction(degrees(23.44), 172.0, 12.0);
    EXPECT_GT(solstice.y, std::cos(degrees(0.5)));
    for (const Double3 direction : {noon, sunrise, north, solstice})
    {
        EXPECT_NEAR(shading::dot(direction, direction), 1.0, 1e-12);
    }
}

TEST(SkyTest, AVerticalColumnTransmitsWhatItsOpticalDepthSays)
{
    // Straight up from the ground: Rayleigh and Mie densities fall exponentially, ozone is a tent of area half width × peak.
    const AtmosphereDescription earth{};
    const double height = earth.top_radius - earth.bottom_radius;
    const auto column = [&](double scale_height) { return scale_height * (1.0 - std::exp(-height / scale_height)); };
    const auto expected = [&](double rayleigh, double mie_extinction, double ozone)
    { return std::exp(-(rayleigh * column(earth.rayleigh_scale_height) + mie_extinction * column(earth.mie_scale_height) + ozone * earth.ozone_half_width)); };
    const Double3 transmittance = atmosphere::integrate_transmittance(earth, earth.bottom_radius, 1.0);
    // The midpoint rule over RENDERER_TRANSMITTANCE_STEPS steps of 2.5 km: the optical depth within 0.002 (red, green) and 0.004
    // (blue) — the Mie layer, 1.2 km thick, is what the steps resolve least (about 8.5e-4 of depth).
    EXPECT_NEAR(std::log(transmittance.x), std::log(expected(earth.rayleigh_scattering.x, earth.mie_scattering.x + earth.mie_absorption.x, earth.ozone_absorption.x)), 0.002);
    EXPECT_NEAR(std::log(transmittance.y), std::log(expected(earth.rayleigh_scattering.y, earth.mie_scattering.y + earth.mie_absorption.y, earth.ozone_absorption.y)), 0.002);
    EXPECT_NEAR(std::log(transmittance.z), std::log(expected(earth.rayleigh_scattering.z, earth.mie_scattering.z + earth.mie_absorption.z, earth.ozone_absorption.z)), 0.004);
    // Blue is scattered most: the zenith's sunlight is yellowish; at the horizon far less light comes through.
    EXPECT_GT(transmittance.x, transmittance.z);
    const Double3 horizon = atmosphere::integrate_transmittance(earth, earth.bottom_radius, 0.0);
    EXPECT_LT(horizon.x, 0.5 * transmittance.x);
    // At the top of the atmosphere looking up: nothing in the way.
    const Double3 top = atmosphere::integrate_transmittance(earth, earth.top_radius, 1.0);
    EXPECT_DOUBLE_EQ(top.x, 1.0);
}

TEST(SkyTest, TheTablesParameterizationsRoundTrip)
{
    const AtmosphereDescription earth{};
    for (double x = 0.0; x <= 1.0; x += 0.125)
    {
        for (double y = 0.0; y <= 1.0; y += 0.125)
        {
            const auto [radius, mu] = atmosphere::transmittance_parameters(earth, x, y);
            EXPECT_GE(radius, earth.bottom_radius - 1e-9);
            EXPECT_LE(radius, earth.top_radius + 1e-9);
            const auto [back_x, back_y] = atmosphere::transmittance_coordinates(earth, radius, mu);
            EXPECT_NEAR(back_x, x, 1e-9) << x << ", " << y;
            EXPECT_NEAR(back_y, y, 1e-9) << x << ", " << y;
        }
    }
    // The sky view of a camera 1 km up: rows denser near the horizon, the azimuth squared.
    const double radius = earth.bottom_radius + 1.0;
    for (double x = 0.0; x <= 1.0; x += 0.125)
    {
        for (double y = 0.0; y <= 1.0; y += 0.0625)
        {
            const auto [zenith, azimuth] = atmosphere::sky_view_parameters(earth, radius, x, y);
            const auto [back_x, back_y] = atmosphere::sky_view_coordinates(earth, radius, zenith, azimuth);
            EXPECT_NEAR(back_x, x, 1e-9);
            EXPECT_NEAR(back_y, y, 1e-9);
        }
    }
    // The horizon (as seen from 1 km) lies at the table's middle row.
    const double horizon = PI - std::acos(std::sqrt(radius * radius - earth.bottom_radius * earth.bottom_radius) / radius);
    EXPECT_NEAR(atmosphere::sky_view_coordinates(earth, radius, horizon, 0.0).second, 0.5, 1e-12);
    // The lookup of a table interpolates its entries (entry i of n at i / (n − 1)).
    const atmosphere::Table table{.width = 2, .height = 2, .values = {Double3{.x = 0.0}, Double3{.x = 1.0}, Double3{.x = 2.0}, Double3{.x = 3.0}}};
    EXPECT_DOUBLE_EQ(table.lookup(0.5, 0.5).x, 1.5);
    EXPECT_DOUBLE_EQ(table.lookup(1.0, 0.0).x, 1.0);
}

TEST(SkyTest, TheSkyIsBlueAtNoonAndRedAtSunset)
{
    const AtmosphereDescription earth{};
    const atmosphere::Table transmittance = atmosphere::transmittance_table(earth);
    const atmosphere::Table multiple = atmosphere::multiple_scattering_table(earth, transmittance);
    const Double3 camera{.y = earth.bottom_radius + 0.001};
    const auto sky = [&](Double3 direction, Double3 sun)
    { return atmosphere::scattered_light(earth, transmittance, multiple, camera, shading::normalized(direction), sun, 1e30, RENDERER_SKY_VIEW_STEPS); };
    // Noon: the zenith is blue.
    const Double3 zenith = sky(Double3{.y = 1.0}, Double3{.y = 1.0});
    EXPECT_GT(zenith.z, zenith.y);
    EXPECT_GT(zenith.y, zenith.x);
    // The sun on the horizon: the sky toward it is red and orange.
    const Double3 low_sun = shading::normalized(Double3{.x = 1.0, .y = 0.02});
    const Double3 toward = sky(Double3{.x = 1.0, .y = 0.05}, low_sun);
    EXPECT_GT(toward.x, toward.z);
    // Multiple scattering adds light, most where the single scattering is weakest (away from the sun).
    AtmosphereDescription single_only = earth;
    single_only.multiple_scattering_factor = 0.0;
    const Double3 away = sky(Double3{.x = -1.0, .y = 0.3}, low_sun);
    const Double3 away_single = atmosphere::scattered_light(single_only, transmittance, multiple, camera, shading::normalized(Double3{.x = -1.0, .y = 0.3}),
                                                            low_sun, 1e30, RENDERER_SKY_VIEW_STEPS);
    EXPECT_GT(away.z, away_single.z);
    // The multiple-scattering transfer stays below 1 (the series converges) and is lit only where the sun lights the air.
    const Double3 lit = atmosphere::multiple_scattering(earth, transmittance, earth.bottom_radius + 1.0, 1.0);
    const Double3 night = atmosphere::multiple_scattering(earth, transmittance, earth.bottom_radius + 1.0, -1.0);
    EXPECT_GT(lit.z, 0.0);
    EXPECT_LT(night.z, 1e-3 * lit.z);
}

TEST(SkyTest, TheAirBetweenTheCameraAndASurfaceGrowsWithDistance)
{
    const AtmosphereDescription earth{};
    const atmosphere::Table transmittance = atmosphere::transmittance_table(earth);
    const atmosphere::Table multiple = atmosphere::multiple_scattering_table(earth, transmittance);
    const Double3 camera{.y = earth.bottom_radius + 0.002};
    const Double3 sun = shading::normalized(Double3{.x = 0.3, .y = 1.0});
    const Double3 direction{.x = 1.0};
    double previous_transmittance = 1.0;
    double previous_light = 0.0;
    const auto column = atmosphere::aerial_perspective_column(earth, transmittance, multiple, camera, direction, sun, 1.0);
    for (const atmosphere::AerialPerspective& value : column)
    {
        EXPECT_LT(value.transmittance, previous_transmittance);
        EXPECT_GT(value.light.z, previous_light);
        previous_transmittance = value.transmittance;
        previous_light = value.light.z;
    }
    // 32 km of air near the ground dims what is behind it a lot; the slices' depths are quadratic.
    EXPECT_LT(previous_transmittance, 0.6);
    // Marched slice after slice, the column agrees with each depth integrated from the camera in many steps.
    for (const std::uint32_t entry : {0U, 7U, 15U, 31U})
    {
        Double3 path{};
        const double depth = atmosphere::aerial_perspective_depth(entry + 1.0);
        const Double3 light = atmosphere::scattered_light(earth, transmittance, multiple, camera, direction, sun, depth, 256, &path);
        EXPECT_NEAR(column[entry].light.z, light.z, 2e-3 * light.z) << "entry " << entry;
        EXPECT_NEAR(column[entry].transmittance, (path.x + path.y + path.z) / 3.0, 1e-4) << "entry " << entry;
    }
    EXPECT_DOUBLE_EQ(atmosphere::aerial_perspective_depth(RENDERER_AERIAL_PERSPECTIVE_SLICES), RENDERER_AERIAL_PERSPECTIVE_DEPTH);
    EXPECT_DOUBLE_EQ(atmosphere::aerial_perspective_depth(RENDERER_AERIAL_PERSPECTIVE_SLICES / 2.0), RENDERER_AERIAL_PERSPECTIVE_DEPTH / 4.0);
}

TEST(EnvironmentTest, CubeDirectionsAndSolidAnglesCoverTheSphere)
{
    constexpr std::uint32_t SIZE = 16;
    double total = 0.0;
    for (std::uint32_t face = 0; face < 6; ++face)
    {
        for (std::uint32_t y = 0; y < SIZE; ++y)
        {
            for (std::uint32_t x = 0; x < SIZE; ++x)
            {
                const Double3 direction = environment::cube_direction(face, (x + 0.5) / SIZE, (y + 0.5) / SIZE);
                EXPECT_NEAR(shading::dot(direction, direction), 1.0, 1e-12);
                const environment::CubeCoordinates coordinates = environment::cube_coordinates(direction);
                EXPECT_EQ(coordinates.face, face);
                EXPECT_NEAR(coordinates.s, (x + 0.5) / SIZE, 1e-12);
                EXPECT_NEAR(coordinates.t, (y + 0.5) / SIZE, 1e-12);
                total += environment::texel_solid_angle(x, y, SIZE);
            }
        }
    }
    EXPECT_NEAR(total, 4.0 * PI, 1e-9);
    // Vulkan's faces: +X's center looks along +x, its s toward −z, its t toward −y.
    const Double3 right = environment::cube_direction(0, 1.0, 0.5);
    EXPECT_LT(right.z, 0.0);
    const Double3 lower = environment::cube_direction(0, 0.5, 1.0);
    EXPECT_LT(lower.y, 0.0);
}

/// A cube of @p size texels at level 0 whose radiance is @p radiance(direction), its levels averaged as the renderer's.
template<class Radiance>
auto
make_cube(std::uint32_t size,
          std::uint32_t levels,
          Radiance&& radiance) -> environment::Cube
{
    environment::Cube cube{.size = size};
    cube.levels.emplace_back(static_cast<std::size_t>(6) * size * size);
    for (std::uint32_t face = 0; face < 6; ++face)
    {
        for (std::uint32_t y = 0; y < size; ++y)
        {
            for (std::uint32_t x = 0; x < size; ++x)
            {
                cube.levels[0][(static_cast<std::size_t>(face) * size + y) * size + x] =
                    radiance(environment::cube_direction(face, (x + 0.5) / size, (y + 0.5) / size));
            }
        }
    }
    for (std::uint32_t level = 1; level < levels; ++level)
    {
        cube.levels.push_back(environment::downsampled(cube, level));
    }
    return cube;
}

TEST(EnvironmentTest, AUniformEnvironmentPrefiltersAndIrradiatesToItsClosedForms)
{
    const environment::Cube uniform = make_cube(32, 6, [](Double3) { return Double3{.x = 1.0, .y = 0.5, .z = 0.25}; });
    for (const double roughness : {0.0, 0.2, 0.6, 1.0})
    {
        const Double3 value = environment::prefiltered(uniform, shading::normalized(Double3{.x = 0.3, .y = 0.8, .z = -0.5}), roughness);
        EXPECT_NEAR(value.x, 1.0, 1e-9);
        EXPECT_NEAR(value.z, 0.25, 1e-9);
    }
    // Irradiance of a uniform radiance L: π L, from every side (the cube's quadrature of the order-2 harmonics within 0.5 %).
    const auto coefficients = environment::irradiance_coefficients(uniform, 2);
    for (const Double3 normal : {Double3{.y = 1.0}, Double3{.x = -1.0}, shading::normalized(Double3{.x = 1.0, .y = -1.0, .z = 1.0})})
    {
        const Double3 irradiance = environment::irradiance(coefficients, normal);
        EXPECT_NEAR(irradiance.x, PI, 0.005 * PI);
        EXPECT_NEAR(irradiance.y, 0.5 * PI, 0.005 * PI);
    }
}

TEST(EnvironmentTest, ASkyOverAGroundIrradiatesAsTheClampedCosineSays)
{
    // Radiance 1 from above the horizon, 0 below: facing up π, facing down 0, facing sideways π / 2 — which the order-2 harmonics
    // give exactly here (the order-2 coefficients of a half sphere vanish); the cube's quadrature errs by under 1 %.
    const environment::Cube sky = make_cube(32, 6, [](Double3 direction) { return direction.y > 0.0 ? Double3{.x = 1.0, .y = 1.0, .z = 1.0} : Double3{}; });
    const auto coefficients = environment::irradiance_coefficients(sky, 2);
    EXPECT_NEAR(environment::irradiance(coefficients, Double3{.y = 1.0}).x, PI, 0.01 * PI);
    EXPECT_NEAR(environment::irradiance(coefficients, Double3{.y = -1.0}).x, 0.0, 0.01 * PI);
    EXPECT_NEAR(environment::irradiance(coefficients, Double3{.x = 1.0}).x, 0.5 * PI, 0.01 * PI);
}

TEST(EnvironmentTest, SmoothReflectionsSeeTheEnvironmentAndRoughOnesItsAverage)
{
    // A bright lobe around +y on a dim sphere: a smooth surface reflecting +y sees the lobe, a rough one a blur of it, darker.
    const environment::Cube lobe = make_cube(32, 6, [](Double3 direction)
                                             { const double c = std::max(direction.y, 0.0); return Double3{.x = 0.1 + 10.0 * std::pow(c, 64.0), .y = 0.1, .z = 0.1}; });
    const double sharp = environment::prefiltered(lobe, Double3{.y = 1.0}, 0.0).x;
    const double blurred = environment::prefiltered(lobe, Double3{.y = 1.0}, 0.6).x;
    const double rough = environment::prefiltered(lobe, Double3{.y = 1.0}, 1.0).x;
    EXPECT_GT(sharp, 8.0);
    EXPECT_LT(blurred, 0.5 * sharp);
    EXPECT_LT(rough, blurred);
    EXPECT_GT(rough, 0.1);
    // Level l of a prefiltered cube holds roughness l / (levels − 1).
    EXPECT_DOUBLE_EQ(environment::level_roughness(0), 0.0);
    EXPECT_DOUBLE_EQ(environment::level_roughness(RENDERER_SPECULAR_LEVELS - 1), 1.0);
}

TEST(SkySceneTest, TheSkyAndItsSunAreChecked)
{
    Scene scene{};
    const LightHandle sun = scene.add_light({.kind = LightKind::DIRECTIONAL,
                                             .direction = {.x = -0.3F, .y = -1.0F},
                                             .color = {.x = 1.0F, .y = 0.9F, .z = 0.8F},
                                             .intensity = 120000.0F,
                                             .radius = 0.00467F});
    const LightHandle lamp = scene.add_light({.kind = LightKind::POINT, .intensity = 100.0F});
    scene.set_sky({.enabled = true, .sun = sun});
    const GpuAtmosphere record = scene.atmosphere_record();
    EXPECT_EQ(record.sun_light, scene.slot(sun));
    EXPECT_NEAR(record.sun_direction[1], 1.0F / std::sqrt(1.09F), 1e-6F); // toward the sun: against its light
    EXPECT_NEAR(record.sun_illuminance[0], 120000.0F, 1e-3F);
    EXPECT_NEAR(record.sun_illuminance[2], 96000.0F, 1e-2F);
    EXPECT_EQ(record.flags, GPU_SKY_ATMOSPHERE | GPU_SKY_AERIAL_PERSPECTIVE | GPU_SKY_SUN_DISK);
    EXPECT_FLOAT_EQ(record.bottom_radius, 6360.0F);

    // A sun that is not directional, an empty atmosphere, a negative environment: refused whole, with every reason.
    try
    {
        scene.set_sky({.enabled = true,
                       .atmosphere = {.bottom_radius = 6360.0, .top_radius = 6000.0},
                       .sun = lamp,
                       .constant_environment = {.x = -1.0F}});
        FAIL() << "the sky was accepted";
    }
    catch (const InvalidUsageError& error)
    {
        const std::string message = error.what();
        EXPECT_NE(message.find("not a directional light"), std::string::npos) << message;
        EXPECT_NE(message.find("radii"), std::string::npos) << message;
        EXPECT_NE(message.find("constant environment"), std::string::npos) << message;
    }
    EXPECT_EQ(scene.sky().sun, sun); // unchanged

    // Without its light, the sky has no sun.
    scene.remove_light(sun);
    EXPECT_EQ(scene.atmosphere_record().sun_light, NO_LIGHT);
    EXPECT_FLOAT_EQ(scene.atmosphere_record().sun_illuminance[0], 0.0F);
}

TEST(SkySceneTest, ReflectionProbesAreQueuedForCaptureAndRecordedRelativeToTheOrigin)
{
    Scene scene{SceneDescription{.maximum_reflection_probes = 2}};
    const ReflectionProbeHandle hall = scene.add_reflection_probe({.position = {.x = 1000.0, .y = 2.0, .z = 0.0}});
    const ReflectionProbeHandle room = scene.add_reflection_probe({.position = {.x = 0.0, .y = 1.0, .z = 5.0}, .blend_distance = 0.5F});
    EXPECT_THROW((void)scene.add_reflection_probe({}), InvalidUsageError); // full
    EXPECT_THROW((void)scene.update_reflection_probe(room, {.influence_minimum = {.x = 1.0F}, .influence_maximum = {.x = 1.0F}}), InvalidUsageError);
    EXPECT_EQ(scene.reflection_probe_slots(), 2U);
    EXPECT_EQ(scene.statistics().reflection_probes, 2U);

    // Captured in order of request; a probe asked again goes to the back.
    ASSERT_EQ(scene.next_reflection_probe_capture(), scene.slot(hall));
    scene.mark_reflection_probe_captured(scene.slot(hall));
    EXPECT_TRUE(scene.reflection_probe_captured(hall));
    ASSERT_EQ(scene.next_reflection_probe_capture(), scene.slot(room));
    scene.recapture_reflection_probe(hall);
    scene.mark_reflection_probe_captured(scene.slot(room));
    ASSERT_EQ(scene.next_reflection_probe_capture(), scene.slot(hall));
    EXPECT_TRUE(scene.reflection_probe_captured(hall)); // its old capture lights until the new one
    scene.mark_reflection_probe_captured(scene.slot(hall));
    EXPECT_FALSE(scene.next_reflection_probe_capture().has_value());
    EXPECT_EQ(scene.statistics().reflection_probes_captured, 2U);

    // The records: boxes around the position, relative to the frame's origin.
    const GpuReflectionProbe record = scene.reflection_probe_record(scene.slot(hall), WorldPoint{.x = 1024.0});
    EXPECT_FLOAT_EQ(record.position[0], -24.0F);
    EXPECT_FLOAT_EQ(record.influence_minimum[0], -29.0F);
    EXPECT_FLOAT_EQ(record.parallax_maximum[1], 7.0F);
    EXPECT_EQ(record.flags, GPU_PROBE_LIVE | GPU_PROBE_CAPTURED);
    EXPECT_EQ(record.layer, scene.slot(hall));

    // A removed probe leaves the queue and its record is free.
    scene.recapture_reflection_probe(room);
    scene.remove_reflection_probe(room);
    EXPECT_FALSE(scene.next_reflection_probe_capture().has_value());
    EXPECT_EQ(scene.reflection_probe_record(1, WorldPoint{}).flags, 0U);
    EXPECT_FALSE(scene.contains(room));
    EXPECT_THROW((void)scene.reflection_probe(room), InvalidHandleError);
}

} // namespace
