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

auto
AssetSource::dependencies([[maybe_unused]] const AssetKey& key,
                          [[maybe_unused]] const SourceLocation& location,
                          [[maybe_unused]] std::span<AssetDependency> dependencies) const noexcept -> std::uint32_t
{
    return 0;
}

auto
AssetSource::fetches_asynchronously() const noexcept -> bool
{
    return false;
}

auto
AssetSource::submit_fetches([[maybe_unused]] std::span<FetchRequest> requests) noexcept -> std::size_t
{
    return 0;
}

auto
AssetSource::wait_fetches([[maybe_unused]] std::span<FetchCompletion> completions,
                          [[maybe_unused]] std::chrono::microseconds timeout) noexcept -> std::size_t
{
    return 0;
}

auto
AssetSource::expand(const FetchRequest& request) noexcept -> std::expected<std::span<const std::byte>, AssetError>
{
    return std::unexpected(AssetError{.code = AssetErrorCode::READ_FAILED, .message = "the source does not fetch asynchronously", .guid = request.key.guid});
}

void
AssetSource::release_fetch([[maybe_unused]] const FetchRequest& request) noexcept
{
}

auto
AssetSource::fetches_in_flight() const noexcept -> std::uint32_t
{
    return 0;
}

// ================================================================================================= MemoryAssetSource

MemoryAssetSource::MemoryAssetSource() = default;

MemoryAssetSource::~MemoryAssetSource() = default;

void
MemoryAssetSource::add(const AssetKey& key,
                       AssetTypeId type,
                       std::span<const std::byte> bytes,
                       std::uint16_t version,
                       std::span<const AssetDependency> dependencies)
{
    // Numbered once per key: a replaced or re-added asset keeps its entry.
    auto entry = std::make_unique<Entry>();
    entry->bytes.assign(bytes.begin(), bytes.end());
    entry->dependencies.assign(dependencies.begin(), dependencies.end());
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

void
MemoryAssetSource::set_asynchronous(bool asynchronous,
                                    std::chrono::microseconds latency,
                                    std::uint32_t capacity)
{
    m_asynchronous = asynchronous;
    m_latency = latency;
    m_capacity = std::max(1U, capacity);
    m_fetches.clear();
    m_fetches.reserve(m_capacity);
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
    // Injected latency first, then the entry.
    m_reads.fetch_add(1, std::memory_order_relaxed);
    const std::int64_t delay = m_delay_microseconds.load(std::memory_order_relaxed);
    if (delay > 0)
    {
        std::this_thread::sleep_for(std::chrono::microseconds{delay});
    }
    return take(key);
}

auto
MemoryAssetSource::take(const AssetKey& key) noexcept -> std::expected<std::span<const std::byte>, AssetError>
{
    // The entry under the shared lock. The bytes stay valid while the entry lives: tests do not replace an asset while it is
    // read.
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

auto
MemoryAssetSource::dependencies(const AssetKey& key,
                                [[maybe_unused]] const SourceLocation& location,
                                std::span<AssetDependency> dependencies) const noexcept -> std::uint32_t
{
    const std::shared_lock lock{m_mutex};
    const auto found = m_entries.find(key);
    if (found == m_entries.end())
    {
        return 0;
    }
    const std::vector<AssetDependency>& declared = found->second->dependencies;
    std::ranges::copy(std::span{declared}.first(std::min(declared.size(), dependencies.size())), dependencies.begin());
    return static_cast<std::uint32_t>(declared.size());
}

auto
MemoryAssetSource::fetches_asynchronously() const noexcept -> bool
{
    return m_asynchronous;
}

auto
MemoryAssetSource::submit_fetches(std::span<FetchRequest> requests) noexcept -> std::size_t
{
    // Accepted up to the capacity, each due its latency from now (the driving thread alone touches the list).
    const auto now = std::chrono::steady_clock::now();
    std::size_t accepted = 0;
    for (FetchRequest& request : requests)
    {
        if (m_fetches.size() >= m_capacity)
        {
            break;
        }
        request.token = request.tag;
        m_fetches.push_back(Fetch{.tag = request.tag, .due = now + m_latency});
        ++accepted;
    }
    return accepted;
}

auto
MemoryAssetSource::wait_fetches(std::span<FetchCompletion> completions,
                                std::chrono::microseconds timeout) noexcept -> std::size_t
{
    // Those due, in submission order; when none is and the caller waits, sleep until the first is (within the timeout).
    if (m_fetches.empty() || completions.empty())
    {
        return 0;
    }
    auto now = std::chrono::steady_clock::now();
    if (m_fetches.front().due > now && timeout.count() > 0)
    {
        std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(m_fetches.front().due - now, timeout));
        now = std::chrono::steady_clock::now();
    }
    std::size_t taken = 0;
    while (taken < m_fetches.size() && taken < completions.size() && m_fetches[taken].due <= now)
    {
        completions[taken] = FetchCompletion{.tag = m_fetches[taken].tag};
        ++taken;
    }
    m_fetches.erase(m_fetches.begin(), m_fetches.begin() + static_cast<std::ptrdiff_t>(taken));
    return taken;
}

auto
MemoryAssetSource::expand(const FetchRequest& request) noexcept -> std::expected<std::span<const std::byte>, AssetError>
{
    m_reads.fetch_add(1, std::memory_order_relaxed);
    return take(request.key);
}

auto
MemoryAssetSource::fetches_in_flight() const noexcept -> std::uint32_t
{
    return static_cast<std::uint32_t>(m_fetches.size());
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
