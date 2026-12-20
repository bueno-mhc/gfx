// The quadtree of a water's tiles: see gpu_water_quadtree.cppm. Everything runs in a fixed order (slots ascending, children
// and sides in theirs), so the same steps give the same tiles in the same slots.
module gfx.physics.gpu_xpbd;

import std;
import gfx.physics.enums;
import :water_quadtree;

namespace gfx::physics::gpu_xpbd
{

namespace
{

constexpr std::array SIDES{TileSide::LOW_X, TileSide::HIGH_X, TileSide::LOW_Z, TileSide::HIGH_Z};

[[nodiscard]] constexpr auto
opposite(TileSide side) noexcept -> TileSide
{
    return static_cast<TileSide>(std::to_underlying(side) ^ 1U);
}

} // namespace

// ===================================================================================================== what is there

WaterQuadtree::WaterQuadtree(std::array<std::uint32_t, 2> finest_cells,
                             std::uint32_t coarsest_level,
                             std::uint32_t maximum_tiles)
    : m_finest_cells{finest_cells}
    , m_coarsest_level{coarsest_level}
    , m_tiles(maximum_tiles)
{
    for (std::uint32_t level = 0; level <= coarsest_level; ++level)
    {
        for (std::size_t axis = 0; axis < 2; ++axis)
        {
            m_counts[level][axis] = ((finest_cells[axis] >> level) + WATER_TILE_CELLS - 1) / WATER_TILE_CELLS;
        }
        m_nodes[level].assign(std::size_t{m_counts[level][0]} * m_counts[level][1], level == coarsest_level ? INACTIVE : COVERED);
    }
    for (std::uint32_t slot = 0; slot < maximum_tiles; ++slot)
    {
        m_free.push_back(slot);
    }
}

auto
WaterQuadtree::cells(const TilePlace& place) const noexcept -> std::array<std::uint32_t, 2>
{
    return {std::min(WATER_TILE_CELLS, (m_finest_cells[0] >> place.level) - place.x * WATER_TILE_CELLS),
            std::min(WATER_TILE_CELLS, (m_finest_cells[1] >> place.level) - place.z * WATER_TILE_CELLS)};
}

auto
WaterQuadtree::beside(const TilePlace& place,
                      TileSide side) noexcept -> TilePlace
{
    // (Below zero wraps around: no tile exists there.)
    TilePlace beyond = place;
    beyond.x += side == TileSide::HIGH_X ? 1U : (side == TileSide::LOW_X ? ~0U : 0U);
    beyond.z += side == TileSide::HIGH_Z ? 1U : (side == TileSide::LOW_Z ? ~0U : 0U);
    return beyond;
}

auto
WaterQuadtree::child_along(const TilePlace& place,
                           TileSide side,
                           std::uint32_t half) noexcept -> TilePlace
{
    const std::uint32_t high = std::to_underlying(side) & 1U;
    const bool across_x = side == TileSide::LOW_X || side == TileSide::HIGH_X;
    return child(place, across_x ? high | half << 1U : half | high << 1U);
}

auto
WaterQuadtree::leaf(TilePlace place) const noexcept -> TilePlace
{
    while (node(place) == COVERED)
    {
        place = parent(place);
    }
    return place;
}

auto
WaterQuadtree::finest_along(const TilePlace& place,
                            TileSide side) const noexcept -> std::uint32_t
{
    if (!exists(place))
    {
        return WATER_MAXIMUM_LEVEL + 1;
    }
    const std::uint32_t found = node(place);
    if (is_slot(found))
    {
        return place.level;
    }
    if (found != DIVIDED)
    {
        return WATER_MAXIMUM_LEVEL + 1;
    }
    return std::min(finest_along(child_along(place, side, 0), side), finest_along(child_along(place, side, 1), side));
}

void
WaterQuadtree::leaves_along(const TilePlace& place,
                            TileSide side,
                            const std::function<void(const TilePlace&)>& function)
{
    if (!exists(place))
    {
        return;
    }
    if (node(place) == DIVIDED)
    {
        leaves_along(child_along(place, side, 0), side, function);
        leaves_along(child_along(place, side, 1), side, function);
        return;
    }
    function(place);
}

auto
WaterQuadtree::neighbors(std::uint32_t slot,
                         TileSide side) const noexcept -> Neighbors
{
    const TilePlace& place = m_tiles[slot].place;
    const TilePlace beyond = beside(place, side);
    Neighbors result;
    if (!exists(beyond))
    {
        return result;
    }
    const std::uint32_t found = node(beyond);
    const auto both = [&result](Beyond kind, std::uint32_t beyond_slot) {
        result.kinds = {kind, kind};
        result.slots = {beyond_slot, beyond_slot};
    };
    if (is_slot(found))
    {
        both(Beyond::SAME_LEVEL, found);
    }
    else if (found == INACTIVE)
    {
        both(Beyond::INACTIVE, NO_WATER_TILE);
    }
    else if (found == COVERED)
    {
        const TilePlace coarser = leaf(beyond);
        const std::uint32_t coarser_node = node(coarser);
        if (is_slot(coarser_node) && coarser.level == place.level + 1)
        {
            both(Beyond::COARSER, coarser_node);
        }
        else
        {
            both(Beyond::INACTIVE, NO_WATER_TILE);
        }
    }
    else
    {
        for (std::uint32_t half = 0; half < 2; ++half)
        {
            const TilePlace finer = child_along(beyond, opposite(side), half);
            if (!exists(finer))
            {
                continue;
            }
            const std::uint32_t finer_node = node(finer);
            result.kinds[half] = is_slot(finer_node) ? Beyond::FINER : Beyond::INACTIVE;
            result.slots[half] = is_slot(finer_node) ? finer_node : NO_WATER_TILE;
        }
    }
    return result;
}

void
WaterQuadtree::visit(std::array<std::uint32_t, 2> first_cell,
                     std::array<std::uint32_t, 2> last_cell,
                     const std::function<void(std::uint32_t)>& visitor) const
{
    const auto descend = [&](const auto& self, const TilePlace& place) -> void {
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
                self(self, inner);
            }
        }
    };
    const std::uint32_t size = WATER_TILE_CELLS << m_coarsest_level;
    for (std::uint32_t z = first_cell[1] / size; z <= std::min(last_cell[1] / size, m_counts[m_coarsest_level][1] - 1); ++z)
    {
        for (std::uint32_t x = first_cell[0] / size; x <= std::min(last_cell[0] / size, m_counts[m_coarsest_level][0] - 1); ++x)
        {
            descend(descend, {.level = m_coarsest_level, .x = x, .z = z});
        }
    }
}

// ===================================================================================================== a step's changes

void
WaterQuadtree::begin_step()
{
    m_free.append_range(m_retired);
    m_retired.clear();
    for (const std::uint32_t slot : m_active)
    {
        m_tiles[slot].fresh = false;
        m_tiles[slot].approached = false;
    }
    m_changes = {};
    m_changed = false;
}

auto
WaterQuadtree::make_tile(const TilePlace& place,
                         TileStart start,
                         const std::array<std::uint32_t, 4>& sources) -> std::uint32_t
{
    const std::uint32_t slot = m_free.front();
    m_free.pop_front();
    m_tiles[slot] = {.place = place, .active = true, .fresh = true, .start = start, .sources = sources};
    node(place) = slot;
    m_changed = true;
    return slot;
}

auto
WaterQuadtree::activate(const TilePlace& place) -> bool
{
    if (m_free.empty())
    {
        ++m_changes.refused;
        return false;
    }
    (void)make_tile(place, TileStart::DRY, {NO_WATER_TILE, NO_WATER_TILE, NO_WATER_TILE, NO_WATER_TILE});
    ++m_changes.activated;
    return true;
}

void
WaterQuadtree::divide_inactive(const TilePlace& place)
{
    node(place) = DIVIDED;
    for (std::uint32_t index = 0; index < 4; ++index)
    {
        if (const TilePlace inner = child(place, index); exists(inner))
        {
            node(inner) = INACTIVE;
        }
    }
}

void
WaterQuadtree::join_inactive(TilePlace place)
{
    while (place.level < m_coarsest_level)
    {
        const TilePlace outer = parent(place);
        for (std::uint32_t index = 0; index < 4; ++index)
        {
            if (const TilePlace inner = child(outer, index); exists(inner) && node(inner) != INACTIVE)
            {
                return;
            }
        }
        for (std::uint32_t index = 0; index < 4; ++index)
        {
            if (const TilePlace inner = child(outer, index); exists(inner))
            {
                node(inner) = COVERED;
            }
        }
        node(outer) = INACTIVE;
        place = outer;
    }
}

void
WaterQuadtree::follow_fronts()
{
    // (The tiles activated here have no fronts yet: the list of the last finish() is whole.)
    for (const std::uint32_t slot : m_active)
    {
        const PooledTile tile = m_tiles[slot];
        for (std::uint32_t bit = 0; bit < 8 && tile.fronts != 0; ++bit)
        {
            if ((tile.fronts >> bit & 1U) == 0)
            {
                continue;
            }
            const auto side = static_cast<TileSide>(bit / 2);
            const TilePlace beyond = beside(tile.place, side);
            if (!exists(beyond))
            {
                continue;
            }
            const auto reach = [this](const TilePlace& place) {
                if (const std::uint32_t found = node(place); is_slot(found))
                {
                    m_tiles[found].approached = true;
                }
                else
                {
                    (void)activate(place);
                }
            };
            if (node(beyond) == DIVIDED)
            {
                leaves_along(child_along(beyond, opposite(side), bit % 2), opposite(side), reach);
                continue;
            }
            TilePlace holder = leaf(beyond);
            while (node(holder) == INACTIVE && holder.level > beyond.level && !m_free.empty())
            {
                divide_inactive(holder);
                const std::uint32_t deeper = holder.level - 1 - beyond.level;
                holder = {.level = holder.level - 1, .x = beyond.x >> deeper, .z = beyond.z >> deeper};
            }
            reach(holder);
        }
    }
}

auto
WaterQuadtree::count_cover(const TilePlace& place,
                           std::uint32_t finest_level,
                           const std::function<TileCover(const TilePlace&)>& classify) const -> std::uint32_t
{
    const TileCover wanted = classify(place);
    if (wanted != TileCover::PARTLY || place.level <= finest_level)
    {
        return wanted == TileCover::SKIP ? 0 : 1;
    }
    std::uint32_t count = 0;
    for (std::uint32_t index = 0; index < 4; ++index)
    {
        const TilePlace inner = child(place, index);
        count += exists(inner) ? count_cover(inner, finest_level, classify) : 0U;
    }
    return count;
}

void
WaterQuadtree::cover_leaf(const TilePlace& place,
                          std::uint32_t finest_level,
                          const std::function<TileCover(const TilePlace&)>& classify)
{
    const TileCover wanted = classify(place);
    if (wanted == TileCover::SKIP)
    {
        return;
    }
    if (wanted == TileCover::WHOLE || place.level <= finest_level)
    {
        (void)activate(place);
        return;
    }
    divide_inactive(place);
    for (std::uint32_t index = 0; index < 4; ++index)
    {
        if (const TilePlace inner = child(place, index); exists(inner))
        {
            cover_leaf(inner, finest_level, classify);
        }
    }
    join_inactive(child(place, 0));
}

void
WaterQuadtree::for_each_inactive(const std::function<void(const TilePlace&)>& function)
{
    std::vector<TilePlace> places;
    const auto descend = [&](const auto& self, const TilePlace& place) -> void {
        if (node(place) == INACTIVE)
        {
            places.push_back(place);
            return;
        }
        for (std::uint32_t index = 0; index < 4 && node(place) == DIVIDED; ++index)
        {
            if (const TilePlace inner = child(place, index); exists(inner))
            {
                self(self, inner);
            }
        }
    };
    for (std::uint32_t z = 0; z < m_counts[m_coarsest_level][1]; ++z)
    {
        for (std::uint32_t x = 0; x < m_counts[m_coarsest_level][0]; ++x)
        {
            descend(descend, {.level = m_coarsest_level, .x = x, .z = z});
        }
    }
    std::ranges::for_each(places, function);
}

void
WaterQuadtree::cover(std::uint32_t finest_level,
                     const std::function<TileCover(const TilePlace&)>& classify)
{
    // The finest level the pool has room for.
    for (; finest_level < m_coarsest_level; ++finest_level)
    {
        std::uint64_t needed = 0;
        for_each_inactive([&](const TilePlace& place) { needed += count_cover(place, std::min(finest_level, place.level), classify); });
        if (needed <= free_slots())
        {
            break;
        }
    }
    for_each_inactive([&](const TilePlace& place) { cover_leaf(place, std::min(finest_level, place.level), classify); });
}

auto
WaterQuadtree::unbalanced(const PooledTile& tile) const noexcept -> bool
{
    return std::ranges::any_of(SIDES, [&](TileSide side) {
        return finest_along(beside(tile.place, side), opposite(side)) + 1 < tile.place.level;
    });
}

auto
WaterQuadtree::split(std::uint32_t slot) -> bool
{
    // It and what its halves then ask of its neighbors: none coarser than it is now.
    m_splitting.assign(1, slot);
    std::uint32_t needed = 0;
    std::uint32_t given = 0;
    for (std::size_t index = 0; index < m_splitting.size(); ++index)
    {
        const PooledTile& tile = m_tiles[m_splitting[index]];
        const bool started_dry = tile.fresh && tile.start == TileStart::DRY;
        if (tile.place.level == 0 || (tile.fresh && !started_dry))
        {
            return false;
        }
        given += started_dry ? 1U : 0U;
        for (std::uint32_t inner = 0; inner < 4; ++inner)
        {
            needed += exists(child(tile.place, inner)) ? 1U : 0U;
        }
        for (const TileSide side : SIDES)
        {
            const TilePlace beyond = beside(tile.place, side);
            if (!exists(beyond) || node(beyond) != COVERED)
            {
                continue;
            }
            const std::uint32_t coarser = node(leaf(beyond));
            if (is_slot(coarser) && !std::ranges::contains(m_splitting, coarser))
            {
                m_splitting.push_back(coarser);
            }
        }
    }
    if (needed > free_slots() + given)
    {
        ++m_changes.refused;
        return false;
    }
    for (const std::uint32_t splitting : m_splitting)
    {
        const PooledTile tile = m_tiles[splitting];
        const bool started_dry = tile.fresh && tile.start == TileStart::DRY;
        m_tiles[splitting] = {};
        if (started_dry)
        {
            m_free.push_back(splitting);
        }
        else
        {
            m_retired.push_back(splitting);
        }
        node(tile.place) = DIVIDED;
        for (std::uint32_t index = 0; index < 4; ++index)
        {
            const TilePlace inner = child(tile.place, index);
            if (!exists(inner))
            {
                continue;
            }
            const std::uint32_t made = make_tile(inner, started_dry ? TileStart::DRY : TileStart::SPLIT,
                                                 {started_dry ? NO_WATER_TILE : splitting, NO_WATER_TILE, NO_WATER_TILE, NO_WATER_TILE});
            m_tiles[made].need = tile.need;
            m_tiles[made].water = tile.water;
        }
        m_changes.split += started_dry ? 0U : 1U;
        m_changes.activated += started_dry ? 3U : 0U;
    }
    return true;
}

void
WaterQuadtree::split_needed()
{
    std::vector<std::uint32_t> wanted;
    std::ranges::copy_if(m_active, std::back_inserter(wanted), [this](std::uint32_t slot) { return m_tiles[slot].active && m_tiles[slot].need < m_tiles[slot].place.level; });
    std::ranges::sort(wanted, {}, [this](std::uint32_t slot) {
        const PooledTile& tile = m_tiles[slot];
        return std::tuple{tile.need, WATER_MAXIMUM_LEVEL - tile.place.level, slot};
    });
    for (const std::uint32_t slot : wanted)
    {
        if (m_tiles[slot].active && !m_tiles[slot].fresh) // (not split already for another's balance)
        {
            (void)split(slot);
        }
    }

    // New ground may meet coarser tiles than the balance allows: those are split once, new ground as often as it takes.
    for (bool changed = m_changed; changed;)
    {
        changed = false;
        for (std::uint32_t slot = 0; slot < m_tiles.size(); ++slot)
        {
            const PooledTile& tile = m_tiles[slot];
            if (tile.active && (!tile.fresh || tile.start == TileStart::DRY) && tile.place.level > 1 && unbalanced(tile))
            {
                changed = split(slot) || changed;
            }
        }
    }
}

void
WaterQuadtree::join_idle(std::uint32_t delay_steps,
                         std::uint32_t shoreline_level)
{
    for (const std::uint32_t slot : m_active)
    {
        const PooledTile first = m_tiles[slot];
        if (!first.active || first.fresh || first.place.level >= m_coarsest_level || first.idle_steps < delay_steps || first.need <= first.place.level || m_free.empty())
        {
            continue;
        }

        // The four of them (one may be inactive, or outside the domain).
        const TilePlace outer = parent(first.place);
        std::array<std::uint32_t, 4> sources{NO_WATER_TILE, NO_WATER_TILE, NO_WATER_TILE, NO_WATER_TILE};
        bool idle = true;
        bool wet = false;
        bool dry = false;
        bool expected = false;
        for (std::uint32_t index = 0; index < 4 && idle; ++index)
        {
            const TilePlace inner = child(outer, index);
            if (!exists(inner))
            {
                continue;
            }
            const std::uint32_t found = node(inner);
            if (!is_slot(found))
            {
                idle = found == INACTIVE;
                dry = true;
                continue;
            }
            const PooledTile& tile = m_tiles[found];
            idle = !tile.fresh && tile.idle_steps >= delay_steps && tile.need > tile.place.level;
            wet = wet || tile.water != TileWater::DRY;
            dry = dry || tile.water != TileWater::WET;
            expected = expected || tile.expected;
            sources[index] = found;
        }
        // (Dry tiles are dropped, not joined, unless water is expected there.)
        if (!idle || (!wet && !expected) || (wet && dry && shoreline_level <= first.place.level))
        {
            continue;
        }
        if (std::ranges::any_of(SIDES, [&](TileSide side) { return finest_along(beside(outer, side), opposite(side)) < first.place.level; }))
        {
            continue;
        }
        PooledTile joined{};
        joined.need = WATER_MAXIMUM_LEVEL;
        for (std::uint32_t index = 0; index < 4; ++index)
        {
            if (sources[index] != NO_WATER_TILE)
            {
                joined.need = std::min(joined.need, m_tiles[sources[index]].need);
                m_tiles[sources[index]] = {};
                m_retired.push_back(sources[index]);
            }
            if (const TilePlace inner = child(outer, index); exists(inner))
            {
                node(inner) = COVERED;
            }
        }
        const std::uint32_t made = make_tile(outer, TileStart::JOINED, sources);
        m_tiles[made].need = joined.need;
        m_tiles[made].water = dry ? TileWater::PARTLY_WET : TileWater::WET;
        ++m_changes.joined;
    }
}

void
WaterQuadtree::drop_dry(std::uint32_t delay_steps,
                        const std::function<void(std::uint32_t)>& dropped)
{
    for (const std::uint32_t slot : m_active)
    {
        const PooledTile tile = m_tiles[slot];
        if (!tile.active || tile.fresh || tile.water != TileWater::DRY || tile.kept || tile.expected || tile.approached || tile.idle_steps < delay_steps)
        {
            continue;
        }
        dropped(slot);
        m_tiles[slot] = {};
        m_retired.push_back(slot);
        node(tile.place) = INACTIVE;
        join_inactive(tile.place);
        m_changed = true;
        ++m_changes.dropped;
    }
}

auto
WaterQuadtree::finish() -> bool
{
    if (m_changed)
    {
        m_active.clear();
        for (std::uint32_t slot = 0; slot < m_tiles.size(); ++slot)
        {
            if (m_tiles[slot].active)
            {
                m_active.push_back(slot);
            }
        }
    }
    return m_changed;
}

} // namespace gfx::physics::gpu_xpbd
