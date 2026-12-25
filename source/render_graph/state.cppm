/// @file state.cppm
/// @brief The render graph's internal state (an internal partition: nothing here is exported): the frame's declarations,
///        the arenas of execute callables and names, the history slots kept across frames, the device's queues, the
///        cached plan. Every member is brace-initialized (CLAUDE.md §6 defect 7).
module gfx.render_graph:state;

import std;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.render_graph.enums;
import gfx.render_graph.errors;
import gfx.render_graph.handles;
import :descriptions;
import :plan;
import :graph;

namespace gfx::render_graph
{

/// A bump allocator over one block that grows to the largest frame: reset() merges the blocks a frame needed into one, so
/// steady frames allocate nothing.
class ByteArena
{
public:
    /// @p size bytes aligned to @p alignment, valid until reset().
    auto allocate(std::size_t size, std::size_t alignment) -> void*;

    /// Releases everything allocated (callers destroyed what needed destroying), keeping one block of the size used.
    void reset();

    /// Bytes reserved.
    [[nodiscard]] auto capacity() const noexcept -> std::size_t;

private:
    struct Block
    {
        std::unique_ptr<std::byte[]> bytes{};
        std::size_t size{0};
    };

    std::vector<Block> m_blocks{};
    std::size_t m_used{0};       // bytes used in the last block
    std::size_t m_total_used{0}; // bytes used this frame in every block
};

/// A resource as declared this frame.
struct ResourceDeclaration
{
    GraphResourceKind kind{GraphResourceKind::TEXTURE};
    ResourceLifetime lifetime{ResourceLifetime::TRANSIENT};
    std::string_view name{};
    GraphTextureDescription texture{};
    GraphBufferDescription buffer{};
    GraphAccelerationStructureDescription acceleration_structure{};
    ImportedTexture imported_texture{};
    ImportedBuffer imported_buffer{};
    ImportedAccelerationStructure imported_acceleration_structure{};
    std::uint32_t latest_version{0}; // the next write makes latest_version + 1
    std::uint32_t history{NONE};     // its history slot (history resources)

    static constexpr std::uint32_t NONE = ~0U;
};

/// An access a pass declared.
struct AccessDeclaration
{
    std::uint32_t pass{0};
    GraphResourceKind kind{GraphResourceKind::TEXTURE};
    std::uint32_t resource{0};
    std::uint32_t version{0}; // the version read (READ), or written over (WRITE, READ_WRITE)
    AccessMode mode{AccessMode::READ};
    ResourceState state{ResourceState::UNDEFINED};
    TextureRange texture_range{};
    BufferRange buffer_range{};
    AttachmentRole attachment{AttachmentRole::NONE};
    std::uint32_t location{0};
    Load load{};
    ResolveMode resolve_mode{ResolveMode::NONE};
    bool read_only{false};
};

/// A pass as declared this frame.
struct PassDeclaration
{
    std::string_view name{};
    PassKind kind{PassKind::RASTER};
    std::uint32_t first_access{0};
    std::uint32_t access_count{0};
    std::uint32_t first_dependency{0};
    std::uint32_t dependency_count{0};
    bool side_effect{false};
    bool finished{false};
    ExecuteThunk invoke{nullptr};
    DestroyThunk destroy{nullptr};
    void* callable{nullptr};
};

/// A history resource kept across frames.
struct HistorySlot
{
    std::string key{};
    GraphResourceKind kind{GraphResourceKind::TEXTURE};
    GraphTextureDescription texture{};
    GraphBufferDescription buffer{};
    std::uint64_t last_written_frame{0};  // the last frame whose current version a pass wrote (0: never)
    std::uint64_t declared_frame{0};      // the last frame that declared it
    std::uint32_t current{0};             // which of its two physical resources is this frame's current version
    bool final_known{false};              // whether the last frame's final access is known
    PipelineStage final_stages{PipelineStage::NONE};
    MemoryAccess final_access{MemoryAccess::NONE};
    ImageLayout final_layout{ImageLayout::UNDEFINED};
    PassQueue final_queue{PassQueue::GRAPHICS};
    GraphTextureDescription made_texture{}; // the texture description it holds, resolved (a change starts it again)
    GraphBufferDescription made_buffer{};   // the buffer description it holds (a change starts it again)
};

/// One of the device's queues.
struct QueueInformation
{
    bool available{false};
    std::uint32_t family{0};
};

// ------------------------------------------------------------------------------------------------- execution

/// A view of a physical texture: made with the frame slot's resources (the ranges the plan uses, every mip level, the whole
/// texture), the first time a pass asks for another range, or for imported images the first time they are viewed.
struct PhysicalView
{
    ImageHandle image{};
    TextureRange range{};            // resolved
    bool attachment{false};          // depth and stencil aspects together (depth/stencil attachments); else one aspect
    std::unique_ptr<ImageView> view{};
    ImageViewHandle handle{};
    SampledImageIndex sampled{};
    StorageImageIndex storage{};
    std::uint64_t last_used_frame{0}; // imported images' views: dropped when unused for a few frames
};

/// The objects behind a transient or history resource.
struct PhysicalResource
{
    std::unique_ptr<Image> image{};
    std::unique_ptr<Buffer> buffer{};
    std::unique_ptr<AccelerationStructure> acceleration_structure{};
    std::vector<PhysicalView> views{};  // textures: made with the resource
    ImageUsage image_usage{ImageUsage::NONE};
    BufferUsage buffer_usage{BufferUsage::NONE};
};

/// What a declared resource is bound to in the frame being executed.
struct BoundResource
{
    GraphResourceKind kind{GraphResourceKind::TEXTURE};
    ImageHandle image{};
    BufferHandle buffer{};
    AccelerationStructureHandle acceleration_structure{};
    ImageDimension dimension{ImageDimension::TWO_DIMENSIONAL};
    Format format{Format::UNDEFINED};
    Extent extent{};
    std::uint32_t mip_levels{1};
    std::uint32_t layers{1};
    ImageAspect aspects{ImageAspect::COLOR};
    std::uint64_t size{0};                         // buffers
    std::span<std::byte> mapped{};                 // host-visible buffers
    StorageBufferIndex storage_index{};            // buffers
    AccelerationStructureIndex structure_index{};  // top-level acceleration structures
    std::vector<PhysicalView>* views{nullptr};     // transients and history; null for imported textures
    ImageViewHandle imported_view{};               // imported textures: the application's view of every subresource
    SampledImageIndex imported_sampled{};          // imported textures: the application's sampled index
    bool imported{false};
};

/// A recording chunk: consecutive passes of one batch recorded by one job into one command buffer.
struct RecordingChunk
{
    std::uint32_t batch{0};
    std::uint32_t first{0};   // first entry in CompiledGraph::passes_of(batch)
    std::uint32_t count{0};
    PassQueue queue{PassQueue::GRAPHICS};
    std::uint32_t pool{0};    // its command pool in the slot's pools of its queue
    bool last_of_batch{false};
};

/// What one chunk's recording needs to itself (several chunks record at once).
struct ChunkScratch
{
    std::vector<ImageBarrier> image_barriers{};
    std::vector<BufferBarrier> buffer_barriers{};
    std::vector<GlobalMemoryBarrier> memory_barriers{};
};

/// A pass timed in a frame slot: where its timestamps are.
struct TimedPass
{
    std::uint32_t position{0};
    std::uint32_t query{0};    // its first timestamp (the second follows)
    PassQueue queue{PassQueue::GRAPHICS};
};

/// A heap of a frame in flight, shared by the transients of every plan it holds (one plan runs in a frame: their placements
/// never overlap in time). Made as large as the largest plan's heap of its class; remade larger when a plan needs more.
struct SlotHeap
{
    GraphResourceKind kind{GraphResourceKind::TEXTURE};
    std::uint32_t memory_type_bits{0};
    std::uint64_t size{0};
    std::uint64_t generation{0};                              // counts its remakes (transients placed in an older one are gone)
    std::unique_ptr<DeviceMemory> memory{};
};

/// The transients of one plan in a frame in flight.
struct SlotTransients
{
    std::uint64_t plan_key{0};                                // the plan they were made for
    std::uint64_t last_used_frame{0};
    bool built{false};
    std::uint64_t unplaced_bytes{0};                          // host-visible buffers and acceleration structures (not in heaps)
    std::vector<std::uint32_t> heaps{};                       // by planned heap: the slot heap it is placed in
    std::vector<std::uint64_t> heap_generations{};            // by planned heap: that slot heap's generation when placed
    std::vector<PhysicalResource> resources{};                // by declaration index (transients only)
    std::vector<std::unique_ptr<PhysicalView>> extra_views{}; // views of transients asked for beyond the planned ranges

    /// Destroys the objects (through the device's deleter).
    void clear() noexcept
    {
        extra_views.clear();
        resources.clear();
        heaps.clear();
        heap_generations.clear();
        unplaced_bytes = 0;
        built = false;
    }
};

/// The objects of one frame in flight: the transients of each cached plan (frames in flight never share a transient, so a
/// frame's first accesses discard what an earlier frame left without waiting for it), command pools, events and timestamps.
/// Reused once the GPU finished the frame that last used it.
struct FrameSlot
{
    std::uint64_t frame{0};                                   // the last frame executed with it (0: none)
    std::uint64_t memory_bytes{0};                            // heaps and unplaced transients of every plan
    std::vector<SlotHeap> heaps{};
    std::vector<SlotTransients> transients{};                 // at most cached_plans (reserved: never reallocated)
    std::uint32_t current{0};                                 // the transients of the frame being executed
    std::array<std::vector<std::unique_ptr<CommandPool>>, GRAPH_QUEUE_COUNT> pools{};
    std::array<std::vector<std::unique_ptr<CommandBuffer>>, GRAPH_QUEUE_COUNT> command_buffers{};
    std::array<std::uint32_t, GRAPH_QUEUE_COUNT> pools_used{};
    std::vector<std::unique_ptr<Event>> events{};
    std::uint32_t events_used{0};
    std::unique_ptr<QueryPool> timestamps{};
    std::uint32_t timestamps_used{0};
    std::vector<TimedPass> timed{};
    std::vector<std::string> timed_names{};                   // names of the passes timed (the plan may change before they are read)
};

/// The physical pair of a history resource (index 0 and 1; HistorySlot::current says which is this frame's).
struct HistoryPhysical
{
    std::array<PhysicalResource, 2> resources{};
    GraphTextureDescription texture{}; // what they were made for (resolved)
    GraphBufferDescription buffer{};
    std::uint64_t memory_bytes{0};     // both versions
    bool made{false};
};

/// What execution keeps from frame to frame.
struct ExecutionState
{
    std::array<std::unique_ptr<TimelineSemaphore>, GRAPH_QUEUE_COUNT> queue_timelines{};
    std::array<std::uint64_t, GRAPH_QUEUE_COUNT> queue_values{};  // the last value each queue's timeline is signaled to
    std::unique_ptr<TimelineSemaphore> frame_timeline{};          // value N: the GPU finished frame N
    std::uint64_t last_submitted_frame{0};
    std::vector<FrameSlot> slots{};
    std::vector<HistoryPhysical> history{};                       // by history slot
    std::vector<std::unique_ptr<PhysicalView>> imported_views{};  // views the graph made of imported images
    std::mutex views_mutex{};                                     // guards extra_views and imported_views while passes record
    std::vector<BoundResource> bound{};                           // by declaration index, this frame
    FrameSlot* current_slot{nullptr};                             // the slot of the frame being recorded
    std::vector<RecordingChunk> chunks{};
    std::vector<std::uint32_t> chunk_of{};                        // by pass position: the chunk recording it
    std::vector<std::uint8_t> event_recorded{};                   // by event: 1 = set and waited, 0 = a plain barrier at its consumer
    std::vector<ChunkScratch> scratch{};
    std::vector<CommandBufferHandle> command_buffer_handles{};    // by chunk
    std::vector<TimelineSemaphoreWait> timeline_waits{};
    std::vector<TimelineSemaphoreSignal> timeline_signals{};
    std::vector<SemaphoreWait> binary_waits{};
    std::vector<SemaphoreSignal> binary_signals{};
    std::vector<std::uint32_t> timestamp_of{};                    // by position: first timestamp query (NO_TIMESTAMP: untimed)
    std::vector<std::uint64_t> timestamp_values{};
    std::vector<PassTiming> timings{};
    std::vector<std::string> timing_names{};
    std::array<bool, GRAPH_QUEUE_COUNT> queue_timestamps{};       // whether each queue's family writes timestamps
    double nanoseconds_per_tick{1.0};

    static constexpr std::uint32_t NO_TIMESTAMP = ~0U;
};

/// The graph's state.
struct RenderGraphState
{
    Device* device{nullptr};
    RenderGraphDescription description{};
    std::uint64_t frame{0};
    std::vector<ResourceDeclaration> resources{};
    std::vector<AccessDeclaration> accesses{};
    std::vector<PassDeclaration> passes{};
    std::vector<std::uint32_t> dependencies{};
    std::vector<GraphIssue> issues{};
    ByteArena callables{};
    ByteArena names{};
    std::vector<HistorySlot> history{};
    std::array<QueueInformation, GRAPH_QUEUE_COUNT> queues{};
    CompiledGraph plan{};             // the plan of the frame (the most recently used)
    bool has_plan{false};
    std::uint64_t plan_frame{0};      // the frame that last used it
    std::vector<CompiledGraph> cached_plans{};        // the other plans kept (at most cached_plans - 1; reserved)
    std::vector<std::uint64_t> cached_plan_frames{};  // the frame that last used each
    std::uint64_t compiled_frame{0};  // the frame compile() last ran for
    std::uint64_t executed_frame{0};  // the frame execute() last submitted
    float render_scale{1.0F};
    RenderGraphStatistics statistics{};
    std::unique_ptr<ExecutionState> execution{}; // made by the first execute()

    /// @p name copied into the names arena (valid until the next frame).
    auto copy_name(std::string_view name) -> std::string_view;

    /// Destroys the frame's execute callables.
    void destroy_callables() noexcept;

    /// Adds a problem found while declaring (thrown by the next compilation, with the others).
    void add_issue(RenderGraphProblem problem, std::string_view pass, std::string_view resource, std::string message);

    /// The name of declared pass @p pass ("" outside passes).
    [[nodiscard]] auto pass_name(std::uint32_t pass) const -> std::string_view;
};

/// Compiles the frame's declarations into state.plan (compiler.cpp).
/// @throws RenderGraphError listing every problem found.
void compile_plan(RenderGraphState& state);

/// The topology key of the frame's declarations (compiler.cpp).
[[nodiscard]] auto topology_key(const RenderGraphState& state) -> std::uint64_t;

} // namespace gfx::render_graph
