// AssetHotReloader: a FileWatcher over the sources, an AssetCooker on a thread of its own, patch packs mounted above the
// shipped packs, reloads started in the AssetManager.
module gfx.assets.import;

import std;
import gfx.assets.enums;
import gfx.core.log;

namespace gfx::assets
{

namespace
{

[[nodiscard]] auto
utf8(const std::filesystem::path& path) -> std::string
{
    const std::u8string text = path.generic_u8string();
    return std::string{text.begin(), text.end()};
}

[[nodiscard]] auto
path_of(std::string_view text) -> std::filesystem::path
{
    return std::filesystem::path{std::u8string{text.begin(), text.end()}};
}

/// How files are compared: absolute, normalized, '/' separators; ASCII case folded where file names ignore case.
[[nodiscard]] auto
file_key(std::string_view text,
         const std::filesystem::path& root) -> std::string
{
    std::filesystem::path path = path_of(text);
    if (path.is_relative())
    {
        path = root / path;
    }
    std::string key = watched_path(path);
#if defined(_WIN32)
    for (char& character : key)
    {
        if (character >= 'A' && character <= 'Z')
        {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
#endif
    return key;
}

/// What a cooked asset was the last time it cooked.
struct Seen
{
    std::uint64_t hash = 0;
    AssetTypeId type{};
    std::uint16_t version = 0;

    auto operator==(const Seen&) const -> bool = default;
};

/// Sources for the cook thread (the first cook of every source: the reference).
struct Job
{
    std::vector<std::string> sources{};
    bool reference = false;
};

/// What cooking one source gave.
struct SourceOutcome
{
    std::string source{};
    std::vector<std::string> files{};
    std::optional<ImportError> error{};
};

/// What a job gave: per source, the assets changed and added, the patch pack written (empty: none).
struct CookOutcome
{
    std::vector<SourceOutcome> sources{};
    std::vector<AssetKey> changed{};
    std::vector<AssetKey> added{};
    std::string pack{};
    std::optional<ImportError> pack_error{};
    bool reference = false;
};

void
sort_unique(std::vector<AssetKey>& keys)
{
    std::ranges::sort(keys);
    const auto [first, last] = std::ranges::unique(keys);
    keys.erase(first, last);
}

} // namespace

struct AssetHotReloader::State
{
    explicit State(HotReloadDescription description_)
        : description{std::move(description_)}
        , cooker{description.cooker}
    {
    }

    State(const State&) = delete;
    auto operator=(const State&) -> State& = delete;

    HotReloadDescription description;
    std::filesystem::path root{};
    std::string patch_prefix{};

    // ------------------------------------------------------------------------------------------------- The caller's thread

    std::unique_ptr<FileWatcher> watcher{};
    std::map<std::string, std::string> sources{};                          // source key → the source as cooked
    std::vector<std::string> source_directories{};                         // keys, each ending with '/'
    std::unordered_map<std::string, std::set<std::string>> dependents{};   // file key → keys of the sources that read it
    std::unordered_map<std::string, std::vector<std::string>> files_of{};  // source key → keys of the files it read
    std::map<std::string, std::string> waiting{};                          // sources to cook next (key → source)
    std::vector<std::string> changed_files{};
    MountHandle patch_mount{};
    HotReloadStatistics statistics{};
    bool reference_ended = false;

    // ------------------------------------------------------------------------------------------------- Shared

    mutable std::mutex mutex{};
    std::condition_variable wake{};
    std::optional<Job> job{};
    std::optional<CookOutcome> outcome{};
    bool cooking = false;
    bool stopping = false;

    // ------------------------------------------------------------------------------------------------- The cook thread

    AssetCooker cooker;
    std::map<AssetKey, Seen> seen{};
    std::vector<CookedAsset> patched{};
    std::map<AssetKey, std::size_t> patched_index{};
    std::vector<AssetKey> unpublished_changed{};
    std::vector<AssetKey> unpublished_added{};
    std::uint32_t patch_number = 0;

    std::jthread thread{}; // last: stopped first

    // ------------------------------------------------------------------------------------------------- Cooking

    /// Cooks @p work's sources; changed and added assets join the patch set, written as a new patch pack.
    auto cook(const Job& work) -> CookOutcome
    {
        CookOutcome result{.reference = work.reference};
        for (const std::string& source : work.sources)
        {
            SourceOutcome done{.source = source};
            std::expected<std::vector<CookedAsset>, ImportError> cooked = std::unexpected(ImportError{});
            try
            {
                cooked = cooker.cook(source);
            }
            catch (const std::exception& exception)
            {
                cooked = std::unexpected(ImportError{.code = ImportErrorCode::INTERNAL, .message = exception.what(), .path = source});
            }
            if (!cooked)
            {
                done.error = cooked.error();
                result.sources.push_back(std::move(done));
                continue;
            }
            for (CookedAsset& asset : *cooked)
            {
                done.files.insert(done.files.end(), asset.files.begin(), asset.files.end());
                const AssetKey key{.guid = asset.guid, .variant = asset.variant};
                const Seen now{.hash = xxh3_64(asset.bytes), .type = asset.type, .version = asset.version};
                const auto found = seen.find(key);
                if (work.reference || (found != seen.end() && found->second == now))
                {
                    seen[key] = now;
                    continue;
                }
                (found == seen.end() ? unpublished_added : unpublished_changed).push_back(key);
                seen[key] = now;
                if (const auto index = patched_index.find(key); index != patched_index.end())
                {
                    patched[index->second] = std::move(asset);
                }
                else
                {
                    patched_index.emplace(key, patched.size());
                    patched.push_back(std::move(asset));
                }
            }
            result.sources.push_back(std::move(done));
        }

        // Every asset patched so far in a new pack (a failed write is tried again with the next cook).
        if (unpublished_changed.empty() && unpublished_added.empty())
        {
            return result;
        }
        const std::string pack = utf8(path_of(description.patch_directory) / std::format("patch_{:06}.gfxpack", ++patch_number));
        const std::expected<void, ImportError> written = write_asset_pack(patched, pack);
        if (!written)
        {
            result.pack_error = written.error();
            return result;
        }
        result.pack = pack;
        result.changed = std::exchange(unpublished_changed, {});
        result.added = std::exchange(unpublished_added, {});
        sort_unique(result.changed);
        sort_unique(result.added);
        std::erase_if(result.changed, [&](const AssetKey& key) { return std::ranges::binary_search(result.added, key); });
        return result;
    }

    /// The cook thread: one job at a time, until stopped (a job waiting then is dropped).
    void run()
    {
        while (true)
        {
            Job work;
            {
                std::unique_lock lock{mutex};
                wake.wait(lock, [&] { return stopping || job.has_value(); });
                if (stopping)
                {
                    return;
                }
                work = std::move(*job);
                job.reset();
                cooking = true;
            }
            CookOutcome result = cook(work);
            {
                const std::scoped_lock lock{mutex};
                outcome = std::move(result);
                cooking = false;
            }
        }
    }

    // ------------------------------------------------------------------------------------------------- The caller's side

    /// The source a file of a source directory with a sidecar is, or nothing.
    [[nodiscard]] auto source_at(const std::string& path) const -> std::optional<std::string>
    {
        const std::string key = file_key(path, root);
        if (key.starts_with(patch_prefix) || key.ends_with(".meta")
            || std::ranges::none_of(source_directories, [&](const std::string& directory) { return key.starts_with(directory); }))
        {
            return std::nullopt;
        }
        std::error_code error;
        if (!std::filesystem::is_regular_file(path_of(path), error) || !std::filesystem::exists(path_of(meta_path(path)), error))
        {
            return std::nullopt;
        }
        return path;
    }

    /// The sources a changed file concerns: those that read it, the source of a sidecar, a new source.
    void collect(const std::string& path)
    {
        const std::string key = file_key(path, root);
        if (key.starts_with(patch_prefix))
        {
            return;
        }
        if (const auto found = dependents.find(key); found != dependents.end())
        {
            for (const std::string& source_key : found->second)
            {
                waiting.emplace(source_key, sources.at(source_key));
            }
        }
        if (key.ends_with(".meta"))
        {
            const std::string source = path.substr(0, path.size() - 5);
            const std::string source_key = file_key(source, root);
            if (sources.contains(source_key))
            {
                waiting.emplace(source_key, sources.at(source_key));
            }
            else if (const std::optional<std::string> found = source_at(source))
            {
                waiting.emplace(source_key, *found);
            }
            return;
        }
        if (!dependents.contains(key))
        {
            if (const std::optional<std::string> found = source_at(path))
            {
                waiting.emplace(key, *found);
            }
        }
    }

    /// What @p source's last cook read replaces what it read before.
    void map_files(const std::string& source,
                   const std::vector<std::string>& files)
    {
        const std::string source_key = file_key(source, root);
        sources.emplace(source_key, source);
        if (const auto old = files_of.find(source_key); old != files_of.end())
        {
            for (const std::string& file : old->second)
            {
                if (const auto entry = dependents.find(file); entry != dependents.end())
                {
                    entry->second.erase(source_key);
                    if (entry->second.empty())
                    {
                        dependents.erase(entry);
                    }
                }
            }
        }
        std::vector<std::string>& keys = files_of[source_key];
        keys.clear();
        for (const std::string& file : files)
        {
            std::string key = file_key(file, root);
            dependents[key].insert(source_key);
            keys.push_back(std::move(key));
        }
        // The source and its sidecar always count (a source that failed read nothing yet).
        for (const std::string& own : {file_key(source, root), file_key(meta_path(source), root)})
        {
            dependents[own].insert(source_key);
            keys.push_back(own);
        }
    }

    /// A job's outcome: files mapped, failures reported, the patch pack mounted, reloads started.
    void apply(CookOutcome& result,
               HotReloadReport& report)
    {
        for (SourceOutcome& source : result.sources)
        {
            map_files(source.source, source.files);
            if (!result.reference)
            {
                ++report.sources_cooked;
                ++statistics.sources_cooked;
            }
            if (source.error)
            {
                ++statistics.failures;
                log_message(LogSeverity::WARNING, "gfx::assets::IMPORT", "hot reload: '{}' did not cook: {}: {} ({})", source.source, to_string(source.error->code),
                            source.error->message, source.error->path);
                report.failures.push_back(HotReloadFailure{.source = std::move(source.source), .error = std::move(*source.error)});
            }
        }
        if (result.reference)
        {
            reference_ended = true;
        }
        if (result.pack_error)
        {
            ++statistics.failures;
            report.failures.push_back(HotReloadFailure{.source = description.patch_directory, .error = std::move(*result.pack_error)});
        }
        if (result.pack.empty())
        {
            return;
        }

        // The new patch pack replaces the previous one; then the reloads (an added asset is found by requests from now on;
        // a reference that failed before its source existed is the application's to reload: its slot has no entry).
        const std::expected<MountHandle, MountError> mounted =
            description.filesystem->mount(MountDescription{.path = result.pack, .priority = description.patch_priority, .unbuffered = false});
        if (!mounted)
        {
            ++statistics.failures;
            report.failures.push_back(HotReloadFailure{.source = result.pack,
                                                       .error = ImportError{.code = ImportErrorCode::INPUT_OUTPUT,
                                                                            .message = std::format("the patch pack could not be mounted: {} ({})",
                                                                                                   to_string(mounted.error().code), mounted.error().detail),
                                                                            .path = result.pack}});
            return;
        }
        if (patch_mount)
        {
            description.filesystem->unmount(patch_mount);
        }
        patch_mount = *mounted;
        ++statistics.patches;
        statistics.assets_changed += result.changed.size();
        statistics.assets_added += result.added.size();
        if (description.manager != nullptr)
        {
            for (const std::vector<AssetKey>* keys : {&result.changed, &result.added})
            {
                for (const AssetKey& key : *keys)
                {
                    if (description.manager->reload(key.guid, key.variant))
                    {
                        ++report.reloads;
                        ++statistics.reloads;
                    }
                }
            }
        }
        report.changed = std::move(result.changed);
        report.added = std::move(result.added);
    }

    /// The sources waiting, as a job.
    auto take_waiting() -> Job
    {
        Job work;
        for (auto& [key, source] : waiting)
        {
            work.sources.push_back(std::move(source));
        }
        waiting.clear();
        return work;
    }
};

AssetHotReloader::AssetHotReloader(HotReloadDescription description)
    : m_state{std::make_unique<State>(std::move(description))}
{
    State& state = *m_state;
    std::vector<std::string> problems;
    if (state.description.filesystem == nullptr)
    {
        problems.emplace_back("no virtual filesystem to mount patch packs in");
    }
    if (state.description.patch_directory.empty())
    {
        problems.emplace_back("no patch directory");
    }
    for (const std::string& source : state.description.sources)
    {
        std::error_code error;
        if (!std::filesystem::exists(path_of(source), error))
        {
            problems.push_back(std::format("source '{}' does not exist", source));
        }
    }
    if (!problems.empty())
    {
        std::string listed;
        for (const std::string& problem : problems)
        {
            listed += listed.empty() ? problem : "; " + problem;
        }
        throw InvalidUsageError({.backend = BackendIdentity{AssetSubsystem::IMPORT},
                                 .operation = "AssetHotReloader::AssetHotReloader",
                                 .problem = listed,
                                 .suggestion = "give it the filesystem the manager reads, a patch directory and sources that exist"});
    }

    // Where relative paths start; the patch directory made, emptied of earlier runs' patch packs.
    state.root = state.description.cooker.root.empty() ? std::filesystem::current_path() : std::filesystem::absolute(path_of(state.description.cooker.root));
    const std::filesystem::path patches = path_of(state.description.patch_directory);
    std::filesystem::create_directories(patches);
    for (const auto& entry : std::filesystem::directory_iterator{patches})
    {
        const std::string name = utf8(entry.path().filename());
        if (name.starts_with("patch_") && name.ends_with(".gfxpack"))
        {
            std::error_code error;
            std::filesystem::remove(entry.path(), error);
        }
    }
    state.patch_prefix = file_key(state.description.patch_directory, state.root) + '/';

    // The sources (directories walked for files with a sidecar), and the directories watched.
    std::vector<std::string> directories = state.description.watcher.directories;
    Job reference{.reference = true};
    for (const std::string& source : state.description.sources)
    {
        const std::filesystem::path path = std::filesystem::absolute(path_of(source));
        if (std::filesystem::is_directory(path))
        {
            directories.push_back(utf8(path));
            state.source_directories.push_back(file_key(utf8(path), state.root) + '/');
            std::vector<std::string> found;
            for (const auto& entry : std::filesystem::recursive_directory_iterator{path})
            {
                const std::string file = utf8(entry.path());
                if (entry.is_regular_file() && entry.path().extension() != ".meta" && std::filesystem::exists(path_of(meta_path(file))))
                {
                    found.push_back(watched_path(entry.path()));
                }
            }
            std::ranges::sort(found);
            reference.sources.insert(reference.sources.end(), found.begin(), found.end());
        }
        else
        {
            directories.push_back(utf8(path.parent_path()));
            reference.sources.push_back(watched_path(path));
        }
    }
    for (const std::string& directory : state.description.watched)
    {
        directories.push_back(directory);
    }
    for (const std::string& directory : state.description.cooker.search_directories)
    {
        directories.push_back(directory);
    }
    // Each directory once, none inside another.
    std::vector<std::string> roots;
    for (const std::string& directory : directories)
    {
        roots.push_back(watched_path(path_of(directory)));
    }
    std::ranges::sort(roots);
    std::vector<std::string> outermost;
    for (const std::string& directory : roots)
    {
        if (std::ranges::none_of(outermost, [&](const std::string& outer) { return directory == outer || directory.starts_with(outer + '/'); }))
        {
            outermost.push_back(directory);
        }
    }
    FileWatcherDescription watching = state.description.watcher;
    watching.directories = std::move(outermost);
    state.watcher = std::make_unique<FileWatcher>(std::move(watching));
    for (const std::string& source : reference.sources)
    {
        state.sources.emplace(file_key(source, state.root), source);
    }
    state.statistics.sources = static_cast<std::uint32_t>(state.sources.size());

    // The reference cook, on the cook thread or here.
    if (state.description.background)
    {
        state.job = std::move(reference);
        state.thread = std::jthread{[&state] { state.run(); }};
        return;
    }
    CookOutcome result = state.cook(reference);
    HotReloadReport ignored;
    state.apply(result, ignored);
}

AssetHotReloader::~AssetHotReloader()
{
    State& state = *m_state;
    {
        const std::scoped_lock lock{state.mutex};
        state.stopping = true;
    }
    state.wake.notify_all();
    if (state.thread.joinable())
    {
        state.thread.join();
    }
}

auto
AssetHotReloader::poll() -> HotReloadReport
{
    State& state = *m_state;
    HotReloadReport report;

    // What changed, as sources to cook.
    state.changed_files.clear();
    state.watcher->poll(state.changed_files);
    state.statistics.files_changed += state.changed_files.size();
    for (const std::string& file : state.changed_files)
    {
        state.collect(file);
    }

    // A cook that ended (in the background), or the waiting sources cooked here.
    if (state.description.background)
    {
        std::optional<CookOutcome> result;
        {
            const std::scoped_lock lock{state.mutex};
            result = std::exchange(state.outcome, std::nullopt);
        }
        if (result)
        {
            state.apply(*result, report);
        }
        if (state.reference_ended && !state.waiting.empty())
        {
            const std::scoped_lock lock{state.mutex};
            if (!state.job && !state.cooking && !state.outcome)
            {
                state.job = state.take_waiting();
                state.wake.notify_one();
            }
        }
    }
    else if (!state.waiting.empty())
    {
        CookOutcome result = state.cook(state.take_waiting());
        state.apply(result, report);
    }
    state.statistics.sources = static_cast<std::uint32_t>(state.sources.size());
    return report;
}

auto
AssetHotReloader::busy() const noexcept -> bool
{
    const State& state = *m_state;
    const std::scoped_lock lock{state.mutex};
    return state.job.has_value() || state.cooking || state.outcome.has_value() || !state.waiting.empty();
}

auto
AssetHotReloader::ready() const noexcept -> bool
{
    return m_state->reference_ended;
}

auto
AssetHotReloader::statistics() const noexcept -> HotReloadStatistics
{
    return m_state->statistics;
}

} // namespace gfx::assets
