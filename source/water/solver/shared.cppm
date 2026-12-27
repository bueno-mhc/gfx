// The water library's internal partition of what its units share: the specialization constants of its passes, what an
// application adds and removes by handles.
module gfx.water:shared;

import std;
import gfx.core.handles;
import gfx.physics.gpu_common;
import gfx.water.enums;

namespace gfx::water
{

/// The specialization constants of the water's passes (ids as shaders/water.glsl declares them; a float by its bits), after those
/// of the shared includes: the tiles' cells, their ghost cells, the rounding of their beds, the cells a front is looked for in.
inline constexpr auto WATER_CONSTANTS = physics::gpu_common::with_shared_constants(std::to_array<physics::gpu_common::SpecializationValue>({
    {73, WATER_TILE_CELLS},
    {74, WATER_HALO_CELLS},
    {75, std::bit_cast<std::uint32_t>(WATER_BED_QUANTUM)},
    {76, WATER_FRONT_CELLS},
}));

/// The regions, the boundaries or the obstacles of an application: in the order they were added, each named by a handle.
template<class Description, class Tag>
class Described : private HandleIssuer
{
public:
    /// Adds @p description, last.
    auto add(const Description& description) -> Handle<Tag>
    {
        std::uint32_t slot = 0;
        if (m_free.empty())
        {
            slot = static_cast<std::uint32_t>(m_generations.size());
            m_generations.push_back(1);
            m_places.push_back(0);
        }
        else
        {
            slot = m_free.front();
            m_free.pop_front();
        }
        const auto handle = Handle<Tag>::create(handle_key(), slot, m_generations[slot]);
        m_places[slot] = m_entries.size();
        m_entries.push_back({.handle = handle, .description = description});
        return handle;
    }

    /// The description @p handle names, or null.
    [[nodiscard]] auto find(Handle<Tag> handle) noexcept -> Description*
    {
        const std::size_t slot = handle ? handle.index(handle_key()) : m_places.size();
        const std::size_t place = slot < m_places.size() ? m_places[slot] : m_entries.size();
        return place < m_entries.size() && m_entries[place].handle == handle ? &m_entries[place].description : nullptr;
    }

    /// Removes what @p handle names (it names nothing afterwards).
    void remove(Handle<Tag> handle)
    {
        const std::uint32_t slot = handle.index(handle_key());
        std::erase_if(m_entries, [handle](const Entry& entry) { return entry.handle == handle; });
        for (std::size_t place = 0; place < m_entries.size(); ++place)
        {
            m_places[m_entries[place].handle.index(handle_key())] = place;
        }
        m_generations[slot] = m_generations[slot] % MAXIMUM_HANDLE_GENERATION + 1;
        m_free.push_back(slot);
    }

    [[nodiscard]] auto count() const noexcept -> std::size_t
    {
        return m_entries.size();
    }

    /// Calls @p visitor with each handle and description, in order.
    template<class Visitor>
    void visit(Visitor&& visitor)
    {
        for (Entry& entry : m_entries)
        {
            visitor(entry.handle, entry.description);
        }
    }

    /// The descriptions, in order.
    [[nodiscard]] auto descriptions() const -> std::vector<Description>
    {
        return m_entries | std::views::transform(&Entry::description) | std::ranges::to<std::vector>();
    }

private:
    struct Entry
    {
        Handle<Tag> handle{};
        Description description{};
    };
    std::vector<Entry> m_entries{};
    std::vector<std::uint32_t> m_generations{}; ///< By slot.
    std::vector<std::size_t> m_places{};        ///< Among the entries, by slot.
    std::deque<std::uint32_t> m_free{};         ///< Slots to reuse, the one freed longest ago first.
};

} // namespace gfx::water
