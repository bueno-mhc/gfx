// The derived-data cache: entries by content address, written to a temporary file and renamed into place.
module gfx.assets.import;

import std;
import gfx.core.binary;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

constexpr std::array<std::byte, 4> ENTRY_MAGIC{std::byte{'G'}, std::byte{'D'}, std::byte{'D'}, std::byte{'C'}};
constexpr std::uint32_t ENTRY_VERSION = 1;
// Header: magic[4] (0), version u32 (4), dependencies u32 (8), reserved u32 (12), bytes u64 (16), payload hash 16 B (24).
constexpr std::size_t ENTRY_HEADER_BYTES = 40;

/// The bytes of a file, or std::nullopt.
[[nodiscard]] auto
read_file(const std::filesystem::path& path) -> std::optional<std::vector<std::byte>>
{
    std::ifstream file{path, std::ios::binary};
    if (!file)
    {
        return std::nullopt;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff size = file.tellg();
    if (size < 0)
    {
        return std::nullopt;
    }
    file.seekg(0, std::ios::beg);
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    if (!file.read(reinterpret_cast<char*>(bytes.data()), size))
    {
        return std::nullopt;
    }
    return bytes;
}

/// The serialized payload of @p data (dependencies, then bytes).
[[nodiscard]] auto
payload_of(const DerivedData& data) -> std::vector<std::byte>
{
    std::vector<std::byte> payload;
    for (const DerivedDataDependency& dependency : data.dependencies)
    {
        std::array<std::byte, 4> length{};
        store_little_endian<std::uint32_t>(length, 0, static_cast<std::uint32_t>(dependency.path.size()));
        payload.insert(payload.end(), length.begin(), length.end());
        const auto* path = reinterpret_cast<const std::byte*>(dependency.path.data());
        payload.insert(payload.end(), path, path + dependency.path.size());
        std::array<std::byte, 16> hash{};
        store_little_endian<std::uint64_t>(hash, 0, dependency.hash.high);
        store_little_endian<std::uint64_t>(hash, 8, dependency.hash.low);
        payload.insert(payload.end(), hash.begin(), hash.end());
    }
    payload.insert(payload.end(), data.bytes.begin(), data.bytes.end());
    return payload;
}

/// Reads an entry's bytes; std::nullopt when damaged.
[[nodiscard]] auto
parse_entry(std::span<const std::byte> entry) -> std::optional<DerivedData>
{
    if (entry.size() < ENTRY_HEADER_BYTES || !std::ranges::equal(entry.first(4), ENTRY_MAGIC) ||
        load_little_endian<std::uint32_t>(entry, 4) != ENTRY_VERSION)
    {
        return std::nullopt;
    }
    const auto dependencies = load_little_endian<std::uint32_t>(entry, 8);
    const auto bytes = load_little_endian<std::uint64_t>(entry, 16);
    const Hash128 expected{.high = load_little_endian<std::uint64_t>(entry, 24), .low = load_little_endian<std::uint64_t>(entry, 32)};
    const std::span<const std::byte> payload = entry.subspan(ENTRY_HEADER_BYTES);
    if (xxh3_128(payload) != expected || bytes > payload.size())
    {
        return std::nullopt;
    }
    DerivedData data;
    std::size_t offset = 0;
    for (std::uint32_t index = 0; index < dependencies; ++index)
    {
        if (offset + 4 > payload.size())
        {
            return std::nullopt;
        }
        const auto length = load_little_endian<std::uint32_t>(payload, offset);
        if (offset + 4 + length + 16 > payload.size())
        {
            return std::nullopt;
        }
        DerivedDataDependency dependency;
        dependency.path.assign(reinterpret_cast<const char*>(payload.data() + offset + 4), length);
        dependency.hash.high = load_little_endian<std::uint64_t>(payload, offset + 4 + length);
        dependency.hash.low = load_little_endian<std::uint64_t>(payload, offset + 12 + length);
        data.dependencies.push_back(std::move(dependency));
        offset += 4 + length + 16;
    }
    if (payload.size() - offset != bytes)
    {
        return std::nullopt;
    }
    data.bytes.assign(payload.begin() + static_cast<std::ptrdiff_t>(offset), payload.end());
    return data;
}

} // namespace

DerivedDataCache::DerivedDataCache(std::string directory)
    : m_directory(std::move(directory))
{
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path{std::u8string{m_directory.begin(), m_directory.end()}}, error);
}

auto
DerivedDataCache::entry_path(const Hash128& key) const -> std::string
{
    const std::string text = hash_text(key);
    return std::format("{}/{}/{}.gddc", m_directory, text.substr(0, 2), text);
}

auto
DerivedDataCache::find(const Hash128& key) -> std::optional<DerivedData>
{
    const std::string text = entry_path(key);
    const std::filesystem::path path{std::u8string{text.begin(), text.end()}};
    const std::optional<std::vector<std::byte>> entry = read_file(path);
    if (!entry)
    {
        m_misses.fetch_add(1, std::memory_order_relaxed);
        return std::nullopt;
    }
    std::optional<DerivedData> data = parse_entry(*entry);
    if (!data)
    {
        m_damaged.fetch_add(1, std::memory_order_relaxed);
        m_misses.fetch_add(1, std::memory_order_relaxed);
        std::error_code error;
        std::filesystem::remove(path, error);
        return std::nullopt;
    }
    m_hits.fetch_add(1, std::memory_order_relaxed);
    return data;
}

auto
DerivedDataCache::store(const Hash128& key,
                        const DerivedData& data) -> bool
{
    // Written whole to a temporary file beside the entry, then renamed over it.
    try
    {
        const std::vector<std::byte> payload = payload_of(data);
        std::vector<std::byte> header(ENTRY_HEADER_BYTES);
        std::ranges::copy(ENTRY_MAGIC, header.begin());
        store_little_endian<std::uint32_t>(header, 4, ENTRY_VERSION);
        store_little_endian<std::uint32_t>(header, 8, static_cast<std::uint32_t>(data.dependencies.size()));
        store_little_endian<std::uint64_t>(header, 16, data.bytes.size());
        const Hash128 hash = xxh3_128(payload);
        store_little_endian<std::uint64_t>(header, 24, hash.high);
        store_little_endian<std::uint64_t>(header, 32, hash.low);
        const std::string text = entry_path(key);
        const std::filesystem::path path{std::u8string{text.begin(), text.end()}};
        std::filesystem::create_directories(path.parent_path());
        std::filesystem::path temporary = path;
        temporary += std::format(".{}.{}.tmp", std::hash<std::thread::id>{}(std::this_thread::get_id()), m_temporary.fetch_add(1, std::memory_order_relaxed));
        {
            std::ofstream file{temporary, std::ios::binary | std::ios::trunc};
            file.write(reinterpret_cast<const char*>(header.data()), static_cast<std::streamsize>(header.size()));
            file.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
            if (!file)
            {
                throw std::runtime_error{"write failed"};
            }
        }
        std::error_code error;
        std::filesystem::rename(temporary, path, error);
        if (error)
        {
            std::filesystem::remove(temporary, error);
            m_failures.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        m_stores.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    catch (...)
    {
        m_failures.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
}

auto
DerivedDataCache::statistics() const noexcept -> DerivedDataStatistics
{
    return DerivedDataStatistics{.hits = m_hits.load(std::memory_order_relaxed),
                                 .misses = m_misses.load(std::memory_order_relaxed),
                                 .stores = m_stores.load(std::memory_order_relaxed),
                                 .failures = m_failures.load(std::memory_order_relaxed),
                                 .damaged = m_damaged.load(std::memory_order_relaxed)};
}

auto
derived_data_key(std::span<const std::byte> source,
                 std::string_view importers,
                 std::string_view settings,
                 std::string_view variant) -> Hash128
{
    // The source's own hash, then every other input, each delimited by its length.
    const Hash128 contents = xxh3_128(source);
    std::string text = std::format("gfx-derived-data-1|{:016x}{:016x}", contents.high, contents.low);
    for (const std::string_view part : {importers, settings, variant})
    {
        text += std::format("|{}:{}", part.size(), part);
    }
    return xxh3_128(std::as_bytes(std::span{text}));
}

auto
hash_text(const Hash128& hash) -> std::string
{
    return std::format("{:016x}{:016x}", hash.high, hash.low);
}

} // namespace gfx::assets
