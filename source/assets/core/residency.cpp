// The residency governor: usage summed per tier, pressure from the budget and the high-water share, providers asked in
// order for what exceeds the high-water mark.
module gfx.assets.core;

import std;
import gfx.assets.enums;
import gfx.assets.errors;

namespace gfx::assets
{

ResidencyGovernor::ResidencyGovernor(ResidencyGovernorDescription description)
    : m_description{description}
{
    if (!(description.high_water > 0.0 && description.high_water <= 1.0))
    {
        throw AssetManagerError({.subsystem = AssetSubsystem::RESIDENCY,
                                 .operation = "ResidencyGovernor::ResidencyGovernor",
                                 .problems = {std::format("high_water {} is outside (0, 1]", description.high_water)},
                                 .suggestion = "give the share of the budget above which memory is short, for example 0.9"});
    }
    m_providers.reserve(16);
}

void
ResidencyGovernor::add(ResidencyProvider& provider)
{
    if (std::ranges::find(m_providers, &provider) == m_providers.end())
    {
        m_providers.push_back(&provider);
    }
}

void
ResidencyGovernor::remove(ResidencyProvider& provider) noexcept
{
    std::erase(m_providers, &provider);
}

void
ResidencyGovernor::set_budget(MemoryTier tier,
                              std::uint64_t budget) noexcept
{
    (tier == MemoryTier::CPU ? m_description.cpu_budget : m_description.gpu_budget) = budget;
}

auto
ResidencyGovernor::update() noexcept -> ResidencyReport
{
    for (const MemoryTier tier : {MemoryTier::CPU, MemoryTier::GPU})
    {
        // Usage, then pressure; above the high-water mark the providers give back the excess, first added first.
        ResidencyTierReport& report = m_report.tiers[std::to_underlying(tier)];
        report = ResidencyTierReport{.budget = tier == MemoryTier::CPU ? m_description.cpu_budget : m_description.gpu_budget};
        for (const ResidencyProvider* provider : m_providers)
        {
            report.used += provider->usage(tier);
        }
        if (report.budget == 0)
        {
            continue;
        }
        const auto high_water = static_cast<std::uint64_t>(static_cast<double>(report.budget) * m_description.high_water);
        report.pressure = report.used >= report.budget ? ResidencyPressure::CRITICAL
                          : report.used > high_water   ? ResidencyPressure::HIGH
                                                       : ResidencyPressure::NORMAL;
        if (report.pressure == ResidencyPressure::NORMAL)
        {
            continue;
        }
        const std::uint64_t excess = report.used - std::min(report.used, high_water);
        for (ResidencyProvider* provider : m_providers)
        {
            if (report.freed >= excess)
            {
                break;
            }
            report.freed += provider->shrink(tier, excess - report.freed, report.pressure);
        }
    }
    return m_report;
}

auto
ResidencyGovernor::report() const noexcept -> const ResidencyReport&
{
    return m_report;
}

auto
ResidencyGovernor::pressure(MemoryTier tier) const noexcept -> ResidencyPressure
{
    return m_report.tiers[std::to_underlying(tier)].pressure;
}

auto
ResidencyGovernor::providers() const noexcept -> std::span<ResidencyProvider* const>
{
    return m_providers;
}

} // namespace gfx::assets
