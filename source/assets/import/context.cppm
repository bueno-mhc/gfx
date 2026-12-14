/// @file context.cppm
/// @brief What an import works with: its source (ByteSource), the files it may reference (FileSource: paths normalized and
///        kept inside a root), its limits, the diagnostics it leaves (one warning per dropped feature), cancellation; and its
///        errors (ImportError: code, message, path).
export module gfx.assets.import:context;

import std;
import gfx.core.enums;
import gfx.assets.enums;
import gfx.assets.storage;

export namespace gfx::assets
{

/// @brief Why an import failed.
struct ImportError
{
    ImportErrorCode code = ImportErrorCode::NONE; ///< What went wrong.
    std::string message{};                       ///< In words (the library's own text when it gave one).
    std::string path{};                          ///< The file it concerns (the source, or a file it references).

    /// @brief Whether it is an error.
    [[nodiscard]] explicit operator bool() const noexcept
    {
        return code != ImportErrorCode::NONE;
    }
};

/// @brief An ImportError of @p code saying @p message about @p path.
[[nodiscard]] inline auto
import_failure(ImportErrorCode code,
               std::string message,
               std::string path = {}) -> std::unexpected<ImportError>
{
    return std::unexpected(ImportError{.code = code, .message = std::move(message), .path = std::move(path)});
}

/// @brief A remark an import left: a feature dropped, a choice made, a value clamped.
struct ImportDiagnostic
{
    LogSeverity severity = LogSeverity::WARNING; ///< How much it matters.
    std::string message{};                       ///< In words.
};

/// @brief The remarks of one import (or of one cooking), in order.
class Diagnostics
{
public:
    /// @brief Adds a remark.
    void add(LogSeverity severity,
             std::string message)
    {
        m_entries.push_back(ImportDiagnostic{.severity = severity, .message = std::move(message)});
    }

    /// @brief Adds a warning.
    void warn(std::string message)
    {
        add(LogSeverity::WARNING, std::move(message));
    }

    /// @brief Adds a note (INFORMATION).
    void note(std::string message)
    {
        add(LogSeverity::INFORMATION, std::move(message));
    }

    /// @brief Every remark.
    [[nodiscard]] auto entries() const noexcept -> std::span<const ImportDiagnostic>
    {
        return m_entries;
    }

    /// @brief Remarks of @p severity or worse.
    [[nodiscard]] auto count(LogSeverity severity = LogSeverity::WARNING) const noexcept -> std::size_t
    {
        return static_cast<std::size_t>(std::ranges::count_if(m_entries, [&](const ImportDiagnostic& entry) { return entry.severity >= severity; }));
    }

    /// @brief Forgets every remark.
    void clear() noexcept
    {
        m_entries.clear();
    }

private:
    std::vector<ImportDiagnostic> m_entries{};
};

/// @brief How much an import may read and make.
struct ImportLimits
{
    std::uint64_t maximum_bytes = DEFAULT_MAXIMUM_IMPORT_BYTES;   ///< Bytes of a source or a referenced file.
    std::uint64_t maximum_pixels = DEFAULT_MAXIMUM_IMAGE_PIXELS;  ///< Pixels of an image (width × height × depth × layers).
    std::uint32_t maximum_dimension = MAXIMUM_TEXTURE_DIMENSION;  ///< Width, height or depth of an image.
    std::uint32_t maximum_nesting = 64;                           ///< Nesting of structured data (JSON depth, include depth).
    std::uint64_t maximum_audio_frames = DEFAULT_MAXIMUM_AUDIO_FRAMES; ///< Frames (samples per channel) a sound decodes to.
};

/// @brief What to import: its bytes and the path they came from (for messages, extensions and the files next to it).
struct ByteSource
{
    std::span<const std::byte> bytes{}; ///< Its contents.
    std::string path{};                 ///< Where they came from (UTF-8, may be a name only).
};

/// @brief A file an import read (FileSource::reads()): what the cooked result was made from.
struct FileRead
{
    std::string path{};   ///< The resolved path.
    Hash128 hash{};       ///< XXH3-128 of the bytes its first read returned (not of the file as it is later).
    bool changed = false; ///< A later read of it returned other bytes: it was written while the import ran.

    [[nodiscard]] auto operator==(const FileRead&) const -> bool = default;
};

/// @brief The files an import may read besides its source (includes, external buffers): paths relative to the source's
///        directory or to search directories, normalized; anything outside the root is refused.
class FileSource
{
public:
    /// @brief Files under @p root (UTF-8; empty: references are refused).
    explicit FileSource(std::string root = {});

    /// @brief Adds a directory searched after the referencing file's own (shader include directories); inside the root.
    void add_search_directory(std::string directory);

    /// @brief The bytes of @p reference as seen from @p referencing_file (a path under the root, or empty for the search
    ///        directories alone), and the path it resolved to; or why not (INPUT_OUTPUT, LIMIT_EXCEEDED).
    [[nodiscard]] auto read(std::string_view reference,
                            std::string_view referencing_file,
                            const ImportLimits& limits) const -> std::expected<std::pair<std::string, std::vector<std::byte>>, ImportError>;

    /// @brief Every file read so far (resolved paths, in order, each once): what a cooked asset depends on.
    [[nodiscard]] auto files_read() const -> std::vector<std::string>;

    /// @brief Every file read so far with the hash of the bytes the import got (in order, each once). A cache entry keyed by
    ///        these hashes matches exactly what was cooked; hashing the files again after the import would pair an edit
    ///        made meanwhile with output cooked from the bytes before it.
    [[nodiscard]] auto reads() const -> std::vector<FileRead>;

    /// @brief The root.
    [[nodiscard]] auto root() const noexcept -> std::string_view
    {
        return m_root;
    }

private:
    std::string m_root{};
    std::vector<std::string> m_search_directories{};
    mutable std::mutex m_mutex{};
    mutable std::vector<FileRead> m_read{};
};

/// @brief What an importer works with.
struct ImportContext
{
    const FileSource* files = nullptr;     ///< The files it may reference (nullptr: none).
    Diagnostics* diagnostics = nullptr;    ///< Where its remarks go (nullptr: dropped).
    std::stop_token cancel{};              ///< Requested: stop and return CANCELLED.
    ImportLimits limits{};                 ///< What it may read and make.

    /// @brief Adds a warning when diagnostics are kept.
    void warn(std::string message) const
    {
        if (diagnostics != nullptr)
        {
            diagnostics->warn(std::move(message));
        }
    }

    /// @brief Adds a note when diagnostics are kept.
    void note(std::string message) const
    {
        if (diagnostics != nullptr)
        {
            diagnostics->note(std::move(message));
        }
    }

    /// @brief Whether the import was cancelled.
    [[nodiscard]] auto cancelled() const noexcept -> bool
    {
        return cancel.stop_requested();
    }
};

} // namespace gfx::assets
