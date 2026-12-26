/// @file provider.cppm
/// @brief Streaming of virtualized geometry (docs/asset-manager-design.md §8, docs/asset-formats.md "Virtualized-geometry page
///        tables"): GeometryPageProvider keeps the pages the application's traversal asks for resident in a pool of slots on the
///        GPU, and a page table telling the traversal where each page is — or that it is not resident, in which case the
///        traversal counts its groups as coarse enough and draws the coarser clusters made of their simplification: drawing never
///        waits, and every set of resident pages draws each part of the surface once (no hole, no crack).
///
/// **Frame.** The application's traversal reports the pages it wanted (GeometryFeedback: a geometry index and a page) — those of
/// every group not coarse enough for the view, select_geometry_groups() on the CPU —, reads them back (at least a frame late)
/// and gives them to submit_feedback(); update() once a frame turns them into touches (resident pages) and demand (the others),
/// reads pages from the page data on the job scheduler (positional reads of the pack, each page checked and decoded into the
/// layout the pool holds), uploads finished pages into pool slots through the GpuSink, evicts the least recently used pages
/// no resident page depends on, and writes the page-table entries that changed into the copy of the page table the coming
/// frame reads (current_page_table()).
///
/// **Residency.** A page is resident only once every page it depends on is (coarse to fine), and stays only while every page
/// depending on it is evicted first; root pages (every terminal group) are resident from the start and never evicted. This
/// holds in **every copy** of the page table, not only in the provider's own view of it: a copy receives a page's entry only
/// when that copy holds every page the page depends on, and evictions are written into a copy finest first. Freed slots,
/// removed geometries' indices and entry ranges are reused only once every copy no longer names them.
///
/// **Copies.** The page table is a storage buffer of 32-bit words (a header, a record per geometry, an entry per page), one
/// copy per frame in flight: update() writes the copy (update count modulo copies()), which the frame that many frames ago
/// finished reading. Call update() once a frame, after waiting for the frame copies() frames ago (FrameTimeline), and make the
/// frame's rendering wait for the sink's submissions, this update's included (GraphicsGpuSink::submissions_wait()). As a ResidencyProvider it gives back
/// resident pages (GPU tier) and raises the level-of-detail bias under pressure (the header's scale factor halves: coarser
/// cuts), and grows back when the pressure is gone.
///
/// @code
/// GeometryPageProvider provider{{.filesystem = &filesystem, .sink = &sink, .scheduler = &jobs}};
/// const GeometryHandle statue = *provider.add_geometry(manager.get(head).view);   // keep `head` referenced
/// // each frame, after waiting for the frame copies() frames ago:
/// provider.submit_feedback(feedback_read_back);
/// provider.update(frame);
/// bind(provider.current_page_table(), provider.pool(), provider.head_buffer(statue));
/// @endcode
export module gfx.assets.geometry;

import std;
import gfx.core.handles;
import gfx.core.jobs;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.core;
import gfx.assets.storage;
import gfx.assets.types;

export namespace gfx::assets
{

// ================================================================================================= Feedback and entries

/// @brief What a traversal appends for a page it wanted: two words.
struct GeometryFeedback
{
    std::uint32_t geometry = 0; ///< The geometry's index (GeometryPageProvider::information()).
    std::uint32_t page = 0;     ///< The page.

    [[nodiscard]] constexpr auto operator==(const GeometryFeedback&) const noexcept -> bool = default;
};

/// @brief A page-table entry naming pool slot @p slot.
[[nodiscard]] constexpr auto
make_geometry_page(std::uint32_t slot) noexcept -> std::uint32_t
{
    return GEOMETRY_PAGE_VALID | (slot & GEOMETRY_PAGE_SLOT_MASK);
}

/// @brief Whether page-table entry @p page names a resident page.
[[nodiscard]] constexpr auto
geometry_page_valid(std::uint32_t page) noexcept -> bool
{
    return (page & GEOMETRY_PAGE_VALID) != 0;
}

/// @brief The pool slot page-table entry @p page names.
[[nodiscard]] constexpr auto
geometry_page_slot(std::uint32_t page) noexcept -> std::uint32_t
{
    return page & GEOMETRY_PAGE_SLOT_MASK;
}

/// @brief The pages of @p groups of @p view (as select_geometry_groups() gives them) as feedback for geometry @p geometry,
///        each page once, appended to @p feedback in page order. Allocates nothing once @p feedback has room.
auto append_geometry_feedback(const GeometryView& view,
                              std::uint32_t geometry,
                              std::span<const std::uint32_t> groups,
                              std::vector<GeometryFeedback>& feedback) noexcept -> void;

/// @brief Sets @p resident (a bit per page of geometry @p geometry, as select_geometry_clusters() takes it) from a page table's
///        words @p table (GeometryPageProvider::page_table_words(), or a copy's contents): false when the table names no such
///        geometry or @p resident is too short.
[[nodiscard]] auto geometry_page_residency(std::span<const std::uint32_t> table,
                                           std::uint32_t geometry,
                                           std::span<std::uint64_t> resident) noexcept -> bool;

/// @brief The level-of-detail scale factor a page table's words @p table hold (header): multiply a view's lod_scale by it.
[[nodiscard]] auto geometry_lod_scale_factor(std::span<const std::uint32_t> table) noexcept -> float;

// ================================================================================================= Records shaders read

/// @brief Fields of a geometry page table's header (docs/asset-formats.md "Virtualized-geometry page tables").
inline constexpr std::array GEOMETRY_TABLE_HEADER_FIELDS{
    GpuRecordField{.name = "geometries", .offset = 0, .description = "geometry records (maximum geometries)"},
    GpuRecordField{.name = "records", .offset = 4, .description = "word of the first geometry record"},
    GpuRecordField{.name = "entries", .offset = 8, .description = "word of the first entry"},
    GpuRecordField{.name = "slot_bytes", .offset = 12, .description = "bytes of a pool slot"},
    GpuRecordField{.name = "slots", .offset = 16, .description = "slots of the pool"},
    GpuRecordField{.name = "pool", .offset = 20, .description = "the pool as shaders reach it (GpuSink::shader_index())"},
    GpuRecordField{.name = "lod_scale", .type = GpuFieldType::FLOAT, .offset = 24, .description = "the level-of-detail scale factor (2^-bias)"},
    GpuRecordField{.name = "lod_bias", .offset = 28, .description = "the level-of-detail bias"},
    GpuRecordField{.name = "copies", .offset = 32, .description = "copies of the page table"},
};

/// @brief Fields of a geometry's record in the page table.
inline constexpr std::array GEOMETRY_TABLE_RECORD_FIELDS{
    GpuRecordField{.name = "first_entry", .offset = 0, .description = "word of its page 0's entry"},
    GpuRecordField{.name = "pages", .offset = 4, .description = "its pages"},
    GpuRecordField{.name = "root_pages", .offset = 8, .description = "its root pages"},
    GpuRecordField{.name = "meshes", .offset = 12, .description = "its meshes"},
    GpuRecordField{.name = "head", .offset = 16, .description = "its head buffer as shaders reach it"},
    GpuRecordField{.name = "head_bytes", .offset = 20, .description = "bytes of its head"},
    GpuRecordField{.name = "page_bytes", .offset = 24, .description = "bytes a page decodes to at most"},
    GpuRecordField{.name = "flags", .offset = 28, .description = "bit 0: live"},
};

/// @brief A geometry page table's header.
inline constexpr GpuRecordLayout GEOMETRY_TABLE_HEADER_RECORD{
    .name = "geometry_table_header", .bytes = 4 * GEOMETRY_TABLE_HEADER_WORDS, .fields = GEOMETRY_TABLE_HEADER_FIELDS,
    .description = "A geometry page table's header"};

/// @brief A geometry's record in the page table.
inline constexpr GpuRecordLayout GEOMETRY_TABLE_RECORD_RECORD{
    .name = "geometry_table_record", .bytes = 4 * GEOMETRY_RECORD_WORDS, .fields = GEOMETRY_TABLE_RECORD_FIELDS,
    .description = "A geometry's record in the page table"};

/// @brief The page table's records shaders read.
inline constexpr std::array GEOMETRY_TABLE_GPU_RECORDS{GEOMETRY_TABLE_HEADER_RECORD, GEOMETRY_TABLE_RECORD_RECORD};

static_assert(std::ranges::all_of(GEOMETRY_TABLE_GPU_RECORDS, [](const GpuRecordLayout& record) { return record.valid(); }),
              "a page table record's description is inconsistent");

/// @brief The GLSL of every record and constant of virtualized geometry shaders read (gfx/assets/geometry_records.glsl, which
///        the build writes with gfx_asset_shader_records): the head's records (GEOMETRY_GPU_RECORDS), the page table's
///        (GEOMETRY_TABLE_GPU_RECORDS), the constants and the error scale's mantissas.
[[nodiscard]] auto geometry_records_glsl() -> std::string;


// ================================================================================================= Descriptions

/// @brief A GeometryPageReader over a virtualized geometry's page data in a mounted pack, stored uncompressed (as write_asset_pack()
///        stores it): copies from a mapped pack, else positional reads of it (staged in memory that grows to the largest read). Every
///        read fails when the page data is not mounted, is compressed, or is not of the size the head says. One thread at a time.
class FilesystemGeometryPageReader final : public GeometryPageReader
{
public:
    /// @brief Reads the page data @p view names, found in @p filesystem (both outlive the reader).
    FilesystemGeometryPageReader(const VirtualFilesystem& filesystem,
                                 const GeometryView& view) noexcept;

    [[nodiscard]] auto read(std::uint64_t offset,
                            std::span<std::byte> bytes) noexcept -> bool override;

private:
    const VirtualFilesystem* m_filesystem;
    std::optional<StoredRange> m_range{};
    AlignedBuffer m_staging{};
};

/// @brief How a GeometryPageProvider works.
struct GeometryPageProviderDescription
{
    VirtualFilesystem* filesystem = nullptr;               ///< Where the page data is (packs mounted; outlives the provider).
    GpuSink* sink = nullptr;                               ///< Where the pool, page tables and heads are (outlives the provider).
    JobScheduler* scheduler = nullptr;                     ///< Runs page reads (nullptr: in update(), on the caller).
    std::uint32_t slot_bytes = GEOMETRY_PAGE_BYTES;        ///< Bytes of a pool slot: geometries whose pages decode to more are refused.
    std::uint32_t slots = 512;                             ///< Slots of the pool (1 to 2^24).
    std::uint32_t maximum_geometries = 64;                 ///< Geometries added at once (at most MAXIMUM_STREAMED_GEOMETRIES).
    std::uint32_t page_table_entries = 1U << 18U;          ///< Entries of every geometry together (one per page).
    std::uint32_t frames_in_flight = 0;                    ///< Copies of the page table (0: the sink's frames in flight).
    std::uint32_t loads_in_flight = 64;                    ///< Pages being read at once (each holds a load buffer of slot_bytes).
    std::uint32_t loads_per_frame = 64;                    ///< Requested pages started per update at most (with the pages they need first):
                                                           ///< a view's first wants are many (fine pages and their parents), and
                                                           ///< with 16 a frame they took 9 frames at the 99th percentile (AM10.2).
    std::uint64_t upload_bytes_per_frame = 0;              ///< Page and head bytes uploaded per update at most (0: what the sink's staging takes).
    std::uint64_t page_table_bytes_per_frame = 64 * 1024;  ///< Page-table bytes written per update for new pages (evictions, records and root pages always).
    std::uint32_t feedback_capacity = 1U << 16U;           ///< Distinct pages of feedback taken per update (more are dropped).
    std::uint32_t request_capacity = 1U << 14U;            ///< Pages waiting to be loaded tracked at once (more are dropped).
    float demand_decay = 0.9F;                             ///< Share of a request's demand kept per update without feedback.
    std::string name{};                                    ///< For reports and debuggers.
};

/// @brief A geometry added to a provider.
struct GeometryInformation
{
    std::uint32_t index = 0;                            ///< Its index (feedback, page-table records).
    GeometryState state = GeometryState::LOADING;       ///< Whether it can be drawn.
    std::uint32_t pages = 0;                            ///< Its pages (and page-table entries).
    std::uint32_t root_pages = 0;                       ///< Its root pages (always resident once READY).
    std::uint32_t resident_pages = 0;                   ///< Its pages in the pool.
    std::uint32_t quarantined_pages = 0;                ///< Its pages given up after GEOMETRY_MAXIMUM_FAILURES failed reads.
    std::uint32_t first_entry = 0;                      ///< Word of the page table holding its page 0's entry.
    GpuBufferHandle head{};                             ///< Its head, uploaded as it is (the hierarchy, groups, clusters, pages).
};

/// @brief What a provider did in its last update, did in all, and holds.
struct GeometryStreamingStatistics
{
    // The last update.
    std::uint32_t feedback_entries = 0;   ///< Feedback entries submitted for it.
    std::uint32_t feedback_dropped = 0;   ///< Of them, dropped (beyond feedback_capacity, or naming no page).
    std::uint32_t unique_pages = 0;       ///< Distinct pages the feedback named.
    std::uint32_t hits = 0;               ///< Of them, resident.
    std::uint32_t misses = 0;             ///< Of them, not resident (drawn coarser).
    std::uint32_t loads_started = 0;      ///< Page reads started (requested pages and the pages they need, root pages).
    std::uint32_t pages_loaded = 0;       ///< Reads finished.
    std::uint32_t pages_uploaded = 0;     ///< Pages made resident.
    std::uint32_t pages_evicted = 0;      ///< Pages evicted.
    std::uint32_t load_failures = 0;      ///< Reads that failed (IO, damage).
    std::uint32_t uploads_waiting = 0;    ///< Read pages waiting (for the pages they need, the budget, staging or a slot).
    std::uint32_t requests_blocked = 0;   ///< Requests dropped because a page they need was given up.
    std::uint64_t upload_bytes = 0;       ///< Page and head bytes uploaded.
    std::uint64_t page_table_bytes = 0;   ///< Page-table bytes written.
    std::uint32_t page_table_deferred = 0; ///< Page-table changes not written for lack of staging (written at the copy's next turn).
    bool pool_exhausted = false;          ///< The pool had no slot to give (every page in use).

    // Every update.
    std::uint64_t updates = 0;            ///< Updates.
    std::uint64_t total_hits = 0;         ///< Distinct pages found resident, summed over updates.
    std::uint64_t total_misses = 0;       ///< Distinct pages found missing, summed over updates.
    std::uint64_t total_uploaded = 0;     ///< Pages made resident.
    std::uint64_t total_evicted = 0;      ///< Pages evicted.
    std::uint64_t total_failures = 0;     ///< Reads that failed.
    std::uint64_t requests_dropped = 0;   ///< Requests not tracked (request_capacity reached).
    std::uint64_t total_page_table_deferred = 0; ///< Page-table changes deferred for lack of staging.
    std::array<std::uint64_t, GEOMETRY_RESOLVE_BUCKETS> frames_to_resolve{}; ///< Requested pages made resident, by updates from first request (last bucket: that many or more).

    // Now.
    std::uint32_t resident_pages = 0;     ///< Pages resident (root pages included).
    std::uint32_t capacity_pages = 0;     ///< Slots usable now (shrinking lowers it).
    std::uint64_t resident_bytes = 0;     ///< GPU bytes of the resident pages' slots.
    std::uint64_t head_bytes = 0;         ///< GPU bytes of the geometries' heads.
    std::uint32_t loads_in_flight = 0;    ///< Reads running or waiting for upload.
    std::uint32_t requests = 0;           ///< Pages waiting to be loaded.
    std::uint32_t quarantined_pages = 0;  ///< Pages given up.
    std::uint32_t lod_bias = 0;           ///< Halvings of the level-of-detail scale the traversal applies.

    /// @brief Hits among the distinct pages fed back, over every update (1 before any feedback).
    [[nodiscard]] auto hit_rate() const noexcept -> double
    {
        const std::uint64_t total = total_hits + total_misses;
        return total == 0 ? 1.0 : static_cast<double>(total_hits) / static_cast<double>(total);
    }

    /// @brief Updates within which @p fraction of the requested pages were made resident (0 before any).
    [[nodiscard]] auto resolve_percentile(double fraction) const noexcept -> std::uint32_t
    {
        std::uint64_t total = 0;
        for (const std::uint64_t count : frames_to_resolve)
        {
            total += count;
        }
        if (total == 0)
        {
            return 0;
        }
        const auto rank = static_cast<std::uint64_t>(std::ceil(std::clamp(fraction, 0.0, 1.0) * static_cast<double>(total)));
        std::uint64_t seen = 0;
        for (std::uint32_t bucket = 0; bucket < frames_to_resolve.size(); ++bucket)
        {
            seen += frames_to_resolve[bucket];
            if (seen >= std::max<std::uint64_t>(rank, 1))
            {
                return bucket;
            }
        }
        return GEOMETRY_RESOLVE_BUCKETS - 1;
    }
};

// ================================================================================================= Provider

/// @brief Streams virtualized geometry (see the file's description). One owning thread calls everything but the jobs it
///        starts.
class GeometryPageProvider final : public ResidencyProvider, private HandleIssuer
{
public:
    /// @brief Makes the pool and the page table's copies through the sink (written whole at their first updates).
    /// @throws AssetManagerError (GEOMETRY) when the description is unusable, the sink's staging per frame holds neither a
    ///         whole page table nor a slot's page beside the page table's changes, or the sink cannot make them.
    explicit GeometryPageProvider(GeometryPageProviderDescription description);

    /// @brief Waits for the reads in flight, then destroys the pool, the page tables and the heads through the sink.
    ~GeometryPageProvider() override;

    GeometryPageProvider(const GeometryPageProvider&) = delete;
    auto operator=(const GeometryPageProvider&) -> GeometryPageProvider& = delete;

    /// @brief Streams the virtualized geometry @p view describes (its head stays alive and unchanged until remove_geometry():
    ///        keep its AssetReference): its page data found in the filesystem (stored uncompressed: as write_asset_pack()
    ///        writes it), a head buffer made (uploaded from the next update), page-table entries and a record reserved. Its
    ///        root pages are read at the next update; it is READY once its head is uploaded and its root pages are in every
    ///        page-table copy. WRONG_TYPE when its pages decode to more than a slot holds, NOT_FOUND when its page data is not
    ///        in a mounted pack, CORRUPT when the view is invalid or the page data compressed or of another size,
    ///        LIMIT_EXCEEDED when geometries, entries or root slots run out, OUT_OF_MEMORY when the sink cannot make its head.
    [[nodiscard]] auto add_geometry(const GeometryView& view) -> std::expected<GeometryHandle, AssetError>;

    /// @brief Stops streaming @p geometry: waits for its reads, evicts its pages, clears its record (its index, entries and
    ///        head are given back once every page-table copy has the change). Stale handles are ignored.
    void remove_geometry(GeometryHandle geometry) noexcept;

    /// @brief What @p geometry is (std::nullopt for a stale handle).
    [[nodiscard]] auto information(GeometryHandle geometry) const noexcept -> std::optional<GeometryInformation>;

    /// @brief Whether @p geometry can be drawn (LOADING for a stale handle).
    [[nodiscard]] auto state(GeometryHandle geometry) const noexcept -> GeometryState;

    /// @brief Where page @p page of @p geometry stands (NOT_RESIDENT for a stale handle or a page out of range).
    [[nodiscard]] auto page_state(GeometryHandle geometry,
                                  std::uint32_t page) const noexcept -> GeometryPageState;

    /// @brief Lets the pages of @p geometry given up (QUARANTINED) be read again, and a ROOT_FAILED geometry try its root pages
    ///        again (after the sources were repaired).
    void retry_failed(GeometryHandle geometry) noexcept;

    /// @brief Takes feedback read back from the GPU (duplicates counted as demand; entries naming no geometry or page are
    ///        dropped), used by the next update.
    void submit_feedback(std::span<const GeometryFeedback> feedback) noexcept;

    /// @brief The frame's work (see the file's description): begins @p frame on the sink and submits what it recorded.
    void update(std::uint64_t frame) noexcept;

    /// @brief The page-table copy the last update wrote (the coming frame's).
    [[nodiscard]] auto current_page_table() const noexcept -> GpuBufferHandle;

    /// @brief Page-table copy @p copy (< copies()).
    [[nodiscard]] auto page_table(std::uint32_t copy) const noexcept -> GpuBufferHandle;

    /// @brief The copy the last update wrote.
    [[nodiscard]] auto current_copy() const noexcept -> std::uint32_t;

    /// @brief Copies of the page table (frames in flight).
    [[nodiscard]] auto copies() const noexcept -> std::uint32_t;

    /// @brief Bytes of each page-table copy.
    [[nodiscard]] auto page_table_bytes() const noexcept -> std::uint64_t;

    /// @brief The words the page table converges to (header, records, entries): the provider's own view of residency.
    [[nodiscard]] auto page_table_words() const noexcept -> std::span<const std::uint32_t>;

    /// @brief The words copy @p copy holds, as written (empty for a copy out of range).
    [[nodiscard]] auto copy_words(std::uint32_t copy) const noexcept -> std::span<const std::uint32_t>;

    /// @brief The entry of page @p page of @p geometry in page_table_words() (0 when out of range).
    [[nodiscard]] auto page(GeometryHandle geometry,
                            std::uint32_t page) const noexcept -> std::uint32_t;

    /// @brief The pool: slots of slot_bytes() bytes, a decoded page at the start of each.
    [[nodiscard]] auto pool() const noexcept -> GpuBufferHandle;

    /// @brief Bytes of a slot.
    [[nodiscard]] auto slot_bytes() const noexcept -> std::uint32_t;

    /// @brief Slots of the pool.
    [[nodiscard]] auto slot_count() const noexcept -> std::uint32_t;

    /// @brief The head buffer of @p geometry (null for a stale handle).
    [[nodiscard]] auto head_buffer(GeometryHandle geometry) const noexcept -> GpuBufferHandle;

    /// @brief Halvings of the level-of-detail scale the traversal applies (raised under memory pressure).
    [[nodiscard]] auto lod_bias() const noexcept -> std::uint32_t;

    /// @brief The scale factor of the bias: 2^-lod_bias().
    [[nodiscard]] auto lod_scale_factor() const noexcept -> float;

    /// @brief What it did and holds.
    [[nodiscard]] auto statistics() const noexcept -> const GeometryStreamingStatistics&;

    // ResidencyProvider.
    [[nodiscard]] auto residency_name() const noexcept -> std::string_view override;
    [[nodiscard]] auto usage(MemoryTier tier) const noexcept -> std::uint64_t override;
    auto shrink(MemoryTier tier,
                std::uint64_t bytes,
                ResidencyPressure pressure) noexcept -> std::uint64_t override;

    /// The provider's state (public name, opaque).
    struct State;

private:
    std::unique_ptr<State> m_state;
};

} // namespace gfx::assets
