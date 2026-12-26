// Probe volumes and the reference path tracer (render-design.md R10d) on every GPU of the machine, with both tracers where the GPU has
// ray queries, the validation layers and synchronization validation: a volume's first frame (its probes start again) holds the
// cosine-weighted means of its rays computed on the CPU from the same directions, the next frame their blend by the hysteresis; in a
// closed emissive box light bounces once more every frame (a geometric series, exact to the atlases' halves) and the shading reads it;
// a volume covering nothing changes no pixel, none is traced without a tracer; the path tracer converges to the box's radiance and
// agrees with the real-time shading on a lit plane; its accumulation starts again when the camera or the scene changes; pictures.
#include <gtest/gtest.h>

#include "lit_reader.hpp"

import render_graph_examples.image;

namespace
{

using namespace gfx::tests::renderer_gpu;
using namespace gfx::tests::renderer_lit;
using render_graph_examples::RgbaImage;
using Float3 = std::array<float, 3>;

/// What a frame of the probe tests reads back (empty atlases: none were made).
struct ProbeReadback
{
    LitReadback lit{};
    std::vector<float> irradiance{}; // RGBA per texel of the irradiance atlas
    std::vector<float> distance{};   // RGBA per texel of the distance atlas (mean, mean square)
    std::uint32_t path_samples = 0;
    std::uint64_t frame = 0;
};

/// Runs frames of a renderer's view, reading back its G-buffer and lighting and the probe atlases of the last.
class ProbeRunner
{
public:
    ProbeRunner(Device& device,
                Extent extent,
                std::uint32_t maximum_probes)
        : m_graph{device, {.frames_in_flight = 2, .reference_extent = extent, .debug_name = "probe test graph"}}
        , m_lit{device, extent}
        , m_irradiance{device, atlas_extent(maximum_probes, RENDERER_PROBE_IRRADIANCE_TEXELS), 8}
        , m_distance{device, atlas_extent(maximum_probes, RENDERER_PROBE_DISTANCE_TEXELS), 8}
    {
    }

    ~ProbeRunner()
    {
        m_graph.wait_idle();
    }

    ProbeRunner(const ProbeRunner&) = delete;
    auto operator=(const ProbeRunner&) -> ProbeRunner& = delete;

    [[nodiscard]] static auto atlas_extent(std::uint32_t probes,
                                           std::uint32_t block) -> Extent
    {
        const std::array<std::uint32_t, 2> texels = probe_atlas_extent(probes, block);
        return {.width = texels[0], .height = texels[1], .depth = 1};
    }

    auto run(Renderer& renderer,
             ViewHandle view,
             std::uint32_t frames) -> ProbeReadback
    {
        ViewOutputs outputs{};
        for (std::uint32_t frame = 0; frame < frames; ++frame)
        {
            ++m_frame;
            m_graph.begin_frame(m_frame);
            renderer.declare(m_graph);
            outputs = renderer.outputs(view);
            m_lit.declare(m_graph, outputs);
            if (outputs.probe_irradiance.is_valid())
            {
                m_irradiance.declare(m_graph, outputs.probe_irradiance);
                m_distance.declare(m_graph, outputs.probe_distance);
            }
            m_graph.execute();
            m_graph.wait_idle();
        }
        ProbeReadback readback{.lit = m_lit.read(), .path_samples = outputs.path_samples, .frame = m_frame};
        if (outputs.probe_irradiance.is_valid())
        {
            readback.irradiance = m_irradiance.halves();
            readback.distance = m_distance.halves();
        }
        return readback;
    }

    /// The next frame's number (the frame the next run() declares first).
    [[nodiscard]] auto next_frame() const noexcept -> std::uint64_t
    {
        return m_frame + 1;
    }

    [[nodiscard]] auto graph() noexcept -> RenderGraph&
    {
        return m_graph;
    }

private:
    RenderGraph m_graph;
    LitReader m_lit;
    ImageReader m_irradiance;
    ImageReader m_distance;
    std::uint64_t m_frame{0};
};

class ProbeGpuTest : public RendererGpuTest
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

    [[nodiscard]] static auto probe_description(TraceMethod method,
                                                std::uint32_t maximum_probes,
                                                std::uint32_t rays = DEFAULT_PROBE_RAYS) -> RendererDescription
    {
        RendererDescription description = renderer_description(1);
        description.scene.maximum_trace_words = 1U << 20U;
        description.scene.maximum_probes = maximum_probes;
        description.tracing = method;
        description.probe_rays = rays;
        return description;
    }

    bool m_ray_queries{false};
};

INSTANTIATE_TEST_SUITE_P(Gpu,
                         ProbeGpuTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

auto
probe_view(Vector3 eye,
           Vector3 target,
           Extent extent) -> ViewDescription
{
    return {.camera = test_camera(eye, target, static_cast<float>(extent.width) / static_cast<float>(extent.height)),
            .extent = extent,
            .culling = CullingMode::FRUSTUM,
            .debug_name = "probe test view"};
}

/// The value of texel (@p x, @p y) of probe @p probe's block (@p block texels wide) in an atlas @p width texels wide, channel @p channel.
auto
atlas_value(const std::vector<float>& atlas,
            std::uint32_t width,
            std::uint32_t probe,
            std::uint32_t block,
            std::uint32_t x,
            std::uint32_t y,
            std::uint32_t channel) -> float
{
    const std::array<std::uint32_t, 2> first = probe_block(probe, block);
    return atlas[((std::size_t{first[1]} + y) * width + first[0] + x) * 4 + channel];
}

/// A room: a cube of @p size meters whose faces look inward (seen from inside: front faces).
auto
room_mesh(float size) -> MeshData
{
    MeshData mesh = cube_mesh();
    for (MeshVertex& vertex : mesh.vertices)
    {
        vertex.position = vertex.position * size;
        vertex.normal = vertex.normal * -1.0F;
    }
    for (std::size_t corner = 0; corner < mesh.indices.size(); corner += 3)
    {
        std::swap(mesh.indices[corner + 1], mesh.indices[corner + 2]);
    }
    return mesh;
}

/// Rounds to a half (the atlases' texels).
auto
to_half(float value) -> float
{
    return static_cast<float>(static_cast<std::float16_t>(value));
}

// ------------------------------------------------------------------------------------------------------------ the probes' texels

TEST_P(ProbeGpuTest, FirstFrameTexelsAreTheCosineWeightedMeansOfTheirRays)
{
    // A volume of eight probes over a large emissive floor without a sky: each ray meets the floor (its emission: its base color is
    // black) or leaves the scene (the volume's environment). The volume's first frame holds, in every texel of every probe, the
    // cosine-weighted mean radiance and the cos⁵⁰-weighted distance moments of that frame's rays, computed on the CPU from the same ray
    // directions (gfx.renderer:probes); the next frame, the hysteresis' blend of its rays with the first frame's texels.
    constexpr Extent EXTENT{.width = 64, .height = 36, .depth = 1};
    constexpr std::uint32_t MAXIMUM_PROBES = 64;
    constexpr std::uint32_t RAYS = 96;
    constexpr double FLOOR_HALF = 1000.0;
    constexpr Vector3 EMISSION{.x = 2.0F, .y = 1.5F, .z = 0.5F};
    constexpr Vector3 ENVIRONMENT{.x = 0.25F, .y = 0.5F, .z = 1.0F};
    constexpr float HYSTERESIS = 0.75F;
    const ProbeVolumeDescription volume{.origin = {.x = -1.0, .y = 1.0, .z = -1.0}, .spacing = {.x = 2.0F, .y = 2.0F, .z = 2.0F}, .counts = {2, 2, 2},
                                        .hysteresis = HYSTERESIS, .environment = ENVIRONMENT};
    const float maximum_distance = 1.5F * std::sqrt(12.0F);
    for (const TraceMethod method : methods())
    {
        Renderer renderer{*m_device, probe_description(method, MAXIMUM_PROBES, RAYS)};
        Scene& scene = renderer.scene();
        const MeshData floor = plane_mesh(static_cast<float>(2.0 * FLOOR_HALF), 1);
        const MeshHandle mesh = scene.add_mesh({.vertices = floor.vertices, .indices = floor.indices});
        const MaterialHandle glow = scene.add_material({.base_color = {.x = 0.0F, .y = 0.0F, .z = 0.0F, .w = 1.0F}, .emissive = EMISSION});
        (void)scene.add_instance({.mesh = mesh, .material = glow});
        const ViewHandle view = renderer.add_view(probe_view({.y = 5.0F}, {.y = 0.0F, .z = -1.0F}, EXTENT));
        ProbeRunner runner{*m_device, EXTENT, MAXIMUM_PROBES};
        (void)runner.run(renderer, view, 3); // the floor uploaded and traced before the volume is added
        (void)scene.add_probe_volume(volume);
        const Extent irradiance_extent = ProbeRunner::atlas_extent(MAXIMUM_PROBES, RENDERER_PROBE_IRRADIANCE_TEXELS);
        const Extent distance_extent = ProbeRunner::atlas_extent(MAXIMUM_PROBES, RENDERER_PROBE_DISTANCE_TEXELS);

        std::vector<float> last_irradiance{};
        std::vector<float> last_distance{};
        for (std::uint32_t step = 0; step < 2; ++step)
        {
            const std::uint64_t frame = runner.next_frame();
            const ProbeReadback readback = runner.run(renderer, view, 1);
            ASSERT_FALSE(readback.irradiance.empty());
            EXPECT_EQ(renderer.statistics().probes_updated, 8U);
            const std::array<float, 4> rotation = probe_ray_rotation(frame);
            std::size_t checked = 0;
            std::size_t unclear = 0;
            std::size_t wrong = 0;
            double largest = 0.0;
            for (std::uint32_t probe = 0; probe < 8; ++probe)
            {
                const std::array<double, 3> place{-1.0 + 2.0 * (probe & 1U), 1.0 + 2.0 * ((probe >> 1U) & 1U), -1.0 + 2.0 * ((probe >> 2U) & 1U)};
                // The frame's rays: radiance and distance (an ambiguous ray grazes the floor's edge).
                struct Ray
                {
                    Float3 direction{};
                    std::array<double, 3> radiance{};
                    double distance = 0.0;
                    bool ambiguous = false;
                };
                std::vector<Ray> rays(RAYS);
                for (std::uint32_t index = 0; index < RAYS; ++index)
                {
                    Ray& ray = rays[index];
                    ray.direction = probe_ray_direction(index, RAYS, rotation);
                    const double dy = ray.direction[1];
                    bool hit = false;
                    if (dy < 0.0)
                    {
                        const double t = place[1] / -dy;
                        const double x = place[0] + t * ray.direction[0];
                        const double z = place[2] + t * ray.direction[2];
                        const double edge = std::max(std::abs(x), std::abs(z));
                        ray.ambiguous = std::abs(edge - FLOOR_HALF) < 1.0;
                        hit = edge < FLOOR_HALF;
                        ray.distance = t;
                    }
                    ray.radiance = hit ? std::array<double, 3>{EMISSION.x, EMISSION.y, EMISSION.z} : std::array<double, 3>{ENVIRONMENT.x, ENVIRONMENT.y, ENVIRONMENT.z};
                    ray.distance = hit ? ray.distance : RENDERER_PROBE_MISS;
                }
                const auto texel_check = [&](bool irradiance,
                                             std::uint32_t x,
                                             std::uint32_t y)
                {
                    const std::uint32_t block = irradiance ? RENDERER_PROBE_IRRADIANCE_TEXELS : RENDERER_PROBE_DISTANCE_TEXELS;
                    const std::uint32_t interior = block - 2;
                    const std::array<std::uint32_t, 2> source = probe_border_source(x, y, interior);
                    const Float3 direction = probe_texel_direction(source[0], source[1], interior);
                    std::array<double, 3> sum{};
                    double total = 0.0;
                    bool ambiguous = false;
                    for (const Ray& ray : rays)
                    {
                        const double cosine = std::max(static_cast<double>(direction[0]) * ray.direction[0] + static_cast<double>(direction[1]) * ray.direction[1] +
                                                           static_cast<double>(direction[2]) * ray.direction[2],
                                                       0.0);
                        const double weight = irradiance ? cosine : std::pow(cosine, static_cast<double>(RENDERER_PROBE_DISTANCE_EXPONENT));
                        if (weight > 1.0e-3 && ray.ambiguous)
                        {
                            ambiguous = true;
                        }
                        if (irradiance)
                        {
                            for (std::size_t channel = 0; channel < 3; ++channel)
                            {
                                sum[channel] += weight * ray.radiance[channel];
                            }
                        }
                        else
                        {
                            const double distance = std::min(ray.distance, static_cast<double>(maximum_distance));
                            sum[0] += weight * distance;
                            sum[1] += weight * distance * distance;
                        }
                        total += weight;
                    }
                    if (ambiguous)
                    {
                        ++unclear;
                        return;
                    }
                    const std::uint32_t channels = irradiance ? 3 : 2;
                    for (std::uint32_t channel = 0; channel < channels; ++channel)
                    {
                        const std::vector<float>& atlas = irradiance ? readback.irradiance : readback.distance;
                        const std::uint32_t width = irradiance ? irradiance_extent.width : distance_extent.width;
                        const double fresh = sum[channel] / total;
                        // The first frame takes the rays alone; later ones blend them into the last texels (read as the GPU stored them).
                        const std::vector<float>& last = irradiance ? last_irradiance : last_distance;
                        const double expected = step == 0 ? fresh
                                                          : fresh * (1.0 - HYSTERESIS) + atlas_value(last, width, probe, block, x, y, channel) * HYSTERESIS;
                        const double actual = atlas_value(atlas, width, probe, block, x, y, channel);
                        const double error = std::abs(actual - expected) / (1.5e-3 * std::abs(expected) + 1.0e-4);
                        largest = std::max(largest, error);
                        ++checked;
                        if (error > 1.0)
                        {
                            if (++wrong <= 5)
                            {
                                ADD_FAILURE() << to_string(method) << ", step " << step << ", probe " << probe << (irradiance ? " irradiance" : " distance") << " texel "
                                              << x << ", " << y << " channel " << channel << ": " << actual << " instead of " << expected;
                            }
                        }
                    }
                };
                for (std::uint32_t y = 0; y < RENDERER_PROBE_IRRADIANCE_TEXELS; ++y)
                {
                    for (std::uint32_t x = 0; x < RENDERER_PROBE_IRRADIANCE_TEXELS; ++x)
                    {
                        texel_check(true, x, y);
                    }
                }
                for (std::uint32_t y = 0; y < RENDERER_PROBE_DISTANCE_TEXELS; ++y)
                {
                    for (std::uint32_t x = 0; x < RENDERER_PROBE_DISTANCE_TEXELS; ++x)
                    {
                        texel_check(false, x, y);
                    }
                }
            }
            std::println("{} ({}), frame {} of the volume: {} texel values checked, {} texels unclear, {} wrong, largest error {:.3f} of the tolerance",
                         m_physical_device->properties().name, method, step + 1, checked, unclear, wrong, largest);
            EXPECT_EQ(wrong, 0U);
            EXPECT_GT(checked, 8U * (64U * 3U + 256U * 2U) * 9U / 10U);
            last_irradiance = readback.irradiance;
            last_distance = readback.distance;
        }
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

// ------------------------------------------------------------------------------------------------------------ light bounces

TEST_P(ProbeGpuTest, ProbeRaysSeeEveryDirectionalLight)
{
    // Eight probes over a large gray floor (no emission, no sky, the volume's environment black) under two directional lights, one
    // casting shadows and one not: on the volume's first frame (no indirect light yet) a ray meeting the floor carries
    // ρ Σ Iₖ max(cos θₖ, 0) / π (the floor shadows nothing: every shadow ray leaves the scene), a miss nothing; every interior irradiance
    // texel is the CPU's cosine-weighted mean of the same rays.
    constexpr Extent EXTENT{.width = 64, .height = 36, .depth = 1};
    constexpr std::uint32_t MAXIMUM_PROBES = 64;
    constexpr std::uint32_t RAYS = 96;
    constexpr double FLOOR_HALF = 1000.0;
    constexpr double ALBEDO = 0.5;
    struct Sun
    {
        Vector3 direction{};
        Vector3 color{};
        float intensity = 0.0F;
        bool shadows = false;
    };
    const std::array<Sun, 2> suns{Sun{.direction = normalized(Vector3{.x = 0.3F, .y = -1.0F, .z = -0.4F}), .color = {.x = 1.0F, .y = 0.9F, .z = 0.8F},
                                      .intensity = 3.0F, .shadows = true},
                                  Sun{.direction = normalized(Vector3{.x = -0.8F, .y = -0.5F, .z = 0.2F}), .color = {.x = 0.2F, .y = 0.4F, .z = 1.0F},
                                      .intensity = 1.5F, .shadows = false}};
    const ProbeVolumeDescription volume{.origin = {.x = -1.0, .y = 1.0, .z = -1.0}, .spacing = {.x = 2.0F, .y = 2.0F, .z = 2.0F}, .counts = {2, 2, 2},
                                        .environment = {}};
    for (const TraceMethod method : methods())
    {
        Renderer renderer{*m_device, probe_description(method, MAXIMUM_PROBES, RAYS)};
        Scene& scene = renderer.scene();
        const MeshData floor = plane_mesh(static_cast<float>(2.0 * FLOOR_HALF), 1);
        const MeshHandle mesh = scene.add_mesh({.vertices = floor.vertices, .indices = floor.indices});
        const MaterialHandle gray = scene.add_material({.base_color = {.x = 0.5F, .y = 0.5F, .z = 0.5F, .w = 1.0F}, .specular_factor = 0.0F});
        (void)scene.add_instance({.mesh = mesh, .material = gray});
        for (const Sun& sun : suns)
        {
            (void)scene.add_light({.kind = LightKind::DIRECTIONAL, .direction = sun.direction, .color = sun.color, .intensity = sun.intensity,
                                   .shadow = {.enabled = sun.shadows}});
        }
        ViewDescription description = probe_view({.y = 5.0F}, {.y = 0.0F, .z = -1.0F}, EXTENT);
        description.ambient = {};
        const ViewHandle view = renderer.add_view(description);
        ProbeRunner runner{*m_device, EXTENT, MAXIMUM_PROBES};
        (void)runner.run(renderer, view, 3);
        (void)scene.add_probe_volume(volume);
        const Extent atlas = ProbeRunner::atlas_extent(MAXIMUM_PROBES, RENDERER_PROBE_IRRADIANCE_TEXELS);
        const std::uint64_t frame = runner.next_frame();
        const ProbeReadback readback = runner.run(renderer, view, 1);
        ASSERT_FALSE(readback.irradiance.empty());
        // What a ray meeting the floor carries.
        std::array<double, 3> lit{};
        for (const Sun& sun : suns)
        {
            const double cosine = std::max(-static_cast<double>(sun.direction.y), 0.0);
            lit[0] += ALBEDO * sun.intensity * sun.color.x * cosine / std::numbers::pi;
            lit[1] += ALBEDO * sun.intensity * sun.color.y * cosine / std::numbers::pi;
            lit[2] += ALBEDO * sun.intensity * sun.color.z * cosine / std::numbers::pi;
        }
        const std::array<float, 4> rotation = probe_ray_rotation(frame);
        std::size_t checked = 0;
        std::size_t unclear = 0;
        double largest = 0.0;
        for (std::uint32_t probe = 0; probe < 8; ++probe)
        {
            const double height = 1.0 + 2.0 * ((probe >> 1U) & 1U);
            const double probe_x = -1.0 + 2.0 * (probe & 1U);
            const double probe_z = -1.0 + 2.0 * ((probe >> 2U) & 1U);
            constexpr std::uint32_t INTERIOR = RENDERER_PROBE_IRRADIANCE_TEXELS - 2;
            for (std::uint32_t y = 1; y <= INTERIOR; ++y)
            {
                for (std::uint32_t x = 1; x <= INTERIOR; ++x)
                {
                    const std::array<std::uint32_t, 2> source = probe_border_source(x, y, INTERIOR);
                    const Float3 direction = probe_texel_direction(source[0], source[1], INTERIOR);
                    std::array<double, 3> sum{};
                    double total = 0.0;
                    bool ambiguous = false;
                    for (std::uint32_t index = 0; index < RAYS; ++index)
                    {
                        const Float3 ray = probe_ray_direction(index, RAYS, rotation);
                        const double cosine = std::max(static_cast<double>(direction[0]) * ray[0] + static_cast<double>(direction[1]) * ray[1] +
                                                           static_cast<double>(direction[2]) * ray[2],
                                                       0.0);
                        bool hit = false;
                        if (ray[1] < 0.0F)
                        {
                            const double t = height / -static_cast<double>(ray[1]);
                            const double edge = std::max(std::abs(probe_x + t * ray[0]), std::abs(probe_z + t * ray[2]));
                            ambiguous = ambiguous || (cosine > 1.0e-3 && std::abs(edge - FLOOR_HALF) < 1.0);
                            hit = edge < FLOOR_HALF;
                        }
                        if (hit)
                        {
                            for (std::size_t channel = 0; channel < 3; ++channel)
                            {
                                sum[channel] += cosine * lit[channel];
                            }
                        }
                        total += cosine;
                    }
                    if (ambiguous)
                    {
                        ++unclear;
                        continue;
                    }
                    for (std::uint32_t channel = 0; channel < 3; ++channel)
                    {
                        const double expected = sum[channel] / total;
                        const double actual = atlas_value(readback.irradiance, atlas.width, probe, RENDERER_PROBE_IRRADIANCE_TEXELS, x, y, channel);
                        largest = std::max(largest, std::abs(actual - expected) / (1.5e-3 * std::abs(expected) + 1.0e-4));
                        ++checked;
                    }
                }
            }
        }
        std::println("{} ({}): {} texel values checked under two suns, {} texels unclear, largest error {:.3f} of the tolerance",
                     m_physical_device->properties().name, method, checked, unclear, largest);
        EXPECT_EQ(checked + unclear * 3, 8U * 36U * 3U); // every interior value of every probe
        EXPECT_LE(largest, 1.0) << to_string(method);
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(ProbeGpuTest, LightBouncesOnceMoreEveryFrameInAClosedBox)
{
    // A closed room with solid walls (an inward-facing cube inside an outward-facing one) whose inner faces emit Le and reflect ρ of what
    // reaches them, probes inside it and a layer inside the walls' thickness: every ray of those meets a back face, they are classified as
    // inside geometry and take no part (probes beside a thin one-sided wall would see around its edges and leak darkness into the room's
    // corners: DDGI's relocation, not built, is what moves such probes). Every inner probe's texels follow I₁ = Le,
    // Iₙ = mix(Le + ρ Iₙ₋₁, Iₙ₋₁, h) — light bounces once more each frame — to the halves the atlases hold; the shading of the walls
    // shows Iₙ in the PROBE_VOLUMES debug view and Le + ρ Iₙ shaded (their dielectric specular off: the diffuse color is the base
    // color). Without hysteresis the walls converge to Le / (1 − ρ).
    constexpr Extent EXTENT{.width = 96, .height = 54, .depth = 1};
    constexpr float EMISSION = 0.8F;
    constexpr float ALBEDO = 0.5F;
    for (const TraceMethod method : methods())
    {
        for (const float hysteresis : {0.5F, 0.0F})
        {
            Renderer renderer{*m_device, probe_description(method, 256)};
            Scene& scene = renderer.scene();
            const MeshData room = room_mesh(4.0F);
            const MeshHandle mesh = scene.add_mesh({.vertices = room.vertices, .indices = room.indices});
            const MaterialHandle wall = scene.add_material({.base_color = {.x = ALBEDO, .y = ALBEDO, .z = ALBEDO, .w = 1.0F},
                                                            .emissive = {.x = EMISSION, .y = EMISSION, .z = EMISSION},
                                                            .roughness = 1.0F,
                                                            .specular_factor = 0.0F});
            (void)scene.add_instance({.mesh = mesh, .material = wall});
            MeshData outside = cube_mesh();
            for (MeshVertex& vertex : outside.vertices)
            {
                vertex.position = vertex.position * 6.0F;
            }
            const MeshHandle outer_mesh = scene.add_mesh({.vertices = outside.vertices, .indices = outside.indices});
            const MaterialHandle outer_wall = scene.add_material({.base_color = {.x = 0.3F, .y = 0.3F, .z = 0.3F, .w = 1.0F}});
            (void)scene.add_instance({.mesh = outer_mesh, .material = outer_wall});
            ViewDescription description = probe_view({.y = 0.3F, .z = 1.5F}, {.x = 0.4F, .y = 0.0F, .z = -2.0F}, EXTENT);
            description.debug_view = DebugView::PROBE_VOLUMES;
            const ViewHandle view = renderer.add_view(description);
            ProbeRunner runner{*m_device, EXTENT, 256};
            (void)runner.run(renderer, view, 3);
            (void)scene.add_probe_volume({.origin = {.x = -2.5, .y = -2.5, .z = -2.5}, .spacing = {.x = 1.0F, .y = 1.0F, .z = 1.0F}, .counts = {6, 6, 6},
                                          .hysteresis = hysteresis});
            const Extent atlas = ProbeRunner::atlas_extent(256, RENDERER_PROBE_IRRADIANCE_TEXELS);
            float expected = 0.0F;
            const std::uint32_t frames = hysteresis > 0.0F ? 6 : 14;
            for (std::uint32_t frame = 1; frame <= frames; ++frame)
            {
                const ProbeReadback readback = runner.run(renderer, view, 1);
                expected = frame == 1 ? to_half(EMISSION) : to_half((EMISSION + ALBEDO * expected) * (1.0F - hysteresis) + expected * hysteresis);
                ASSERT_FALSE(readback.irradiance.empty());
                // Every inner probe's interior texels.
                double largest = 0.0;
                for (std::uint32_t z = 1; z <= 4; ++z)
                {
                    for (std::uint32_t y = 1; y <= 4; ++y)
                    {
                        for (std::uint32_t x = 1; x <= 4; ++x)
                        {
                            const std::uint32_t probe = x + 6 * (y + 6 * z);
                            for (std::uint32_t texel = 0; texel < RENDERER_PROBE_IRRADIANCE_TEXELS * RENDERER_PROBE_IRRADIANCE_TEXELS; ++texel)
                            {
                                const float value = atlas_value(readback.irradiance, atlas.width, probe, RENDERER_PROBE_IRRADIANCE_TEXELS,
                                                                texel % RENDERER_PROBE_IRRADIANCE_TEXELS, texel / RENDERER_PROBE_IRRADIANCE_TEXELS, 0);
                                largest = std::max(largest, std::abs(static_cast<double>(value) - expected) / expected);
                            }
                        }
                    }
                }
                EXPECT_LT(largest, 3.0e-3) << to_string(method) << ", hysteresis " << hysteresis << ", frame " << frame << ": inner probes off " << largest << " of " << expected;
                // Classification: inner probes on, the probes in the walls off.
                std::uint32_t wrong_states = 0;
                for (std::uint32_t probe = 0; probe < 216; ++probe)
                {
                    const std::uint32_t x = probe % 6;
                    const std::uint32_t y = probe / 6 % 6;
                    const std::uint32_t z = probe / 36;
                    const bool in_the_walls = x == 0 || x == 5 || y == 0 || y == 5 || z == 0 || z == 5;
                    const float state = atlas_value(readback.irradiance, atlas.width, probe, RENDERER_PROBE_IRRADIANCE_TEXELS, 3, 3, 3);
                    wrong_states += state == (in_the_walls ? 0.0F : 1.0F) ? 0U : 1U;
                }
                EXPECT_EQ(wrong_states, 0U) << to_string(method) << ", frame " << frame << ": probes classified wrongly";
                // The walls in view read it (every pixel is a wall).
                double shown = 0.0;
                for (std::size_t pixel = 0; pixel < readback.lit.color.size() / 4; ++pixel)
                {
                    shown = std::max(shown, std::abs(static_cast<double>(readback.lit.color[pixel * 4]) - expected) / expected);
                }
                EXPECT_LT(shown, 4.0e-3) << to_string(method) << ", frame " << frame << ": the debug view off " << shown;
            }
            // Shaded: emission plus the diffuse color times the probes' irradiance.
            description.debug_view = DebugView::SHADED;
            renderer.update_view(view, description);
            const ProbeReadback shaded = runner.run(renderer, view, 1);
            const float next = to_half((EMISSION + ALBEDO * expected) * (1.0F - hysteresis) + expected * hysteresis);
            double largest = 0.0;
            for (std::size_t pixel = 0; pixel < shaded.lit.color.size() / 4; ++pixel)
            {
                largest = std::max(largest, std::abs(static_cast<double>(shaded.lit.color[pixel * 4]) - (EMISSION + ALBEDO * next)) / (EMISSION + ALBEDO * next));
            }
            EXPECT_LT(largest, 4.0e-3) << to_string(method) << ", hysteresis " << hysteresis << ": shaded walls off " << largest;
            if (hysteresis == 0.0F)
            {
                EXPECT_NEAR(EMISSION + ALBEDO * next, EMISSION / (1.0F - ALBEDO), 2.0e-3F * EMISSION / (1.0F - ALBEDO));
            }
            std::println("{} ({}), hysteresis {}: inner probes at {:.5f} after {} frames, walls shaded at {:.5f}", m_physical_device->properties().name, method,
                         hysteresis, expected, frames, EMISSION + ALBEDO * next);
        }
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(ProbeGpuTest, VisibilityKeepsProbesBehindAWallOut)
{
    // Two closed rooms side by side, a solid wall between them (each an inward-facing box, the gap between them inside the wall; an
    // outward-facing shell around both: the probe layer outside the rooms is inside it, classified off). The left room's walls emit 0.8,
    // the right room's 0.2, neither reflects: each room's probes hold its own walls' radiance. Seen from the left room, the PROBE_VOLUMES
    // debug view reads 0.8 everywhere — also beside the wall, whose interpolation cells hold right-room probes: their distances, which
    // stop at the wall's other face, keep them out (Chebyshev). Without that they would pull those pixels toward 0.2.
    constexpr Extent EXTENT{.width = 96, .height = 54, .depth = 1};
    constexpr float LEFT = 0.8F;
    constexpr float RIGHT = 0.2F;
    for (const TraceMethod method : methods())
    {
        Renderer renderer{*m_device, probe_description(method, 512)};
        Scene& scene = renderer.scene();
        const MeshData room = room_mesh(1.0F);
        const MeshHandle room_handle = scene.add_mesh({.vertices = room.vertices, .indices = room.indices});
        const MeshData shell = cube_mesh();
        const MeshHandle shell_handle = scene.add_mesh({.vertices = shell.vertices, .indices = shell.indices});
        const MaterialHandle left = scene.add_material({.base_color = {.x = 0.0F, .y = 0.0F, .z = 0.0F, .w = 1.0F}, .emissive = {.x = LEFT, .y = LEFT, .z = LEFT},
                                                        .specular_factor = 0.0F});
        const MaterialHandle right = scene.add_material({.base_color = {.x = 0.0F, .y = 0.0F, .z = 0.0F, .w = 1.0F},
                                                         .emissive = {.x = RIGHT, .y = RIGHT, .z = RIGHT}, .specular_factor = 0.0F});
        const MaterialHandle dark = scene.add_material({.base_color = {.x = 0.3F, .y = 0.3F, .z = 0.3F, .w = 1.0F}});
        // Rooms from x = -4 to -0.1 and from 0.1 to 4, 4 m high and deep; the shell from -5 to 5, 6 m high and deep.
        (void)scene.add_instance({.mesh = room_handle, .material = left,
                                  .transform = {.translation = {.x = -2.05}, .scale = {.x = 3.9F, .y = 4.0F, .z = 4.0F}}});
        (void)scene.add_instance({.mesh = room_handle, .material = right,
                                  .transform = {.translation = {.x = 2.05}, .scale = {.x = 3.9F, .y = 4.0F, .z = 4.0F}}});
        (void)scene.add_instance({.mesh = shell_handle, .material = dark, .transform = {.scale = {.x = 10.0F, .y = 6.0F, .z = 6.0F}}});
        ViewDescription description = probe_view({.x = -2.5F, .y = 0.3F, .z = 0.4F}, {.x = 0.0F, .y = -0.2F, .z = -0.3F}, EXTENT);
        description.debug_view = DebugView::PROBE_VOLUMES;
        const ViewHandle view = renderer.add_view(description);
        ProbeRunner runner{*m_device, EXTENT, 512};
        (void)runner.run(renderer, view, 3);
        // Probe planes: x from -4.5 to 4.5 (none inside the wall: it lies between -0.5 and 0.5), y and z from -2.5 to 2.5.
        (void)scene.add_probe_volume({.origin = {.x = -4.5, .y = -2.5, .z = -2.5}, .spacing = {.x = 1.0F, .y = 1.0F, .z = 1.0F}, .counts = {10, 6, 6},
                                      .hysteresis = 0.0F});
        const ProbeReadback readback = runner.run(renderer, view, 2);
        const double expected = to_half(LEFT);
        double largest = 0.0;
        std::size_t walls = 0;
        for (std::size_t pixel = 0; pixel < readback.lit.color.size() / 4; ++pixel)
        {
            largest = std::max(largest, std::abs(static_cast<double>(readback.lit.color[pixel * 4]) - expected) / expected);
            walls += readback.lit.depth[pixel] > 0.0F ? 1U : 0U;
        }
        std::println("{} ({}): the left room's walls read within {:.4f} % of their probes' value", m_physical_device->properties().name, method,
                     largest * 100.0);
        EXPECT_EQ(walls, readback.lit.depth.size()); // every pixel is a wall of the left room
        EXPECT_LT(largest, 4.0e-3) << to_string(method);
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(ProbeGpuTest, VolumesChangeOnlyThePixelsTheyCoverAndNeedATracer)
{
    // The test scene shaded under its sun: a volume far away changes no pixel (its coverage is 0 everywhere: the same bits), a volume
    // around the scene changes the pixels it covers; without a tracer no probe is traced and the picture is the one without volumes.
    constexpr Extent EXTENT{.width = 160, .height = 90, .depth = 1};
    const ProbeVolumeDescription around{.origin = {.x = -6.0, .y = 0.25, .z = -10.0}, .spacing = {.x = 1.5F, .y = 1.2F, .z = 1.5F}, .counts = {9, 4, 9}};
    ProbeVolumeDescription far = around;
    far.origin = {.x = 5000.0, .y = 0.25, .z = 5000.0};
    const auto picture = [&](TraceMethod method,
                             const ProbeVolumeDescription* volume,
                             std::uint32_t* updated) -> std::vector<float>
    {
        Renderer renderer{*m_device, probe_description(method, 4096)};
        TestScene world{};
        world.build(renderer.scene());
        if (volume != nullptr)
        {
            (void)renderer.scene().add_probe_volume(*volume);
        }
        const ViewHandle view = renderer.add_view(probe_view({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, EXTENT));
        ProbeRunner runner{*m_device, EXTENT, 4096};
        const ProbeReadback readback = runner.run(renderer, view, 4);
        *updated = renderer.statistics().probes_updated;
        EXPECT_EQ(readback.irradiance.empty(), method == TraceMethod::NONE || volume == nullptr);
        return readback.lit.color;
    };
    std::uint32_t updated = 0;
    for (const TraceMethod method : methods())
    {
        const std::vector<float> without = picture(method, nullptr, &updated);
        EXPECT_EQ(updated, 0U);
        const std::vector<float> beside = picture(method, &far, &updated);
        EXPECT_EQ(updated, 324U);
        EXPECT_EQ(without, beside) << to_string(method) << ": a volume covering no pixel changed some";
        const std::vector<float> covered = picture(method, &around, &updated);
        std::size_t changed = 0;
        for (std::size_t value = 0; value < covered.size(); value += 4)
        {
            changed += covered[value] != without[value] ? 1U : 0U;
        }
        std::println("{} ({}): a volume around the scene changed {} of {} pixels", m_physical_device->properties().name, method, changed, covered.size() / 4);
        EXPECT_GT(changed, covered.size() / 4 / 4);
    }
    const std::vector<float> untraced = picture(TraceMethod::NONE, nullptr, &updated);
    const std::vector<float> untraced_volume = picture(TraceMethod::NONE, &around, &updated);
    EXPECT_EQ(updated, 0U);
    EXPECT_EQ(untraced, untraced_volume) << "a volume changed pixels without a tracer";
    EXPECT_TRUE(take_validation_messages().empty());
}

// ------------------------------------------------------------------------------------------------------------ the path tracer

TEST_P(ProbeGpuTest, PathsConvergeToTheRadianceOfAClosedEmissiveBox)
{
    // The white furnace of the path tracer: inside a closed room whose walls emit Le and reflect ρ diffusely, every path gathers
    // Le Σ ρᵇ over its bounces (RENDERER_PATH_BOUNCES at most; Russian roulette unbiased): the mean over the picture within 0.5 %, every
    // pixel within 10 % after 512 paths (a pixel's standard error is near 1.3 % then: the 2304 pixels' farthest stays within the bound;
    // after 128 paths it reached 11.7 %).
    constexpr Extent EXTENT{.width = 64, .height = 36, .depth = 1};
    constexpr float EMISSION = 0.8F;
    constexpr float ALBEDO = 0.5F;
    constexpr std::uint32_t SAMPLES = 512;
    const double expected = EMISSION * (1.0 - std::pow(static_cast<double>(ALBEDO), RENDERER_PATH_BOUNCES + 1)) / (1.0 - ALBEDO);
    for (const TraceMethod method : methods())
    {
        Renderer renderer{*m_device, probe_description(method, 64)};
        Scene& scene = renderer.scene();
        const MeshData room = room_mesh(4.0F);
        const MeshHandle mesh = scene.add_mesh({.vertices = room.vertices, .indices = room.indices});
        const MaterialHandle wall = scene.add_material({.base_color = {.x = ALBEDO, .y = ALBEDO, .z = ALBEDO, .w = 1.0F},
                                                        .emissive = {.x = EMISSION, .y = EMISSION, .z = EMISSION},
                                                        .roughness = 1.0F,
                                                        .specular_factor = 0.0F});
        (void)scene.add_instance({.mesh = mesh, .material = wall});
        ViewDescription description = probe_view({.y = 0.3F, .z = 1.5F}, {.x = 0.4F, .y = 0.0F, .z = -2.0F}, EXTENT);
        description.path_tracing = true;
        const ViewHandle view = renderer.add_view(description);
        ProbeRunner runner{*m_device, EXTENT, 64};
        (void)runner.run(renderer, view, 3);
        const ProbeReadback readback = runner.run(renderer, view, SAMPLES);
        ASSERT_GE(readback.path_samples, SAMPLES);
        double sum = 0.0;
        double largest = 0.0;
        const std::size_t pixels = readback.lit.color.size() / 4;
        for (std::size_t pixel = 0; pixel < pixels; ++pixel)
        {
            const double value = readback.lit.color[pixel * 4];
            sum += value;
            largest = std::max(largest, std::abs(value - expected) / expected);
        }
        const double mean = sum / static_cast<double>(pixels);
        std::println("{} ({}): {} paths a pixel, mean {:.5f} for {:.5f}, farthest pixel {:.2f} %", m_physical_device->properties().name, method,
                     readback.path_samples, mean, expected, largest * 100.0);
        EXPECT_NEAR(mean, expected, 5.0e-3 * expected);
        EXPECT_LT(largest, 0.1);
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(ProbeGpuTest, PathTracedAndRealTimeShadingAgreeOnALitPlane)
{
    // A colored plane filling the view under a sun and the view's ambient light (no shadow map, no sky, its dielectric specular off):
    // every path is the sun's next-event estimate on the plane, then a miss seeing the ambient light — the same radiance as the real-time
    // shading, pixel by pixel. The base color lies on 8-bit steps: the real-time shading reads it from the G-buffer's 8-bit channels (a
    // color between steps would differ by up to half a step: 0.65 % for 0.3).
    constexpr Extent EXTENT{.width = 64, .height = 36, .depth = 1};
    for (const TraceMethod method : methods())
    {
        Renderer renderer{*m_device, probe_description(method, 64)};
        Scene& scene = renderer.scene();
        const MeshData floor = plane_mesh(400.0F, 1);
        const MeshHandle mesh = scene.add_mesh({.vertices = floor.vertices, .indices = floor.indices});
        const MaterialHandle gray = scene.add_material({.base_color = {.x = 153.0F / 255.0F, .y = 115.0F / 255.0F, .z = 77.0F / 255.0F, .w = 1.0F},
                                                        .roughness = 0.8F,
                                                        .specular_factor = 0.0F});
        (void)scene.add_instance({.mesh = mesh, .material = gray});
        (void)scene.add_light({.kind = LightKind::DIRECTIONAL, .direction = normalized(Vector3{.x = 0.3F, .y = -1.0F, .z = -0.4F}), .intensity = 3.0F});
        ViewDescription description = probe_view({.y = 6.0F}, {.y = 0.0F, .z = -1.5F}, EXTENT);
        const ViewHandle view = renderer.add_view(description);
        ProbeRunner runner{*m_device, EXTENT, 64};
        const ProbeReadback real_time = runner.run(renderer, view, 3);
        description.path_tracing = true;
        renderer.update_view(view, description);
        const ProbeReadback traced = runner.run(renderer, view, 8);
        EXPECT_EQ(traced.path_samples, 8U);
        double largest = 0.0;
        for (std::size_t value = 0; value < real_time.lit.color.size(); ++value)
        {
            if (value % 4 == 3)
            {
                continue;
            }
            const double expected = real_time.lit.color[value];
            largest = std::max(largest, std::abs(traced.lit.color[value] - expected) / std::max(expected, 1.0e-3));
        }
        std::println("{} ({}): path-traced and real-time shading of the lit plane differ by {:.4f} % at most", m_physical_device->properties().name, method,
                     largest * 100.0);
        EXPECT_LT(largest, 2.0e-3);
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(ProbeGpuTest, PathTracedCurvedSurfacesShadeWithTheirInterpolatedNormals)
{
    // A tessellated sphere under a sun (no ambient light, no sky, its dielectric specular off, its base color on 8-bit steps): a path is
    // the sun's next-event estimate at its first hit, then a miss. The path tracer shades with the interpolated vertex normal, as the
    // real-time shading does: averaged over 64 paths a pixel (each through a random point of the pixel) the two agree within the change
    // of the normal across a pixel; shaded with the triangles' own normals the facets would show (several percent apart).
    constexpr Extent EXTENT{.width = 96, .height = 96, .depth = 1};
    for (const TraceMethod method : methods())
    {
        Renderer renderer{*m_device, probe_description(method, 64)};
        Scene& scene = renderer.scene();
        const MeshData ball = sphere_mesh(24, 12);
        const MeshHandle mesh = scene.add_mesh({.vertices = ball.vertices, .indices = ball.indices});
        const MaterialHandle gray = scene.add_material({.base_color = {.x = 153.0F / 255.0F, .y = 153.0F / 255.0F, .z = 153.0F / 255.0F, .w = 1.0F},
                                                        .roughness = 0.8F,
                                                        .specular_factor = 0.0F});
        (void)scene.add_instance({.mesh = mesh, .material = gray});
        (void)scene.add_light({.kind = LightKind::DIRECTIONAL, .direction = normalized(Vector3{.x = -0.4F, .y = -0.6F, .z = -0.7F}), .intensity = 3.0F});
        ViewDescription description = probe_view({.z = 2.4F}, {}, EXTENT);
        description.ambient = {};
        description.background = {};
        const ViewHandle view = renderer.add_view(description);
        ProbeRunner runner{*m_device, EXTENT, 64};
        const ProbeReadback real_time = runner.run(renderer, view, 3);
        description.path_tracing = true;
        renderer.update_view(view, description);
        const ProbeReadback traced = runner.run(renderer, view, 64);
        double sum = 0.0;
        std::size_t counted = 0;
        for (std::uint32_t y = 1; y + 1 < EXTENT.height; ++y)
        {
            for (std::uint32_t x = 1; x + 1 < EXTENT.width; ++x)
            {
                const std::size_t pixel = std::size_t{y} * EXTENT.width + x;
                const double expected = real_time.lit.color[pixel * 4];
                // Pixels whose paths all meet the sphere (its silhouette's pixels are partly background), away from the terminator.
                bool inside = true;
                for (std::uint32_t neighbor = 0; neighbor < 9; ++neighbor)
                {
                    inside = inside && real_time.lit.depth[(std::size_t{y} + neighbor / 3 - 1) * EXTENT.width + x + neighbor % 3 - 1] > 0.0F;
                }
                if (!inside || expected < 0.1)
                {
                    continue;
                }
                sum += std::abs(traced.lit.color[pixel * 4] - expected) / expected;
                ++counted;
            }
        }
        const double mean = sum / static_cast<double>(counted);
        std::println("{} ({}): over {} lit pixels of the sphere, path-traced and real-time shading differ by {:.4f} % on average",
                     m_physical_device->properties().name, method, counted, mean * 100.0);
        EXPECT_GT(counted, 800U);
        EXPECT_LT(mean, 5.0e-3) << to_string(method);
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(ProbeGpuTest, AccumulationsStartAgainWhenTheCameraOrTheSceneChanges)
{
    constexpr Extent EXTENT{.width = 64, .height = 36, .depth = 1};
    Renderer renderer{*m_device, probe_description(TraceMethod::SOFTWARE, 64)};
    TestScene world{};
    world.build(renderer.scene());
    ViewDescription description = probe_view({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, EXTENT);
    description.path_tracing = true;
    const ViewHandle view = renderer.add_view(description);
    ProbeRunner runner{*m_device, EXTENT, 64};
    (void)runner.run(renderer, view, 4); // the scene uploaded (its records change while it does)
    const std::uint32_t settled = runner.run(renderer, view, 1).path_samples;
    EXPECT_EQ(runner.run(renderer, view, 3).path_samples, settled + 3);
    // The camera moves: the next frame starts again.
    description.camera.position.x += 0.25F;
    renderer.update_view(view, description);
    EXPECT_EQ(runner.run(renderer, view, 1).path_samples, 1U);
    EXPECT_EQ(runner.run(renderer, view, 2).path_samples, 3U);
    // A material changes.
    renderer.scene().update_material(world.materials[0], {.base_color = {.x = 0.1F, .y = 0.9F, .z = 0.2F, .w = 1.0F}});
    EXPECT_EQ(runner.run(renderer, view, 1).path_samples, 1U);
    // The debug view changes; then path tracing is turned off (no accumulation) and on again.
    description.debug_view = DebugView::NORMALS;
    renderer.update_view(view, description);
    EXPECT_EQ(runner.run(renderer, view, 1).path_samples, 1U);
    description.debug_view = DebugView::SHADED;
    description.path_tracing = false;
    renderer.update_view(view, description);
    EXPECT_EQ(runner.run(renderer, view, 1).path_samples, 0U);
    description.path_tracing = true;
    renderer.update_view(view, description);
    const ProbeReadback again = runner.run(renderer, view, 1);
    EXPECT_EQ(again.path_samples, 1U);
    for (const float value : again.lit.color)
    {
        ASSERT_TRUE(std::isfinite(value));
    }
    EXPECT_TRUE(take_validation_messages().empty());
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
        << comparison.maximum_delta_e << ", SSIM " << comparison.mean_ssim;
}

TEST_P(ProbeGpuTest, ProbeLitAndPathTracedPicturesAgainstTheirReferences)
{
    // The test scene under its sun: lit by a probe volume around it (16 frames: several bounces; rays leaving the scene see the view's
    // ambient light, as the shading beyond the volume does), its PROBE_VOLUMES debug view, and path traced (256 paths a pixel); both
    // tracers against the same pictures.
    constexpr Extent EXTENT{.width = 480, .height = 270, .depth = 1};
    const ProbeVolumeDescription around{.origin = {.x = -6.0, .y = 0.25, .z = -10.0}, .spacing = {.x = 1.5F, .y = 1.2F, .z = 1.5F}, .counts = {9, 4, 9},
                                        .environment = ViewDescription{}.ambient};
    for (const TraceMethod method : methods())
    {
        Renderer renderer{*m_device, probe_description(method, 4096)};
        TestScene world{};
        world.build(renderer.scene());
        (void)renderer.scene().add_probe_volume(around);
        ViewDescription description = probe_view({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, EXTENT);
        description.culling = CullingMode::FRUSTUM_AND_OCCLUSION;
        const ViewHandle view = renderer.add_view(description);
        ProbeRunner runner{*m_device, EXTENT, 4096};
        expect_reference({.extent = EXTENT, .rgba = runner.run(renderer, view, 16).lit.output}, "probe_volumes_shaded", GetParam());
        description.debug_view = DebugView::PROBE_VOLUMES;
        renderer.update_view(view, description);
        expect_reference({.extent = EXTENT, .rgba = runner.run(renderer, view, 1).lit.output}, "probe_volumes_irradiance", GetParam());
        description.debug_view = DebugView::SHADED;
        description.path_tracing = true;
        renderer.update_view(view, description);
        const ProbeReadback traced = runner.run(renderer, view, 256);
        EXPECT_EQ(traced.path_samples, 256U);
        expect_reference({.extent = EXTENT, .rgba = traced.lit.output}, "path_traced", GetParam());
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(ProbeGpuTest, TheProbeAndPathPassesAreMeasured)
{
    // The test scene at 1920 × 1080 with a volume of 324 probes around it, then path traced: the GPU time of their passes.
    constexpr Extent EXTENT{.width = 1920, .height = 1080, .depth = 1};
    const ProbeVolumeDescription around{.origin = {.x = -6.0, .y = 0.25, .z = -10.0}, .spacing = {.x = 1.5F, .y = 1.2F, .z = 1.5F}, .counts = {9, 4, 9}};
    for (const TraceMethod method : methods())
    {
        Renderer renderer{*m_device, probe_description(method, 4096)};
        TestScene world{};
        world.build(renderer.scene());
        (void)renderer.scene().add_probe_volume(around);
        ViewDescription description = probe_view({.x = 1.0F, .y = 2.4F, .z = 5.0F}, {.y = 0.8F, .z = -4.0F}, EXTENT);
        const ViewHandle view = renderer.add_view(description);
        ProbeRunner runner{*m_device, EXTENT, 4096};
        std::map<std::string, double> totals{};
        std::uint32_t timed = 0;
        const auto measure = [&](std::uint32_t frames)
        {
            totals.clear();
            timed = 0;
            for (std::uint32_t frame = 0; frame < frames; ++frame)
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
        };
        const auto report = [&](std::string_view what)
        {
            std::println("{} ({}): GPU time of {}", m_physical_device->properties().name, method, what);
            for (const auto& [name, milliseconds] : totals)
            {
                if (name.find("probe") != std::string::npos || name.find("path") != std::string::npos || name.ends_with(": shade"))
                {
                    std::println("  {:<52} {:8.3f} ms", name, milliseconds / timed);
                }
            }
        };
        measure(16);
        report("the probe volume's passes (324 probes, 128 rays each) and the shading");
        description.path_tracing = true;
        renderer.update_view(view, description);
        measure(12);
        report("a path a pixel");
        EXPECT_GT(timed, 0U);
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

} // namespace
