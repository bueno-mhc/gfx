// WaterRenderer: its pipelines and draws.
module gfx.water.renderer;

import std;
import gfx.core.math;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.water;
import gfx.water.renderer.shaders;
import :surface;

namespace gfx::water
{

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

/// How the heatmap of a debug view is colored.
[[nodiscard]] auto
colors_of(WaterDebugView heatmap) noexcept -> WaterHeatColors
{
    switch (heatmap)
    {
        case WaterDebugView::LOD_LEVELS:
            return WaterHeatColors::LEVELS;
        case WaterDebugView::OBSTACLE_FLAGS:
            return WaterHeatColors::CLASSES;
        case WaterDebugView::WET_DRY:
            return WaterHeatColors::WET;
        case WaterDebugView::NAN_OVERLAY:
            return WaterHeatColors::FAULT;
        case WaterDebugView::RIPPLES:
            return WaterHeatColors::BOTH;
        default:
            return WaterHeatColors::SCALE;
    }
}

} // namespace

struct WaterRenderer::State
{
    bool srgb = false;
    std::unique_ptr<Buffer> indices{};
    std::vector<std::unique_ptr<ShaderModule>> modules{};
    std::unique_ptr<GraphicsPipeline> surface{};
    std::unique_ptr<GraphicsPipeline> curtains{};
    std::unique_ptr<GraphicsPipeline> lines{};
};

WaterRenderer::WaterRenderer(Device& device,
                             const WaterRendererDescription& description)
    : m_state{std::make_unique<State>()}
{
    State& state = *m_state;
    state.srgb = format_properties(description.color_format).numeric_type == FormatNumericType::SRGB;

    // The grid of a tile, the same for all.
    static constexpr auto INDICES = water_grid_indices();
    state.indices = device.create_buffer({.size = sizeof(INDICES),
                                          .usage = BufferUsage::INDEX,
                                          .location = MemoryLocation::HOST_UPLOAD,
                                          .bindless = false,
                                          .debug_name = "water grid"});
    std::memcpy(state.indices->mapped_memory().data(), INDICES.data(), sizeof(INDICES));
    state.indices->flush_mapped_range();

    // Over the solids, seen through: depth tested, not written.
    const auto module = [&device, &state](const ShaderModuleDescription& shader) {
        state.modules.push_back(device.create_shader_module(shader));
        return state.modules.back()->handle();
    };
    const std::array formats{description.color_format};
    const std::array blending{ColorBlendAttachment{.blend = true,
                                                   .source_color_factor = BlendFactor::SOURCE_ALPHA,
                                                   .destination_color_factor = BlendFactor::ONE_MINUS_SOURCE_ALPHA,
                                                   .source_alpha_factor = BlendFactor::ONE,
                                                   .destination_alpha_factor = BlendFactor::ONE_MINUS_SOURCE_ALPHA}};
    const auto pipeline = [&](ShaderModuleHandle vertex, ShaderModuleHandle fragment, PrimitiveTopology topology, const char* name) {
        return device.create_graphics_pipeline({.vertex_shader = vertex,
                                                .fragment_shader = fragment,
                                                .color_formats = formats,
                                                .depth_format = description.depth_format,
                                                .samples = description.samples,
                                                .state = {.topology = topology,
                                                          .rasterization = {.cull_mode = CullMode::NONE},
                                                          .depth_stencil = {.depth_test = true, .depth_write = false, .depth_compare = CompareOperation::GREATER_OR_EQUAL},
                                                          .color_blend = blending,
                                                          .debug_name = name}});
    };
    state.surface = pipeline(module(drawing_shaders::water_surface_vert), module(drawing_shaders::water_surface_frag), PrimitiveTopology::TRIANGLE_LIST, "water surface");
    state.curtains = pipeline(module(drawing_shaders::water_curtain_vert), module(drawing_shaders::water_curtain_frag), PrimitiveTopology::TRIANGLE_LIST, "water curtains");
    state.lines = pipeline(module(drawing_shaders::water_line_vert), module(drawing_shaders::water_line_frag), PrimitiveTopology::LINE_LIST, "water lines");
}

WaterRenderer::~WaterRenderer() = default;

void
WaterRenderer::draw(RenderingCommands& commands,
                    const WaterRenderData& shown,
                    const WaterDebugData& debug,
                    const WaterView& view)
{
    const State& state = *m_state;
    const Vector3 light = normalized(view.light_direction);
    WaterPush push{.view_projection = std::bit_cast<std::array<float, 16>>(view.view_projection),
                   .eye = {view.eye.x, view.eye.y, view.eye.z, view.seconds},
                   .light = {light.x, light.y, light.z, view.light_strength},
                   .flags = state.srgb ? TARGET_SRGB : 0U,
                   .relief = view.relief};
    if (view.curtains && shown.curtain_arguments.buffer.is_valid() && debug.heatmap == WaterDebugView::NONE)
    {
        commands.bind_pipeline(state.curtains->handle());
        push.tiles = shown.curtains.index;
        commands.push_constants(push);
        commands.draw_indirect({.buffer = shown.curtain_arguments.buffer, .draw_count = 1});
    }
    if (view.surface && shown.tile_count > 0)
    {
        commands.bind_pipeline(state.surface->handle());
        commands.bind_index_buffer(state.indices->handle(), 0, IndexType::UNSIGNED_INTEGER_16);
        WaterPush surface = push;
        surface.tiles = shown.tiles.index;
        surface.vertices = shown.vertices.index;
        if (debug.heatmap != WaterDebugView::NONE && debug.heat.buffer.is_valid())
        {
            surface.heat = debug.heat.index;
            surface.heat_minimum = debug.heat_minimum;
            surface.heat_maximum = debug.heat_maximum;
            surface.heat_share = 0.15F;
            surface.flags |= SHOWS_HEAT | std::to_underlying(colors_of(debug.heatmap)) << 8U;
        }
        commands.push_constants(surface);
        commands.draw_indexed({.index_count = static_cast<std::uint32_t>(water_grid_indices().size()), .instance_count = shown.tile_count});
    }
    if (debug.line_vertices > 0)
    {
        commands.bind_pipeline(state.lines->handle());
        push.tiles = debug.lines.index;
        commands.push_constants(push);
        commands.draw({.vertex_count = debug.line_vertices});
    }
}

} // namespace gfx::water
