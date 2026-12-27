// The GPU backend's internal partition of what a water shows (docs/water-design.md A9 to A11): the render data, the debug
// views and the answers to queries, made at a step's end by passes that read the water and write buffers of their own. A
// water without any of them records none of their passes and holds none of their buffers.
//
// What a renderer reads is kept twice: a step writes the copy the last one did not, and what it wrote is shown once it
// completed. The application's calls and begin_step(), complete_step() run with the water's mutex held; the rest on the
// world's stepping thread.
module gfx.water:views;

import std;
import gfx.core.math;
import gfx.enums;
import gfx.interface;
import gfx.profiler.graphics;
import gfx.water.enums;
import gfx.physics.handles;
import gfx.physics.primitives;
import gfx.physics.debug_draw;
import gfx.physics.gpu_common;
import :water;

namespace gfx::water
{

/// A tile as the debug lines show it.
struct WaterViewTile
{
    std::uint32_t level = 0;
    WaterPoint minimum{};
    WaterPoint maximum{};
    float height = 0.0F;                 ///< Of its lines: the surface's middle, or the bed's where it is dry.
    float surface_minimum = 0.0F;        ///< Of its water (none: the lowest above the highest).
    float surface_maximum = 0.0F;
    bool wet = false;
    bool shoreline = false;              ///< It holds the edge of the water.
    bool expected = false;               ///< A flood may come there: it is kept though dry.
    bool still = false;                  ///< It is not simulated until something comes.
    std::array<std::uint8_t, 4> coarser{}; ///< By side: bit h: a coarser tile lies beyond its half h.
};

/// What the CPU knows of a step (the debug lines' input).
struct WaterViewScene
{
    std::span<const WaterViewTile> tiles{};
    std::span<const WaterBodyState> bodies{};
    std::span<const WaterRegionDescription> regions{};
    std::span<const WaterBoundaryDescription> boundaries{};
    float influence = 0.0F;              ///< Meters around a body in which its tiles are refined.
    float step_seconds = 0.0F;
    float gravity = 0.0F;                ///< Downward, positive.
    float density = WATER_DENSITY;       ///< The water's.
    std::function<std::uint32_t(WaterPoint)> tile_at{}; ///< The tile a place is in, in `tiles` (none: past their end).
};

/// A box of something in or over the water.
struct WaterViewBox
{
    Vector3 minimum{};
    Vector3 maximum{};
    bool moving = false;                 ///< A dynamic body's way (else an obstacle).
};

/// Where a body was as the step began.
struct WaterViewBody
{
    physics::RigidBodyHandle body{};
    Vector3 center{};
    Quaternion orientation{};
    Vector3 velocity{};
    physics::Aabb bounds{};           ///< About its center of mass, in its frame.
    float volume = 0.0F;
};

/// What the views' passes read of a step.
struct WaterViewInputs
{
    std::uint32_t parameters = 0;        ///< Bindless indices: the water's parameters,
    std::uint32_t state = 0;             ///< its state as the step left it,
    std::uint32_t last_read = 0;         ///< as the last update read it,
    std::uint32_t active_tiles = 0;      ///< and the active slots.
    std::uint32_t tile_count = 0;
    std::uint32_t seam_edges = 0;        ///< Edges of tiles beside coarser ones.
    float maximum_speed = 0.0F;          ///< Of the last completed step.
    float update_seconds = 0.0F;
};

/// Where the seams' check writes (the water's own pass: water_seams.comp).
struct WaterSeamCheck
{
    std::uint32_t lines = 0;             ///< Bindless indices: the debug lines,
    std::uint32_t results = 0;           ///< and the views' figures.
    std::uint32_t first_vertex = 0;
};

/// What a water shows.
class WaterViews
{
public:
    WaterViews(Device& device,
               const WaterDescription& description);

    WaterViews(const WaterViews&) = delete;
    auto operator=(const WaterViews&) -> WaterViews& = delete;

    // ------------------------------------------------------------------------------------------------ the application's side

    void set_rendering(bool enabled) noexcept;
    void set_debug_enabled(bool enabled) noexcept;
    void set_debug_view(WaterDebugView views,
                        bool shown) noexcept;
    [[nodiscard]] auto debug_views() const noexcept -> WaterDebugView;
    void set_query_batch(const WaterQueryBatchDescription& batch);
    [[nodiscard]] auto request_samples(std::span<const WaterPoint> points) -> WaterSampleTicket;
    [[nodiscard]] auto take_samples(WaterSampleTicket ticket) -> std::optional<std::vector<WaterSample>>;
    [[nodiscard]] auto render_data() const noexcept -> const WaterRenderData&;
    [[nodiscard]] auto debug_data() const noexcept -> const WaterDebugData&;
    [[nodiscard]] auto debug_lines() const noexcept -> const physics::DebugLines&;

    // ------------------------------------------------------------------------------------------------ the step's side

    void set_timer(profiler::GpuTimer* timer) noexcept;

    /// Takes what the application asks for: the step that begins shows it. Makes the buffers it needs first.
    void begin_step();

    /// Whether any pass of this step looks tiles up by their place.
    [[nodiscard]] auto wants_tiles() const noexcept -> bool;

    /// Whether the debug lines of this step show the boxes and bodies around the water (note_surroundings()).
    [[nodiscard]] auto wants_surroundings() const noexcept -> bool;
    void note_surroundings(std::vector<WaterViewBox> boxes,
                           std::vector<WaterViewBody> bodies);

    /// The passes, at the step's end (again when the step is run again). @p check_seams records the water's own pass.
    void record(ComputeRecorder& recorder,
                const WaterViewInputs& inputs,
                const std::function<void(const WaterSeamCheck&)>& check_seams,
                std::vector<std::unique_ptr<Buffer>>& retired);

    /// The copies the CPU reads (before the barrier to the host).
    void record_copies(ComputeRecorder& recorder);

    /// Whether the lines of a completed step need the tiles and bodies (complete_step()'s scene).
    [[nodiscard]] auto wants_scene() const noexcept -> bool;

    /// The step completed: what it wrote is shown, its samples can be taken.
    void complete_step(const WaterStatistics& statistics,
                       const WaterViewScene& scene);

    /// The GPU objects are released (the world is gone).
    void release() noexcept;

private:
    /// What a renderer reads of a step.
    struct Copy
    {
        std::unique_ptr<Buffer> tiles{};
        std::unique_ptr<Buffer> vertices{};
        std::unique_ptr<Buffer> curtains{};
        std::unique_ptr<Buffer> curtain_arguments{};
        std::unique_ptr<Buffer> heat{};
        std::unique_ptr<Buffer> lines{};
    };

    /// Points asked for at once.
    struct Points
    {
        std::uint64_t ticket = 0;
        std::vector<WaterPoint> points{};
    };

    /// What was found there.
    struct Samples
    {
        std::uint64_t ticket = 0;
        std::vector<WaterSample> answers{};
    };

    [[nodiscard]] auto shows(WaterDebugView view) const noexcept -> bool;

    /// Whether this step writes the surface's tiles (a renderer asks for them, or a heatmap lies on them),
    [[nodiscard]] auto writes_surface() const noexcept -> bool;

    /// and whether a debug view has passes.
    [[nodiscard]] auto runs_debug_passes() const noexcept -> bool;

    void make_surface();
    void make_debugging();

    /// The lines of the views the CPU draws (debug_lines.cpp).
    void draw_lines(const WaterViewScene& scene);

    /// The heatmap's range.
    void find_range(const WaterStatistics& statistics);

    Device* m_device;
    const WaterDescription* m_description;
    std::vector<std::unique_ptr<ShaderModule>> m_modules{};
    std::shared_ptr<ComputePipeline> m_render_pass{};
    std::shared_ptr<ComputePipeline> m_debug_pass{};
    std::shared_ptr<ComputePipeline> m_query_pass{};
    physics::gpu_common::PassTimer m_passes{};

    // What the application asks for,
    bool m_rendering_wanted = false;
    bool m_debug_wanted = false;
    WaterDebugView m_views_wanted = WaterDebugView::NONE;
    WaterQueryBatchDescription m_batch_wanted{};
    std::vector<Points> m_waiting{};  ///< Points no step took yet, in the order they were asked for.
    std::deque<Samples> m_answered{}; ///< Those the application did not take yet.
    std::uint64_t m_last_ticket = 0;

    // and what this step does.
    bool m_rendering = false;
    bool m_debug = false;
    WaterDebugView m_views = WaterDebugView::NONE;
    WaterDebugView m_heatmap = WaterDebugView::NONE; ///< The one shown.
    WaterQueryBatchDescription m_batch{};
    std::vector<Points> m_asked{};                   ///< The points this step answers,
    std::uint32_t m_sample_count = 0;                ///< how many in all.
    std::uint32_t m_copy = 0;                        ///< The one it writes.
    std::uint32_t m_tile_count = 0;
    std::uint32_t m_line_vertices = 0;
    std::array<Copy, 2> m_copies{};
    std::unique_ptr<Buffer> m_results{};             ///< What the debug passes measure,
    physics::gpu_common::HostBuffer m_results_readback{"Water: views readback", MemoryLocation::HOST_READBACK, BufferUsage::TRANSFER_DESTINATION};
    physics::gpu_common::HostBuffer m_requests{"Water: sample requests", MemoryLocation::HOST_UPLOAD, BufferUsage::STORAGE};
    physics::gpu_common::GpuArray m_answers{"Water: samples", WATER_QUERY_RESULT_BYTES};
    physics::gpu_common::HostBuffer m_answers_readback{"Water: samples readback", MemoryLocation::HOST_READBACK, BufferUsage::TRANSFER_DESTINATION};
    std::vector<WaterViewBox> m_boxes{};
    std::vector<WaterViewBody> m_centers{};

    /// A tile that came or went, shown for a moment.
    struct Pulse
    {
        WaterPoint minimum{};
        WaterPoint maximum{};
        float height = 0.0F;
        float age = 0.0F;
        bool appeared = true;
    };
    std::vector<Pulse> m_pulses{};
    std::vector<WaterViewTile> m_tiles_before{};     ///< Those of the last step shown.

    // What is shown.
    WaterRenderData m_render_data{};
    WaterDebugData m_debug_data{};
    physics::DebugLines m_lines{};
};

} // namespace gfx::water
