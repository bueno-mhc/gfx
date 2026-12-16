/// @file manager.cppm
/// @brief The asset manager: typed, non-blocking requests deduplicated by (GUID, variant, type); strong references and
///        weak handles; bundles; coroutine loads; the pipeline (fetch, decode, dependencies, GPU upload) under budgets;
///        one pump per frame on the owning thread.
///
/// @code
/// AssetManager manager{AssetManagerDescription{.source = &source, .jobs = &scheduler, .gpu = &sink}};
/// manager.register_type<Texture>();
///
/// AssetReference<Texture> texture = manager.request<Texture>(guid, {.priority = RequestPriority::HIGH, .deadline_frames = 3});
/// const Texture& view = manager.get(texture);   // never null: the placeholder until READY
/// AssetState state = manager.state(texture);    // QUEUED ... READY / LOAD_FAILED
///
/// Bundle bundle = manager.request_bundle(guids, RequestPriority::CRITICAL);  // load, observe, pin as a unit
/// BundleProgress progress = manager.progress(bundle);
///
/// Task<AssetReference<Mesh>> loading = manager.load_async<Mesh>(guid);       // tools, loading screens
/// manager.pump(frame_index);                                                  // owning thread, once per frame
/// @endcode
///
/// **Threading.** request(), request_batch(), request_bundle(), get(), state(), error(), progress() and the references'
/// copies and destructions may run on any thread, without locks: resolving a handle is one atomic load and a generation
/// compare (wait-free); a request locates its asset in the source (a lookup in its table of contents) and takes a
/// reference on the slot in that entry's word (deduplication: one slot per source entry), or puts a new slot there with one
/// compare-and-swap, taken from a lock-free free list and pushed onto the pending stack with one more (a batch: one for
/// all). pump() runs on one thread (the
/// owning thread, the first to call it), once per frame: it starts jobs on the job scheduler within budgets, publishes
/// what they finished, resumes coroutines, reclaims what was evicted frames ago. Workers write only their asset's own
/// payload and error; no callback runs on a worker. A pointer get() returned stays valid until the end of the frame it was
/// taken in (an evicted asset's memory is reused AssetManagerConfiguration::reclamation_frames frames later); hold an
/// AssetReference to keep an asset longer.
///
/// **Pipeline.** QUEUED → READING (the fetch: an asynchronous source's IO stage — the manager's IO thread, or pump() when
/// it has none — sorts, merges and submits reads; a synchronous source is read by the decoding job) → DECODING (a job on
/// the scheduler: decompression and decode) → UPLOADING (decoded: waiting for its hard dependencies, then its GPU upload
/// within the frame's upload budget, then the GPU fence of its copies) → READY. Dependencies the source declares are
/// requested when an asset starts loading, at its priority (soft ones at LOW at most), held while it lives and released
/// with it; a hard dependency that fails fails the asset (DEPENDENCY_FAILED), a chain deeper than MAXIMUM_DEPENDENCY_DEPTH
/// too (DEPENDENCY_DEPTH: a cycle). Every stage's latency is recorded (latency()).
///
/// **Budgets and residency.** CPU memory (each asset's memory_bytes(), else its cooked size; the cooked size reserved while
/// it loads) and GPU memory (what upload() reports) are counted per type and in total; an admission or upload over a budget
/// first evicts cached unreferenced assets (those only ever requested at PREFETCH first, then least recently released),
/// then waits (CRITICAL requests go over: counted as overcommits). IO bytes and uploads per frame are budgets of their
/// own. The manager is a ResidencyProvider (its cached assets) for a ResidencyGovernor. pump() calls taking longer than
/// the stall threshold are counted and logged (INFORMATION).
///
/// **Lifetime.** Zero-reference assets stay cached (READY or LOAD_FAILED) until evicted (evict_unreferenced(), budgets, a
/// governor), unless pinned. A request dropped before its job started costs nothing (it is cancelled). References and
/// handles must not outlive their manager; neither may its source, scheduler or GPU sink.
///
/// **Hot reload.** reload() loads an asset again from its source (which may now hold other bytes: a patch pack mounted
/// above the shipped ones, a MemoryAssetSource entry replaced) into a second, hidden slot, through the same pipeline —
/// fetch, decode, dependencies, upload, fence — and, once that version is READY, puts its payload in place of the old one
/// behind the same handle (one atomic store of the slot's hot word): references, handles and bundles keep working, get()
/// returns the new version from then on. The old version is destroyed reclamation_frames frames later (its GPU part
/// released through the sink, its dependencies released then), like an evicted asset. A new version that fails leaves the
/// old one in place (READY); a LOAD_FAILED asset that reloads becomes READY. reloads() lists the reloads that ended in the
/// last pump, so that what derived data from an asset (a bindless index, a font library's atlas) can follow.
export module gfx.assets.core:manager;

import std;
import gfx.core.handles;
import gfx.core.jobs;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.foundation;
import :gpu;
import :types;
import :source;
import :residency;

export namespace gfx::assets
{

/// @brief How a request is served.
struct RequestOptions
{
    RequestPriority priority = RequestPriority::NORMAL; ///< Urgency (a duplicate request with a more urgent one raises it).
    std::uint32_t deadline_frames = 0;                  ///< Wanted READY within this many frames (0: no deadline).
    std::uint32_t variant = 0;                          ///< The variant (platform, quality tier, language).
};

/// @brief Memory and work a manager may use (0: no limit).
struct AssetBudgets
{
    std::uint64_t cpu_bytes = 0;              ///< CPU memory of its assets (see the file's description).
    std::uint64_t gpu_bytes = 0;              ///< GPU memory of its assets.
    std::uint64_t io_bytes_per_frame = 0;     ///< Cooked bytes whose loads start per pump (at least one load a pump).
    std::uint64_t upload_bytes_per_frame = 0; ///< Staging bytes uploads may use per pump (at least one allocation a pump).
    std::uint32_t uploads_per_frame = 0;      ///< upload() calls per pump.
};

/// @brief Limits of a manager.
struct AssetManagerConfiguration
{
    std::uint32_t maximum_assets = DEFAULT_MAXIMUM_ASSETS;         ///< Live and cached assets at once (slots).
    std::uint32_t jobs_in_flight = 0;                              ///< Decode jobs at once (0: twice the scheduler's concurrency).
    std::uint32_t fetches_in_flight = DEFAULT_IO_QUEUE_DEPTH;      ///< Asynchronous sources: fetches at once (besides the jobs).
    std::uint32_t dispatches_per_frame = 0;                        ///< Loads started per pump (0: as many as the limits allow).
    std::uint32_t reclamation_frames = DEFAULT_RECLAMATION_FRAMES; ///< Frames between eviction and reuse of memory.
    AssetBudgets budgets{};                                        ///< Memory and work per frame.
    bool io_thread = true;                                         ///< Asynchronous sources: an IO thread drives the fetches
                                                                   ///< (false: pump() does, between frames).
    std::chrono::microseconds stall_threshold = DEFAULT_STALL_THRESHOLD; ///< pump() calls longer than it count as stalls.
    bool measure_requests = false;                                 ///< Also time every request (stalls above the threshold).
};

/// @brief What a manager is made of.
struct AssetManagerDescription
{
    AssetManagerConfiguration configuration{}; ///< Limits.
    AssetSource* source = nullptr;             ///< Where cooked bytes come from (required; outlives the manager).
    JobScheduler* jobs = nullptr;              ///< Where decode jobs run (nullptr: where the bytes arrive — the IO thread, or the
                                               ///< owning thread in pump()).
    GpuSink* gpu = nullptr;                    ///< Where GPU parts go (nullptr: types with a GPU part are READY without one).
};

/// @brief Counts since the manager was made, and what is in it now.
struct AssetManagerStatistics
{
    std::uint64_t frame = 0;               ///< The last frame pumped.
    std::uint64_t requests = 0;            ///< Requests made (each member of a batch or bundle counts).
    std::uint64_t deduplicated = 0;        ///< Requests served by an asset requested before.
    std::uint64_t capacity_failures = 0;   ///< Requests refused because the table was full.
    std::uint64_t stale_handles = 0;       ///< Resolutions of a handle whose slot holds another asset now.
    std::uint64_t placeholders_served = 0; ///< get() calls answered with the placeholder (not READY yet, or LOAD_FAILED).
    std::uint64_t started = 0;             ///< Jobs started.
    std::uint64_t ready = 0;               ///< Assets published READY.
    std::uint64_t failed = 0;              ///< Assets published LOAD_FAILED.
    std::uint64_t cancelled = 0;           ///< Requests dropped before their job started.
    std::uint64_t evicted = 0;             ///< Unreferenced assets evicted.
    std::uint64_t deadlines_missed = 0;    ///< Assets READY after their deadline.
    std::uint32_t live_assets = 0;         ///< Slots holding an asset (any state but reclaimed).
    std::uint32_t queued = 0;              ///< Assets waiting for a job.
    std::uint32_t in_flight = 0;           ///< Jobs running.
    std::uint32_t unreferenced = 0;        ///< Cached assets nobody references (eviction candidates).
    std::uint32_t waiting_coroutines = 0;  ///< Coroutines suspended on an asset.
    std::uint32_t slots_allocated = 0;     ///< Slots whose memory is allocated (chunks of ASSET_TABLE_CHUNK_SLOTS).
    std::uint64_t metadata_bytes = 0;      ///< Memory of the table, entry words, load records, chunk pointers and error messages
                                           ///< (payloads excluded).
    std::uint64_t bytes_dispatched = 0;    ///< Cooked bytes of the loads started.
    std::uint64_t dependency_requests = 0; ///< Dependencies requested by loading assets (also counted in requests).
    std::uint64_t dependency_failures = 0; ///< Assets failed because of a dependency (DEPENDENCY_FAILED, DEPENDENCY_DEPTH).
    std::uint64_t uploads = 0;             ///< upload() calls.
    std::uint64_t upload_deferrals = 0;    ///< upload() calls that returned DEFERRED, and uploads put off by the GPU budget.
    std::uint64_t budget_deferrals = 0;    ///< Loads put off by a budget (CPU memory, IO bytes per frame).
    std::uint64_t overcommits = 0;         ///< CRITICAL loads and uploads admitted over a budget.
    std::uint64_t budget_evictions = 0;    ///< Assets evicted to make room (budgets, shrink()).
    std::uint64_t stalls = 0;              ///< pump() calls (and timed requests) above the stall threshold.
    std::chrono::nanoseconds longest_pump{}; ///< The longest pump() call.
    std::uint64_t cpu_bytes = 0;           ///< CPU memory counted now (estimates of loads in flight included).
    std::uint64_t gpu_bytes = 0;           ///< GPU memory counted now.
    std::uint32_t fetching = 0;            ///< Loads in their fetch (asynchronous sources).
    std::uint32_t waiting_dependencies = 0; ///< Decoded assets waiting for hard dependencies.
    std::uint32_t uploading = 0;           ///< Decoded assets waiting for their upload.
    std::uint32_t fenced = 0;              ///< Uploaded assets waiting for the GPU.
    std::uint32_t pinned = 0;              ///< Assets pinned.
    std::uint64_t reloads_started = 0;     ///< Reloads started (reload(), and those asked for while loading or reloading).
    std::uint64_t reloads = 0;             ///< Reloads whose new version replaced the old one.
    std::uint64_t reload_failures = 0;     ///< Reloads whose new version failed (the old one stayed).
    std::uint32_t reloading = 0;           ///< Reloads running (each holds a second slot, counted in live_assets).
};

/// @brief How far a bundle is.
struct BundleProgress
{
    std::uint32_t ready = 0;       ///< Members READY.
    std::uint32_t failed = 0;      ///< Members LOAD_FAILED (or refused: unknown GUID, full table).
    std::uint32_t total = 0;       ///< Members.
    std::uint64_t bytes_ready = 0; ///< Cooked bytes of the READY members.
    std::uint64_t bytes_total = 0; ///< Cooked bytes of the members located so far.

    /// @brief Whether every member is READY or LOAD_FAILED.
    [[nodiscard]] constexpr auto complete() const noexcept -> bool
    {
        return ready + failed == total;
    }
};

/// @brief What the manager knows of one asset (debug views; owning thread).
struct AssetInformation
{
    AssetGuid guid{};                                   ///< Its GUID.
    std::uint32_t variant = 0;                          ///< Its variant.
    std::string_view type{};                            ///< Its type's name.
    AssetState state = AssetState::UNLOADED;            ///< Its state.
    RequestPriority priority = RequestPriority::NORMAL; ///< The most urgent priority it was requested with.
    std::uint32_t references = 0;                       ///< Strong references.
    std::uint64_t bytes = 0;                            ///< Its cooked bytes (once located).
    AssetError error{};                                 ///< Why it failed (LOAD_FAILED only).
    std::uint64_t requested_frame = 0;                  ///< The frame its first request was filed in.
    std::uint64_t ready_frame = 0;                      ///< The frame it was published in (READY or LOAD_FAILED; 0 in other states).
    std::uint64_t cpu_bytes = 0;                        ///< CPU memory counted for it.
    std::uint64_t gpu_bytes = 0;                        ///< GPU memory counted for it.
    std::uint32_t dependencies = 0;                     ///< Dependencies it holds.
    std::uint32_t depth = 0;                            ///< Its depth in the dependency graph (0: requested directly).
    bool pinned = false;                                ///< Whether it is pinned.
    std::uint32_t version = 0;                          ///< Reloads that replaced it (0: the version first loaded).
    bool reloading = false;                             ///< Whether a reload of it runs.
};

/// @brief A reload that ended (AssetManager::reloads()).
struct AssetReload
{
    UntypedAssetHandle handle{}; ///< The asset (the same handle before and after).
    AssetGuid guid{};            ///< Its GUID.
    std::uint32_t variant = 0;   ///< Its variant.
    AssetTypeId type{};          ///< Its type.
    std::uint32_t version = 0;   ///< Its version now (unchanged when the reload failed).
    AssetError error{};          ///< Why the new version was refused (code NONE: it replaced the old one).
};

class AssetManager;

/// @brief A strong reference to an asset of any type: while one exists, the asset is not evicted.
class UntypedAssetReference
{
public:
    /// @brief An empty reference.
    UntypedAssetReference() noexcept = default;

    UntypedAssetReference(const UntypedAssetReference& other) noexcept;
    UntypedAssetReference(UntypedAssetReference&& other) noexcept;
    auto operator=(const UntypedAssetReference& other) noexcept -> UntypedAssetReference&;
    auto operator=(UntypedAssetReference&& other) noexcept -> UntypedAssetReference&;
    ~UntypedAssetReference();

    /// @brief The asset's handle (null for an empty reference).
    [[nodiscard]] auto handle() const noexcept -> UntypedAssetHandle
    {
        return m_handle;
    }

    /// @brief Its manager (nullptr for an empty reference).
    [[nodiscard]] auto manager() const noexcept -> AssetManager*
    {
        return m_manager;
    }

    /// @brief Whether it references an asset (false when empty, or when its request was refused: a full table).
    [[nodiscard]] auto is_valid() const noexcept -> bool
    {
        return m_manager != nullptr && m_handle.is_valid();
    }

    /// @brief Same as is_valid().
    [[nodiscard]] explicit operator bool() const noexcept
    {
        return is_valid();
    }

    /// @brief Releases the asset (the reference becomes empty).
    void reset() noexcept;

private:
    friend class AssetManager;

    /// Adopts one reference the manager took for the caller.
    UntypedAssetReference(AssetManager* manager,
                          UntypedAssetHandle handle) noexcept
        : m_manager{manager}
        , m_handle{handle}
    {
    }

private:
    AssetManager* m_manager = nullptr;
    UntypedAssetHandle m_handle{};
};

/// @brief A strong reference to an asset of type @p Type.
template<class Type>
class AssetReference
{
public:
    /// @brief An empty reference.
    AssetReference() noexcept = default;

    /// @brief The asset's typed handle (weak; null for an empty reference).
    [[nodiscard]] auto handle() const noexcept -> AssetHandle<Type>;

    /// @brief The same reference, untyped.
    [[nodiscard]] auto untyped() const noexcept -> const UntypedAssetReference&
    {
        return m_reference;
    }

    /// @brief Whether it references an asset.
    [[nodiscard]] auto is_valid() const noexcept -> bool
    {
        return m_reference.is_valid();
    }

    /// @brief Same as is_valid().
    [[nodiscard]] explicit operator bool() const noexcept
    {
        return is_valid();
    }

    /// @brief Releases the asset (the reference becomes empty).
    void reset() noexcept
    {
        m_reference.reset();
    }

private:
    friend class AssetManager;

    explicit AssetReference(UntypedAssetReference reference) noexcept
        : m_reference{std::move(reference)}
    {
    }

private:
    UntypedAssetReference m_reference{};
};

/// @brief Assets requested together: loaded, observed (AssetManager::progress()) and kept as a unit.
class Bundle
{
public:
    /// @brief An empty bundle.
    Bundle() = default;

    Bundle(Bundle&&) noexcept = default;
    auto operator=(Bundle&&) noexcept -> Bundle& = default;
    Bundle(const Bundle&) = delete;
    auto operator=(const Bundle&) -> Bundle& = delete;
    ~Bundle() = default;

    /// @brief Members (empty references for refused ones: unknown GUID, unregistered type, full table).
    [[nodiscard]] auto references() const noexcept -> std::span<const UntypedAssetReference>
    {
        return m_references;
    }

    /// @brief Members.
    [[nodiscard]] auto size() const noexcept -> std::size_t
    {
        return m_references.size();
    }

    /// @brief Releases every member; its storage is kept for request_bundle() into it.
    void clear() noexcept
    {
        m_references.clear();
    }

    /// @brief Room for @p count members: request_bundle() into it allocates nothing while its old and new members fit.
    void reserve(std::size_t count)
    {
        m_references.reserve(count);
    }

private:
    friend class AssetManager;

private:
    std::vector<UntypedAssetReference> m_references{};
};

/// @brief Awaitable: resumes the awaiting coroutine (in the owning thread's pump()) once its asset is READY or LOAD_FAILED
///        (or its handle is stale). Made by AssetManager::completion(); awaited on the owning thread.
class AssetCompletion
{
public:
    AssetCompletion(AssetManager& manager,
                    UntypedAssetHandle handle) noexcept
        : m_manager{&manager}
        , m_handle{handle}
    {
    }

    AssetCompletion(const AssetCompletion&) = delete;
    auto operator=(const AssetCompletion&) -> AssetCompletion& = delete;

    /// @brief Stops waiting (a coroutine destroyed while suspended here).
    ~AssetCompletion();

    /// @brief Whether the asset is READY or LOAD_FAILED already (or the handle stale).
    [[nodiscard]] auto await_ready() const noexcept -> bool;

    /// @brief Waits in the manager's list until a pump() publishes the asset.
    void await_suspend(std::coroutine_handle<> coroutine);

    void await_resume() const noexcept
    {
    }

private:
    friend class AssetManager;

private:
    AssetManager* m_manager = nullptr;
    UntypedAssetHandle m_handle{};
    std::coroutine_handle<> m_coroutine{};
    AssetCompletion* m_previous = nullptr;
    AssetCompletion* m_next = nullptr;
    bool m_waiting = false; ///< In one of the manager's lists (waiting, or about to be resumed).
    bool m_ready = false;   ///< In the list of those about to be resumed.
};

/// @brief The asset manager (see the file's description).
class AssetManager final : public ResidencyProvider, private HandleIssuer
{
public:
    /// @throws AssetManagerError when the description cannot work (no source, limits out of range).
    explicit AssetManager(AssetManagerDescription description);

    /// @brief Stops the IO stage (fetches in flight completed and dropped), waits for the jobs in flight, releases the GPU
    ///        parts (through the sink, which outlives the manager), destroys every asset and placeholder, and logs
    ///        (gfx.core.log, WARNING) the assets still referenced: references must not outlive the manager.
    ~AssetManager() override;

    AssetManager(const AssetManager&) = delete;
    auto operator=(const AssetManager&) -> AssetManager& = delete;

    /// @brief Registers asset type @p Type: its placeholder is made now. Before the requests that name it.
    /// @throws AssetManagerError when registered already, when MAXIMUM_ASSET_TYPES types are, or when its id collides.
    template<AssetType Type>
    void register_type(AssetTypeOptions options = {})
    {
        register_type_operations(asset_type_operations<Type>(), options);
    }

    /// @brief Whether type @p Type is registered.
    template<AssetType Type>
    [[nodiscard]] auto is_registered() const noexcept -> bool
    {
        return find_type(asset_type_id<Type>()) != NO_ASSET_TYPE;
    }

    /// @brief Requests @p guid as a @p Type (deduplicated by source entry: GUID and variant). Any thread; never blocks.
    /// @return A strong reference; empty when the table is full (statistics().capacity_failures).
    /// @throws AssetManagerError when @p Type is not registered.
    template<AssetType Type>
    [[nodiscard]] auto request(AssetGuid guid,
                               const RequestOptions& options = {}) -> AssetReference<Type>
    {
        const std::uint8_t type = registered_type(asset_type_id<Type>(), "AssetManager::request");
        return AssetReference<Type>{UntypedAssetReference{this, request_one(type, guid, options)}};
    }

    /// @brief Requests every GUID of @p guids as a @p Type: the new ones enter the pending stack with one atomic
    ///        operation. @p references receives one reference per GUID (same size).
    template<AssetType Type>
    void request_batch(std::span<const AssetGuid> guids,
                       const RequestOptions& options,
                       std::span<AssetReference<Type>> references)
    {
        const std::uint8_t type = registered_type(asset_type_id<Type>(), "AssetManager::request_batch");
        check_batch_size(guids.size(), references.size());
        for_each_requested(type, guids, options, [&](std::size_t index, UntypedAssetHandle handle)
                           { references[index] = AssetReference<Type>{UntypedAssetReference{this, handle}}; });
    }

    /// @brief Requests @p guids whatever their types (located through the source): members kept until the bundle goes.
    ///        A GUID the source does not know, or of an unregistered type, is a refused (empty) member.
    [[nodiscard]] auto request_bundle(std::span<const AssetGuid> guids,
                                      RequestPriority priority = RequestPriority::NORMAL,
                                      std::uint32_t variant = 0) -> Bundle;

    /// @brief As above, into @p bundle: its members are replaced — the new ones taken before the old ones are released, so an
    ///        asset in both stays referenced throughout — and its storage is kept: no allocation once it has room for its old
    ///        members and the new ones (a bundle cleared, or asked again for the same GUIDs, needs twice their count).
    void request_bundle(std::span<const AssetGuid> guids,
                        Bundle& bundle,
                        RequestPriority priority = RequestPriority::NORMAL,
                        std::uint32_t variant = 0);

    /// @brief How far @p bundle is. Any thread.
    [[nodiscard]] auto progress(const Bundle& bundle) const noexcept -> BundleProgress;

    /// @brief The asset, or its type's placeholder until it is READY (or when LOAD_FAILED, or the handle stale). Any thread;
    ///        wait-free. Precondition: @p Type is registered. The reference stays valid until the end of the frame.
    template<AssetType Type>
    [[nodiscard]] auto get(AssetHandle<Type> handle) const noexcept -> const Type&
    {
        const void* payload = resolve(untyped(handle));
        if (payload == nullptr)
        {
            payload = placeholder_of(asset_type_id<Type>());
        }
        return *static_cast<const Type*>(payload);
    }

    /// @brief Same as get(reference.handle()).
    template<AssetType Type>
    [[nodiscard]] auto get(const AssetReference<Type>& reference) const noexcept -> const Type&
    {
        return get(reference.handle());
    }

    /// @brief The asset's state (UNLOADED for a null or stale handle). Any thread.
    [[nodiscard]] auto state(UntypedAssetHandle handle) const noexcept -> AssetState;

    /// @brief @p handle as a handle of @p Type when it names an asset of that type, else null: the typed view of a
    ///        dependency's handle (DecodeInput::dependencies, a material's textures). Any thread.
    template<AssetType Type>
    [[nodiscard]] auto handle_as(UntypedAssetHandle handle) const noexcept -> AssetHandle<Type>
    {
        return holds_type(handle, asset_type_id<Type>()) ? typed<Type>(handle) : AssetHandle<Type>{};
    }

    /// @brief Same as state(untyped handle).
    template<class Type>
    [[nodiscard]] auto state(AssetHandle<Type> handle) const noexcept -> AssetState
    {
        return state(untyped(handle));
    }

    /// @brief Same as state(reference's handle).
    template<class Type>
    [[nodiscard]] auto state(const AssetReference<Type>& reference) const noexcept -> AssetState
    {
        return state(reference.untyped().handle());
    }

    /// @brief Same as state(reference's handle).
    [[nodiscard]] auto state(const UntypedAssetReference& reference) const noexcept -> AssetState
    {
        return state(reference.handle());
    }

    /// @brief Why the asset LOAD_FAILED (code NONE otherwise; CAPACITY_EXCEEDED for a null handle). Any thread.
    [[nodiscard]] auto error(UntypedAssetHandle handle) const noexcept -> AssetError;

    /// @brief Same as error(reference's handle).
    template<class Type>
    [[nodiscard]] auto error(const AssetReference<Type>& reference) const noexcept -> AssetError
    {
        return error(reference.untyped().handle());
    }

    /// @brief Requests @p guid and completes, on the owning thread, once it is READY or LOAD_FAILED. Call it on the owning
    ///        thread; drive the task by pumping.
    template<AssetType Type>
    [[nodiscard]] auto load_async(AssetGuid guid,
                                  RequestOptions options = {}) -> Task<AssetReference<Type>>;

    /// @brief Awaitable completing when @p handle's asset is READY or LOAD_FAILED (see AssetCompletion).
    [[nodiscard]] auto completion(UntypedAssetHandle handle) noexcept -> AssetCompletion
    {
        return AssetCompletion{*this, handle};
    }

    /// @brief One frame of work on the owning thread (the first thread to call it): reclaims what was evicted
    ///        reclamation_frames ago, publishes finished jobs, files new requests and drops cancelled ones, starts jobs
    ///        within the budgets, resumes coroutines. Never waits for a job.
    /// @param frame The frame index (increasing).
    /// @throws InvalidUsageError when called from another thread, or from a coroutine pump() resumed.
    void pump(std::uint64_t frame);

    /// @brief Evicts up to @p maximum unreferenced assets, least recently released first; their memory is reused
    ///        reclamation_frames frames later. Owning thread. Returns how many were evicted.
    auto evict_unreferenced(std::uint32_t maximum) -> std::uint32_t;

    /// @brief Replaces the GUID redirects every later request follows. Owning thread.
    void set_redirects(AssetRedirects redirects);

    /// @brief Keeps @p handle's asset loaded while pinned (never evicted, whoever references it): false when the handle is
    ///        stale. Owning thread. Pins count: unpin() as often.
    auto pin(UntypedAssetHandle handle) -> bool;

    /// @brief Undoes one pin() of @p handle's asset: false when it was not pinned. Owning thread.
    auto unpin(UntypedAssetHandle handle) -> bool;

    /// @brief Same as pin(reference's handle).
    template<class Type>
    auto pin(const AssetReference<Type>& reference) -> bool
    {
        return pin(reference.untyped().handle());
    }

    /// @brief Same as unpin(reference's handle).
    template<class Type>
    auto unpin(const AssetReference<Type>& reference) -> bool
    {
        return unpin(reference.untyped().handle());
    }

    /// @brief Same as pin(untyped handle).
    template<class Type>
    auto pin(AssetHandle<Type> handle) -> bool
    {
        return pin(untyped(handle));
    }

    /// @brief Same as unpin(untyped handle).
    template<class Type>
    auto unpin(AssetHandle<Type> handle) -> bool
    {
        return unpin(untyped(handle));
    }

    /// @brief Loads @p handle's asset again from its source and puts the new version in place of the old one once it is
    ///        READY (see the file's description). An asset still loading, or already reloading, reloads after that.
    ///        Owning thread.
    /// @return False when the handle is null or stale or its asset is being evicted (nothing to reload).
    auto reload(UntypedAssetHandle handle) -> bool;

    /// @brief Reloads the asset of @p guid and @p variant the manager holds (redirects followed): false when it holds
    ///        none. Owning thread.
    auto reload(AssetGuid guid,
                std::uint32_t variant = 0) -> bool;

    /// @brief Same as reload(reference's handle).
    template<class Type>
    auto reload(const AssetReference<Type>& reference) -> bool
    {
        return reload(reference.untyped().handle());
    }

    /// @brief Same as reload(untyped handle).
    template<class Type>
    auto reload(AssetHandle<Type> handle) -> bool
    {
        return reload(untyped(handle));
    }

    /// @brief The reloads that ended during the last pump(), in the order they ended. Owning thread; valid until the
    ///        next pump().
    [[nodiscard]] auto reloads() const noexcept -> std::span<const AssetReload>;

    /// @brief Latencies of stage @p stage over every asset READY so far. Any thread.
    [[nodiscard]] auto latency(LatencyStage stage) const noexcept -> LatencySummary;

    /// @brief Total latencies (request to READY) of the assets requested at @p priority (their most urgent). Any thread.
    [[nodiscard]] auto latency(RequestPriority priority) const noexcept -> LatencySummary;

    /// @brief Total latencies of the assets of type @p Type. Any thread.
    template<AssetType Type>
    [[nodiscard]] auto latency() const noexcept -> LatencySummary
    {
        return type_latency(asset_type_id<Type>());
    }

    /// @brief Forgets every latency recorded (a benchmark's warm-up). Owning thread.
    void clear_latencies() noexcept;

    /// @brief "assets".
    [[nodiscard]] auto residency_name() const noexcept -> std::string_view override;

    /// @brief CPU or GPU memory counted for its assets.
    [[nodiscard]] auto usage(MemoryTier tier) const noexcept -> std::uint64_t override;

    /// @brief Evicts cached unreferenced assets holding @p tier memory (PREFETCH-only ones first, then least recently
    ///        released) until about @p bytes are given back (owning thread; 0 elsewhere).
    auto shrink(MemoryTier tier,
                std::uint64_t bytes,
                ResidencyPressure pressure) noexcept -> std::uint64_t override;

    /// @brief Counts and current contents. Any thread (consistent once the owning thread is between pumps).
    [[nodiscard]] auto statistics() const noexcept -> AssetManagerStatistics;

    /// @brief What the manager knows of @p handle's asset (std::nullopt when null or stale). Owning thread.
    [[nodiscard]] auto information(UntypedAssetHandle handle) const -> std::optional<AssetInformation>;

    /// @brief The last frame pumped.
    [[nodiscard]] auto frame() const noexcept -> std::uint64_t;

    /// @brief Its limits (jobs_in_flight resolved).
    [[nodiscard]] auto configuration() const noexcept -> const AssetManagerConfiguration&;

private:
    friend class UntypedAssetReference;
    friend class AssetCompletion;
    template<class>
    friend class AssetReference;

    struct State;

    void register_type_operations(const AssetTypeOperations& operations,
                                  const AssetTypeOptions& options);
    [[nodiscard]] auto find_type(AssetTypeId type) const noexcept -> std::uint8_t;
    [[nodiscard]] auto registered_type(AssetTypeId type,
                                       std::string_view operation) const -> std::uint8_t;
    [[nodiscard]] auto request_one(std::uint8_t type,
                                   AssetGuid guid,
                                   const RequestOptions& options) noexcept -> UntypedAssetHandle;
    void request_many(std::uint8_t type,
                      std::span<const AssetGuid> guids,
                      const RequestOptions& options,
                      std::span<UntypedAssetHandle> handles) noexcept;
    static void check_batch_size(std::size_t guids,
                                 std::size_t references);
    [[nodiscard]] auto resolve(UntypedAssetHandle handle) const noexcept -> const void*;
    [[nodiscard]] auto placeholder_of(AssetTypeId type) const noexcept -> const void*;
    [[nodiscard]] auto type_latency(AssetTypeId type) const noexcept -> LatencySummary;
    void add_reference(UntypedAssetHandle handle) noexcept;
    void release_reference(UntypedAssetHandle handle) noexcept;
    void wait(AssetCompletion& completion);
    void stop_waiting(AssetCompletion& completion) noexcept;

    /// Requests @p guids in batches of a fixed size (no allocation), calling @p receive(index, handle) for each.
    template<class Receive>
    void for_each_requested(std::uint8_t type,
                            std::span<const AssetGuid> guids,
                            const RequestOptions& options,
                            Receive&& receive)
    {
        std::array<UntypedAssetHandle, 64> handles{};
        for (std::size_t first = 0; first < guids.size(); first += handles.size())
        {
            const std::size_t count = std::min(handles.size(), guids.size() - first);
            request_many(type, guids.subspan(first, count), options, std::span{handles}.first(count));
            for (std::size_t index = 0; index < count; ++index)
            {
                receive(first + index, handles[index]);
            }
        }
    }

    [[nodiscard]] auto holds_type(UntypedAssetHandle handle,
                                  AssetTypeId type) const noexcept -> bool;

    template<class Type>
    [[nodiscard]] static auto untyped(AssetHandle<Type> handle) noexcept -> UntypedAssetHandle
    {
        if (!handle)
        {
            return UntypedAssetHandle{};
        }
        return UntypedAssetHandle::create(handle_key(), handle.index(handle_key()), handle.generation(handle_key()));
    }

    template<class Type>
    [[nodiscard]] static auto typed(UntypedAssetHandle handle) noexcept -> AssetHandle<Type>
    {
        if (!handle)
        {
            return AssetHandle<Type>{};
        }
        return AssetHandle<Type>::create(handle_key(), handle.index(handle_key()), handle.generation(handle_key()));
    }

private:
    std::unique_ptr<State> m_state;
};

// ================================================================================================= Inline definitions

template<class Type>
auto
AssetReference<Type>::handle() const noexcept -> AssetHandle<Type>
{
    return AssetManager::typed<Type>(m_reference.handle());
}

template<AssetType Type>
auto
AssetManager::load_async(AssetGuid guid,
                         RequestOptions options) -> Task<AssetReference<Type>>
{
    // Requested at once (the task starts eagerly); resumed by a later pump() when the asset is published.
    AssetReference<Type> reference = request<Type>(guid, options);
    co_await completion(reference.untyped().handle());
    co_return std::move(reference);
}

} // namespace gfx::assets
