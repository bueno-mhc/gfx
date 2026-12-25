#pragma once
// The renderer GPU tests' support (gpu_test.cpp, allocation_test.cpp): procedural meshes, a test scene (ground, a wall hiding a grid
// of objects, objects in front, objects behind the camera and to the side), a fixture with a device on each GPU (validation layers
// with synchronization validation), and read-backs of a view's images and bits. Include after gtest.
#include "vulkan_test.hpp"

import gfx.core.math;
import gfx.camera.interface;
import gfx.render_graph;
import gfx.renderer;

namespace gfx::tests::renderer_gpu
{

using namespace gfx;
using namespace gfx::render_graph;
using namespace gfx::renderer;

constexpr double PI = 3.14159265358979323846;

/// A mesh as the tests keep it (the ray casts use it).
struct MeshData
{
    std::vector<MeshVertex> vertices{};
    std::vector<std::uint32_t> indices{};
};

inline auto
cube_mesh() -> MeshData
{
    MeshData mesh{};
    const std::array<Vector3, 6> normals{Vector3{.x = 1}, Vector3{.x = -1}, Vector3{.y = 1}, Vector3{.y = -1}, Vector3{.z = 1}, Vector3{.z = -1}};
    for (const Vector3 normal : normals)
    {
        const Vector3 tangent = std::abs(normal.y) > 0.5F ? Vector3{.x = 1} : Vector3{.y = 1};
        const Vector3 bitangent = cross(normal, tangent);
        const auto base = static_cast<std::uint32_t>(mesh.vertices.size());
        for (const auto [u, v] : std::array<std::pair<float, float>, 4>{{{-1, -1}, {1, -1}, {1, 1}, {-1, 1}}})
        {
            mesh.vertices.push_back({.position = (normal + tangent * u + bitangent * v) * 0.5F, .normal = normal, .uv = {.x = u * 0.5F + 0.5F, .y = v * 0.5F + 0.5F}});
        }
        // Counter-clockwise seen from outside: (tangent, bitangent) span the face with normal = tangent × bitangent.
        mesh.indices.insert(mesh.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    }
    return mesh;
}

inline auto
sphere_mesh(std::uint32_t segments,
            std::uint32_t rings) -> MeshData
{
    MeshData mesh{};
    for (std::uint32_t ring = 0; ring <= rings; ++ring)
    {
        const double polar = PI * ring / rings;
        for (std::uint32_t segment = 0; segment <= segments; ++segment)
        {
            const double azimuth = 2.0 * PI * segment / segments;
            const Vector3 normal{.x = static_cast<float>(std::sin(polar) * std::cos(azimuth)),
                                 .y = static_cast<float>(std::cos(polar)),
                                 .z = static_cast<float>(-std::sin(polar) * std::sin(azimuth))};
            mesh.vertices.push_back({.position = normal * 0.5F, .normal = normal,
                                     .uv = {.x = static_cast<float>(segment) / static_cast<float>(segments), .y = static_cast<float>(ring) / static_cast<float>(rings)}});
        }
    }
    for (std::uint32_t ring = 0; ring < rings; ++ring)
    {
        for (std::uint32_t segment = 0; segment < segments; ++segment)
        {
            const std::uint32_t a = ring * (segments + 1) + segment;
            const std::uint32_t b = a + segments + 1;
            if (ring != 0)
            {
                mesh.indices.insert(mesh.indices.end(), {a, b, a + 1});
            }
            if (ring + 1 != rings)
            {
                mesh.indices.insert(mesh.indices.end(), {a + 1, b, b + 1});
            }
        }
    }
    return mesh;
}

inline auto
plane_mesh(float size,
           std::uint32_t cells) -> MeshData
{
    MeshData mesh{};
    for (std::uint32_t z = 0; z <= cells; ++z)
    {
        for (std::uint32_t x = 0; x <= cells; ++x)
        {
            const float u = static_cast<float>(x) / static_cast<float>(cells);
            const float v = static_cast<float>(z) / static_cast<float>(cells);
            mesh.vertices.push_back({.position = {.x = (u - 0.5F) * size, .z = (v - 0.5F) * size}, .normal = {.y = 1}, .uv = {.x = u, .y = v}});
        }
    }
    for (std::uint32_t z = 0; z < cells; ++z)
    {
        for (std::uint32_t x = 0; x < cells; ++x)
        {
            const std::uint32_t a = z * (cells + 1) + x;
            const std::uint32_t c = a + cells + 1;
            mesh.indices.insert(mesh.indices.end(), {a, c, a + 1, a + 1, c, c + 1});
        }
    }
    return mesh;
}

inline auto
torus_mesh(float major,
           float minor,
           std::uint32_t segments,
           std::uint32_t sides) -> MeshData
{
    MeshData mesh{};
    for (std::uint32_t segment = 0; segment <= segments; ++segment)
    {
        const double around = 2.0 * PI * segment / segments;
        for (std::uint32_t side = 0; side <= sides; ++side)
        {
            const double tube = 2.0 * PI * side / sides;
            const Vector3 normal{.x = static_cast<float>(std::cos(tube) * std::cos(around)),
                                 .y = static_cast<float>(std::sin(tube)),
                                 .z = static_cast<float>(-std::cos(tube) * std::sin(around))};
            const Vector3 center{.x = static_cast<float>(major * std::cos(around)), .z = static_cast<float>(-major * std::sin(around))};
            mesh.vertices.push_back({.position = center + normal * minor, .normal = normal});
        }
    }
    for (std::uint32_t segment = 0; segment < segments; ++segment)
    {
        for (std::uint32_t side = 0; side < sides; ++side)
        {
            const std::uint32_t a = segment * (sides + 1) + side;
            const std::uint32_t b = a + sides + 1;
            mesh.indices.insert(mesh.indices.end(), {a, b, a + 1, a + 1, b, b + 1});
        }
    }
    return mesh;
}

/// The test scene: what it holds, and the CPU copy of each instance's mesh for ray casts.
struct TestScene
{
    enum Mesh : std::uint32_t
    {
        CUBE,
        SPHERE,
        PLANE,
        TORUS,
        MESH_COUNT,
    };

    struct Placed
    {
        InstanceHandle handle{};
        Mesh mesh{CUBE};
    };

    std::array<MeshData, MESH_COUNT> data{cube_mesh(), sphere_mesh(24, 12), plane_mesh(60.0F, 6), torus_mesh(0.8F, 0.3F, 24, 12)};
    std::array<MeshHandle, MESH_COUNT> meshes{};
    std::vector<MaterialHandle> materials{};
    std::vector<Placed> instances{};
    InstanceHandle mover{};
    LightHandle sun{};
    LightHandle lamp{};

    /// Adds the scene to @p scene, every position offset by @p offset.
    void build(Scene& scene,
               WorldPoint offset = {})
    {
        for (std::uint32_t mesh = 0; mesh < MESH_COUNT; ++mesh)
        {
            meshes[mesh] = scene.add_mesh({.vertices = data[mesh].vertices, .indices = data[mesh].indices});
        }
        const std::array<Vector3, 6> colors{Vector3{.x = 0.8F, .y = 0.25F, .z = 0.2F}, Vector3{.x = 0.25F, .y = 0.6F, .z = 0.3F},
                                            Vector3{.x = 0.2F, .y = 0.35F, .z = 0.8F}, Vector3{.x = 0.85F, .y = 0.75F, .z = 0.3F},
                                            Vector3{.x = 0.55F, .y = 0.55F, .z = 0.55F}, Vector3{.x = 0.7F, .y = 0.4F, .z = 0.75F}};
        for (std::size_t index = 0; index < colors.size(); ++index)
        {
            materials.push_back(scene.add_material({.base_color = to_vector4(colors[index], 1.0F), .roughness = 0.3F + 0.1F * static_cast<float>(index)}));
        }
        const auto place = [&](Mesh mesh, std::size_t material, Vector3 position, Quaternion rotation = {}, Vector3 scale = {.x = 1, .y = 1, .z = 1})
        {
            const InstanceHandle handle = scene.add_instance({.mesh = meshes[mesh],
                                                              .material = materials[material % materials.size()],
                                                              .transform = {.translation = offset + position, .rotation = rotation, .scale = scale}});
            instances.push_back({.handle = handle, .mesh = mesh});
            return handle;
        };
        place(PLANE, 4, {});
        // A wall across the view, 0.6 m above the ground; a grid behind it: the front row peeks under the wall (its occlusion
        // regions straddle the wall's bottom edge), the rows behind it are hidden from the tests' cameras.
        place(CUBE, 5, {.y = 3.1F, .z = -9.0F}, {}, {.x = 16.0F, .y = 5.0F, .z = 0.6F});
        for (std::uint32_t row = 0; row < 4; ++row)
        {
            for (std::uint32_t column = 0; column < 6; ++column)
            {
                place(row % 2 == 0 ? SPHERE : CUBE, row + column, {.x = -6.25F + 2.5F * static_cast<float>(column), .y = 0.8F, .z = -12.0F - 2.5F * static_cast<float>(row)},
                      {}, {.x = 1.4F, .y = 1.4F, .z = 1.4F});
            }
        }
        // In front.
        const Quaternion tilted = normalized(Quaternion{.x = 0.3F, .y = 0.4F, .z = 0.1F, .w = 0.86F});
        place(TORUS, 3, {.x = -3.0F, .y = 1.2F, .z = -4.0F}, tilted);
        place(CUBE, 0, {.x = 3.0F, .y = 0.8F, .z = -5.0F}, normalized(Quaternion{.y = 0.38F, .w = 0.92F}), {.x = 1.5F, .y = 1.5F, .z = 1.5F});
        place(SPHERE, 2, {.x = 0.6F, .y = 0.65F, .z = -2.5F}, {}, {.x = 1.2F, .y = 1.2F, .z = 1.2F});
        place(SPHERE, 1, {.x = -1.2F, .y = 2.6F, .z = -6.5F}, {}, {.x = 0.8F, .y = 1.6F, .z = 0.8F});
        mover = place(CUBE, 3, {.x = 1.5F, .y = 3.0F, .z = -3.5F}, tilted, {.x = 0.7F, .y = 0.7F, .z = 0.7F});
        // A sun from the upper left and a warm point light between the front objects (lights in physical units; exposure 1).
        sun = scene.add_light({.kind = LightKind::DIRECTIONAL,
                               .direction = normalized(Vector3{.x = 0.4F, .y = -0.8F, .z = -0.45F}),
                               .color = {.x = 1.0F, .y = 0.96F, .z = 0.9F},
                               .intensity = 2.5F});
        lamp = scene.add_light({.kind = LightKind::POINT,
                                .position = offset + Vector3{.x = 0.0F, .y = 1.6F, .z = -3.2F},
                                .color = {.x = 1.0F, .y = 0.7F, .z = 0.4F},
                                .intensity = 1.5F,
                                .radius = 0.05F});
        // Behind the camera and far to the sides: frustum culled.
        for (std::uint32_t index = 0; index < 6; ++index)
        {
            place(index % 2 == 0 ? SPHERE : TORUS, index, {.x = -5.0F + 2.0F * static_cast<float>(index), .y = 1.0F, .z = 14.0F});
            place(CUBE, index, {.x = 40.0F + 3.0F * static_cast<float>(index), .y = 1.0F, .z = -6.0F});
        }
    }

    /// The mover's place at frame @p frame (a circle above the front objects).
    [[nodiscard]] static auto mover_transform(std::uint32_t frame,
                                              WorldPoint offset = {}) -> InstanceTransform
    {
        const double angle = 0.35 * frame;
        const Quaternion tilted = normalized(Quaternion{.x = 0.3F, .y = 0.4F, .z = 0.1F, .w = 0.86F});
        return {.translation = offset + Vector3{.x = static_cast<float>(1.5 * std::cos(angle)), .y = 3.0F, .z = static_cast<float>(-3.5 + 1.2 * std::sin(angle))},
                .rotation = tilted,
                .scale = {.x = 0.7F, .y = 0.7F, .z = 0.7F}};
    }
};

/// The camera at @p eye looking at @p target (the renderer replaces its clip conventions).
inline auto
test_camera(Vector3 eye,
            Vector3 target,
            float aspect_ratio) -> camera::CameraDescription
{
    return {.projection = camera::PerspectiveProjection{.vertical_field_of_view = 0.9F, .aspect_ratio = aspect_ratio, .near_plane = 0.1F,
                                                        .far_plane = camera::INFINITE_FAR_PLANE},
            .position = eye,
            .orientation = camera::look_at_orientation(eye, target).value()};
}

/// A view's images and bits of one frame, read back.
struct ViewReadback
{
    Extent extent{};
    std::vector<std::uint32_t> visibility{}; // two words per pixel
    std::vector<std::byte> output{};         // RGBA8
    std::vector<float> pyramid{};            // every level, one after another
    std::vector<std::uint32_t> bits{};       // empty without occlusion culling
    std::uint32_t levels{0};

    [[nodiscard]] auto level_offset(std::uint32_t level) const -> std::size_t
    {
        std::size_t offset = 0;
        for (std::uint32_t above = 0; above < level; ++above)
        {
            offset += std::size_t{level_size(extent.width, above)} * level_size(extent.height, above);
        }
        return offset;
    }

    [[nodiscard]] auto depth(std::uint32_t level,
                             std::uint32_t x,
                             std::uint32_t y) const -> float
    {
        return pyramid[level_offset(level) + std::size_t{y} * level_size(extent.width, level) + x];
    }
};

/// Read-back buffers of one view (a set per frame in flight: a frame's copies never overwrite the frame before), and the pass
/// copying into them.
class ViewReader
{
public:
    static constexpr std::uint32_t SETS = 2;

    ViewReader(Device& device,
               Extent extent,
               std::uint32_t instances)
        : m_extent{extent}
        , m_levels{hierarchical_depth_levels(extent.width, extent.height)}
        , m_bit_words{(instances + 31) / 32}
    {
        std::uint64_t pyramid_bytes = 0;
        for (std::uint32_t level = 0; level < m_levels; ++level)
        {
            pyramid_bytes += std::uint64_t{level_size(extent.width, level)} * level_size(extent.height, level) * 4;
        }
        const auto buffer = [&device](std::uint64_t size, std::string_view name)
        {
            return device.create_buffer(
                {.size = size, .usage = BufferUsage::TRANSFER_DESTINATION, .location = MemoryLocation::HOST_READBACK, .bindless = false, .debug_name = name});
        };
        for (Set& set : m_sets)
        {
            set.visibility = buffer(std::uint64_t{extent.width} * extent.height * 8, "test: visibility");
            set.output = buffer(std::uint64_t{extent.width} * extent.height * 4, "test: output");
            set.pyramid = buffer(pyramid_bytes, "test: depth pyramid");
            set.bits = buffer(std::uint64_t{m_bit_words} * 4, "test: visibility bits");
        }
    }

    /// Declares the copies of @p outputs into the frame's read-back buffers.
    void declare(RenderGraph& graph,
                 const ViewOutputs& outputs)
    {
        Set& set = m_sets[graph.frame() % SETS];
        set.frame = graph.frame();
        set.has_pyramid = outputs.hierarchical_depth.is_valid();
        set.has_bits = outputs.visibility_bits.is_valid();
        const auto import = [&graph](Buffer& buffer)
        {
            ImportedBuffer imported = ImportedBuffer::of(buffer);
            imported.initial_state = ResourceState::UNDEFINED;
            imported.final_state = ResourceState::HOST_READ;
            return graph.import_buffer(imported);
        };
        struct Read
        {
            ViewOutputs outputs{};
            GraphBuffer visibility{};
            GraphBuffer output{};
            GraphBuffer pyramid{};
            GraphBuffer bits{};
            std::uint64_t bits_size{0};
        };
        graph.add_transfer_pass<Read>(
            "test: read back",
            [&](PassBuilder& pass, Read& data)
            {
                data.outputs = outputs;
                pass.read(outputs.visibility, ResourceState::TRANSFER_SOURCE);
                pass.read(outputs.output, ResourceState::TRANSFER_SOURCE);
                data.visibility = pass.write(import(*set.visibility), ResourceState::TRANSFER_DESTINATION);
                data.output = pass.write(import(*set.output), ResourceState::TRANSFER_DESTINATION);
                if (set.has_pyramid)
                {
                    pass.read(outputs.hierarchical_depth, ResourceState::TRANSFER_SOURCE, TextureRange::all());
                    data.pyramid = pass.write(import(*set.pyramid), ResourceState::TRANSFER_DESTINATION);
                }
                if (set.has_bits)
                {
                    pass.read(outputs.visibility_bits, ResourceState::TRANSFER_SOURCE);
                    data.bits = pass.write(import(*set.bits), ResourceState::TRANSFER_DESTINATION);
                    data.bits_size = set.bits->size();
                }
            },
            [extent = m_extent, levels = m_levels](const Read& data, PassContext& context, TransferRecorder& recorder)
            {
                const std::array whole{BufferImageCopyRegion{.image_extent = extent}};
                recorder.copy_image_to_buffer(context.image(data.outputs.visibility), ImageLayout::TRANSFER_SOURCE, context.buffer(data.visibility), whole);
                recorder.copy_image_to_buffer(context.image(data.outputs.output), ImageLayout::TRANSFER_SOURCE, context.buffer(data.output), whole);
                if (data.pyramid.is_valid())
                {
                    std::array<BufferImageCopyRegion, MAXIMUM_HIERARCHICAL_DEPTH_LEVELS> regions{};
                    std::uint64_t offset = 0;
                    for (std::uint32_t level = 0; level < levels; ++level)
                    {
                        const Extent size{.width = level_size(extent.width, level), .height = level_size(extent.height, level), .depth = 1};
                        regions[level] = {.buffer_offset = offset, .image_subresource = {.mip_level = level}, .image_extent = size};
                        offset += std::uint64_t{size.width} * size.height * 4;
                    }
                    recorder.copy_image_to_buffer(context.image(data.outputs.hierarchical_depth), ImageLayout::TRANSFER_SOURCE, context.buffer(data.pyramid),
                                                  std::span{regions}.first(levels));
                }
                if (data.bits.is_valid())
                {
                    const std::array region{BufferCopyRegion{.size = data.bits_size}};
                    recorder.copy_buffer(context.buffer(data.outputs.visibility_bits), context.buffer(data.bits), region);
                }
            });
    }

    /// What frame @p frame's copies read (after its GPU work finished, before SETS more frames were declared).
    [[nodiscard]] auto read(std::uint64_t frame) const -> ViewReadback
    {
        const Set& set = m_sets[frame % SETS];
        EXPECT_EQ(set.frame, frame) << "the read-back buffers hold another frame";
        ViewReadback readback{.extent = m_extent, .levels = m_levels};
        const auto take = [](Buffer& buffer, auto& destination, std::size_t elements)
        {
            buffer.invalidate_mapped_range();
            destination.resize(elements);
            std::memcpy(destination.data(), buffer.mapped_memory().data(), elements * sizeof(destination[0]));
        };
        take(*set.visibility, readback.visibility, std::size_t{m_extent.width} * m_extent.height * 2);
        take(*set.output, readback.output, std::size_t{m_extent.width} * m_extent.height * 4);
        if (set.has_pyramid)
        {
            take(*set.pyramid, readback.pyramid, set.pyramid->size() / 4);
        }
        if (set.has_bits)
        {
            take(*set.bits, readback.bits, m_bit_words);
        }
        return readback;
    }

private:
    struct Set
    {
        std::uint64_t frame{0};
        bool has_pyramid{false};
        bool has_bits{false};
        std::unique_ptr<Buffer> visibility{};
        std::unique_ptr<Buffer> output{};
        std::unique_ptr<Buffer> pyramid{};
        std::unique_ptr<Buffer> bits{};
    };

    Extent m_extent{};
    std::uint32_t m_levels{0};
    std::uint32_t m_bit_words{0};
    std::array<Set, SETS> m_sets{};
};

/// A render graph running a renderer's frames, every view's outputs copied into a reader.
class FrameRunner
{
public:
    FrameRunner(Device& device,
                Extent reference)
        : m_graph{device, {.frames_in_flight = 2, .reference_extent = reference, .debug_name = "test graph"}}
    {
    }

    ~FrameRunner()
    {
        m_graph.wait_idle();
    }

    FrameRunner(const FrameRunner&) = delete;
    auto operator=(const FrameRunner&) -> FrameRunner& = delete;

    /// Declares and executes the next frame of @p renderer, copying each (view, reader) pair's outputs; waits for the GPU when
    /// @p wait (then the readers hold this frame). Returns the frame.
    auto run(Renderer& renderer,
             std::span<const std::pair<ViewHandle, ViewReader*>> reads,
             bool wait = true) -> std::uint64_t
    {
        ++m_frame;
        m_graph.begin_frame(m_frame);
        renderer.declare(m_graph);
        for (const auto& [view, reader] : reads)
        {
            reader->declare(m_graph, renderer.outputs(view));
        }
        m_graph.execute();
        if (wait)
        {
            m_graph.wait_idle();
        }
        return m_frame;
    }

    [[nodiscard]] auto graph() noexcept -> RenderGraph&
    {
        return m_graph;
    }

private:
    RenderGraph m_graph;
    std::uint64_t m_frame{0};
};

/// The fixture: a device on each GPU with synchronization validation.
class RendererGpuTest : public VulkanDeviceTest,
                        public testing::WithParamInterface<std::size_t>
{
protected:
    [[nodiscard]] auto physical_device() -> PhysicalDevice& override
    {
        return m_instance->physical_device(GetParam());
    }

    [[nodiscard]] auto validation_features() const -> ValidationFeature override
    {
        return ValidationFeature::SYNCHRONIZATION;
    }

    [[nodiscard]] static auto renderer_description(std::uint32_t views = 4) -> RendererDescription
    {
        return {.scene = {.maximum_instances = 256,
                          .maximum_meshes = 16,
                          .maximum_materials = 16,
                          .maximum_lights = 64,
                          .maximum_ies_profiles = 4,
                          .maximum_vertices = 1U << 16U,
                          .maximum_indices = 1U << 18U},
                .maximum_views = views,
                .frames_in_flight = 2,
                .record_upload_bytes = 256U * 1024U,
                .geometry_upload_bytes = 4U * 1024U * 1024U,
                .debug_name = "test renderer"};
    }
};

} // namespace gfx::tests::renderer_gpu
