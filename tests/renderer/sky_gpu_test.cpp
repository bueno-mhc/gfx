// The sky on every GPU of the machine, with the validation layers and synchronization validation: the atmosphere's tables, each
// view's sky-view table and aerial perspective volume, the captured environment (its levels, prefiltered levels and irradiance)
// against gfx.renderer:atmosphere and gfx.renderer:environment evaluated on the CPU; a white furnace under a constant environment;
// reflection probes captured from six views and read with parallax; the pictures of a day (sunrise, noon, sunset, from 10 km) and of
// the environment's debug views against references; triangles with corners on the camera's plane (a resolve defect the captures
// found).
#include <gtest/gtest.h>

#include "renderer_test_support.hpp"

import render_graph_examples.image;

namespace
{

using namespace gfx::tests::renderer_gpu;
using render_graph_examples::RgbaImage;
namespace shading = gfx::renderer::shading;
using shading::Double3;

constexpr double PI = 3.14159265358979323846;

auto
half_to_float(std::uint16_t bits) -> float
{
    std::float16_t value{};
    std::memcpy(&value, &bits, sizeof(bits));
    return static_cast<float>(value);
}

auto
halves_to_floats(std::span<const std::byte> bytes) -> std::vector<float>
{
    std::vector<float> values(bytes.size() / 2);
    for (std::size_t index = 0; index < values.size(); ++index)
    {
        std::uint16_t bits = 0;
        std::memcpy(&bits, bytes.data() + index * 2, 2);
        values[index] = half_to_float(bits);
    }
    return values;
}

auto
to_double3(const std::array<float, 3>& value) -> Double3
{
    return {.x = value[0], .y = value[1], .z = value[2]};
}

auto
add(Double3 a,
    Double3 b) -> Double3
{
    return {.x = a.x + b.x, .y = a.y + b.y, .z = a.z + b.z};
}

auto
scale(Double3 a,
      double factor) -> Double3
{
    return {.x = a.x * factor, .y = a.y * factor, .z = a.z * factor};
}

auto
multiply(Double3 a,
         Double3 b) -> Double3
{
    return {.x = a.x * b.x, .y = a.y * b.y, .z = a.z * b.z};
}

/// The atmosphere the GPU saw (its record's single-precision values) as the CPU references take it.
auto
atmosphere_of(const GpuAtmosphere& record) -> AtmosphereDescription
{
    return {.bottom_radius = record.bottom_radius,
            .top_radius = record.top_radius,
            .rayleigh_scattering = to_double3(record.rayleigh_scattering),
            .rayleigh_scale_height = record.rayleigh_scale_height,
            .mie_scattering = to_double3(record.mie_scattering),
            .mie_absorption = to_double3(record.mie_absorption),
            .mie_scale_height = record.mie_scale_height,
            .mie_anisotropy = record.mie_anisotropy,
            .ozone_absorption = to_double3(record.ozone_absorption),
            .ozone_center = record.ozone_center,
            .ozone_half_width = record.ozone_half_width,
            .ground_albedo = to_double3(record.ground_albedo),
            .multiple_scattering_factor = record.multiple_scattering_factor};
}

/// The view's camera from the planet's center, kept above the ground (as the shaders keep it).
auto
planet_camera_of(const GpuView& view,
                 const AtmosphereDescription& atmosphere) -> Double3
{
    Double3 camera = to_double3(view.planet_camera);
    const double radius = std::sqrt(shading::dot(camera, camera));
    const double lowest = atmosphere.bottom_radius + 0.001;
    return radius < lowest ? scale(camera, lowest / radius) : camera;
}

/// The point of device coordinates @p device at reversed depth @p depth under the view's inverse view-projection.
auto
unprojected(const GpuView& view,
            double x,
            double y,
            double depth) -> Double3
{
    const std::array<float, 16>& m = view.inverse_view_projection;
    const std::array<double, 4> point{x, y, depth, 1.0};
    std::array<double, 4> result{};
    for (std::uint32_t row = 0; row < 4; ++row)
    {
        for (std::uint32_t column = 0; column < 4; ++column)
        {
            result[row] += static_cast<double>(m[column * 4 + row]) * point[column];
        }
    }
    return {.x = result[0] / result[3], .y = result[1] / result[3], .z = result[2] / result[3]};
}

/// Copies a texture of the frame's graph (level 0; every layer, or every depth slice) into a host buffer.
class TextureReader
{
public:
    TextureReader(Device& device,
                  Extent extent,
                  std::uint32_t layers,
                  std::uint32_t texel_bytes)
        : m_extent{extent}
        , m_layers{layers}
        , m_buffer{device.create_buffer({.size = std::uint64_t{extent.width} * extent.height * extent.depth * layers * texel_bytes,
                                         .usage = BufferUsage::TRANSFER_DESTINATION,
                                         .location = MemoryLocation::HOST_READBACK,
                                         .bindless = false,
                                         .debug_name = "test: texture read back"})}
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
            "test: texture read back",
            [&](PassBuilder& pass, Read& data)
            {
                data.texture = texture;
                pass.read(texture, ResourceState::TRANSFER_SOURCE);
                data.buffer = pass.write(buffer, ResourceState::TRANSFER_DESTINATION);
            },
            [extent = m_extent, layers = m_layers](const Read& data, PassContext& context, TransferRecorder& recorder)
            {
                const std::array region{BufferImageCopyRegion{.image_subresource = {.array_layer_count = layers}, .image_extent = extent}};
                recorder.copy_image_to_buffer(context.image(data.texture), ImageLayout::TRANSFER_SOURCE, context.buffer(data.buffer), region);
            });
    }

    [[nodiscard]] auto bytes() const -> std::span<const std::byte>
    {
        m_buffer->invalidate_mapped_range();
        return m_buffer->mapped_memory();
    }

private:
    Extent m_extent{};
    std::uint32_t m_layers{1};
    std::unique_ptr<Buffer> m_buffer{};
};

/// A render graph running a renderer's frames; each frame's extra passes declared by a callback, the GPU waited for.
class SkyFrames
{
public:
    SkyFrames(Device& device,
              Extent extent)
        : m_graph{device, {.frames_in_flight = 2, .reference_extent = extent, .debug_name = "sky test graph"}}
    {
    }

    ~SkyFrames()
    {
        m_graph.wait_idle();
    }

    SkyFrames(const SkyFrames&) = delete;
    auto operator=(const SkyFrames&) -> SkyFrames& = delete;

    template<class Extra>
    auto run(Renderer& renderer,
             Extra&& extra) -> std::uint64_t
    {
        ++m_frame;
        m_graph.begin_frame(m_frame);
        renderer.declare(m_graph);
        extra(m_graph);
        m_graph.execute();
        m_graph.wait_idle();
        return m_frame;
    }

    auto run(Renderer& renderer) -> std::uint64_t
    {
        return run(renderer, [](RenderGraph&) {});
    }

    [[nodiscard]] auto graph() noexcept -> RenderGraph&
    {
        return m_graph;
    }

private:
    RenderGraph m_graph;
    std::uint64_t m_frame{0};
};

/// The sun of a day: direction from a time of day, 120 000 lux of white above the atmosphere, the disk 0.27° across.
auto
add_sun(Scene& scene,
        double solar_hour) -> LightHandle
{
    const Double3 toward = sun_direction(45.0 * PI / 180.0, 172.0, solar_hour);
    return scene.add_light({.kind = LightKind::DIRECTIONAL,
                            .direction = {.x = static_cast<float>(-toward.x), .y = static_cast<float>(-toward.y), .z = static_cast<float>(-toward.z)},
                            .intensity = 120000.0F,
                            .radius = 0.00467F});
}

auto
sky_view(Vector3 eye,
         Vector3 target,
         Extent extent,
         float ev100,
         DebugView debug_view = DebugView::SHADED) -> ViewDescription
{
    return {.camera = test_camera(eye, target, static_cast<float>(extent.width) / static_cast<float>(extent.height)),
            .extent = extent,
            .debug_view = debug_view,
            .culling = CullingMode::FRUSTUM_AND_OCCLUSION,
            .exposure = exposure_from_ev100(ev100),
            .debug_name = "sky test view"};
}

class SkyGpuTest : public RendererGpuTest
{
protected:
    /// Every level of a renderer-owned RGBA16F image (in SHADER_SAMPLED_READ, left so), each level's layers one after another.
    [[nodiscard]] auto read_levels(const Image& image,
                                   std::uint32_t levels,
                                   std::uint32_t layers) -> std::vector<std::vector<float>>
    {
        const Extent extent = image.extent();
        std::vector<std::uint64_t> offsets{};
        std::uint64_t size = 0;
        for (std::uint32_t level = 0; level < levels; ++level)
        {
            offsets.push_back(size);
            size += std::uint64_t{std::max(extent.width >> level, 1U)} * std::max(extent.height >> level, 1U) * layers * 8;
        }
        std::unique_ptr<Buffer> readback =
            m_device->create_buffer({.size = size, .usage = BufferUsage::TRANSFER_DESTINATION, .location = MemoryLocation::HOST_READBACK, .bindless = false});
        run([&](GraphicsRecorder& recorder)
        {
            const std::array before{image_barrier(image.handle(), ResourceState::SHADER_SAMPLED_READ, ResourceState::TRANSFER_SOURCE)};
            recorder.barrier({.image_barriers = before});
            std::vector<BufferImageCopyRegion> regions{};
            for (std::uint32_t level = 0; level < levels; ++level)
            {
                regions.push_back({.buffer_offset = offsets[level],
                                   .image_subresource = {.mip_level = level, .array_layer_count = layers},
                                   .image_extent = {.width = std::max(extent.width >> level, 1U), .height = std::max(extent.height >> level, 1U), .depth = 1}});
            }
            recorder.copy_image_to_buffer(image.handle(), ImageLayout::TRANSFER_SOURCE, readback->handle(), regions);
            const std::array after{image_barrier(image.handle(), ResourceState::TRANSFER_SOURCE, ResourceState::SHADER_SAMPLED_READ)};
            const std::array host{buffer_barrier(readback->handle(), ResourceState::TRANSFER_DESTINATION, ResourceState::HOST_READ)};
            recorder.barrier({.buffer_barriers = host, .image_barriers = after});
        });
        readback->invalidate_mapped_range();
        std::vector<std::vector<float>> result{};
        for (std::uint32_t level = 0; level < levels; ++level)
        {
            const std::uint64_t end = level + 1 < levels ? offsets[level + 1] : size;
            result.push_back(halves_to_floats(readback->mapped_memory().subspan(offsets[level], end - offsets[level])));
        }
        return result;
    }
};

INSTANTIATE_TEST_SUITE_P(Gpu,
                         SkyGpuTest,
                         testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

/// Expects @p gpu (RGBA floats, @p count entries) to match @p cpu entry by entry within @p relative of the CPU's value plus
/// @p absolute; returns the largest relative difference.
template<class Reference>
auto
expect_entries(std::span<const float> gpu,
               std::size_t count,
               double relative,
               double absolute,
               std::string_view what,
               Reference&& cpu) -> double
{
    double largest = 0.0;
    std::size_t failures = 0;
    for (std::size_t entry = 0; entry < count; ++entry)
    {
        const Double3 expected = cpu(entry);
        const std::array<double, 3> values{expected.x, expected.y, expected.z};
        for (std::uint32_t channel = 0; channel < 3; ++channel)
        {
            const double difference = std::abs(static_cast<double>(gpu[entry * 4 + channel]) - values[channel]);
            largest = std::max(largest, difference / std::max(std::abs(values[channel]), absolute / relative));
            if (difference > relative * std::abs(values[channel]) + absolute && ++failures <= 5)
            {
                ADD_FAILURE() << what << " entry " << entry << " channel " << channel << ": GPU " << gpu[entry * 4 + channel] << ", CPU " << values[channel];
            }
        }
    }
    EXPECT_EQ(failures, 0U) << what;
    std::println("{}: largest relative difference from the CPU {:.2e}", what, largest);
    return largest;
}

// ------------------------------------------------------------------------------------------------------------ tests

TEST_P(SkyGpuTest, TheAtmosphereTablesAndEachViewsSkyMatchTheCpu)
{
    constexpr Extent EXTENT{.width = 160, .height = 90, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    TestScene scene{};
    scene.build(renderer.scene());
    renderer.scene().set_sky({.enabled = true, .sun = add_sun(renderer.scene(), 16.5)});
    const ViewHandle view = renderer.add_view(sky_view({.x = 2.0F, .y = 40.0F, .z = 12.0F}, {.x = -10.0F, .y = 35.0F, .z = -30.0F}, EXTENT, 14.0F));
    SkyFrames frames{*m_device, EXTENT};
    TextureReader sky_reader{*m_device, {.width = RENDERER_SKY_VIEW_WIDTH, .height = RENDERER_SKY_VIEW_HEIGHT, .depth = 1}, 1, 8};
    TextureReader aerial_reader{*m_device,
                                {.width = RENDERER_AERIAL_PERSPECTIVE_SIZE, .height = RENDERER_AERIAL_PERSPECTIVE_SIZE, .depth = RENDERER_AERIAL_PERSPECTIVE_SLICES},
                                1,
                                8};
    const auto read_sky = [&](RenderGraph& graph)
    {
        sky_reader.declare(graph, renderer.outputs(view).sky_view);
        aerial_reader.declare(graph, renderer.outputs(view).aerial_perspective);
    };
    (void)frames.run(renderer, read_sky);
    EXPECT_TRUE(renderer.statistics().atmosphere_tables_computed);
    EXPECT_TRUE(renderer.statistics().environment_captured);
    (void)frames.run(renderer, read_sky);
    // Nothing changed: the tables and the environment are kept.
    EXPECT_FALSE(renderer.statistics().atmosphere_tables_computed);
    EXPECT_FALSE(renderer.statistics().environment_captured);

    const GpuAtmosphere record = renderer.scene().atmosphere_record();
    const AtmosphereDescription atmosphere = atmosphere_of(record);
    const atmosphere::Table transmittance = atmosphere::transmittance_table(atmosphere);
    const atmosphere::Table multiple = atmosphere::multiple_scattering_table(atmosphere, transmittance);

    // The tables: half precision (11 significant bits) and single-precision integration.
    const std::vector<std::vector<float>> gpu_transmittance = read_levels(renderer.transmittance_table(), 1, 1);
    (void)expect_entries(gpu_transmittance[0], transmittance.values.size(), 2e-3, 1e-5, "transmittance table",
                         [&](std::size_t entry) { return transmittance.values[entry]; });
    const std::vector<std::vector<float>> gpu_multiple = read_levels(renderer.multiple_scattering_table(), 1, 1);
    (void)expect_entries(gpu_multiple[0], multiple.values.size(), 1e-2, 1e-5, "multiple-scattering table",
                         [&](std::size_t entry) { return multiple.values[entry]; });

    // The view's sky-view table, around its camera 40 m up, under the sun.
    const GpuView& constants = renderer.view_constants(view);
    const Double3 camera = planet_camera_of(constants, atmosphere);
    const double radius = std::sqrt(shading::dot(camera, camera));
    const Double3 sun = to_double3(record.sun_direction);
    const double sun_mu = std::clamp(shading::dot(scale(camera, 1.0 / radius), sun), -1.0, 1.0);
    const atmosphere::Table sky = atmosphere::sky_view_table(atmosphere, transmittance, multiple, radius, sun_mu);
    const std::vector<float> gpu_sky = halves_to_floats(sky_reader.bytes());
    (void)expect_entries(gpu_sky, sky.values.size(), 2e-2, 1e-5, "sky-view table", [&](std::size_t entry) { return sky.values[entry]; });

    // Its aerial perspective volume: the ray through each froxel's center from the near plane, each slice to its depth.
    const std::vector<float> gpu_aerial = halves_to_floats(aerial_reader.bytes());
    const Double3 forward = to_double3(constants.camera_forward);
    const Double3 camera_position = to_double3(constants.camera_position);
    std::vector<Double3> expected(std::size_t{RENDERER_AERIAL_PERSPECTIVE_SIZE} * RENDERER_AERIAL_PERSPECTIVE_SIZE * RENDERER_AERIAL_PERSPECTIVE_SLICES);
    std::vector<double> expected_transmittance(expected.size());
    for (std::uint32_t y = 0; y < RENDERER_AERIAL_PERSPECTIVE_SIZE; ++y)
    {
        for (std::uint32_t x = 0; x < RENDERER_AERIAL_PERSPECTIVE_SIZE; ++x)
        {
            const double device_x = (x + 0.5) / RENDERER_AERIAL_PERSPECTIVE_SIZE * 2.0 - 1.0;
            const double device_y = (y + 0.5) / RENDERER_AERIAL_PERSPECTIVE_SIZE * 2.0 - 1.0;
            const Double3 origin = unprojected(constants, device_x, device_y, 1.0);
            const Double3 direction = shading::normalized(add(unprojected(constants, device_x, device_y, 0.5), scale(origin, -1.0)));
            const Double3 position = add(camera, scale(add(origin, scale(camera_position, -1.0)), 0.001));
            const auto column = atmosphere::aerial_perspective_column(atmosphere, transmittance, multiple, position, direction, sun, shading::dot(direction, forward));
            for (std::uint32_t slice = 0; slice < RENDERER_AERIAL_PERSPECTIVE_SLICES; ++slice)
            {
                const atmosphere::AerialPerspective& value = column[slice];
                const std::size_t index = (std::size_t{slice} * RENDERER_AERIAL_PERSPECTIVE_SIZE + y) * RENDERER_AERIAL_PERSPECTIVE_SIZE + x;
                expected[index] = value.light;
                expected_transmittance[index] = value.transmittance;
            }
        }
    }
    (void)expect_entries(gpu_aerial, expected.size(), 2e-2, 1e-6, "aerial perspective light", [&](std::size_t entry) { return expected[entry]; });
    double largest_transmittance = 0.0;
    for (std::size_t entry = 0; entry < expected.size(); ++entry)
    {
        const double difference = std::abs(gpu_aerial[entry * 4 + 3] - expected_transmittance[entry]);
        largest_transmittance = std::max(largest_transmittance, difference);
        ASSERT_LE(difference, 2e-3) << "aerial perspective transmittance entry " << entry;
    }
    std::println("aerial perspective transmittance: largest difference from the CPU {:.2e}", largest_transmittance);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(SkyGpuTest, TheEnvironmentIsCapturedAveragedPrefilteredAndProjectedAsOnTheCpu)
{
    constexpr Extent EXTENT{.width = 64, .height = 36, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    TestScene scene{};
    scene.build(renderer.scene());
    renderer.scene().set_sky({.enabled = true, .sun = add_sun(renderer.scene(), 9.0)});
    const ViewHandle view = renderer.add_view(sky_view({.y = 1.7F, .z = 8.0F}, {.y = 1.0F}, EXTENT, 14.0F));
    SkyFrames frames{*m_device, EXTENT};
    (void)frames.run(renderer);

    const GpuAtmosphere record = renderer.scene().atmosphere_record();
    const AtmosphereDescription atmosphere = atmosphere_of(record);
    const atmosphere::Table transmittance = atmosphere::transmittance_table(atmosphere);
    const atmosphere::Table multiple = atmosphere::multiple_scattering_table(atmosphere, transmittance);
    const Double3 camera = planet_camera_of(renderer.view_constants(view), atmosphere);
    const Double3 sun = to_double3(record.sun_direction);
    const Double3 sun_illuminance = to_double3(record.sun_illuminance);

    // Level 0: the air's light and the lit ground around the camera, times the sun's illuminance.
    constexpr std::uint32_t SIZE = RENDERER_ENVIRONMENT_SIZE;
    const std::vector<std::vector<float>> levels = read_levels(renderer.environment_cube(), RENDERER_ENVIRONMENT_LEVELS, 6);
    (void)expect_entries(levels[0], std::size_t{6} * SIZE * SIZE, 2e-2, 1e-2, "environment level 0",
                         [&](std::size_t entry)
                         {
                             const auto face = static_cast<std::uint32_t>(entry / (SIZE * SIZE));
                             const auto x = static_cast<std::uint32_t>(entry % SIZE);
                             const auto y = static_cast<std::uint32_t>(entry / SIZE % SIZE);
                             const Double3 direction = environment::cube_direction(face, (x + 0.5) / SIZE, (y + 0.5) / SIZE);
                             return multiply(atmosphere::environment_radiance(atmosphere, transmittance, multiple, camera, direction, sun), sun_illuminance);
                         });

    // The levels below: each the mean of the four texels above it (as the GPU's level above holds them, in half precision).
    environment::Cube cube{.size = SIZE};
    for (const std::vector<float>& level : levels)
    {
        std::vector<Double3>& texels = cube.levels.emplace_back(level.size() / 4);
        for (std::size_t texel = 0; texel < texels.size(); ++texel)
        {
            texels[texel] = {.x = level[texel * 4], .y = level[texel * 4 + 1], .z = level[texel * 4 + 2]};
        }
    }
    for (std::uint32_t level = 1; level < RENDERER_ENVIRONMENT_LEVELS; ++level)
    {
        const std::vector<Double3> averaged = environment::downsampled(cube, level);
        (void)expect_entries(levels[level], averaged.size(), 2e-3, 1e-3, std::format("environment level {}", level),
                             [&](std::size_t entry) { return averaged[entry]; });
    }

    // The prefiltered levels from the GPU's cube (every 5th texel: the CPU takes 128 samples each).
    const std::vector<std::vector<float>> specular = read_levels(renderer.specular_cube(), RENDERER_SPECULAR_LEVELS, 6);
    for (std::uint32_t level = 0; level < RENDERER_SPECULAR_LEVELS; ++level)
    {
        const std::uint32_t width = std::max(SIZE >> level, 1U);
        std::vector<float> sampled{};
        std::vector<Double3> reference{};
        for (std::size_t texel = 0; texel < std::size_t{6} * width * width; texel += 5)
        {
            const auto face = static_cast<std::uint32_t>(texel / (width * width));
            const auto x = static_cast<std::uint32_t>(texel % width);
            const auto y = static_cast<std::uint32_t>(texel / width % width);
            reference.push_back(environment::prefiltered(cube, environment::cube_direction(face, (x + 0.5) / width, (y + 0.5) / width),
                                                         environment::level_roughness(level)));
            sampled.insert(sampled.end(), specular[level].begin() + static_cast<std::ptrdiff_t>(texel * 4),
                           specular[level].begin() + static_cast<std::ptrdiff_t>(texel * 4 + 4));
        }
        (void)expect_entries(sampled, reference.size(), 1e-2, 1e-2, std::format("prefiltered level {}", level),
                             [&](std::size_t entry) { return reference[entry]; });
    }

    // The irradiance: level RENDERER_IRRADIANCE_LEVEL projected on the harmonics.
    const auto coefficients = environment::irradiance_coefficients(cube, RENDERER_IRRADIANCE_LEVEL);
    const std::vector<float> irradiance = read_buffer<float>(renderer.irradiance_buffer(), RENDERER_IRRADIANCE_WORDS, ResourceState::SHADER_STORAGE_READ);
    double scale_of_coefficients = 0.0;
    for (const Double3& coefficient : coefficients)
    {
        scale_of_coefficients = std::max({scale_of_coefficients, std::abs(coefficient.x), std::abs(coefficient.y), std::abs(coefficient.z)});
    }
    (void)expect_entries(irradiance, coefficients.size(), 1e-3, 1e-4 * scale_of_coefficients, "irradiance",
                         [&](std::size_t entry) { return coefficients[entry]; });
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(SkyGpuTest, AWhiteFurnaceUnderAConstantEnvironmentReflectsIt)
{
    // White dielectrics and metals of every roughness under a constant environment of 1 (no light, no air): each reflects 1 — the
    // irradiance's harmonics and the prefiltered cube of a constant are that constant, the compensated lobes' albedo sums to 1.
    constexpr Extent EXTENT{.width = 320, .height = 180, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    Scene& scene = renderer.scene();
    const MeshData sphere = sphere_mesh(32, 16);
    const MeshHandle mesh = scene.add_mesh({.vertices = sphere.vertices, .indices = sphere.indices});
    for (std::uint32_t index = 0; index < 12; ++index)
    {
        const MaterialHandle material = scene.add_material({.base_color = {.x = 1.0F, .y = 1.0F, .z = 1.0F, .w = 1.0F},
                                                            .metallic = index < 6 ? 0.0F : 1.0F,
                                                            .roughness = 0.05F + 0.19F * static_cast<float>(index % 6)});
        (void)scene.add_instance({.mesh = mesh,
                                  .material = material,
                                  .transform = {.translation = {.x = -5.0 + 2.0 * (index % 6), .y = index < 6 ? 1.1 : -1.1, .z = -6.0}, .scale = {.x = 1.8F, .y = 1.8F, .z = 1.8F}}});
    }
    scene.set_sky({.enabled = true, .physical = false, .constant_environment = {.x = 1.0F, .y = 1.0F, .z = 1.0F}});
    ViewDescription description = sky_view({}, {.z = -6.0F}, EXTENT, 0.0F);
    description.exposure = 1.0F;
    description.debug_view = DebugView::SHADED;
    const ViewHandle view = renderer.add_view(description);
    SkyFrames frames{*m_device, EXTENT};
    TextureReader color{*m_device, EXTENT, 1, 8};
    TextureReader visibility{*m_device, EXTENT, 1, 8};
    (void)frames.run(renderer,
                     [&](RenderGraph& graph)
                     {
                         color.declare(graph, renderer.outputs(view).color);
                         visibility.declare(graph, renderer.outputs(view).visibility);
                     });
    const std::vector<float> radiance = halves_to_floats(color.bytes());
    const std::span<const std::byte> instances = visibility.bytes();
    std::size_t surfaces = 0;
    double largest = 0.0;
    for (std::size_t pixel = 0; pixel < std::size_t{EXTENT.width} * EXTENT.height; ++pixel)
    {
        std::uint32_t instance = 0;
        std::memcpy(&instance, instances.data() + pixel * 8, 4);
        if (instance == 0)
        {
            // The background is the environment.
            ASSERT_NEAR(radiance[pixel * 4], 1.0, 1e-3) << "background pixel " << pixel;
            continue;
        }
        ++surfaces;
        for (std::uint32_t channel = 0; channel < 3; ++channel)
        {
            const double error = std::abs(radiance[pixel * 4 + channel] - 1.0);
            largest = std::max(largest, error);
            ASSERT_LE(error, 6e-3) << "pixel " << pixel << " channel " << channel << ": " << radiance[pixel * 4 + channel];
        }
    }
    EXPECT_GT(surfaces, 15000U);
    std::println("white furnace under a constant environment: {} pixels, largest difference from 1: {:.2e}", surfaces, largest);
    EXPECT_TRUE(take_validation_messages().empty());
}

/// The probe room's wall colors: each wall has two halves (+X red for z < 0 and magenta, −X green and cyan, −Z blue for x < 0 and
/// yellow, +Z white and gray), so that a face stored mirrored or turned shows its halves swapped.
constexpr std::array<std::array<float, 3>, 8> ROOM_COLORS{{{1.0F, 0.0F, 0.0F}, {1.0F, 0.0F, 1.0F}, {0.0F, 1.0F, 0.0F}, {0.0F, 1.0F, 1.0F},
                                                          {0.0F, 0.0F, 1.0F}, {1.0F, 1.0F, 0.0F}, {1.0F, 1.0F, 1.0F}, {0.5F, 0.5F, 0.5F}}};

/// The color of the probe room's wall at @p hit (a point on a wall: |x| or |z| is 5).
auto
room_wall_color(Double3 hit) -> std::array<float, 3>
{
    if (std::abs(hit.x) > std::abs(hit.z))
    {
        return ROOM_COLORS[(hit.x > 0.0 ? 0U : 2U) + (hit.z < 0.0 ? 0U : 1U)];
    }
    return ROOM_COLORS[(hit.z < 0.0 ? 4U : 6U) + (hit.x < 0.0 ? 0U : 1U)];
}

/// A room of unlit two-colored walls (ROOM_COLORS; 3 m high, open above) on a smooth floor, a probe at its middle.
struct ProbeRoom
{
    ReflectionProbeHandle probe{};

    void build(Scene& scene)
    {
        const MeshData box = cube_mesh();
        const MeshData plane = plane_mesh(10.0F, 2);
        const MeshHandle cube = scene.add_mesh({.vertices = box.vertices, .indices = box.indices});
        const MeshHandle floor = scene.add_mesh({.vertices = plane.vertices, .indices = plane.indices});
        const auto unlit = [&](Vector3 color)
        { return scene.add_material({.shading_model = ShadingModel::UNLIT, .base_color = to_vector4(color, 1.0F)}); };
        (void)scene.add_instance({.mesh = floor, .material = scene.add_material({.base_color = {.x = 0.5F, .y = 0.5F, .z = 0.5F, .w = 1.0F}, .roughness = 0.0F})});
        const auto wall = [&](Vector3 center, Vector3 size, Vector3 color)
        {
            (void)scene.add_instance({.mesh = cube,
                                      .material = unlit(color),
                                      .transform = {.translation = {.x = center.x, .y = center.y, .z = center.z}, .scale = size}});
        };
        const auto color = [](std::uint32_t index) { return Vector3{.x = ROOM_COLORS[index][0], .y = ROOM_COLORS[index][1], .z = ROOM_COLORS[index][2]}; };
        for (std::uint32_t half = 0; half < 2; ++half)
        {
            const float side = half == 0 ? -1.0F : 1.0F;
            wall({.x = 5.1F, .y = 1.5F, .z = 2.6F * side}, {.x = 0.2F, .y = 3.0F, .z = 5.2F}, color(0 + half));
            wall({.x = -5.1F, .y = 1.5F, .z = 2.6F * side}, {.x = 0.2F, .y = 3.0F, .z = 5.2F}, color(2 + half));
            wall({.x = 2.5F * side, .y = 1.5F, .z = -5.1F}, {.x = 5.0F, .y = 3.0F, .z = 0.2F}, color(4 + half));
            wall({.x = 2.5F * side, .y = 1.5F, .z = 5.1F}, {.x = 5.0F, .y = 3.0F, .z = 0.2F}, color(6 + half));
        }
        probe = scene.add_reflection_probe({.position = {.y = 1.5},
                                            .influence_minimum = {.x = -5.0F, .y = -2.0F, .z = -5.0F},
                                            .influence_maximum = {.x = 5.0F, .y = 1.5F, .z = 5.0F},
                                            .parallax_minimum = {.x = -5.0F, .y = -1.5F, .z = -5.0F},
                                            .parallax_maximum = {.x = 5.0F, .y = 1.5F, .z = 5.0F},
                                            .blend_distance = 0.25F});
        // A sky of a constant blue (the probe's +Y face: what the open top shows).
        scene.set_sky({.enabled = true, .physical = false, .constant_environment = {.x = 0.2F, .y = 0.3F, .z = 0.6F}});
    }
};

/// An orthographic view of the room from above its +Z side, looking down at 45° toward −Z (11 m across): image x is world x, a
/// floor point at image height u (up from the middle) lies at z = −u √2.
auto
oblique_view(Extent extent,
             DebugView debug_view) -> ViewDescription
{
    const float half = 0.70710678F;
    const Vector3 forward{.y = -half, .z = -half};
    const Vector3 up{.y = half, .z = -half};
    const Quaternion orientation = Quaternion::from_rotation_matrix(Matrix3{.columns = {cross(forward, up), up, Vector3{.y = half, .z = half}}});
    return {.camera = {.projection = camera::OrthographicProjection{.left = -5.5F, .right = 5.5F, .bottom = -5.5F, .top = 5.5F, .near_plane = 0.1F,
                                                                    .far_plane = 50.0F},
                       .position = {.y = 10.0F, .z = 10.0F},
                       .orientation = orientation},
            .extent = extent,
            .debug_view = debug_view,
            .culling = CullingMode::FRUSTUM,
            .exposure = 1.0F,
            .debug_name = "probe test view"};
}

TEST_P(SkyGpuTest, ReflectionProbesAreCapturedFromSixViewsAndReadWithParallax)
{
    constexpr Extent EXTENT{.width = 220, .height = 220, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    ProbeRoom room{};
    room.build(renderer.scene());
    const ViewHandle view = renderer.add_view(oblique_view(EXTENT, DebugView::REFLECTIONS));
    SkyFrames frames{*m_device, EXTENT};
    TextureReader color{*m_device, EXTENT, 1, 8};
    const auto read = [&](RenderGraph& graph) { color.declare(graph, renderer.outputs(view).color); };

    // The first frame captures the probe (its six views), the second shades with it.
    (void)frames.run(renderer, read);
    ASSERT_TRUE(renderer.statistics().reflection_probe_captured);
    EXPECT_EQ(renderer.statistics().captured_reflection_probe, renderer.scene().slot(room.probe));
    EXPECT_TRUE(renderer.scene().reflection_probe_captured(room.probe));
    (void)frames.run(renderer, read);
    EXPECT_FALSE(renderer.statistics().reflection_probe_captured);

    // The probe's cube, every level finite; level 0 (roughness 0: the capture itself) shows, toward every texel's direction, what
    // the ray from the probe meets: a wall's color, or the sky above the 3 m walls (the floor and texels within 0.2 m of an edge
    // are not judged). A face captured in the wrong orientation, or stored without its mirroring, shows another wall there.
    const std::vector<std::vector<float>> cube = read_levels(renderer.reflection_probe_cubes(), RENDERER_SPECULAR_LEVELS, 6);
    constexpr std::uint32_t SIZE = RENDERER_REFLECTION_PROBE_SIZE;
    for (std::uint32_t level = 0; level < RENDERER_SPECULAR_LEVELS; ++level)
    {
        const std::size_t finite = static_cast<std::size_t>(std::ranges::count_if(cube[level], [](float value) { return std::isfinite(value); }));
        EXPECT_EQ(finite, cube[level].size()) << "level " << level << " of the probe's cube holds values that are not finite";
    }
    std::uint32_t judged = 0;
    std::uint32_t wrong = 0;
    for (std::uint32_t face = 0; face < 6; ++face)
    {
        for (std::uint32_t y = 0; y < SIZE; ++y)
        {
            for (std::uint32_t x = 0; x < SIZE; ++x)
            {
                const Double3 direction = environment::cube_direction(face, (x + 0.5) / SIZE, (y + 0.5) / SIZE);
                // Where the ray from (0, 1.5, 0) leaves the walls' box (x and z within ±5).
                const double across = std::min(direction.x != 0.0 ? 5.0 / std::abs(direction.x) : 1e30, direction.z != 0.0 ? 5.0 / std::abs(direction.z) : 1e30);
                const double height = 1.5 + direction.y * across;
                const Double3 hit = add(Double3{.y = 1.5}, scale(direction, across));
                if (height < 0.2 || std::abs(height - 3.0) < 0.2 || std::abs(std::abs(hit.x) - std::abs(hit.z)) < 0.2 ||
                    std::min(std::abs(hit.x), std::abs(hit.z)) < 0.2)
                {
                    continue; // the floor, a wall's top, a corner, the seam between a wall's halves
                }
                const std::array<float, 3> expected = height < 3.0 ? room_wall_color(hit) : std::array{0.2F, 0.3F, 0.6F}; // above the walls: the sky
                ++judged;
                const std::size_t texel = ((std::size_t{face} * SIZE + y) * SIZE + x) * 4;
                bool matches = true;
                for (std::uint32_t channel = 0; channel < 3; ++channel)
                {
                    matches = matches && std::abs(cube[0][texel + channel] - expected[channel]) < 0.03F;
                }
                if (!matches && ++wrong <= 5)
                {
                    ADD_FAILURE() << "face " << face << " texel (" << x << ", " << y << ") shows " << cube[0][texel] << ", " << cube[0][texel + 1] << ", "
                                  << cube[0][texel + 2] << " instead of " << expected[0] << ", " << expected[1] << ", " << expected[2];
                }
            }
        }
    }
    EXPECT_EQ(wrong, 0U);
    EXPECT_GT(judged, 40000U);

    // The mirror floor seen at 45° reflects along (0, 1, −1)/√2. The ray from floor point (x, 0, z) meets the −Z wall (3 m high; blue
    // for x < 0, yellow beyond) when z < −2, else it leaves through the open top: with parallax (the box is the room) the probe is
    // read toward that place and shows what the ray meets. Without parallax it is read along the ray's direction from the probe's
    // center, which leaves through the top: the sky for every point. Points within 0.3 m of the boundaries, near the influence box's
    // blend band and where the +Z wall hides the floor (z > 2) are not judged.
    const auto classify = [&](std::span<const float> radiance, std::uint32_t& walls, std::uint32_t& skies, bool parallax)
    {
        const Vector3 sky_color{.x = 0.2F, .y = 0.3F, .z = 0.6F};
        for (std::uint32_t y = 0; y < EXTENT.height; ++y)
        {
            for (std::uint32_t x = 0; x < EXTENT.width; ++x)
            {
                const double world_x = -5.5 + 11.0 * (x + 0.5) / EXTENT.width;
                const double up = 5.5 - 11.0 * (y + 0.5) / EXTENT.height;
                const double world_z = -up * std::sqrt(2.0);
                if (std::abs(world_x) > 4.5 || std::abs(world_x) < 0.3 || world_z < -4.5 || world_z > 1.5 || std::abs(world_z + 2.0) < 0.3)
                {
                    continue;
                }
                const std::size_t pixel = (std::size_t{y} * EXTENT.width + x) * 4;
                const std::array<float, 3> value{radiance[pixel], radiance[pixel + 1], radiance[pixel + 2]};
                const std::array<float, 3> wall = room_wall_color({.x = world_x, .z = -5.0});
                const bool blue = std::abs(value[0] - wall[0]) < 0.1F && std::abs(value[1] - wall[1]) < 0.1F && std::abs(value[2] - wall[2]) < 0.1F;
                const bool sky = std::abs(value[0] - sky_color.x) < 0.03F && std::abs(value[1] - sky_color.y) < 0.03F && std::abs(value[2] - sky_color.z) < 0.03F;
                const bool toward_wall = parallax && world_z < -2.0;
                walls += toward_wall && blue ? 1U : 0U;
                skies += !toward_wall && sky ? 1U : 0U;
                EXPECT_TRUE(toward_wall ? blue : sky) << "floor point (" << world_x << ", " << world_z << ") reflects " << value[0] << ", " << value[1] << ", "
                                                      << value[2] << (parallax ? "" : " without parallax") << (toward_wall ? " (a wall expected)" : "");
            }
        }
    };
    std::uint32_t walls = 0;
    std::uint32_t skies = 0;
    classify(halves_to_floats(color.bytes()), walls, skies, true);
    EXPECT_GT(walls, 3000U);
    EXPECT_GT(skies, 5000U);
    std::println("with parallax: {} floor pixels reflect their wall, {} the sky", walls, skies);

    // The same probe with a parallax box far away (no parallax): captured again, the floor reflects the sky everywhere.
    ReflectionProbeDescription far = renderer.scene().reflection_probe(room.probe);
    far.parallax_minimum = {.x = -1.0e4F, .y = -1.0e4F, .z = -1.0e4F};
    far.parallax_maximum = {.x = 1.0e4F, .y = 1.0e4F, .z = 1.0e4F};
    renderer.scene().update_reflection_probe(room.probe, far);
    (void)frames.run(renderer, read);
    EXPECT_TRUE(renderer.statistics().reflection_probe_captured);
    (void)frames.run(renderer, read);
    std::uint32_t no_walls = 0;
    std::uint32_t everywhere = 0;
    classify(halves_to_floats(color.bytes()), no_walls, everywhere, false);
    EXPECT_GT(everywhere, 10000U);
    std::println("without parallax: {} floor pixels reflect the sky", everywhere);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(SkyGpuTest, TrianglesWithCornersOnTheCamerasPlaneResolve)
{
    // A camera on a grid line of the floor (the probe captures' place in the room above): corners of the floor's triangles lie on
    // its plane (clip w = 0). The resolve's barycentrics once divided by each corner's w: its normals were not finite there, which
    // the shading without a sky hid (max(NaN, x) is x) and the sky's irradiance showed. Every floor pixel's normal must be up.
    constexpr Extent EXTENT{.width = 128, .height = 128, .depth = 1};
    for (const DebugView debug_view : {DebugView::NORMALS, DebugView::SHADED})
    {
        Renderer renderer{*m_device, renderer_description(1)};
        ProbeRoom room{};
        room.build(renderer.scene());
        renderer.scene().remove_reflection_probe(room.probe);
        const ViewDescription description{
            .camera = {.projection = camera::PerspectiveProjection{.vertical_field_of_view = 1.5707963F, .aspect_ratio = 1.0F, .near_plane = 0.05F},
                       .position = {.y = 1.5F},
                       .orientation = camera::look_at_orientation({.y = 1.5F}, {.x = 1.0F, .y = 1.5F}).value()},
            .extent = EXTENT,
            .debug_view = debug_view,
            .culling = CullingMode::FRUSTUM,
            .exposure = 1.0F,
            .debug_name = "grid line view"};
        const ViewHandle view = renderer.add_view(description);
        SkyFrames frames{*m_device, EXTENT};
        TextureReader color{*m_device, EXTENT, 1, 8};
        for (std::uint32_t frame = 0; frame < 2; ++frame)
        {
            (void)frames.run(renderer, [&](RenderGraph& graph) { color.declare(graph, renderer.outputs(view).color); });
        }
        const std::vector<float> values = halves_to_floats(color.bytes());
        std::uint32_t floor = 0;
        for (std::uint32_t y = 0; y < EXTENT.height; ++y)
        {
            for (std::uint32_t x = 0; x < EXTENT.width; ++x)
            {
                const std::size_t pixel = (std::size_t{y} * EXTENT.width + x) * 4;
                ASSERT_TRUE(std::isfinite(values[pixel]) && std::isfinite(values[pixel + 1]) && std::isfinite(values[pixel + 2]))
                    << to_string(debug_view) << ": pixel (" << x << ", " << y << ") is not finite";
                // Below the far wall's foot (row 83 of 128 at 5 m): the floor.
                if (debug_view == DebugView::NORMALS && y > 90)
                {
                    ++floor;
                    EXPECT_NEAR(values[pixel], 0.5F, 1e-3F) << "pixel (" << x << ", " << y << ")";
                    EXPECT_NEAR(values[pixel + 1], 1.0F, 1e-3F) << "pixel (" << x << ", " << y << ")";
                    EXPECT_NEAR(values[pixel + 2], 0.5F, 1e-3F) << "pixel (" << x << ", " << y << ")";
                }
            }
        }
        if (debug_view == DebugView::NORMALS)
        {
            EXPECT_GT(floor, 4000U);
        }
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

/// Renders @p frames frames of @p renderer and returns @p view's output (display-referred RGBA8).
auto
render_output(Device& device,
              Renderer& renderer,
              ViewHandle view,
              Extent extent,
              std::uint32_t frame_count = 3) -> RgbaImage
{
    SkyFrames frames{device, extent};
    TextureReader output{device, extent, 1, 4};
    for (std::uint32_t frame = 0; frame < frame_count; ++frame)
    {
        (void)frames.run(renderer, [&](RenderGraph& graph) { output.declare(graph, renderer.outputs(view).output); });
    }
    const std::span<const std::byte> bytes = output.bytes();
    return {.extent = extent, .rgba = {bytes.begin(), bytes.end()}};
}

/// Compares @p picture with reference picture @p name (and writes it into GFX_TEST_PICTURE_DIRECTORY when set).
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
    std::println("{}: against the reference, CIEDE2000 mean {:.3f}, 99th percentile {:.3f}, largest {:.2f}; SSIM {:.4f}", name, comparison.mean_delta_e,
                 comparison.p99_delta_e, comparison.maximum_delta_e, comparison.mean_ssim);
    constexpr render_graph_examples::ImageTolerance TOLERANCE{.p99_delta_e = 1.5, .mean_ssim = 0.99};
    EXPECT_TRUE(render_graph_examples::within(comparison, TOLERANCE))
        << name << ": CIEDE2000 mean " << comparison.mean_delta_e << ", 99th percentile " << comparison.p99_delta_e << ", largest "
        << comparison.maximum_delta_e << "; SSIM " << comparison.mean_ssim;
}

TEST_P(SkyGpuTest, ADayMatchesItsReferencePictures)
{
    // The test scene under a physical sky at 45° north at midsummer: sunrise, noon, sunset (the sun 4° high), noon from 10 km, and
    // noon from 300 m over a ground 18 km across (aerial perspective: the far ground fades into the air's light).
    constexpr Extent EXTENT{.width = 320, .height = 180, .depth = 1};
    struct Moment
    {
        std::string_view name;
        double hour;
        Vector3 eye;
        Vector3 target;
        float ev100;
        bool wide_ground = false;
    };
    const std::array moments{Moment{"sky_sunrise", 4.95, {.y = 1.7F, .z = 8.0F}, {.y = 1.5F}, 11.0F},
                             Moment{"sky_noon", 12.0, {.y = 1.7F, .z = 8.0F}, {.y = 1.5F}, 15.0F},
                             Moment{"sky_sunset", 18.9, {.y = 1.7F, .z = 8.0F}, {.y = 1.5F}, 11.0F},
                             Moment{"sky_altitude", 12.0, {.y = 10000.0F, .z = 8.0F}, {.y = 9990.0F, .z = -60.0F}, 15.0F},
                             Moment{"sky_haze", 12.0, {.y = 300.0F, .z = 400.0F}, {.y = 0.0F, .z = -4000.0F}, 15.0F, true}};
    for (const Moment& moment : moments)
    {
        Renderer renderer{*m_device, renderer_description(1)};
        TestScene scene{};
        scene.build(renderer.scene());
        renderer.scene().remove_light(scene.sun);
        renderer.scene().remove_light(scene.lamp);
        renderer.scene().set_sky({.enabled = true, .sun = add_sun(renderer.scene(), moment.hour)});
        if (moment.wide_ground)
        {
            // A dark ground, so that what the air adds shows (a bright one hides it).
            const MaterialHandle dark = renderer.scene().add_material({.base_color = {.x = 0.05F, .y = 0.05F, .z = 0.05F, .w = 1.0F}, .roughness = 0.9F});
            (void)renderer.scene().add_instance({.mesh = scene.meshes[TestScene::PLANE],
                                                 .material = dark,
                                                 .transform = {.translation = {.y = -0.05}, .scale = {.x = 300.0F, .y = 1.0F, .z = 300.0F}}});
        }
        // The sunset looks west, the sunrise east.
        Vector3 target = moment.target;
        if (moment.hour < 7.0)
        {
            target = {.x = 10.0F, .y = 2.0F, .z = 6.0F};
        }
        else if (moment.hour > 17.0)
        {
            target = {.x = -10.0F, .y = 2.0F, .z = 6.0F};
        }
        const ViewHandle view = renderer.add_view(sky_view(moment.eye, target, EXTENT, moment.ev100));
        expect_reference(render_output(*m_device, renderer, view, EXTENT), moment.name, GetParam());
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(SkyGpuTest, TheEnvironmentsDebugViewsMatchTheirReferencePictures)
{
    // The noon scene with a probe over the front objects: the air's light, the irradiance, the reflections and the probes' weights.
    constexpr Extent EXTENT{.width = 320, .height = 180, .depth = 1};
    for (const DebugView debug_view : {DebugView::AERIAL_PERSPECTIVE, DebugView::IRRADIANCE, DebugView::REFLECTIONS, DebugView::REFLECTION_PROBES})
    {
        Renderer renderer{*m_device, renderer_description(1)};
        TestScene scene{};
        scene.build(renderer.scene());
        renderer.scene().remove_light(scene.sun);
        renderer.scene().set_sky({.enabled = true, .sun = add_sun(renderer.scene(), 15.0)});
        (void)renderer.scene().add_reflection_probe({.position = {.y = 1.5, .z = -3.5},
                                                     .influence_minimum = {.x = -4.0F, .y = -2.0F, .z = -3.0F},
                                                     .influence_maximum = {.x = 4.0F, .y = 2.5F, .z = 3.0F},
                                                     .blend_distance = 1.0F});
        // Aerial perspective needs distance: look from 300 m up over a ground 18 km across.
        const bool far = debug_view == DebugView::AERIAL_PERSPECTIVE;
        if (far)
        {
            (void)renderer.scene().add_instance({.mesh = scene.meshes[TestScene::PLANE],
                                                 .material = scene.materials[4],
                                                 .transform = {.translation = {.y = -0.05}, .scale = {.x = 300.0F, .y = 1.0F, .z = 300.0F}}});
        }
        const ViewHandle view = renderer.add_view(sky_view(far ? Vector3{.y = 300.0F, .z = 400.0F} : Vector3{.y = 1.7F, .z = 8.0F},
                                                           far ? Vector3{.y = 0.0F, .z = -2000.0F} : Vector3{.y = 1.5F}, EXTENT, 14.0F, debug_view));
        std::string name{to_string(debug_view)};
        std::ranges::transform(name, name.begin(), [](char character) { return static_cast<char>(std::tolower(static_cast<unsigned char>(character))); });
        expect_reference(render_output(*m_device, renderer, view, EXTENT), std::format("sky_debug_{}", name), GetParam());
    }
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(SkyGpuTest, TheSkysPassesAreMeasured)
{
    // The test scene at 1920 × 1080 under a sky whose sun moves every frame (the tables, the environment's capture, levels, prefilter
    // and irradiance made every frame) with a probe captured every frame: the GPU time of each pass. A sun standing still needs only
    // the sky view and the aerial perspective per view.
    constexpr Extent EXTENT{.width = 1920, .height = 1080, .depth = 1};
    Renderer renderer{*m_device, renderer_description(1)};
    TestScene scene{};
    scene.build(renderer.scene());
    renderer.scene().set_sky({.enabled = true, .sun = scene.sun});
    const ReflectionProbeHandle probe = renderer.scene().add_reflection_probe({.position = {.y = 1.5, .z = -3.5}});
    const ViewHandle view = renderer.add_view(sky_view({.y = 1.7F, .z = 8.0F}, {.y = 1.5F}, EXTENT, 14.0F));
    SkyFrames frames{*m_device, EXTENT};
    // A pass using the picture, as an application's would (else nothing needs the shading and the graph culls it).
    struct Present
    {
        GraphTexture output{};
    };
    const auto present = [&](RenderGraph& graph)
    {
        graph.add_transfer_pass<Present>(
            "present",
            [&](PassBuilder& pass, Present& data)
            {
                data.output = renderer.outputs(view).output;
                pass.read(data.output, ResourceState::TRANSFER_SOURCE);
                pass.side_effect();
            },
            [](const Present&, PassContext&, TransferRecorder&) {});
    };
    std::map<std::string, double> totals{};
    std::uint32_t timed = 0;
    for (std::uint32_t frame = 0; frame < 24; ++frame)
    {
        LightDescription sun = renderer.scene().light(scene.sun);
        const float angle = 0.4F + 0.02F * static_cast<float>(frame);
        sun.direction = normalized(Vector3{.x = 0.4F, .y = -std::sin(angle), .z = -std::cos(angle)});
        sun.intensity = 100000.0F;
        renderer.scene().update_light(scene.sun, sun);
        renderer.scene().recapture_reflection_probe(probe);
        (void)frames.run(renderer, present);
        const std::span<const PassTiming> timings = frames.graph().pass_timings();
        if (frame >= 8 && !timings.empty())
        {
            ++timed;
            for (const PassTiming& timing : timings)
            {
                totals[std::string{timing.name}] += timing.milliseconds;
            }
        }
    }
    std::println("{}: GPU time of each pass, sun moving, a probe captured every frame", m_physical_device->properties().name);
    double whole = 0.0;
    for (const auto& [name, milliseconds] : totals)
    {
        std::println("  {:<52} {:8.3f} ms", name, milliseconds / timed);
        whole += milliseconds / timed;
    }
    std::println("  {:<52} {:8.3f} ms", "every pass", whole);
    EXPECT_GT(timed, 0U);
    EXPECT_TRUE(take_validation_messages().empty());
}

} // namespace
