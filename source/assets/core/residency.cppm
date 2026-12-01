/// @file residency.cppm
/// @brief Residency under memory pressure: ResidencyProvider (anything holding memory it can give back: the asset
///        manager's cached assets, the virtual-texture cache, the geometry page pool, world cells) and ResidencyGovernor
///        (sums the providers' usage per tier once a frame, derives the pressure — NORMAL, HIGH above the high-water share of
///        the budget, CRITICAL at or above the budget — and asks the providers, in the order they were added, to give back
///        what exceeds the high-water mark).
///
/// @code
/// ResidencyGovernor governor{{.cpu_budget = 2_GiB, .gpu_budget = 6_GiB}};
/// governor.add(virtual_textures);   // shrunk first: raise the mip bias, drop tiles
/// governor.add(geometry_pages);
/// governor.add(manager);            // the manager's cached, unreferenced assets
/// ResidencyReport report = governor.update();   // owning thread, once a frame
/// @endcode
export module gfx.assets.core:residency;

import std;
import gfx.assets.enums;

export namespace gfx::assets
{

/// @brief Holds memory it can give back (see the file's description). Called on the owning thread.
class ResidencyProvider
{
public:
    virtual ~ResidencyProvider() = default;

    /// @brief Its name (reports, debug views).
    [[nodiscard]] virtual auto residency_name() const noexcept -> std::string_view = 0;

    /// @brief Bytes it holds in @p tier.
    [[nodiscard]] virtual auto usage(MemoryTier tier) const noexcept -> std::uint64_t = 0;

    /// @brief Gives back about @p bytes of @p tier (what it can: what nothing uses), knowing how short memory is: the bytes
    ///        given back.
    virtual auto shrink(MemoryTier tier,
                        std::uint64_t bytes,
                        ResidencyPressure pressure) noexcept -> std::uint64_t = 0;

protected:
    ResidencyProvider() = default;
    ResidencyProvider(const ResidencyProvider&) = default;
    ResidencyProvider(ResidencyProvider&&) = default;
    auto operator=(const ResidencyProvider&) -> ResidencyProvider& = default;
    auto operator=(ResidencyProvider&&) -> ResidencyProvider& = default;
};

/// @brief A governor's budgets.
struct ResidencyGovernorDescription
{
    std::uint64_t cpu_budget = 0;              ///< Main memory its providers may hold (0: not governed).
    std::uint64_t gpu_budget = 0;              ///< Device memory its providers may hold (0: not governed).
    double high_water = RESIDENCY_HIGH_WATER;  ///< Share of a budget above which the pressure is HIGH (in (0, 1]).
};

/// @brief One tier's state after an update.
struct ResidencyTierReport
{
    ResidencyPressure pressure = ResidencyPressure::NORMAL; ///< How short memory was.
    std::uint64_t budget = 0;                               ///< Its budget.
    std::uint64_t used = 0;                                 ///< Bytes held before shrinking.
    std::uint64_t freed = 0;                                ///< Bytes given back.
};

/// @brief What an update found and did, per tier (indexed by MemoryTier).
struct ResidencyReport
{
    std::array<ResidencyTierReport, ENUMERATOR_COUNT<MemoryTier>> tiers{}; ///< CPU, GPU.

    /// @brief The report of @p tier.
    [[nodiscard]] auto tier(MemoryTier tier) const noexcept -> const ResidencyTierReport&
    {
        return tiers[std::to_underlying(tier)];
    }
};

/// @brief Keeps providers within budgets (see the file's description). One thread.
class ResidencyGovernor
{
public:
    /// @throws AssetManagerError when high_water is outside (0, 1].
    explicit ResidencyGovernor(ResidencyGovernorDescription description);

    /// @brief Governs @p provider (outlives the governor or is removed first), shrunk after those added before it.
    void add(ResidencyProvider& provider);

    /// @brief Stops governing @p provider.
    void remove(ResidencyProvider& provider) noexcept;

    /// @brief Changes @p tier's budget (0: not governed).
    void set_budget(MemoryTier tier,
                    std::uint64_t budget) noexcept;

    /// @brief Sums usage, derives pressure, asks providers in order to give back what exceeds the high-water mark.
    auto update() noexcept -> ResidencyReport;

    /// @brief The last update's report.
    [[nodiscard]] auto report() const noexcept -> const ResidencyReport&;

    /// @brief The pressure of @p tier at the last update.
    [[nodiscard]] auto pressure(MemoryTier tier) const noexcept -> ResidencyPressure;

    /// @brief Providers governed.
    [[nodiscard]] auto providers() const noexcept -> std::span<ResidencyProvider* const>;

private:
    ResidencyGovernorDescription m_description{};
    std::vector<ResidencyProvider*> m_providers{};
    ResidencyReport m_report{};
};

} // namespace gfx::assets
