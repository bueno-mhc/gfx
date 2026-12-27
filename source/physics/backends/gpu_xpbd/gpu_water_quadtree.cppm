// The tiles of a water as the CPU keeps them (docs/water-design.md A5, internal partition): a quadtree over the domain
// whose leaves are tiles of the pool, or inactive (dry ground no water reaches: no slot). A step changes it once, before its
// passes are recorded, from what the last step's summaries say:
//   - water running toward a tile's edge activates the dry ground beyond it, a fill or a source the ground it covers;
//   - a tile something needs finer is split (one level a step; what the 2:1 balance asks of its neighbors is split with it,
//     or nothing is when the pool lacks room);
//   - four tiles nothing has needed as fine for a while are joined; tiles dry for a while are dropped.
// Where a new tile meets one more than a level coarser or finer, a wall stands between them until the balance is restored
// (a step or two: only ground that was dry starts unbalanced).
// Slots a step empties are reused from the next step on: its passes still read them.
module gfx.physics.gpu_xpbd:water_quadtree;

import std;
import gfx.physics.enums;

namespace gfx::physics::gpu_xpbd
{

/// No slot of the pool.
inline constexpr std::uint32_t NO_WATER_TILE = 0xFFFFFFFFU;

/// Where a tile is.
struct TilePlace
{
    std::uint32_t level = 0; ///< Its cells: the finest cell size times 2^level.
    std::uint32_t x = 0;     ///< Among the tiles of its level, along x
    std::uint32_t z = 0;     ///< and along z.

    constexpr bool operator==(const TilePlace&) const = default;
};

/// The sides of a tile, as the shaders number them.
enum class TileSide : std::uint32_t
{
    LOW_X = 0,
    HIGH_X = 1,
    LOW_Z = 2,
    HIGH_Z = 3,
};

/// What lies beyond a half of a side of a tile (WaterTile.sides in water.glsl, 4 bits per half).
enum class Beyond : std::uint32_t
{
    WALL = 0,       ///< The domain's edge.
    SAME_LEVEL = 1, ///< A tile of its level.
    COARSER = 2,    ///< A tile one level coarser.
    FINER = 3,      ///< A tile one level finer.
    INACTIVE = 4,   ///< Dry ground without a tile, or a tile the balance has not reached yet: no water passes.
};

/// How a tile of this step starts.
enum class TileStart : std::uint32_t
{
    DRY,     ///< Without water.
    SPLIT,   ///< A quarter of a coarser tile.
    JOINED,  ///< Four finer tiles together.
};

/// The water of a tile after the last step.
enum class TileWater : std::uint8_t
{
    DRY,        ///< No wet cell.
    PARTLY_WET, ///< A shoreline, or an obstacle above the surface.
    WET,        ///< Every cell.
};

/// What a fill or a source wants of an area.
enum class TileCover : std::uint8_t
{
    SKIP,   ///< Nothing there.
    WHOLE,  ///< A tile, of whatever level.
    PARTLY, ///< A tile of the finest level wanted.
};

/// A slot of the pool.
struct PooledTile
{
    TilePlace place{};
    bool active = false;
    bool fresh = false;                             ///< Started this step,
    TileStart start = TileStart::DRY;               ///< so,
    std::array<std::uint32_t, 4> sources{NO_WATER_TILE, NO_WATER_TILE, NO_WATER_TILE, NO_WATER_TILE}; ///< from these slots.
    bool kept = false;                              ///< Water comes in there: never dropped.
    bool expected = false;                          ///< Water may rise over it: never dropped, as coarse as it can be while dry.
    bool approached = false;                        ///< Water runs toward it (this step's fronts).
    TileWater water = TileWater::DRY;               ///< After the last step.
    std::uint32_t fronts = 0;                       ///< After the last step: bit 2 side + half: water running toward that edge.
    std::uint32_t standing_need = WATER_MAXIMUM_LEVEL; ///< The level regions want there.
    bool bounded = false;                           ///< A boundary or a weir runs through it: cells of a shoreline.
    std::uint32_t need = WATER_MAXIMUM_LEVEL;       ///< The coarsest level everything allows this step.
    std::uint32_t idle_steps = 0;                   ///< Steps since it was needed as fine as it is (or had water).
    float bed_minimum = 0.0F;                       ///< Bounds of its bed,
    float bed_maximum = 0.0F;
    float surface_maximum = 0.0F;                   ///< and its highest surface (when it has water).
    std::uint32_t calm_steps = 0;                   ///< Steps since its water last moved, or anything around it changed.
    bool still = false;                             ///< It and its neighbors have been calm for long enough: it is not simulated.
    float rate = 0.0F;                              ///< The largest of its cells when it became still (as GpuWaterSummary's).
};

/// What a step did to the tiles.
struct TileChanges
{
    std::uint32_t activated = 0;
    std::uint32_t split = 0;
    std::uint32_t joined = 0;
    std::uint32_t dropped = 0;
    std::uint32_t refused = 0; ///< Activations and splits the pool had no room for.
};

/// The quadtree and the pool's slots.
class WaterQuadtree
{
public:
    /// Every leaf inactive, at the coarsest level.
    WaterQuadtree(std::array<std::uint32_t, 2> finest_cells,
                  std::uint32_t coarsest_level,
                  std::uint32_t maximum_tiles);

    // ------------------------------------------------------------------------------------------------ what is there

    /// The active slots, ascending (those of the last finish()).
    [[nodiscard]] auto active() const noexcept -> std::span<const std::uint32_t>
    {
        return m_active;
    }

    [[nodiscard]] auto tile(std::uint32_t slot) noexcept -> PooledTile&
    {
        return m_tiles[slot];
    }

    [[nodiscard]] auto tile(std::uint32_t slot) const noexcept -> const PooledTile&
    {
        return m_tiles[slot];
    }

    /// The cells of a tile inside the domain, along x and z.
    [[nodiscard]] auto cells(const TilePlace& place) const noexcept -> std::array<std::uint32_t, 2>;

    /// What lies beyond a side of a tile: each half's kind and slot (the half at the lower place first).
    struct Neighbors
    {
        std::array<Beyond, 2> kinds{Beyond::WALL, Beyond::WALL};
        std::array<std::uint32_t, 2> slots{NO_WATER_TILE, NO_WATER_TILE};
    };
    [[nodiscard]] auto neighbors(std::uint32_t slot,
                                 TileSide side) const noexcept -> Neighbors;

    /// Calls @p visitor with every active slot overlapping a rectangle of finest cells (inclusive). (A template: through a
    /// std::function, a visitor capturing more than a few references was allocated at every call, thousands a step.)
    template<class Visitor>
    void visit(std::array<std::uint32_t, 2> first_cell,
               std::array<std::uint32_t, 2> last_cell,
               Visitor&& visitor) const
    {
        const std::uint32_t size = WATER_TILE_CELLS << m_coarsest_level;
        for (std::uint32_t z = first_cell[1] / size; z <= std::min(last_cell[1] / size, m_counts[m_coarsest_level][1] - 1); ++z)
        {
            for (std::uint32_t x = first_cell[0] / size; x <= std::min(last_cell[0] / size, m_counts[m_coarsest_level][0] - 1); ++x)
            {
                visit_below({.level = m_coarsest_level, .x = x, .z = z}, first_cell, last_cell, visitor);
            }
        }
    }

    // ------------------------------------------------------------------------------------------------ a step's changes, in order

    /// Starts a step: the slots emptied by the last one are free again, no tile is fresh.
    void begin_step();

    /// Activates the dry ground water runs toward (PooledTile::fronts), at the level of the tile it comes from.
    void follow_fronts();

    /// Activates the inactive ground @p classify wants: wholly covered ground as it is, partly covered ground at the level
    /// @p finest gives a place, or at the finest one above it the pool has room for.
    void cover(const std::function<std::uint32_t(const TilePlace&)>& finest,
               const std::function<TileCover(const TilePlace&)>& classify);

    /// Splits the tiles that are needed finer than they are (PooledTile::need), the most needed first, then what the balance
    /// still asks.
    void split_needed();

    /// Joins four tiles none of which was needed as fine for @p delay_steps, where their water would not become a shoreline
    /// coarser than the level @p shoreline gives the place they become.
    void join_idle(std::uint32_t delay_steps,
                   const std::function<std::uint32_t(const TilePlace&)>& shoreline);

    /// Drops the tiles dry for @p delay_steps no water runs toward; calls @p dropped with each.
    void drop_dry(std::uint32_t delay_steps,
                  const std::function<void(std::uint32_t)>& dropped);

    /// Ends the changes: the active slots are listed again. Whether anything changed.
    auto finish() -> bool;

    [[nodiscard]] auto changes() const noexcept -> const TileChanges&
    {
        return m_changes;
    }

private:
    // A node of the tree: a slot, or one of these.
    static constexpr std::uint32_t COVERED = 0xFFFFFFFFU;  ///< Part of a coarser leaf.
    static constexpr std::uint32_t DIVIDED = 0xFFFFFFFEU;  ///< Its children hold the leaves.
    static constexpr std::uint32_t INACTIVE = 0xFFFFFFFDU; ///< A leaf without a tile.

    [[nodiscard]] static constexpr auto is_slot(std::uint32_t node) noexcept -> bool
    {
        return node < INACTIVE;
    }

    [[nodiscard]] auto exists(const TilePlace& place) const noexcept -> bool
    {
        return place.x < m_counts[place.level][0] && place.z < m_counts[place.level][1];
    }

    [[nodiscard]] auto node(const TilePlace& place) const noexcept -> std::uint32_t
    {
        return m_nodes[place.level][std::size_t{place.z} * m_counts[place.level][0] + place.x];
    }

    [[nodiscard]] auto node(const TilePlace& place) noexcept -> std::uint32_t&
    {
        return m_nodes[place.level][std::size_t{place.z} * m_counts[place.level][0] + place.x];
    }

    [[nodiscard]] static auto child(const TilePlace& place,
                                    std::uint32_t index) noexcept -> TilePlace
    {
        return {.level = place.level - 1, .x = 2 * place.x + (index & 1U), .z = 2 * place.z + (index >> 1U)};
    }

    /// visit() under a place.
    template<class Visitor>
    void visit_below(const TilePlace& place,
                     std::array<std::uint32_t, 2> first_cell,
                     std::array<std::uint32_t, 2> last_cell,
                     Visitor& visitor) const
    {
        const std::uint32_t found = node(place);
        if (is_slot(found))
        {
            visitor(found);
            return;
        }
        if (found != DIVIDED)
        {
            return;
        }
        const std::uint32_t size = WATER_TILE_CELLS << (place.level - 1);
        for (std::uint32_t index = 0; index < 4; ++index)
        {
            const TilePlace inner = child(place, index);
            if (exists(inner) && inner.x * size <= last_cell[0] && (inner.x + 1) * size > first_cell[0] && inner.z * size <= last_cell[1] &&
                (inner.z + 1) * size > first_cell[1])
            {
                visit_below(inner, first_cell, last_cell, visitor);
            }
        }
    }

    [[nodiscard]] static auto parent(const TilePlace& place) noexcept -> TilePlace
    {
        return {.level = place.level + 1, .x = place.x / 2, .z = place.z / 2};
    }

    /// The place beyond a side of a place, at its level (it may not exist: exists()).
    [[nodiscard]] static auto beside(const TilePlace& place,
                                     TileSide side) noexcept -> TilePlace;

    /// The child of a place along one of its sides (half 0: at the lower place).
    [[nodiscard]] static auto child_along(const TilePlace& place,
                                          TileSide side,
                                          std::uint32_t half) noexcept -> TilePlace;

    /// The leaf holding a place.
    [[nodiscard]] auto leaf(TilePlace place) const noexcept -> TilePlace;

    /// The finest level of the active leaves along a side of a place (above every level: none).
    [[nodiscard]] auto finest_along(const TilePlace& place,
                                    TileSide side) const noexcept -> std::uint32_t;

    /// Calls @p function with every leaf along a side of a place.
    void leaves_along(const TilePlace& place,
                      TileSide side,
                      const std::function<void(const TilePlace&)>& function);

    [[nodiscard]] auto free_slots() const noexcept -> std::uint32_t
    {
        return static_cast<std::uint32_t>(m_free.size());
    }

    auto make_tile(const TilePlace& place,
                   TileStart start,
                   const std::array<std::uint32_t, 4>& sources) -> std::uint32_t;

    /// An inactive leaf becomes a dry tile; false: no slot.
    auto activate(const TilePlace& place) -> bool;

    /// An inactive leaf becomes four.
    void divide_inactive(const TilePlace& place);

    /// Four inactive leaves become one, up the tree.
    void join_inactive(TilePlace place);

    /// Splits a tile and those its balance asks for, or none (no room, or one that only started this step).
    auto split(std::uint32_t slot) -> bool;

    /// Whether an active leaf along one of a tile's sides is more than a level finer.
    [[nodiscard]] auto unbalanced(const PooledTile& tile) const noexcept -> bool;

    /// The tiles @p classify needs under an inactive leaf, partly covered ground at the level @p finest gives a place.
    [[nodiscard]] auto count_cover(const TilePlace& place,
                                   const std::function<std::uint32_t(const TilePlace&)>& finest,
                                   const std::function<TileCover(const TilePlace&)>& classify) const -> std::uint32_t;

    void cover_leaf(const TilePlace& place,
                    const std::function<std::uint32_t(const TilePlace&)>& finest,
                    const std::function<TileCover(const TilePlace&)>& classify);

    /// Calls @p function with every inactive leaf (a copy of their places: it may change the tree).
    void for_each_inactive(const std::function<void(const TilePlace&)>& function);

    std::array<std::uint32_t, 2> m_finest_cells{};
    std::uint32_t m_coarsest_level = 0;
    std::array<std::array<std::uint32_t, 2>, WATER_MAXIMUM_LEVEL + 1> m_counts{}; ///< Tiles of each level along x and z.
    std::array<std::vector<std::uint32_t>, WATER_MAXIMUM_LEVEL + 1> m_nodes{};    ///< By level, row by row.
    std::vector<PooledTile> m_tiles{};          ///< By slot.
    std::deque<std::uint32_t> m_free{};         ///< The one emptied longest ago first.
    std::vector<std::uint32_t> m_retired{};     ///< Emptied this step.
    std::vector<std::uint32_t> m_active{};
    std::vector<std::uint32_t> m_splitting{};   ///< split()'s tiles (scratch).
    TileChanges m_changes{};
    bool m_changed = false;
};

} // namespace gfx::physics::gpu_xpbd
