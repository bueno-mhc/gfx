// PackAssetSource: lookups in the virtual filesystem, reads into per-thread memory. Each thread keeps, per source, a
// staging scratch and an output buffer (a thread_local in this implementation unit: never reached across modules), so a
// read allocates nothing once its thread has read an entry as large.
module gfx.assets.storage;

import std;
import gfx.assets.enums;
import gfx.assets.errors;
import gfx.assets.core;

namespace gfx::assets
{

namespace
{

/// A thread's memory for one source.
struct ThreadBuffers
{
    std::uint64_t source = 0;
    ReadScratch scratch{};
    std::vector<std::byte> output{};
};

std::atomic<std::uint64_t> g_next_source{1};

/// This thread's buffers for the source numbered @p source (made at its first read from it).
auto
thread_buffers(std::uint64_t source) -> ThreadBuffers&
{
    thread_local std::vector<std::unique_ptr<ThreadBuffers>> buffers;
    for (const std::unique_ptr<ThreadBuffers>& held : buffers)
    {
        if (held->source == source)
        {
            return *held;
        }
    }
    buffers.push_back(std::make_unique<ThreadBuffers>());
    buffers.back()->source = source;
    return *buffers.back();
}

} // namespace

PackAssetSource::PackAssetSource(VirtualFilesystem& filesystem)
    : m_filesystem{&filesystem}
    , m_identity{g_next_source.fetch_add(1)}
{
}

PackAssetSource::~PackAssetSource() = default;

auto
PackAssetSource::locate(const AssetKey& key) const noexcept -> std::expected<SourceLocation, AssetError>
{
    const std::optional<VirtualEntry> entry = m_filesystem->find(key);
    if (!entry)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::NOT_FOUND, .message = "no mounted pack holds the asset", .guid = key.guid});
    }
    return SourceLocation{.type = entry->type, .version = entry->version, .size = entry->size, .position = entry->pack_entry, .entry = entry->entry};
}

auto
PackAssetSource::read(const AssetKey& key,
                      [[maybe_unused]] const SourceLocation& location) noexcept -> std::expected<std::span<const std::byte>, AssetError>
{
    // Looked up again (the winner may have changed since locate()), read into this thread's memory.
    const std::optional<VirtualEntry> entry = m_filesystem->find(key);
    if (!entry)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::NOT_FOUND, .message = "no mounted pack holds the asset", .guid = key.guid});
    }
    try
    {
        ThreadBuffers& buffers = thread_buffers(m_identity);
        if (buffers.output.size() < entry->size)
        {
            buffers.output.resize(std::bit_ceil(static_cast<std::size_t>(entry->size)));
        }
        const std::span<std::byte> output = std::span{buffers.output}.first(static_cast<std::size_t>(entry->size));
        const AssetErrorCode result = m_filesystem->read(*entry, buffers.scratch, output);
        if (result != AssetErrorCode::NONE)
        {
            return std::unexpected(AssetError{.code = result, .message = result == AssetErrorCode::CORRUPT ? "a chunk of the pack is damaged" : "the pack could not be read",
                                              .guid = key.guid});
        }
        m_reads.fetch_add(1, std::memory_order_relaxed);
        m_bytes.fetch_add(entry->size, std::memory_order_relaxed);
        return std::span<const std::byte>{output};
    }
    catch (...)
    {
        return std::unexpected(AssetError{.code = AssetErrorCode::OUT_OF_MEMORY, .message = "no memory to read the asset", .guid = key.guid});
    }
}

auto
PackAssetSource::reads() const noexcept -> std::uint64_t
{
    return m_reads.load(std::memory_order_relaxed);
}

auto
PackAssetSource::bytes_read() const noexcept -> std::uint64_t
{
    return m_bytes.load(std::memory_order_relaxed);
}

} // namespace gfx::assets
