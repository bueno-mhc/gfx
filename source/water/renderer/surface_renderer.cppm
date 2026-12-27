/// @file surface_renderer.cppm
/// @brief WaterRenderer (exported by gfx.water.renderer): a water's surface, falling water, debug heatmap and lines, drawn from the
///        water's own buffers, which its shaders read through `gfx/water/water.glsl`: nothing is copied.
export module gfx.water.renderer:surface;

import std;
import gfx.core.math;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.water;

export namespace gfx::water
{

/// @brief The pass a water is drawn in.
struct WaterRendererDescription
{
    Format color_format = Format::B8G8R8A8_SRGB; ///< Of its color attachment.
    Format depth_format = Format::D32_SFLOAT;    ///< Of its depth (reversed: nearer is greater).
    SampleCount samples = SampleCount::FOUR;
};

/// @brief How a frame sees a water.
struct WaterView
{
    Matrix4 view_projection{};                                  ///< World space to clip space.
    Vector3 eye{};                                              ///< The camera.
    Vector3 light_direction{.x = 0.35F, .y = 0.85F, .z = 0.4F}; ///< Toward the light (any length but 0).
    float light_strength = 0.85F;
    float seconds = 0.0F; ///< For the foam that drifts.
    float relief = 1.0F;  ///< How many times steeper the surface is shaded than it is.
    bool surface = true;  ///< Whether the surface is drawn (the heatmap lies on it),
    bool curtains = true; ///< and the falling water.
};

/// @brief Draws waters from what they show after each step, inside a pass of the application, after its solids: the surface tile by
///        tile, the water that falls over weirs and drops, a debug heatmap over the cells, the debug lines made on the GPU. One
///        renderer draws any number of waters; it is used on one thread.
class WaterRenderer final
{
public:
    /// @param device The device of the waters (it outlives the renderer).
    WaterRenderer(Device& device,
                  const WaterRendererDescription& description);
    ~WaterRenderer();

    WaterRenderer(const WaterRenderer&) = delete;
    WaterRenderer(WaterRenderer&&) = delete;
    auto operator=(const WaterRenderer&) -> WaterRenderer& = delete;
    auto operator=(WaterRenderer&&) -> WaterRenderer& = delete;

    /// @brief Draws what a water shows (Water::render_data(), Water::debug_data() of the same step) into a pass. The submission waits
    ///        for the signal of the step that made it, and what steps the water waits for the submission before the step after next
    ///        (WaterSimulation::step_signal() and wait_before_next_step(), or those of physics::gpu_xpbd::GpuWorldServices).
    void draw(RenderingCommands& commands,
              const WaterRenderData& shown,
              const WaterDebugData& debug,
              const WaterView& view);

private:
    struct State;
    std::unique_ptr<State> m_state{};
};

} // namespace gfx::water
