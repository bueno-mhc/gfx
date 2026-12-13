/// @file mesh_renderer.cpp
/// @brief The asset examples' mesh renderer: one pipeline, a push-constant block per submesh.
module asset_examples.mesh_renderer;

import std;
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
    MeshRendererStatistics statistics{};
};

MeshRenderer::MeshRenderer(gfx::Device& device,
                           gfx::Format color_format,
                           const gfx::assets::GraphicsGpuSink& sink)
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
    state.statistics = {};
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
    gfx::Buffer* indices = mesh.index_buffer.is_valid() ? state.sink.buffer(mesh.index_buffer) : nullptr;
    if (!mesh.vertex_buffer.is_valid() || indices == nullptr || mesh.submeshes.empty())
    {
        ++state.statistics.skipped;
        return;
    }
    if (!state.bound)
    {
        commands.bind_pipeline(state.pipeline->handle());
        state.bound = true;
    }
    commands.bind_index_buffer(indices->handle(), 0,
                               mesh.index_bytes == 2 ? gfx::IndexType::UNSIGNED_INTEGER_16 : gfx::IndexType::UNSIGNED_INTEGER_32);
    MeshPush push{.model_view_projection = state.view_projection * gfx::Matrix4::from_transform(pose) *
                                           gfx::Matrix4::scaling({.x = scale[0], .y = scale[1], .z = scale[2]}),
                  .orientation = {pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w},
                  .light = {state.light.x, state.light.y, state.light.z, 0.0F},
                  .vertex_buffer = state.sink.shader_index(mesh.vertex_buffer),
                  .layout_word = layout_word(mesh.attributes),
                  .flags = state.sampler->bindless_index().value() | (state.encode_srgb ? 0x10000U : 0U)};
    for (const gfx::assets::MeshSubmesh& submesh : mesh.submeshes)
    {
        const DrawnMaterial material = submesh.material < materials.size() ? materials[submesh.material] : DrawnMaterial{};
        for (std::size_t channel = 0; channel < 4; ++channel)
        {
            push.color[channel] = material.base_color[channel] * tint[channel];
        }
        push.texture = material.texture;
        commands.push_constants(push);
        commands.draw_indexed({.index_count = submesh.index_count, .first_index = submesh.first_index});
        ++state.statistics.draws;
        state.statistics.triangles += submesh.index_count / 3;
    }
    ++state.statistics.meshes;
}

auto
MeshRenderer::statistics() const noexcept -> MeshRendererStatistics
{
    return m_state->statistics;
}

} // namespace asset_examples
