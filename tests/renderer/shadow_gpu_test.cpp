// Cascaded shadow maps and contact shadows on every GPU of the machine, with the validation layers and synchronization validation:
// each pixel's shadow factor against analytic occluders (a box, a sphere, a masked quad) — fully shadowed where its ray toward the
// light passes through an occluder deeper than the filter, the biases and the rasterization can blur, fully lit where it misses them
// by as much (no acne on the ground or on lit tops, no peter-panning), nothing from instances casting no shadow or masked texels
// below their cutoff; every point within the shadow distance read from a cascade, the one the CPU picks from the cascades' records;
// contact shadows where the map cannot resolve a small object; the pictures against references; the passes' GPU time.
#include <gtest/gtest.h>

#include "lit_reader.hpp"

import render_graph_examples.image;

namespace
{

using namespace gfx::tests::renderer_gpu;
using namespace gfx::tests::renderer_lit;
using render_graph_examples::RgbaImage;

struct Point
{
    double x{0.0};
    double y{0.0};
    double z{0.0};
};

auto
operator+(Point a,
          Point b) -> Point
{
    return {.x = a.x + b.x, .y = a.y + b.y, .z = a.z + b.z};
}

auto
operator-(Point a,
          Point b) -> Point
{
    return {.x = a.x - b.x, .y = a.y - b.y, .z = a.z - b.z};
}

auto
operator*(Point a,
          double b) -> Point
{
    return {.x = a.x * b, .y = a.y * b, .z = a.z * b};
}

auto
dot(Point a,
    Point b) -> double
{
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

auto
unit(Point a) -> Point
{
    return a * (1.0 / std::sqrt(dot(a, a)));
}

/// An occluder the tests know exactly: an axis-aligned box (a quad is a box without thickness) or a sphere.
struct Occluder
{
    bool sphere{false};
    Point minimum{}; // box: its corners; sphere: minimum is the center
    Point maximum{};
    double radius{0.0};      // sphere: the true sphere (the tessellated one is inside)
    double inner_radius{0.0}; // sphere: a sphere inside the tessellated one

    /// The entry distance of the ray from @p origin along @p direction into the occluder grown by @p grown (negative: shrunk), or
    /// nothing when it misses.
    [[nodiscard]] auto hit(Point origin,
                           Point direction,
                           double grown) const -> std::optional<double>
    {
        if (sphere)
        {
            const double r = (grown < 0.0 ? inner_radius : radius) + grown;
            if (r <= 0.0)
            {
                return std::nullopt;
            }
            const Point to_center = minimum - origin;
            const double along = dot(to_center, direction);
            const double across = dot(to_center, to_center) - along * along;
            if (along <= 0.0 || across >= r * r)
            {
                return std::nullopt;
            }
            return std::max(along - std::sqrt(r * r - across), 0.0);
        }
        // Slabs. A quad (thickness 0) keeps its plane; shrunk, it loses m / |d·n| in its plane: a ray moved sideways by m meets
        // the plane up to that much away.
        double entry = 0.0;
        double exit = std::numeric_limits<double>::max();
        const std::array<double, 3> start{origin.x, origin.y, origin.z};
        const std::array<double, 3> step{direction.x, direction.y, direction.z};
        const std::array<double, 3> low{minimum.x, minimum.y, minimum.z};
        const std::array<double, 3> high{maximum.x, maximum.y, maximum.z};
        double in_plane = grown;
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            if (high[axis] == low[axis] && grown < 0.0)
            {
                in_plane = grown / std::max(std::abs(step[axis]), 1.0e-6);
            }
        }
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            const double thickness = high[axis] - low[axis];
            const double change = thickness == 0.0 ? std::max(grown, 0.0) : in_plane;
            const double a = low[axis] - change;
            const double b = high[axis] + change;
            if (b < a)
            {
                return std::nullopt;
            }
            if (std::abs(step[axis]) < 1.0e-12)
            {
                if (start[axis] < a || start[axis] > b)
                {
                    return std::nullopt;
                }
                continue;
            }
            double t0 = (a - start[axis]) / step[axis];
            double t1 = (b - start[axis]) / step[axis];
            if (t0 > t1)
            {
                std::swap(t0, t1);
            }
            entry = std::max(entry, t0);
            exit = std::min(exit, t1);
        }
        if (entry > exit)
        {
            return std::nullopt;
        }
        return entry;
    }
};

auto
box_occluder(Point center,
             Point size) -> Occluder
{
    return {.minimum = center - size * 0.5, .maximum = center + size * 0.5};
}

/// A sphere of @p segments × @p rings drawn with radius @p radius: its faces stay outside radius × cos(π / segments) × cos(π / rings).
auto
sphere_occluder(Point center,
                double radius,
                std::uint32_t segments,
                std::uint32_t rings) -> Occluder
{
    constexpr double PI_VALUE = 3.14159265358979323846;
    return {.sphere = true, .minimum = center, .radius = radius, .inner_radius = radius * std::cos(PI_VALUE / segments) * std::cos(PI_VALUE / rings)};
}

/// A view's unprojection in double precision (from the constants the GPU read).
struct Unprojection
{
    std::array<double, 16> inverse{};
    Point camera{};
    Point forward{};
    std::uint32_t width{0};
    std::uint32_t height{0};

    explicit Unprojection(const GpuView& view)
        : camera{.x = view.camera_position[0], .y = view.camera_position[1], .z = view.camera_position[2]}
        , forward{.x = view.camera_forward[0], .y = view.camera_forward[1], .z = view.camera_forward[2]}
        , width{view.width}
        , height{view.height}
    {
        std::ranges::copy(view.inverse_view_projection, inverse.begin());
    }

    /// The point drawn at pixel (x, y) with reversed depth @p depth (relative to the frame's origin).
    [[nodiscard]] auto point(std::uint32_t x,
                             std::uint32_t y,
                             double depth) const -> Point
    {
        const double u = (x + 0.5) / width * 2.0 - 1.0;
        const double v = (y + 0.5) / height * 2.0 - 1.0;
        const std::array<double, 16>& m = inverse;
        const double w = m[3] * u + m[7] * v + m[11] * depth + m[15];
        return {.x = (m[0] * u + m[4] * v + m[8] * depth + m[12]) / w,
                .y = (m[1] * u + m[5] * v + m[9] * depth + m[13]) / w,
                .z = (m[2] * u + m[6] * v + m[10] * depth + m[14]) / w};
    }
};

/// The cascade the shading reads a point from, as renderer_shade.comp picks it from the cascades' records.
struct CascadeChoice
{
    std::optional<std::uint32_t> cascade{};
    double texel_size{0.0};   // the largest texel the shading reads the point through (two cascades in a fade)
    bool fading_to_light{false}; // in the last cascade's fade into light (the factor is between the two)
    bool near_a_boundary{false}; // within a rounding margin of a cascade's room or fade: either side may be taken
};

auto
choose_cascade(const GpuShadow& shadow,
               std::span<const GpuShadowCascade> cascades,
               Point point) -> CascadeChoice
{
    const double margin = shadow.filter_radius + 1.5 + shadow.normal_bias + shadow.depth_bias;
    CascadeChoice choice{};
    for (std::uint32_t index = 0; index < cascades.size(); ++index)
    {
        const GpuShadowCascade& record = cascades[index];
        const Point center{.x = record.center[0], .y = record.center[1], .z = record.center[2]};
        const double room = record.radius - margin * record.texel_size;
        const Point offset = point - center;
        const double distance = std::sqrt(dot(offset, offset));
        const double fade_start = room * (1.0 - shadow.cascade_blend);
        if (std::abs(distance - room) < 1.0e-3 * record.radius || std::abs(distance - fade_start) < 1.0e-3 * record.radius)
        {
            choice.near_a_boundary = true;
        }
        if (distance >= room)
        {
            continue;
        }
        choice.cascade = index;
        choice.texel_size = record.texel_size;
        if (shadow.cascade_blend > 0.0F && distance > fade_start)
        {
            if (index + 1 < cascades.size())
            {
                choice.texel_size = std::max(choice.texel_size, static_cast<double>(cascades[index + 1].texel_size));
            }
            else
            {
                choice.fading_to_light = true;
            }
        }
        return choice;
    }
    return choice;
}

/// The cascade the SHADOW_CASCADES debug view shows at a pixel (its tint), or nothing (gray: none).
auto
shown_cascade(const LitReadback& readback,
              std::size_t pixel) -> std::optional<std::uint32_t>
{
    const std::array<std::array<double, 3>, 4> tints{{{1.0, 0.25, 0.2}, {0.3, 0.9, 0.3}, {0.25, 0.45, 1.0}, {1.0, 0.85, 0.2}}};
    const std::array<double, 3> color{readback.color[pixel * 4], readback.color[pixel * 4 + 1], readback.color[pixel * 4 + 2]};
    const double brightest = std::max({color[0], color[1], color[2], 1.0e-6});
    double best = std::abs(color[0] - color[1]) + std::abs(color[1] - color[2]) < 1.0e-3 ? 0.0 : std::numeric_limits<double>::max();
    std::optional<std::uint32_t> shown{};
    for (std::uint32_t index = 0; index < tints.size(); ++index)
    {
        double difference = 0.0;
        for (std::size_t channel = 0; channel < 3; ++channel)
        {
            difference += std::abs(color[channel] / brightest - tints[index][channel]);
        }
        if (difference < best)
        {
            best = difference;
            shown = index;
        }
    }
    return shown;
}

auto
shadow_view(Vector3 eye,
            Vector3 target,
            Extent extent,
            DebugView debug_view = DebugView::SHADED) -> ViewDescription
{
    return {.camera = test_camera(eye, target, static_cast<float>(extent.width) / static_cast<float>(extent.height)),
            .extent = extent,
            .debug_view = debug_view,
            .culling = CullingMode::FRUSTUM_AND_OCCLUSION,
            .exposure = exposure_from_ev100(15.0),
            .debug_name = "shadow test view"};
}

/// Compares @p picture with reference @p name (and writes it into GFX_TEST_PICTURE_DIRECTORY when set).
void
expect_reference(const RgbaImage& picture,
                 std::string_view name,
                 std::size_t device)
{
    if (const char* const pictures = std::getenv("GFX_TEST_PICTURE_DIRECTORY"); pictures != nullptr)
    {
        render_graph_examples::write_file(std::filesystem::path{pictures} / std::format("renderer_{}_device{}.png", name, device),
                                          render_graph_examples::encode_png(picture));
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
    std::println("{}: against the reference, CIEDE2000 mean {:.3f}, 99th percentile {:.3f}, largest {:.2f}; SSIM {:.4f}", name,
                 comparison.mean_delta_e, comparison.p99_delta_e, comparison.maximum_delta_e, comparison.mean_ssim);
    constexpr render_graph_examples::ImageTolerance TOLERANCE{.p99_delta_e = 1.5, .mean_ssim = 0.99};
    EXPECT_TRUE(render_graph_examples::within(comparison, TOLERANCE))
        << name << ": CIEDE2000 mean " << comparison.mean_delta_e << ", 99th percentile " << comparison.p99_delta_e << ", largest "
        << comparison.maximum_delta_e << "; SSIM " << comparison.mean_ssim;
}

class ShadowGpuTest : public RendererGpuTest
{
};

INSTANTIATE_TEST_SUITE_P(Gpu,
                         ShadowGpuTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

// ------------------------------------------------------------------------------------------------------------ tests

TEST_P(ShadowGpuTest, ShadowsFallWhereAnalyticOccludersPutThem)
{
    // A ground, a hovering box, a sphere, a masked quad whose texels pass their cutoff and one whose texels do not, a box casting no
    // shadow, a box far away and one high above (between the cascades and the light: drawn with its depth clamped), under three suns. Ground and lit tops are judged pixel by pixel: K
    // texels of the cascade read (the filter's radius, a bilinear texel, the rasterization's half diagonal, the normal bias's
    // sideways move: 4.7 < K = 5) decide what the shadow map may blur.
    constexpr Extent EXTENT{.width = 480, .height = 270, .depth = 1};
    constexpr double K = 5.0;
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& scene = renderer.scene();
    const MeshData ground_mesh = plane_mesh(80.0F, 8);
    const MeshData cube = cube_mesh();
    const MeshData sphere = sphere_mesh(64, 32);
    const MeshData quad = plane_mesh(1.6F, 1);
    const MeshHandle ground = scene.add_mesh({.vertices = ground_mesh.vertices, .indices = ground_mesh.indices});
    const MeshHandle box = scene.add_mesh({.vertices = cube.vertices, .indices = cube.indices});
    const MeshHandle ball = scene.add_mesh({.vertices = sphere.vertices, .indices = sphere.indices});
    const MeshHandle sheet = scene.add_mesh({.vertices = quad.vertices, .indices = quad.indices});
    const MaterialHandle gray = scene.add_material({.base_color = {.x = 0.6F, .y = 0.6F, .z = 0.6F, .w = 1.0F}, .roughness = 0.8F});
    const MaterialHandle red = scene.add_material({.base_color = {.x = 0.8F, .y = 0.2F, .z = 0.15F, .w = 1.0F}, .roughness = 0.5F});
    const MaterialHandle blue = scene.add_material({.base_color = {.x = 0.2F, .y = 0.35F, .z = 0.85F, .w = 1.0F}, .roughness = 0.4F});
    const MaterialHandle cutout = scene.add_material({.base_color = {.x = 0.9F, .y = 0.8F, .z = 0.3F, .w = 0.8F}, .alpha_mode = AlphaMode::MASK, .alpha_cutoff = 0.5F});
    const MaterialHandle clear = scene.add_material({.base_color = {.x = 0.9F, .y = 0.8F, .z = 0.3F, .w = 0.2F}, .alpha_mode = AlphaMode::MASK, .alpha_cutoff = 0.5F});
    const auto place = [&](MeshHandle mesh, MaterialHandle material, Point center, Vector3 scale, InstanceFlag flags = InstanceFlag::NONE)
    {
        (void)scene.add_instance({.mesh = mesh,
                                  .material = material,
                                  .transform = {.translation = {.x = center.x, .y = center.y, .z = center.z}, .scale = scale},
                                  .flags = flags});
    };
    place(ground, gray, {}, {.x = 1, .y = 1, .z = 1});
    place(box, red, {.x = -2.5, .y = 1.6, .z = -6.0}, {.x = 1.2F, .y = 0.6F, .z = 1.2F});
    place(ball, blue, {.x = 1.5, .y = 1.5, .z = -8.0}, {.x = 1.6F, .y = 1.6F, .z = 1.6F});
    place(sheet, cutout, {.x = 2.5, .y = 1.2, .z = -4.0}, {.x = 1, .y = 1, .z = 1});
    place(sheet, clear, {.x = -1.0, .y = 1.2, .z = -3.0}, {.x = 1, .y = 1, .z = 1});
    place(box, red, {.x = 0.0, .y = 1.6, .z = -11.0}, {.x = 1, .y = 1, .z = 1}, InstanceFlag::CASTS_NO_SHADOW);
    place(box, red, {.x = 0.0, .y = 1.0, .z = -26.0}, {.x = 1.5F, .y = 1.5F, .z = 1.5F});
    place(box, red, {.x = -9.0, .y = 14.0, .z = -16.0}, {.x = 2, .y = 2, .z = 2}); // high above: outside the cascades toward the light
    const std::vector<Occluder> occluders{box_occluder({.x = -2.5, .y = 1.6, .z = -6.0}, {.x = 1.2, .y = 0.6, .z = 1.2}),
                                          sphere_occluder({.x = 1.5, .y = 1.5, .z = -8.0}, 0.8, 64, 32),
                                          box_occluder({.x = 2.5, .y = 1.2, .z = -4.0}, {.x = 1.6, .y = 0.0, .z = 1.6}),
                                          box_occluder({.x = 0.0, .y = 1.0, .z = -26.0}, {.x = 1.5, .y = 1.5, .z = 1.5}),
                                          box_occluder({.x = -9.0, .y = 14.0, .z = -16.0}, {.x = 2.0, .y = 2.0, .z = 2.0})};
    const std::vector<Occluder> casting_nothing{box_occluder({.x = -1.0, .y = 1.2, .z = -3.0}, {.x = 1.6, .y = 0.0, .z = 1.6}),
                                                box_occluder({.x = 0.0, .y = 1.6, .z = -11.0}, {.x = 1.0, .y = 1.0, .z = 1.0})};

    const LightShadow settings{.enabled = true, .resolution = 1024, .distance = 22.0F, .contact_shadows = false};
    const LightHandle sun = scene.add_light({.kind = LightKind::DIRECTIONAL,
                                             .direction = normalized(Vector3{.x = 0.3F, .y = -1.0F, .z = 0.35F}),
                                             .intensity = 50000.0F,
                                             .shadow = settings});
    const ViewHandle view = renderer.add_view(shadow_view({.y = 6.0F, .z = 3.0F}, {.x = 0.5F, .z = -6.5F}, EXTENT, DebugView::SHADOW_FACTOR));
    LitRunner runner{*m_device, EXTENT};

    // A steep sun, a low one and one 15° above the horizon (the ground lit at a grazing angle compares texels of very different
    // depths across the filter: the slope-scaled bias keeps it from shadowing itself).
    const std::array directions{normalized(Vector3{.x = 0.3F, .y = -1.0F, .z = 0.35F}), normalized(Vector3{.x = 0.9F, .y = -0.75F, .z = 0.5F}),
                                normalized(Vector3{.x = 0.773F, .y = -0.259F, .z = 0.58F})};
    for (std::size_t configuration = 0; configuration < directions.size(); ++configuration)
    {
        LightDescription light = scene.light(sun);
        light.direction = directions[configuration];
        scene.update_light(sun, light);
        renderer.update_view(view, shadow_view({.y = 6.0F, .z = 3.0F}, {.x = 0.5F, .z = -6.5F}, EXTENT, DebugView::SHADOW_FACTOR));
        const LitReadback factors = runner.run(renderer, view);
        renderer.update_view(view, shadow_view({.y = 6.0F, .z = 3.0F}, {.x = 0.5F, .z = -6.5F}, EXTENT, DebugView::SHADOW_CASCADES));
        const LitReadback tints = runner.run(renderer, view);
        ASSERT_EQ(renderer.statistics().shadow_cascades, settings.cascades);
        const GpuShadow& shadow = renderer.shadow_constants();
        ASSERT_EQ(shadow.flags & GPU_SHADOW_ENABLED, GPU_SHADOW_ENABLED);
        const std::span<const GpuShadowCascade> cascades = renderer.shadow_cascade_constants();
        ASSERT_EQ(cascades.size(), settings.cascades);
        const Unprojection unprojection{renderer.view_constants(view)};
        const Point origin{.x = renderer.origin().x, .y = renderer.origin().y, .z = renderer.origin().z};
        const Point toward = unit({.x = -light.direction.x, .y = -light.direction.y, .z = -light.direction.z});

        std::uint32_t shadowed = 0;
        std::uint32_t lit = 0;
        std::uint32_t unshadowed_casters = 0;
        std::uint32_t beyond = 0;
        std::uint32_t tops = 0;
        std::uint32_t cascades_compared = 0;
        std::array<std::uint32_t, RENDERER_MAXIMUM_CASCADES> per_cascade{};
        std::vector<std::string> failures{};
        for (std::uint32_t y = 0; y < EXTENT.height; ++y)
        {
            for (std::uint32_t x = 0; x < EXTENT.width; ++x)
            {
                const std::size_t pixel = factors.pixel(x, y);
                if (factors.visibility[pixel * 2] == 0 || factors.normal[pixel * 4 + 1] < 0.99F)
                {
                    continue; // background, or not facing up (only the ground and the lit tops are judged)
                }
                const Point relative = unprojection.point(x, y, factors.depth[pixel]);
                const Point world = relative + origin;
                const double view_depth = dot(relative - unprojection.camera, unprojection.forward);
                const CascadeChoice choice = choose_cascade(shadow, cascades, relative);
                if (choice.near_a_boundary || choice.fading_to_light)
                {
                    continue;
                }
                if (world.y > 0.01)
                {
                    ++tops;
                }
                // Every point within the shadow distance is read from a cascade, the one the CPU picks.
                if (view_depth < settings.distance * 0.999 && !choice.cascade)
                {
                    failures.push_back(std::format("({}, {}) at view depth {:.3f} is in no cascade", x, y, view_depth));
                }
                const std::optional<std::uint32_t> shown = shown_cascade(tints, pixel);
                ++cascades_compared;
                if (shown != choice.cascade)
                {
                    failures.push_back(std::format("({}, {}): the cascades' view shows {} where the CPU reads {}", x, y, shown ? static_cast<int>(*shown) : -1,
                                                   choice.cascade ? static_cast<int>(*choice.cascade) : -1));
                }
                const float factor = factors.color[pixel * 4];
                if (!choice.cascade)
                {
                    ++beyond;
                    if (factor < 0.98F)
                    {
                        failures.push_back(std::format("({}, {}) beyond every cascade has the factor {:.3f}", x, y, factor));
                    }
                    continue;
                }
                ++per_cascade[*choice.cascade];
                const double margin = K * choice.texel_size;
                // The occluder whose top the point lies on is left out (its ray leaves it upward); every other one is tested from
                // the point.
                const auto others = [&](const Occluder& occluder)
                {
                    const double top = occluder.sphere ? occluder.minimum.y + occluder.radius : occluder.maximum.y;
                    return world.y < 0.01 || world.y < top - 0.01;
                };
                const bool certainly_shadowed = std::ranges::any_of(occluders, [&](const Occluder& occluder) { return others(occluder) && occluder.hit(world, toward, -margin).has_value(); });
                const bool certainly_lit = std::ranges::none_of(occluders, [&](const Occluder& occluder) { return others(occluder) && occluder.hit(world, toward, margin).has_value(); });
                if (certainly_shadowed)
                {
                    ++shadowed;
                    if (factor > 0.02F)
                    {
                        failures.push_back(std::format("({}, {}) at ({:.3f}, {:.3f}, {:.3f}) is behind an occluder but has the factor {:.3f}", x, y, world.x,
                                                       world.y, world.z, factor));
                    }
                }
                else if (certainly_lit)
                {
                    ++lit;
                    if (std::ranges::any_of(casting_nothing, [&](const Occluder& occluder) { return others(occluder) && occluder.hit(world, toward, -margin).has_value(); }))
                    {
                        ++unshadowed_casters;
                    }
                    if (factor < 0.98F)
                    {
                        failures.push_back(std::format("({}, {}) at ({:.3f}, {:.3f}, {:.3f}) sees the light but has the factor {:.3f}", x, y, world.x, world.y,
                                                       world.z, factor));
                    }
                }
            }
        }
        std::println("sun {}: {} pixels shadowed, {} lit ({} under instances casting nothing), {} beyond the cascades, {} on tops; per cascade {} {} {} {}",
                     configuration, shadowed, lit, unshadowed_casters, beyond, tops, per_cascade[0], per_cascade[1], per_cascade[2], per_cascade[3]);
        for (std::size_t index = 0; index < std::min<std::size_t>(failures.size(), 12); ++index)
        {
            ADD_FAILURE() << "sun " << configuration << ": " << failures[index];
        }
        EXPECT_TRUE(failures.empty()) << failures.size() << " pixels failed";
        // The scene judges what it should.
        EXPECT_GT(shadowed, 1500U);
        EXPECT_GT(lit, 20000U);
        EXPECT_GT(unshadowed_casters, 300U);
        EXPECT_GT(tops, 300U);
        EXPECT_GT(cascades_compared, 20000U);
        // Several cascades are judged (the nearest ones hold no visible point of this view: the CPU tests cover their geometry), and
        // points beyond every cascade.
        EXPECT_GE(std::ranges::count_if(per_cascade, [](std::uint32_t count) { return count > 100U; }), 2);
        EXPECT_GT(beyond, 1000U);
        if (configuration == 0)
        {
            renderer.update_view(view, shadow_view({.y = 6.0F, .z = 3.0F}, {.x = 0.5F, .z = -6.5F}, EXTENT));
            const LitReadback shaded = runner.run(renderer, view);
            expect_reference({.extent = EXTENT, .rgba = shaded.output}, "shadows_shaded", GetParam());
            expect_reference({.extent = EXTENT, .rgba = tints.output}, "shadows_cascades", GetParam());
        }
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(ShadowGpuTest, ContactShadowsDarkenWhatTheMapCannotResolve)
{
    // A box 12 cm tall on the ground, a sun behind it at 45° and one cascade 2 m a texel: the map's biases swallow the box's shadow;
    // the contact shadow finds it where each ground pixel's ray enters the box within the march (judged with a margin of the step and
    // the pixels' size), and nothing outside it. Without contact shadows the same pixels are lit.
    constexpr Extent EXTENT{.width = 480, .height = 270, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& scene = renderer.scene();
    const MeshData ground_mesh = plane_mesh(40.0F, 4);
    const MeshData cube = cube_mesh();
    const MeshHandle ground = scene.add_mesh({.vertices = ground_mesh.vertices, .indices = ground_mesh.indices});
    const MeshHandle box = scene.add_mesh({.vertices = cube.vertices, .indices = cube.indices});
    const MaterialHandle gray = scene.add_material({.base_color = {.x = 0.6F, .y = 0.6F, .z = 0.6F, .w = 1.0F}, .roughness = 0.8F});
    (void)scene.add_instance({.mesh = ground, .material = gray});
    constexpr Point BOX_CENTER{.x = 0.0, .y = 0.06, .z = -1.5};
    constexpr Point BOX_SIZE{.x = 0.4, .y = 0.12, .z = 0.4};
    (void)scene.add_instance({.mesh = box,
                              .material = gray,
                              .transform = {.translation = {.x = BOX_CENTER.x, .y = BOX_CENTER.y, .z = BOX_CENTER.z},
                                            .scale = {.x = static_cast<float>(BOX_SIZE.x), .y = static_cast<float>(BOX_SIZE.y), .z = static_cast<float>(BOX_SIZE.z)}}});
    const Occluder occluder = box_occluder(BOX_CENTER, BOX_SIZE);
    LightShadow settings{.enabled = true, .cascades = 1, .resolution = 64, .distance = 60.0F, .contact_shadows = true, .contact_length = 0.3F};
    const Vector3 direction = normalized(Vector3{.y = -1.0F, .z = 1.0F});
    const LightHandle sun = scene.add_light({.kind = LightKind::DIRECTIONAL, .direction = direction, .intensity = 50000.0F, .shadow = settings});
    const ViewHandle view = renderer.add_view(shadow_view({.y = 0.8F}, {.z = -1.5F}, EXTENT, DebugView::SHADOW_FACTOR));
    LitRunner runner{*m_device, EXTENT};
    const LitReadback contact = runner.run(renderer, view);
    ASSERT_EQ(renderer.shadow_cascade_constants().size(), 1U);
    EXPECT_GT(renderer.shadow_cascade_constants()[0].texel_size, 1.0F);
    settings.contact_shadows = false;
    LightDescription light = scene.light(sun);
    light.shadow = settings;
    scene.update_light(sun, light);
    const LitReadback plain = runner.run(renderer, view);

    const Unprojection unprojection{renderer.view_constants(view)};
    const Point origin{.x = renderer.origin().x, .y = renderer.origin().y, .z = renderer.origin().z};
    const Point toward = unit({.x = -direction.x, .y = -direction.y, .z = -direction.z});
    const double step = settings.contact_length / RENDERER_CONTACT_SHADOW_STEPS;
    constexpr double MARGIN = 0.015; // three pixels' size on the ground there
    std::uint32_t shadowed = 0;
    std::uint32_t lit = 0;
    std::vector<std::string> failures{};
    for (std::uint32_t y = 0; y < EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < EXTENT.width; ++x)
        {
            const std::size_t pixel = contact.pixel(x, y);
            if (contact.visibility[pixel * 2] == 0 || contact.normal[pixel * 4 + 1] < 0.99F)
            {
                continue;
            }
            const Point world = unprojection.point(x, y, contact.depth[pixel]) + origin;
            if (world.y > 0.01)
            {
                continue; // the box's top
            }
            const std::optional<double> entry = occluder.hit(world, toward, -MARGIN);
            const float with_contact = contact.color[pixel * 4];
            const float without = plain.color[pixel * 4];
            if (without < 0.98F)
            {
                failures.push_back(std::format("({}, {}): the map shadows it ({:.3f})", x, y, without));
            }
            if (entry && *entry <= settings.contact_length - 2.0 * step)
            {
                ++shadowed;
                if (with_contact > 0.02F)
                {
                    failures.push_back(std::format("({}, {}) at ({:.3f}, {:.3f}): its ray enters the box at {:.3f} m, the factor is {:.3f}", x, y, world.x, world.z,
                                                   *entry, with_contact));
                }
            }
            else if (!occluder.hit(world, toward, MARGIN))
            {
                ++lit;
                if (with_contact < 0.98F)
                {
                    failures.push_back(std::format("({}, {}) at ({:.3f}, {:.3f}) sees the light, the factor is {:.3f}", x, y, world.x, world.z, with_contact));
                }
            }
        }
    }
    std::println("contact shadows: {} pixels shadowed, {} lit", shadowed, lit);
    for (std::size_t index = 0; index < std::min<std::size_t>(failures.size(), 12); ++index)
    {
        ADD_FAILURE() << failures[index];
    }
    EXPECT_TRUE(failures.empty()) << failures.size() << " pixels failed";
    EXPECT_GT(shadowed, 300U);
    EXPECT_GT(lit, 20000U);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(ShadowGpuTest, TheShadowPassesAreMeasured)
{
    // The test scene with a field of 400 boxes at 1920 × 1080, the sun casting four cascades of 2048²: the GPU time of each pass; then
    // the shading's time without shadows, with the map read by one comparison, by the filter, and with contact shadows too.
    constexpr Extent EXTENT{.width = 1920, .height = 1080, .depth = 1};
    RendererDescription description = renderer_description(1);
    description.scene.maximum_instances = 1024;
    Renderer renderer{*m_device, description};
    TestScene scene{};
    scene.build(renderer.scene());
    for (std::uint32_t index = 0; index < 400; ++index)
    {
        (void)renderer.scene().add_instance({.mesh = scene.meshes[TestScene::CUBE],
                                             .material = scene.materials[index % scene.materials.size()],
                                             .transform = {.translation = {.x = -20.0 + 2.0 * (index % 20), .y = 0.5, .z = -16.0 - 2.0 * (index / 20)}}});
    }
    ViewDescription measured = shadow_view({.y = 3.0F, .z = 6.0F}, {.y = 1.0F, .z = -6.0F}, EXTENT);
    measured.debug_name = "measured view";
    const ViewHandle view = renderer.add_view(measured);
    LitRunner runner{*m_device, EXTENT};
    struct Setting
    {
        std::string_view name;
        LightShadow shadow;
    };
    const std::array settings{Setting{"no shadows", {}},
                              Setting{"the map, one comparison", {.enabled = true, .filter_radius = 0.0F, .contact_shadows = false}},
                              Setting{"the map, filtered", {.enabled = true, .contact_shadows = false}},
                              Setting{"the map, filtered, contact shadows", {.enabled = true}}};
    std::println("{}: GPU time of each pass", m_physical_device->properties().name);
    for (const Setting& setting : settings)
    {
        LightDescription sun = renderer.scene().light(scene.sun);
        sun.shadow = setting.shadow;
        renderer.scene().update_light(scene.sun, sun);
        std::map<std::string, double> totals{};
        std::uint32_t timed = 0;
        for (std::uint32_t frame = 0; frame < 16; ++frame)
        {
            (void)runner.run(renderer, view, 1);
            const std::span<const PassTiming> timings = runner.graph().pass_timings();
            if (frame >= 6 && !timings.empty())
            {
                ++timed;
                for (const PassTiming& timing : timings)
                {
                    totals[std::string{timing.name}] += timing.milliseconds;
                }
            }
        }
        ASSERT_GT(timed, 0U);
        double shadows = 0.0;
        for (const auto& [name, milliseconds] : totals)
        {
            if (name.starts_with("shadow cascade") || name.starts_with("renderer: shadow"))
            {
                shadows += milliseconds / timed;
            }
        }
        if (&setting == &settings.back())
        {
            for (const auto& [name, milliseconds] : totals)
            {
                std::println("  {:<52} {:8.3f} ms", name, milliseconds / timed);
            }
        }
        std::println("  {:<40} shade {:8.3f} ms, shadow maps {:8.3f} ms", setting.name, totals["measured view: shade"] / timed, shadows);
        EXPECT_EQ(shadows > 0.0, setting.shadow.enabled);
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

} // namespace
