/// @file water_interface.cppm
/// @brief What the water examples share of their user interface: the debug views as their panels group them, the record of
///        what the water did step after step, the panel's sections of the water's figures, views and coupling, the swapchain's
///        format, the validation layers' errors and the capture of a frame.
export module physics_sandbox.water_interface;

import std;
import gfx;
export import gfx.ui;
export import gfx.physics.gpu_xpbd;
export import physics_sandbox.scene;

export namespace physics_sandbox
{

using gfx::physics::WaterDebugView;

/// Steps plotted.
inline constexpr std::size_t PLOTTED_STEPS = 180;
/// Steps before the water's time counts in the summary.
inline constexpr std::uint64_t MEASURED_AFTER = 120;
/// The share of the water that may go missing before the panel warns.
inline constexpr double TOLD_DRIFT = 1e-3;

/// The debug views, as the panel groups them.
struct ViewGroup
{
    std::string_view name{};
    std::span<const std::pair<WaterDebugView, std::string_view>> views{};
};
inline constexpr std::array<std::pair<WaterDebugView, std::string_view>, 5> TREE_VIEWS{{{WaterDebugView::QUADTREE, "tiles"},
                                                                                {WaterDebugView::LOD_LEVELS, "levels*"},
                                                                                {WaterDebugView::LOD_SEAMS, "seams"},
                                                                                {WaterDebugView::LOD_REFINEMENT_TRIGGERS, "what refines"},
                                                                                {WaterDebugView::TILE_ACTIVITY, "activity"}}};
inline constexpr std::array<std::pair<WaterDebugView, std::string_view>, 5> OBSTACLE_VIEWS{{{WaterDebugView::OBSTACLE_FLAGS, "classes*"},
                                                                                    {WaterDebugView::POROSITY, "open share*"},
                                                                                    {WaterDebugView::FORM_DRAG, "form drag*"},
                                                                                    {WaterDebugView::VERTICAL_OVERLAP, "above, in, under"},
                                                                                    {WaterDebugView::FLOOD_ENVELOPE, "flood envelope"}}};
inline constexpr std::array<std::pair<WaterDebugView, std::string_view>, 7> SOLVER_VIEWS{{{WaterDebugView::HEIGHT, "depth*"},
                                                                                  {WaterDebugView::SURFACE, "surface*"},
                                                                                  {WaterDebugView::VELOCITY, "velocity"},
                                                                                  {WaterDebugView::FROUDE, "Froude number*"},
                                                                                  {WaterDebugView::WET_DRY, "wet and dry*"},
                                                                                  {WaterDebugView::BOUNDARY_CONDITIONS, "boundaries"},
                                                                                  {WaterDebugView::CFL, "CFL number*"}}};
inline constexpr std::array<std::pair<WaterDebugView, std::string_view>, 5> COUPLING_VIEWS{{{WaterDebugView::RIPPLES, "ripples*"},
                                                                                    {WaterDebugView::BUOYANCY_FORCES, "forces"},
                                                                                    {WaterDebugView::SUBMERGED_VOLUME, "submerged volume"},
                                                                                    {WaterDebugView::BODY_SOURCES, "room of the bodies*"},
                                                                                    {WaterDebugView::ADDED_MASS, "added mass"}}};
inline constexpr std::array<std::pair<WaterDebugView, std::string_view>, 4> CONSERVATION_VIEWS{{{WaterDebugView::MASS_CONSERVATION, "volume"},
                                                                                        {WaterDebugView::LEVEL_SEAM_FLUX, "fluxes of the seams"},
                                                                                        {WaterDebugView::WELL_BALANCED_RESIDUAL, "residual at rest*"},
                                                                                        {WaterDebugView::NAN_OVERLAY, "not a number*"}}};
inline constexpr std::array VIEW_GROUPS{ViewGroup{"Quadtree and levels", TREE_VIEWS}, ViewGroup{"Obstacles", OBSTACLE_VIEWS}, ViewGroup{"Solver", SOLVER_VIEWS},
                                 ViewGroup{"Bodies", COUPLING_VIEWS}, ViewGroup{"Conservation", CONSERVATION_VIEWS}};

/// The heatmaps: one is shown at a time, the first of them that is on.
inline constexpr std::array HEATMAPS{WaterDebugView::LOD_LEVELS, WaterDebugView::OBSTACLE_FLAGS, WaterDebugView::POROSITY, WaterDebugView::FORM_DRAG,
                              WaterDebugView::HEIGHT, WaterDebugView::SURFACE, WaterDebugView::FROUDE, WaterDebugView::WET_DRY,
                              WaterDebugView::CFL, WaterDebugView::BODY_SOURCES, WaterDebugView::WELL_BALANCED_RESIDUAL, WaterDebugView::NAN_OVERLAY, WaterDebugView::RIPPLES};

inline constexpr auto
every_view() noexcept -> WaterDebugView
{
    WaterDebugView views = WaterDebugView::NONE;
    for (const ViewGroup& group : VIEW_GROUPS)
    {
        for (const auto& [view, name] : group.views)
        {
            views |= view;
        }
    }
    return views;
}
static_assert(std::popcount(std::to_underlying(every_view())) == static_cast<int>(gfx::EnumerationTraits<WaterDebugView>::NAMES.size()), "a view is missing from the panel");

/// @brief @p name in capitals (enumerator names).
[[nodiscard]] auto upper(std::string_view name) -> std::string;

/// @brief The views of a comma-separated list of WaterDebugView's names (or "all"); std::nullopt after printing the one not known.
[[nodiscard]] auto parse_views(std::string_view list) -> std::optional<WaterDebugView>;

/// @brief The swapchain format: B8G8R8A8_SRGB when the window's surface offers it, else its first sRGB format.
[[nodiscard]] auto choose_format(const gfx::SurfaceSupport& support) -> gfx::Format;

/// Counts the errors the validation layers report (from any thread).
class ValidationErrors
{
public:
    void report(const gfx::DebugMessage& message)
    {
        std::println(std::cerr, "[{} {}] {}", message.severity, message.type, message.text);
        if (message.severity == gfx::DebugMessageSeverity::CRITICAL)
        {
            m_count.fetch_add(1, std::memory_order_relaxed);
        }
    }

    [[nodiscard]] auto count() const noexcept -> std::uint32_t
    {
        return m_count.load(std::memory_order_relaxed);
    }

private:
    std::atomic<std::uint32_t> m_count{0};
};

/// What the water did, step after step.
class WaterRecord
{
public:
    /// Measures the steps after @p steps (MEASURED_AFTER at first).
    void measure_after(std::uint64_t steps) noexcept
    {
        m_measured_after = steps;
    }

    /// The cells updated in a substep, each time one is, of the steps measured.
    [[nodiscard]] auto cell_updates() const noexcept -> const std::vector<float>&
    {
        return m_cell_updates;
    }

    /// Takes the figures of a completed step.
    void add(const gfx::physics::gpu_xpbd::WaterStatistics& water,
             const gfx::physics::StepStatistics& step)
    {
        if (water.step == m_last_step || water.step == 0)
        {
            return;
        }
        // (The first steps fill the valley.)
        if (m_last_step > 0)
        {
            m_unexplained += water.volume_change - water.boundary_volume + water.dropped_volume;
            m_worst_change = std::max(m_worst_change, std::abs(water.volume_change - water.boundary_volume + water.dropped_volume));
        }
        m_last_step = water.step;
        const auto milliseconds = static_cast<float>(step.phase_seconds[std::to_underlying(gfx::physics::StepPhase::WATER)] * 1000.0);
        m_water_milliseconds[m_plotted % PLOTTED_STEPS] = milliseconds;
        m_changes[m_plotted % PLOTTED_STEPS] = static_cast<float>(water.volume_change * 1000.0);
        ++m_plotted;
        if (water.step > m_measured_after)
        {
            m_cell_updates.push_back(static_cast<float>(water.active_tiles - water.still_tiles) * static_cast<float>(gfx::physics::WATER_TILE_CELLS * gfx::physics::WATER_TILE_CELLS)
                                     * static_cast<float>(water.updates_per_substep));
            m_measured.push_back(milliseconds);
            double total = 0.0;
            for (const double seconds : step.phase_seconds)
            {
                total += seconds * 1000.0;
            }
            m_steps_measured.push_back(static_cast<float>(total));
        }
        m_replays += water.replays;
        m_split += water.split_tiles;
        m_joined += water.joined_tiles;
        m_non_finite += water.non_finite_cells;
        m_clamped += water.clamped_cells;
        m_most_tiles = std::max(m_most_tiles, water.active_tiles);
        m_most_updates = std::max(m_most_updates, water.updates_per_substep);
        m_fastest = std::max(m_fastest, water.maximum_speed);
        for (std::size_t level = 0; level < water.level_tiles.size(); ++level)
        {
            m_levels |= water.level_tiles[level] > 0 ? 1U << level : 0U;
        }
    }

    /// The last values of a series, the oldest first.
    [[nodiscard]] static auto in_order(const std::array<float, PLOTTED_STEPS>& series,
                                       std::uint64_t next) -> std::array<float, PLOTTED_STEPS>
    {
        std::array<float, PLOTTED_STEPS> ordered{};
        for (std::size_t index = 0; index < PLOTTED_STEPS; ++index)
        {
            ordered[index] = series[(next + index) % PLOTTED_STEPS];
        }
        return ordered;
    }
    [[nodiscard]] auto water_milliseconds() const -> std::array<float, PLOTTED_STEPS>
    {
        return in_order(m_water_milliseconds, m_plotted);
    }
    [[nodiscard]] auto volume_changes() const -> std::array<float, PLOTTED_STEPS> ///< In liters.
    {
        return in_order(m_changes, m_plotted);
    }
    [[nodiscard]] auto measured() const noexcept -> const std::vector<float>&
    {
        return m_measured;
    }
    [[nodiscard]] auto steps_measured() const noexcept -> const std::vector<float>&
    {
        return m_steps_measured;
    }
    [[nodiscard]] auto unexplained() const noexcept -> double ///< Cubic meters that came or went through no boundary.
    {
        return m_unexplained;
    }
    [[nodiscard]] auto worst_change() const noexcept -> double
    {
        return m_worst_change;
    }
    [[nodiscard]] auto replays() const noexcept -> std::uint64_t
    {
        return m_replays;
    }
    [[nodiscard]] auto split() const noexcept -> std::uint64_t ///< Tiles made finer,
    {
        return m_split;
    }
    [[nodiscard]] auto joined() const noexcept -> std::uint64_t ///< and wider.
    {
        return m_joined;
    }
    [[nodiscard]] auto non_finite() const noexcept -> std::uint64_t
    {
        return m_non_finite;
    }
    [[nodiscard]] auto clamped() const noexcept -> std::uint64_t
    {
        return m_clamped;
    }
    [[nodiscard]] auto most_tiles() const noexcept -> std::uint32_t
    {
        return m_most_tiles;
    }
    [[nodiscard]] auto most_updates() const noexcept -> std::uint32_t
    {
        return m_most_updates;
    }
    [[nodiscard]] auto fastest() const noexcept -> float
    {
        return m_fastest;
    }
    [[nodiscard]] auto levels() const noexcept -> int ///< How many levels had tiles.
    {
        return std::popcount(m_levels);
    }

private:
    std::uint64_t m_last_step = 0;
    std::uint64_t m_plotted = 0;
    std::array<float, PLOTTED_STEPS> m_water_milliseconds{};
    std::array<float, PLOTTED_STEPS> m_changes{};
    std::vector<float> m_measured{};
    std::vector<float> m_steps_measured{};
    std::vector<float> m_cell_updates{};
    std::uint64_t m_measured_after = MEASURED_AFTER;
    double m_unexplained = 0.0;
    double m_worst_change = 0.0;
    std::uint64_t m_replays = 0;
    std::uint64_t m_split = 0;
    std::uint64_t m_joined = 0;
    std::uint64_t m_non_finite = 0;
    std::uint64_t m_clamped = 0;
    std::uint32_t m_most_tiles = 0;
    std::uint32_t m_most_updates = 0;
    std::uint32_t m_levels = 0;
    float m_fastest = 0.0F;
};

/// @brief Writes @p pixels (B8G8R8A8 or R8G8B8A8 words of @p extent) to @p path as a binary PPM.
void write_capture(const std::string& path,
                   std::span<const std::uint32_t> pixels,
                   gfx::Extent extent,
                   bool blue_first);

/// @brief The bodies that move through the water around them, faster than floating bodies at rest do.
[[nodiscard]] auto bodies_stirring(const Scene& scene,
                                   const gfx::physics::gpu_xpbd::Water& water) -> std::vector<gfx::physics::RigidBodyHandle>;

/// @brief The middle of a series, and the value 95 % of it stay under.
[[nodiscard]] auto middle_and_high(std::vector<float> values) -> std::pair<float, float>;

/// @brief The panel's lines of the water's figures in the last step: the device, the frame, the water's time plotted, its
///        tiles, updates, volume and bodies (a warning when the water is not kept).
void water_figures(gfx::ui::UiFrame& frame,
                   const Scene& scene,
                   const gfx::physics::gpu_xpbd::Water& water,
                   const WaterRecord& record,
                   double frame_seconds,
                   std::string_view device);

/// @brief The panel's section "Debug views" (a collapsing header): their master switch @p shows_views and each of @p views,
///        with what the views measure.
void debug_views_section(gfx::ui::UiFrame& frame,
                         const gfx::physics::gpu_xpbd::Water& water,
                         const WaterRecord& record,
                         bool& shows_views,
                         WaterDebugView& views);

/// @brief The panel's section "Bodies in the water" (a collapsing header): what the bodies and the water do to each other
///        (@p coupling), and the time's scale.
void coupling_section(gfx::ui::UiFrame& frame,
                      gfx::physics::gpu_xpbd::WaterCoupling& coupling,
                      float& time_scale);

} // namespace physics_sandbox
