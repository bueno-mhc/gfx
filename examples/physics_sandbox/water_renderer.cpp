// The water's pipelines and draws (water_renderer.cppm).
module physics_sandbox.water_renderer;

import std;
import gfx;
import gfx.physics;
import gfx.physics.gpu_xpbd;
import physics_sandbox.shaders;

namespace physics_sandbox
{

namespace physics = gfx::physics;
namespace gpu = gfx::physics::gpu_xpbd;

namespace
{

/// The push constants of every pass (water_push.glsl).
struct WaterPush
{
    std::array<float, 16> view_projection{};
    std::array<float, 4> eye{};   ///< And the seconds.
    std::array<float, 4> light{}; ///< And its strength.
    std::uint32_t tiles = 0;
    std::uint32_t vertices = 0;
    std::uint32_t heat = 0;
    std::uint32_t flags = 0;
    float heat_minimum = 0.0F;
    float heat_maximum = 1.0F;
    float heat_share = 0.0F;
    float relief = 1.0F;
};
static_assert(sizeof(WaterPush) == 128, "push constants every device has room for");

constexpr std::uint32_t TARGET_SRGB = 1U;
constexpr std::uint32_t SHOWS_HEAT = 2U;

/// How a heatmap is colored (HEAT_* in water_push.glsl).
enum class HeatColors : std::uint32_t
{
    SCALE = 0,
    LEVELS = 1,
    CLASSES = 2,
    WET = 3,
    FAULT = 4,
    BOTH = 5,
};

auto
colors_of(gfx::water::WaterDebugView heatmap) noexcept -> HeatColors
{
    switch (heatmap)
    {
        case gfx::water::WaterDebugView::LOD_LEVELS:
            return HeatColors::LEVELS;
        case gfx::water::WaterDebugView::OBSTACLE_FLAGS:
            return HeatColors::CLASSES;
        case gfx::water::WaterDebugView::WET_DRY:
            return HeatColors::WET;
        case gfx::water::WaterDebugView::NAN_OVERLAY:
            return HeatColors::FAULT;
        case gfx::water::WaterDebugView::RIPPLES:
            return HeatColors::BOTH;
        default:
            return HeatColors::SCALE;
    }
}

} // namespace

struct WaterRenderer::State
{
    bool srgb = false;
    std::unique_ptr<gfx::Buffer> indices{};
    std::vector<std::unique_ptr<gfx::ShaderModule>> modules{};
    std::unique_ptr<gfx::GraphicsPipeline> surface{};
    std::unique_ptr<gfx::GraphicsPipeline> curtains{};
    std::unique_ptr<gfx::GraphicsPipeline> lines{};
};

WaterRenderer::WaterRenderer(gfx::Device& device,
                             const WaterRendererDescription& description)
    : m_state{std::make_unique<State>()}
{
    State& state = *m_state;
    state.srgb = gfx::format_properties(description.color_format).numeric_type == gfx::FormatNumericType::SRGB;

    // The grid of a tile, the same for all.
    static constexpr auto INDICES = gfx::water::water_grid_indices();
    state.indices = device.create_buffer({.size = sizeof(INDICES),
                                          .usage = gfx::BufferUsage::INDEX,
                                          .location = gfx::MemoryLocation::HOST_UPLOAD,
                                          .bindless = false,
                                          .debug_name = "water grid"});
    std::memcpy(state.indices->mapped_memory().data(), INDICES.data(), sizeof(INDICES));
    state.indices->flush_mapped_range();

    // Over the solids, seen through: depth tested, not written.
    const auto module = [&device, &state](const gfx::ShaderModuleDescription& shader) {
        state.modules.push_back(device.create_shader_module(shader));
        return state.modules.back()->handle();
    };
    const std::array formats{description.color_format};
    const std::array blending{gfx::ColorBlendAttachment{.blend = true,
                                                        .source_color_factor = gfx::BlendFactor::SOURCE_ALPHA,
                                                        .destination_color_factor = gfx::BlendFactor::ONE_MINUS_SOURCE_ALPHA,
                                                        .source_alpha_factor = gfx::BlendFactor::ONE,
                                                        .destination_alpha_factor = gfx::BlendFactor::ONE_MINUS_SOURCE_ALPHA}};
    const auto pipeline = [&](gfx::ShaderModuleHandle vertex, gfx::ShaderModuleHandle fragment, gfx::PrimitiveTopology topology, const char* name) {
        return device.create_graphics_pipeline({.vertex_shader = vertex,
                                                .fragment_shader = fragment,
                                                .color_formats = formats,
                                                .depth_format = description.depth_format,
                                                .samples = description.samples,
                                                .state = {.topology = topology,
                                                          .rasterization = {.cull_mode = gfx::CullMode::NONE},
                                                          .depth_stencil = {.depth_test = true, .depth_write = false, .depth_compare = gfx::CompareOperation::GREATER_OR_EQUAL},
                                                          .color_blend = blending,
                                                          .debug_name = name}});
    };
    state.surface = pipeline(module(shaders::water_vert), module(shaders::water_frag), gfx::PrimitiveTopology::TRIANGLE_LIST, "water surface");
    state.curtains = pipeline(module(shaders::water_curtain_vert), module(shaders::water_curtain_frag), gfx::PrimitiveTopology::TRIANGLE_LIST, "water curtains");
    state.lines = pipeline(module(shaders::water_line_vert), module(shaders::line_frag), gfx::PrimitiveTopology::LINE_LIST, "water lines");
}

WaterRenderer::~WaterRenderer() = default;

void
WaterRenderer::draw(gfx::RenderingCommands& commands,
                    const gfx::water::WaterRenderData& shown,
                    const gfx::water::WaterDebugData& debug,
                    const WaterView& view)
{
    const State& state = *m_state;
    const gfx::Vector3 light = gfx::normalized(view.light_direction);
    WaterPush push{.view_projection = std::bit_cast<std::array<float, 16>>(view.view_projection),
                   .eye = {view.eye.x, view.eye.y, view.eye.z, view.seconds},
                   .light = {light.x, light.y, light.z, view.light_strength},
                   .flags = state.srgb ? TARGET_SRGB : 0U,
                   .relief = view.relief};
    if (view.curtains && shown.curtain_arguments.buffer.is_valid() && debug.heatmap == gfx::water::WaterDebugView::NONE)
    {
        commands.bind_pipeline(state.curtains->handle());
        push.tiles = shown.curtains.index;
        commands.push_constants(push);
        commands.draw_indirect({.buffer = shown.curtain_arguments.buffer, .draw_count = 1});
    }
    if (view.surface && shown.tile_count > 0)
    {
        commands.bind_pipeline(state.surface->handle());
        commands.bind_index_buffer(state.indices->handle(), 0, gfx::IndexType::UNSIGNED_INTEGER_16);
        WaterPush surface = push;
        surface.tiles = shown.tiles.index;
        surface.vertices = shown.vertices.index;
        if (debug.heatmap != gfx::water::WaterDebugView::NONE && debug.heat.buffer.is_valid())
        {
            surface.heat = debug.heat.index;
            surface.heat_minimum = debug.heat_minimum;
            surface.heat_maximum = debug.heat_maximum;
            surface.heat_share = 0.15F;
            surface.flags |= SHOWS_HEAT | std::to_underlying(colors_of(debug.heatmap)) << 8U;
        }
        commands.push_constants(surface);
        commands.draw_indexed({.index_count = static_cast<std::uint32_t>(gfx::water::water_grid_indices().size()), .instance_count = shown.tile_count});
    }
    if (debug.line_vertices > 0)
    {
        commands.bind_pipeline(state.lines->handle());
        push.tiles = debug.lines.index;
        commands.push_constants(push);
        commands.draw({.vertex_count = debug.line_vertices});
    }
}

} // namespace physics_sandbox
