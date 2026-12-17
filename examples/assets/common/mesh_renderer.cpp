/// @file mesh_renderer.cpp
/// @brief The asset examples' mesh renderer: one pipeline, a push-constant block per submesh; the debug views' lines.
module asset_examples.mesh_renderer;

import std;
import asset_examples.application;
import asset_examples.shaders;

namespace asset_examples
{

namespace
{

using gfx::assets::MeshAttribute;

/// The shaders' push constants (mesh.vert, mesh.frag): 128 bytes.
struct MeshPush
{
    gfx::Matrix4 model_view_projection{};
    std::array<float, 4> orientation{0.0F, 0.0F, 0.0F, 1.0F};
    std::array<float, 4> color{1.0F, 1.0F, 1.0F, 1.0F};
    std::array<float, 4> light{0.0F, 1.0F, 0.0F, 0.0F};
    std::uint32_t vertex_buffer = 0;
    std::uint32_t layout_word = 0;
    std::uint32_t texture = NO_DRAWN_TEXTURE;
    std::uint32_t flags = 0;
};
static_assert(sizeof(MeshPush) == 128);

/// No attribute word (mesh.vert).
constexpr std::uint32_t NO_WORD = 0xFFU;

/// MeshPush::flags: the target is not sRGB (shaders write encoded colors); the draw reads its instances from a buffer
/// (draw_instances(): MeshPush::orientation then holds the records' bindless buffer and first word, as float bits).
constexpr std::uint32_t ENCODE_SRGB_FLAG = 0x10000U;
constexpr std::uint32_t INSTANCED_FLAG = 0x20000U;

/// An instance's record (mesh.vert): translation xyz, -, rotation xyzw, scale xyz, -, tint rgba.
struct InstanceRecord
{
    std::array<float, 4> translation{};
    std::array<float, 4> orientation{};
    std::array<float, 4> scale{};
    std::array<float, 4> tint{};
};
static_assert(sizeof(InstanceRecord) == 64);

/// The layout word of @p attributes: stride, normal and first texture coordinates in words.
auto
layout_word(MeshAttribute attributes) -> std::uint32_t
{
    const std::uint32_t stride = gfx::assets::mesh_vertex_stride(attributes) / 4;
    const std::optional<std::uint32_t> normal = gfx::assets::mesh_attribute_offset(attributes, MeshAttribute::NORMAL);
    const std::optional<std::uint32_t> uv = gfx::assets::mesh_attribute_offset(attributes, MeshAttribute::UV0);
    return stride | ((normal ? *normal / 4 : NO_WORD) << 8U) | ((uv ? *uv / 4 : NO_WORD) << 16U);
}

} // namespace

auto
drawn_material(const gfx::assets::AssetManager& manager,
               const gfx::assets::GpuSink& sink,
               const gfx::assets::MaterialAsset& material) -> DrawnMaterial
{
    // The factor, and the texture once its upload is done.
    DrawnMaterial drawn{.base_color = material.base_color};
    const gfx::assets::UntypedAssetHandle texture = material.texture(gfx::assets::MaterialTexture::BASE_COLOR);
    if (texture.is_valid() && manager.state(texture) == gfx::assets::AssetState::READY)
    {
        const auto handle = manager.handle_as<gfx::assets::TextureAsset>(texture);
        if (handle.is_valid())
        {
            const gfx::assets::TextureAsset& asset = manager.get(handle);
            if (asset.texture.is_valid())
            {
                drawn.texture = sink.shader_index(asset.texture);
            }
        }
    }
    return drawn;
}

void
drawn_materials(const gfx::assets::AssetManager& manager,
                const gfx::assets::GpuSink& sink,
                const gfx::assets::MeshAsset& mesh,
                std::vector<DrawnMaterial>& out)
{
    // A slot per material dependency; white until the material is READY.
    out.clear();
    for (const gfx::assets::UntypedAssetHandle slot : mesh.materials)
    {
        DrawnMaterial drawn{};
        if (slot.is_valid() && manager.state(slot) == gfx::assets::AssetState::READY)
        {
            const auto handle = manager.handle_as<gfx::assets::MaterialAsset>(slot);
            if (handle.is_valid())
            {
                drawn = drawn_material(manager, sink, manager.get(handle));
            }
        }
        out.push_back(drawn);
    }
}

struct MeshRenderer::State
{
    gfx::Device& device;
    const gfx::assets::GraphicsGpuSink& sink;
    std::unique_ptr<gfx::ShaderModule> vertex{};
    std::unique_ptr<gfx::ShaderModule> fragment{};
    std::unique_ptr<gfx::GraphicsPipeline> pipeline{};
    std::unique_ptr<gfx::Sampler> sampler{};
    bool encode_srgb = false;
    gfx::Matrix4 view_projection{};
    gfx::Vector3 light{};
    bool bound = false;
    bool frame_known = false; ///< begin() with the frame: draw_instances() may write its records.
    std::unique_ptr<gfx::TransientBufferAllocator> instances{};
    MeshRendererStatistics statistics{};

    /// Binds the pipeline (once a frame) and @p mesh's index buffer; false when the mesh is not uploaded yet.
    auto bind(gfx::RenderingCommands& commands,
              const gfx::assets::MeshAsset& mesh) -> bool
    {
        gfx::Buffer* indices = mesh.index_buffer.is_valid() ? sink.buffer(mesh.index_buffer) : nullptr;
        if (!mesh.vertex_buffer.is_valid() || indices == nullptr || mesh.submeshes.empty())
        {
            ++statistics.skipped;
            return false;
        }
        if (!bound)
        {
            commands.bind_pipeline(pipeline->handle());
            bound = true;
        }
        commands.bind_index_buffer(indices->handle(), 0, mesh.index_bytes == 2 ? gfx::IndexType::UNSIGNED_INTEGER_16 : gfx::IndexType::UNSIGNED_INTEGER_32);
        return true;
    }

    /// The push constants every draw of @p mesh shares.
    auto push_for(const gfx::assets::MeshAsset& mesh) const -> MeshPush
    {
        return {.light = {light.x, light.y, light.z, 0.0F},
                .vertex_buffer = sink.shader_index(mesh.vertex_buffer),
                .layout_word = layout_word(mesh.attributes),
                .flags = sampler->bindless_index().value() | (encode_srgb ? ENCODE_SRGB_FLAG : 0U)};
    }

    /// Draws every submesh of @p mesh with @p push, its color the material's times @p tint.
    void draw_submeshes(gfx::RenderingCommands& commands,
                        const gfx::assets::MeshAsset& mesh,
                        std::span<const DrawnMaterial> materials,
                        MeshPush& push,
                        std::array<float, 4> tint,
                        std::uint32_t instance_count)
    {
        for (const gfx::assets::MeshSubmesh& submesh : mesh.submeshes)
        {
            const DrawnMaterial material = submesh.material < materials.size() ? materials[submesh.material] : DrawnMaterial{};
            for (std::size_t channel = 0; channel < 4; ++channel)
            {
                push.color[channel] = material.base_color[channel] * tint[channel];
            }
            push.texture = material.texture;
            commands.push_constants(push);
            commands.draw_indexed({.index_count = submesh.index_count, .instance_count = instance_count, .first_index = submesh.first_index});
            ++statistics.draws;
            statistics.triangles += std::uint64_t{submesh.index_count / 3} * instance_count;
        }
        ++statistics.meshes;
    }
};

MeshRenderer::MeshRenderer(gfx::Device& device,
                           gfx::Format color_format,
                           const gfx::assets::GraphicsGpuSink& sink,
                           std::uint32_t maximum_instances)
    : m_state{std::make_unique<State>(device, sink)}
{
    // One pipeline (culled from behind, reversed depth tested and written) and an anisotropic repeating sampler.
    State& state = *m_state;
    state.encode_srgb = gfx::format_properties(color_format).numeric_type != gfx::FormatNumericType::SRGB;
    state.vertex = device.create_shader_module(shaders::mesh_vert);
    state.fragment = device.create_shader_module(shaders::mesh_frag);
    const std::array formats{color_format};
    state.pipeline = device.create_graphics_pipeline(
        {.vertex_shader = state.vertex->handle(),
         .fragment_shader = state.fragment->handle(),
         .color_formats = formats,
         .depth_format = gfx::Format::D32_SFLOAT,
         .state = {.rasterization = {.cull_mode = gfx::CullMode::BACK},
                   .depth_stencil = {.depth_test = true, .depth_write = true, .depth_compare = gfx::CompareOperation::GREATER_OR_EQUAL},
                   .debug_name = "asset example meshes"}});
    const bool anisotropy = device.enabled(gfx::DeviceFeature::SAMPLER_ANISOTROPY);
    state.sampler = device.create_sampler({.maximum_anisotropy = anisotropy ? std::optional{8.0F} : std::nullopt,
                                           .debug_name = "asset example textures"});
    // The instances' records: a region per frame in flight, read by the vertex shader through the bindless table.
    state.instances = std::make_unique<gfx::TransientBufferAllocator>(device, std::uint64_t{maximum_instances} * sizeof(InstanceRecord), FRAMES_IN_FLIGHT,
                                                                      gfx::BufferUsage::STORAGE, gfx::MemoryLocation::HOST_UPLOAD,
                                                                      "asset example mesh instances");
}

MeshRenderer::~MeshRenderer() = default;

void
MeshRenderer::begin(const gfx::Matrix4& view_projection,
                    gfx::Vector3 light_direction)
{
    State& state = *m_state;
    state.view_projection = view_projection;
    state.light = gfx::normalized(light_direction);
    state.bound = false;
    state.frame_known = false;
    state.statistics = {};
}

void
MeshRenderer::begin(std::uint64_t gpu_frame,
                    const gfx::Matrix4& view_projection,
                    gfx::Vector3 light_direction)
{
    begin(view_projection, light_direction);
    m_state->instances->begin_frame(gpu_frame);
    m_state->frame_known = true;
}

void
MeshRenderer::draw(gfx::RenderingCommands& commands,
                   const gfx::assets::MeshAsset& mesh,
                   std::span<const DrawnMaterial> materials,
                   const gfx::Transform& pose,
                   float scale,
                   std::array<float, 4> tint)
{
    draw(commands, mesh, materials, pose, std::array{scale, scale, scale}, tint);
}

void
MeshRenderer::draw(gfx::RenderingCommands& commands,
                   const gfx::assets::MeshAsset& mesh,
                   std::span<const DrawnMaterial> materials,
                   const gfx::Transform& pose,
                   std::array<float, 3> scale,
                   std::array<float, 4> tint)
{
    // Skipped until both buffers are uploaded; the pipeline bound once a frame, the index buffer once a mesh.
    State& state = *m_state;
    if (!state.bind(commands, mesh))
    {
        return;
    }
    MeshPush push = state.push_for(mesh);
    push.model_view_projection = state.view_projection * gfx::Matrix4::from_transform(pose) * gfx::Matrix4::scaling({.x = scale[0], .y = scale[1], .z = scale[2]});
    push.orientation = {pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w};
    state.draw_submeshes(commands, mesh, materials, push, tint, 1);
}

void
MeshRenderer::draw_instances(gfx::RenderingCommands& commands,
                             const gfx::assets::MeshAsset& mesh,
                             std::span<const DrawnMaterial> materials,
                             std::span<const MeshInstance> instances)
{
    // The records into this frame's region, then each submesh drawn once for all of them.
    State& state = *m_state;
    if (!state.frame_known)
    {
        throw gfx::InvalidUsageError({.backend = std::nullopt,
                                      .operation = "MeshRenderer::draw_instances",
                                      .problem = "the frame was begun without its GPU frame",
                                      .suggestion = "call begin(gpu_frame, view_projection, ...) first"});
    }
    if (instances.empty() || !state.bind(commands, mesh))
    {
        return;
    }
    const gfx::TransientAllocation allocation = state.instances->allocate(instances.size_bytes() / sizeof(MeshInstance) * sizeof(InstanceRecord));
    std::span<InstanceRecord> records{reinterpret_cast<InstanceRecord*>(allocation.memory.data()), instances.size()};
    for (std::size_t index = 0; index < instances.size(); ++index)
    {
        const MeshInstance& instance = instances[index];
        records[index] = {.translation = {instance.pose.position.x, instance.pose.position.y, instance.pose.position.z, 0.0F},
                          .orientation = {instance.pose.orientation.x, instance.pose.orientation.y, instance.pose.orientation.z, instance.pose.orientation.w},
                          .scale = {instance.scale[0], instance.scale[1], instance.scale[2], 0.0F},
                          .tint = instance.tint};
    }
    MeshPush push = state.push_for(mesh);
    push.model_view_projection = state.view_projection;
    push.orientation = {std::bit_cast<float>(allocation.buffer_index.value()), std::bit_cast<float>(static_cast<std::uint32_t>(allocation.offset / 4)), 0.0F, 0.0F};
    push.flags |= INSTANCED_FLAG;
    state.draw_submeshes(commands, mesh, materials, push, {1.0F, 1.0F, 1.0F, 1.0F}, static_cast<std::uint32_t>(instances.size()));
    state.statistics.instances += static_cast<std::uint32_t>(instances.size());
}

auto
MeshRenderer::statistics() const noexcept -> MeshRendererStatistics
{
    return m_state->statistics;
}

namespace
{

/// line.vert's push constants.
struct LinePush
{
    gfx::Matrix4 view_projection{};
    std::uint32_t line_buffer = 0;
    std::uint32_t line_word = 0;
    std::uint32_t flags = 0; ///< Bit 0: the target is sRGB.
};

static_assert(sizeof(LineVertex) == 16, "line.vert reads four words per vertex");

} // namespace

struct LineRenderer::State
{
    std::unique_ptr<gfx::ShaderModule> vertex{};
    std::unique_ptr<gfx::ShaderModule> fragment{};
    std::unique_ptr<gfx::GraphicsPipeline> pipeline{};
    std::unique_ptr<gfx::TransientBufferAllocator> vertices{};
    std::uint32_t maximum_vertices = 0;
    std::uint32_t used_vertices = 0;
    bool srgb = false;
    gfx::Matrix4 view_projection{};
    LineRendererStatistics statistics{};
};

LineRenderer::LineRenderer(gfx::Device& device,
                           gfx::Format color_format,
                           std::uint32_t maximum_vertices)
    : m_state{std::make_unique<State>()}
{
    // Lines tested against the scene's reversed depth, not written; the vertices' region per frame in flight.
    State& state = *m_state;
    state.maximum_vertices = std::max(maximum_vertices, 2U);
    state.srgb = gfx::format_properties(color_format).numeric_type == gfx::FormatNumericType::SRGB;
    state.vertex = device.create_shader_module(shaders::line_vert);
    state.fragment = device.create_shader_module(shaders::line_frag);
    const std::array formats{color_format};
    state.pipeline = device.create_graphics_pipeline(
        {.vertex_shader = state.vertex->handle(),
         .fragment_shader = state.fragment->handle(),
         .color_formats = formats,
         .depth_format = gfx::Format::D32_SFLOAT,
         .state = {.topology = gfx::PrimitiveTopology::LINE_LIST,
                   .rasterization = {.cull_mode = gfx::CullMode::NONE},
                   .depth_stencil = {.depth_test = true, .depth_write = false, .depth_compare = gfx::CompareOperation::GREATER_OR_EQUAL},
                   .debug_name = "asset example debug lines"}});
    state.vertices = std::make_unique<gfx::TransientBufferAllocator>(device, std::uint64_t{state.maximum_vertices} * sizeof(LineVertex), FRAMES_IN_FLIGHT,
                                                                     gfx::BufferUsage::STORAGE, gfx::MemoryLocation::HOST_UPLOAD,
                                                                     "asset example debug lines");
}

LineRenderer::~LineRenderer() = default;

void
LineRenderer::begin(std::uint64_t gpu_frame,
                    const gfx::Matrix4& view_projection)
{
    State& state = *m_state;
    state.vertices->begin_frame(gpu_frame);
    state.view_projection = view_projection;
    state.used_vertices = 0;
    state.statistics = {};
}

void
LineRenderer::draw(gfx::RenderingCommands& commands,
                   std::span<const LineVertex> vertices)
{
    // Whole segments that fit in what is left of the frame's region, copied there, then one draw.
    State& state = *m_state;
    const auto room = static_cast<std::size_t>(state.maximum_vertices - state.used_vertices) / 2 * 2;
    const std::size_t drawn = std::min(vertices.size() / 2 * 2, room);
    state.statistics.skipped += static_cast<std::uint32_t>((vertices.size() / 2 * 2 - drawn) / 2);
    if (drawn == 0)
    {
        return;
    }
    const gfx::TransientAllocation allocation = state.vertices->allocate(drawn * sizeof(LineVertex), sizeof(LineVertex));
    std::memcpy(allocation.memory.data(), vertices.data(), drawn * sizeof(LineVertex));
    state.used_vertices += static_cast<std::uint32_t>(drawn);
    commands.bind_pipeline(state.pipeline->handle());
    commands.push_constants(LinePush{.view_projection = state.view_projection,
                                     .line_buffer = allocation.buffer_index.value(),
                                     .line_word = static_cast<std::uint32_t>(allocation.offset / 4),
                                     .flags = state.srgb ? 1U : 0U});
    commands.draw({.vertex_count = static_cast<std::uint32_t>(drawn)});
    state.statistics.lines += static_cast<std::uint32_t>(drawn / 2);
    ++state.statistics.draws;
}

auto
LineRenderer::statistics() const noexcept -> LineRendererStatistics
{
    return m_state->statistics;
}

} // namespace asset_examples
