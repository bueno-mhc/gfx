// The renderer's materials and lights on every GPU of the machine, with the validation layers and synchronization validation: the
// DFG table against the CPU's integration; the lights' clusters against the CPU (every light reaching a pixel is in its cluster's
// list; each list is the CPU's within a rounding margin, in slot order); the shading of every pixel against gfx.renderer:shading
// evaluated on the CPU from the G-buffer read back; a white furnace; area lights against point lights of the same power far away;
// the tiles' classification against the visibility buffer; masked and double-sided materials; the material pictures.
#include <gtest/gtest.h>

#include "lit_reader.hpp"

import render_graph_examples.image;

namespace
{

using namespace gfx::tests::renderer_gpu;
using namespace gfx::tests::renderer_lit;
using render_graph_examples::RgbaImage;
namespace shading = gfx::renderer::shading;

constexpr std::uint32_t CLUSTER_COUNT = RENDERER_CLUSTER_COLUMNS * RENDERER_CLUSTER_ROWS * RENDERER_CLUSTER_SLICES;

// ------------------------------------------------------------------------------------------------------------ helpers

using shading::Double3;

auto
to_double3(const std::array<float, 3>& value) -> Double3
{
    return {.x = value[0], .y = value[1], .z = value[2]};
}

auto
operator-(Double3 a,
          Double3 b) -> Double3
{
    return {.x = a.x - b.x, .y = a.y - b.y, .z = a.z - b.z};
}

auto
operator+(Double3 a,
          Double3 b) -> Double3
{
    return {.x = a.x + b.x, .y = a.y + b.y, .z = a.z + b.z};
}

auto
operator*(Double3 a,
          double b) -> Double3
{
    return {.x = a.x * b, .y = a.y * b, .z = a.z * b};
}

auto
length(Double3 a) -> double
{
    return std::sqrt(shading::dot(a, a));
}

/// A view's matrices and cluster parameters in double precision (from the constants the GPU read).
struct ViewGeometry
{
    std::array<double, 16> inverse_view_projection{};
    Double3 camera{};
    Double3 forward{};
    double cluster_near{0.0};
    double cluster_scale{0.0};
    std::uint32_t width{0};
    std::uint32_t height{0};

    explicit ViewGeometry(const GpuView& view)
        : camera{to_double3(view.camera_position)}
        , forward{to_double3(view.camera_forward)}
        , cluster_near{view.cluster_near}
        , cluster_scale{view.cluster_scale}
        , width{view.width}
        , height{view.height}
    {
        std::ranges::copy(view.inverse_view_projection, inverse_view_projection.begin());
    }

    /// The point at normalized device coordinates (x, y, depth).
    [[nodiscard]] auto unproject(double x,
                                 double y,
                                 double depth) const -> Double3
    {
        const std::array<double, 16>& m = inverse_view_projection;
        const double w = m[3] * x + m[7] * y + m[11] * depth + m[15];
        return {.x = (m[0] * x + m[4] * y + m[8] * depth + m[12]) / w,
                .y = (m[1] * x + m[5] * y + m[9] * depth + m[13]) / w,
                .z = (m[2] * x + m[6] * y + m[10] * depth + m[14]) / w};
    }

    /// The point drawn at pixel (x, y) with reversed depth @p depth.
    [[nodiscard]] auto pixel_point(std::uint32_t x,
                                   std::uint32_t y,
                                   double depth) const -> Double3
    {
        return unproject((x + 0.5) / width * 2.0 - 1.0, (y + 0.5) / height * 2.0 - 1.0, depth);
    }

    /// The (unclamped) logarithmic slice coordinate of view depth @p depth.
    [[nodiscard]] auto slice_coordinate(double depth) const -> double
    {
        return std::log(std::max(depth, cluster_near) / cluster_near) * cluster_scale;
    }

    /// The cluster of pixel (x, y) whose point has view depth @p depth.
    [[nodiscard]] auto cluster(std::uint32_t x,
                               std::uint32_t y,
                               double depth) const -> std::uint32_t
    {
        const std::uint32_t column = std::min(x * RENDERER_CLUSTER_COLUMNS / width, RENDERER_CLUSTER_COLUMNS - 1);
        const std::uint32_t row = std::min(y * RENDERER_CLUSTER_ROWS / height, RENDERER_CLUSTER_ROWS - 1);
        const auto slice = std::min(static_cast<std::uint32_t>(std::max(slice_coordinate(depth), 0.0)), RENDERER_CLUSTER_SLICES - 1);
        return (slice * RENDERER_CLUSTER_ROWS + row) * RENDERER_CLUSTER_COLUMNS + column;
    }

    /// The box of cluster @p cluster (the light culling's construction, in double precision).
    [[nodiscard]] auto cluster_box(std::uint32_t cluster) const -> std::pair<Double3, Double3>
    {
        const std::uint32_t column = cluster % RENDERER_CLUSTER_COLUMNS;
        const std::uint32_t row = (cluster / RENDERER_CLUSTER_COLUMNS) % RENDERER_CLUSTER_ROWS;
        const std::uint32_t slice = cluster / (RENDERER_CLUSTER_COLUMNS * RENDERER_CLUSTER_ROWS);
        const double depth_low = cluster_near * std::exp(slice / cluster_scale);
        const double depth_high = slice + 1 == RENDERER_CLUSTER_SLICES ? 1.0e30 : cluster_near * std::exp((slice + 1) / cluster_scale);
        constexpr double LARGE = std::numeric_limits<double>::max();
        Double3 minimum{.x = LARGE, .y = LARGE, .z = LARGE};
        Double3 maximum{.x = -LARGE, .y = -LARGE, .z = -LARGE};
        for (std::uint32_t corner = 0; corner < 4; ++corner)
        {
            const double x = static_cast<double>(column + (corner & 1U)) / RENDERER_CLUSTER_COLUMNS * 2.0 - 1.0;
            const double y = static_cast<double>(row + (corner >> 1U)) / RENDERER_CLUSTER_ROWS * 2.0 - 1.0;
            const Double3 near_point = unproject(x, y, 1.0);
            const Double3 direction = unproject(x, y, 0.5) - near_point;
            const double near_depth = shading::dot(near_point - camera, forward);
            const double rate = shading::dot(direction, forward);
            for (const double depth : {depth_low, depth_high})
            {
                const Double3 point = near_point + direction * ((depth - near_depth) / rate);
                minimum = {.x = std::min(minimum.x, point.x), .y = std::min(minimum.y, point.y), .z = std::min(minimum.z, point.z)};
                maximum = {.x = std::max(maximum.x, point.x), .y = std::max(maximum.y, point.y), .z = std::max(maximum.z, point.z)};
            }
        }
        return {minimum, maximum};
    }
};

/// The distance from @p point to the box [@p minimum, @p maximum].
auto
box_distance(Double3 point,
             Double3 minimum,
             Double3 maximum) -> double
{
    const Double3 nearest{.x = std::clamp(point.x, minimum.x, maximum.x),
                          .y = std::clamp(point.y, minimum.y, maximum.y),
                          .z = std::clamp(point.z, minimum.z, maximum.z)};
    return length(nearest - point);
}

/// The light slots of cluster list @p list.
auto
cluster_list(const LitReadback& readback,
             std::uint32_t list) -> std::span<const std::uint32_t>
{
    const std::uint32_t word = list * RENDERER_CLUSTER_WORDS;
    const std::uint32_t count = readback.clusters[word];
    return std::span{readback.clusters}.subspan(word + 1, std::min(count, RENDERER_CLUSTER_LIGHTS));
}

auto
lit_view(Vector3 eye,
         Vector3 target,
         Extent extent,
         DebugView debug_view = DebugView::SHADED) -> ViewDescription
{
    return {.camera = test_camera(eye, target, static_cast<float>(extent.width) / static_cast<float>(extent.height)),
            .extent = extent,
            .debug_view = debug_view,
            .culling = CullingMode::FRUSTUM_AND_OCCLUSION,
            .debug_name = "lighting test view"};
}

class LightingTest : public RendererGpuTest
{
};

INSTANTIATE_TEST_SUITE_P(Gpu,
                         LightingTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

// ------------------------------------------------------------------------------------------------------------ tests

TEST_P(LightingTest, TheDfgTableMatchesTheCpusIntegration)
{
    constexpr Extent EXTENT{.width = 64, .height = 36, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    TestScene scene{};
    scene.build(renderer.scene());
    const ViewHandle view = renderer.add_view(lit_view({.y = 2.0F, .z = 6.0F}, {.y = 1.0F}, EXTENT));
    LitRunner runner{*m_device, EXTENT};
    const LitReadback readback = runner.run(renderer, view, 2);
    ASSERT_TRUE(renderer.dfg_table_ready());
    const std::vector<std::pair<double, double>> reference = shading::dfg_table();
    double largest = 0.0;
    for (std::size_t entry = 0; entry < reference.size(); ++entry)
    {
        // Half precision (11 significant bits) and float sums of 1024 samples; at the grazing column (n·v = 1e-4) the reflected
        // directions cancel in float: 0.4 % on the RTX 5060 (measured), 0.1 % on the Intel GPU.
        const double first = std::abs(readback.dfg[entry * 4] - reference[entry].first);
        const double second = std::abs(readback.dfg[entry * 4 + 1] - reference[entry].second);
        largest = std::max({largest, first, second});
        EXPECT_LE(first, 1.5e-3 + 5e-3 * reference[entry].first) << "entry " << entry;
        EXPECT_LE(second, 1.5e-3 + 5e-3 * reference[entry].second) << "entry " << entry;
    }
    std::println("DFG table: largest difference from the CPU {:.2e}", largest);
    // The blue channel: the sheen lobe's albedo, summed on the same grid as the CPU's (render-design.md R12b).
    double largest_sheen = 0.0;
    for (std::uint32_t row = 0; row < RENDERER_DFG_SIZE; ++row)
    {
        for (std::uint32_t column = 0; column < RENDERER_DFG_SIZE; ++column)
        {
            const double expected = shading::sheen_albedo_entry(column, row);
            const double sheen = std::abs(readback.dfg[(std::size_t{row} * RENDERER_DFG_SIZE + column) * 4 + 2] - expected);
            largest_sheen = std::max(largest_sheen, sheen);
            EXPECT_LE(sheen, 1.5e-3 + 5e-3 * expected) << "sheen entry " << column << ", " << row;
        }
    }
    std::println("sheen albedo table: largest difference from the CPU {:.2e}", largest_sheen);
}

TEST_P(LightingTest, EveryLightReachingAPixelIsInItsClustersList)
{
    constexpr Extent EXTENT{.width = 320, .height = 180, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& world = renderer.scene();
    TestScene scene{};
    scene.build(world);
    // Point and spot lights around the objects, ranges 1.5–4.5 m; a light switched off and one removed (their slots skipped).
    std::vector<LightHandle> lights{};
    for (std::uint32_t index = 0; index < 36; ++index)
    {
        const float x = -6.0F + 2.0F * static_cast<float>(index % 7);
        const float z = 2.0F - 2.2F * static_cast<float>(index / 7);
        const bool spot = index % 5 == 2;
        lights.push_back(world.add_light({.kind = spot ? LightKind::SPOT : LightKind::POINT,
                                          .position = WorldPoint{} + Vector3{.x = x, .y = 0.4F + 0.35F * static_cast<float>(index % 4), .z = z},
                                          .direction = normalized(Vector3{.x = 0.3F, .y = -1.0F, .z = -0.2F}),
                                          .color = {.x = 1.0F, .y = 0.8F, .z = 0.6F},
                                          .intensity = 2.0F,
                                          .range = 1.5F + 0.25F * static_cast<float>(index % 13),
                                          .outer_cone_angle = 0.7F}));
    }
    world.update_light(lights[3], [&] {
        LightDescription off = world.light(lights[3]);
        off.intensity = 0.0F;
        return off;
    }());
    world.remove_light(lights[10]);
    const ViewHandle view = renderer.add_view(lit_view({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, EXTENT));
    LitRunner runner{*m_device, EXTENT};
    const LitReadback readback = runner.run(renderer, view);
    const ViewGeometry geometry{renderer.view_constants(view)};

    // The lights as uploaded (relative to the frame's origin: the test's origin is zero).
    struct UploadedLight
    {
        std::uint32_t slot{0};
        GpuLight record{};
    };
    std::vector<UploadedLight> uploaded{};
    for (const LightHandle light : std::array{scene.sun, scene.lamp})
    {
        uploaded.push_back({.slot = world.slot(light), .record = world.light_record(light, {})});
    }
    for (std::size_t index = 0; index < lights.size(); ++index)
    {
        if (index != 10)
        {
            uploaded.push_back({.slot = world.slot(lights[index]), .record = world.light_record(lights[index], {})});
        }
    }
    const auto shines = [](const GpuLight& light) { return std::max({light.intensity[0], light.intensity[1], light.intensity[2]}) > 0.0F; };

    // The directional list: the shining directional lights in slot order.
    std::vector<std::uint32_t> directional{};
    for (const UploadedLight& light : uploaded)
    {
        if (light.record.kind == std::to_underlying(LightKind::DIRECTIONAL) && shines(light.record))
        {
            directional.push_back(light.slot);
        }
    }
    std::ranges::sort(directional);
    const std::span<const std::uint32_t> gpu_directional = cluster_list(readback, CLUSTER_COUNT);
    EXPECT_TRUE(std::ranges::equal(gpu_directional, directional));

    // Each cluster's list against the CPU's boxes: strictly reaching lights present, nothing beyond a rounding margin, slot order.
    std::uint32_t listed = 0;
    for (std::uint32_t cluster = 0; cluster < CLUSTER_COUNT; ++cluster)
    {
        const std::span<const std::uint32_t> list = cluster_list(readback, cluster);
        ASSERT_LT(readback.clusters[cluster * RENDERER_CLUSTER_WORDS], RENDERER_CLUSTER_LIGHTS) << "no cluster of this scene is full";
        EXPECT_TRUE(std::ranges::is_sorted(list) && std::ranges::adjacent_find(list) == list.end()) << "cluster " << cluster;
        listed += static_cast<std::uint32_t>(list.size());
        const auto [minimum, maximum] = geometry.cluster_box(cluster);
        for (const UploadedLight& light : uploaded)
        {
            if (light.record.kind == std::to_underlying(LightKind::DIRECTIONAL))
            {
                EXPECT_EQ(std::ranges::count(list, light.slot), 0) << "directional light in cluster " << cluster;
                continue;
            }
            const double distance = box_distance(to_double3(light.record.position), minimum, maximum);
            const double range = light.record.range;
            const bool present = std::ranges::count(list, light.slot) != 0;
            if (shines(light.record) && distance < range * (1.0 - 1e-4) - 1e-4)
            {
                EXPECT_TRUE(present) << "cluster " << cluster << " lacks light " << light.slot << " (" << distance << " m from its box, range " << range << ")";
            }
            if (present)
            {
                EXPECT_TRUE(shines(light.record)) << "cluster " << cluster << " lists dark light " << light.slot;
                EXPECT_LE(distance, range * (1.0 + 1e-4) + 1e-4) << "cluster " << cluster << " lists light " << light.slot << " " << distance << " m from its box";
            }
        }
    }
    // The counter counts every list's lights, the directional list's too.
    EXPECT_EQ(renderer.counters(view, runner.frame()).value().cluster_lights, listed + static_cast<std::uint32_t>(directional.size()));

    // Every pixel: each light whose range reaches its point (a rounding margin inside) is in its cluster's list.
    std::uint32_t checked = 0;
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const std::size_t pixel = readback.pixel(x, y);
            if (readback.visibility[pixel * 2] == 0)
            {
                continue;
            }
            const Double3 point = geometry.pixel_point(x, y, readback.depth[pixel]);
            const double depth = shading::dot(point - geometry.camera, geometry.forward);
            const double slice = geometry.slice_coordinate(depth);
            if (std::abs(slice - std::round(slice)) < 1e-3)
            {
                continue; // on a slice boundary: the GPU's float depth may pick the other slice
            }
            const std::span<const std::uint32_t> list = cluster_list(readback, geometry.cluster(x, y, depth));
            for (const UploadedLight& light : uploaded)
            {
                if (light.record.kind == std::to_underlying(LightKind::DIRECTIONAL) || !shines(light.record))
                {
                    continue;
                }
                const double distance = length(to_double3(light.record.position) - point);
                if (distance < light.record.range * (1.0 - 1e-3))
                {
                    ++checked;
                    EXPECT_NE(std::ranges::count(list, light.slot), 0) << "pixel " << x << ", " << y << " is " << distance << " m from light " << light.slot
                                                                       << " (range " << light.record.range << ") but its cluster lacks it";
                }
            }
        }
    }
    EXPECT_GT(checked, 1000U);
    std::println("clusters: {} lights listed, {} pixel-light pairs checked", listed, checked);
}

/// Compares the read-back output with tests/renderer/references/<name>.png (as the render graph examples' pictures: blurred
/// CIEDE2000 99th percentile ≤ 1.5, SSIM ≥ 0.99); writes it into GFX_TEST_PICTURE_DIRECTORY when set.
void
expect_reference_picture(const LitReadback& readback,
                         std::string_view name,
                         std::size_t device)
{
    const RgbaImage picture{.extent = readback.extent, .rgba = readback.output};
    if (const char* const pictures = std::getenv("GFX_TEST_PICTURE_DIRECTORY"); pictures != nullptr)
    {
        render_graph_examples::write_file(std::filesystem::path{pictures} / std::format("renderer_{}_device{}.png", name, device), render_graph_examples::encode_png(picture));
    }
    const std::filesystem::path reference_path = std::filesystem::path{GFX_RENDERER_TEST_REFERENCES} / std::format("{}.png", name);
    if (!std::filesystem::exists(reference_path))
    {
        ADD_FAILURE() << "no reference picture " << reference_path;
        return;
    }
    const RgbaImage reference = render_graph_examples::decode_png(render_graph_examples::read_file(reference_path));
    ASSERT_EQ(reference.extent.width, picture.extent.width);
    ASSERT_EQ(reference.extent.height, picture.extent.height);
    const render_graph_examples::ImageComparison comparison = render_graph_examples::compare_images(picture, reference);
    std::println("{}: against the reference, CIEDE2000 mean {:.3f}, 99th percentile {:.3f}, largest {:.2f}; SSIM {:.4f}", name, comparison.mean_delta_e,
                 comparison.p99_delta_e, comparison.maximum_delta_e, comparison.mean_ssim);
    constexpr render_graph_examples::ImageTolerance TOLERANCE{.p99_delta_e = 1.5, .mean_ssim = 0.99};
    EXPECT_TRUE(render_graph_examples::within(comparison, TOLERANCE))
        << name << ": CIEDE2000 mean " << comparison.mean_delta_e << ", 99th percentile " << comparison.p99_delta_e << ", largest " << comparison.maximum_delta_e
        << "; SSIM " << comparison.mean_ssim;
}

// ------------------------------------------------------------------------------------------------------------ CPU shading

auto
multiply(Double3 a,
         Double3 b) -> Double3
{
    return {.x = a.x * b.x, .y = a.y * b.y, .z = a.z * b.z};
}

auto
cross(Double3 a,
      Double3 b) -> Double3
{
    return {.x = a.y * b.z - a.z * b.y, .y = a.z * b.x - a.x * b.z, .z = a.x * b.y - a.y * b.x};
}

/// gfx/renderer/shading.glsl's Lobes, per channel in double precision.
struct CpuLobes
{
    Double3 f0{};
    Double3 f90{};
    Double3 compensation{};
    Double3 specular_albedo{};
    Double3 diffuse_color{};
    double alpha{0.0};
    double n_dot_v{0.0};
};

auto
cpu_lobes(const shading::Surface& surface,
          std::pair<double, double> dfg,
          double n_dot_v) -> CpuLobes
{
    const shading::ChannelLobes red = shading::channel_lobes(surface.base_color.x, surface.dielectric_f0.x, surface, dfg);
    const shading::ChannelLobes green = shading::channel_lobes(surface.base_color.y, surface.dielectric_f0.y, surface, dfg);
    const shading::ChannelLobes blue = shading::channel_lobes(surface.base_color.z, surface.dielectric_f0.z, surface, dfg);
    return {.f0 = {.x = red.f0, .y = green.f0, .z = blue.f0},
            .f90 = {.x = red.f90, .y = green.f90, .z = blue.f90},
            .compensation = {.x = red.compensation, .y = green.compensation, .z = blue.compensation},
            .specular_albedo = {.x = red.specular_albedo, .y = green.specular_albedo, .z = blue.specular_albedo},
            .diffuse_color = {.x = red.diffuse_color, .y = green.diffuse_color, .z = blue.diffuse_color},
            .alpha = shading::alpha_of(surface.perceptual_roughness),
            .n_dot_v = n_dot_v};
}

/// shade_lobes() of gfx/renderer/shading.glsl.
auto
cpu_shade_lobes(const CpuLobes& lobes,
                Double3 normal,
                Double3 view,
                Double3 diffuse_direction,
                Double3 diffuse_illuminance,
                Double3 specular_direction,
                Double3 specular_illuminance,
                double specular_alpha,
                double normalization) -> Double3
{
    Double3 radiance{};
    const double diffuse_cosine = shading::dot(normal, diffuse_direction);
    if (diffuse_cosine > 0.0)
    {
        radiance = multiply(lobes.diffuse_color, diffuse_illuminance) * (diffuse_cosine / shading::PI);
    }
    const double n_dot_l = shading::dot(normal, specular_direction);
    if (n_dot_l > 0.0)
    {
        const Double3 half = shading::normalized(view + specular_direction);
        const double n_dot_h = std::clamp(shading::dot(normal, half), 0.0, 1.0);
        const double v_dot_h = std::clamp(shading::dot(view, half), 0.0, 1.0);
        const double lobe = shading::ggx_distribution(n_dot_h, specular_alpha) * shading::smith_visibility(lobes.n_dot_v, n_dot_l, specular_alpha);
        const double weight = shading::schlick_weight(v_dot_h);
        const Double3 fresnel = lobes.f0 + (lobes.f90 - lobes.f0) * weight;
        radiance = radiance + multiply(multiply(fresnel, lobes.compensation), specular_illuminance) * (lobe * n_dot_l * normalization);
    }
    return radiance;
}

auto
sphere_representative(Double3 to_center,
                      double radius,
                      Double3 reflection) -> Double3
{
    const Double3 center_to_ray = reflection * shading::dot(to_center, reflection) - to_center;
    return to_center + center_to_ray * std::clamp(radius / std::max(length(center_to_ray), 1e-6), 0.0, 1.0);
}

auto
widened_specular(double alpha,
                 double size,
                 double distance) -> std::pair<double, double>
{
    const double widened = std::clamp(alpha + size / (2.0 * std::max(distance, RENDERER_MINIMUM_LIGHT_DISTANCE)), 0.0, 1.0);
    const double ratio = alpha / widened;
    return {widened, ratio * ratio};
}

/// light_radiance() of gfx/renderer/shading.glsl for directional, point and spot lights (spheres and profiles included), shading
/// with @p shade(diffuse direction, diffuse illuminance, specular direction, specular illuminance, specular α, normalization) — the
/// standard or the extended shade_lobes() —, @p alpha the lobe's roughness.
template<class Shade>
auto
cpu_light_radiance_with(const GpuLight& light,
                        Double3 position,
                        Double3 normal,
                        Double3 view,
                        double alpha,
                        const std::map<std::uint32_t, std::span<const float>>& profiles,
                        Shade&& shade) -> Double3
{
    const Double3 reflection = normal * (2.0 * shading::dot(normal, view)) - view;
    const Double3 intensity = to_double3(light.intensity);
    if (light.kind == std::to_underlying(LightKind::DIRECTIONAL))
    {
        const Double3 direction = to_double3(light.direction) * -1.0;
        if (light.radius <= 0.0F)
        {
            return shade(direction, intensity, direction, intensity, alpha, 1.0);
        }
        const double size = std::tan(static_cast<double>(light.radius));
        const Double3 representative = shading::normalized(sphere_representative(direction, size, reflection));
        const auto [widened, normalization] = widened_specular(alpha, size, 1.0);
        return shade(direction, intensity, representative, intensity, widened, normalization);
    }
    const Double3 to_center = to_double3(light.position) - position;
    const double center_squared = shading::dot(to_center, to_center);
    const Double3 direction = to_center * (1.0 / std::sqrt(std::max(center_squared, 1e-12)));
    double attenuation = shading::distance_falloff(center_squared, light.range) *
                         shading::spot_falloff(-shading::dot(direction, to_double3(light.direction)), light.spot_scale, light.spot_offset);
    if (light.ies_profile != NO_IES_PROFILE)
    {
        const Double3 axis = to_double3(light.axis);
        const Double3 nadir = to_double3(light.direction);
        const Double3 outward = direction * -1.0;
        const double vertical = std::acos(std::clamp(shading::dot(outward, nadir), -1.0, 1.0)) * 180.0 / shading::PI;
        double horizontal = std::atan2(shading::dot(outward, cross(nadir, axis)), shading::dot(outward, axis)) * 180.0 / shading::PI;
        horizontal = horizontal < 0.0 ? horizontal + 360.0 : horizontal;
        attenuation *= ies_table_lookup(profiles.at(light.ies_profile), vertical, horizontal);
    }
    const Double3 illuminance = intensity * attenuation;
    if (light.radius <= 0.0F)
    {
        return shade(direction, illuminance, direction, illuminance, alpha, 1.0);
    }
    const Double3 representative = shading::normalized(sphere_representative(to_center, light.radius, reflection));
    const auto [widened, normalization] = widened_specular(alpha, light.radius, std::sqrt(center_squared));
    return shade(direction, illuminance, representative, illuminance, widened, normalization);
}

/// light_radiance() of gfx/renderer/shading.glsl for a standard surface's lobes.
auto
cpu_light_radiance(const GpuLight& light,
                   Double3 position,
                   Double3 normal,
                   Double3 view,
                   const CpuLobes& lobes,
                   const std::map<std::uint32_t, std::span<const float>>& profiles) -> Double3
{
    return cpu_light_radiance_with(light, position, normal, view, lobes.alpha, profiles,
                                   [&](Double3 diffuse_direction, Double3 diffuse_illuminance, Double3 specular_direction, Double3 specular_illuminance,
                                       double specular_alpha, double normalization)
                                   {
                                       return cpu_shade_lobes(lobes, normal, view, diffuse_direction, diffuse_illuminance, specular_direction,
                                                              specular_illuminance, specular_alpha, normalization);
                                   });
}

/// A photometric profile made in code: brighter below than above, brighter toward its axis (0°) than across.
auto
test_profile() -> IesProfile
{
    IesProfile profile{};
    for (std::uint32_t vertical = 0; vertical <= 8; ++vertical)
    {
        profile.vertical_angles.push_back(22.5 * vertical);
    }
    profile.horizontal_angles = {0.0, 90.0, 180.0, 270.0, 360.0};
    for (const double horizontal : profile.horizontal_angles)
    {
        for (const double vertical : profile.vertical_angles)
        {
            const double value = 1000.0 * (0.2 + 0.8 * (1.0 + std::cos(vertical * shading::PI / 180.0)) / 2.0) *
                                 (0.6 + 0.4 * std::cos(horizontal * shading::PI / 180.0));
            profile.candela.push_back(value);
            profile.maximum_candela = std::max(profile.maximum_candela, value);
        }
    }
    return profile;
}

/// A scene of spheres in a row of dielectrics and a row of metals over a floor, lit by every punctual kind.
struct ShadingScene
{
    std::array<MeshData, 2> data{sphere_mesh(32, 16), plane_mesh(40.0F, 8)};
    std::map<std::uint32_t, MaterialDescription> materials_by_slot{};
    std::map<std::uint32_t, std::uint32_t> material_of_instance{};
    std::vector<LightHandle> lights{};
    IesProfileHandle profile{};

    void build(Scene& scene,
               bool with_lights = true,
               bool white = false,
               bool extended = false)
    {
        const MeshHandle sphere = scene.add_mesh({.vertices = data[0].vertices, .indices = data[0].indices});
        const MeshHandle plane = scene.add_mesh({.vertices = data[1].vertices, .indices = data[1].indices});
        const auto material = [&](const MaterialDescription& description)
        {
            const MaterialHandle handle = scene.add_material(description);
            materials_by_slot[scene.slot(handle)] = description;
            return handle;
        };
        const auto place = [&](MeshHandle mesh, MaterialHandle handle, Vector3 position, float scale)
        {
            const InstanceHandle instance = scene.add_instance({.mesh = mesh, .material = handle, .transform = {.translation = WorldPoint{} + position, .scale = {.x = scale, .y = scale, .z = scale}}});
            material_of_instance[scene.slot(instance)] = scene.slot(handle);
        };
        const Vector4 floor_color = white ? Vector4{.x = 1, .y = 1, .z = 1, .w = 1} : Vector4{.x = 0.6F, .y = 0.6F, .z = 0.58F, .w = 1};
        place(plane, material({.base_color = floor_color, .roughness = 0.7F}), {}, 1.0F);
        const std::array<Vector3, 5> colors{Vector3{.x = 0.9F, .y = 0.2F, .z = 0.15F}, Vector3{.x = 0.95F, .y = 0.75F, .z = 0.3F},
                                            Vector3{.x = 0.3F, .y = 0.8F, .z = 0.35F}, Vector3{.x = 0.2F, .y = 0.45F, .z = 0.9F},
                                            Vector3{.x = 0.85F, .y = 0.85F, .z = 0.85F}};
        for (std::uint32_t row = 0; row < 2; ++row)
        {
            for (std::uint32_t column = 0; column < 5; ++column)
            {
                const Vector3 color = white ? Vector3{.x = 1, .y = 1, .z = 1} : colors[(column + row * 2) % colors.size()];
                MaterialDescription description{.base_color = {.x = color.x, .y = color.y, .z = color.z, .w = 1.0F},
                                                .metallic = static_cast<float>(row),
                                                .roughness = 0.25F * static_cast<float>(column)};
                if (!white && row == 0 && column == 2)
                {
                    description.ior = 1.8F; // KHR_materials_ior
                    description.specular_color = {.x = 1.0F, .y = 0.8F, .z = 0.6F};
                }
                place(sphere, material(description), {.x = -4.0F + 2.0F * static_cast<float>(column), .y = 0.6F, .z = -3.0F - 2.5F * static_cast<float>(row)}, 1.1F);
            }
        }
        if (!white)
        {
            place(sphere, material({.base_color = {.x = 0.1F, .y = 0.1F, .z = 0.1F, .w = 1}, .emissive = {.x = 1.0F, .y = 0.4F, .z = 0.1F}, .emissive_strength = 2.0F}),
                  {.x = 3.2F, .y = 1.6F, .z = -1.2F}, 0.5F);
            place(sphere, material({.shading_model = ShadingModel::UNLIT, .base_color = {.x = 0.2F, .y = 0.7F, .z = 0.9F, .w = 1}}), {.x = -3.2F, .y = 1.6F, .z = -1.2F}, 0.5F);
        }
        if (extended)
        {
            // A coated sphere: shaded by the EXTENDED model (render-design.md R12b).
            MaterialDescription coated{.base_color = {.x = 0.7F, .y = 0.1F, .z = 0.1F, .w = 1}, .roughness = 0.6F};
            coated.clearcoat = {.factor = 1.0F, .roughness = 0.05F};
            place(sphere, material(coated), {.x = 0.0F, .y = 1.6F, .z = -1.2F}, 0.5F);
        }
        if (with_lights)
        {
            profile = scene.add_ies_profile(test_profile());
            lights.push_back(scene.add_light({.kind = LightKind::DIRECTIONAL, .direction = normalized(Vector3{.x = 0.3F, .y = -0.8F, .z = -0.5F}), .intensity = 3.0F}));
            lights.push_back(scene.add_light({.kind = LightKind::DIRECTIONAL,
                                              .direction = normalized(Vector3{.x = -0.5F, .y = -0.6F, .z = -0.4F}),
                                              .color = {.x = 0.6F, .y = 0.7F, .z = 1.0F},
                                              .intensity = 0.6F,
                                              .radius = 0.02F}));
            lights.push_back(scene.add_light({.kind = LightKind::POINT, .position = WorldPoint{} + Vector3{.x = -2.0F, .y = 1.5F, .z = -2.0F}, .intensity = 2.0F}));
            lights.push_back(scene.add_light({.kind = LightKind::POINT,
                                              .position = WorldPoint{} + Vector3{.x = 2.5F, .y = 1.2F, .z = -2.5F},
                                              .color = {.x = 1.0F, .y = 0.6F, .z = 0.3F},
                                              .intensity = 2.5F,
                                              .radius = 0.15F}));
            lights.push_back(scene.add_light({.kind = LightKind::SPOT,
                                              .position = WorldPoint{} + Vector3{.x = 0.0F, .y = 3.0F, .z = -4.0F},
                                              .direction = normalized(Vector3{.x = 0.2F, .y = -1.0F, .z = 0.1F}),
                                              .color = {.x = 0.5F, .y = 1.0F, .z = 0.6F},
                                              .intensity = 6.0F,
                                              .inner_cone_angle = 0.3F,
                                              .outer_cone_angle = 0.6F}));
            lights.push_back(scene.add_light({.kind = LightKind::POINT,
                                              .position = WorldPoint{} + Vector3{.x = -1.0F, .y = 2.2F, .z = -5.0F},
                                              .direction = {.y = -1.0F},
                                              .axis = {.x = 1.0F},
                                              .intensity = 4.0F,
                                              .ies_profile = profile}));
        }
    }

    [[nodiscard]] auto model_of(std::uint32_t instance_slot) const -> ShadingModel
    {
        const MaterialDescription& description = materials_by_slot.at(material_of_instance.at(instance_slot));
        const bool extended = description.clearcoat.factor > 0.0F ||
                              std::max({description.sheen.color.x, description.sheen.color.y, description.sheen.color.z}) > 0.0F ||
                              description.anisotropy.strength > 0.0F || description.iridescence.factor > 0.0F;
        return description.shading_model == ShadingModel::STANDARD && extended ? ShadingModel::EXTENDED : description.shading_model;
    }
};

TEST_P(LightingTest, EveryPixelIsShadedAsTheCpuShadesItsGbuffer)
{
    constexpr Extent EXTENT{.width = 320, .height = 180, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& world = renderer.scene();
    ShadingScene scene{};
    scene.build(world);
    const ViewHandle view = renderer.add_view(lit_view({.x = 0.3F, .y = 3.0F, .z = 4.0F}, {.y = 0.6F, .z = -4.0F}, EXTENT));
    LitRunner runner{*m_device, EXTENT};
    const LitReadback readback = runner.run(renderer, view);
    const ViewGeometry geometry{renderer.view_constants(view)};
    const GpuView& constants = renderer.view_constants(view);
    const std::vector<std::pair<double, double>> table = readback.dfg_table();
    const auto lookup = [&table](double n_dot_v, double roughness) { return shading::dfg_lookup(table, n_dot_v, roughness); };
    std::map<std::uint32_t, GpuLight> lights{};
    for (const LightHandle light : scene.lights)
    {
        lights[world.slot(light)] = world.light_record(light, {});
    }
    const std::map<std::uint32_t, std::span<const float>> profiles{{world.slot(scene.profile), world.ies_table(scene.profile)}};

    std::size_t checked = 0;
    std::size_t within_percent = 0;
    std::size_t lit_by_clusters = 0;
    double largest = 0.0;
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const std::size_t pixel = readback.pixel(x, y);
            const std::uint32_t instance = readback.visibility[pixel * 2];
            const Double3 gpu{.x = readback.color[pixel * 4], .y = readback.color[pixel * 4 + 1], .z = readback.color[pixel * 4 + 2]};
            Double3 expected{};
            Double3 clustered{};
            if (instance == 0)
            {
                expected = {.x = constants.background[0], .y = constants.background[1], .z = constants.background[2]};
            }
            else if (scene.model_of(instance - 1) == ShadingModel::UNLIT)
            {
                expected = Double3{.x = readback.base_color[pixel * 4] / 255.0, .y = readback.base_color[pixel * 4 + 1] / 255.0, .z = readback.base_color[pixel * 4 + 2] / 255.0} +
                           Double3{.x = readback.emissive[pixel * 4], .y = readback.emissive[pixel * 4 + 1], .z = readback.emissive[pixel * 4 + 2]};
            }
            else
            {
                const Double3 position = geometry.pixel_point(x, y, readback.depth[pixel]);
                const Double3 normal = shading::normalized({.x = readback.normal[pixel * 4], .y = readback.normal[pixel * 4 + 1], .z = readback.normal[pixel * 4 + 2]});
                const Double3 view_direction = shading::normalized(geometry.camera - position);
                const shading::Surface surface{.base_color = {.x = readback.base_color[pixel * 4] / 255.0, .y = readback.base_color[pixel * 4 + 1] / 255.0,
                                                              .z = readback.base_color[pixel * 4 + 2] / 255.0},
                                               .metallic = readback.base_color[pixel * 4 + 3] / 255.0,
                                               .perceptual_roughness = readback.normal[pixel * 4 + 3],
                                               .dielectric_f0 = {.x = readback.specular[pixel * 4], .y = readback.specular[pixel * 4 + 1], .z = readback.specular[pixel * 4 + 2]},
                                               .dielectric_f90 = readback.specular[pixel * 4 + 3]};
                const double n_dot_v = std::max(shading::dot(normal, view_direction), RENDERER_MINIMUM_COSINE);
                const CpuLobes lobes = cpu_lobes(surface, lookup(n_dot_v, surface.perceptual_roughness), n_dot_v);
                const double occlusion = readback.emissive[pixel * 4 + 3];
                expected = multiply(to_double3(constants.ambient), lobes.diffuse_color + lobes.specular_albedo) * occlusion;
                const double depth = shading::dot(position - geometry.camera, geometry.forward);
                for (const std::uint32_t list : {CLUSTER_COUNT, geometry.cluster(x, y, depth)})
                {
                    for (const std::uint32_t slot : cluster_list(readback, list))
                    {
                        const Double3 radiance = cpu_light_radiance(lights.at(slot), position, normal, view_direction, lobes, profiles);
                        expected = expected + radiance;
                        clustered = list == CLUSTER_COUNT ? clustered : clustered + radiance;
                    }
                }
                expected = expected + Double3{.x = readback.emissive[pixel * 4], .y = readback.emissive[pixel * 4 + 1], .z = readback.emissive[pixel * 4 + 2]};
                lit_by_clusters += clustered.x + clustered.y + clustered.z > 0.2 * (expected.x + expected.y + expected.z) ? 1U : 0U;
            }
            for (const auto& [gpu_value, cpu_value] : {std::pair{gpu.x, expected.x}, std::pair{gpu.y, expected.y}, std::pair{gpu.z, expected.z}})
            {
                const double error = std::abs(gpu_value - cpu_value) / std::max(cpu_value, 0.05);
                largest = std::max(largest, error);
                within_percent += error <= 0.01 ? 1U : 0U;
                ++checked;
                // Half precision of the color (2^-11) and float arithmetic (positions from depth, highlights of α = 0.002): 0.1 %
                // at most on both GPUs (measured).
                EXPECT_LE(error, 0.005) << "pixel " << x << ", " << y << ": GPU " << gpu_value << ", CPU " << cpu_value;
            }
        }
    }
    const double share = static_cast<double>(within_percent) / static_cast<double>(checked);
    std::println("shading: {} values, {:.4f} % within 1 % of the CPU, largest relative difference {:.4f}; {} pixels a fifth lit by "
                 "their clusters' lights",
                 checked, 100.0 * share, largest, lit_by_clusters);
    EXPECT_GE(share, 0.999);
    // The check means something only where the cluster lights matter: pixels getting a fifth of their light from them (1561 of the
    // 57 600 on both GPUs: the lamps light the spheres' sides and the floor around them).
    EXPECT_GE(lit_by_clusters, 1000U);
}

TEST_P(LightingTest, AWhiteFurnaceReflectsWhatItReceives)
{
    // White dielectrics and white metals of every roughness under a uniform radiance of 1 and no light: with the multiple-scattering
    // compensation and the diffuse lobe scaled by the specular albedo's complement, each reflects exactly 1.
    constexpr Extent EXTENT{.width = 320, .height = 180, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    ShadingScene scene{};
    scene.build(renderer.scene(), false, true);
    ViewDescription description = lit_view({.x = 0.3F, .y = 3.0F, .z = 4.0F}, {.y = 0.6F, .z = -4.0F}, EXTENT);
    description.ambient = {.x = 1.0F, .y = 1.0F, .z = 1.0F};
    description.background = {};
    const ViewHandle view = renderer.add_view(description);
    LitRunner runner{*m_device, EXTENT};
    const LitReadback readback = runner.run(renderer, view);
    std::size_t surfaces = 0;
    double largest = 0.0;
    for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
    {
        if (readback.visibility[pixel * 2] == 0)
        {
            continue;
        }
        ++surfaces;
        for (std::uint32_t channel = 0; channel < 3; ++channel)
        {
            const double error = std::abs(readback.color[pixel * 4 + channel] - 1.0);
            largest = std::max(largest, error);
            ASSERT_LE(error, 2e-3) << "pixel " << pixel << " channel " << channel << ": " << readback.color[pixel * 4 + channel];
        }
    }
    EXPECT_GT(surfaces, 20000U);
    std::println("white furnace: {} pixels, largest difference from 1: {:.2e}", surfaces, largest);
}

TEST_P(LightingTest, AreaLightsFarAwayShineAsPointLightsOfTheSameIntensity)
{
    // A white rough floor lit from 20 m above by each area light, then by a point light of the intensity the area light has
    // toward the floor (nits × the area it shows): near the point below, the two pictures agree.
    constexpr Extent EXTENT{.width = 160, .height = 90, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& world = renderer.scene();
    const MeshData plane = plane_mesh(60.0F, 4);
    const MeshHandle mesh = world.add_mesh({.vertices = plane.vertices, .indices = plane.indices});
    (void)world.add_instance({.mesh = mesh, .material = world.add_material({.base_color = {.x = 1, .y = 1, .z = 1, .w = 1}, .roughness = 1.0F})});
    ViewDescription description = lit_view({.x = 0.0F, .y = 4.0F, .z = 3.0F}, {}, EXTENT);
    description.ambient = {};
    const ViewHandle view = renderer.add_view(description);
    LitRunner runner{*m_device, EXTENT};
    (void)runner.run(renderer, view, 1);
    const ViewGeometry geometry{renderer.view_constants(view)};
    const WorldPoint above = WorldPoint{} + Vector3{.y = 20.0F};
    constexpr float NITS = 1000.0F;
    struct Case
    {
        std::string_view name{};
        LightDescription area{};
        float intensity{0.0F};
    };
    const std::array cases{
        Case{.name = "tube", .area = {.kind = LightKind::TUBE, .position = above, .axis = {.x = 1.0F}, .intensity = NITS, .range = 100.0F, .radius = 0.02F, .length = 0.6F},
             .intensity = NITS * 2.0F * 0.02F * 0.6F},
        Case{.name = "rectangle", .area = {.kind = LightKind::RECTANGLE, .position = above, .direction = {.y = -1.0F}, .axis = {.x = 1.0F}, .intensity = NITS, .range = 100.0F,
                                           .width = 0.5F, .height = 0.4F},
             .intensity = NITS * 0.5F * 0.4F},
        Case{.name = "disk", .area = {.kind = LightKind::DISK, .position = above, .direction = {.y = -1.0F}, .axis = {.x = 1.0F}, .intensity = NITS, .range = 100.0F, .radius = 0.25F},
             .intensity = NITS * static_cast<float>(shading::PI) * 0.25F * 0.25F},
        Case{.name = "sphere", .area = {.kind = LightKind::POINT, .position = above, .intensity = 200.0F, .range = 100.0F, .radius = 0.25F}, .intensity = 200.0F},
    };
    for (const Case& light_case : cases)
    {
        const LightHandle area = world.add_light(light_case.area);
        const LitReadback lit_by_area = runner.run(renderer, view);
        world.remove_light(area);
        const LightHandle point = world.add_light({.kind = LightKind::POINT, .position = above, .intensity = light_case.intensity, .range = 100.0F});
        const LitReadback lit_by_point = runner.run(renderer, view);
        world.remove_light(point);
        std::size_t compared = 0;
        double largest = 0.0;
        for (std::uint32_t y = 0; y < EXTENT.height; ++y)
        {
            for (std::uint32_t x = 0; x < EXTENT.width; ++x)
            {
                const std::size_t pixel = lit_by_point.pixel(x, y);
                const Double3 point_on_floor = geometry.pixel_point(x, y, lit_by_point.depth[pixel]);
                if (lit_by_point.visibility[pixel * 2] == 0 || std::hypot(point_on_floor.x, point_on_floor.z) > 1.5)
                {
                    continue; // within 1.5 m of the point below: emitted cosines above 0.997
                }
                ++compared;
                for (std::uint32_t channel = 0; channel < 3; ++channel)
                {
                    const double reference = lit_by_point.color[pixel * 4 + channel];
                    const double error = std::abs(lit_by_area.color[pixel * 4 + channel] - reference) / reference;
                    largest = std::max(largest, error);
                    EXPECT_LE(error, 0.01) << light_case.name << ": pixel " << x << ", " << y;
                }
            }
        }
        EXPECT_GT(compared, 200U) << light_case.name;
        std::println("{}: {} pixels, largest relative difference from the point light {:.4f}", light_case.name, compared, largest);
    }
}

TEST_P(LightingTest, TilesAreListedForEveryShadingModelTheirPixelsUse)
{
    constexpr Extent EXTENT{.width = 300, .height = 170, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    ShadingScene scene{};
    scene.build(renderer.scene(), true, false, true);
    const ViewHandle view = renderer.add_view(lit_view({.x = 0.3F, .y = 3.0F, .z = 4.0F}, {.y = 0.6F, .z = -4.0F}, EXTENT));
    LitRunner runner{*m_device, EXTENT};
    const LitReadback readback = runner.run(renderer, view);
    const std::uint32_t columns = (EXTENT.width + RENDERER_IMAGE_WORKGROUP - 1) / RENDERER_IMAGE_WORKGROUP;
    const std::uint32_t rows = (EXTENT.height + RENDERER_IMAGE_WORKGROUP - 1) / RENDERER_IMAGE_WORKGROUP;
    const std::uint32_t tile_count = columns * rows;
    std::array<std::set<std::uint32_t>, RENDERER_SHADING_MODELS> expected{};
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const std::uint32_t instance = readback.visibility[readback.pixel(x, y) * 2];
            const ShadingModel model = instance == 0 ? ShadingModel::BACKGROUND : scene.model_of(instance - 1);
            expected[std::to_underlying(model)].insert(x / RENDERER_IMAGE_WORKGROUP | (y / RENDERER_IMAGE_WORKGROUP) << 16U);
        }
    }
    const ViewCounters counters = renderer.counters(view, runner.frame()).value();
    for (std::uint32_t model = 0; model < RENDERER_SHADING_MODELS; ++model)
    {
        const std::uint32_t count = readback.tiles[model * 3];
        EXPECT_EQ(readback.tiles[model * 3 + 1], 1U);
        EXPECT_EQ(readback.tiles[model * 3 + 2], 1U);
        EXPECT_EQ(count, expected[model].size()) << to_string(static_cast<ShadingModel>(model));
        EXPECT_EQ(counters.tiles[model], expected[model].size());
        const std::span<const std::uint32_t> listed = std::span{readback.tiles}.subspan(RENDERER_TILE_HEADER_WORDS + model * tile_count, count);
        EXPECT_EQ(std::set<std::uint32_t>(listed.begin(), listed.end()), expected[model]) << to_string(static_cast<ShadingModel>(model));
        EXPECT_FALSE(expected[model].empty()) << "the scene uses every shading model";
    }
}

/// A texture the tests own: an image of RGBA8 texels uploaded once, its view and a sampler.
struct TestTexture
{
    std::unique_ptr<Image> image{};
    std::unique_ptr<ImageView> view{};
    std::unique_ptr<Sampler> sampler{};

    [[nodiscard]] auto material_texture(TextureTransform transform = {}) const -> MaterialTexture
    {
        return {.image = view->sampled_index(), .sampler = sampler->bindless_index(), .transform = transform};
    }
};

/// Two colors in a checker of @p size × @p size texels (the first at texel 0, 0).
auto
checker_texels(std::uint32_t size,
               std::array<std::uint8_t, 4> first,
               std::array<std::uint8_t, 4> second) -> std::vector<std::byte>
{
    std::vector<std::byte> texels(std::size_t{size} * size * 4);
    for (std::uint32_t y = 0; y < size; ++y)
    {
        for (std::uint32_t x = 0; x < size; ++x)
        {
            const std::array<std::uint8_t, 4>& color = (x + y) % 2 == 0 ? first : second;
            for (std::uint32_t channel = 0; channel < 4; ++channel)
            {
                texels[(std::size_t{y} * size + x) * 4 + channel] = static_cast<std::byte>(color[channel]);
            }
        }
    }
    return texels;
}

/// Where the ray through pixel (x, y) meets the plane z = @p plane_z (the tests' planes face the camera along z).
auto
pixel_ray_at(const ViewGeometry& geometry,
             std::uint32_t x,
             std::uint32_t y,
             double plane_z) -> Double3
{
    const double device_x = (x + 0.5) / geometry.width * 2.0 - 1.0;
    const double device_y = (y + 0.5) / geometry.height * 2.0 - 1.0;
    const Double3 near_point = geometry.unproject(device_x, device_y, 1.0);
    const Double3 direction = geometry.unproject(device_x, device_y, 0.5) - near_point;
    return near_point + direction * ((plane_z - near_point.z) / direction.z);
}

TEST_P(LightingTest, MaskedMaterialsCutHolesDoubleSidedOnesShowTheirBacksAndTexturesFollowTheirTransforms)
{
    constexpr Extent EXTENT{.width = 320, .height = 180, .depth = 1};
    constexpr std::uint32_t CHECKER = 8;
    const auto texture = [this](std::span<const std::byte> texels, std::uint32_t size, Format format, std::string_view name)
    {
        TestTexture made{};
        made.image = m_device->create_image({.format = format, .extent = {.width = size, .height = size, .depth = 1},
                                             .usage = ImageUsage::SAMPLED | ImageUsage::TRANSFER_DESTINATION, .debug_name = name});
        made.view = m_device->create_image_view({.image = made.image->handle(), .debug_name = name});
        made.sampler = m_device->create_sampler({.magnification_filter = Filter::NEAREST, .minification_filter = Filter::NEAREST,
                                                 .mipmap_mode = SamplerMipmapMode::NEAREST});
        Uploader uploader{*m_device, texels.size() + 4096, 1};
        uploader.begin_frame(0);
        run([&](GraphicsRecorder& recorder) { uploader.upload_image(recorder, *made.image, texels, ResourceState::UNDEFINED, ResourceState::SHADER_SAMPLED_READ); });
        return made;
    };
    // An alpha checker (opaque white and transparent texels) and a color checker (red and blue: exact in sRGB).
    const std::vector<std::byte> alpha_texels = checker_texels(CHECKER, {255, 255, 255, 255}, {255, 255, 255, 0});
    const std::vector<std::byte> color_texels = checker_texels(4, {255, 0, 0, 255}, {0, 0, 255, 255});
    const TestTexture alpha_checker = texture(alpha_texels, CHECKER, Format::R8G8B8A8_SRGB, "test: alpha checker");
    const TestTexture color_checker = texture(color_texels, 4, Format::R8G8B8A8_SRGB, "test: color checker");

    Renderer renderer{*m_device, renderer_description(1)};
    Scene& world = renderer.scene();
    const MeshData plane = plane_mesh(2.0F, 1);
    const MeshData small_plane = plane_mesh(0.4F, 1);
    const MeshData cube = cube_mesh();
    const MeshHandle plane_mesh_handle = world.add_mesh({.vertices = plane.vertices, .indices = plane.indices});
    const MeshHandle small_plane_handle = world.add_mesh({.vertices = small_plane.vertices, .indices = small_plane.indices});
    const MeshHandle cube_handle = world.add_mesh({.vertices = cube.vertices, .indices = cube.indices});
    // Planes made in the xz plane facing +y, turned to face +z (local z becomes world −y) or −z (away from the camera).
    const Quaternion toward_camera{.x = std::numbers::sqrt2_v<float> / 2.0F, .w = std::numbers::sqrt2_v<float> / 2.0F};
    const Quaternion away{.x = -std::numbers::sqrt2_v<float> / 2.0F, .w = std::numbers::sqrt2_v<float> / 2.0F};

    MaterialDescription masked{.alpha_mode = AlphaMode::MASK, .alpha_cutoff = 0.5F};
    masked.textures[std::to_underlying(TextureSlot::BASE_COLOR)] = alpha_checker.material_texture();
    constexpr TextureTransform TRANSFORM{.offset = {.x = 0.1F, .y = 0.3F}, .rotation = 0.5F, .scale = {.x = 2.0F, .y = 1.5F}};
    MaterialDescription transformed{};
    transformed.textures[std::to_underlying(TextureSlot::BASE_COLOR)] = color_checker.material_texture(TRANSFORM);
    const InstanceHandle masked_plane = world.add_instance(
        {.mesh = plane_mesh_handle, .material = world.add_material(masked), .transform = {.translation = WorldPoint{} + Vector3{.x = -1.2F, .y = 1.0F}, .rotation = toward_camera}});
    const InstanceHandle transformed_plane = world.add_instance(
        {.mesh = plane_mesh_handle, .material = world.add_material(transformed), .transform = {.translation = WorldPoint{} + Vector3{.x = 1.2F, .y = 1.0F}, .rotation = toward_camera}});
    const InstanceHandle wall = world.add_instance({.mesh = cube_handle,
                                                    .material = world.add_material({.base_color = {.x = 0.2F, .y = 0.6F, .z = 0.3F, .w = 1.0F}}),
                                                    .transform = {.translation = WorldPoint{} + Vector3{.y = 1.0F, .z = -1.1F}, .scale = {.x = 12.0F, .y = 8.0F, .z = 0.2F}}});
    const InstanceHandle single_back = world.add_instance({.mesh = small_plane_handle,
                                                           .material = world.add_material({.base_color = {.x = 0.9F, .y = 0.9F, .z = 0.2F, .w = 1.0F}}),
                                                           .transform = {.translation = WorldPoint{} + Vector3{.x = -1.2F, .y = 2.2F, .z = 0.5F}, .rotation = away}});
    const InstanceHandle double_back = world.add_instance({.mesh = small_plane_handle,
                                                           .material = world.add_material({.base_color = {.x = 0.9F, .y = 0.9F, .z = 0.2F, .w = 1.0F}, .double_sided = true}),
                                                           .transform = {.translation = WorldPoint{} + Vector3{.x = 1.2F, .y = 2.2F, .z = 0.5F}, .rotation = away}});
    const ViewHandle view = renderer.add_view(lit_view({.y = 1.0F, .z = 3.0F}, {.y = 1.0F}, EXTENT));
    LitRunner runner{*m_device, EXTENT};
    const LitReadback readback = runner.run(renderer, view);
    const ViewGeometry geometry{renderer.view_constants(view)};
    const ViewCounters counters = renderer.counters(view, runner.frame()).value();
    EXPECT_EQ(counters.first_phase_lists[std::to_underlying(AlphaMode::MASK) * 2] + counters.second_phase_lists[2], 1U) << "the masked plane: masked list";
    EXPECT_EQ(counters.first_phase_lists[1] + counters.second_phase_lists[1], 1U) << "the double-sided plane: double-sided list";

    const auto slot_plus_one = [&world](InstanceHandle instance) { return world.slot(instance) + 1; };
    std::size_t holes = 0;
    std::size_t solid = 0;
    std::size_t texels = 0;
    std::size_t backs = 0;
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const std::size_t pixel = readback.pixel(x, y);
            const std::uint32_t shown = readback.visibility[pixel * 2];
            const Double3 at_planes = pixel_ray_at(geometry, x, y, 0.0);
            // The planes' texture coordinates: u along x, v down the plane (local z = −(world y − 1)).
            const double v = (2.0 - at_planes.y) / 2.0;
            if (std::abs(at_planes.x + 1.2) < 1.0 && std::abs(at_planes.y - 1.0) < 1.0)
            {
                const double u = (at_planes.x + 1.2) / 2.0 + 0.5;
                const double texel_u = u * CHECKER;
                const double texel_v = v * CHECKER;
                if (std::min({texel_u - std::floor(texel_u), std::ceil(texel_u) - texel_u, texel_v - std::floor(texel_v), std::ceil(texel_v) - texel_v}) < 0.05)
                {
                    continue; // on a texel boundary
                }
                const bool opaque = (static_cast<std::uint32_t>(texel_u) + static_cast<std::uint32_t>(texel_v)) % 2 == 0;
                EXPECT_EQ(shown, opaque ? slot_plus_one(masked_plane) : slot_plus_one(wall)) << "masked plane, pixel " << x << ", " << y;
                (opaque ? solid : holes) += 1;
            }
            else if (std::abs(at_planes.x - 1.2) < 1.0 && std::abs(at_planes.y - 1.0) < 1.0)
            {
                const double u = (at_planes.x - 1.2) / 2.0 + 0.5;
                const double cosine = std::cos(static_cast<double>(TRANSFORM.rotation));
                const double sine = std::sin(static_cast<double>(TRANSFORM.rotation));
                const double transformed_u = cosine * TRANSFORM.scale.x * u + sine * TRANSFORM.scale.y * v + TRANSFORM.offset.x;
                const double transformed_v = -sine * TRANSFORM.scale.x * u + cosine * TRANSFORM.scale.y * v + TRANSFORM.offset.y;
                const double texel_u = transformed_u * 4.0;
                const double texel_v = transformed_v * 4.0;
                if (std::min({texel_u - std::floor(texel_u), std::ceil(texel_u) - texel_u, texel_v - std::floor(texel_v), std::ceil(texel_v) - texel_v}) < 0.05)
                {
                    continue;
                }
                ASSERT_EQ(shown, slot_plus_one(transformed_plane));
                const auto wrap = [](double coordinate) { return static_cast<std::int64_t>(std::floor(coordinate)) & 3; };
                const bool red = (wrap(texel_u) + wrap(texel_v)) % 2 == 0;
                EXPECT_EQ(readback.base_color[pixel * 4], red ? 255 : 0) << "transformed texture, pixel " << x << ", " << y;
                EXPECT_EQ(readback.base_color[pixel * 4 + 2], red ? 0 : 255) << "transformed texture, pixel " << x << ", " << y;
                ++texels;
            }
            // The small planes facing away: 0.4 m squares at z = 0.5, y = 2.2, x = ±1.2.
            const Double3 at_backs = pixel_ray_at(geometry, x, y, 0.5);
            if (std::abs(at_backs.y - 2.2) < 0.18 && std::abs(std::abs(at_backs.x) - 1.2) < 0.18)
            {
                if (at_backs.x < 0.0)
                {
                    EXPECT_NE(shown, slot_plus_one(single_back)) << "a single-sided plane seen from behind, pixel " << x << ", " << y;
                }
                else
                {
                    EXPECT_EQ(shown, slot_plus_one(double_back)) << "a double-sided plane seen from behind, pixel " << x << ", " << y;
                    EXPECT_GT(readback.normal[pixel * 4 + 2], 0.99F) << "its normal faces the camera, pixel " << x << ", " << y;
                    ++backs;
                }
            }
        }
    }
    EXPECT_GT(holes, 1000U);
    EXPECT_GT(solid, 1000U);
    EXPECT_GT(texels, 2000U);
    EXPECT_GT(backs, 100U);
    std::println("masked: {} hole pixels, {} opaque; {} transformed texels; {} double-sided back pixels", holes, solid, texels, backs);
    expect_reference_picture(readback, "cutouts", GetParam());
}

TEST_P(LightingTest, TheMaterialAndLightPicturesMatchTheirReferences)
{
    constexpr Extent EXTENT{.width = 480, .height = 270, .depth = 1};
    // The material spheres under every punctual kind.
    {
        Renderer renderer{*m_device, renderer_description(1)};
        ShadingScene scene{};
        scene.build(renderer.scene());
        const ViewHandle view = renderer.add_view(lit_view({.x = 0.3F, .y = 3.0F, .z = 4.0F}, {.y = 0.6F, .z = -4.0F}, EXTENT));
        LitRunner runner{*m_device, EXTENT};
        expect_reference_picture(runner.run(renderer, view), "materials", GetParam());
    }
    // Area lights (a tube, a rectangle, a disk, a sphere) and a spot shaped by a photometric profile, in a dark room.
    {
        Renderer renderer{*m_device, renderer_description(1)};
        Scene& world = renderer.scene();
        ShadingScene scene{};
        scene.build(world, false);
        const IesProfileHandle profile = world.add_ies_profile(test_profile());
        (void)world.add_light({.kind = LightKind::TUBE, .position = WorldPoint{} + Vector3{.x = -3.0F, .y = 1.8F, .z = -2.0F}, .axis = {.x = 1.0F},
                               .color = {.x = 1.0F, .y = 0.5F, .z = 0.3F}, .intensity = 400.0F, .radius = 0.03F, .length = 1.2F});
        (void)world.add_light({.kind = LightKind::RECTANGLE, .position = WorldPoint{} + Vector3{.x = 0.0F, .y = 2.6F, .z = -4.2F}, .direction = {.y = -1.0F},
                               .axis = {.x = 1.0F}, .color = {.x = 0.6F, .y = 0.8F, .z = 1.0F}, .intensity = 60.0F, .width = 1.6F, .height = 0.6F});
        (void)world.add_light({.kind = LightKind::DISK, .position = WorldPoint{} + Vector3{.x = 3.0F, .y = 1.6F, .z = -2.5F},
                               .direction = normalized(Vector3{.x = -0.4F, .y = -1.0F, .z = -0.2F}), .color = {.x = 0.5F, .y = 1.0F, .z = 0.5F},
                               .intensity = 120.0F, .radius = 0.25F});
        (void)world.add_light({.kind = LightKind::POINT, .position = WorldPoint{} + Vector3{.x = 1.5F, .y = 0.9F, .z = -1.2F},
                               .color = {.x = 1.0F, .y = 0.9F, .z = 0.6F}, .intensity = 1.5F, .radius = 0.1F});
        (void)world.add_light({.kind = LightKind::SPOT, .position = WorldPoint{} + Vector3{.x = -1.0F, .y = 3.5F, .z = -5.0F}, .direction = {.y = -1.0F},
                               .axis = {.x = 1.0F}, .intensity = 12.0F, .inner_cone_angle = 0.4F, .outer_cone_angle = 0.8F, .ies_profile = profile});
        ViewDescription description = lit_view({.x = 0.3F, .y = 3.0F, .z = 4.0F}, {.y = 0.6F, .z = -4.0F}, EXTENT);
        description.ambient = {.x = 0.02F, .y = 0.02F, .z = 0.025F};
        description.background = {.x = 0.01F, .y = 0.01F, .z = 0.015F};
        const ViewHandle view = renderer.add_view(description);
        LitRunner runner{*m_device, EXTENT};
        expect_reference_picture(runner.run(renderer, view), "lights", GetParam());
    }
}

// ------------------------------------------------------------------------------------ extended materials (render-design.md R12b)

/// gfx/renderer/shading.glsl's ExtendedSurface as the shade pass decodes it from the material extensions.
struct CpuExtendedSurface
{
    double clearcoat{0.0};
    double clearcoat_roughness{0.0};
    Double3 clearcoat_normal{};
    Double3 sheen_color{};
    double sheen_roughness{0.0};
    double anisotropy{0.0};
    Double3 anisotropy_tangent{};
    double iridescence{0.0};
    double iridescence_ior{1.0};
    double iridescence_thickness{0.0};
};

/// The shade pass's extension_direction(): two 12-bit octahedral snorms.
auto
extension_direction(std::uint32_t packed) -> Double3
{
    const auto component = [](std::uint32_t bits) { return std::max(static_cast<double>(static_cast<std::int32_t>(bits << 20U) >> 20) / 2047.0, -1.0); };
    double x = component(packed & 0xFFFU);
    double y = component((packed >> 12U) & 0xFFFU);
    const double z = 1.0 - std::abs(x) - std::abs(y);
    if (z < 0.0)
    {
        const double folded_x = (1.0 - std::abs(y)) * (x >= 0.0 ? 1.0 : -1.0);
        const double folded_y = (1.0 - std::abs(x)) * (y >= 0.0 ? 1.0 : -1.0);
        x = folded_x;
        y = folded_y;
    }
    return shading::normalized({.x = x, .y = y, .z = z});
}

/// load_extended_surface() of the shade pass from the read-back words of a pixel and the film's index (the material's record).
auto
decode_extended_surface(std::span<const std::uint32_t, 4> words,
                        double iridescence_ior) -> CpuExtendedSurface
{
    const auto unorm = [](std::uint32_t word, std::uint32_t byte) { return static_cast<double>((word >> (8U * byte)) & 0xFFU) / 255.0; };
    const auto thickness_bits = static_cast<std::uint16_t>((words[2] >> 24U) | ((words[3] >> 24U) << 8U));
    return {.clearcoat = unorm(words[1], 0),
            .clearcoat_roughness = unorm(words[1], 1),
            .clearcoat_normal = extension_direction(words[2]),
            .sheen_color = {.x = unorm(words[0], 0), .y = unorm(words[0], 1), .z = unorm(words[0], 2)},
            .sheen_roughness = unorm(words[0], 3),
            .anisotropy = unorm(words[1], 2),
            .anisotropy_tangent = extension_direction(words[3]),
            .iridescence = unorm(words[1], 3),
            .iridescence_ior = iridescence_ior,
            .iridescence_thickness = lit_half_to_float(thickness_bits)};
}

/// sheen_albedo_lookup() of gfx/renderer/shading.glsl over the read-back table's blue channel.
auto
cpu_sheen_lookup(const LitReadback& readback,
                 double n_dot_v,
                 double roughness) -> double
{
    const double last = RENDERER_DFG_SIZE - 1.0;
    const double x = std::clamp(n_dot_v, 0.0, 1.0) * last;
    const double y = std::clamp(roughness, 0.0, 1.0) * last;
    const std::uint32_t column = std::min(static_cast<std::uint32_t>(x), RENDERER_DFG_SIZE - 2);
    const std::uint32_t row = std::min(static_cast<std::uint32_t>(y), RENDERER_DFG_SIZE - 2);
    const double s = x - column;
    const double t = y - row;
    const auto entry = [&readback](std::uint32_t c, std::uint32_t r) { return static_cast<double>(readback.dfg[(std::size_t{r} * RENDERER_DFG_SIZE + c) * 4 + 2]); };
    const double top = entry(column, row) + (entry(column + 1, row) - entry(column, row)) * s;
    const double bottom = entry(column, row + 1) + (entry(column + 1, row + 1) - entry(column, row + 1)) * s;
    return top + (bottom - top) * t;
}

/// gfx/renderer/shading.glsl's extended Lobes, per channel in double precision.
struct CpuExtendedLobes
{
    CpuLobes base{};
    double alpha_t{0.0};
    double alpha_b{0.0};
    Double3 tangent{};
    Double3 bitangent{};
    Double3 iridescent_fresnel{};
    double iridescence{0.0};
    double clearcoat{0.0};
    double clearcoat_alpha{0.0};
    Double3 clearcoat_normal{};
    double clearcoat_n_dot_v{0.0};
    double clearcoat_albedo{0.0};
    double clearcoat_attenuation{1.0};
    Double3 sheen_color{};
    double sheen_roughness{0.0};
    double sheen_alpha{0.0};
    double sheen_maximum{0.0};
    double sheen_view_albedo{0.0};
};

auto
mix(Double3 a,
    Double3 b,
    double t) -> Double3
{
    return a + (b - a) * t;
}

/// extended_lobes() of gfx/renderer/shading.glsl.
auto
cpu_extended_lobes(const shading::Surface& surface,
                   const CpuExtendedSurface& extended,
                   std::pair<double, double> dfg,
                   double n_dot_v,
                   Double3 normal,
                   Double3 view,
                   const LitReadback& readback,
                   const std::vector<std::pair<double, double>>& table) -> CpuExtendedLobes
{
    CpuExtendedLobes lobes{};
    CpuLobes& base = lobes.base;
    const Double3 one{.x = 1.0, .y = 1.0, .z = 1.0};
    base.f0 = surface.dielectric_f0 + (surface.base_color - surface.dielectric_f0) * surface.metallic;
    base.f90 = one * (surface.dielectric_f90 + (1.0 - surface.dielectric_f90) * surface.metallic);
    const double sum = dfg.first + dfg.second;
    base.compensation = one + base.f0 * (1.0 / sum - 1.0);
    lobes.iridescence = extended.iridescence;
    lobes.iridescent_fresnel =
        extended.iridescence > 0.0 ? shading::thin_film_fresnel(extended.iridescence_ior, extended.iridescence_thickness, n_dot_v, base.f0) : Double3{};
    base.specular_albedo = multiply(mix(base.f0 * dfg.first + base.f90 * dfg.second, lobes.iridescent_fresnel * sum, extended.iridescence), base.compensation);
    base.diffuse_color = surface.base_color * (1.0 - surface.metallic);
    base.diffuse_color = {.x = base.diffuse_color.x * std::max(1.0 - base.specular_albedo.x, 0.0),
                          .y = base.diffuse_color.y * std::max(1.0 - base.specular_albedo.y, 0.0),
                          .z = base.diffuse_color.z * std::max(1.0 - base.specular_albedo.z, 0.0)};
    base.alpha = shading::alpha_of(surface.perceptual_roughness);
    base.n_dot_v = n_dot_v;
    lobes.alpha_t = shading::anisotropic_alpha(base.alpha, extended.anisotropy);
    lobes.alpha_b = base.alpha;
    lobes.tangent = extended.anisotropy_tangent;
    lobes.bitangent = cross(normal, extended.anisotropy_tangent);
    lobes.clearcoat = extended.clearcoat;
    lobes.clearcoat_alpha = shading::alpha_of(extended.clearcoat_roughness);
    lobes.clearcoat_normal = extended.clearcoat_normal;
    lobes.clearcoat_n_dot_v = std::max(shading::dot(extended.clearcoat_normal, view), RENDERER_MINIMUM_COSINE);
    const auto [coat_a, coat_b] = shading::dfg_lookup(table, lobes.clearcoat_n_dot_v, extended.clearcoat_roughness);
    lobes.clearcoat_albedo = extended.clearcoat * (RENDERER_CLEARCOAT_F0 * coat_a + coat_b);
    lobes.clearcoat_attenuation = 1.0 - lobes.clearcoat_albedo;
    lobes.sheen_color = extended.sheen_color;
    lobes.sheen_roughness = extended.sheen_roughness;
    const double sheen_clamped = std::max(extended.sheen_roughness, RENDERER_MINIMUM_ROUGHNESS);
    lobes.sheen_alpha = sheen_clamped * sheen_clamped;
    lobes.sheen_maximum = std::max({extended.sheen_color.x, extended.sheen_color.y, extended.sheen_color.z});
    lobes.sheen_view_albedo = lobes.sheen_maximum > 0.0 ? cpu_sheen_lookup(readback, n_dot_v, extended.sheen_roughness) : 0.0;
    return lobes;
}

/// The extended shade_lobes() of gfx/renderer/shading.glsl.
auto
cpu_extended_shade_lobes(const CpuExtendedLobes& lobes,
                         const LitReadback& readback,
                         Double3 normal,
                         Double3 view,
                         Double3 diffuse_direction,
                         Double3 diffuse_illuminance,
                         Double3 specular_direction,
                         Double3 specular_illuminance,
                         double specular_alpha,
                         double normalization) -> Double3
{
    const CpuLobes& base = lobes.base;
    const auto scaling = [&](double n_dot_l)
    {
        return lobes.sheen_maximum <= 0.0 ? 1.0
                                          : 1.0 - lobes.sheen_maximum * std::max(lobes.sheen_view_albedo, cpu_sheen_lookup(readback, n_dot_l, lobes.sheen_roughness));
    };
    Double3 radiance{};
    const double diffuse_cosine = shading::dot(normal, diffuse_direction);
    if (diffuse_cosine > 0.0)
    {
        radiance = multiply(base.diffuse_color, diffuse_illuminance) * (diffuse_cosine / shading::PI * scaling(diffuse_cosine));
        if (lobes.sheen_maximum > 0.0)
        {
            const Double3 sheen_half = shading::normalized(view + diffuse_direction);
            const double sheen = shading::sheen_distribution(std::clamp(shading::dot(normal, sheen_half), 0.0, 1.0), lobes.sheen_alpha) *
                                 shading::sheen_visibility(base.n_dot_v, diffuse_cosine) * diffuse_cosine;
            radiance = radiance + multiply(lobes.sheen_color, diffuse_illuminance) * sheen;
        }
    }
    const double n_dot_l = shading::dot(normal, specular_direction);
    const Double3 half = shading::normalized(view + specular_direction);
    const double v_dot_h = std::clamp(shading::dot(view, half), 0.0, 1.0);
    const double widening = specular_alpha - base.alpha;
    if (n_dot_l > 0.0)
    {
        const double n_dot_h = std::clamp(shading::dot(normal, half), 0.0, 1.0);
        double lobe = 0.0;
        if (lobes.alpha_t != lobes.alpha_b)
        {
            const double alpha_t = std::min(lobes.alpha_t + widening, 1.0);
            const double alpha_b = std::min(lobes.alpha_b + widening, 1.0);
            const Double3 view_frame{.x = shading::dot(lobes.tangent, view), .y = shading::dot(lobes.bitangent, view), .z = base.n_dot_v};
            const Double3 light_frame{.x = shading::dot(lobes.tangent, specular_direction), .y = shading::dot(lobes.bitangent, specular_direction), .z = n_dot_l};
            lobe = shading::anisotropic_distribution(shading::dot(lobes.tangent, half), shading::dot(lobes.bitangent, half), n_dot_h, alpha_t, alpha_b) *
                   shading::anisotropic_visibility(view_frame, light_frame, alpha_t, alpha_b) * (lobes.alpha_t * lobes.alpha_b / (alpha_t * alpha_b));
        }
        else
        {
            lobe = shading::ggx_distribution(n_dot_h, specular_alpha) * shading::smith_visibility(base.n_dot_v, n_dot_l, specular_alpha) * normalization;
        }
        const Double3 fresnel = mix(base.f0 + (base.f90 - base.f0) * shading::schlick_weight(v_dot_h), lobes.iridescent_fresnel, lobes.iridescence);
        radiance = radiance + multiply(multiply(fresnel, base.compensation), specular_illuminance) * (lobe * n_dot_l * scaling(n_dot_l));
    }
    radiance = radiance * lobes.clearcoat_attenuation;
    if (lobes.clearcoat > 0.0)
    {
        const double coat_n_dot_l = shading::dot(lobes.clearcoat_normal, specular_direction);
        if (coat_n_dot_l > 0.0)
        {
            const double coat_alpha = std::clamp(lobes.clearcoat_alpha + widening, 0.0, 1.0);
            const double ratio = lobes.clearcoat_alpha / coat_alpha;
            const double coat_n_dot_h = std::clamp(shading::dot(lobes.clearcoat_normal, half), 0.0, 1.0);
            radiance = radiance + specular_illuminance * (lobes.clearcoat * shading::ggx_distribution(coat_n_dot_h, coat_alpha) *
                                                          shading::smith_visibility(lobes.clearcoat_n_dot_v, coat_n_dot_l, coat_alpha) *
                                                          shading::clearcoat_fresnel(v_dot_h) * coat_n_dot_l * ratio * ratio);
        }
    }
    return radiance;
}

/// Spheres of every extension (and their combinations) over a floor, lit by directional lights (one with a disk), points (one
/// with a radius) and a spot.
struct ExtendedScene
{
    std::array<MeshData, 2> data{sphere_mesh(48, 24), plane_mesh(40.0F, 8)};
    std::map<std::uint32_t, MaterialHandle> material_of_instance{};
    std::vector<LightHandle> lights{};
    std::vector<MaterialHandle> extended{};
    InstanceHandle first_sphere{};

    void build(Scene& scene,
               bool with_lights = true,
               bool white = false)
    {
        const MeshHandle sphere = scene.add_mesh({.vertices = data[0].vertices, .indices = data[0].indices});
        const MeshHandle plane = scene.add_mesh({.vertices = data[1].vertices, .indices = data[1].indices});
        const auto place = [&](MeshHandle mesh, MaterialHandle material, Vector3 position, float scale)
        {
            const InstanceHandle instance =
                scene.add_instance({.mesh = mesh, .material = material, .transform = {.translation = WorldPoint{} + position, .scale = {.x = scale, .y = scale, .z = scale}}});
            material_of_instance[scene.slot(instance)] = material;
            return instance;
        };
        const Vector4 floor_color = white ? Vector4{.x = 1, .y = 1, .z = 1, .w = 1} : Vector4{.x = 0.5F, .y = 0.5F, .z = 0.48F, .w = 1};
        place(plane, scene.add_material({.base_color = floor_color, .roughness = 0.8F}), {}, 1.0F);
        const auto color = [white](float r, float g, float b) { return white ? Vector4{.x = 1, .y = 1, .z = 1, .w = 1} : Vector4{.x = r, .y = g, .z = b, .w = 1}; };
        std::vector<MaterialDescription> descriptions(10);
        // Row 0: coats, sheens.
        descriptions[0] = {.base_color = color(0.7F, 0.08F, 0.06F), .roughness = 0.6F};
        descriptions[0].clearcoat = {.factor = 1.0F, .roughness = 0.04F};
        if (!white)
        {
            descriptions[0].emissive = {.x = 0.3F, .y = 0.08F, .z = 0.02F}; // under the coat (its attenuation)
        }
        descriptions[1] = {.base_color = color(0.95F, 0.7F, 0.3F), .metallic = 1.0F, .roughness = 0.45F};
        descriptions[1].clearcoat = {.factor = 0.7F, .roughness = 0.35F};
        descriptions[2] = {.base_color = color(0.05F, 0.08F, 0.3F), .roughness = 0.7F};
        descriptions[2].sheen = {.color = {.x = 0.9F, .y = 0.35F, .z = 0.55F}, .roughness = 0.4F};
        descriptions[3] = {.base_color = color(0.3F, 0.3F, 0.3F), .roughness = 0.9F};
        descriptions[3].sheen = {.color = {.x = 1.0F, .y = 1.0F, .z = 1.0F}, .roughness = 1.0F};
        descriptions[4] = {.base_color = color(0.2F, 0.6F, 0.25F), .roughness = 0.5F};
        descriptions[4].sheen = {.color = {.x = 0.6F, .y = 0.9F, .z = 0.4F}, .roughness = 0.1F};
        // Row 1: anisotropy, iridescence, everything.
        descriptions[5] = {.base_color = color(0.9F, 0.9F, 0.92F), .metallic = 1.0F, .roughness = 0.3F};
        descriptions[5].anisotropy = {.strength = 0.85F};
        descriptions[6] = {.base_color = color(0.6F, 0.2F, 0.7F), .roughness = 0.45F};
        descriptions[6].anisotropy = {.strength = 0.5F, .rotation = 1.0F};
        descriptions[7] = {.base_color = color(0.04F, 0.04F, 0.05F), .roughness = 0.15F};
        descriptions[7].iridescence = {.factor = 1.0F, .ior = 1.3F, .thickness_maximum = 420.0F};
        descriptions[8] = {.base_color = color(0.95F, 0.95F, 0.95F), .metallic = 1.0F, .roughness = 0.25F};
        descriptions[8].iridescence = {.factor = 0.7F, .ior = 1.8F, .thickness_maximum = 300.0F};
        descriptions[9] = {.base_color = color(0.3F, 0.15F, 0.6F), .metallic = 0.5F, .roughness = 0.4F};
        descriptions[9].clearcoat = {.factor = 0.8F, .roughness = 0.1F};
        descriptions[9].sheen = {.color = {.x = 0.4F, .y = 0.4F, .z = 0.9F}, .roughness = 0.5F};
        descriptions[9].anisotropy = {.strength = 0.6F, .rotation = 0.4F};
        descriptions[9].iridescence = {.factor = 0.5F, .ior = 1.5F, .thickness_maximum = 350.0F};
        for (std::uint32_t index = 0; index < descriptions.size(); ++index)
        {
            const MaterialHandle material = scene.add_material(descriptions[index]);
            extended.push_back(material);
            const std::uint32_t row = index / 5;
            const std::uint32_t column = index % 5;
            const InstanceHandle instance = place(sphere, material, {.x = -4.0F + 2.0F * static_cast<float>(column), .y = 0.6F, .z = -3.0F - 2.5F * static_cast<float>(row)}, 1.1F);
            first_sphere = index == 0 ? instance : first_sphere;
        }
        if (with_lights)
        {
            lights.push_back(scene.add_light({.kind = LightKind::DIRECTIONAL, .direction = normalized(Vector3{.x = 0.3F, .y = -0.8F, .z = -0.5F}), .intensity = 3.0F}));
            lights.push_back(scene.add_light({.kind = LightKind::DIRECTIONAL,
                                              .direction = normalized(Vector3{.x = -0.5F, .y = -0.6F, .z = -0.4F}),
                                              .color = {.x = 0.6F, .y = 0.7F, .z = 1.0F},
                                              .intensity = 0.8F,
                                              .radius = 0.03F}));
            lights.push_back(scene.add_light({.kind = LightKind::POINT, .position = WorldPoint{} + Vector3{.x = -2.0F, .y = 1.5F, .z = -2.0F}, .intensity = 2.0F}));
            lights.push_back(scene.add_light({.kind = LightKind::POINT,
                                              .position = WorldPoint{} + Vector3{.x = 2.5F, .y = 1.2F, .z = -2.5F},
                                              .color = {.x = 1.0F, .y = 0.6F, .z = 0.3F},
                                              .intensity = 2.5F,
                                              .radius = 0.15F}));
            lights.push_back(scene.add_light({.kind = LightKind::SPOT,
                                              .position = WorldPoint{} + Vector3{.x = 0.0F, .y = 3.0F, .z = -4.0F},
                                              .direction = normalized(Vector3{.x = 0.2F, .y = -1.0F, .z = 0.1F}),
                                              .color = {.x = 0.5F, .y = 1.0F, .z = 0.6F},
                                              .intensity = 6.0F,
                                              .inner_cone_angle = 0.3F,
                                              .outer_cone_angle = 0.6F}));
        }
    }

    [[nodiscard]] auto is_extended(const Scene& scene,
                                   std::uint32_t instance_slot) const -> bool
    {
        const GpuMaterial record = scene.material_record(material_of_instance.at(instance_slot));
        return read_gpu_field(std::as_bytes(std::span{&record, 1}), 0, records::MATERIAL.field("shading_model")) == std::to_underlying(ShadingModel::EXTENDED);
    }
};

class ExtendedMaterialTest : public RendererGpuTest
{
};

INSTANTIATE_TEST_SUITE_P(Gpu,
                         ExtendedMaterialTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

TEST_P(ExtendedMaterialTest, EveryExtendedPixelIsShadedAsTheCpuShadesItsGbuffer)
{
    constexpr Extent EXTENT{.width = 320, .height = 180, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& world = renderer.scene();
    ExtendedScene scene{};
    scene.build(world);
    const ViewHandle view = renderer.add_view(lit_view({.x = 0.3F, .y = 3.0F, .z = 4.0F}, {.y = 0.6F, .z = -4.0F}, EXTENT));
    LitRunner runner{*m_device, EXTENT};
    const LitReadback readback = runner.run(renderer, view);
    ASSERT_EQ(readback.extension.size(), std::size_t{EXTENT.width} * EXTENT.height * 4) << "a scene with extended materials has the extension target";
    const ViewGeometry geometry{renderer.view_constants(view)};
    const GpuView& constants = renderer.view_constants(view);
    const std::vector<std::pair<double, double>> table = readback.dfg_table();
    const auto lookup = [&table](double n_dot_v, double roughness) { return shading::dfg_lookup(table, n_dot_v, roughness); };
    std::map<std::uint32_t, GpuLight> lights{};
    for (const LightHandle light : scene.lights)
    {
        lights[world.slot(light)] = world.light_record(light, {});
    }
    const std::map<std::uint32_t, std::span<const float>> profiles{};

    std::size_t checked = 0;
    std::size_t within_percent = 0;
    std::size_t extended_pixels = 0;
    std::array<std::size_t, 4> seen{}; // pixels where each of clearcoat, sheen, anisotropy, iridescence is non-zero
    double largest = 0.0;
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const std::size_t pixel = readback.pixel(x, y);
            const std::uint32_t instance = readback.visibility[pixel * 2];
            if (instance == 0 || !scene.is_extended(world, instance - 1))
            {
                continue;
            }
            ++extended_pixels;
            const GpuMaterial record = world.material_record(scene.material_of_instance.at(instance - 1));
            const CpuExtendedSurface extended = decode_extended_surface(std::span<const std::uint32_t, 4>{readback.extension.data() + pixel * 4, 4},
                                                                        record.extension.iridescence_ior);
            seen[0] += extended.clearcoat > 0.0 ? 1U : 0U;
            seen[1] += std::max({extended.sheen_color.x, extended.sheen_color.y, extended.sheen_color.z}) > 0.0 ? 1U : 0U;
            seen[2] += extended.anisotropy > 0.0 ? 1U : 0U;
            seen[3] += extended.iridescence > 0.0 ? 1U : 0U;
            const Double3 gpu{.x = readback.color[pixel * 4], .y = readback.color[pixel * 4 + 1], .z = readback.color[pixel * 4 + 2]};
            const Double3 position = geometry.pixel_point(x, y, readback.depth[pixel]);
            const Double3 normal = shading::normalized({.x = readback.normal[pixel * 4], .y = readback.normal[pixel * 4 + 1], .z = readback.normal[pixel * 4 + 2]});
            const Double3 view_direction = shading::normalized(geometry.camera - position);
            const shading::Surface surface{.base_color = {.x = readback.base_color[pixel * 4] / 255.0, .y = readback.base_color[pixel * 4 + 1] / 255.0,
                                                          .z = readback.base_color[pixel * 4 + 2] / 255.0},
                                           .metallic = readback.base_color[pixel * 4 + 3] / 255.0,
                                           .perceptual_roughness = readback.normal[pixel * 4 + 3],
                                           .dielectric_f0 = {.x = readback.specular[pixel * 4], .y = readback.specular[pixel * 4 + 1], .z = readback.specular[pixel * 4 + 2]},
                                           .dielectric_f90 = readback.specular[pixel * 4 + 3]};
            const double n_dot_v = std::max(shading::dot(normal, view_direction), RENDERER_MINIMUM_COSINE);
            const CpuExtendedLobes lobes =
                cpu_extended_lobes(surface, extended, lookup(n_dot_v, surface.perceptual_roughness), n_dot_v, normal, view_direction, readback, table);
            // The ambient: the base's albedo under what the sheen leaves, the sheen's albedo, all under the coat, the coat's albedo.
            const Double3 ambient = to_double3(constants.ambient) * readback.emissive[pixel * 4 + 3];
            const double view_scaling = 1.0 - lobes.sheen_maximum * lobes.sheen_view_albedo;
            const double coat_albedo = lobes.clearcoat_albedo;
            Double3 expected = multiply(ambient, lobes.base.diffuse_color + lobes.base.specular_albedo) * view_scaling +
                               multiply(lobes.sheen_color, ambient) * lobes.sheen_view_albedo;
            expected = expected * lobes.clearcoat_attenuation + ambient * coat_albedo;
            const double depth = shading::dot(position - geometry.camera, geometry.forward);
            for (const std::uint32_t list : {CLUSTER_COUNT, geometry.cluster(x, y, depth)})
            {
                for (const std::uint32_t slot : cluster_list(readback, list))
                {
                    expected = expected + cpu_light_radiance_with(lights.at(slot), position, normal, view_direction, lobes.base.alpha, profiles,
                                                                  [&](Double3 diffuse_direction, Double3 diffuse_illuminance, Double3 specular_direction,
                                                                      Double3 specular_illuminance, double specular_alpha, double normalization)
                                                                  {
                                                                      return cpu_extended_shade_lobes(lobes, readback, normal, view_direction, diffuse_direction,
                                                                                                      diffuse_illuminance, specular_direction, specular_illuminance,
                                                                                                      specular_alpha, normalization);
                                                                  });
                }
            }
            expected = expected + Double3{.x = readback.emissive[pixel * 4], .y = readback.emissive[pixel * 4 + 1], .z = readback.emissive[pixel * 4 + 2]} *
                                      lobes.clearcoat_attenuation;
            for (const auto& [gpu_value, cpu_value] : {std::pair{gpu.x, expected.x}, std::pair{gpu.y, expected.y}, std::pair{gpu.z, expected.z}})
            {
                const double error = std::abs(gpu_value - cpu_value) / std::max(cpu_value, 0.05);
                largest = std::max(largest, error);
                within_percent += error <= 0.01 ? 1U : 0U;
                ++checked;
                EXPECT_LE(error, 0.01) << "pixel " << x << ", " << y << ": GPU " << gpu_value << ", CPU " << cpu_value;
            }
        }
    }
    const double share = static_cast<double>(within_percent) / static_cast<double>(checked);
    std::println("extended shading: {} pixels, {:.4f} % of their values within 1 % of the CPU, largest relative difference {:.4f}; pixels with a "
                 "coat {}, a sheen {}, anisotropy {}, iridescence {}",
                 extended_pixels, 100.0 * share, largest, seen[0], seen[1], seen[2], seen[3]);
    EXPECT_GE(share, 0.999);
    for (const std::size_t count : seen)
    {
        EXPECT_GE(count, 400U) << "every extension is seen on several hundred pixels";
    }
}

TEST_P(ExtendedMaterialTest, AWhiteFurnaceKeepsWhatTheSheenAndTheCoatDoNotTake)
{
    // White bases under a uniform radiance of 1 reflect 1 (LightingTest's furnace); a white sheen or a coat over them keeps it exactly
    // 1: what each reflects, its directional albedo E, is what it takes from the layers below (1 − E: OpenPBR's albedo scaling; glTF's
    // suggested 1 − F_c(n·v) for the coat lost up to 76 % of the light at grazing angles of rough coats — measured).
    constexpr Extent EXTENT{.width = 320, .height = 180, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& world = renderer.scene();
    const MeshData sphere_data = sphere_mesh(48, 24);
    const MeshHandle sphere = world.add_mesh({.vertices = sphere_data.vertices, .indices = sphere_data.indices});
    std::map<std::uint32_t, bool> sheened{};
    for (std::uint32_t index = 0; index < 10; ++index)
    {
        const std::uint32_t column = index % 5;
        MaterialDescription description{.base_color = {.x = 1, .y = 1, .z = 1, .w = 1}, .metallic = index % 2 == 0 ? 0.0F : 1.0F, .roughness = 0.2F * static_cast<float>(column)};
        if (index < 5)
        {
            description.sheen = {.color = {.x = 1.0F, .y = 1.0F, .z = 1.0F}, .roughness = 0.25F * static_cast<float>(column)};
        }
        else
        {
            description.clearcoat = {.factor = 1.0F, .roughness = 0.25F * static_cast<float>(column)};
        }
        const InstanceHandle instance = world.add_instance(
            {.mesh = sphere, .material = world.add_material(description),
             .transform = {.translation = WorldPoint{} + Vector3{.x = -4.0F + 2.0F * static_cast<float>(column), .y = 0.6F, .z = -3.0F - 2.5F * static_cast<float>(index / 5)},
                           .scale = {.x = 1.1F, .y = 1.1F, .z = 1.1F}}});
        sheened[world.slot(instance)] = index < 5;
    }
    ViewDescription description = lit_view({.x = 0.3F, .y = 3.0F, .z = 4.0F}, {.y = 0.6F, .z = -4.0F}, EXTENT);
    description.ambient = {.x = 1.0F, .y = 1.0F, .z = 1.0F};
    description.background = {};
    const ViewHandle view = renderer.add_view(description);
    LitRunner runner{*m_device, EXTENT};
    const LitReadback readback = runner.run(renderer, view);
    std::array<std::size_t, 2> surfaces{};
    std::array<double, 2> largest{};
    for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
    {
        const std::uint32_t instance = readback.visibility[pixel * 2];
        if (instance == 0)
        {
            continue;
        }
        const bool sheen = sheened.at(instance - 1);
        ++surfaces[sheen ? 0 : 1];
        for (std::uint32_t channel = 0; channel < 3; ++channel)
        {
            // The base's furnace (2e-3) and the layer's albedo read at the same place for E and 1 − E: the same error bound.
            const double value = readback.color[pixel * 4 + channel];
            largest[sheen ? 0 : 1] = std::max(largest[sheen ? 0 : 1], std::abs(value - 1.0));
            ASSERT_LE(std::abs(value - 1.0), 2e-3) << (sheen ? "sheen" : "coated") << " pixel " << pixel << ": " << value;
        }
    }
    EXPECT_GT(surfaces[0], 2500U); // measured 3233 (the sheened row) and 1583 (the coated row, farther)
    EXPECT_GT(surfaces[1], 1200U);
    std::println("white furnace: sheen {} pixels, largest difference from 1 {:.2e}; coat {} pixels, largest difference from 1 {:.2e}", surfaces[0],
                 largest[0], surfaces[1], largest[1]);
}

TEST_P(ExtendedMaterialTest, SpecularTexturesChangeTheDielectricsReflectanceAlone)
{
    // KHR_materials_specular's textures (the factor in the specular texture's alpha, the color in the color texture's rgb) scale F0
    // and F90 in the G-buffer; the material stays STANDARD (no extension target is made for it).
    constexpr Extent EXTENT{.width = 160, .height = 90, .depth = 1};
    const auto uniform_texture = [this](std::array<std::uint8_t, 4> texel, std::string_view name)
    {
        TestTexture made{};
        made.image = m_device->create_image({.format = Format::R8G8B8A8_UNORM, .extent = {.width = 4, .height = 4, .depth = 1},
                                             .usage = ImageUsage::SAMPLED | ImageUsage::TRANSFER_DESTINATION, .debug_name = name});
        made.view = m_device->create_image_view({.image = made.image->handle(), .debug_name = name});
        made.sampler = m_device->create_sampler({.magnification_filter = Filter::NEAREST, .minification_filter = Filter::NEAREST,
                                                 .mipmap_mode = SamplerMipmapMode::NEAREST});
        const std::vector<std::byte> texels = checker_texels(4, texel, texel);
        Uploader uploader{*m_device, texels.size() + 4096, 1};
        uploader.begin_frame(0);
        run([&](GraphicsRecorder& recorder) { uploader.upload_image(recorder, *made.image, texels, ResourceState::UNDEFINED, ResourceState::SHADER_SAMPLED_READ); });
        return made;
    };
    const TestTexture factor_texture = uniform_texture({255, 255, 255, 128}, "test: specular factor");
    const TestTexture color_texture = uniform_texture({255, 128, 64, 255}, "test: specular color");
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& world = renderer.scene();
    const MeshData sphere_data = sphere_mesh(32, 16);
    const MeshHandle sphere = world.add_mesh({.vertices = sphere_data.vertices, .indices = sphere_data.indices});
    MaterialDescription description{.base_color = {.x = 0.2F, .y = 0.3F, .z = 0.4F, .w = 1}, .roughness = 0.5F, .ior = 1.5F, .specular_factor = 0.8F,
                                    .specular_color = {.x = 1.0F, .y = 1.0F, .z = 0.5F}};
    description.extension_textures[std::to_underlying(ExtensionTextureSlot::SPECULAR)] = factor_texture.material_texture();
    description.extension_textures[std::to_underlying(ExtensionTextureSlot::SPECULAR_COLOR)] = color_texture.material_texture();
    (void)world.add_instance({.mesh = sphere, .material = world.add_material(description), .transform = {.translation = WorldPoint{} + Vector3{.y = 1.0F}}});
    const ViewHandle view = renderer.add_view(lit_view({.y = 1.0F, .z = 2.2F}, {.y = 1.0F}, EXTENT));
    LitRunner runner{*m_device, EXTENT};
    const LitReadback readback = runner.run(renderer, view);
    EXPECT_TRUE(readback.extension.empty()) << "a scene without extended materials has no extension target";
    EXPECT_EQ(world.extended_materials(), 0U);
    // F0 = min(((ior − 1) / (ior + 1))² × color × color texel, 1) × factor × factor texel's alpha; F90 = factor × alpha.
    const double alpha = 128.0 / 255.0;
    const std::array<double, 3> color_texel{1.0, 128.0 / 255.0, 64.0 / 255.0};
    const std::array<double, 3> color{1.0, 1.0, 0.5};
    std::size_t pixels = 0;
    for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
    {
        if (readback.visibility[pixel * 2] == 0)
        {
            continue;
        }
        ++pixels;
        for (std::uint32_t channel = 0; channel < 3; ++channel)
        {
            const double expected = std::min(0.04 * color[channel] * color_texel[channel], 1.0) * 0.8 * alpha;
            ASSERT_NEAR(readback.specular[pixel * 4 + channel], expected, 2e-4 + 1e-3 * expected) << "pixel " << pixel << " channel " << channel;
        }
        ASSERT_NEAR(readback.specular[pixel * 4 + 3], 0.8 * alpha, 1e-3) << "pixel " << pixel;
    }
    EXPECT_GT(pixels, 1000U);
    // The tiles: the sphere is STANDARD.
    const ViewCounters counters = renderer.counters(view, runner.frame()).value();
    EXPECT_GT(counters.tiles[std::to_underlying(ShadingModel::STANDARD)], 0U);
    EXPECT_EQ(counters.tiles[std::to_underlying(ShadingModel::EXTENDED)], 0U);
}

TEST_P(ExtendedMaterialTest, TheExtensionTargetFollowsTheScenesExtendedMaterials)
{
    // Views have the material extensions while the scene holds an extended material, and not before or after; the frames between
    // compile their plans once each (the graph keeps both).
    constexpr Extent EXTENT{.width = 96, .height = 64, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& world = renderer.scene();
    const MeshData sphere_data = sphere_mesh(24, 12);
    const MeshHandle sphere = world.add_mesh({.vertices = sphere_data.vertices, .indices = sphere_data.indices});
    const MaterialHandle plain = world.add_material({.base_color = {.x = 0.5F, .y = 0.5F, .z = 0.5F, .w = 1}});
    const InstanceHandle instance = world.add_instance({.mesh = sphere, .material = plain, .transform = {.translation = WorldPoint{} + Vector3{.y = 1.0F}}});
    const ViewHandle view = renderer.add_view(lit_view({.y = 1.0F, .z = 3.0F}, {.y = 1.0F}, EXTENT));
    LitRunner runner{*m_device, EXTENT};
    EXPECT_TRUE(runner.run(renderer, view).extension.empty());
    MaterialDescription coated{.base_color = {.x = 0.5F, .y = 0.5F, .z = 0.5F, .w = 1}};
    coated.clearcoat = {.factor = 1.0F, .roughness = 0.1F};
    const MaterialHandle coat = world.add_material(coated);
    world.set_material(instance, coat);
    const LitReadback with = runner.run(renderer, view);
    ASSERT_FALSE(with.extension.empty());
    std::size_t coated_pixels = 0;
    for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
    {
        if (with.visibility[pixel * 2] != 0)
        {
            // The coat's factor (1) in the second word's first byte.
            ASSERT_EQ(with.extension[pixel * 4 + 1] & 0xFFU, 255U) << "pixel " << pixel;
            ++coated_pixels;
        }
    }
    EXPECT_GT(coated_pixels, 300U);
    EXPECT_GT(renderer.counters(view, runner.frame()).value().tiles[std::to_underlying(ShadingModel::EXTENDED)], 0U);
    world.set_material(instance, plain);
    world.remove_material(coat);
    EXPECT_EQ(world.extended_materials(), 0U);
    EXPECT_TRUE(runner.run(renderer, view).extension.empty());
}

TEST_P(ExtendedMaterialTest, TransparentLayersAreShadedWithTheirExtensions)
{
    // A transparent coated sphere's layers go through the extended pipeline too: with its coat it reflects more of the ambient than
    // without, at every pixel it covers (the coat's albedo minus what it takes is positive for a dark base).
    constexpr Extent EXTENT{.width = 128, .height = 72, .depth = 1};
    const auto render = [this](float coat) -> LitReadback
    {
        Renderer renderer{*m_device, renderer_description(1)};
        Scene& world = renderer.scene();
        const MeshData sphere_data = sphere_mesh(32, 16);
        const MeshData plane = plane_mesh(20.0F, 4);
        const MeshHandle sphere = world.add_mesh({.vertices = sphere_data.vertices, .indices = sphere_data.indices});
        const MeshHandle floor = world.add_mesh({.vertices = plane.vertices, .indices = plane.indices});
        (void)world.add_instance({.mesh = floor, .material = world.add_material({.base_color = {.x = 0.8F, .y = 0.8F, .z = 0.8F, .w = 1}})});
        MaterialDescription glass{.base_color = {.x = 0.05F, .y = 0.05F, .z = 0.1F, .w = 0.5F}, .roughness = 0.6F, .alpha_mode = AlphaMode::BLEND};
        glass.clearcoat = {.factor = coat, .roughness = 0.05F};
        (void)world.add_instance({.mesh = sphere, .material = world.add_material(glass), .transform = {.translation = WorldPoint{} + Vector3{.y = 1.0F}}});
        ViewDescription description = lit_view({.y = 1.3F, .z = 2.2F}, {.y = 1.0F}, Extent{.width = 128, .height = 72, .depth = 1});
        description.ambient = {.x = 1.0F, .y = 1.0F, .z = 1.0F};
        description.transparency = {.layers = 2};
        const ViewHandle view = renderer.add_view(description);
        LitRunner runner{*m_device, Extent{.width = 128, .height = 72, .depth = 1}};
        return runner.run(renderer, view);
    };
    const LitReadback bare = render(0.0F);
    const LitReadback coated = render(1.0F);
    std::size_t covered = 0;
    std::size_t brighter = 0;
    for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
    {
        // The opaque visibility holds the floor or nothing: the sphere's pixels are where the two pictures differ in their layers.
        const double before = bare.color[pixel * 4] + bare.color[pixel * 4 + 1] + bare.color[pixel * 4 + 2];
        const double after = coated.color[pixel * 4] + coated.color[pixel * 4 + 1] + coated.color[pixel * 4 + 2];
        if (std::abs(after - before) > 1e-3)
        {
            ++covered;
            brighter += after > before ? 1U : 0U;
        }
    }
    EXPECT_GT(covered, 500U) << "the coat changes the transparent sphere's pixels";
    EXPECT_GE(static_cast<double>(brighter), 0.95 * static_cast<double>(covered));
    std::println("transparent coat: {} pixels changed, {} brighter", covered, brighter);
}

TEST_P(ExtendedMaterialTest, TheAnisotropysRotationTurnsItsDirection)
{
    // The same sphere with its anisotropy turned by 0, 0.6 and π/2 radians: at every pixel the directions the resolve wrote (decoded
    // as the shade pass decodes them) make those angles with the unturned one (12-bit octahedral directions: within 0.01).
    static constexpr Extent EXTENT{.width = 96, .height = 64, .depth = 1};
    const auto directions = [this](float rotation)
    {
        Renderer renderer{*m_device, renderer_description(1)};
        Scene& world = renderer.scene();
        const MeshData sphere_data = sphere_mesh(32, 16);
        const MeshHandle sphere = world.add_mesh({.vertices = sphere_data.vertices, .indices = sphere_data.indices});
        MaterialDescription brushed{.base_color = {.x = 0.9F, .y = 0.9F, .z = 0.9F, .w = 1}, .metallic = 1.0F, .roughness = 0.3F};
        brushed.anisotropy = {.strength = 1.0F, .rotation = rotation};
        (void)world.add_instance({.mesh = sphere, .material = world.add_material(brushed), .transform = {.translation = WorldPoint{} + Vector3{.y = 1.0F}}});
        const ViewHandle view = renderer.add_view(lit_view({.y = 1.0F, .z = 2.2F}, {.y = 1.0F}, EXTENT));
        LitRunner runner{*m_device, EXTENT};
        const LitReadback readback = runner.run(renderer, view);
        std::vector<std::optional<Double3>> found(std::size_t{EXTENT.width} * EXTENT.height);
        for (std::size_t pixel = 0; pixel < found.size(); ++pixel)
        {
            if (readback.visibility[pixel * 2] != 0)
            {
                found[pixel] = extension_direction(readback.extension[pixel * 4 + 3]);
            }
        }
        return found;
    };
    const std::vector<std::optional<Double3>> unturned = directions(0.0F);
    for (const float rotation : {0.6F, std::numbers::pi_v<float> / 2.0F})
    {
        const std::vector<std::optional<Double3>> turned = directions(rotation);
        std::size_t compared = 0;
        double largest = 0.0;
        for (std::size_t pixel = 0; pixel < unturned.size(); ++pixel)
        {
            if (unturned[pixel] && turned[pixel])
            {
                const double difference = std::abs(shading::dot(*unturned[pixel], *turned[pixel]) - std::cos(static_cast<double>(rotation)));
                largest = std::max(largest, difference);
                ++compared;
                EXPECT_LE(difference, 0.01) << "pixel " << pixel << ", rotation " << rotation;
            }
        }
        EXPECT_GT(compared, 500U); // measured 732
        std::println("anisotropy turned by {:.3f}: {} pixels, largest difference of the cosine {:.2e}", rotation, compared, largest);
    }
}

TEST_P(ExtendedMaterialTest, TheExtendedMaterialPicturesMatchTheirReferences)
{
    constexpr Extent EXTENT{.width = 480, .height = 270, .depth = 1};
    for (const DebugView debug : {DebugView::SHADED, DebugView::MATERIAL_EXTENSIONS})
    {
        Renderer renderer{*m_device, renderer_description(1)};
        ExtendedScene scene{};
        scene.build(renderer.scene());
        ViewDescription description = lit_view({.x = 0.3F, .y = 3.0F, .z = 4.0F}, {.y = 0.6F, .z = -4.0F}, EXTENT);
        description.debug_view = debug;
        const ViewHandle view = renderer.add_view(description);
        LitRunner runner{*m_device, EXTENT};
        expect_reference_picture(runner.run(renderer, view), debug == DebugView::SHADED ? "extended_materials" : "extended_materials_debug", GetParam());
    }
}

TEST_P(ExtendedMaterialTest, TheExtendedShadingIsMeasured)
{
    // The extended scene at 1920 × 1080: the GPU time of the resolve and the shade passes with its extensions, and with every extension
    // removed (the same spheres STANDARD: no extension target, no EXTENDED tiles).
    constexpr Extent MEASURED{.width = 1920, .height = 1080, .depth = 1};
    std::array<std::pair<double, double>, 2> measured{};
    for (const bool extended : {true, false})
    {
        Renderer renderer{*m_device, renderer_description(1)};
        Scene& world = renderer.scene();
        ExtendedScene scene{};
        scene.build(world);
        if (!extended)
        {
            for (const MaterialHandle material : scene.extended)
            {
                const GpuMaterial record = world.material_record(material);
                world.update_material(material, {.base_color = {.x = 0.5F, .y = 0.5F, .z = 0.5F, .w = 1.0F},
                                                 .metallic = record.metallic,
                                                 .roughness = record.roughness});
            }
            ASSERT_EQ(world.extended_materials(), 0U);
        }
        const ViewHandle view = renderer.add_view(lit_view({.x = 0.3F, .y = 3.0F, .z = 4.0F}, {.y = 0.6F, .z = -4.0F}, MEASURED));
        GraphRunner runner{*m_device, MEASURED};
        ImageReader reader{*m_device, MEASURED, 4};
        std::map<std::string, double> totals{};
        std::uint32_t timed = 0;
        for (std::uint32_t frame = 0; frame < 32; ++frame)
        {
            (void)runner.run(renderer, [&](RenderGraph& graph) { reader.declare(graph, renderer.outputs(view).output); });
            const std::span<const PassTiming> timings = runner.graph().pass_timings();
            if (frame >= 12 && !timings.empty())
            {
                ++timed;
                for (const PassTiming& timing : timings)
                {
                    totals[std::string{timing.name}] += timing.milliseconds;
                }
            }
        }
        ASSERT_GT(timed, 0U);
        for (const auto& [name, milliseconds] : totals)
        {
            measured[extended ? 0 : 1].first += name.find("resolve") != std::string::npos ? milliseconds / timed : 0.0;
            measured[extended ? 0 : 1].second += name.find("shade") != std::string::npos ? milliseconds / timed : 0.0;
        }
    }
    std::println("{}: GPU time at 1920 x 1080, extended / standard materials: resolve {:.3f} / {:.3f} ms, shade {:.3f} / {:.3f} ms",
                 m_physical_device->properties().name, measured[0].first, measured[1].first, measured[0].second, measured[1].second);
    EXPECT_TRUE(take_validation_messages().empty());
}

} // namespace
