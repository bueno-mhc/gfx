// The sandbox's renderer: meshes tessellated once and stored in shared device-local buffers, a frame's instances and
// lines in a per-frame host-visible buffer, one instanced draw per mesh in a multisampled pass with reversed depth.
module physics_sandbox.renderer;

import std;
import gfx;
import gfx.physics;
import physics_sandbox.shaders; // the shaders, compiled at build time by gfx_add_shaders()

namespace physics_sandbox
{

namespace
{

constexpr std::uint32_t VERTEX_WORDS = 6;      ///< A mesh vertex: position, normal (mesh.vert).
constexpr std::uint32_t INSTANCE_WORDS = 9;    ///< An instance: translation, orientation, color, flags (mesh.vert).
constexpr std::uint32_t LINE_VERTEX_WORDS = 4; ///< A line vertex: position, color (line.vert).
constexpr gfx::Format DEPTH_FORMAT = gfx::Format::D32_SFLOAT;
constexpr std::uint64_t STAGING_BYTES = 16ULL << 20U; ///< Mesh bytes copied per frame at most (the rest waits a frame).
constexpr float WIREFRAME_DEPTH_BIAS = 2.0F;  ///< Toward the camera (reversed depth: greater is nearer), so edges win.
constexpr float WIREFRAME_DEPTH_SLOPE = 1.0F; ///< The same, scaled by the triangle's depth slope.

/// mesh.vert's and mesh.frag's push constants.
struct MeshPush
{
    std::array<float, 16> view_projection{};
    std::array<float, 4> light{};
    std::uint32_t vertex_buffer = 0;
    std::uint32_t vertex_word = 0;
    std::uint32_t instance_buffer = 0;
    std::uint32_t instance_word = 0;
    std::uint32_t flags = 0;
};
static_assert(sizeof(MeshPush) == 100);

/// line.vert's push constants.
struct LinePush
{
    std::array<float, 16> view_projection{};
    std::uint32_t line_buffer = 0;
    std::uint32_t line_word = 0;
    std::uint32_t flags = 0;
    std::uint32_t padding = 0;
};
static_assert(sizeof(LinePush) == 80);

/// scene_depth.comp's push constants.
struct DepthPush
{
    std::uint32_t source = 0;
    std::uint32_t result = 0;
    std::uint32_t multisampled = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

/// A mesh in the shared buffers (its vertices from first_vertex, its indices from first_index, mesh-relative).
struct StoredMesh
{
    std::shared_ptr<const gfx::physics::Shape> shape{}; ///< Kept alive: the lookup is by its address.
    std::uint32_t first_vertex = 0;
    std::uint32_t first_index = 0;
    std::uint32_t index_count = 0;
    bool two_sided = false;
    bool ready = false; ///< Copied into the buffers.
};

/// A mesh made but not copied yet.
struct PendingMesh
{
    std::uint32_t mesh = 0;
    gfx::physics::DebugMesh data{};
};

/// A frame's moving surface: its mesh (indices only), its vertices in the frame's positions and normals, its color.
struct Surface
{
    std::uint32_t mesh = 0;
    std::uint32_t first_vertex = 0;
    std::uint32_t vertex_count = 0;
    std::uint32_t color = 0;
};

/// A frame's instance.
struct Instance
{
    std::uint32_t mesh = 0;
    gfx::Transform pose{};
    std::uint32_t color = 0;
    std::uint32_t flags = 0;
};

[[nodiscard]] auto
matrix_floats(const gfx::Matrix4& matrix) noexcept -> std::array<float, 16>
{
    return std::bit_cast<std::array<float, 16>>(matrix);
}

/// Stores @p value's bits at @p word of @p memory.
void
store(std::span<std::byte> memory,
      std::size_t word,
      std::uint32_t value) noexcept
{
    std::memcpy(memory.data() + word * 4, &value, 4);
}

void
store(std::span<std::byte> memory,
      std::size_t word,
      float value) noexcept
{
    store(memory, word, std::bit_cast<std::uint32_t>(value));
}

} // namespace

struct SceneRenderer::State
{
    State(gfx::Device& graphics_device,
          const SceneRendererDescription& renderer_description)
        : device{graphics_device}
        , description{renderer_description}
        , uploader{graphics_device, STAGING_BYTES, renderer_description.frames_in_flight}
        , frame_data{graphics_device, renderer_description.frame_bytes, renderer_description.frames_in_flight, gfx::BufferUsage::STORAGE,
                     gfx::MemoryLocation::HOST_UPLOAD, "sandbox frame data"}
    {
    }

    gfx::Device& device;
    SceneRendererDescription description;
    bool srgb = false;
    gfx::Uploader uploader;
    gfx::TransientBufferAllocator frame_data;
    std::unique_ptr<gfx::Buffer> vertices{};
    std::unique_ptr<gfx::Buffer> indices{};
    std::uint64_t stored_vertices = 0;
    std::uint64_t stored_indices = 0;
    std::unordered_map<const gfx::physics::Shape*, std::uint32_t> lookup{};
    std::vector<StoredMesh> meshes{};
    std::vector<PendingMesh> pending{};
    std::vector<Instance> instances{};
    std::vector<std::pair<std::uint32_t, GpuInstances>> gpu_instances{}; ///< A mesh and instances the GPU wrote.
    std::vector<std::uint32_t> order{};
    std::vector<std::uint32_t> surface_order{};
    std::unordered_map<const void*, std::uint32_t> surface_lookup{};
    std::vector<Surface> surfaces{};
    std::vector<gfx::Vector3> surface_positions{};
    std::vector<gfx::Vector3> surface_normals{};
    gfx::physics::DebugLines lines{};
    std::unique_ptr<gfx::ShaderModule> mesh_vertex{};
    std::unique_ptr<gfx::ShaderModule> mesh_fragment{};
    std::unique_ptr<gfx::ShaderModule> line_vertex{};
    std::unique_ptr<gfx::ShaderModule> line_fragment{};
    std::unique_ptr<gfx::GraphicsPipeline> mesh_pipeline{};
    std::unique_ptr<gfx::GraphicsPipeline> two_sided_pipeline{};
    std::unique_ptr<gfx::GraphicsPipeline> wireframe_pipeline{};
    std::unique_ptr<gfx::GraphicsPipeline> line_pipeline{};
    std::unique_ptr<gfx::Image> color_image{};
    std::unique_ptr<gfx::ImageView> color_view{};
    std::unique_ptr<gfx::Image> depth_image{};
    std::unique_ptr<gfx::ImageView> depth_view{};
    gfx::Extent target_extent{};
    bool target_read = false; ///< Whether the targets are those of two passes (SceneView::draw_over).
    std::unique_ptr<gfx::Image> behind_color{};
    std::unique_ptr<gfx::ImageView> behind_color_view{};
    std::unique_ptr<gfx::Image> behind_depth{};
    std::unique_ptr<gfx::ImageView> behind_depth_view{};
    std::unique_ptr<gfx::ShaderModule> depth_module{};
    std::unique_ptr<gfx::ComputePipeline> depth_pipeline{};
    SceneRendererStatistics statistics{};

    /// The multisampled color and the depth images for @p extent (made again when the size changes); with @p read, kept
    /// between two passes, and what the second reads of the first.
    void prepare_targets(gfx::Extent extent,
                         bool read)
    {
        if (depth_image != nullptr && target_extent == extent && target_read == read)
        {
            return;
        }
        target_extent = extent;
        target_read = read;
        const gfx::ImageUsage kept = read ? gfx::ImageUsage::NONE : gfx::ImageUsage::TRANSIENT_ATTACHMENT;
        const bool multisampled = description.samples != gfx::SampleCount::ONE;
        color_view.reset();
        color_image.reset();
        if (multisampled)
        {
            color_image = device.create_image({.format = description.color_format,
                                               .extent = extent,
                                               .samples = description.samples,
                                               .usage = gfx::ImageUsage::COLOR_ATTACHMENT | kept,
                                               .debug_name = "sandbox color"});
            color_view = device.create_image_view({.image = color_image->handle(), .bindless = false, .debug_name = "sandbox color"});
        }
        depth_view.reset();
        depth_image = device.create_image({.format = DEPTH_FORMAT,
                                           .extent = extent,
                                           .samples = description.samples,
                                           .usage = gfx::ImageUsage::DEPTH_STENCIL_ATTACHMENT | (read ? gfx::ImageUsage::SAMPLED : kept),
                                           .debug_name = "sandbox depth"});
        depth_view = device.create_image_view(
            {.image = depth_image->handle(), .range = {.aspects = gfx::ImageAspect::DEPTH}, .bindless = read, .debug_name = "sandbox depth"});

        // What the second pass reads: the solids' color resolved, their depth.
        behind_color_view.reset();
        behind_color.reset();
        behind_depth_view.reset();
        behind_depth.reset();
        if (!read)
        {
            return;
        }
        behind_color = device.create_image({.format = description.color_format,
                                            .extent = extent,
                                            .usage = gfx::ImageUsage::COLOR_ATTACHMENT | gfx::ImageUsage::SAMPLED,
                                            .debug_name = "sandbox solids"});
        behind_color_view = device.create_image_view({.image = behind_color->handle(), .debug_name = "sandbox solids"});
        behind_depth = device.create_image({.format = gfx::Format::R32_SFLOAT,
                                            .extent = extent,
                                            .usage = gfx::ImageUsage::STORAGE | gfx::ImageUsage::SAMPLED,
                                            .debug_name = "sandbox solids' depth"});
        behind_depth_view = device.create_image_view({.image = behind_depth->handle(), .debug_name = "sandbox solids' depth"});
        if (depth_pipeline == nullptr)
        {
            depth_module = device.create_shader_module(shaders::scene_depth_comp);
            depth_pipeline = device.create_compute_pipeline({.shader = depth_module->handle(), .debug_name = "sandbox solids' depth"});
        }
    }
};

SceneRenderer::SceneRenderer(gfx::Device& device,
                             const SceneRendererDescription& description)
    : m_state{std::make_unique<State>(device, description)}
{
    State& state = *m_state;
    state.srgb = gfx::format_properties(description.color_format).numeric_type == gfx::FormatNumericType::SRGB;

    // The shared mesh buffers: read by the vertex shader (vertices) and as the index buffer.
    state.vertices = device.create_buffer({.size = description.mesh_vertex_bytes,
                                           .usage = gfx::BufferUsage::STORAGE | gfx::BufferUsage::TRANSFER_DESTINATION,
                                           .debug_name = "sandbox mesh vertices"});
    state.indices = device.create_buffer({.size = description.mesh_index_bytes,
                                          .usage = gfx::BufferUsage::INDEX | gfx::BufferUsage::TRANSFER_DESTINATION,
                                          .bindless = false,
                                          .debug_name = "sandbox mesh indices"});

    // Lit solids culled from behind (one-sided) or not (two-sided meshes), their edges as lines (the wireframe), lines
    // over them; depth reversed.
    state.mesh_vertex = device.create_shader_module(shaders::mesh_vert);
    state.mesh_fragment = device.create_shader_module(shaders::mesh_frag);
    state.line_vertex = device.create_shader_module(shaders::line_vert);
    state.line_fragment = device.create_shader_module(shaders::line_frag);
    const std::array formats{description.color_format};
    constexpr gfx::DepthStencilState TESTED_AND_WRITTEN{.depth_test = true, .depth_write = true, .depth_compare = gfx::CompareOperation::GREATER_OR_EQUAL};
    constexpr gfx::DepthStencilState TESTED{.depth_test = true, .depth_write = false, .depth_compare = gfx::CompareOperation::GREATER_OR_EQUAL};
    state.mesh_pipeline = device.create_graphics_pipeline({.vertex_shader = state.mesh_vertex->handle(),
                                                           .fragment_shader = state.mesh_fragment->handle(),
                                                           .color_formats = formats,
                                                           .depth_format = DEPTH_FORMAT,
                                                           .samples = description.samples,
                                                           .state = {.rasterization = {.cull_mode = gfx::CullMode::BACK},
                                                                     .depth_stencil = TESTED_AND_WRITTEN,
                                                                     .debug_name = "sandbox meshes"}});
    state.two_sided_pipeline = device.create_graphics_pipeline({.vertex_shader = state.mesh_vertex->handle(),
                                                                .fragment_shader = state.mesh_fragment->handle(),
                                                                .color_formats = formats,
                                                                .depth_format = DEPTH_FORMAT,
                                                                .samples = description.samples,
                                                                .state = {.rasterization = {.cull_mode = gfx::CullMode::NONE},
                                                                          .depth_stencil = TESTED_AND_WRITTEN,
                                                                          .debug_name = "sandbox two-sided meshes"}});
    state.wireframe_pipeline = device.create_graphics_pipeline({.vertex_shader = state.mesh_vertex->handle(),
                                                                .fragment_shader = state.mesh_fragment->handle(),
                                                                .color_formats = formats,
                                                                .depth_format = DEPTH_FORMAT,
                                                                .samples = description.samples,
                                                                .state = {.rasterization = {.polygon_mode = gfx::PolygonMode::LINE,
                                                                                            .cull_mode = gfx::CullMode::NONE,
                                                                                            .depth_bias = true,
                                                                                            .depth_bias_constant = WIREFRAME_DEPTH_BIAS,
                                                                                            .depth_bias_slope = WIREFRAME_DEPTH_SLOPE},
                                                                          .depth_stencil = TESTED,
                                                                          .debug_name = "sandbox wireframe"}});
    state.line_pipeline = device.create_graphics_pipeline({.vertex_shader = state.line_vertex->handle(),
                                                           .fragment_shader = state.line_fragment->handle(),
                                                           .color_formats = formats,
                                                           .depth_format = DEPTH_FORMAT,
                                                           .samples = description.samples,
                                                           .state = {.topology = gfx::PrimitiveTopology::LINE_LIST,
                                                                     .rasterization = {.cull_mode = gfx::CullMode::NONE},
                                                                     .depth_stencil = TESTED,
                                                                     .debug_name = "sandbox lines"}});
}

SceneRenderer::~SceneRenderer() = default;

void
SceneRenderer::begin_frame(std::uint64_t frame)
{
    State& state = *m_state;
    state.uploader.begin_frame(frame);
    state.frame_data.begin_frame(frame);
    state.instances.clear();
    state.gpu_instances.clear();
    state.surfaces.clear();
    state.surface_positions.clear();
    state.surface_normals.clear();
    state.lines.clear();
}

void
SceneRenderer::add(const std::shared_ptr<const gfx::physics::Shape>& shape,
                   const gfx::Transform& pose,
                   gfx::physics::DebugColor color,
                   std::uint32_t flags)
{
    // The shape's mesh: made the first time it is seen, copied in prepare().
    State& state = *m_state;
    auto [found, inserted] = state.lookup.try_emplace(shape.get(), static_cast<std::uint32_t>(state.meshes.size()));
    if (inserted)
    {
        PendingMesh pending{.mesh = found->second, .data = gfx::physics::tessellate(*shape, state.description.tessellation)};
        state.meshes.push_back({.shape = shape,
                                .first_vertex = 0,
                                .first_index = 0,
                                .index_count = static_cast<std::uint32_t>(pending.data.indices.size()),
                                .two_sided = pending.data.two_sided,
                                .ready = false});
        state.pending.push_back(std::move(pending));
    }
    state.instances.push_back({.mesh = found->second, .pose = pose, .color = color.packed(), .flags = flags});
}

void
SceneRenderer::add_instances(const std::shared_ptr<const gfx::physics::Shape>& shape,
                             const GpuInstances& instances)
{
    // The shape's mesh as add()'s; the instances drawn as they are.
    State& state = *m_state;
    auto [found, inserted] = state.lookup.try_emplace(shape.get(), static_cast<std::uint32_t>(state.meshes.size()));
    if (inserted)
    {
        PendingMesh pending{.mesh = found->second, .data = gfx::physics::tessellate(*shape, state.description.tessellation)};
        state.meshes.push_back({.shape = shape,
                                .first_vertex = 0,
                                .first_index = 0,
                                .index_count = static_cast<std::uint32_t>(pending.data.indices.size()),
                                .two_sided = pending.data.two_sided,
                                .ready = false});
        state.pending.push_back(std::move(pending));
    }
    if (instances.count > 0)
    {
        state.gpu_instances.emplace_back(found->second, instances);
    }
}

void
SceneRenderer::add_surface(const void* key,
                           std::span<const std::uint32_t> indices,
                           std::span<const gfx::Vector3> positions,
                           gfx::physics::DebugColor color)
{
    // The surface's indices: copied the first time its key is seen (a mesh without vertices).
    State& state = *m_state;
    auto [found, inserted] = state.surface_lookup.try_emplace(key, static_cast<std::uint32_t>(state.meshes.size()));
    if (inserted)
    {
        PendingMesh pending{.mesh = found->second, .data = {}};
        pending.data.indices.assign(indices.begin(), indices.end());
        state.meshes.push_back({.shape = nullptr,
                                .first_vertex = 0,
                                .first_index = 0,
                                .index_count = static_cast<std::uint32_t>(indices.size()),
                                .two_sided = true,
                                .ready = false});
        state.pending.push_back(std::move(pending));
    }

    // Its vertices this frame, with each one's normal: the sum of its triangles' (area-weighted) normals.
    const auto first = static_cast<std::uint32_t>(state.surface_positions.size());
    state.surface_positions.insert(state.surface_positions.end(), positions.begin(), positions.end());
    state.surface_normals.resize(state.surface_positions.size(), gfx::Vector3{});
    const std::span<gfx::Vector3> normals = std::span{state.surface_normals}.subspan(first);
    for (std::size_t index = 0; index + 2 < indices.size(); index += 3)
    {
        const std::uint32_t a = indices[index];
        const std::uint32_t b = indices[index + 1];
        const std::uint32_t c = indices[index + 2];
        if (a >= positions.size() || b >= positions.size() || c >= positions.size())
        {
            continue;
        }
        const gfx::Vector3 face = gfx::cross(positions[b] - positions[a], positions[c] - positions[a]);
        normals[a] += face;
        normals[b] += face;
        normals[c] += face;
    }
    for (gfx::Vector3& normal : normals)
    {
        normal = gfx::length_squared(normal) > 0.0F ? gfx::normalized(normal) : gfx::Vector3{.y = 1.0F};
    }
    state.surfaces.push_back({.mesh = found->second, .first_vertex = first, .vertex_count = static_cast<std::uint32_t>(positions.size()), .color = color.packed()});
}

auto
SceneRenderer::lines() noexcept -> gfx::physics::DebugLines&
{
    return m_state->lines;
}

void
SceneRenderer::prepare(gfx::GraphicsRecorder& recorder)
{
    // Each mesh waiting, while this frame's staging and the shared buffers have room (the rest waits a frame).
    State& state = *m_state;
    std::uint64_t staged = 0;
    std::size_t copied = 0;
    for (; copied < state.pending.size(); ++copied)
    {
        PendingMesh& pending = state.pending[copied];
        StoredMesh& mesh = state.meshes[pending.mesh];
        const std::uint64_t vertex_bytes = pending.data.vertices.size() * VERTEX_WORDS * 4;
        const std::uint64_t index_bytes = pending.data.indices.size() * 4;
        if (staged + vertex_bytes + index_bytes + 64 > STAGING_BYTES)
        {
            break;
        }
        if ((state.stored_vertices + pending.data.vertices.size()) * VERTEX_WORDS * 4 > state.description.mesh_vertex_bytes
            || (state.stored_indices + pending.data.indices.size()) * 4 > state.description.mesh_index_bytes)
        {
            // Never drawn: the buffers are full.
            continue;
        }
        staged += vertex_bytes + index_bytes;

        // The vertices as words (position, normal), the indices as they are.
        std::vector<float> words;
        words.reserve(pending.data.vertices.size() * VERTEX_WORDS);
        for (const gfx::physics::DebugVertex& vertex : pending.data.vertices)
        {
            words.insert(words.end(), {vertex.position.x, vertex.position.y, vertex.position.z, vertex.normal.x, vertex.normal.y, vertex.normal.z});
        }
        mesh.first_vertex = static_cast<std::uint32_t>(state.stored_vertices);
        mesh.first_index = static_cast<std::uint32_t>(state.stored_indices);
        if (!words.empty())
        {
            state.uploader.upload_buffer(recorder, state.vertices->handle(), state.stored_vertices * VERTEX_WORDS * 4, words,
                                         gfx::ResourceState::VERTEX_SHADER_STORAGE_READ, gfx::ResourceState::VERTEX_SHADER_STORAGE_READ);
        }
        if (!pending.data.indices.empty())
        {
            state.uploader.upload_buffer(recorder, state.indices->handle(), state.stored_indices * 4, pending.data.indices,
                                         gfx::ResourceState::INDEX_BUFFER, gfx::ResourceState::INDEX_BUFFER);
        }
        state.stored_vertices += pending.data.vertices.size();
        state.stored_indices += pending.data.indices.size();
        mesh.ready = true;
    }
    state.pending.erase(state.pending.begin(), state.pending.begin() + static_cast<std::ptrdiff_t>(copied));
}

void
SceneRenderer::render(gfx::GraphicsRecorder& recorder,
                      gfx::ImageViewHandle target,
                      gfx::Extent extent,
                      const SceneView& view,
                      const gfx::Rectangle& area)
{
    State& state = *m_state;
    SceneRendererStatistics& statistics = state.statistics;
    statistics.meshes = static_cast<std::uint32_t>(state.meshes.size());
    statistics.mesh_vertices = state.stored_vertices;
    statistics.mesh_indices = state.stored_indices;
    statistics.instances = 0;
    statistics.surfaces = 0;
    statistics.draw_calls = 0;
    statistics.wireframe_draws = 0;
    statistics.lines = 0;
    statistics.skipped = 0;
    if (extent.width == 0 || extent.height == 0)
    {
        return;
    }
    // (Two passes need the multisampled color: with one sample a pixel nothing is drawn over the solids.)
    const bool reads = view.draw_over && state.description.samples != gfx::SampleCount::ONE;
    state.prepare_targets(extent, reads);

    // The instances of ready meshes, grouped by mesh (one-sided first), into the frame's buffer.
    state.order.clear();
    for (std::uint32_t index = 0; index < state.instances.size(); ++index)
    {
        if (state.meshes[state.instances[index].mesh].ready)
        {
            state.order.push_back(index);
        }
        else
        {
            ++statistics.skipped;
        }
    }
    std::ranges::sort(state.order, {},
                      [&state](std::uint32_t index)
                      {
                          const std::uint32_t mesh = state.instances[index].mesh;
                          return std::pair{state.meshes[mesh].two_sided, mesh};
                      });
    // The surfaces of ready meshes: an instance each after the meshes' (no turn, their color), their vertices.
    state.surface_order.clear();
    std::size_t surface_vertices = 0;
    for (std::uint32_t index = 0; index < state.surfaces.size(); ++index)
    {
        if (state.meshes[state.surfaces[index].mesh].ready)
        {
            state.surface_order.push_back(index);
            surface_vertices += state.surfaces[index].vertex_count;
        }
        else
        {
            ++statistics.skipped;
        }
    }
    const std::size_t slots = state.order.size() + state.surface_order.size();
    const std::uint64_t instance_bytes = slots * INSTANCE_WORDS * 4;
    const std::uint64_t surface_bytes = surface_vertices * VERTEX_WORDS * 4;
    const std::uint64_t line_bytes = state.lines.vertices().size() * LINE_VERTEX_WORDS * 4;
    if (state.frame_data.used_bytes() + instance_bytes + surface_bytes + line_bytes + 96 > state.frame_data.bytes_per_frame())
    {
        statistics.skipped += static_cast<std::uint32_t>(slots + state.lines.line_count());
        state.order.clear();
        state.surface_order.clear();
        state.lines.clear();
    }
    gfx::TransientAllocation instances{};
    if (!state.order.empty() || !state.surface_order.empty())
    {
        instances = state.frame_data.allocate(instance_bytes, 16);
        const auto write_instance = [&instances](std::size_t slot,
                                                 const gfx::Transform& pose,
                                                 std::uint32_t color,
                                                 std::uint32_t flags)
        {
            const std::size_t word = slot * INSTANCE_WORDS;
            store(instances.memory, word, pose.position.x);
            store(instances.memory, word + 1, pose.position.y);
            store(instances.memory, word + 2, pose.position.z);
            store(instances.memory, word + 3, pose.orientation.x);
            store(instances.memory, word + 4, pose.orientation.y);
            store(instances.memory, word + 5, pose.orientation.z);
            store(instances.memory, word + 6, pose.orientation.w);
            store(instances.memory, word + 7, color);
            store(instances.memory, word + 8, flags);
        };
        for (std::size_t slot = 0; slot < state.order.size(); ++slot)
        {
            const Instance& instance = state.instances[state.order[slot]];
            write_instance(slot, instance.pose, instance.color, instance.flags);
        }
        for (std::size_t index = 0; index < state.surface_order.size(); ++index)
        {
            write_instance(state.order.size() + index, gfx::Transform{}, state.surfaces[state.surface_order[index]].color, 0);
        }
    }
    gfx::TransientAllocation surface_data{};
    if (!state.surface_order.empty())
    {
        surface_data = state.frame_data.allocate(surface_bytes, 16);
        std::size_t word = 0;
        for (const std::uint32_t index : state.surface_order)
        {
            const Surface& surface = state.surfaces[index];
            for (std::uint32_t vertex = surface.first_vertex; vertex < surface.first_vertex + surface.vertex_count; ++vertex)
            {
                const gfx::Vector3 position = state.surface_positions[vertex];
                const gfx::Vector3 normal = state.surface_normals[vertex];
                store(surface_data.memory, word, position.x);
                store(surface_data.memory, word + 1, position.y);
                store(surface_data.memory, word + 2, position.z);
                store(surface_data.memory, word + 3, normal.x);
                store(surface_data.memory, word + 4, normal.y);
                store(surface_data.memory, word + 5, normal.z);
                word += VERTEX_WORDS;
            }
        }
    }
    gfx::TransientAllocation lines{};
    if (!state.lines.vertices().empty())
    {
        lines = state.frame_data.allocate(line_bytes, 16);
        std::size_t word = 0;
        for (const gfx::physics::DebugLineVertex& vertex : state.lines.vertices())
        {
            store(lines.memory, word, vertex.position.x);
            store(lines.memory, word + 1, vertex.position.y);
            store(lines.memory, word + 2, vertex.position.z);
            store(lines.memory, word + 3, vertex.color.packed());
            word += LINE_VERTEX_WORDS;
        }
    }

    // The pass: the multisampled color (resolved into the target) or the target itself, the depth cleared to 0.
    const bool multisampled = state.color_image != nullptr;
    std::array<gfx::ImageBarrier, 2> barriers{
        gfx::image_barrier(state.depth_image->handle(), gfx::ResourceState::UNDEFINED, gfx::ResourceState::DEPTH_STENCIL_ATTACHMENT_WRITE,
                           {.aspects = gfx::ImageAspect::DEPTH}),
        gfx::ImageBarrier{}};
    if (multisampled)
    {
        barriers[1] = gfx::image_barrier(state.color_image->handle(), gfx::ResourceState::UNDEFINED, gfx::ResourceState::COLOR_ATTACHMENT_WRITE);
    }
    recorder.barrier({.image_barriers = std::span{barriers}.first(multisampled ? 2 : 1)});
    if (reads)
    {
        const std::array to_attachment{gfx::image_barrier(state.behind_color->handle(), gfx::ResourceState::UNDEFINED, gfx::ResourceState::COLOR_ATTACHMENT_WRITE)};
        recorder.barrier({.image_barriers = to_attachment});
    }
    const std::array color{gfx::ColorAttachment{.view = multisampled ? state.color_view->handle() : target,
                                                .load = gfx::LoadOperation::CLEAR,
                                                .store = multisampled && !reads ? gfx::StoreOperation::DONT_CARE : gfx::StoreOperation::STORE,
                                                .clear_color = view.background,
                                                .resolve_view = reads ? state.behind_color_view->handle() : (multisampled ? target : gfx::ImageViewHandle{}),
                                                .resolve_mode = multisampled ? gfx::ResolveMode::AVERAGE : gfx::ResolveMode::NONE}};
    // The part of the image drawn (cleared, viewport, scissor, resolved): the whole of it unless an area is given.
    const gfx::Rectangle region = area.width == 0 || area.height == 0 ? gfx::Rectangle{.width = extent.width, .height = extent.height} : area;
    const auto begin_pass = [&](std::span<const gfx::ColorAttachment> attachments, gfx::LoadOperation depth_load, std::string_view name) {
        return recorder.begin_rendering({
            .area = region,
            .color_attachments = attachments,
            .depth_stencil_attachment = gfx::DepthStencilAttachment{.view = state.depth_view->handle(),
                                                                    .depth_load = depth_load,
                                                                    .depth_store = reads && depth_load == gfx::LoadOperation::CLEAR ? gfx::StoreOperation::STORE
                                                                                                                                    : gfx::StoreOperation::DONT_CARE,
                                                                    .clear_depth = 0.0F},
            .debug_name = name,
        });
    };
    const auto set_region = [&region](gfx::RenderingCommands& scope) {
        scope.set_viewport({.x = static_cast<float>(region.x),
                            .y = static_cast<float>(region.y),
                            .width = static_cast<float>(region.width),
                            .height = static_cast<float>(region.height)});
        scope.set_scissor(region);
    };
    // (Two passes are timed apart when asked.)
    const auto timed = [&](std::string_view name, const auto& work) {
        if (reads && view.timer != nullptr)
        {
            const gfx::GpuProfilerScope<gfx::QueueType::GRAPHICS> time = view.timer->scope(recorder, name);
            work();
        }
        else
        {
            work();
        }
    };

    // One instanced draw per mesh, then each surface; with the wireframe, all of them again as lines over the solids.
    const std::array<float, 16> view_projection = matrix_floats(view.view_projection);
    const gfx::Vector3 light = gfx::normalized(view.light_direction);
    const auto draw_meshes = [&](gfx::RenderingCommands& scope, bool wireframe) {
        MeshPush push{.view_projection = view_projection,
                      .light = {light.x, light.y, light.z, view.light_strength},
                      .vertex_buffer = state.vertices->bindless_index().value(),
                      .instance_buffer = instances.buffer_index.value(),
                      .instance_word = static_cast<std::uint32_t>(instances.offset / 4),
                      .flags = (state.srgb ? 1U : 0U) | (wireframe ? 2U : 0U)};
        const gfx::GraphicsPipeline* bound = nullptr;
        const auto use = [&](const gfx::GraphicsPipeline& pipeline) {
            if (bound != &pipeline)
            {
                scope.bind_pipeline(pipeline.handle());
                bound = &pipeline;
                scope.push_constants(push);
            }
        };
        std::uint32_t draws = 0;
        for (std::size_t first = 0; first < state.order.size();)
        {
            const std::uint32_t mesh_index = state.instances[state.order[first]].mesh;
            std::size_t end = first + 1;
            while (end < state.order.size() && state.instances[state.order[end]].mesh == mesh_index)
            {
                ++end;
            }
            const StoredMesh& mesh = state.meshes[mesh_index];
            use(wireframe ? *state.wireframe_pipeline : mesh.two_sided ? *state.two_sided_pipeline : *state.mesh_pipeline);
            scope.draw_indexed({.index_count = mesh.index_count,
                                .instance_count = static_cast<std::uint32_t>(end - first),
                                .first_index = mesh.first_index,
                                .vertex_offset = static_cast<std::int32_t>(mesh.first_vertex),
                                .first_instance = static_cast<std::uint32_t>(first)});
            ++draws;
            first = end;
        }

        // Each surface, both sides: its vertices in the frame's buffer, its instance after the meshes'.
        auto vertex_word = static_cast<std::uint32_t>(surface_data.offset / 4);
        for (std::size_t index = 0; index < state.surface_order.size(); ++index)
        {
            const Surface& surface = state.surfaces[state.surface_order[index]];
            const StoredMesh& mesh = state.meshes[surface.mesh];
            use(wireframe ? *state.wireframe_pipeline : *state.two_sided_pipeline);
            push.vertex_buffer = surface_data.buffer_index.value();
            push.vertex_word = vertex_word;
            scope.push_constants(push);
            scope.draw_indexed({.index_count = mesh.index_count,
                                .instance_count = 1,
                                .first_index = mesh.first_index,
                                .vertex_offset = 0,
                                .first_instance = static_cast<std::uint32_t>(state.order.size() + index)});
            vertex_word += surface.vertex_count * VERTEX_WORDS;
            ++draws;
        }

        // The instances the GPU wrote: their own buffer.
        push.vertex_buffer = state.vertices->bindless_index().value();
        push.vertex_word = 0;
        for (const auto& [mesh_index, gpu] : state.gpu_instances)
        {
            const StoredMesh& mesh = state.meshes[mesh_index];
            if (!mesh.ready)
            {
                continue;
            }
            use(wireframe ? *state.wireframe_pipeline : mesh.two_sided ? *state.two_sided_pipeline : *state.mesh_pipeline);
            push.instance_buffer = gpu.buffer;
            push.instance_word = gpu.first_word;
            scope.push_constants(push);
            scope.draw_indexed({.index_count = mesh.index_count,
                                .instance_count = gpu.count,
                                .first_index = mesh.first_index,
                                .vertex_offset = static_cast<std::int32_t>(mesh.first_vertex),
                                .first_instance = 0});
            ++draws;
        }
        return draws;
    };
    const auto draw_solids = [&](gfx::RenderingCommands& scope) {
        if (!state.order.empty() || !state.surface_order.empty() || !state.gpu_instances.empty())
        {
            scope.bind_index_buffer(state.indices->handle(), 0, gfx::IndexType::UNSIGNED_INTEGER_32);
            statistics.draw_calls += draw_meshes(scope, false);
            if (view.wireframe)
            {
                statistics.wireframe_draws = draw_meshes(scope, true);
                statistics.draw_calls += statistics.wireframe_draws;
            }
            statistics.instances = static_cast<std::uint32_t>(state.order.size());
            for (const auto& [mesh_index, gpu] : state.gpu_instances)
            {
                statistics.instances += gpu.count;
            }
            statistics.surfaces = static_cast<std::uint32_t>(state.surface_order.size());
        }

        // What else the scene has.
        if (view.draw_more)
        {
            view.draw_more(scope);
        }
    };

    // The lines over the solids.
    const auto draw_lines = [&](gfx::RenderingCommands& scope) {
        if (state.lines.vertices().empty())
        {
            return;
        }
        scope.bind_pipeline(state.line_pipeline->handle());
        scope.push_constants(LinePush{.view_projection = view_projection,
                                      .line_buffer = lines.buffer_index.value(),
                                      .line_word = static_cast<std::uint32_t>(lines.offset / 4),
                                      .flags = state.srgb ? 1U : 0U});
        scope.draw({.vertex_count = static_cast<std::uint32_t>(state.lines.vertices().size())});
        ++statistics.draw_calls;
        statistics.lines = static_cast<std::uint32_t>(state.lines.line_count());
    };
    timed("solids", [&] {
        gfx::RenderingScope<gfx::QueueType::GRAPHICS> scope = begin_pass(color, gfx::LoadOperation::CLEAR, "sandbox scene");
        set_region(scope);
        draw_solids(scope);
        if (!reads)
        {
            draw_lines(scope);
        }
    });
    if (!reads)
    {
        return;
    }

    // Two passes: the solids' color (resolved by the first) and depth, for the shaders of the second.
    timed("the solids read", [&] {
        const std::array to_read{gfx::image_barrier(state.behind_color->handle(), gfx::ResourceState::COLOR_ATTACHMENT_WRITE, gfx::ResourceState::SHADER_SAMPLED_READ),
                                 gfx::image_barrier(state.depth_image->handle(), gfx::ResourceState::DEPTH_STENCIL_ATTACHMENT_WRITE, gfx::ResourceState::SHADER_SAMPLED_READ,
                                                    {.aspects = gfx::ImageAspect::DEPTH}),
                                 gfx::image_barrier(state.behind_depth->handle(), gfx::ResourceState::UNDEFINED, gfx::ResourceState::COMPUTE_SHADER_STORAGE_WRITE)};
        recorder.barrier({.image_barriers = to_read});
        recorder.bind_pipeline(state.depth_pipeline->handle());
        recorder.push_constants(DepthPush{.source = state.depth_view->sampled_index().value(),
                                          .result = state.behind_depth_view->storage_index().value(),
                                          .multisampled = 1U,
                                          .width = extent.width,
                                          .height = extent.height});
        recorder.dispatch((extent.width + 7) / 8, (extent.height + 7) / 8);
        const std::array back{gfx::image_barrier(state.behind_depth->handle(), gfx::ResourceState::COMPUTE_SHADER_STORAGE_WRITE, gfx::ResourceState::SHADER_SAMPLED_READ),
                              gfx::image_barrier(state.depth_image->handle(), gfx::ResourceState::SHADER_SAMPLED_READ, gfx::ResourceState::DEPTH_STENCIL_ATTACHMENT_WRITE,
                                                 {.aspects = gfx::ImageAspect::DEPTH}),
                              gfx::image_barrier(state.color_image->handle(), gfx::ResourceState::COLOR_ATTACHMENT_WRITE, gfx::ResourceState::COLOR_ATTACHMENT_READ_WRITE)};
        recorder.barrier({.image_barriers = back});
    });

    // The second: what is drawn over them, then the lines, resolved into the target.
    timed("drawn over them", [&] {
        const std::array over{gfx::ColorAttachment{.view = state.color_view->handle(),
                                                   .load = gfx::LoadOperation::LOAD,
                                                   .store = gfx::StoreOperation::DONT_CARE,
                                                   .resolve_view = target,
                                                   .resolve_mode = gfx::ResolveMode::AVERAGE}};
        gfx::RenderingScope<gfx::QueueType::GRAPHICS> scope = begin_pass(over, gfx::LoadOperation::LOAD, "sandbox over the solids");
        set_region(scope);
        view.draw_over(scope,
                       {.color = state.behind_color_view->sampled_index().value(), .depth = state.behind_depth_view->sampled_index().value(), .extent = extent});
        draw_lines(scope);
    });
}

void
SceneRenderer::clear_meshes()
{
    State& state = *m_state;
    state.lookup.clear();
    state.surface_lookup.clear();
    state.meshes.clear();
    state.pending.clear();
    state.stored_vertices = 0;
    state.stored_indices = 0;
}

auto
SceneRenderer::statistics() const noexcept -> const SceneRendererStatistics&
{
    return m_state->statistics;
}

auto
SceneRenderer::samples() const noexcept -> gfx::SampleCount
{
    return m_state->description.samples;
}

auto
SceneRenderer::depth_format() noexcept -> gfx::Format
{
    return DEPTH_FORMAT;
}

} // namespace physics_sandbox
