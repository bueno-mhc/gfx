// The virtual filesystem: mounts (packs read or mapped, directories listed), the snapshot of winners rebuilt on each mount
// change and published by an atomic pointer (old snapshots kept until the filesystem goes: mount changes are rare), entry
// numbers given once per GUID and variant, reads of pack entries and loose files.
module gfx.assets.storage;

import std;
import gfx.core.handles;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.core;

namespace gfx::assets
{

namespace
{

/// Mounts a filesystem holds at most (mounted and unmounted).
constexpr std::uint32_t MAXIMUM_MOUNTS = 256;

/// A loose file of a directory mount.
struct LooseFile
{
    std::string path{};   // normalized, with the mount point
    std::string native{}; // where it is on disk (UTF-8)
    std::uint64_t size = 0;
};

/// A mount.
struct Mount
{
    MountDescription description{};
    std::uint32_t sequence = 0;
    bool mounted = true;
    std::string prefix{};
    IoFile file{};
    std::uint32_t alignment = 1;
    std::array<std::byte, PACK_HEADER_BYTES> header{};
    std::vector<std::byte> metadata{};
    MappedFile mapped{};
    PackView view{};
    std::uint64_t bytes = 0;
    std::vector<LooseFile> files{};
};

/// A path of the snapshot: its hash, its text (in Snapshot::text) and what it names.
struct PathRecord
{
    std::uint64_t hash = 0;
    std::uint32_t text_offset = 0;
    std::uint32_t text_length = 0;
    std::uint32_t target = 0;
};

/// The winners of every lookup at one moment.
struct Snapshot
{
    std::vector<VirtualEntry> entries{};
    std::vector<PathRecord> entry_paths{};
    std::vector<VirtualEntry> path_entries{};
    std::vector<PathRecord> file_paths{};
    std::vector<VirtualFile> files{};
    std::string text{};

    [[nodiscard]] auto path_text(const PathRecord& record) const noexcept -> std::string_view
    {
        return std::string_view{text}.substr(record.text_offset, record.text_length);
    }

    /// The target of @p normalized among @p records (sorted by hash), if any.
    [[nodiscard]] auto find(std::span<const PathRecord> records,
                            std::string_view normalized) const noexcept -> std::optional<std::uint32_t>
    {
        const std::uint64_t hash = path_hash(normalized);
        auto found = std::ranges::lower_bound(records, hash, {}, &PathRecord::hash);
        for (; found != records.end() && found->hash == hash; ++found)
        {
            if (path_text(*found) == normalized)
            {
                return found->target;
            }
        }
        return std::nullopt;
    }
};

auto
mount_error(AssetErrorCode code,
            std::string_view detail,
            std::optional<PackProblem> problem = std::nullopt) -> std::unexpected<MountError>
{
    return std::unexpected(MountError{.code = code, .problem = problem, .detail = detail});
}

/// @p prefix joined to @p path ("prefix/path", or path alone).
auto
joined(std::string_view prefix,
       std::string_view path) -> std::string
{
    return prefix.empty() ? std::string{path} : std::format("{}/{}", prefix, path);
}

} // namespace

struct VirtualFilesystem::State : private HandleIssuer
{
    IoBackend* io = nullptr;
    std::vector<std::unique_ptr<Mount>> owned{};
    std::array<std::atomic<const Mount*>, MAXIMUM_MOUNTS> mounts{};
    std::atomic<const Snapshot*> snapshot{nullptr};
    std::vector<std::unique_ptr<Snapshot>> snapshots{};
    std::map<AssetKey, std::uint32_t> entry_numbers{};
    std::atomic<std::uint32_t> entry_count{0};
    std::uint32_t sequence = 0;

    [[nodiscard]] auto mount_of(MountHandle handle) const noexcept -> const Mount*
    {
        if (!handle || handle.index(handle_key()) >= MAXIMUM_MOUNTS)
        {
            return nullptr;
        }
        return mounts[handle.index(handle_key())].load(std::memory_order_acquire);
    }

    [[nodiscard]] auto handle_of(std::uint32_t index) const -> MountHandle
    {
        return MountHandle::create(handle_key(), index, 1);
    }

    /// The winners of every mounted mount: higher priority first, the later mount among equals.
    void rebuild()
    {
        auto built = std::make_unique<Snapshot>();
        std::vector<std::uint32_t> order;
        for (std::uint32_t index = 0; index < owned.size(); ++index)
        {
            if (owned[index]->mounted)
            {
                order.push_back(index);
            }
        }
        std::ranges::sort(order, [&](std::uint32_t left, std::uint32_t right)
                          { return std::tuple{owned[left]->description.priority, owned[left]->sequence} > std::tuple{owned[right]->description.priority, owned[right]->sequence}; });

        // Entries: the first mount (in that order) naming a key wins.
        struct Candidate
        {
            VirtualEntry entry;
            std::uint32_t rank;
        };
        std::vector<Candidate> candidates;
        struct PathCandidate
        {
            std::string path;
            std::uint32_t rank;
            VirtualEntry entry;
        };
        std::vector<PathCandidate> path_candidates;
        struct FileCandidate
        {
            std::string path;
            std::uint32_t rank;
            VirtualFile file;
        };
        std::vector<FileCandidate> file_candidates;
        for (std::uint32_t rank = 0; rank < order.size(); ++rank)
        {
            const Mount& mount = *owned[order[rank]];
            const MountHandle handle = handle_of(order[rank]);
            if (mount.description.kind == MountKind::PACK)
            {
                for (std::uint32_t index = 0; index < mount.view.entry_count(); ++index)
                {
                    const PackEntry pack_entry = mount.view.entry(index);
                    const AssetKey key{.guid = pack_entry.guid, .variant = pack_entry.variant};
                    const VirtualEntry entry{.key = key, .type = pack_entry.type, .version = pack_entry.version, .size = pack_entry.size,
                                             .entry = entry_numbers.at(key), .mount = handle, .pack_entry = index};
                    candidates.push_back({entry, rank});
                    if (!pack_entry.path.empty())
                    {
                        path_candidates.push_back({joined(mount.prefix, pack_entry.path), rank, entry});
                    }
                }
            }
            else
            {
                for (std::uint32_t index = 0; index < mount.files.size(); ++index)
                {
                    file_candidates.push_back({mount.files[index].path, rank, VirtualFile{.size = mount.files[index].size, .mount = handle, .file = index}});
                }
            }
        }
        std::ranges::stable_sort(candidates, [](const Candidate& left, const Candidate& right)
                                 { return std::tuple{left.entry.key, left.rank} < std::tuple{right.entry.key, right.rank}; });
        for (const Candidate& candidate : candidates)
        {
            if (built->entries.empty() || built->entries.back().key != candidate.entry.key)
            {
                built->entries.push_back(candidate.entry);
            }
        }

        // Paths: the first mount naming a path wins; the text kept once.
        const auto add_paths = [&](auto& path_list, std::vector<PathRecord>& records, auto&& target_of)
        {
            std::ranges::stable_sort(path_list, [](const auto& left, const auto& right) { return std::tuple{left.path, left.rank} < std::tuple{right.path, right.rank}; });
            for (std::size_t index = 0; index < path_list.size(); ++index)
            {
                if (index > 0 && path_list[index].path == path_list[index - 1].path)
                {
                    continue;
                }
                records.push_back(PathRecord{.hash = path_hash(path_list[index].path),
                                             .text_offset = static_cast<std::uint32_t>(built->text.size()),
                                             .text_length = static_cast<std::uint32_t>(path_list[index].path.size()),
                                             .target = target_of(path_list[index])});
                built->text += path_list[index].path;
            }
            std::ranges::sort(records, [](const PathRecord& left, const PathRecord& right) { return left.hash < right.hash; });
        };
        add_paths(path_candidates, built->entry_paths, [&](const PathCandidate& candidate)
                  {
                      built->path_entries.push_back(candidate.entry);
                      return static_cast<std::uint32_t>(built->path_entries.size() - 1);
                  });
        add_paths(file_candidates, built->file_paths, [&](const FileCandidate& candidate)
                  {
                      built->files.push_back(candidate.file);
                      return static_cast<std::uint32_t>(built->files.size() - 1);
                  });

        // Published; the old snapshot stays alive (a lookup may still read it).
        snapshot.store(built.get(), std::memory_order_release);
        snapshots.push_back(std::move(built));
    }
};

// ================================================================================================= ReadScratch

auto
ReadScratch::reserve(std::size_t size,
                     std::size_t alignment) -> std::span<std::byte>
{
    if (m_buffer.size() < size || m_alignment < alignment)
    {
        m_buffer = AlignedBuffer{std::bit_ceil(std::max<std::size_t>(size, 4096)), alignment};
        m_alignment = alignment;
    }
    return m_buffer.bytes().first(size);
}

// ================================================================================================= VirtualFilesystem

VirtualFilesystem::VirtualFilesystem(IoBackend& io)
    : m_state{std::make_unique<State>()}
{
    m_state->io = &io;
    m_state->snapshots.push_back(std::make_unique<Snapshot>());
    m_state->snapshot.store(m_state->snapshots.back().get(), std::memory_order_release);
}

VirtualFilesystem::~VirtualFilesystem()
{
    for (const std::unique_ptr<Mount>& mount : m_state->owned)
    {
        if (mount->file)
        {
            m_state->io->close(mount->file);
        }
    }
}

auto
VirtualFilesystem::mount(const MountDescription& description) -> std::expected<MountHandle, MountError>
{
    State& state = *m_state;
    if (state.owned.size() >= MAXIMUM_MOUNTS)
    {
        return mount_error(AssetErrorCode::LIMIT_EXCEEDED, "too many mounts");
    }
    auto mount = std::make_unique<Mount>();
    mount->description = description;
    if (!description.mount_point.empty())
    {
        const std::expected<std::string, PathProblem> prefix = normalize_path(description.mount_point);
        if (!prefix)
        {
            return mount_error(AssetErrorCode::LIMIT_EXCEEDED, "the mount point is not a valid path");
        }
        mount->prefix = *prefix;
    }

    if (description.kind == MountKind::PACK)
    {
        if (description.access == MountAccess::MAPPED)
        {
            // Mapped: validated as a whole, read in place.
            std::expected<MappedFile, AssetError> mapped = MappedFile::open(description.path);
            if (!mapped)
            {
                return mount_error(mapped.error().code, "the pack could not be mapped");
            }
            mount->mapped = std::move(*mapped);
            const std::expected<PackView, PackReadError> view = PackView::parse(mount->mapped.bytes());
            if (!view)
            {
                return mount_error(AssetErrorCode::CORRUPT, view.error().detail, view.error().problem);
            }
            mount->view = *view;
            mount->bytes = mount->mapped.bytes().size();
        }
        else
        {
            // Read: the header, then the metadata, each in one aligned read; the pack's size checked against the file's.
            const IoOpenFlag flags = description.unbuffered ? IoOpenFlag::UNBUFFERED : IoOpenFlag::NONE;
            const std::expected<IoFile, AssetError> file = state.io->open(description.path, flags);
            if (!file)
            {
                return mount_error(file.error().code, "the pack could not be opened");
            }
            mount->file = *file;
            const IoFileInformation information = state.io->information(*file).value_or(IoFileInformation{});
            mount->alignment = information.alignment;
            mount->bytes = information.size;
            const auto read_range = [&](std::uint64_t first, std::uint64_t size) -> std::expected<std::vector<std::byte>, MountError>
            {
                const std::uint64_t alignment = mount->alignment;
                const std::uint64_t begin = first / alignment * alignment;
                const std::uint64_t end = (first + size + alignment - 1) / alignment * alignment;
                AlignedBuffer buffer{static_cast<std::size_t>(end - begin), static_cast<std::size_t>(alignment)};
                const std::expected<std::size_t, AssetError> read = state.io->read(*file, begin, buffer.bytes());
                if (!read || *read < first + size - begin)
                {
                    return std::unexpected(MountError{.code = AssetErrorCode::READ_FAILED, .detail = "the pack's header or metadata could not be read"});
                }
                const std::span<const std::byte> wanted = buffer.bytes().subspan(static_cast<std::size_t>(first - begin), static_cast<std::size_t>(size));
                return std::vector<std::byte>{wanted.begin(), wanted.end()};
            };
            const auto fail = [&](MountError error)
            {
                state.io->close(*file);
                return std::unexpected(error);
            };
            if (information.size < PACK_HEADER_BYTES)
            {
                return fail({.code = AssetErrorCode::CORRUPT, .problem = PackProblem::TRUNCATED, .detail = "shorter than a pack header"});
            }
            std::expected<std::vector<std::byte>, MountError> header_bytes = read_range(0, PACK_HEADER_BYTES);
            if (!header_bytes)
            {
                return fail(header_bytes.error());
            }
            std::ranges::copy(*header_bytes, mount->header.begin());
            const std::expected<PackHeader, PackReadError> header = PackView::read_header(mount->header);
            if (!header)
            {
                return fail({.code = AssetErrorCode::CORRUPT, .problem = header.error().problem, .detail = header.error().detail});
            }
            if (header->file_size != information.size)
            {
                return fail({.code = AssetErrorCode::CORRUPT, .problem = PackProblem::TRUNCATED, .detail = "the pack is not as long as its header says"});
            }
            std::expected<std::vector<std::byte>, MountError> metadata = read_range(header->metadata_offset, header->metadata_size);
            if (!metadata)
            {
                return fail(metadata.error());
            }
            mount->metadata = std::move(*metadata);
            const std::expected<PackView, PackReadError> view = PackView::parse(mount->header, mount->metadata);
            if (!view)
            {
                return fail({.code = AssetErrorCode::CORRUPT, .problem = view.error().problem, .detail = view.error().detail});
            }
            mount->view = *view;
        }

        // Entry numbers for the keys never mounted before.
        for (std::uint32_t index = 0; index < mount->view.entry_count(); ++index)
        {
            const PackEntry entry = mount->view.entry(index);
            if (state.entry_numbers.try_emplace(AssetKey{.guid = entry.guid, .variant = entry.variant}, state.entry_count.load()).second)
            {
                state.entry_count.fetch_add(1, std::memory_order_release);
            }
        }
    }
    else
    {
        // A directory: its regular files listed now (paths a mount may not hold are skipped).
        std::error_code error;
        const std::filesystem::path root = std::filesystem::path{std::u8string{description.path.begin(), description.path.end()}};
        if (!std::filesystem::is_directory(root, error))
        {
            return mount_error(AssetErrorCode::NOT_FOUND, "the directory does not exist");
        }
        for (auto iterator = std::filesystem::recursive_directory_iterator{root, error}; !error && iterator != std::filesystem::recursive_directory_iterator{};
             iterator.increment(error))
        {
            if (!iterator->is_regular_file(error))
            {
                continue;
            }
            const std::u8string relative = std::filesystem::relative(iterator->path(), root, error).generic_u8string();
            const std::expected<std::string, PathProblem> normalized = normalize_path(std::string{relative.begin(), relative.end()});
            if (!normalized)
            {
                continue;
            }
            const std::u8string native = iterator->path().generic_u8string();
            mount->files.push_back(LooseFile{.path = joined(mount->prefix, *normalized), .native = std::string{native.begin(), native.end()},
                                             .size = iterator->file_size(error)});
            mount->bytes += mount->files.back().size;
        }
    }

    // Published: a handle, the mount visible to readers, a new snapshot.
    mount->sequence = state.sequence++;
    const auto index = static_cast<std::uint32_t>(state.owned.size());
    state.mounts[index].store(mount.get(), std::memory_order_release);
    state.owned.push_back(std::move(mount));
    state.rebuild();
    return state.handle_of(index);
}

void
VirtualFilesystem::unmount(MountHandle mount)
{
    State& state = *m_state;
    if (!mount || mount.index(handle_key()) >= state.owned.size())
    {
        return;
    }
    state.owned[mount.index(handle_key())]->mounted = false;
    state.rebuild();
}

auto
VirtualFilesystem::find(const AssetKey& key) const noexcept -> std::optional<VirtualEntry>
{
    const Snapshot& snapshot = *m_state->snapshot.load(std::memory_order_acquire);
    const auto found = std::ranges::lower_bound(snapshot.entries, key, {}, &VirtualEntry::key);
    if (found == snapshot.entries.end() || found->key != key)
    {
        return std::nullopt;
    }
    return *found;
}

auto
VirtualFilesystem::find_path(std::string_view path) const noexcept -> std::optional<VirtualEntry>
{
    std::array<char, MAXIMUM_ASSET_PATH_BYTES> buffer{};
    const std::expected<std::size_t, PathProblem> length = normalize_path(path, buffer);
    if (!length)
    {
        return std::nullopt;
    }
    const Snapshot& snapshot = *m_state->snapshot.load(std::memory_order_acquire);
    const std::optional<std::uint32_t> target = snapshot.find(snapshot.entry_paths, std::string_view{buffer.data(), *length});
    return target ? std::optional{snapshot.path_entries[*target]} : std::nullopt;
}

auto
VirtualFilesystem::find_file(std::string_view path) const noexcept -> std::optional<VirtualFile>
{
    std::array<char, MAXIMUM_ASSET_PATH_BYTES> buffer{};
    const std::expected<std::size_t, PathProblem> length = normalize_path(path, buffer);
    if (!length)
    {
        return std::nullopt;
    }
    const Snapshot& snapshot = *m_state->snapshot.load(std::memory_order_acquire);
    const std::optional<std::uint32_t> target = snapshot.find(snapshot.file_paths, std::string_view{buffer.data(), *length});
    return target ? std::optional{snapshot.files[*target]} : std::nullopt;
}

auto
VirtualFilesystem::read(const VirtualEntry& entry,
                        ReadScratch& scratch,
                        std::span<std::byte> destination) const noexcept -> AssetErrorCode
{
    // The entry's stored chunks (mapped, or one aligned read), then each chunk checked and decompressed in place.
    const Mount* mount = m_state->mount_of(entry.mount);
    if (mount == nullptr || mount->description.kind != MountKind::PACK || entry.pack_entry >= mount->view.entry_count() || destination.size() != entry.size)
    {
        return AssetErrorCode::READ_FAILED;
    }
    const auto [first, end] = mount->view.data_range(entry.pack_entry);
    std::span<const std::byte> stored{};
    std::uint64_t base = 0;
    if (mount->description.access == MountAccess::MAPPED)
    {
        stored = mount->mapped.bytes();
    }
    else if (end > first)
    {
        try
        {
            const std::uint64_t alignment = mount->alignment;
            base = first / alignment * alignment;
            const std::uint64_t aligned_end = (end + alignment - 1) / alignment * alignment;
            const std::span<std::byte> staging = scratch.reserve(static_cast<std::size_t>(aligned_end - base), static_cast<std::size_t>(alignment));
            const std::expected<std::size_t, AssetError> read = m_state->io->read(mount->file, base, staging);
            if (!read || *read < end - base)
            {
                return AssetErrorCode::READ_FAILED;
            }
            stored = staging;
        }
        catch (...)
        {
            return AssetErrorCode::OUT_OF_MEMORY;
        }
    }
    return expand(entry, stored, base, destination);
}

auto
VirtualFilesystem::stored_range(const VirtualEntry& entry) const noexcept -> std::optional<StoredRange>
{
    const Mount* mount = m_state->mount_of(entry.mount);
    if (mount == nullptr || mount->description.kind != MountKind::PACK || entry.pack_entry >= mount->view.entry_count())
    {
        return std::nullopt;
    }
    const auto [first, end] = mount->view.data_range(entry.pack_entry);
    if (mount->description.access == MountAccess::MAPPED)
    {
        return StoredRange{.first = first, .end = end, .alignment = 1, .mapped = mount->mapped.bytes()};
    }
    return StoredRange{.file = mount->file, .first = first, .end = end, .alignment = mount->alignment};
}

auto
VirtualFilesystem::stored_uncompressed(const VirtualEntry& entry) const noexcept -> bool
{
    const Mount* mount = m_state->mount_of(entry.mount);
    if (mount == nullptr || mount->description.kind != MountKind::PACK || entry.pack_entry >= mount->view.entry_count())
    {
        return false;
    }
    const PackEntry pack_entry = mount->view.entry(entry.pack_entry);
    for (std::uint32_t index = pack_entry.first_chunk; index < pack_entry.first_chunk + pack_entry.chunk_count; ++index)
    {
        if (mount->view.chunk(index).compression != CompressionKind::NONE)
        {
            return false;
        }
    }
    return true;
}

auto
VirtualFilesystem::verify(const VirtualEntry& entry,
                          std::span<const std::byte> stored,
                          std::uint64_t base) const noexcept -> AssetErrorCode
{
    const Mount* mount = m_state->mount_of(entry.mount);
    if (mount == nullptr || mount->description.kind != MountKind::PACK || entry.pack_entry >= mount->view.entry_count())
    {
        return AssetErrorCode::READ_FAILED;
    }
    const PackEntry pack_entry = mount->view.entry(entry.pack_entry);
    for (std::uint32_t index = pack_entry.first_chunk; index < pack_entry.first_chunk + pack_entry.chunk_count; ++index)
    {
        const PackChunk chunk = mount->view.chunk(index);
        if (chunk.offset < base || chunk.offset - base > stored.size() || chunk.stored_bytes > stored.size() - (chunk.offset - base)
            || xxh3_64(stored.subspan(static_cast<std::size_t>(chunk.offset - base), chunk.stored_bytes)) != chunk.checksum)
        {
            return AssetErrorCode::CORRUPT;
        }
    }
    return AssetErrorCode::NONE;
}

auto
VirtualFilesystem::expand(const VirtualEntry& entry,
                          std::span<const std::byte> stored,
                          std::uint64_t base,
                          std::span<std::byte> destination) const noexcept -> AssetErrorCode
{
    // Each chunk checked and decompressed in place (its stored bytes located relative to base).
    const Mount* mount = m_state->mount_of(entry.mount);
    if (mount == nullptr || mount->description.kind != MountKind::PACK || entry.pack_entry >= mount->view.entry_count() || destination.size() != entry.size)
    {
        return AssetErrorCode::READ_FAILED;
    }
    const PackEntry pack_entry = mount->view.entry(entry.pack_entry);
    std::size_t cursor = 0;
    for (std::uint32_t index = pack_entry.first_chunk; index < pack_entry.first_chunk + pack_entry.chunk_count; ++index)
    {
        const PackChunk chunk = mount->view.chunk(index);
        if (chunk.offset < base || chunk.offset - base > stored.size() || chunk.stored_bytes > stored.size() - (chunk.offset - base))
        {
            return AssetErrorCode::READ_FAILED;
        }
        const AssetErrorCode decoded = decode_chunk(chunk, stored.subspan(static_cast<std::size_t>(chunk.offset - base), chunk.stored_bytes),
                                                    destination.subspan(cursor, chunk.bytes));
        if (decoded != AssetErrorCode::NONE)
        {
            return decoded;
        }
        cursor += chunk.bytes;
    }
    return AssetErrorCode::NONE;
}

auto
VirtualFilesystem::dependencies(const VirtualEntry& entry,
                                std::span<AssetDependency> dependencies) const noexcept -> std::uint32_t
{
    const Mount* mount = m_state->mount_of(entry.mount);
    if (mount == nullptr || mount->description.kind != MountKind::PACK || entry.pack_entry >= mount->view.entry_count())
    {
        return 0;
    }
    return mount->view.dependencies(entry.pack_entry, dependencies);
}

auto
VirtualFilesystem::io() const noexcept -> IoBackend&
{
    return *m_state->io;
}

auto
VirtualFilesystem::read_file(const VirtualFile& file,
                             std::span<std::byte> destination) const noexcept -> AssetErrorCode
{
    const Mount* mount = m_state->mount_of(file.mount);
    if (mount == nullptr || mount->description.kind != MountKind::DIRECTORY || file.file >= mount->files.size() || destination.size() != file.size)
    {
        return AssetErrorCode::READ_FAILED;
    }
    try
    {
        const std::expected<IoFile, AssetError> opened = m_state->io->open(mount->files[file.file].native);
        if (!opened)
        {
            return opened.error().code;
        }
        const std::expected<std::size_t, AssetError> read = m_state->io->read(*opened, 0, destination);
        m_state->io->close(*opened);
        return read && *read == destination.size() ? AssetErrorCode::NONE : AssetErrorCode::READ_FAILED;
    }
    catch (...)
    {
        return AssetErrorCode::READ_FAILED;
    }
}

auto
VirtualFilesystem::mounts() const -> std::vector<MountInformation>
{
    std::vector<MountInformation> information;
    for (std::uint32_t index = 0; index < m_state->owned.size(); ++index)
    {
        const Mount& mount = *m_state->owned[index];
        information.push_back(MountInformation{.handle = m_state->handle_of(index),
                                               .path = mount.description.path,
                                               .kind = mount.description.kind,
                                               .priority = mount.description.priority,
                                               .entries = mount.description.kind == MountKind::PACK ? mount.view.entry_count() : static_cast<std::uint32_t>(mount.files.size()),
                                               .bytes = mount.bytes,
                                               .mounted = mount.mounted});
    }
    return information;
}

auto
VirtualFilesystem::entry_count() const noexcept -> std::uint32_t
{
    return m_state->entry_count.load(std::memory_order_acquire);
}

} // namespace gfx::assets
