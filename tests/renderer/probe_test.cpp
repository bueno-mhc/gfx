// The probe volumes' CPU side (render-design.md R10d, gfx.renderer:probes and the scene's volumes): octahedral maps that round trip
// and cover the sphere, borders mirroring the interior texels a bilinear filter wraps to, rays spread over the sphere and turned anew
// each frame, the atlases' extents, and the scene's volumes (refusals, probe ranges, records, the first frame's fresh state).
#include <gtest/gtest.h>

import std;
import gfx;
import gfx.core.math;
import gfx.renderer;

namespace
{

using namespace gfx;
using namespace gfx::renderer;
using Float3 = std::array<float, 3>;

auto
dot3(const Float3& a,
     const Float3& b) -> double
{
    return static_cast<double>(a[0]) * b[0] + static_cast<double>(a[1]) * b[1] + static_cast<double>(a[2]) * b[2];
}

auto
length3(const Float3& a) -> double
{
    return std::sqrt(dot3(a, a));
}

TEST(ProbeTest, OctahedralMapsRoundTripAndCoverTheSphere)
{
    // Directions of a dense spherical grid (poles, the equator and the octahedron's edges included) map into [-1, 1]² and back.
    double largest = 0.0;
    for (std::uint32_t ring = 0; ring <= 64; ++ring)
    {
        const double polar = std::numbers::pi * ring / 64.0;
        for (std::uint32_t segment = 0; segment < 128; ++segment)
        {
            const double azimuth = 2.0 * std::numbers::pi * segment / 128.0;
            const Float3 direction{static_cast<float>(std::sin(polar) * std::cos(azimuth)), static_cast<float>(std::sin(polar) * std::sin(azimuth)),
                                   static_cast<float>(std::cos(polar))};
            const std::array<float, 2> uv = probe_octahedral(direction);
            ASSERT_LE(std::abs(uv[0]), 1.0F);
            ASSERT_LE(std::abs(uv[1]), 1.0F);
            const Float3 back = probe_direction(uv);
            largest = std::max(largest, length3({back[0] - direction[0], back[1] - direction[1], back[2] - direction[2]}));
        }
    }
    EXPECT_LT(largest, 2.0e-6);
}

TEST(ProbeTest, BorderTexelsStandForTheInteriorTexelsAcrossTheOctahedronsEdges)
{
    for (const std::uint32_t interior : {RENDERER_PROBE_IRRADIANCE_TEXELS - 2, RENDERER_PROBE_DISTANCE_TEXELS - 2})
    {
        const std::uint32_t last = interior + 1;
        for (std::uint32_t y = 0; y <= last; ++y)
        {
            for (std::uint32_t x = 0; x <= last; ++x)
            {
                const std::array<std::uint32_t, 2> source = probe_border_source(x, y, interior);
                // Every texel stands for an interior one; interior texels for themselves.
                ASSERT_GE(source[0], 1U);
                ASSERT_LE(source[0], interior);
                ASSERT_GE(source[1], 1U);
                ASSERT_LE(source[1], interior);
                const bool border = x == 0 || y == 0 || x == last || y == last;
                if (!border)
                {
                    EXPECT_EQ(source, (std::array{x, y}));
                    continue;
                }
                // Across an edge the map folds back on itself: the texel beside the edge at the mirrored place. Its direction is the
                // one a direction just across the edge from the border texel's interior neighbour has (the octahedron's edges join
                // mirrored halves): nearer to it than to any other interior texel's.
                const Float3 stands = probe_texel_direction(source[0], source[1], interior);
                const std::uint32_t inner_x = std::clamp(x, 1U, interior);
                const std::uint32_t inner_y = std::clamp(y, 1U, interior);
                const Float3 neighbour = probe_texel_direction(inner_x, inner_y, interior);
                // The border texel continues the neighbour's row or column: its source is one texel's angle away or less.
                const double texel_angle = 2.0 * std::numbers::pi / static_cast<double>(interior);
                EXPECT_LT(std::acos(std::clamp(dot3(stands, neighbour), -1.0, 1.0)), texel_angle)
                    << "texel " << x << ", " << y << " of a block of " << interior;
            }
        }
    }
}

TEST(ProbeTest, RaysSpreadOverTheSphereAndTurnEveryFrame)
{
    // The rays of a frame are unit vectors spread evenly (their mean near zero, every texel's direction near one of them); the
    // rotation is a unit quaternion that changes every frame.
    for (const std::uint32_t count : {64U, DEFAULT_PROBE_RAYS, RENDERER_MAXIMUM_PROBE_RAYS})
    {
        for (std::uint64_t frame = 1; frame <= 40; ++frame)
        {
            const std::array<float, 4> rotation = probe_ray_rotation(frame);
            const std::array<float, 4> next = probe_ray_rotation(frame + 1);
            ASSERT_NEAR(std::sqrt(rotation[0] * rotation[0] + rotation[1] * rotation[1] + rotation[2] * rotation[2] + rotation[3] * rotation[3]), 1.0F, 1.0e-6F);
            ASSERT_NE(rotation, next);
            std::vector<Float3> rays(count);
            Float3 mean{};
            for (std::uint32_t ray = 0; ray < count; ++ray)
            {
                rays[ray] = probe_ray_direction(ray, count, rotation);
                ASSERT_NEAR(length3(rays[ray]), 1.0, 1.0e-6);
                for (std::size_t axis = 0; axis < 3; ++axis)
                {
                    mean[axis] += rays[ray][axis] / static_cast<float>(count);
                }
            }
            EXPECT_LT(length3(mean), 0.02);
            // The farthest any distance texel's direction is from its nearest ray: within twice the rays' mean spacing.
            const double spacing = std::sqrt(4.0 * std::numbers::pi / count);
            const std::uint32_t interior = RENDERER_PROBE_DISTANCE_TEXELS - 2;
            for (std::uint32_t y = 1; y <= interior; ++y)
            {
                for (std::uint32_t x = 1; x <= interior; ++x)
                {
                    const Float3 direction = probe_texel_direction(x, y, interior);
                    double nearest = -1.0;
                    for (const Float3& ray : rays)
                    {
                        nearest = std::max(nearest, dot3(direction, ray));
                    }
                    ASSERT_LT(std::acos(std::clamp(nearest, -1.0, 1.0)), 2.0 * spacing) << count << " rays, frame " << frame;
                }
            }
        }
    }
}

TEST(ProbeTest, AtlasesHoldABlockPerProbeInRowsOfSixtyFour)
{
    static_assert(probe_atlas_extent(4096, RENDERER_PROBE_IRRADIANCE_TEXELS) == std::array<std::uint32_t, 2>{512, 512});
    static_assert(probe_atlas_extent(65, RENDERER_PROBE_DISTANCE_TEXELS) == std::array<std::uint32_t, 2>{1024, 32});
    static_assert(probe_atlas_extent(0, RENDERER_PROBE_IRRADIANCE_TEXELS) == std::array<std::uint32_t, 2>{512, 8});
    static_assert(probe_block(65, RENDERER_PROBE_DISTANCE_TEXELS) == std::array<std::uint32_t, 2>{16, 16});
    EXPECT_EQ(probe_block(63, RENDERER_PROBE_IRRADIANCE_TEXELS), (std::array<std::uint32_t, 2>{504, 0}));
}

TEST(SceneProbeVolumeTest, VolumesTakeRangesOfProbesAndStartAgainWhenChanged)
{
    Scene scene{{.maximum_probe_volumes = 3, .maximum_probes = 100}};
    const ProbeVolumeHandle hall = scene.add_probe_volume({.origin = {.x = 1000.0, .y = 1.0, .z = 0.0}, .spacing = {.x = 2.0F, .y = 1.0F, .z = 2.0F},
                                                           .counts = {4, 2, 4}, .hysteresis = 0.9F, .environment = {.x = 0.1F, .y = 0.2F, .z = 0.3F}});
    const ProbeVolumeHandle room = scene.add_probe_volume({.counts = {3, 3, 3}});
    EXPECT_TRUE(scene.contains(hall));
    EXPECT_EQ(scene.first_probe(hall), 0U);
    EXPECT_EQ(scene.first_probe(room), 32U);
    EXPECT_EQ(scene.probe_count(), 59U);
    EXPECT_EQ(scene.probe_volume_slots(), 2U);
    EXPECT_EQ(scene.statistics().probe_volumes, 2U);
    EXPECT_EQ(scene.statistics().probes, 59U);

    // Records relative to the origin; a new volume's first frame keeps nothing of its probes' last values.
    const std::array<float, 4> rotation{0.0F, 0.0F, 0.0F, 1.0F};
    GpuProbeVolume record = scene.probe_volume_record(scene.slot(hall), WorldPoint{.x = 1024.0}, 64, rotation);
    EXPECT_EQ(record.origin, (std::array<float, 3>{-24.0F, 1.0F, 0.0F}));
    EXPECT_EQ(record.first_probe, 0U);
    EXPECT_EQ(record.count_x, 4U);
    EXPECT_EQ(record.count_y, 2U);
    EXPECT_EQ(record.count_z, 4U);
    EXPECT_EQ(record.rays, 64U);
    EXPECT_EQ(record.flags, GPU_PROBE_VOLUME_LIVE | GPU_PROBE_VOLUME_FRESH);
    EXPECT_EQ(record.hysteresis, 0.0F);
    EXPECT_FLOAT_EQ(record.maximum_distance, 1.5F * 3.0F);
    EXPECT_EQ(record.environment, (std::array<float, 3>{0.1F, 0.2F, 0.3F}));
    scene.mark_probe_volumes_updated();
    record = scene.probe_volume_record(scene.slot(hall), WorldPoint{.x = 1024.0}, 64, rotation);
    EXPECT_EQ(record.flags, GPU_PROBE_VOLUME_LIVE);
    EXPECT_EQ(record.hysteresis, 0.9F);

    // A change starts the probes again; a larger grid moves to the first range that holds it.
    scene.update_probe_volume(room, {.counts = {4, 4, 4}});
    record = scene.probe_volume_record(scene.slot(room), WorldPoint{}, 64, rotation);
    EXPECT_EQ(record.flags, GPU_PROBE_VOLUME_LIVE | GPU_PROBE_VOLUME_FRESH);
    EXPECT_EQ(record.first_probe, 32U);
    EXPECT_EQ(scene.probe_count(), 96U);

    // Removed: its slot's record is zero, its probes free for the next volume.
    scene.remove_probe_volume(hall);
    EXPECT_FALSE(scene.contains(hall));
    EXPECT_EQ(scene.probe_volume_record(0, WorldPoint{}, 64, rotation).flags, 0U);
    const ProbeVolumeHandle porch = scene.add_probe_volume({.counts = {2, 2, 2}});
    EXPECT_EQ(scene.first_probe(porch), 0U);
    EXPECT_THROW((void)scene.probe_volume(hall), InvalidHandleError);
}

TEST(SceneProbeVolumeTest, DescriptionsOutsideTheirRangesAndFullScenesAreRefused)
{
    Scene scene{{.maximum_probe_volumes = 2, .maximum_probes = 20}};
    EXPECT_THROW((void)scene.add_probe_volume({.counts = {1, 2, 2}}), InvalidUsageError);
    EXPECT_THROW((void)scene.add_probe_volume({.spacing = {.x = 1.0F, .y = 0.0F, .z = 1.0F}, .counts = {2, 2, 2}}), InvalidUsageError);
    EXPECT_THROW((void)scene.add_probe_volume({.counts = {2, 2, 2}, .hysteresis = 1.0F}), InvalidUsageError);
    EXPECT_THROW((void)scene.add_probe_volume({.counts = {2, 2, 2}, .normal_bias = -0.1F}), InvalidUsageError);
    EXPECT_THROW((void)scene.add_probe_volume({.counts = {2, 2, 2}, .environment = {.x = std::numeric_limits<float>::infinity()}}), InvalidUsageError);
    EXPECT_THROW((void)scene.add_probe_volume({.counts = {3, 3, 3}}), InvalidUsageError); // 27 probes of 20
    const ProbeVolumeHandle first = scene.add_probe_volume({.counts = {2, 2, 2}});
    (void)scene.add_probe_volume({.counts = {2, 2, 2}});
    EXPECT_THROW((void)scene.add_probe_volume({.counts = {2, 2, 2}}), InvalidUsageError); // every slot taken
    EXPECT_THROW(scene.update_probe_volume(first, {.counts = {3, 2, 2}}), InvalidUsageError); // 12 probes do not fit the 4 left
    // A refused change keeps the volume as it was.
    EXPECT_EQ(scene.probe_volume(first).counts, (std::array<std::uint32_t, 3>{2, 2, 2}));
    EXPECT_EQ(scene.first_probe(first), 0U);
    EXPECT_EQ(scene.probe_count(), 16U);
}

} // namespace
