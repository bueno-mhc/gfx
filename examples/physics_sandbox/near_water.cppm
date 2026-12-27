/// @file near_water.cppm
/// @brief Draws a water of a GPU physics world finely where the player is: a window around them whose surface has a texel every few
///        centimeters, on a mesh the GPU tessellates by its size on the screen, over the simulation's own cells, however large;
///        and the rest of the water from the simulation's tiles, in the same look.
///
/// Each frame, before the scene's pass (prepare()): the simulation's surface around the player is drawn from above into an image, a
/// texel per finest cell's corner; it goes on under the ground beside it, so that the shore is where the drawn ground cuts it; a
/// pass smooths it through its corners onto the window's texels; and, when asked, ripples run over it: a second, small simulation
/// of the window alone, of what shallow water does not have, waves whose speed depends on their length, started by the bodies that
/// move in the water. It only shows: the bodies feel the physics world's water. Then the light those waves gather on the bed.
/// Over the finished solids (draw(), SceneView::draw_over): the tessellated window, the tiles beyond it, refracting and mirroring
/// what is drawn there, and the sky.
export module physics_sandbox.near_water;

import std;
export import gfx;
export import gfx.physics;
export import gfx.physics.gpu_xpbd;
export import physics_sandbox.renderer;
export import physics_sandbox.scene;

export namespace physics_sandbox
{

/// What the near water is made for.
struct NearWaterDescription
{
    gfx::Format color_format = gfx::Format::B8G8R8A8_SRGB; ///< Of the scene's color,
    gfx::Format depth_format = gfx::Format::D32_SFLOAT;    ///< of its depth (reversed, infinitely far),
    gfx::SampleCount samples = gfx::SampleCount::FOUR;     ///< and its samples a pixel.
    std::uint32_t frames_in_flight = 2;
    gfx::physics::gpu_xpbd::WaterDomain domain{};          ///< The water's,
    float cell_size = 0.25F;                               ///< and its finest cell, in m.
    std::uint32_t texels = 512;                            ///< Of a side of the window (a multiple of 16),
    float texel_size = 0.03125F;                           ///< each so many meters (a whole share of the cell): 16 m by default.
};

/// Its triangles, shown as lines to see what is drawn and how the GPU cuts it.
enum class NearMesh : std::uint8_t
{
    HIDDEN,
    DRAWN,     ///< Over the water: the window's, colored by how finely they are cut, and the simulation's tiles beyond it.
    ALONE,     ///< The same without the water.
    SIMULATED, ///< Over the water: the simulation's cells, two triangles each, inside the window too.
};

/// How it looks, and what it costs.
struct NearWaterSettings
{
    bool window = true;           ///< Whether the window is drawn (off: the simulation's tiles only, in the same look).
    bool ripples = true;          ///< Whether the window has ripples of its own.
    bool caustics = true;         ///< The light the waves gather on the bed.
    bool spray = true;            ///< The drops thrown up by what hits the water.
    bool mirrors = true;          ///< Solids mirrored (searched on the screen; off: the sky only).
    float wind = 1.0F;            ///< How steep the wind's small waves are (1: a light breeze, 0: none).
    float ripple_height = 1.0F;   ///< Scales the ripples shown.
    float foam = 1.0F;            ///< And the foam.
    float relief = 1.0F;          ///< How many times steeper the surface is shaded than it is.
    NearMesh mesh = NearMesh::HIDDEN;
    bool hold_cutting = false;    ///< Keeps the window cut for the view it was last cut for, to look at the cut from elsewhere.
    float triangle_pixels = 10.0F; ///< The length on the screen the tessellation gives a triangle's edge (6 looks the same, 16 hardly less),
    float sides_a_meter = 16.0F;   ///< but at least this many edges a meter within a meter of the player, half as many each time the
                                   ///< distance to them doubles, down to the simulation's cells (0: by the screen alone; 32: 12 % more to draw).

    bool operator==(const NearWaterSettings&) const = default;
};

/// What a frame sees.
struct NearWaterView
{
    gfx::Matrix4 view_projection{};                                  ///< World to clip space (reversed depth, infinitely far),
    gfx::Matrix4 inverse_view_projection{};                          ///< and back.
    gfx::Vector3 eye{};                                              ///< The camera,
    gfx::Vector3 forward{.z = -1.0F};                                ///< and the way it looks.
    float near_plane = 0.1F;                                         ///< Its near plane's distance.
    float pixels_per_meter = 900.0F;                                 ///< The pixels of a meter seen from a meter.
    gfx::Vector3 player{};                                           ///< What the window is around.
    gfx::Vector3 light_direction{.x = 0.35F, .y = 0.85F, .z = 0.4F}; ///< Toward the light (any length but 0).
    float light_strength = 0.85F;
    std::array<float, 3> background{0.42F, 0.58F, 0.74F};            ///< The sky at the horizon (linear).
    double seconds = 0.0;                                            ///< The time of the frame,
    double advanced = 0.0;                                           ///< and since the last one (0: paused).
    std::span<const gfx::physics::gpu_xpbd::WaterBodyState> bodies{}; ///< The bodies in the water (Water::bodies()): drops fly where they
                                                                     ///< hit it and run through it.
};

/// What the last frame made.
struct NearWaterStatistics
{
    std::uint32_t patches = 0;      ///< Patches of the window (those off the screen are dropped on the GPU).
    std::uint32_t ripple_steps = 0; ///< Steps of the ripples,
    std::uint32_t bodies = 0;       ///< and the pieces of bodies that press on them.
    std::uint32_t splashes = 0;     ///< Splashes whose drops still fly.
    std::uint32_t base_texels = 0;  ///< Of a side of the images of the simulation's surface.
};

/// Draws a water finely around the player; used on one thread.
class NearWater
{
public:
    /// @param device The device of the water's world (outlives it).
    /// @throws gfx::BackendCapabilityError if the device has no tessellation shaders.
    NearWater(gfx::Device& device,
              const NearWaterDescription& description);
    ~NearWater();

    NearWater(const NearWater&) = delete;
    auto operator=(const NearWater&) -> NearWater& = delete;

    /// @brief Records the passes before the scene's, for what the water shows (Water::render_data() of the last completed step)
    ///        and the bodies of @p scene. The submission waits for the world's step signal, the world for it (WaterRenderData).
    /// @param frame The frame's number (FrameTimeline::begin_frame()).
    /// @param timer When not null, times the passes ("near: ...").
    void prepare(gfx::GraphicsRecorder& recorder,
                 std::uint64_t frame,
                 const gfx::physics::gpu_xpbd::WaterRenderData& shown,
                 const Scene& scene,
                 const NearWaterView& view,
                 const NearWaterSettings& settings,
                 gfx::GpuProfiler* timer = nullptr);

    /// @brief Draws the sky, the window and the tiles beyond it over the finished solids (SceneView::draw_over), after prepare().
    void draw(gfx::RenderingCommands& commands,
              const SceneBehind& behind);

    /// @brief Draws only the lines of NearWaterSettings::mesh, over a water another renderer drew in a pass of the same formats, after
    ///        prepare() with NearWaterSettings::window off.
    /// @param extent The target's size.
    void draw_mesh(gfx::RenderingCommands& commands,
                   gfx::Extent extent);

    [[nodiscard]] auto statistics() const noexcept -> const NearWaterStatistics&;

private:
    struct State;
    std::unique_ptr<State> m_state{};
};

} // namespace physics_sandbox
