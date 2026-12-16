/// @file streamer.cppm
/// @brief World streaming (docs/asset-manager-design.md §9): a WorldStreamer keeps the cells of a world (WorldAsset) loaded
///        and activated around its streaming sources — cameras, a fast-travel target, split-screen players, AI or physics
///        focus — through an AssetManager.
///
/// Each update the **policy** finds the cells each source wants: cells of enabled data layers whose squares lie within the
/// load radius (times the source's radius scale and the memory guard's factor) of the source's position or of the segment to
/// where its velocity takes it within the prediction time; each wanted cell gets a key (meters to the source, predicted cells
/// a share of the way further, cells behind the view direction further, divided by the source's importance), the smallest key
/// of any source. Cells move through `UNLOADED → REQUESTED → LOADING → LOADED → ACTIVE → DEACTIVATING → UNLOADED`:
///
/// - **REQUESTED**: the cell's manifest (WorldCellAsset) is requested, at a priority from its key (CRITICAL for a cell a source
///   stands in); at most WorldStreamerDescription::maximum_loading_cells cells are REQUESTED or LOADING, the smallest keys first.
/// - **LOADING**: the manifest is READY; the assets it lists are requested as a bundle (their own dependencies come with them).
/// - **LOADED**: every asset of the bundle is READY or LOAD_FAILED (activators get placeholders for those that failed).
/// - **ACTIVE**: every CellActivator activated the cell, in time slices: each update gives activations (then deactivations) at
///   most WorldStreamerDescription::activation_budget of the calling thread's time, a cell never all at once unless its
///   activators say they are done.
/// - **DEACTIVATING**: a cell no source wants within the unload radius (larger than the load radius: hysteresis) is deactivated
///   by its activators in time slices, then its references are released (its assets join the manager's unreferenced LRU, where
///   the manager may still find them if the cell comes back before they are evicted).
///
/// **Cancel and reverse**: a REQUESTED or LOADING cell no longer wanted is dropped at once (its requests are cancelled before
/// IO when they had not started); a LOADED cell dropped while its activation was under way is deactivated by the activators
/// called so far (the one it was in the middle of too); a DEACTIVATING cell wanted again is activated again once its
/// deactivation ends, without
/// loading anything. **Fast travel** moves a source and treats the cells around its destination as a minimal set (requested
/// CRITICAL first, activated without a time budget when blocking); fast_travel_progress() reports how far it is.
/// **Persistence**: a WorldStateProvider hears of each cell activated (to restore its state) and of each cell about to be
/// deactivated (to save it), after the activators, off the loading path. **Memory guard**: the streamer is a ResidencyProvider;
/// asked to shrink, it lowers its radius factor (far cells first) and gives back what the cells beyond the new unload radius
/// hold; quiet updates raise the factor again. **Retries**: a cell whose manifest failed is requested again (the manifest
/// reloaded) after WorldStreamerDescription::retry_updates, while a source wants it. **Metrics** (statistics()): cells per
/// state, transitions, cancellations, reversals, prefetches (cells requested for a predicted path alone) and their hits,
/// latencies from request to LOADED and to ACTIVE, activation time per update, and **cells entered before they were ACTIVE**
/// (a source's cell changed to one not ACTIVE: the target is 0).
///
/// One thread at a time (the AssetManager's owning thread: it calls pump()). Positions are WorldPositions: exact at any distance.
export module gfx.assets.world;

import std;
import gfx.core;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.foundation;
import gfx.assets.core;
import gfx.assets.types;

export namespace gfx::assets
{

/// @brief The tag of streaming sources' handles.
struct StreamingSourceTag
{
    static constexpr std::string_view NAME = "StreamingSource";
};

/// @brief A streaming source of a WorldStreamer.
using StreamingSourceHandle = Handle<StreamingSourceTag>;

/// @brief What streams a world around itself.
struct StreamingSource
{
    WorldPosition position{};               ///< Where it is.
    std::array<float, 3> velocity{};        ///< Meters a second (the policy predicts where it goes).
    std::array<float, 3> view_direction{};  ///< Where it looks (zero: everywhere alike); cells behind it come later.
    float radius_scale = 1.0F;              ///< Multiplies the streamer's radii (a camera far above the ground sees further).
    float importance = 1.0F;                ///< Divides its cells' keys (a player before an AI focus).
};

/// @brief A cell as activators see it.
struct StreamedCell
{
    std::uint32_t index = 0;                              ///< Its index in the world.
    WorldCellCoordinates coordinates{};                   ///< Where it is.
    std::uint32_t layer = 0;                              ///< Its data layer.
    WorldPosition corner{};                               ///< Its corner (instances are relative to it).
    const WorldCellView* manifest = nullptr;              ///< Its manifest.
    std::span<const UntypedAssetReference> assets{};      ///< The manifest's assets, in its order (empty: refused).
};

/// @brief The time an update gives activations: activators check it between units of work.
class ActivationBudget
{
public:
    /// @brief A budget ending at @p deadline (time_point::max(): none).
    explicit ActivationBudget(std::chrono::steady_clock::time_point deadline) noexcept
        : m_deadline{deadline}
    {
    }

    /// @brief Whether the time is up, or so nearly that one more unit of work would end past the deadline: callers ask
    ///        between units, so the longest interval between two calls so far is taken as the next unit's length (the
    ///        streamer asks between activators too). A budget is used on the streamer's thread only.
    [[nodiscard]] auto expired() const noexcept -> bool
    {
        if (m_deadline == std::chrono::steady_clock::time_point::max())
        {
            return false;
        }
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        if (m_last_check != std::chrono::steady_clock::time_point{})
        {
            m_longest_unit = std::max(m_longest_unit, now - m_last_check);
        }
        m_last_check = now;
        return now + m_longest_unit >= m_deadline;
    }

    /// @brief The time left (zero once expired; a very long time without a deadline).
    [[nodiscard]] auto remaining() const noexcept -> std::chrono::nanoseconds;

private:
    std::chrono::steady_clock::time_point m_deadline{};
    mutable std::chrono::steady_clock::time_point m_last_check{};        ///< The last call of expired().
    mutable std::chrono::steady_clock::duration m_longest_unit{};        ///< The longest interval between two calls.
};

/// @brief Turns loaded cells into live ones (drawing, collision, sound) and back, a slice at a time.
class CellActivator
{
public:
    virtual ~CellActivator() = default;

    /// @brief Activates part of @p cell within @p budget: true once the cell is active for this activator (it is called again
    ///        at the next update otherwise). Called on the streamer's thread.
    virtual auto activate(const StreamedCell& cell,
                          const ActivationBudget& budget) -> bool = 0;

    /// @brief Deactivates part of @p cell within @p budget: true once done.
    virtual auto deactivate(const StreamedCell& cell,
                            const ActivationBudget& budget) -> bool = 0;

protected:
    CellActivator() = default;
    CellActivator(const CellActivator&) = default;
    CellActivator(CellActivator&&) = default;
    auto operator=(const CellActivator&) -> CellActivator& = default;
    auto operator=(CellActivator&&) -> CellActivator& = default;
};

/// @brief Keeps what changes in cells while they are active (opened doors, moved props) across their unloading.
class WorldStateProvider
{
public:
    virtual ~WorldStateProvider() = default;

    /// @brief @p cell was activated by every activator: restore its state (queue the work; do not block).
    virtual void cell_activated(const StreamedCell& cell) = 0;

    /// @brief @p cell is about to be deactivated: save its state.
    virtual void cell_deactivating(const StreamedCell& cell) = 0;

protected:
    WorldStateProvider() = default;
    WorldStateProvider(const WorldStateProvider&) = default;
    WorldStateProvider(WorldStateProvider&&) = default;
    auto operator=(const WorldStateProvider&) -> WorldStateProvider& = default;
    auto operator=(WorldStateProvider&&) -> WorldStateProvider& = default;
};

/// @brief How a streamer works.
struct WorldStreamerDescription
{
    AssetManager* manager = nullptr;                    ///< Loads the manifests and their assets (outlives the streamer).
    AssetReference<WorldAsset> world{};                 ///< The world (READY).
    std::vector<CellActivator*> activators{};           ///< Called in order to activate, in reverse to deactivate.
    WorldStateProvider* state = nullptr;                ///< The persistence hook (nullptr: none).
    std::vector<std::string> layers{};                  ///< Data layers enabled at first (empty: every one).
    float load_radius = WORLD_LOAD_RADIUS;              ///< Meters: cells within it are wanted.
    float unload_radius = WORLD_UNLOAD_RADIUS;          ///< Meters: cells beyond it are released (≥ load_radius).
    float prediction_seconds = WORLD_PREDICTION_SECONDS; ///< How far ahead velocities are followed.
    std::uint32_t maximum_loading_cells = WORLD_MAXIMUM_LOADING_CELLS; ///< Cells REQUESTED or LOADING at once.
    std::chrono::nanoseconds activation_budget = WORLD_ACTIVATION_BUDGET; ///< Activation time per update.
    float fast_travel_radius = 0.0F;                    ///< Meters around a fast travel's destination that must be ACTIVE (0: one cell).
    bool blocking_fast_travel = true;                   ///< During a fast travel, activate without a time budget (a loading screen).
    float minimum_radius_factor = WORLD_MINIMUM_RADIUS_FACTOR; ///< The memory guard's lowest factor on the radii.
    std::uint32_t relax_updates = WORLD_RELAX_UPDATES;  ///< Quiet updates before the guard raises the factor again.
    std::uint32_t retry_updates = WORLD_RETRY_UPDATES;  ///< Updates before a cell whose manifest failed is requested again.
    /// Cell records made at construction, each with room for the world's largest manifest (one variant): streaming allocates
    /// nothing while it holds no more cells at once (0: the cells of the square around one source's unload circle,
    /// (⌈2 × unload_radius / cell size⌉ + 2)²). More are made as needed.
    std::uint32_t reserved_cells = 0;
};

/// @brief What a streamer did and does.
struct WorldStreamerStatistics
{
    std::array<std::uint32_t, 6> cells{};          ///< Cells in each WorldCellState.
    std::uint64_t requested = 0;                  ///< Cells requested.
    std::uint64_t loaded = 0;                     ///< Cells that became LOADED.
    std::uint64_t activated = 0;                  ///< Cells that became ACTIVE.
    std::uint64_t deactivated = 0;                ///< Cells deactivated (those whose activation was under way included).
    std::uint64_t cancelled = 0;                  ///< Cells dropped while REQUESTED or LOADING.
    std::uint64_t reversed = 0;                   ///< Cells wanted again while DEACTIVATING.
    std::uint64_t failed_manifests = 0;           ///< Manifests that failed (requested again later).
    std::uint64_t prefetched = 0;                 ///< Cells requested for a predicted path alone (beyond every load radius).
    std::uint64_t prefetch_hits = 0;              ///< Prefetched cells a source then came within its load radius of.
    std::uint64_t entered_not_ready = 0;          ///< Times a source entered a cell that was not ACTIVE.
    std::chrono::nanoseconds activation_time{};   ///< Activation and deactivation time in the last update.
    std::chrono::nanoseconds maximum_activation_time{}; ///< The most of any update with a budget (a blocking fast travel's
                                                        ///< have none: their frames are a loading screen's).
    float radius_factor = 1.0F;                   ///< The memory guard's factor on the radii.
    LatencySummary to_loaded{};                   ///< Request → LOADED.
    LatencySummary to_active{};                   ///< Request → ACTIVE.
};

/// @brief How far a fast travel is.
struct FastTravelProgress
{
    std::uint32_t active = 0; ///< Cells of the minimal set ACTIVE.
    std::uint32_t total = 0;  ///< Cells of the minimal set.
    bool travelling = false;  ///< Whether a fast travel is in progress.
};

/// @brief The world streamer (see the file's description). One thread at a time.
class WorldStreamer final : public ResidencyProvider, private HandleIssuer
{
public:
    /// @throws AssetManagerError naming every problem: no manager, WorldCellAsset not registered with it, a world that is not
    ///         READY, a null activator, radii or times out of range, a layer the world does not have.
    explicit WorldStreamer(WorldStreamerDescription description);

    /// @brief Releases every reference without calling the activators (call deactivate_all() first if they hold cells).
    ~WorldStreamer() override;

    WorldStreamer(const WorldStreamer&) = delete;
    auto operator=(const WorldStreamer&) -> WorldStreamer& = delete;

    /// @brief Adds a source: its cells are wanted from the next update.
    [[nodiscard]] auto add_source(const StreamingSource& source) -> StreamingSourceHandle;

    /// @brief Moves a source (or changes it). @throws AssetManagerError for a handle it did not give or removed.
    void update_source(StreamingSourceHandle handle,
                       const StreamingSource& source);

    /// @brief Removes a source. @throws AssetManagerError for a handle it did not give or removed.
    void remove_source(StreamingSourceHandle handle);

    /// @brief Enables or disables the data layer @p layer: false when the world has no such layer.
    auto set_layer_enabled(std::string_view layer,
                           bool enabled) -> bool;

    /// @brief Runs the policy, moves cells through their states and activates or deactivates within the budget. Call after
    ///        the manager's pump() of the same frame.
    void update(std::uint64_t frame);

    /// @brief Moves @p handle's source to @p destination (velocity cleared) and starts a fast travel: the cells around the
    ///        destination are the minimal set, requested first; nothing is counted as entered before it is ACTIVE.
    void fast_travel(StreamingSourceHandle handle,
                     const WorldPosition& destination);

    /// @brief How far the fast travel is.
    [[nodiscard]] auto fast_travel_progress() const noexcept -> FastTravelProgress;

    /// @brief Releases every cell: active ones deactivated (every activator, without a budget, the state provider told).
    void deactivate_all();

    /// @brief The state of the world's cell @p index.
    [[nodiscard]] auto cell_state(std::uint32_t index) const noexcept -> WorldCellState;

    /// @brief The cell of layer @p layer at @p coordinates.
    [[nodiscard]] auto find_cell(std::uint32_t layer,
                                 WorldCellCoordinates coordinates) const noexcept -> std::optional<std::uint32_t>;

    /// @brief The cell @p index as activators see it, while it is LOADED, ACTIVE or DEACTIVATING.
    [[nodiscard]] auto streamed_cell(std::uint32_t index) const noexcept -> std::optional<StreamedCell>;

    /// @brief The world.
    [[nodiscard]] auto world() const noexcept -> const WorldView&;

    /// @brief What it did and does.
    [[nodiscard]] auto statistics() const noexcept -> WorldStreamerStatistics;

    /// @brief Starts the latencies (request → LOADED, → ACTIVE) again: e.g. once a loading screen is over, so that they
    ///        describe streaming while the sources move.
    void clear_latencies() noexcept;

    [[nodiscard]] auto residency_name() const noexcept -> std::string_view override;
    /// @brief 0: the manager accounts the cells' assets.
    [[nodiscard]] auto usage(MemoryTier tier) const noexcept -> std::uint64_t override;
    /// @brief Lowers the radius factor; returns the bytes the cells beyond the new unload radius hold (released at the next update).
    auto shrink(MemoryTier tier,
                std::uint64_t bytes,
                ResidencyPressure pressure) noexcept -> std::uint64_t override;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace gfx::assets

template class gfx::Handle<gfx::assets::StreamingSourceTag>;
