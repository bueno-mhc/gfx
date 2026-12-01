// AssetSource's default release(), MemoryAssetSource (a shared lock for reads, injected failures and latency) and
// AssetRedirects (chains followed once, at construction).
module gfx.assets.core;

import std;
import gfx.core.shared_mutex;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;

namespace gfx::assets
{

void
AssetSource::release([[maybe_unused]] const AssetKey& key,
                     [[maybe_unused]] const SourceLocation& location) noexcept
{
}

// ================================================================================================= MemoryAssetSource

MemoryAssetSource::MemoryAssetSource() = default;

MemoryAssetSource::~MemoryAssetSource() = default;

void
MemoryAssetSource::add(const AssetKey& key,
                       AssetTypeId type,
                       std::span<const std::byte> bytes,
                       std::uint16_t version)
{
    // Numbered once per key: a replaced or re-added asset keeps its entry.
    auto entry = std::make_unique<Entry>();
    entry->bytes.assign(bytes.begin(), bytes.end());
    const std::scoped_lock lock{m_mutex};
    const std::uint32_t number = m_numbers.try_emplace(key, static_cast<std::uint32_t>(m_numbers.size())).first->second;
    entry->location = SourceLocation{.type = type, .version = version, .size = bytes.size(), .position = 0, .entry = number};
    m_entries.insert_or_assign(key, std::move(entry));
}

auto
MemoryAssetSource::remove(const AssetKey& key) -> bool
{
    const std::scoped_lock lock{m_mutex};
    return m_entries.erase(key) != 0;
}

void
MemoryAssetSource::fail_reads(const AssetKey& key,
                              std::uint32_t count,
                              AssetErrorCode code)
{
    const std::scoped_lock lock{m_mutex};
    const auto found = m_entries.find(key);
    if (found != m_entries.end())
    {
        found->second->failure_code = code;
        found->second->failures.store(count, std::memory_order_relaxed);
    }
}

void
MemoryAssetSource::set_read_delay(std::chrono::microseconds delay) noexcept
{
    m_delay_microseconds.store(delay.count(), std::memory_order_relaxed);
}

auto
MemoryAssetSource::reads() const noexcept -> std::uint64_t
{
    return m_reads.load(std::memory_order_relaxed);
}

auto
MemoryAssetSource::size() const -> std::size_t
{
    const std::shared_lock lock{m_mutex};
    return m_entries.size();
}

auto
MemoryAssetSource::locate(const AssetKey& key) const noexcept -> std::expected<SourceLocation, AssetError>
{
    const std::shared_lock lock{m_mutex};
    const auto found = m_entries.find(key);
    if (found == m_entries.end())
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::NOT_FOUND, .message = "the memory source holds no such asset", .guid = key.guid});
    }
    return found->second->location;
}

auto
MemoryAssetSource::read(const AssetKey& key,
                        [[maybe_unused]] const SourceLocation& location) noexcept -> std::expected<std::span<const std::byte>, AssetError>
{
    // Injected latency first, then the entry under the shared lock. The bytes stay valid while the entry lives: tests do
    // not replace an asset while it is read.
    m_reads.fetch_add(1, std::memory_order_relaxed);
    const std::int64_t delay = m_delay_microseconds.load(std::memory_order_relaxed);
    if (delay > 0)
    {
        std::this_thread::sleep_for(std::chrono::microseconds{delay});
    }
    const std::shared_lock lock{m_mutex};
    const auto found = m_entries.find(key);
    if (found == m_entries.end())
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::NOT_FOUND, .message = "the memory source holds no such asset", .guid = key.guid});
    }

    // An injected failure consumes one of its count.
    Entry& entry = *found->second;
    std::uint32_t failures = entry.failures.load(std::memory_order_relaxed);
    while (failures > 0)
    {
        if (entry.failures.compare_exchange_weak(failures, failures - 1, std::memory_order_relaxed))
        {
            return std::unexpected(AssetError{.code = entry.failure_code, .message = "an injected read failure", .guid = key.guid});
        }
    }
    return std::span<const std::byte>{entry.bytes};
}

// ================================================================================================= AssetRedirects

AssetRedirects::AssetRedirects(std::span<const AssetRedirect> redirects)
    : m_redirects{redirects.begin(), redirects.end()}
{
    // Sorted by the GUID redirected; every problem found is reported at once.
    std::ranges::sort(m_redirects, {}, &AssetRedirect::from);
    std::vector<std::string> problems;
    for (std::size_t index = 0; index < m_redirects.size(); ++index)
    {
        const AssetRedirect& redirect = m_redirects[index];
        if (!redirect.from || !redirect.to)
        {
            problems.push_back(std::format("redirect {} → {} names the nil GUID", redirect.from, redirect.to));
        }
        if (index > 0 && m_redirects[index - 1].from == redirect.from)
        {
            problems.push_back(std::format("{} is redirected twice", redirect.from));
        }
    }

    // Each chain followed to its end (at most as many steps as there are redirects, or it loops).
    const auto next = [this](AssetGuid guid) -> std::optional<AssetGuid>
    {
        const auto found = std::ranges::lower_bound(m_redirects, guid, {}, &AssetRedirect::from);
        if (found == m_redirects.end() || found->from != guid)
        {
            return std::nullopt;
        }
        return found->to;
    };
    std::vector<AssetGuid> finals(m_redirects.size());
    for (std::size_t index = 0; index < m_redirects.size(); ++index)
    {
        AssetGuid target = m_redirects[index].to;
        std::size_t steps = 0;
        while (const std::optional<AssetGuid> further = next(target))
        {
            target = *further;
            if (++steps > m_redirects.size())
            {
                problems.push_back(std::format("the redirects from {} form a cycle", m_redirects[index].from));
                break;
            }
        }
        finals[index] = target;
    }
    if (!problems.empty())
    {
        throw AssetManagerError({.subsystem = AssetSubsystem::CORE,
                                 .operation = "AssetRedirects::AssetRedirects",
                                 .problems = std::move(problems),
                                 .suggestion = "redirect each GUID once, to a GUID that is not redirected back to it"});
    }
    for (std::size_t index = 0; index < m_redirects.size(); ++index)
    {
        m_redirects[index].to = finals[index];
    }
}

auto
AssetRedirects::resolve(AssetGuid guid) const noexcept -> AssetGuid
{
    const auto found = std::ranges::lower_bound(m_redirects, guid, {}, &AssetRedirect::from);
    return found != m_redirects.end() && found->from == guid ? found->to : guid;
}

auto
AssetRedirects::size() const noexcept -> std::size_t
{
    return m_redirects.size();
}

auto
AssetRedirects::entries() const noexcept -> std::span<const AssetRedirect>
{
    return m_redirects;
}

} // namespace gfx::assets
