/// @file filesystem.cppm
/// @brief The virtual filesystem: packs and directories mounted in overlay order, looked up without locks.
///
/// Mounts (base, DLC, patch, mod, loose development files) have priorities: for a GUID and variant (and for a path), the
/// mount of highest priority wins, the later mount among equals. Mounting and unmounting run on one thread (setup) and
/// publish an immutable snapshot of the winners; lookups from any thread read the current snapshot (binary searches, no
/// lock). Unmounting hides a mount's entries; its files close with the filesystem (a lookup made just before may still
/// read them). Every (GUID, variant) gets an entry number at its first mount, kept for the filesystem's life:
/// SourceLocation::entry, what the asset manager deduplicates by.
///
/// Reads: a pack entry's chunks are read in one positional read (aligned for unbuffered files) into the caller's scratch,
/// checked and decompressed into the caller's memory; mapped packs skip the read. Loose files are read whole.
export module gfx.assets.storage:filesystem;

import std;
import gfx.core.handles;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.core;
import :pack;
import :io;

export namespace gfx::assets
{

/// @brief What to mount.
struct MountDescription
{
    std::string path{};                    ///< The pack file or the directory (UTF-8).
    MountKind kind = MountKind::PACK;      ///< A pack or a directory of loose files.
    MountAccess access = MountAccess::READ; ///< Packs: read, or mapped into memory.
    std::int32_t priority = 0;             ///< Higher overrides lower (equal: the later mount).
    bool unbuffered = true;                ///< Packs read around the operating system's cache (aligned reads).
    std::string mount_point{};             ///< Prefix of the mount's paths ("dlc1"; empty: the root).
};

/// @brief Why a mount was refused.
struct MountError
{
    AssetErrorCode code = AssetErrorCode::NONE;   ///< NOT_FOUND, READ_FAILED, CORRUPT (a damaged pack), LIMIT_EXCEEDED.
    std::optional<PackProblem> problem{};          ///< For a damaged pack, what is wrong.
    std::string_view detail{};                     ///< More (static text).
};

/// @brief An asset found in the virtual filesystem.
struct VirtualEntry
{
    AssetKey key{};                     ///< Its GUID and variant.
    AssetTypeId type{};                 ///< Its cooked type.
    std::uint16_t version = 0;          ///< Its cooked format version.
    std::uint64_t size = 0;             ///< Its bytes, uncompressed.
    std::uint32_t entry = NO_ASSET_INDEX; ///< Its entry number (stable for the filesystem's life).
    MountHandle mount{};                ///< The mount that wins.
    std::uint32_t pack_entry = 0;       ///< Its index in that mount's pack.
};

/// @brief A loose file found in a directory mount.
struct VirtualFile
{
    std::uint64_t size = 0;    ///< Bytes (when mounted).
    MountHandle mount{};       ///< Its mount.
    std::uint32_t file = 0;    ///< Its index in that mount.
};

/// @brief What a mount holds.
struct MountInformation
{
    MountHandle handle{};          ///< Its handle.
    std::string path{};            ///< What was mounted.
    MountKind kind = MountKind::PACK; ///< Pack or directory.
    std::int32_t priority = 0;     ///< Its priority.
    std::uint32_t entries = 0;     ///< Entries (packs) or files (directories).
    std::uint64_t bytes = 0;       ///< Bytes of the pack, or of the files.
    bool mounted = true;           ///< False once unmounted.
};

/// @brief Where a pack entry's stored chunks are (to read them yourself: the asynchronous fetches of PackAssetSource).
struct StoredRange
{
    IoFile file{};                       ///< The pack, opened by the filesystem's IO backend (null for a mapped pack).
    std::uint64_t first = 0;             ///< First stored byte of the entry.
    std::uint64_t end = 0;               ///< One past its last stored byte.
    std::uint32_t alignment = 1;         ///< Reads of the pack start and end at multiples of it (unbuffered packs).
    std::span<const std::byte> mapped{}; ///< The whole pack when it is mapped (then nothing to read), else empty.
};

/// @brief Memory a pack read stages its stored bytes in (aligned; grows to the largest read, then allocates nothing).
class ReadScratch
{
public:
    /// @brief At least @p size bytes aligned to @p alignment.
    [[nodiscard]] auto reserve(std::size_t size,
                               std::size_t alignment) -> std::span<std::byte>;

private:
    AlignedBuffer m_buffer{};
    std::size_t m_alignment = 0;
};

/// @brief The virtual filesystem (see the file's description).
class VirtualFilesystem : private HandleIssuer
{
public:
    /// @param io Opens and reads the mounted packs and files (outlives the filesystem).
    explicit VirtualFilesystem(IoBackend& io);
    ~VirtualFilesystem();

    VirtualFilesystem(const VirtualFilesystem&) = delete;
    auto operator=(const VirtualFilesystem&) -> VirtualFilesystem& = delete;

    /// @brief Mounts a pack (its header and metadata read and validated now) or a directory (its files listed now).
    ///        One thread mounts and unmounts.
    [[nodiscard]] auto mount(const MountDescription& description) -> std::expected<MountHandle, MountError>;

    /// @brief Hides @p mount's entries and files from later lookups.
    void unmount(MountHandle mount);

    /// @brief The winning entry of @p key. Any thread; lock-free.
    [[nodiscard]] auto find(const AssetKey& key) const noexcept -> std::optional<VirtualEntry>;

    /// @brief The winning pack entry at @p path (normalized first). Any thread; lock-free.
    [[nodiscard]] auto find_path(std::string_view path) const noexcept -> std::optional<VirtualEntry>;

    /// @brief The winning loose file at @p path (normalized first). Any thread; lock-free.
    [[nodiscard]] auto find_file(std::string_view path) const noexcept -> std::optional<VirtualFile>;

    /// @brief Reads @p entry, checked and decompressed, into @p destination (exactly entry.size bytes), staging through
    ///        @p scratch: NONE, READ_FAILED or CORRUPT. Any thread (one scratch per thread).
    [[nodiscard]] auto read(const VirtualEntry& entry,
                            ReadScratch& scratch,
                            std::span<std::byte> destination) const noexcept -> AssetErrorCode;

    /// @brief Where @p entry's stored chunks are (std::nullopt when its mount is gone or not a pack). Any thread.
    [[nodiscard]] auto stored_range(const VirtualEntry& entry) const noexcept -> std::optional<StoredRange>;

    /// @brief Whether every chunk of @p entry is stored uncompressed (its stored bytes are its bytes: no copy needed).
    [[nodiscard]] auto stored_uncompressed(const VirtualEntry& entry) const noexcept -> bool;

    /// @brief Checks every chunk of @p entry in @p stored (bytes of the pack from offset @p base on, covering its stored
    ///        range) against its checksum: NONE or CORRUPT. Any thread.
    [[nodiscard]] auto verify(const VirtualEntry& entry,
                              std::span<const std::byte> stored,
                              std::uint64_t base) const noexcept -> AssetErrorCode;

    /// @brief Checks and decompresses @p entry's chunks from @p stored (bytes of the pack from offset @p base on) into
    ///        @p destination (exactly entry.size bytes): NONE, CORRUPT or READ_FAILED. Any thread.
    [[nodiscard]] auto expand(const VirtualEntry& entry,
                              std::span<const std::byte> stored,
                              std::uint64_t base,
                              std::span<std::byte> destination) const noexcept -> AssetErrorCode;

    /// @brief Writes @p entry's dependencies into @p dependencies (as many as fit): how many its pack declares. Any thread.
    auto dependencies(const VirtualEntry& entry,
                      std::span<AssetDependency> dependencies) const noexcept -> std::uint32_t;

    /// @brief The IO backend packs are read with.
    [[nodiscard]] auto io() const noexcept -> IoBackend&;

    /// @brief Reads @p file whole into @p destination (exactly file.size bytes): NONE or READ_FAILED. Any thread.
    [[nodiscard]] auto read_file(const VirtualFile& file,
                                 std::span<std::byte> destination) const noexcept -> AssetErrorCode;

    /// @brief Every mount, unmounted ones included.
    [[nodiscard]] auto mounts() const -> std::vector<MountInformation>;

    /// @brief Entry numbers given so far (one per GUID and variant ever mounted).
    [[nodiscard]] auto entry_count() const noexcept -> std::uint32_t;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace gfx::assets
