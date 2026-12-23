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
    std::string description_key{};        // the description it was made with (a change starts it again)
};

/// One of the device's queues.
struct QueueInformation
{
    bool available{false};
    std::uint32_t family{0};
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
    CompiledGraph plan{};
    bool has_plan{false};
    RenderGraphStatistics statistics{};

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
