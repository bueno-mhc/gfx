// The renderer's ray-traced effects (render-design.md R10c) on every GPU of the machine, with both tracers where the GPU has ray
// queries, the validation layers and synchronization validation: each pixel's shadow ray and ambient occlusion rays rebuilt on the CPU
// from the depth and normals read back (renderer_traced.glsl's operations, in double) and cast exactly (CpuScene) — every clear verdict
// the GPU's; the blurs against their CPU reference; mirror reflections of unlit objects, behind the camera too; the shading reading
// the traced images; the fallbacks without a tracer, and the shadow maps left out when every view traces its shadows.
#include <gtest/gtest.h>

#include "lit_reader.hpp"
#include "tracing_test_support.hpp"

import render_graph_examples.image;

namespace
{

using namespace gfx::tests::renderer_gpu;
using namespace gfx::tests::renderer_lit;
using namespace gfx::tests::renderer_tracing;
using render_graph_examples::RgbaImage;

// How far a GPU's ray origin may be from the CPU's, per meter of the point's distance from the frame's origin and the camera: the
// position read back from the depth by a float inverse projection.
constexpr double ORIGIN_ERROR = 4.0e-6;
// How far a GPU's ray direction may turn from the CPU's (radians): its transcendental functions and the float basis.
constexpr double DIRECTION_ERROR = 8.0e-6;
// Below this cosine between a pixel's normal and the light, the GPU's float dot product may decide either way.
constexpr double FACING_MARGIN = 1.0e-4;

/// Copies a one-layer texture of the frame's graph (level 0) into a host buffer.
class ImageReader
{
public:
    ImageReader(Device& device,
                Extent extent,
                std::uint32_t texel_bytes)
        : m_extent{extent}
        , m_buffer{device.create_buffer({.size = std::uint64_t{extent.width} * extent.height * texel_bytes,
                                         .usage = BufferUsage::TRANSFER_DESTINATION,
                                         .location = MemoryLocation::HOST_READBACK,
                                         .bindless = false,
                                         .debug_name = "test: image read back"})}
    {
    }

    void declare(RenderGraph& graph,
                 GraphTexture texture)
    {
        ImportedBuffer imported = ImportedBuffer::of(*m_buffer);
        imported.initial_state = ResourceState::UNDEFINED;
        imported.final_state = ResourceState::HOST_READ;
        const GraphBuffer buffer = graph.import_buffer(imported);
        struct Read
        {
            GraphTexture texture{};
            GraphBuffer buffer{};
        };
        graph.add_transfer_pass<Read>(
            "test: image read back",
            [&](PassBuilder& pass, Read& data)
            {
                data.texture = texture;
                pass.read(texture, ResourceState::TRANSFER_SOURCE);
                data.buffer = pass.write(buffer, ResourceState::TRANSFER_DESTINATION);
            },
            [extent = m_extent](const Read& data, PassContext& context, TransferRecorder& recorder)
            {
                const std::array region{BufferImageCopyRegion{.image_extent = extent}};
                recorder.copy_image_to_buffer(context.image(data.texture), ImageLayout::TRANSFER_SOURCE, context.buffer(data.buffer), region);
            });
    }

    [[nodiscard]] auto floats() const -> std::vector<float>
    {
        m_buffer->invalidate_mapped_range();
        const std::span<const std::byte> bytes = m_buffer->mapped_memory();
        std::vector<float> values(bytes.size() / 4);
        std::memcpy(values.data(), bytes.data(), values.size() * 4);
        return values;
    }

    [[nodiscard]] auto halves() const -> std::vector<float>
    {
        m_buffer->invalidate_mapped_range();
        const std::span<const std::byte> bytes = m_buffer->mapped_memory();
        std::vector<float> values(bytes.size() / 2);
        for (std::size_t index = 0; index < values.size(); ++index)
        {
            std::uint16_t bits = 0;
            std::memcpy(&bits, bytes.data() + index * 2, 2);
            values[index] = lit_half_to_float(bits);
        }
        return values;
    }

private:
    Extent m_extent{};
    std::unique_ptr<Buffer> m_buffer{};
};

/// What a frame of the traced tests reads back (an empty list: the image was not made).
struct TracedReadback
{
    LitReadback lit{};
    std::vector<float> shadow_rays{}; // one per pixel: the shadow rays before any blur
    std::vector<float> shadows{};     // one per pixel: as the shading read them
    std::vector<float> occlusion_rays{};
    std::vector<float> occlusion{};
    std::vector<float> reflections{}; // RGBA per pixel
};

/// Runs frames of a renderer's view, reading back the G-buffer and the traced images of the last.
class TracedRunner
{
public:
    TracedRunner(Device& device,
                 Extent extent)
        : m_graph{device, {.frames_in_flight = 2, .reference_extent = extent, .debug_name = "traced test graph"}}
        , m_lit{device, extent}
        , m_shadow_rays{device, extent, 4}
        , m_shadows{device, extent, 4}
        , m_occlusion_rays{device, extent, 4}
        , m_occlusion{device, extent, 4}
        , m_reflections{device, extent, 8}
    {
    }

    ~TracedRunner()
    {
        m_graph.wait_idle();
    }

    TracedRunner(const TracedRunner&) = delete;
    auto operator=(const TracedRunner&) -> TracedRunner& = delete;

    [[nodiscard]] auto graph() noexcept -> RenderGraph&
    {
        return m_graph;
    }

    auto run(Renderer& renderer,
             ViewHandle view,
             std::uint32_t frames) -> TracedReadback
    {
        ViewOutputs outputs{};
        for (std::uint32_t frame = 0; frame < frames; ++frame)
        {
            ++m_frame;
            m_graph.begin_frame(m_frame);
            renderer.declare(m_graph);
            outputs = renderer.outputs(view);
            m_lit.declare(m_graph, outputs);
            if (outputs.traced_shadows.is_valid())
            {
                m_shadow_rays.declare(m_graph, outputs.traced_shadow_rays.is_valid() ? outputs.traced_shadow_rays : outputs.traced_shadows);
                m_shadows.declare(m_graph, outputs.traced_shadows);
            }
            if (outputs.ambient_occlusion.is_valid())
            {
                m_occlusion_rays.declare(m_graph, outputs.ambient_occlusion_horizons);
                m_occlusion.declare(m_graph, outputs.ambient_occlusion);
            }
            if (outputs.reflections.is_valid())
            {
                m_reflections.declare(m_graph, outputs.reflections);
            }
            m_graph.execute();
            m_graph.wait_idle();
        }
        TracedReadback readback{.lit = m_lit.read()};
        if (outputs.traced_shadows.is_valid())
        {
            readback.shadow_rays = m_shadow_rays.floats();
            readback.shadows = m_shadows.floats();
        }
        if (outputs.ambient_occlusion.is_valid())
        {
            readback.occlusion_rays = m_occlusion_rays.floats();
            readback.occlusion = m_occlusion.floats();
        }
        if (outputs.reflections.is_valid())
        {
            readback.reflections = m_reflections.halves();
        }
        return readback;
    }

private:
    RenderGraph m_graph;
    LitReader m_lit;
    ImageReader m_shadow_rays;
    ImageReader m_shadows;
    ImageReader m_occlusion_rays;
    ImageReader m_occlusion;
    ImageReader m_reflections;
    std::uint64_t m_frame{0};
};

// ------------------------------------------------------------------------------------------- renderer_traced.glsl's rays, in double

auto
normalize(const Double3& value) -> Double3
{
    const double size = length(value);
    return {value[0] / size, value[1] / size, value[2] / size};
}

auto
scaled(const Double3& value,
       double factor) -> Double3
{
    return {value[0] * factor, value[1] * factor, value[2] * factor};
}

auto
added(const Double3& a,
      const Double3& b) -> Double3
{
    return {a[0] + b[0], a[1] + b[1], a[2] + b[2]};
}

/// basis(): an orthonormal basis around unit @p n (Duff et al. 2017).
auto
basis(const Double3& n) -> std::pair<Double3, Double3>
{
    const double sign_z = n[2] >= 0.0 ? 1.0 : -1.0;
    const double a = -1.0 / (sign_z + n[2]);
    const double b = n[0] * n[1] * a;
    return {{1.0 + sign_z * n[0] * n[0] * a, sign_z * b, -sign_z * n[0]}, {b, sign_z + n[1] * n[1] * a, -n[1]}};
}

/// cone_direction(): the ray toward @p toward within half-angle @p radius at the disk's stratum @p stratum of 16.
auto
cone_direction(const Double3& toward,
               double radius,
               std::uint32_t stratum) -> Double3
{
    if (!(radius > 0.0))
    {
        return toward;
    }
    const double u = ((stratum & 3U) + 0.5) / 4.0;
    const double v = ((stratum >> 2U) + 0.5) / 4.0;
    const auto [tangent, bitangent] = basis(toward);
    const double r = std::sqrt(u) * std::tan(radius);
    const double angle = 2.0 * std::numbers::pi * v;
    return normalize(added(toward, scaled(added(scaled(tangent, std::cos(angle)), scaled(bitangent, std::sin(angle))), r)));
}

/// cosine_direction(): the cosine-weighted ray about @p normal at stratum @p stratum of an 8 × 8 grid.
auto
cosine_direction(const Double3& normal,
                 std::uint32_t stratum) -> Double3
{
    const double u = ((stratum & 7U) + 0.5) / 8.0;
    const double v = ((stratum >> 3U) + 0.5) / 8.0;
    const auto [tangent, bitangent] = basis(normal);
    const double r = std::sqrt(u);
    const double angle = 2.0 * std::numbers::pi * v;
    return added(added(scaled(tangent, r * std::cos(angle)), scaled(bitangent, r * std::sin(angle))), scaled(normal, std::sqrt(std::max(1.0 - u, 0.0))));
}

/// The position (relative to the frame's origin) of pixel @p x, @p y at reversed depth @p depth, in double.
auto
pixel_position(const GpuView& view,
               std::uint32_t x,
               std::uint32_t y,
               float depth) -> Double3
{
    const double device_x = (x + 0.5) / view.width * 2.0 - 1.0;
    const double device_y = (y + 0.5) / view.height * 2.0 - 1.0;
    const std::array<double, 4> input{device_x, device_y, depth, 1.0};
    std::array<double, 4> point{};
    for (std::size_t row = 0; row < 4; ++row)
    {
        for (std::size_t column = 0; column < 4; ++column)
        {
            point[row] += static_cast<double>(view.inverse_view_projection[column * 4 + row]) * input[column];
        }
    }
    return {point[0] / point[3], point[1] / point[3], point[2] / point[3]};
}

/// A pixel's surface as renderer_traced.glsl reads it: its position, normal, and where its rays start.
struct PixelSurface
{
    Double3 position{};
    Double3 normal{};
    Double3 origin{};
    double origin_error = 0.0;
    float roughness = 0.0F;
};

auto
pixel_surface(const GpuView& view,
              const LitReadback& readback,
              std::uint32_t x,
              std::uint32_t y) -> PixelSurface
{
    const std::size_t pixel = readback.pixel(x, y);
    PixelSurface surface{};
    surface.position = pixel_position(view, x, y, readback.depth[pixel]);
    surface.normal = normalize({readback.normal[pixel * 4], readback.normal[pixel * 4 + 1], readback.normal[pixel * 4 + 2]});
    surface.roughness = readback.normal[pixel * 4 + 3];
    const Double3 camera{view.camera_position[0], view.camera_position[1], view.camera_position[2]};
    const double distance = length(sub(surface.position, camera));
    surface.origin = added(surface.position, scaled(surface.normal, static_cast<double>(RENDERER_RAY_OFFSET) + static_cast<double>(RENDERER_RAY_OFFSET_SLOPE) * distance));
    surface.origin_error = ORIGIN_ERROR * (1.0 + length(surface.position) + distance);
    return surface;
}

auto
make_ray(const Double3& origin,
         const Double3& direction,
         double t_max) -> Ray
{
    return {.origin = {static_cast<float>(origin[0]), static_cast<float>(origin[1]), static_cast<float>(origin[2])},
            .t_min = 0.0F,
            .direction = {static_cast<float>(direction[0]), static_cast<float>(direction[1]), static_cast<float>(direction[2])},
            .t_max = static_cast<float>(t_max)};
}

/// A ray the CPU casts from a double origin and direction (the Ray's floats hold them for the caster: it reads them back in double).
struct ExactRay
{
    Double3 origin{};
    Double3 direction{};
    double t_max = 0.0;
};

/// Whether @p ray is blocked within its range among the instances of @p mask: true, false, or nothing clear.
auto
blocked(const CpuScene& cpu,
        const ExactRay& ray,
        std::uint32_t mask,
        double origin_error) -> std::optional<bool>
{
    // The caster reads the ray's floats: the float origin and direction differ from the double ones by their rounding, which the
    // margins (origin error, direction error) also cover.
    const CpuCast cast = cpu.cast(make_ray(ray.origin, ray.direction, ray.t_max), mask, origin_error + 1.0e-7 * (1.0 + length(ray.origin)), DIRECTION_ERROR);
    if (cast.found)
    {
        return true;
    }
    if (!cast.possible)
    {
        return false;
    }
    return std::nullopt;
}

/// The test scene's meshes by their first index in the renderer's pool (CpuScene's lookup).
auto
meshes_by_first_index(const TestScene& world,
                      const Scene& scene) -> std::map<std::uint32_t, const MeshData*>
{
    std::map<std::uint32_t, const MeshData*> found{};
    for (std::size_t mesh = 0; mesh < world.meshes.size(); ++mesh)
    {
        found[scene.mesh_record(world.meshes[mesh]).first_index] = &world.data[mesh];
    }
    return found;
}

class TracedGpuTest : public RendererGpuTest
{
protected:
    /// Ray queries requested where the GPU has them (the software tracer runs everywhere).
    [[nodiscard]] auto required_features() const -> std::vector<DeviceFeature> override
    {
        std::vector<DeviceFeature> features{DeviceFeature::DRAW_INDIRECT_COUNT, DeviceFeature::MULTI_DRAW_INDIRECT,
                                            DeviceFeature::DRAW_INDIRECT_FIRST_INSTANCE, DeviceFeature::GEOMETRY_SHADER,
                                            DeviceFeature::DEPTH_CLAMP, DeviceFeature::SHADER_CLIP_DISTANCE};
        if (m_physical_device->supports(DeviceFeature::RAY_QUERY))
        {
            features.push_back(DeviceFeature::RAY_QUERY);
        }
        return features;
    }

    void SetUp() override
    {
        RendererGpuTest::SetUp();
        m_ray_queries = m_device != nullptr && m_device->enabled(DeviceFeature::RAY_QUERY);
    }

    /// The tracers this GPU runs (software everywhere, ray queries where it has them).
    [[nodiscard]] auto methods() const -> std::vector<TraceMethod>
    {
        std::vector<TraceMethod> found{TraceMethod::SOFTWARE};
        if (m_ray_queries)
        {
            found.push_back(TraceMethod::HARDWARE);
        }
        return found;
    }

    [[nodiscard]] static auto traced_description(TraceMethod method,
                                                 std::uint32_t views = 1) -> RendererDescription
    {
        RendererDescription description = renderer_description(views);
        description.scene.maximum_trace_words = 1U << 20U;
        description.tracing = method;
        return description;
    }

    bool m_ray_queries{false};
};

INSTANTIATE_TEST_SUITE_P(Gpu,
                         TracedGpuTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

auto
traced_view(Vector3 eye,
            Vector3 target,
            Extent extent) -> ViewDescription
{
    return {.camera = test_camera(eye, target, static_cast<float>(extent.width) / static_cast<float>(extent.height)),
            .extent = extent,
            .culling = CullingMode::FRUSTUM_AND_OCCLUSION,
            .ambient_occlusion = AmbientOcclusionMethod::RAY_TRACED,
            .ambient_occlusion_radius = 1.5F,
            .reflections = ReflectionMethod::RAY_TRACED,
            .shadows = ShadowSource::RAY_TRACED,
            .debug_name = "traced test view"};
}

/// Counts of a check's verdicts.
struct Verdicts
{
    std::size_t clear = 0;
    std::size_t unclear = 0;
    std::size_t wrong = 0;
    std::size_t blocked = 0;
};

// ------------------------------------------------------------------------------------------------------------ shadows, occlusion

TEST_P(TracedGpuTest, ShadowAndOcclusionRaysMeetWhatTheCpuCastsMeet)
{
    constexpr Extent EXTENT{.width = 160, .height = 96, .depth = 1};
    constexpr float ANGULAR_RADIUS = 0.03F;
    std::vector<std::vector<float>> by_method{};
    for (const TraceMethod method : methods())
    {
        const std::string tracer{to_string(method)};
        Renderer renderer{*m_device, traced_description(method)};
        TestScene world{};
        world.build(renderer.scene());
        LightDescription sun = renderer.scene().light(world.sun);
        sun.radius = ANGULAR_RADIUS;
        sun.shadow = {.enabled = true};
        renderer.scene().update_light(world.sun, sun);
        // The front cube casts no shadow (shadow rays pass it; occlusion rays do not).
        constexpr std::array<float, 3> SHADOWLESS{3.0F, 0.8F, -5.0F};
        const auto casts_shadow = [&SHADOWLESS](float x, float y, float z)
        { return !(std::abs(x - SHADOWLESS[0]) < 1e-4F && std::abs(y - SHADOWLESS[1]) < 1e-4F && std::abs(z - SHADOWLESS[2]) < 1e-4F); };
        bool marked = false;
        for (const TestScene::Placed& placed : world.instances)
        {
            const WorldPoint place = renderer.scene().transform(placed.handle).translation;
            if (!casts_shadow(static_cast<float>(place.x), static_cast<float>(place.y), static_cast<float>(place.z)))
            {
                renderer.scene().set_flags(placed.handle, InstanceFlag::CASTS_NO_SHADOW);
                marked = true;
            }
        }
        ASSERT_TRUE(marked);
        const ViewHandle view = renderer.add_view(traced_view({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, EXTENT));
        TracedRunner runner{*m_device, EXTENT};
        const TracedReadback readback = runner.run(renderer, view, 3);
        ASSERT_EQ(readback.shadow_rays.size(), std::size_t{EXTENT.width} * EXTENT.height) << tracer;
        ASSERT_EQ(readback.occlusion_rays.size(), readback.shadow_rays.size()) << tracer;
        EXPECT_EQ(renderer.statistics().shadow_cascades, 0U) << "the only view traces its shadows: no map is drawn";

        std::vector<TracedInstance> traced{};
        renderer.scene().traced_instances(renderer.origin(), traced);
        CpuScene cpu{};
        cpu.build(traced, meshes_by_first_index(world, renderer.scene()), casts_shadow);
        const GpuView& constants = renderer.view_constants(view);
        const Double3 toward = normalize({-sun.direction.x, -sun.direction.y, -sun.direction.z});
        const double radius = static_cast<double>(renderer.view(view).ambient_occlusion_radius);

        Verdicts shadows{};
        Verdicts occlusion{};
        std::size_t background = 0;
        for (std::uint32_t y = 0; y < EXTENT.height; ++y)
        {
            for (std::uint32_t x = 0; x < EXTENT.width; ++x)
            {
                const std::size_t pixel = readback.lit.pixel(x, y);
                const float shadow_value = readback.shadow_rays[pixel];
                const float occlusion_value = readback.occlusion_rays[pixel];
                if (readback.lit.depth[pixel] == 0.0F)
                {
                    // Nothing drawn: unshadowed, unoccluded.
                    ++background;
                    EXPECT_EQ(shadow_value, 1.0F) << tracer << " background pixel " << x << ", " << y;
                    EXPECT_EQ(occlusion_value, 1.0F) << tracer << " background pixel " << x << ", " << y;
                    continue;
                }
                const PixelSurface surface = pixel_surface(constants, readback.lit, x, y);
                const std::uint32_t pattern = (x & 3U) + 4U * (y & 3U);

                // The shadow ray (none where the surface faces away from the light).
                std::optional<bool> shadowed{};
                const double facing = dot(surface.normal, toward);
                if (facing <= -FACING_MARGIN)
                {
                    shadowed = true;
                }
                else if (facing >= FACING_MARGIN)
                {
                    shadowed = blocked(cpu, {.origin = surface.origin, .direction = cone_direction(toward, ANGULAR_RADIUS, pattern), .t_max = 1.0e30},
                                       RENDERER_TRACE_MASK_SHADOW, surface.origin_error);
                }
                if (shadowed)
                {
                    ++shadows.clear;
                    shadows.blocked += *shadowed ? 1U : 0U;
                    if (shadow_value != (*shadowed ? 0.0F : 1.0F))
                    {
                        ++shadows.wrong;
                        ADD_FAILURE() << tracer << " shadow at pixel " << x << ", " << y << ": the GPU found " << shadow_value << ", the CPU "
                                      << (*shadowed ? "blocked" : "unblocked");
                    }
                }
                else
                {
                    ++shadows.unclear;
                }

                // The occlusion rays: the share unblocked within the radius.
                std::uint32_t unblocked = 0;
                bool clear = true;
                for (std::uint32_t ray = 0; ray < RENDERER_TRACED_OCCLUSION_RAYS && clear; ++ray)
                {
                    const std::optional<bool> hit =
                        blocked(cpu, {.origin = surface.origin, .direction = cosine_direction(surface.normal, ray * 16U + pattern), .t_max = radius},
                                RENDERER_TRACE_MASK_ALL, surface.origin_error);
                    clear = hit.has_value();
                    unblocked += hit.has_value() && !*hit ? 1U : 0U;
                }
                if (clear)
                {
                    ++occlusion.clear;
                    const float expected = static_cast<float>(unblocked) / static_cast<float>(RENDERER_TRACED_OCCLUSION_RAYS);
                    occlusion.blocked += unblocked < RENDERER_TRACED_OCCLUSION_RAYS ? 1U : 0U;
                    if (occlusion_value != expected)
                    {
                        ++occlusion.wrong;
                        ADD_FAILURE() << tracer << " occlusion at pixel " << x << ", " << y << ": the GPU found " << occlusion_value << ", the CPU "
                                      << expected;
                    }
                }
                else
                {
                    ++occlusion.unclear;
                }
                if (shadows.wrong + occlusion.wrong > 20)
                {
                    FAIL() << "too many disagreements";
                }
            }
        }
        const std::size_t surfaces = readback.shadow_rays.size() - background;
        std::println("{}: shadows {} clear ({} blocked), {} unclear, {} wrong; occlusion {} clear ({} occluded), {} unclear, {} wrong; {} background",
                     tracer, shadows.clear, shadows.blocked, shadows.unclear, shadows.wrong, occlusion.clear, occlusion.blocked, occlusion.unclear,
                     occlusion.wrong, background);
        EXPECT_EQ(shadows.wrong, 0U);
        EXPECT_EQ(occlusion.wrong, 0U);
        EXPECT_GE(static_cast<double>(shadows.clear), 0.98 * static_cast<double>(surfaces)) << "most verdicts are clear";
        EXPECT_GE(static_cast<double>(occlusion.clear), 0.95 * static_cast<double>(surfaces));
        EXPECT_GT(shadows.blocked, surfaces / 40) << "the objects shadow the ground";
        EXPECT_GT(occlusion.blocked, surfaces / 20) << "contacts and creases are occluded";

        // The blurs: the CPU's 4 × 4 mean on the pixel's plane (renderer_ambient_occlusion.comp mode 1) of the GPU's rays.
        const ScreenSpaceImages images{.width = EXTENT.width, .height = EXTENT.height, .depth = readback.lit.depth, .normal = readback.lit.normal};
        double shadow_blur = 0.0;
        double occlusion_blur = 0.0;
        for (std::uint32_t y = 0; y < EXTENT.height; ++y)
        {
            for (std::uint32_t x = 0; x < EXTENT.width; ++x)
            {
                const std::size_t pixel = readback.lit.pixel(x, y);
                shadow_blur = std::max(shadow_blur, std::abs(static_cast<double>(readback.shadows[pixel]) - ambient_occlusion_blur(constants, images, readback.shadow_rays, x, y)));
                occlusion_blur = std::max(occlusion_blur, std::abs(static_cast<double>(readback.occlusion[pixel]) - ambient_occlusion_blur(constants, images, readback.occlusion_rays, x, y)));
            }
        }
        std::println("{}: blurs' largest differences: shadows {:.2e}, occlusion {:.2e}", tracer, shadow_blur, occlusion_blur);
        EXPECT_LT(shadow_blur, 1e-4);
        EXPECT_LT(occlusion_blur, 1e-4);
        by_method.push_back(readback.shadow_rays);
        by_method.back().insert(by_method.back().end(), readback.occlusion_rays.begin(), readback.occlusion_rays.end());
    }
    // Both tracers: their verdicts differ only where neither is clear (a ray grazing an edge).
    if (by_method.size() == 2)
    {
        std::size_t differ = 0;
        for (std::size_t index = 0; index < by_method[0].size(); ++index)
        {
            differ += by_method[0][index] != by_method[1][index] ? 1U : 0U;
        }
        std::println("software and hardware rays: {} of {} values differ", differ, by_method[0].size());
        EXPECT_LT(differ, by_method[0].size() / 200);
    }
}

// ------------------------------------------------------------------------------------------------------------ reflections

TEST_P(TracedGpuTest, MirrorReflectionsMeetWhatTheCpuCastsMeetBehindTheCameraToo)
{
    constexpr Extent EXTENT{.width = 160, .height = 96, .depth = 1};
    for (const TraceMethod method : methods())
    {
        const std::string tracer{to_string(method)};
        Renderer renderer{*m_device, traced_description(method)};
        Scene& scene = renderer.scene();
        // A mirror floor and a mirror wall facing the camera, and unlit objects of distinct colors around them: before the camera,
        // beside it and behind it (the wall reflects those).
        const MeshData plane = plane_mesh(60.0F, 6);
        const MeshData cube = cube_mesh();
        const MeshData sphere = sphere_mesh(24, 12);
        const MeshHandle plane_handle = scene.add_mesh({.vertices = plane.vertices, .indices = plane.indices});
        const MeshHandle cube_handle = scene.add_mesh({.vertices = cube.vertices, .indices = cube.indices});
        const MeshHandle sphere_handle = scene.add_mesh({.vertices = sphere.vertices, .indices = sphere.indices});
        const MaterialHandle mirror = scene.add_material({.base_color = {.x = 1.0F, .y = 1.0F, .z = 1.0F, .w = 1.0F}, .metallic = 1.0F, .roughness = 0.0F});
        constexpr Vector3 WALL{.x = 0.0F, .y = 3.0F, .z = -10.0F};
        scene.add_instance({.mesh = plane_handle, .material = mirror});
        scene.add_instance({.mesh = cube_handle, .material = mirror, .transform = {.translation = WorldPoint{} + WALL, .scale = {.x = 24.0F, .y = 6.0F, .z = 0.3F}}});
        // A metal sphere between the two roughnesses where reflections fade: its own confidence below 1.
        constexpr Vector3 SATIN{.x = 1.0F, .y = 0.8F, .z = -4.0F};
        scene.add_instance({.mesh = sphere_handle,
                            .material = scene.add_material({.base_color = {.x = 0.9F, .y = 0.9F, .z = 0.9F, .w = 1.0F}, .metallic = 1.0F, .roughness = 0.35F}),
                            .transform = {.translation = WorldPoint{} + SATIN, .scale = {.x = 1.6F, .y = 1.6F, .z = 1.6F}}});
        struct Placed
        {
            Vector3 position{};
            Vector3 scale{};
            Vector3 color{};
            bool sphere = false;
        };
        const std::array objects{
            Placed{.position = {.x = -4.5F, .y = 1.5F, .z = -5.0F}, .scale = {.x = 2.0F, .y = 3.0F, .z = 0.5F}, .color = {.x = 0.9F, .y = 0.2F, .z = 0.1F}},
            Placed{.position = {.x = -3.5F, .y = 1.0F, .z = -1.0F}, .scale = {.x = 1.0F, .y = 2.0F, .z = 1.0F}, .color = {.x = 0.1F, .y = 0.8F, .z = 0.2F}},
            Placed{.position = {.x = 3.0F, .y = 0.9F, .z = -2.0F}, .scale = {.x = 1.8F, .y = 1.8F, .z = 1.8F}, .color = {.x = 0.2F, .y = 0.3F, .z = 0.95F}, .sphere = true},
            Placed{.position = {.x = 0.0F, .y = 3.0F, .z = 9.0F}, .scale = {.x = 10.0F, .y = 6.0F, .z = 0.5F}, .color = {.x = 0.95F, .y = 0.85F, .z = 0.1F}},
            Placed{.position = {.x = -2.0F, .y = 1.2F, .z = 5.0F}, .scale = {.x = 1.2F, .y = 2.4F, .z = 1.2F}, .color = {.x = 0.8F, .y = 0.1F, .z = 0.8F}, .sphere = true},
        };
        std::map<std::uint32_t, Vector3> colors_by_slot{};
        for (const Placed& object : objects)
        {
            const MaterialHandle material = scene.add_material({.shading_model = ShadingModel::UNLIT, .base_color = to_vector4(object.color, 1.0F)});
            static_cast<void>(scene.add_instance({.mesh = object.sphere ? sphere_handle : cube_handle,
                                                  .material = material,
                                                  .transform = {.translation = WorldPoint{} + object.position, .scale = object.scale}}));
        }
        const ViewHandle view = renderer.add_view(traced_view({.x = 0.0F, .y = 2.0F, .z = 2.0F}, {.y = 1.2F, .z = -6.0F}, EXTENT));
        TracedRunner runner{*m_device, EXTENT};
        const TracedReadback readback = runner.run(renderer, view, 3);
        ASSERT_EQ(readback.reflections.size(), std::size_t{EXTENT.width} * EXTENT.height * 4) << tracer;

        std::vector<TracedInstance> traced{};
        scene.traced_instances(renderer.origin(), traced);
        std::map<std::uint32_t, const MeshData*> meshes{{scene.mesh_record(plane_handle).first_index, &plane},
                                                        {scene.mesh_record(cube_handle).first_index, &cube},
                                                        {scene.mesh_record(sphere_handle).first_index, &sphere}};
        CpuScene cpu{};
        cpu.build(traced, meshes, [](float, float, float) { return true; });
        // Each traced instance's color, found by its place (the mirrors: none).
        std::set<std::uint32_t> mirror_slots{};
        for (const TracedInstance& instance : traced)
        {
            const bool at_wall = std::abs(instance.model[3] - WALL.x) < 1e-4F && std::abs(instance.model[7] - WALL.y) < 1e-4F && std::abs(instance.model[11] - WALL.z) < 1e-4F;
            const bool at_floor = instance.model[3] == 0.0F && instance.model[7] == 0.0F && instance.model[11] == 0.0F;
            const bool at_satin = std::abs(instance.model[3] - SATIN.x) < 1e-4F && std::abs(instance.model[7] - SATIN.y) < 1e-4F &&
                                  std::abs(instance.model[11] - SATIN.z) < 1e-4F;
            if (at_wall || at_floor || at_satin)
            {
                mirror_slots.insert(instance.slot);
            }
            for (const Placed& object : objects)
            {
                if (std::abs(instance.model[3] - object.position.x) < 1e-4F && std::abs(instance.model[7] - object.position.y) < 1e-4F &&
                    std::abs(instance.model[11] - object.position.z) < 1e-4F)
                {
                    colors_by_slot[instance.slot] = object.color;
                }
            }
        }
        ASSERT_EQ(colors_by_slot.size(), objects.size());
        ASSERT_EQ(mirror_slots.size(), 3U);

        const GpuView& constants = renderer.view_constants(view);
        const Double3 camera{constants.camera_position[0], constants.camera_position[1], constants.camera_position[2]};
        Verdicts reflections{};
        std::size_t behind = 0;
        std::size_t mirrors = 0;
        std::size_t in_mirrors = 0;
        std::size_t faded = 0;
        for (std::uint32_t y = 0; y < EXTENT.height; ++y)
        {
            for (std::uint32_t x = 0; x < EXTENT.width; ++x)
            {
                const std::size_t pixel = readback.lit.pixel(x, y);
                const std::span<const float> found{readback.reflections.data() + pixel * 4, 4};
                if (readback.lit.depth[pixel] == 0.0F)
                {
                    EXPECT_EQ(found[3], 0.0F) << tracer << " nothing drawn at " << x << ", " << y;
                    continue;
                }
                const PixelSurface surface = pixel_surface(constants, readback.lit, x, y);
                // The confidence the pixel's roughness leaves (1 below RENDERER_SSR_ROUGHNESS_START, 0 from _END: no ray traced).
                const double t = std::clamp((static_cast<double>(surface.roughness) - static_cast<double>(RENDERER_SSR_ROUGHNESS_START)) /
                                                (static_cast<double>(RENDERER_SSR_ROUGHNESS_END) - static_cast<double>(RENDERER_SSR_ROUGHNESS_START)),
                                            0.0, 1.0);
                const double confidence = 1.0 - t * t * (3.0 - 2.0 * t);
                if (confidence == 0.0)
                {
                    EXPECT_EQ(found[3], 0.0F) << tracer << " too rough for a reflection at " << x << ", " << y;
                    continue;
                }
                if (readback.lit.base_color[pixel * 4 + 3] != 255)
                {
                    continue;
                }
                ++mirrors;
                faded += confidence < 1.0 ? 1U : 0U;
                const Double3 view_direction = normalize(sub(camera, surface.position));
                const Double3 incoming = scaled(view_direction, -1.0);
                const Double3 mirrored = added(incoming, scaled(surface.normal, -2.0 * dot(incoming, surface.normal)));
                const CpuCast cast = cpu.cast(make_ray(surface.origin, mirrored, RENDERER_SSR_MAXIMUM_DISTANCE), RENDERER_TRACE_MASK_ALL,
                                              surface.origin_error + 1.0e-7 * (1.0 + length(surface.origin)), DIRECTION_ERROR);
                if (!cast.clear || (cast.found == false && cast.possible))
                {
                    ++reflections.unclear;
                    continue;
                }
                ++reflections.clear;
                if (cast.found && mirror_slots.contains(cast.instance))
                {
                    ++in_mirrors; // a mirror in a mirror: lit, not compared
                    --reflections.clear;
                    continue;
                }
                if (cast.found)
                {
                    ++reflections.blocked;
                    behind += cast.point[2] > camera[2] ? 1U : 0U;
                    const Vector3 color = colors_by_slot.at(cast.instance);
                    const bool right = std::abs(static_cast<double>(found[3]) - confidence) <= 1e-3 && std::abs(found[0] - color.x) <= 1e-3F * color.x + 1e-4F &&
                                       std::abs(found[1] - color.y) <= 1e-3F * color.y + 1e-4F && std::abs(found[2] - color.z) <= 1e-3F * color.z + 1e-4F;
                    if (!right)
                    {
                        ++reflections.wrong;
                        ADD_FAILURE() << tracer << " reflection at " << x << ", " << y << ": the GPU found (" << found[0] << ", " << found[1] << ", " << found[2]
                                      << ", " << found[3] << "), the CPU the object in slot " << cast.instance;
                    }
                }
                else if (found[3] != 0.0F)
                {
                    ++reflections.wrong;
                    ADD_FAILURE() << tracer << " reflection at " << x << ", " << y << ": the GPU found confidence " << found[3] << " where the CPU's ray misses";
                }
                if (reflections.wrong > 20)
                {
                    FAIL() << "too many disagreements";
                }
            }
        }
        std::println("{}: reflections on {} metal pixels ({} faded): {} clear ({} hits, {} behind the camera), {} of a metal, {} unclear, {} wrong", tracer,
                     mirrors, faded, reflections.clear, reflections.blocked, behind, in_mirrors, reflections.unclear, reflections.wrong);
        EXPECT_GT(faded, 200U) << "the satin sphere's reflections fade";
        EXPECT_EQ(reflections.wrong, 0U);
        EXPECT_GE(static_cast<double>(reflections.clear + in_mirrors), 0.97 * static_cast<double>(mirrors));
        EXPECT_GT(reflections.blocked, mirrors / 8);
        EXPECT_GT(behind, mirrors / 40) << "objects behind the camera are reflected (no screen-space trace sees them)";
    }
}

// ------------------------------------------------------------------------------------------------------------ shading, fallbacks

TEST_P(TracedGpuTest, TheShadingReadsTheTracedImages)
{
    constexpr Extent EXTENT{.width = 96, .height = 64, .depth = 1};
    Renderer renderer{*m_device, traced_description(TraceMethod::AUTOMATIC)};
    TestScene world{};
    world.build(renderer.scene());
    LightDescription sun = renderer.scene().light(world.sun);
    sun.radius = 0.0F;
    sun.shadow = {.enabled = true};
    renderer.scene().update_light(world.sun, sun);
    ViewDescription description = traced_view({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, EXTENT);
    const ViewHandle view = renderer.add_view(description);
    TracedRunner runner{*m_device, EXTENT};
    const std::array checked{DebugView::SHADOW_FACTOR, DebugView::AMBIENT_OCCLUSION, DebugView::SCREEN_SPACE_REFLECTIONS};
    for (const DebugView debug_view : checked)
    {
        description.debug_view = debug_view;
        renderer.update_view(view, description);
        const TracedReadback readback = runner.run(renderer, view, 2);
        // A sun without an angular radius: one hard ray a pixel, no blur.
        EXPECT_TRUE(readback.shadows == readback.shadow_rays);
        std::size_t shown = 0;
        double largest = 0.0;
        for (std::uint32_t y = 0; y < EXTENT.height; ++y)
        {
            for (std::uint32_t x = 0; x < EXTENT.width; ++x)
            {
                const std::size_t pixel = readback.lit.pixel(x, y);
                if (readback.lit.depth[pixel] == 0.0F)
                {
                    continue;
                }
                ++shown;
                const float expected = debug_view == DebugView::SHADOW_FACTOR      ? readback.shadows[pixel]
                                       : debug_view == DebugView::AMBIENT_OCCLUSION ? readback.occlusion[pixel]
                                                                                    : readback.reflections[pixel * 4 + 3];
                largest = std::max(largest, static_cast<double>(std::abs(readback.lit.color[pixel * 4] - expected)));
            }
        }
        std::println("{}: largest difference from the traced image {:.2e} over {} pixels", to_string(debug_view), largest, shown);
        EXPECT_GT(shown, 1000U);
        EXPECT_LT(largest, 1e-3) << to_string(debug_view) << " shows the traced image";
    }
}

TEST_P(TracedGpuTest, ViewsFallBackToScreenSpaceEffectsAndMapsWithoutATracer)
{
    constexpr Extent EXTENT{.width = 96, .height = 64, .depth = 1};
    for (const TraceMethod method : {TraceMethod::NONE, TraceMethod::AUTOMATIC})
    {
        Renderer renderer{*m_device, traced_description(method, 2)};
        TestScene world{};
        world.build(renderer.scene());
        LightDescription sun = renderer.scene().light(world.sun);
        sun.shadow = {.enabled = true};
        renderer.scene().update_light(world.sun, sun);
        const ViewHandle traced = renderer.add_view(traced_view({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, EXTENT));
        TracedRunner runner{*m_device, EXTENT};
        static_cast<void>(runner.run(renderer, traced, 2));
        const ViewOutputs& outputs = renderer.outputs(traced);
        const bool rays = method != TraceMethod::NONE;
        EXPECT_EQ(renderer.statistics().tracing != TraceMethod::NONE, rays);
        EXPECT_TRUE(outputs.ambient_occlusion.is_valid()) << "ray-traced or screen-space occlusion";
        EXPECT_TRUE(outputs.reflections.is_valid()) << "ray-traced or screen-space reflections";
        EXPECT_EQ(outputs.nearest_depth.is_valid(), !rays) << "screen-space reflections trace the nearest depths' hierarchy";
        EXPECT_EQ(outputs.traced_shadows.is_valid(), rays);
        EXPECT_EQ(renderer.statistics().shadow_cascades > 0, !rays) << "the maps are drawn when a view reads them";

        // A second view on the maps: they are drawn again, the first view still traces.
        ViewDescription mapped = traced_view({.x = -1.0F, .y = 2.0F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, EXTENT);
        mapped.shadows = ShadowSource::MAPS;
        const ViewHandle second = renderer.add_view(mapped);
        static_cast<void>(runner.run(renderer, traced, 2));
        EXPECT_GT(renderer.statistics().shadow_cascades, 0U);
        EXPECT_EQ(renderer.outputs(traced).traced_shadows.is_valid(), rays);
        EXPECT_FALSE(renderer.outputs(second).traced_shadows.is_valid());
    }
}

// ------------------------------------------------------------------------------------------------------------ pictures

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

TEST_P(TracedGpuTest, TracedEffectsAgainstTheirReferencePictures)
{
    // The test scene under a sun with an angular radius, its ground a polished metal: ray-traced soft shadows, ambient occlusion and
    // reflections (of objects off the screen too), shaded, and the occlusion and the shadows alone; both tracers against the same
    // pictures.
    constexpr Extent EXTENT{.width = 480, .height = 270, .depth = 1};
    for (const TraceMethod method : methods())
    {
        Renderer renderer{*m_device, traced_description(method)};
        TestScene world{};
        world.build(renderer.scene());
        LightDescription sun = renderer.scene().light(world.sun);
        sun.radius = 0.02F;
        sun.shadow = {.enabled = true};
        renderer.scene().update_light(world.sun, sun);
        // The ground's color as TestScene made it, metallic and smooth.
        renderer.scene().update_material(world.materials[4], {.base_color = {.x = 0.55F, .y = 0.55F, .z = 0.55F, .w = 1.0F}, .metallic = 0.7F, .roughness = 0.1F});
        ViewDescription description = traced_view({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, EXTENT);
        const ViewHandle view = renderer.add_view(description);
        TracedRunner runner{*m_device, EXTENT};
        const TracedReadback shaded = runner.run(renderer, view, 3);
        expect_reference({.extent = EXTENT, .rgba = shaded.lit.output}, "traced_shaded", GetParam());
        description.debug_view = DebugView::AMBIENT_OCCLUSION;
        renderer.update_view(view, description);
        const TracedReadback occlusion = runner.run(renderer, view, 2);
        expect_reference({.extent = EXTENT, .rgba = occlusion.lit.output}, "traced_ambient_occlusion", GetParam());
        description.debug_view = DebugView::SHADOW_FACTOR;
        renderer.update_view(view, description);
        const TracedReadback shadows = runner.run(renderer, view, 2);
        expect_reference({.extent = EXTENT, .rgba = shadows.lit.output}, "traced_shadow_factor", GetParam());
    }
}

TEST_P(TracedGpuTest, TheTracedPassesAreMeasured)
{
    // The test scene at 1920 × 1080 with the three ray-traced effects (a sun with an angular radius, a metallic ground): the GPU time
    // of each of their passes, by each tracer this GPU runs.
    constexpr Extent EXTENT{.width = 1920, .height = 1080, .depth = 1};
    for (const TraceMethod method : methods())
    {
        Renderer renderer{*m_device, traced_description(method)};
        TestScene world{};
        world.build(renderer.scene());
        LightDescription sun = renderer.scene().light(world.sun);
        sun.radius = 0.02F;
        sun.shadow = {.enabled = true};
        renderer.scene().update_light(world.sun, sun);
        renderer.scene().update_material(world.materials[4], {.base_color = {.x = 0.55F, .y = 0.55F, .z = 0.55F, .w = 1.0F}, .metallic = 0.7F, .roughness = 0.1F});
        const ViewHandle view = renderer.add_view(traced_view({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, EXTENT));
        TracedRunner runner{*m_device, EXTENT};
        std::map<std::string, double> totals{};
        std::uint32_t timed = 0;
        for (std::uint32_t frame = 0; frame < 16; ++frame)
        {
            (void)runner.run(renderer, view, 1);
            const std::span<const PassTiming> timings = runner.graph().pass_timings();
            if (frame >= 4 && !timings.empty())
            {
                ++timed;
                for (const PassTiming& timing : timings)
                {
                    totals[std::string{timing.name}] += timing.milliseconds;
                }
            }
        }
        std::println("{} ({}): GPU time of the ray-traced passes", m_physical_device->properties().name, method);
        double whole = 0.0;
        double traced = 0.0;
        for (const auto& [name, milliseconds] : totals)
        {
            whole += milliseconds / timed;
            const std::string_view pass = std::string_view{name}.substr(name.rfind(": ") == std::string::npos ? 0 : name.rfind(": ") + 2);
            if (pass.starts_with("traced") || pass.starts_with("ambient occlusion") || pass.starts_with("reflections") ||
                pass.starts_with("acceleration"))
            {
                std::println("  {:<52} {:8.3f} ms", name, milliseconds / timed);
                traced += milliseconds / timed;
            }
        }
        std::println("  {:<52} {:8.3f} ms", "the ray-traced passes", traced);
        std::println("  {:<52} {:8.3f} ms", "every pass (the test's read-backs too)", whole);
        EXPECT_GT(timed, 0U);
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

} // namespace
