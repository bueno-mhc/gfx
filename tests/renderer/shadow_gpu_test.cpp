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
            if (dot(to_center, to_center) < r * r)
            {
                return 0.0; // the ray starts inside (a point within the margin of the sphere, whichever way it goes)
            }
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
    // the shading's time without shadows, with the map read by one comparison, by the filter, and with contact shadows too; then a
    // virtual shadow map, steady and with an instance moving every frame (its pages drawn again).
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
        bool moving{false};
    };
    const std::array settings{Setting{"no shadows", {}},
                              Setting{"the map, one comparison", {.enabled = true, .filter_radius = 0.0F, .contact_shadows = false}},
                              Setting{"the map, filtered", {.enabled = true, .contact_shadows = false}},
                              Setting{"the map, filtered, contact shadows", {.enabled = true}},
                              Setting{"virtual, filtered", {.enabled = true, .method = ShadowMethod::VIRTUAL, .contact_shadows = false}},
                              Setting{"virtual, filtered, an instance moving", {.enabled = true, .method = ShadowMethod::VIRTUAL, .contact_shadows = false}, true}};
    std::println("{}: GPU time of each pass", m_physical_device->properties().name);
    for (const Setting& setting : settings)
    {
        LightDescription sun = renderer.scene().light(scene.sun);
        sun.shadow = setting.shadow;
        renderer.scene().update_light(scene.sun, sun);
        std::map<std::string, double> totals{};
        std::uint32_t timed = 0;
        VirtualShadowCounters pages{};
        for (std::uint32_t frame = 0; frame < 16; ++frame)
        {
            if (setting.moving)
            {
                renderer.scene().set_transform(scene.mover, TestScene::mover_transform(frame));
            }
            (void)runner.run(renderer, view, 1);
            pages = renderer.virtual_shadow_counters(runner.frame()).value_or(VirtualShadowCounters{});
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
            if (name.starts_with("shadow cascade") || name.starts_with("renderer: shadow") || name.starts_with("renderer: virtual shadow") ||
                name.ends_with(": shadow pages"))
            {
                shadows += milliseconds / timed;
            }
        }
        if (&setting == &settings[3] || &setting == &settings.back())
        {
            for (const auto& [name, milliseconds] : totals)
            {
                std::println("  {:<52} {:8.3f} ms", name, milliseconds / timed);
            }
        }
        std::println("  {:<40} shade {:8.3f} ms, shadow maps {:8.3f} ms", setting.name, totals["measured view: shade"] / timed, shadows);
        if (setting.shadow.method == ShadowMethod::VIRTUAL)
        {
            std::println("  {:<40} last frame: {} pages requested, {} mapped, {} drawn, {} overflowed; {} draws", "", pages.requested_pages,
                         pages.mapped_pages, pages.rendered_pages, pages.overflowed_pages, pages.draws);
            EXPECT_EQ(pages.overflowed_pages, 0U);
            EXPECT_EQ(pages.rendered_pages > 0, setting.moving);
        }
        EXPECT_EQ(shadows > 0.0, setting.shadow.enabled);
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

// ------------------------------------------------------------------------------------------------------- virtual shadow maps

/// The analytic tests' scene for the virtual shadow map: a ground, a hovering box (moved by the caching test), a sphere, a masked
/// quad whose texels pass their cutoff and one whose texels do not, a box casting no shadow, a box far away and one high above.
struct AnalyticScene
{
    std::vector<Occluder> occluders{};
    std::vector<Occluder> casting_nothing{};
    InstanceHandle hovering{};
    Point hovering_size{.x = 1.2, .y = 0.6, .z = 1.2};
};

auto
build_analytic_scene(Scene& scene) -> AnalyticScene
{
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
        return scene.add_instance({.mesh = mesh,
                                   .material = material,
                                   .transform = {.translation = {.x = center.x, .y = center.y, .z = center.z}, .scale = scale},
                                   .flags = flags});
    };
    AnalyticScene made{};
    (void)place(ground, gray, {}, {.x = 1, .y = 1, .z = 1});
    made.hovering = place(box, red, {.x = -2.5, .y = 1.6, .z = -6.0}, {.x = 1.2F, .y = 0.6F, .z = 1.2F});
    (void)place(ball, blue, {.x = 1.5, .y = 1.5, .z = -8.0}, {.x = 1.6F, .y = 1.6F, .z = 1.6F});
    (void)place(sheet, cutout, {.x = 2.5, .y = 1.2, .z = -4.0}, {.x = 1, .y = 1, .z = 1});
    (void)place(sheet, clear, {.x = -1.0, .y = 1.2, .z = -3.0}, {.x = 1, .y = 1, .z = 1});
    (void)place(box, red, {.x = 0.0, .y = 1.6, .z = -11.0}, {.x = 1, .y = 1, .z = 1}, InstanceFlag::CASTS_NO_SHADOW);
    (void)place(box, red, {.x = 0.0, .y = 1.0, .z = -26.0}, {.x = 1.5F, .y = 1.5F, .z = 1.5F});
    (void)place(box, red, {.x = -9.0, .y = 14.0, .z = -16.0}, {.x = 2, .y = 2, .z = 2});
    made.occluders = {box_occluder({.x = -2.5, .y = 1.6, .z = -6.0}, made.hovering_size),
                      sphere_occluder({.x = 1.5, .y = 1.5, .z = -8.0}, 0.8, 64, 32),
                      box_occluder({.x = 2.5, .y = 1.2, .z = -4.0}, {.x = 1.6, .y = 0.0, .z = 1.6}),
                      box_occluder({.x = 0.0, .y = 1.0, .z = -26.0}, {.x = 1.5, .y = 1.5, .z = 1.5}),
                      box_occluder({.x = -9.0, .y = 14.0, .z = -16.0}, {.x = 2.0, .y = 2.0, .z = 2.0})};
    made.casting_nothing = {box_occluder({.x = -1.0, .y = 1.2, .z = -3.0}, {.x = 1.6, .y = 0.0, .z = 1.6}),
                            box_occluder({.x = 0.0, .y = 1.6, .z = -11.0}, {.x = 1.0, .y = 1.0, .z = 1.0})};
    return made;
}

/// The level of the virtual shadow map the shading reads a point from, as gfx/renderer/virtual_shadows.glsl picks it.
struct LevelChoice
{
    std::optional<std::uint32_t> level{};
    double texel_size{0.0};
    bool near_a_boundary{false}; // within a rounding margin of a level's texel size or window: either side may be taken
};

auto
choose_level(const GpuShadow& shadow,
             const GpuVirtualShadow& virtual_shadow,
             std::span<const GpuVirtualShadowLevel> levels,
             Point point,
             double footprint) -> LevelChoice
{
    const double margin = shadow.filter_radius + 1.5 + shadow.normal_bias + shadow.depth_bias;
    constexpr double TEXELS = double{RENDERER_VIRTUAL_LEVEL_PAGES} * RENDERER_VIRTUAL_PAGE_TEXELS;
    const Point right{.x = virtual_shadow.right[0], .y = virtual_shadow.right[1], .z = virtual_shadow.right[2]};
    const Point down{.x = virtual_shadow.down[0], .y = virtual_shadow.down[1], .z = virtual_shadow.down[2]};
    LevelChoice choice{};
    std::uint32_t level = 0;
    while (level + 1 < levels.size() && levels[level].texel_size < footprint)
    {
        ++level;
    }
    for (std::uint32_t index = 0; index + 1 < levels.size(); ++index)
    {
        choice.near_a_boundary = choice.near_a_boundary || std::abs(footprint / levels[index].texel_size - 1.0) < 1.0e-3;
    }
    for (; level < levels.size(); ++level)
    {
        const GpuVirtualShadowLevel& record = levels[level];
        const double u = (dot(point, right) - record.origin[0]) * record.inverse_texel_size;
        const double v = (dot(point, down) - record.origin[1]) * record.inverse_texel_size;
        const double room = std::min({u - margin, v - margin, TEXELS - margin - u, TEXELS - margin - v});
        choice.near_a_boundary = choice.near_a_boundary || std::abs(room) < 1.0;
        if (room >= 0.0)
        {
            choice.level = level;
            choice.texel_size = record.texel_size;
            return choice;
        }
    }
    return choice;
}

/// The color the SHADOW_CASCADES view tints a virtual level with (renderer_shade.comp: the cascades' four, then saturated hues a
/// golden-ratio turn apart).
auto
level_tint(std::uint32_t level) -> std::array<double, 3>
{
    const std::array<std::array<double, 3>, 4> tints{{{1.0, 0.25, 0.2}, {0.3, 0.9, 0.3}, {0.25, 0.45, 1.0}, {1.0, 0.85, 0.2}}};
    if (level < tints.size())
    {
        return tints[level];
    }
    const double hue = std::fmod(level * 0.618034, 1.0);
    std::array<double, 3> tint{};
    const std::array<double, 3> offsets{0.0, 2.0 / 3.0, 1.0 / 3.0};
    for (std::size_t channel = 0; channel < 3; ++channel)
    {
        const double turned = std::fmod(hue + offsets[channel], 1.0);
        tint[channel] = 0.25 + 0.75 * std::clamp(std::abs(turned * 6.0 - 3.0) - 1.0, 0.0, 1.0);
    }
    return tint;
}

/// The level the SHADOW_CASCADES view shows at a pixel (its tint), or nothing (gray: none).
auto
shown_level(const LitReadback& readback,
            std::size_t pixel,
            std::uint32_t levels) -> std::optional<std::uint32_t>
{
    const std::array<double, 3> color{readback.color[pixel * 4], readback.color[pixel * 4 + 1], readback.color[pixel * 4 + 2]};
    const double brightest = std::max({color[0], color[1], color[2], 1.0e-6});
    if (std::abs(color[0] - color[1]) + std::abs(color[1] - color[2]) < 1.0e-3)
    {
        return std::nullopt;
    }
    double best = std::numeric_limits<double>::max();
    std::optional<std::uint32_t> shown{};
    for (std::uint32_t level = 0; level < levels; ++level)
    {
        const std::array<double, 3> tint = level_tint(level);
        const double tint_brightest = std::max({tint[0], tint[1], tint[2]});
        double difference = 0.0;
        for (std::size_t channel = 0; channel < 3; ++channel)
        {
            difference += std::abs(color[channel] / brightest - tint[channel] / tint_brightest);
        }
        if (difference < best)
        {
            best = difference;
            shown = level;
        }
    }
    return shown;
}

/// What judging a virtual shadow map's factors against the analytic occluders found.
struct VirtualJudgement
{
    std::uint32_t shadowed{0};
    std::uint32_t lit{0};
    std::uint32_t unshadowed_casters{0};
    std::uint32_t tops{0};
    std::uint32_t levels_compared{0};
    std::array<std::uint32_t, RENDERER_MAXIMUM_VIRTUAL_LEVELS> per_level{};
    std::vector<std::string> failures{};
};

/// Judges each upward-facing pixel's shadow factor (and, when @p tints holds the SHADOW_CASCADES view, the level read): fully
/// shadowed where its ray toward the light passes through an occluder deeper than K texels of its level, fully lit where it misses
/// them by as much.
auto
judge_virtual(const Renderer& renderer,
              ViewHandle view,
              const LitReadback& factors,
              const LitReadback* tints,
              const AnalyticScene& analytic,
              Point toward,
              double k) -> VirtualJudgement
{
    const GpuShadow& shadow = renderer.shadow_constants();
    const GpuVirtualShadow& virtual_shadow = renderer.virtual_shadow_constants();
    const std::span<const GpuVirtualShadowLevel> levels = renderer.virtual_shadow_level_constants();
    const Unprojection unprojection{renderer.view_constants(view)};
    const Point origin{.x = renderer.origin().x, .y = renderer.origin().y, .z = renderer.origin().z};
    VirtualJudgement judged{};
    if ((shadow.flags & GPU_SHADOW_VIRTUAL) == 0 || levels.empty())
    {
        judged.failures.emplace_back("the frame drew no virtual shadow map");
        return judged;
    }
    for (std::uint32_t y = 0; y < unprojection.height; ++y)
    {
        for (std::uint32_t x = 0; x + 1 < unprojection.width; ++x)
        {
            const std::size_t pixel = factors.pixel(x, y);
            if (factors.visibility[pixel * 2] == 0 || factors.normal[pixel * 4 + 1] < 0.99F)
            {
                continue;
            }
            const double depth = factors.depth[pixel];
            const Point relative = unprojection.point(x, y, depth);
            const Point neighbor = unprojection.point(x + 1, y, depth);
            const Point world = relative + origin;
            const LevelChoice choice = choose_level(shadow, virtual_shadow, levels, relative, std::sqrt(dot(neighbor - relative, neighbor - relative)));
            if (choice.near_a_boundary)
            {
                continue;
            }
            if (world.y > 0.01)
            {
                ++judged.tops;
            }
            if (tints != nullptr)
            {
                const std::optional<std::uint32_t> shown = shown_level(*tints, pixel, static_cast<std::uint32_t>(levels.size()));
                ++judged.levels_compared;
                if (shown != choice.level)
                {
                    judged.failures.push_back(std::format("({}, {}): the levels' view shows {} where the CPU reads {}", x, y, shown ? static_cast<int>(*shown) : -1,
                                                          choice.level ? static_cast<int>(*choice.level) : -1));
                }
            }
            const float factor = factors.color[pixel * 4];
            if (!choice.level)
            {
                if (factor < 0.98F)
                {
                    judged.failures.push_back(std::format("({}, {}) beyond every level has the factor {:.3f}", x, y, factor));
                }
                continue;
            }
            ++judged.per_level[*choice.level];
            const double margin = k * choice.texel_size;
            const auto others = [&](const Occluder& occluder)
            {
                const double top = occluder.sphere ? occluder.minimum.y + occluder.radius : occluder.maximum.y;
                return world.y < 0.01 || world.y < top - 0.01;
            };
            const bool certainly_shadowed =
                std::ranges::any_of(analytic.occluders, [&](const Occluder& occluder) { return others(occluder) && occluder.hit(world, toward, -margin).has_value(); });
            const bool certainly_lit =
                std::ranges::none_of(analytic.occluders, [&](const Occluder& occluder) { return others(occluder) && occluder.hit(world, toward, margin).has_value(); });
            if (certainly_shadowed)
            {
                ++judged.shadowed;
                if (factor > 0.02F)
                {
                    judged.failures.push_back(std::format("({}, {}) at ({:.3f}, {:.3f}, {:.3f}), level {}, is behind an occluder but has the factor {:.3f}", x, y,
                                                          world.x, world.y, world.z, *choice.level, factor));
                }
            }
            else if (certainly_lit)
            {
                ++judged.lit;
                if (std::ranges::any_of(analytic.casting_nothing,
                                        [&](const Occluder& occluder) { return others(occluder) && occluder.hit(world, toward, -margin).has_value(); }))
                {
                    ++judged.unshadowed_casters;
                }
                if (factor < 0.98F)
                {
                    judged.failures.push_back(std::format("({}, {}) at ({:.3f}, {:.3f}, {:.3f}), level {}, sees the light but has the factor {:.3f}", x, y, world.x,
                                                          world.y, world.z, *choice.level, factor));
                }
            }
        }
    }
    return judged;
}

void
report_failures(const VirtualJudgement& judged,
                std::string_view context)
{
    for (std::size_t index = 0; index < std::min<std::size_t>(judged.failures.size(), 12); ++index)
    {
        ADD_FAILURE() << context << ": " << judged.failures[index];
    }
    EXPECT_TRUE(judged.failures.empty()) << context << ": " << judged.failures.size() << " pixels failed";
}

/// A virtual page: level, window page x and y.
using VirtualPage = std::array<int, 3>;

/// Pages renderer_virtual_mark.comp certainly asks for: for each surface pixel the CPU's level (and the next), the page holding its
/// biased point (the filter's corners, which the pass asks for, lie around it). Pixels near a level's boundary or a page's edge are
/// left out (rounding may take either side).
auto
certainly_requested_pages(const Renderer& renderer,
                          ViewHandle view,
                          const LitReadback& readback) -> std::set<VirtualPage>
{
    const GpuShadow& shadow = renderer.shadow_constants();
    const GpuVirtualShadow& virtual_shadow = renderer.virtual_shadow_constants();
    const std::span<const GpuVirtualShadowLevel> levels = renderer.virtual_shadow_level_constants();
    const Unprojection unprojection{renderer.view_constants(view)};
    const Point right{.x = virtual_shadow.right[0], .y = virtual_shadow.right[1], .z = virtual_shadow.right[2]};
    const Point down{.x = virtual_shadow.down[0], .y = virtual_shadow.down[1], .z = virtual_shadow.down[2]};
    const Point toward{.x = shadow.light_direction[0], .y = shadow.light_direction[1], .z = shadow.light_direction[2]};
    constexpr double PAGE = RENDERER_VIRTUAL_PAGE_TEXELS;
    std::set<VirtualPage> pages{};
    for (std::uint32_t y = 0; y < unprojection.height; ++y)
    {
        for (std::uint32_t x = 0; x + 1 < unprojection.width; ++x)
        {
            const std::size_t pixel = readback.pixel(x, y);
            if (readback.visibility[pixel * 2] == 0)
            {
                continue;
            }
            const double depth = readback.depth[pixel];
            const Point relative = unprojection.point(x, y, depth);
            const Point neighbor = unprojection.point(x + 1, y, depth);
            const LevelChoice choice = choose_level(shadow, virtual_shadow, levels, relative, std::sqrt(dot(neighbor - relative, neighbor - relative)));
            if (choice.near_a_boundary || !choice.level)
            {
                continue;
            }
            const Point normal = unit({.x = readback.normal[pixel * 4], .y = readback.normal[pixel * 4 + 1], .z = readback.normal[pixel * 4 + 2]});
            for (std::uint32_t level = *choice.level; level < std::min<std::uint32_t>(*choice.level + 2, static_cast<std::uint32_t>(levels.size())); ++level)
            {
                const GpuVirtualShadowLevel& record = levels[level];
                const Point biased = relative + normal * (shadow.normal_bias * record.texel_size) + toward * (shadow.depth_bias * record.texel_size);
                const double u = (dot(biased, right) - record.origin[0]) * record.inverse_texel_size;
                const double v = (dot(biased, down) - record.origin[1]) * record.inverse_texel_size;
                const double edge = std::min({std::abs(u / PAGE - std::round(u / PAGE)), std::abs(v / PAGE - std::round(v / PAGE))}) * PAGE;
                if (edge < 0.05)
                {
                    continue;
                }
                pages.insert({static_cast<int>(level), static_cast<int>(std::floor(u / PAGE)), static_cast<int>(std::floor(v / PAGE))});
            }
        }
    }
    return pages;
}

/// The pages renderer_virtual_pages.comp's invalidation flags for these spheres (each sphere's disk on the light's plane, a texel wider,
/// in every level), as it computes them.
auto
invalidated_pages(const Renderer& renderer,
                  std::span<const CasterChange> spheres) -> std::set<VirtualPage>
{
    const GpuVirtualShadow& virtual_shadow = renderer.virtual_shadow_constants();
    const std::span<const GpuVirtualShadowLevel> levels = renderer.virtual_shadow_level_constants();
    const Point right{.x = virtual_shadow.right[0], .y = virtual_shadow.right[1], .z = virtual_shadow.right[2]};
    const Point down{.x = virtual_shadow.down[0], .y = virtual_shadow.down[1], .z = virtual_shadow.down[2]};
    constexpr double PAGE = RENDERER_VIRTUAL_PAGE_TEXELS;
    constexpr double TEXELS = double{RENDERER_VIRTUAL_LEVEL_PAGES} * PAGE;
    std::set<VirtualPage> pages{};
    for (const CasterChange& sphere : spheres)
    {
        const Vector3 relative = sphere.center.relative_to(renderer.origin());
        const Point center{.x = relative.x, .y = relative.y, .z = relative.z};
        for (std::uint32_t level = 0; level < levels.size(); ++level)
        {
            const GpuVirtualShadowLevel& record = levels[level];
            const double u = (dot(center, right) - record.origin[0]) * record.inverse_texel_size;
            const double v = (dot(center, down) - record.origin[1]) * record.inverse_texel_size;
            const double reach = sphere.radius * record.inverse_texel_size + 1.0;
            if (u + reach < 0.0 || v + reach < 0.0 || u - reach >= TEXELS || v - reach >= TEXELS)
            {
                continue;
            }
            const auto page = [](double texel) { return std::clamp(static_cast<int>(std::floor(texel / PAGE)), 0, static_cast<int>(RENDERER_VIRTUAL_LEVEL_PAGES) - 1); };
            for (int y = page(v - reach); y <= page(v + reach); ++y)
            {
                for (int x = page(u - reach); x <= page(u + reach); ++x)
                {
                    pages.insert({static_cast<int>(level), x, y});
                }
            }
        }
    }
    return pages;
}

TEST_P(ShadowGpuTest, VirtualShadowsFallWhereAnalyticOccludersPutThem)
{
    // The cascade test's scene and suns with a virtual shadow map: every upward-facing pixel judged against the occluders at K texels
    // of the level the CPU picks from the levels' records (the filter's radius, a bilinear texel, the rasterization's half diagonal,
    // the normal bias's sideways move: 4.7 < K = 5), and the level the debug view shows compared with it. Ten levels: the view's
    // footprints (2.5 to 15 cm) read three of them.
    constexpr Extent EXTENT{.width = 480, .height = 270, .depth = 1};
    constexpr double K = 5.0;
    constexpr std::uint32_t LEVELS = 10;
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& scene = renderer.scene();
    const AnalyticScene analytic = build_analytic_scene(scene);
    const LightShadow settings{.enabled = true, .method = ShadowMethod::VIRTUAL, .contact_shadows = false, .virtual_levels = LEVELS};
    const LightHandle sun = scene.add_light({.kind = LightKind::DIRECTIONAL,
                                             .direction = normalized(Vector3{.x = 0.3F, .y = -1.0F, .z = 0.35F}),
                                             .intensity = 50000.0F,
                                             .shadow = settings});
    const auto view_description = [&](DebugView debug_view) { return shadow_view({.y = 6.0F, .z = 3.0F}, {.x = 0.5F, .z = -6.5F}, EXTENT, debug_view); };
    const ViewHandle view = renderer.add_view(view_description(DebugView::SHADOW_FACTOR));
    LitRunner runner{*m_device, EXTENT};

    const std::array directions{normalized(Vector3{.x = 0.3F, .y = -1.0F, .z = 0.35F}), normalized(Vector3{.x = 0.9F, .y = -0.75F, .z = 0.5F}),
                                normalized(Vector3{.x = 0.773F, .y = -0.259F, .z = 0.58F})};
    for (std::size_t configuration = 0; configuration < directions.size(); ++configuration)
    {
        LightDescription light = scene.light(sun);
        light.direction = directions[configuration];
        scene.update_light(sun, light);
        renderer.update_view(view, view_description(DebugView::SHADOW_FACTOR));
        const LitReadback factors = runner.run(renderer, view);
        const std::optional<VirtualShadowCounters> counters = renderer.virtual_shadow_counters(runner.frame());
        renderer.update_view(view, view_description(DebugView::SHADOW_CASCADES));
        const LitReadback tints = runner.run(renderer, view);
        ASSERT_EQ(renderer.statistics().virtual_shadow_levels, LEVELS);
        ASSERT_EQ(renderer.statistics().shadow_cascades, 0U);
        ASSERT_TRUE(counters.has_value());
        EXPECT_GT(counters->requested_pages, 0U);
        EXPECT_GE(counters->mapped_pages, counters->requested_pages);
        EXPECT_EQ(counters->overflowed_pages, 0U);
        EXPECT_EQ(counters->overflowed_draws, 0U);
        const Point toward = unit({.x = -light.direction.x, .y = -light.direction.y, .z = -light.direction.z});
        const VirtualJudgement judged = judge_virtual(renderer, view, factors, &tints, analytic, toward, K);
        std::println("sun {}: {} pages requested, {} mapped; {} pixels shadowed, {} lit ({} under instances casting nothing), {} on tops; per level {}", configuration,
                     counters->requested_pages, counters->mapped_pages, judged.shadowed, judged.lit, judged.unshadowed_casters, judged.tops,
                     std::span{judged.per_level}.first(LEVELS));
        report_failures(judged, std::format("sun {}", configuration));
        // The scene judges what it should (fewer pixels than with the cascades: the coarser texels leave more undecided).
        EXPECT_GT(judged.shadowed, 1000U);
        EXPECT_GT(judged.lit, 20000U);
        EXPECT_GT(judged.unshadowed_casters, 150U);
        EXPECT_GT(judged.tops, 300U);
        EXPECT_GT(judged.levels_compared, 20000U);
        // Several levels are judged: the pixels' footprints grow with distance.
        EXPECT_GE(std::ranges::count_if(judged.per_level, [](std::uint32_t count) { return count > 100U; }), 3);
        if (configuration == 0)
        {
            renderer.update_view(view, view_description(DebugView::SHADED));
            const LitReadback shaded = runner.run(renderer, view);
            expect_reference({.extent = EXTENT, .rgba = shaded.output}, "virtual_shadows_shaded", GetParam());
            expect_reference({.extent = EXTENT, .rgba = tints.output}, "virtual_shadows_levels", GetParam());
            renderer.update_view(view, view_description(DebugView::SHADOW_PAGES));
            const LitReadback pages = runner.run(renderer, view);
            expect_reference({.extent = EXTENT, .rgba = pages.output}, "virtual_shadows_pages", GetParam());
        }
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(ShadowGpuTest, VirtualPagesAreDrawnOnceAndAgainOnlyUnderWhatChanged)
{
    // Pages drawn once and kept: steady frames draw none. A moved instance (the hovering box, moved and grown into a 4 m slab) flags
    // every needed page under its old and new places' disks and draws again only those (fewer than the bound its two spheres give),
    // and the shadows stay right; so do they when the camera moves a little (the windows scroll: only newly needed pages drawn), when
    // it moves by a whole window of the coarsest level (every level wraps around: each slot now stands for a place 128 pages away, and
    // its old page must not show there) and when a mesh is added (every level reset).
    constexpr Extent EXTENT{.width = 480, .height = 270, .depth = 1};
    constexpr double K = 5.0;
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& scene = renderer.scene();
    AnalyticScene analytic = build_analytic_scene(scene);
    const Vector3 direction = normalized(Vector3{.x = 0.3F, .y = -1.0F, .z = 0.35F});
    (void)scene.add_light({.kind = LightKind::DIRECTIONAL,
                           .direction = direction,
                           .intensity = 50000.0F,
                           .shadow = {.enabled = true, .method = ShadowMethod::VIRTUAL, .contact_shadows = false}});
    const Point toward = unit({.x = -direction.x, .y = -direction.y, .z = -direction.z});
    Vector3 eye{.y = 6.0F, .z = 3.0F};
    Vector3 target{.x = 0.5F, .z = -6.5F};
    const ViewHandle view = renderer.add_view(shadow_view(eye, target, EXTENT, DebugView::SHADOW_FACTOR));
    LitRunner runner{*m_device, EXTENT};
    const auto frame_counters = [&](std::uint32_t frames) -> std::pair<LitReadback, VirtualShadowCounters>
    {
        LitReadback readback = runner.run(renderer, view, frames);
        const std::optional<VirtualShadowCounters> counters = renderer.virtual_shadow_counters(runner.frame());
        EXPECT_TRUE(counters.has_value());
        return {std::move(readback), counters.value_or(VirtualShadowCounters{})};
    };

    // A second, empty ground one coarsest window away along the light's right (horizontal: the depth along the light is the same).
    (void)frame_counters(1);
    const std::span<const GpuVirtualShadowLevel> first_levels = renderer.virtual_shadow_level_constants();
    const double window = static_cast<double>(first_levels.back().texel_size) * RENDERER_VIRTUAL_PAGE_TEXELS * RENDERER_VIRTUAL_LEVEL_PAGES;
    const std::array<float, 3> right = renderer.virtual_shadow_constants().right;
    const Vector3 away{.x = static_cast<float>(window * right[0]), .y = static_cast<float>(window * right[1]), .z = static_cast<float>(window * right[2])};
    {
        const MeshData far_ground = plane_mesh(80.0F, 8);
        const MeshHandle mesh = scene.add_mesh({.vertices = far_ground.vertices, .indices = far_ground.indices});
        const MaterialHandle gray = scene.add_material({.base_color = {.x = 0.6F, .y = 0.6F, .z = 0.6F, .w = 1.0F}, .roughness = 0.8F});
        (void)scene.add_instance({.mesh = mesh, .material = gray, .transform = {.translation = {.x = away.x, .y = away.y, .z = away.z - 6.5}}});
    }

    // Warm-up (the meshes' and materials' records reset every level; the first frame of a moved instance uploads it twice).
    (void)frame_counters(4);
    LitReadback steady{};
    for (std::uint32_t frame = 0; frame < 3; ++frame)
    {
        auto [readback, counters] = frame_counters(1);
        EXPECT_EQ(counters.rendered_pages, 0U) << "steady frame " << frame;
        EXPECT_EQ(counters.freed_pages, 0U) << "steady frame " << frame;
        EXPECT_EQ(counters.invalidated_pages, 0U) << "steady frame " << frame;
        EXPECT_GT(counters.requested_pages, 0U);
        EXPECT_FALSE(renderer.statistics().virtual_shadow_reset);
        if (frame == 2)
        {
            const VirtualJudgement judged = judge_virtual(renderer, view, readback, nullptr, analytic, toward, K);
            report_failures(judged, "steady frames");
            EXPECT_GT(judged.shadowed, 1000U);
            steady = std::move(readback);
        }
    }

    // The hovering box moved sideways and grown into a 4 m slab: the pages under its old and new places drawn again in that frame alone.
    const Point moved{.x = -1.0, .y = 1.4, .z = -7.0};
    const Point slab{.x = 4.0, .y = 0.3, .z = 4.0};
    const std::set<VirtualPage> needed = certainly_requested_pages(renderer, view, steady);
    scene.set_transform(analytic.hovering, {.translation = {.x = moved.x, .y = moved.y, .z = moved.z},
                                            .scale = {.x = static_cast<float>(slab.x), .y = static_cast<float>(slab.y), .z = static_cast<float>(slab.z)}});
    analytic.occluders[0] = box_occluder(moved, slab);
    {
        const auto [readback, counters] = frame_counters(1);
        EXPECT_EQ(renderer.statistics().virtual_shadow_invalidations, 2U);
        EXPECT_FALSE(renderer.statistics().virtual_shadow_reset);
        EXPECT_GT(counters.rendered_pages, 0U);
        // At least every page the last frame needed under the two spheres' disks (computed as the invalidation does), at most every page
        // under those disks in every level.
        const std::set<VirtualPage> covered = invalidated_pages(renderer, scene.caster_changes().spheres);
        const auto under = static_cast<std::uint32_t>(std::ranges::count_if(needed, [&](const VirtualPage& page) { return covered.contains(page); }));
        EXPECT_GE(counters.invalidated_pages, under);
        EXPECT_GE(under, 3U) << "the test's slab covers pages the view needs";
        EXPECT_LE(counters.invalidated_pages, covered.size());
        EXPECT_LT(counters.rendered_pages, counters.mapped_pages / 2);
        std::println("moved: {} pages invalidated ({} needed ones under the disks, {} pages under them), {} drawn, {} mapped, {} freed",
                     counters.invalidated_pages, under, covered.size(), counters.rendered_pages, counters.mapped_pages, counters.freed_pages);
        const VirtualJudgement judged = judge_virtual(renderer, view, readback, nullptr, analytic, toward, K);
        report_failures(judged, "the moved box's frame");
        EXPECT_GT(judged.shadowed, 1000U);
    }
    for (std::uint32_t frame = 0; frame < 2; ++frame)
    {
        const auto [readback, counters] = frame_counters(1);
        EXPECT_EQ(counters.rendered_pages, 0U) << "frame " << frame << " after the move";
    }

    // The camera moved 3 m sideways: the windows scroll; only pages newly needed are drawn, and the shadows stay right.
    eye.x += 3.0F;
    target.x += 3.0F;
    renderer.update_view(view, shadow_view(eye, target, EXTENT, DebugView::SHADOW_FACTOR));
    {
        const auto [readback, counters] = frame_counters(1);
        EXPECT_GT(counters.rendered_pages, 0U);
        EXPECT_LT(counters.rendered_pages, counters.requested_pages);
        const VirtualJudgement judged = judge_virtual(renderer, view, readback, nullptr, analytic, toward, K);
        report_failures(judged, "the moved camera's frame");
        EXPECT_GT(judged.shadowed, 800U);
    }

    // The camera moved by the coarsest level's window along the light's right: every level's window wraps around (the same slots,
    // each now standing for a place a whole number of windows away). The pages held for the old place are given back and the new
    // place's drawn: its empty ground is lit.
    eye = eye + away;
    target = target + away;
    renderer.update_view(view, shadow_view(eye, target, EXTENT, DebugView::SHADOW_FACTOR));
    {
        const std::uint64_t level_resets = renderer.statistics().virtual_shadow_level_resets;
        const auto [readback, counters] = frame_counters(1);
        EXPECT_FALSE(renderer.statistics().virtual_shadow_reset);
        EXPECT_EQ(renderer.statistics().virtual_shadow_level_resets, level_resets) << "the depth along the light did not change";
        EXPECT_GT(counters.requested_pages, 0U);
        EXPECT_EQ(counters.rendered_pages, counters.requested_pages) << "every page the new place needs is drawn";
        std::println("a window away: {} pages requested, {} drawn, {} freed", counters.requested_pages, counters.rendered_pages, counters.freed_pages);
        const VirtualJudgement judged = judge_virtual(renderer, view, readback, nullptr, analytic, toward, K);
        report_failures(judged, "a window away");
        EXPECT_GT(judged.lit, 20000U);
        EXPECT_EQ(judged.shadowed, 0U);
    }

    // A mesh added (its record uploaded): every level reset; the shadows right again.
    const MeshData cube = cube_mesh();
    (void)scene.add_mesh({.vertices = cube.vertices, .indices = cube.indices});
    {
        const auto [readback, counters] = frame_counters(1);
        EXPECT_TRUE(renderer.statistics().virtual_shadow_reset);
        EXPECT_GE(counters.rendered_pages, counters.requested_pages);
        const VirtualJudgement judged = judge_virtual(renderer, view, readback, nullptr, analytic, toward, K);
        report_failures(judged, "the reset frame");
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(ShadowGpuTest, VirtualLevelsFollowTheCameraAlongTheLight)
{
    // Twelve levels from 1 m (the coarsest 2048 m around the camera) over a box hovering near the ground and a box floating 400 m up
    // along the light (beyond level 6's depth range: its casters' depth must be clamped). The camera moves 145 m along the light
    // (toward it: the windows do not scroll, only the depths change; the levels of a radius up to 64 m move their depth ranges, those
    // alone reset; level 6's new center is 128 m along the light) and back (levels 0 to 5 move back; level 6 does not: the camera is
    // within two radii of its center). The pixels near the camera read levels 6 to 8: level 6's pages, drawn with its old range,
    // were given back and are drawn again with a range centered 128 m away. The shadows are judged at each place.
    constexpr Extent EXTENT{.width = 480, .height = 270, .depth = 1};
    constexpr double K = 5.0;
    constexpr std::uint32_t LEVELS = 12;
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& scene = renderer.scene();
    const MeshData ground_mesh = plane_mesh(1000.0F, 8);
    const MeshData cube = cube_mesh();
    const MeshHandle ground = scene.add_mesh({.vertices = ground_mesh.vertices, .indices = ground_mesh.indices});
    const MeshHandle box = scene.add_mesh({.vertices = cube.vertices, .indices = cube.indices});
    const MaterialHandle gray = scene.add_material({.base_color = {.x = 0.6F, .y = 0.6F, .z = 0.6F, .w = 1.0F}, .roughness = 0.8F});
    (void)scene.add_instance({.mesh = ground, .material = gray});
    const Point center{.x = 0.0, .y = 0.35, .z = -1.0};
    const Point size{.x = 0.3, .y = 0.1, .z = 0.3};
    (void)scene.add_instance({.mesh = box,
                              .material = gray,
                              .transform = {.translation = {.x = center.x, .y = center.y, .z = center.z},
                                            .scale = {.x = static_cast<float>(size.x), .y = static_cast<float>(size.y), .z = static_cast<float>(size.z)}}});
    const Vector3 direction = normalized(Vector3{.x = 0.3F, .y = -1.0F, .z = 0.35F});
    const Point toward = unit({.x = -direction.x, .y = -direction.y, .z = -direction.z});
    // The floating box: its shadow falls around (-0.5, 0, -0.8), 1.7 m from the camera, where the pixels read level 6.
    const Point high = Point{.x = -0.5, .y = 0.0, .z = -0.8} + toward * 400.0;
    const Point high_size{.x = 0.6, .y = 0.6, .z = 0.6};
    (void)scene.add_instance({.mesh = box,
                              .material = gray,
                              .transform = {.translation = {.x = high.x, .y = high.y, .z = high.z},
                                            .scale = {.x = static_cast<float>(high_size.x), .y = static_cast<float>(high_size.y), .z = static_cast<float>(high_size.z)}}});
    AnalyticScene analytic{};
    analytic.occluders = {box_occluder(center, size), box_occluder(high, high_size)};
    (void)scene.add_light({.kind = LightKind::DIRECTIONAL,
                           .direction = direction,
                           .intensity = 50000.0F,
                           .shadow = {.enabled = true, .method = ShadowMethod::VIRTUAL, .contact_shadows = false, .virtual_levels = LEVELS, .virtual_radius = 1.0F}});
    const Vector3 target{.y = 0.0F, .z = -1.2F};
    const Vector3 near_eye{.y = 1.2F, .z = 0.3F};
    const Vector3 far_eye{.x = near_eye.x + static_cast<float>(145.0 * toward.x),
                          .y = near_eye.y + static_cast<float>(145.0 * toward.y),
                          .z = near_eye.z + static_cast<float>(145.0 * toward.z)};
    const ViewHandle view = renderer.add_view(shadow_view(near_eye, target, EXTENT, DebugView::SHADOW_FACTOR));
    LitRunner runner{*m_device, EXTENT};
    const std::array eyes{near_eye, far_eye, near_eye};
    std::vector<float> centers{};
    std::vector<float> first_centers{};
    std::uint64_t level_resets = 0;
    for (std::size_t place = 0; place < eyes.size(); ++place)
    {
        renderer.update_view(view, shadow_view(eyes[place], target, EXTENT, DebugView::SHADOW_FACTOR));
        // Warm-up frames at the first place (new instances' settling invalidates the pages under them; here, every page the view needs).
        const LitReadback readback = runner.run(renderer, view, place == 0 ? 4 : 1);
        const std::optional<VirtualShadowCounters> counters = renderer.virtual_shadow_counters(runner.frame());
        ASSERT_TRUE(counters.has_value());
        EXPECT_EQ(counters->overflowed_pages, 0U);
        const std::span<const GpuVirtualShadowLevel> levels = renderer.virtual_shadow_level_constants();
        ASSERT_EQ(levels.size(), LEVELS);
        const VirtualJudgement judged = judge_virtual(renderer, view, readback, nullptr, analytic, toward, K);
        // The levels whose depth range moved since the last place, and the pixels judged in them.
        std::uint32_t moved = 0;
        std::uint32_t judged_in_moved = 0;
        for (std::uint32_t level = 0; level < LEVELS && !centers.empty(); ++level)
        {
            if (levels[level].depth_center != centers[level])
            {
                ++moved;
            }
            // Pixels read from a level whose range is not the one it had when the camera was here first.
            judged_in_moved += levels[level].depth_center != first_centers[level] ? judged.per_level[level] : 0U;
        }
        std::println("camera {} m along the light: {} pages requested, {} drawn; {} pixels shadowed, {} lit; per level {}; {} levels moved ({} pixels judged in them), {} level resets",
                     place == 1 ? 145 : 0, counters->requested_pages, counters->rendered_pages, judged.shadowed, judged.lit, std::span{judged.per_level}.first(LEVELS),
                     moved, judged_in_moved, renderer.statistics().virtual_shadow_level_resets);
        report_failures(judged, std::format("camera {} m along the light", place == 1 ? 145 : 0));
        EXPECT_GT(judged.lit, 5000U);
        if (place != 1)
        {
            EXPECT_GT(judged.shadowed, 300U);
        }
        if (place > 0)
        {
            EXPECT_FALSE(renderer.statistics().virtual_shadow_reset) << "only levels reset";
            EXPECT_GE(moved, place == 1 ? 7U : 6U);
            EXPECT_EQ(renderer.statistics().virtual_shadow_level_resets, level_resets + moved);
        }
        if (place == 2)
        {
            EXPECT_GT(judged_in_moved, 1000U) << "the pixels near the camera read a level drawn again with its new depth range";
            EXPECT_GT(counters->rendered_pages, 0U);
        }
        level_resets = renderer.statistics().virtual_shadow_level_resets;
        centers.clear();
        for (const GpuVirtualShadowLevel& level : levels)
        {
            centers.push_back(level.depth_center);
        }
        if (place == 0)
        {
            first_centers = centers;
        }
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(ShadowGpuTest, VirtualLevelsMeetWhereTheirWindowsEnd)
{
    // A narrow view (0.77°) from 30 m up onto the ground 163 to 178 m away: the pixels' footprints are small for their distance, so the level
    // they pick by footprint often does not hold them and they read a coarser level, some near its window's edge, where the filter's
    // taps must stay inside it. A level's window edge crosses the picture: the level each pixel reads (with its room for the filter)
    // is compared with the CPU's, and the shadows of boxes standing there are judged.
    constexpr Extent EXTENT{.width = 480, .height = 270, .depth = 1};
    constexpr double K = 5.0;
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& scene = renderer.scene();
    const MeshData ground_mesh = plane_mesh(1000.0F, 16);
    const MeshData cube = cube_mesh();
    const MeshHandle ground = scene.add_mesh({.vertices = ground_mesh.vertices, .indices = ground_mesh.indices});
    const MeshHandle box = scene.add_mesh({.vertices = cube.vertices, .indices = cube.indices});
    const MaterialHandle gray = scene.add_material({.base_color = {.x = 0.6F, .y = 0.6F, .z = 0.6F, .w = 1.0F}, .roughness = 0.8F});
    (void)scene.add_instance({.mesh = ground, .material = gray});
    AnalyticScene analytic{};
    for (std::uint32_t index = 0; index < 12; ++index)
    {
        const Point center{.x = 1.2 * (static_cast<double>(index % 3) - 1.0), .y = 1.0, .z = -165.0 - 3.0 * static_cast<double>(index / 3)};
        const Point size{.x = 0.8, .y = 0.6, .z = 0.8};
        (void)scene.add_instance({.mesh = box,
                                  .material = gray,
                                  .transform = {.translation = {.x = center.x, .y = center.y, .z = center.z},
                                                .scale = {.x = static_cast<float>(size.x), .y = static_cast<float>(size.y), .z = static_cast<float>(size.z)}}});
        analytic.occluders.push_back(box_occluder(center, size));
    }
    const Vector3 direction = normalized(Vector3{.x = 0.3F, .y = -1.0F, .z = 0.35F});
    (void)scene.add_light({.kind = LightKind::DIRECTIONAL,
                           .direction = direction,
                           .intensity = 50000.0F,
                           .shadow = {.enabled = true, .method = ShadowMethod::VIRTUAL, .contact_shadows = false}});
    const Point toward = unit({.x = -direction.x, .y = -direction.y, .z = -direction.z});
    const auto narrow = [&](DebugView debug_view)
    {
        ViewDescription description = shadow_view({.y = 30.0F}, {.y = 0.0F, .z = -170.0F}, EXTENT, debug_view);
        std::get<camera::PerspectiveProjection>(description.camera.projection).vertical_field_of_view = 0.0135F;
        return description;
    };
    const ViewHandle view = renderer.add_view(narrow(DebugView::SHADOW_FACTOR));
    LitRunner runner{*m_device, EXTENT};
    const LitReadback factors = runner.run(renderer, view);
    const std::optional<VirtualShadowCounters> counters = renderer.virtual_shadow_counters(runner.frame());
    renderer.update_view(view, narrow(DebugView::SHADOW_CASCADES));
    const LitReadback tints = runner.run(renderer, view);
    ASSERT_TRUE(counters.has_value());
    EXPECT_EQ(counters->overflowed_pages, 0U);
    const VirtualJudgement judged = judge_virtual(renderer, view, factors, &tints, analytic, toward, K);

    // Pixels whose point lies within twice the filter's room of the window's edge of the level they read.
    const GpuShadow& shadow = renderer.shadow_constants();
    const GpuVirtualShadow& virtual_shadow = renderer.virtual_shadow_constants();
    const std::span<const GpuVirtualShadowLevel> levels = renderer.virtual_shadow_level_constants();
    const Unprojection unprojection{renderer.view_constants(view)};
    const Point right{.x = virtual_shadow.right[0], .y = virtual_shadow.right[1], .z = virtual_shadow.right[2]};
    const Point down{.x = virtual_shadow.down[0], .y = virtual_shadow.down[1], .z = virtual_shadow.down[2]};
    const double margin = shadow.filter_radius + 1.5 + shadow.normal_bias + shadow.depth_bias;
    constexpr double TEXELS = double{RENDERER_VIRTUAL_LEVEL_PAGES} * RENDERER_VIRTUAL_PAGE_TEXELS;
    std::uint32_t near_edges = 0;
    std::uint32_t picked_coarser = 0;
    for (std::uint32_t y = 0; y < unprojection.height; ++y)
    {
        for (std::uint32_t x = 0; x + 1 < unprojection.width; ++x)
        {
            const std::size_t pixel = factors.pixel(x, y);
            if (factors.visibility[pixel * 2] == 0)
            {
                continue;
            }
            const double depth = factors.depth[pixel];
            const Point relative = unprojection.point(x, y, depth);
            const Point neighbor = unprojection.point(x + 1, y, depth);
            const double footprint = std::sqrt(dot(neighbor - relative, neighbor - relative));
            const LevelChoice choice = choose_level(shadow, virtual_shadow, levels, relative, footprint);
            if (!choice.level || choice.near_a_boundary)
            {
                continue;
            }
            const GpuVirtualShadowLevel& record = levels[*choice.level];
            const double u = (dot(relative, right) - record.origin[0]) * record.inverse_texel_size;
            const double v = (dot(relative, down) - record.origin[1]) * record.inverse_texel_size;
            const double room = std::min({u, v, TEXELS - u, TEXELS - v});
            near_edges += room < 2.0 * margin ? 1U : 0U;
            picked_coarser += *choice.level > 0 && levels[*choice.level - 1].texel_size >= footprint ? 1U : 0U;
        }
    }
    std::println("{} pages requested; {} pixels shadowed, {} lit, {} levels compared; {} near their level's window edge, {} read a coarser "
                 "level than their footprint asks; per level {}",
                 counters->requested_pages, judged.shadowed, judged.lit, judged.levels_compared, near_edges, picked_coarser,
                 std::span{judged.per_level}.first(DEFAULT_VIRTUAL_SHADOW_LEVELS));
    report_failures(judged, "the narrow view");
    EXPECT_GT(near_edges, 200U) << "the test's view crosses windows' edges";
    EXPECT_GT(picked_coarser, 10000U);
    EXPECT_GT(judged.shadowed, 300U);
    EXPECT_GT(judged.lit, 20000U);
    EXPECT_TRUE(take_validation_messages().empty());
}

} // namespace
