/// @file water_renderer.cppm
/// @brief Draws a water of a GPU physics world (gfx.physics.gpu_xpbd) from what it shows after each step: its surface tile by
///        tile, the water that falls over weirs and drops, a debug heatmap over its cells, and the debug lines made on the GPU.
///
/// The shaders read the water's own buffers through `gfx/physics/water.glsl`: nothing is copied. It draws inside the scene's
/// pass, after the solids (SceneView::draw_more).
export module physics_sandbox.water_renderer;

import std;
export import gfx;
export import gfx.physics;
export import gfx.physics.gpu_xpbd;

export namespace physics_sandbox
{

/// The scene's pass the water is drawn in.
struct WaterRendererDescription
{
    gfx::Format color_format = gfx::Format::B8G8R8A8_SRGB; ///< Of its color attachment.
    gfx::Format depth_format = gfx::Format::D32_SFLOAT;    ///< Of its depth (reversed: nearer is greater).
    gfx::SampleCount samples = gfx::SampleCount::FOUR;
};

/// How a frame sees the water.
struct WaterView
{
    gfx::Matrix4 view_projection{};                                  ///< World space to clip space.
    gfx::Vector3 eye{};                                              ///< The camera.
    gfx::Vector3 light_direction{.x = 0.35F, .y = 0.85F, .z = 0.4F}; ///< Toward the light (any length but 0).
    float light_strength = 0.85F;
    float seconds = 0.0F;                                            ///< For the foam that drifts.
    float relief = 1.0F;                                             ///< How many times steeper the surface is shaded than it is.
    bool surface = true;                                             ///< Whether the surface is drawn (the heatmap lies on it),
    bool curtains = true;                                            ///< and the falling water.
};

/// Draws waters; used on one thread.
class WaterRenderer
{
public:
    /// @param device The device of the water's world (outlives the renderer).
    WaterRenderer(gfx::Device& device,
                  const WaterRendererDescription& description);
    ~WaterRenderer();

    WaterRenderer(const WaterRenderer&) = delete;
    auto operator=(const WaterRenderer&) -> WaterRenderer& = delete;

    /// @brief Draws what a water shows (Water::render_data(), Water::debug_data() of the same step) into a pass. The
    ///        submission waits for the world's step signal (GpuWorldServices::step_signal()); the world waits for it before the
    ///        step after next (GpuWorldServices::wait_before_next_step()).
    void draw(gfx::RenderingCommands& commands,
              const gfx::physics::gpu_xpbd::WaterRenderData& shown,
              const gfx::physics::gpu_xpbd::WaterDebugData& debug,
              const WaterView& view);

private:
    struct State;
    std::unique_ptr<State> m_state{};
};

} // namespace physics_sandbox
