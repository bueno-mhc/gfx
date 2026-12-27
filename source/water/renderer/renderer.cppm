/// @file renderer.cppm
/// @brief `import gfx.water.renderer;`: drawing waters (gfx.water) with the graphics library, whatever steps them and whatever
///        renderer draws the rest of the scene.
///
/// - WaterRenderer draws what a water shows as it is: its surface, falling water, debug heatmap and lines, inside a pass of the
///   application.
/// - NearWater draws a water finely around a player: a tessellated window with ripples, caustics, spray, refraction and mirrors, and the
///   rest of the water in the same look, over the application's finished solids.
///
/// Both read the water's own buffers (Water::set_rendering(), Water::render_data()): no copy, and nothing of the simulation changes.
/// @code
/// water::WaterRenderer renderer{device, {.color_format = swapchain_format, .depth_format = Format::D32_SFLOAT}};
/// water->set_rendering(true);
/// simulation.step(1.0F / 60.0F);
/// // in the scene's pass, after the solids; its submission waits for simulation.step_signal():
/// renderer.draw(pass, water->render_data(), water->debug_data(), {.view_projection = view_projection, .eye = eye, .seconds = time});
/// @endcode
export module gfx.water.renderer;

export import gfx.water;
export import :surface;
export import :near_water;
