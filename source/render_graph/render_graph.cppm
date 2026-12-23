/// @file render_graph.cppm
/// @brief The render graph (`import gfx.render_graph;`): a frame declared as passes and the resources they access,
///        compiled into an order, queues, barriers, lifetimes and shared memory, then executed.
///
/// It depends on the core and graphics libraries only (docs/render-design.md §A). A frame:
/// @code
/// gfx::render_graph::RenderGraph graph{device, {.frames_in_flight = 2, .reference_extent = {1920, 1080, 1}}};
/// graph.begin_frame(frame);
/// const auto backbuffer = graph.import_texture(swapchain_image);
/// gfx::render_graph::GraphTexture color{};
/// graph.add_raster_pass("scene",
///     [&](gfx::render_graph::PassBuilder& pass)
///     {
///         color = pass.create_texture({.format = gfx::Format::R16G16B16A16_SFLOAT, .debug_name = "scene color"});
///         color = pass.color_attachment(color, 0, gfx::render_graph::Load::clear({0, 0, 0, 1}));
///     },
///     [](gfx::render_graph::PassContext& context, gfx::RenderingCommands& commands) { ... });
/// graph.compile();   // throws RenderGraphError listing every problem; cached while the topology does not change
/// @endcode
export module gfx.render_graph;

export import gfx.render_graph.enums;
export import gfx.render_graph.handles;
export import gfx.render_graph.errors;
export import :descriptions;
export import :plan;
export import :graph;
