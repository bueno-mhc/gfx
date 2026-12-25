/// @file plan.cppm
/// @brief The compiled plan of a frame's declarations (RenderGraph::compile()): the passes in execution order with their
///        queues and barriers, the batches submitted with their semaphores, the resources with their lifetimes, usages and
///        places in memory, and the statistics. The plan names virtual resources by index; execution binds physical ones.
///        Tests, dumps and tools read it; it changes only when the topology does.
export module gfx.render_graph:plan;

import std;
import gfx.enums;
import gfx.interface;
import gfx.render_graph.enums;
import gfx.render_graph.handles;
import :descriptions;

export namespace gfx::render_graph
{

/// @brief One barrier of the plan, on a virtual resource.
struct PlannedBarrier
{
    BarrierRole role = BarrierRole::TRANSITION;               ///< Why it exists.
    GraphResourceKind kind = GraphResourceKind::TEXTURE;      ///< Kind of the resource.
    std::uint32_t resource = 0;                               ///< Index of the resource (PlannedResource).
    TextureRange texture_range{};                             ///< Subresources (textures; resolved counts).
    BufferRange buffer_range{};                               ///< Bytes (buffers).
    ImageAspect aspects = ImageAspect::COLOR;                 ///< Aspects (textures).
    PipelineStage source_stages = PipelineStage::NONE;        ///< Stages that must complete first.
    MemoryAccess source_access = MemoryAccess::NONE;          ///< Writes to make available.
    ImageLayout old_layout = ImageLayout::UNDEFINED;          ///< Layout before (textures).
    PipelineStage destination_stages = PipelineStage::NONE;   ///< Stages that wait.
    MemoryAccess destination_access = MemoryAccess::NONE;     ///< Accesses that must see the writes.
    ImageLayout new_layout = ImageLayout::UNDEFINED;          ///< Layout after (textures).
    std::optional<QueueType> source_queue{};                  ///< Releasing queue type (ownership transfers).
    std::optional<QueueType> destination_queue{};             ///< Acquiring queue type (ownership transfers).
    std::uint32_t event = NO_EVENT;                           ///< Split barrier: the event set after its producer (NO_EVENT: a plain barrier).

    /// @brief The value of `event` for plain barriers.
    static constexpr std::uint32_t NO_EVENT = ~0U;

    constexpr bool operator==(const PlannedBarrier&) const = default;
};

/// @brief One attachment of a raster pass, with the load and store operations chosen.
struct PlannedAttachment
{
    AttachmentRole role = AttachmentRole::COLOR;     ///< Color, depth/stencil or resolve.
    std::uint32_t access = 0;                        ///< The declared access (clear values are read from it each frame).
    std::uint32_t resource = 0;                      ///< Index of the texture.
    std::uint32_t location = 0;                      ///< Color attachment location (COLOR, RESOLVE).
    TextureRange range{};                            ///< The mip level and layers rendered (resolved counts).
    LoadOperation load = LoadOperation::DONT_CARE;   ///< Chosen load operation.
    StoreOperation store = StoreOperation::STORE;    ///< Chosen store operation.
    Load clear{};                                    ///< The clear value (load CLEAR).
    bool read_only = false;                          ///< A depth attachment tested but not written.
    ResolveMode resolve_mode = ResolveMode::NONE;    ///< How the color attachment at `location` resolves into this one (RESOLVE).
};

/// @brief An event of a split barrier: set after `producer`, waited for before `consumer`.
struct PlannedEvent
{
    std::uint32_t producer = 0;            ///< Position (in PlannedPass order) of the pass after which the event is set.
    std::uint32_t consumer = 0;            ///< Position of the pass before which it is waited for.
    PassQueue queue = PassQueue::GRAPHICS; ///< Queue of both.
    std::uint32_t first_barrier = 0;       ///< First of its barriers (CompiledGraph::barriers; set and waited with the same ones).
    std::uint32_t barrier_count = 0;       ///< Its barriers.
};

/// @brief One pass of the plan, in execution order.
struct PlannedPass
{
    std::uint32_t declared = 0;                ///< Index in declaration order.
    std::string name{};                        ///< Its name.
    PassKind kind = PassKind::RASTER;          ///< What it does.
    PassQueue queue = PassQueue::GRAPHICS;     ///< Where it runs.
    std::uint32_t batch = 0;                   ///< Index of its batch (PlannedBatch).
    std::uint32_t first_barrier = 0;           ///< First barrier recorded before it (CompiledGraph::barriers).
    std::uint32_t barrier_count = 0;           ///< Barriers recorded before it.
    std::uint32_t first_post_barrier = 0;      ///< First barrier recorded after it (releases, final states).
    std::uint32_t post_barrier_count = 0;      ///< Barriers recorded after it.
    std::uint32_t first_event_wait = 0;        ///< First event waited for before it (CompiledGraph::event_waits).
    std::uint32_t event_wait_count = 0;        ///< Events waited for before it.
    std::uint32_t first_event_set = 0;         ///< First event it sets after it (CompiledGraph::event_sets).
    std::uint32_t event_set_count = 0;         ///< Events it sets.
    std::uint32_t first_attachment = 0;        ///< First attachment (CompiledGraph::attachments; raster passes).
    std::uint32_t attachment_count = 0;        ///< Attachments.
    Rectangle render_area{};                   ///< Rendered area (raster passes).
    std::uint32_t layer_count = 1;             ///< Layers rendered (raster passes).

    /// @brief The value of `batch` for host passes (they run while the frame is recorded, in no submission).
    static constexpr std::uint32_t NO_BATCH = ~0U;
};

/// @brief A wait of a batch for another queue's batch.
struct PlannedWait
{
    PassQueue queue = PassQueue::GRAPHICS;         ///< The queue that signals.
    std::uint32_t value = 0;                       ///< Its signal number in the frame (1-based; values are frame base + this).
    PipelineStage stages = PipelineStage::ALL_COMMANDS; ///< Stages of this batch that wait.
    bool previous_frame = false;                   ///< A wait for the queue's last signal of the previous frame (history
                                                   ///< resources whose last access was on another queue).
};

/// @brief A binary semaphore of an imported resource: waited for by the batch of its first use, or signaled by the batch
///        of its last use.
struct PlannedBinarySemaphore
{
    std::uint32_t batch = 0;                            ///< The batch.
    std::uint32_t resource = 0;                         ///< The imported resource whose semaphore it is.
    bool signal = false;                                ///< Signaled (true) or waited for (false).
    PipelineStage stages = PipelineStage::ALL_COMMANDS; ///< Stages that wait (waits) or complete first (signals).
};

/// @brief One submission of the plan: consecutive passes of one queue.
struct PlannedBatch
{
    PassQueue queue = PassQueue::GRAPHICS; ///< The queue.
    std::uint32_t first_pass = 0;          ///< First entry of its passes in CompiledGraph::batch_passes.
    std::uint32_t pass_count = 0;          ///< Its passes (positions in CompiledGraph::passes, in order).
    std::uint32_t first_wait = 0;          ///< First wait (CompiledGraph::waits).
    std::uint32_t wait_count = 0;          ///< Waits.
    std::uint32_t signal = 0;              ///< Its signal number on its queue (0: it signals nothing).
    std::uint32_t first_end_barrier = 0;   ///< First barrier recorded at its end (imported resources no pass used).
    std::uint32_t end_barrier_count = 0;   ///< Barriers recorded at its end.
    bool last_of_frame = false;            ///< The frame's last batch: it waits for every queue and signals the frame.
};

/// @brief One resource of the plan.
struct PlannedResource
{
    std::string name{};                                   ///< Its name.
    GraphResourceKind kind = GraphResourceKind::TEXTURE;  ///< Texture, buffer or acceleration structure.
    ResourceLifetime lifetime = ResourceLifetime::TRANSIENT; ///< Who owns its memory.
    std::uint32_t declared = 0;                           ///< Its index in the frame's declarations.
    GraphTextureDescription texture{};                    ///< Description (textures; size resolved to IN_TEXELS).
    GraphBufferDescription buffer{};                      ///< Description (buffers).
    GraphAccelerationStructureDescription acceleration_structure{}; ///< Description (transient acceleration structures).
    ImageUsage image_usage = ImageUsage::NONE;            ///< Union of its accesses' usages (textures).
    BufferUsage buffer_usage = BufferUsage::NONE;         ///< Union of its accesses' usages (buffers).
    SharingMode sharing = SharingMode::EXCLUSIVE;         ///< EXCLUSIVE, or CONCURRENT when several queue families use it and the
                                                          ///< graph shares rather than transfers.
    bool used = false;                                    ///< Whether a pass that survived culling uses it.
    std::uint32_t first_pass = 0;                         ///< Position of its first use (when used).
    std::uint32_t last_pass = 0;                          ///< Position of its last use (when used).
    std::uint32_t heap = NO_HEAP;                         ///< Its heap (transients placed in memory; NO_HEAP otherwise).
    std::uint64_t offset = 0;                             ///< Byte offset in the heap.
    std::uint64_t size = 0;                               ///< Bytes it occupies (its memory requirements).
    std::uint64_t alignment = 1;                          ///< Alignment of its offset.
    std::uint32_t memory_type_bits = 0;                   ///< Memory types it accepts (placed transients).
    PipelineStage final_stages = PipelineStage::NONE;     ///< Stages of its last access in the frame.
    MemoryAccess final_access = MemoryAccess::NONE;       ///< Accesses of its last access (writes among them need a barrier).
    ImageLayout final_layout = ImageLayout::UNDEFINED;    ///< Layout it ends the frame in (textures).
    PassQueue final_queue = PassQueue::GRAPHICS;          ///< Queue of its last access.
    std::vector<std::uint32_t> aliases{};                 ///< Placed transients whose memory it reuses (they end before it starts).

    /// @brief The value of `heap` for resources not placed by the graph.
    static constexpr std::uint32_t NO_HEAP = ~0U;
};

/// @brief One block of memory transients are placed in.
struct PlannedHeap
{
    GraphResourceKind kind = GraphResourceKind::TEXTURE; ///< Images or buffers (they never share a heap: no granularity rules).
    std::uint32_t memory_type_bits = 0;                  ///< Memory types every resource in it accepts.
    std::uint64_t size = 0;                              ///< Bytes.
    std::uint64_t alignment = 1;                         ///< Largest alignment of its resources.
};

/// @brief Numbers about a compilation and the frames executed with it.
struct RenderGraphStatistics
{
    std::uint32_t declared_passes = 0;     ///< Passes declared in the frame.
    std::uint32_t culled_passes = 0;       ///< Passes culled.
    std::uint32_t barriers = 0;            ///< Barriers in the plan (split ones included).
    std::uint32_t split_barriers = 0;      ///< Barriers split with events.
    std::uint32_t batches = 0;             ///< Submissions.
    std::uint32_t transient_resources = 0; ///< Transients used.
    std::uint64_t transient_bytes = 0;     ///< Bytes the transients would need unaliased.
    std::uint64_t heap_bytes = 0;          ///< Bytes of the heaps they are placed in (transient_bytes - heap_bytes saved).
    double compile_milliseconds = 0.0;     ///< CPU time of the last compilation.
    std::uint64_t compilations = 0;        ///< Compilations so far.
    std::uint64_t cache_hits = 0;          ///< Frames whose plan came from the cache.
    std::uint64_t plan_switches = 0;       ///< Cache hits whose plan differed from the frame before's (several plans cached).
    std::uint64_t frames_executed = 0;     ///< Frames submitted by execute().
    std::uint32_t command_buffers = 0;     ///< Command buffers (recording chunks) of the last executed frame.
    std::uint32_t submissions = 0;         ///< Queue submissions of the last executed frame.
    std::uint64_t transient_memory_bytes = 0; ///< Device memory held for transients, every frame in flight together (heaps and
                                              ///< host-visible buffers).
    std::uint64_t history_memory_bytes = 0;   ///< Device memory of the history resources (two of each).
    std::uint64_t slot_builds = 0;         ///< Times a frame in flight's transients were made for a plan (a plan it holds none for:
                                           ///< a new plan, a new reference extent, a plan evicted then compiled again).
    std::uint64_t history_remakes = 0;     ///< Times a history pair was remade for a usage beyond the usual ones (contents lost).
    std::uint32_t joined_split_barriers = 0; ///< Split barriers of the last frame whose set and wait fell in different command
                                             ///< buffers (chunks recorded apart): recorded as one barrier before the consumer.
};

/// @brief GPU time of one pass in a completed frame.
struct PassTiming
{
    std::string_view name{};     ///< The pass (valid until the next compilation).
    PassQueue queue = PassQueue::GRAPHICS; ///< Its queue.
    double milliseconds = 0.0;   ///< Its GPU time (0 when not timed).
};

/// @brief A frame's declarations, compiled.
struct CompiledGraph
{
    std::uint64_t key = 0;                         ///< The topology key it was compiled for.
    std::vector<PlannedPass> passes{};             ///< Surviving passes, in execution order.
    std::vector<std::uint32_t> culled{};           ///< Culled passes, by declaration index.
    std::vector<std::string> culled_names{};       ///< Their names.
    std::vector<PlannedBarrier> barriers{};        ///< Every barrier; passes and batches name ranges of it.
    std::vector<PlannedAttachment> attachments{};  ///< Every attachment; raster passes name ranges of it.
    std::vector<PlannedEvent> events{};            ///< Split barriers' events.
    std::vector<std::uint32_t> event_waits{};      ///< Indices of events waited for (split barriers), grouped by consumer pass.
    std::vector<std::uint32_t> event_sets{};       ///< Indices of events set, grouped by producer pass.
    std::vector<PlannedBatch> batches{};           ///< Submissions, in submission order.
    std::vector<std::uint32_t> batch_passes{};     ///< Positions of each batch's passes; batches name ranges of it.
    std::vector<PlannedWait> waits{};              ///< Every wait; batches name ranges of it.
    std::vector<PlannedBinarySemaphore> binary_semaphores{}; ///< Imported resources' semaphores.
    std::vector<PlannedResource> resources{};      ///< Every declared resource, by declaration index.
    std::vector<PlannedHeap> heaps{};              ///< Heaps of the placed transients.
    std::array<std::uint32_t, GRAPH_QUEUE_COUNT> signals_per_queue{}; ///< Signals each queue makes per frame.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> dependencies{}; ///< Ordering edges between positions (from, to).
    RenderGraphStatistics statistics{};            ///< Numbers about this compilation.

    /// @brief Position of the pass declared @p declared, or nullopt when it was culled.
    [[nodiscard]] auto position_of(std::uint32_t declared) const noexcept -> std::optional<std::uint32_t>
    {
        for (std::uint32_t position = 0; position < passes.size(); ++position)
        {
            if (passes[position].declared == declared)
            {
                return position;
            }
        }
        return std::nullopt;
    }

    /// @brief Barriers recorded before the pass at @p position.
    [[nodiscard]] auto barriers_before(std::uint32_t position) const -> std::span<const PlannedBarrier>
    {
        const PlannedPass& pass = passes.at(position);
        return std::span{barriers}.subspan(pass.first_barrier, pass.barrier_count);
    }

    /// @brief Barriers recorded after the pass at @p position.
    [[nodiscard]] auto barriers_after(std::uint32_t position) const -> std::span<const PlannedBarrier>
    {
        const PlannedPass& pass = passes.at(position);
        return std::span{barriers}.subspan(pass.first_post_barrier, pass.post_barrier_count);
    }

    /// @brief Attachments of the pass at @p position.
    [[nodiscard]] auto attachments_of(std::uint32_t position) const -> std::span<const PlannedAttachment>
    {
        const PlannedPass& pass = passes.at(position);
        return std::span{attachments}.subspan(pass.first_attachment, pass.attachment_count);
    }

    /// @brief Positions of the passes of batch @p batch, in order.
    [[nodiscard]] auto passes_of(std::uint32_t batch) const -> std::span<const std::uint32_t>
    {
        const PlannedBatch& planned = batches.at(batch);
        return std::span{batch_passes}.subspan(planned.first_pass, planned.pass_count);
    }

    /// @brief Waits of batch @p batch.
    [[nodiscard]] auto waits_of(std::uint32_t batch) const -> std::span<const PlannedWait>
    {
        const PlannedBatch& planned = batches.at(batch);
        return std::span{waits}.subspan(planned.first_wait, planned.wait_count);
    }
};

} // namespace gfx::render_graph
