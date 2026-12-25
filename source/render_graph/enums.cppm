/// @file enums.cppm
/// @brief Every enumeration and constant of the render graph (docs/render-design.md). No other file of the library defines
///        either; the enumeration machinery (traits, verification, bitmask operators, spelling and parsing) comes from
///        gfx.core.enums, which this module re-exports.
///
/// Conventions: enumerators and constants use SCREAMING_SNAKE_CASE and full words; names that platform headers define as
/// macros are avoided, which a CTest test checks.
export module gfx.render_graph.enums;

import std;
export import gfx.core.enums;

export namespace gfx::render_graph
{

// The bitmask operators and helpers of gfx, found by argument-dependent lookup for the bitmask enumerations of this
// namespace too.
using gfx::operator|;
using gfx::operator&;
using gfx::operator^;
using gfx::operator~;
using gfx::operator|=;
using gfx::operator&=;
using gfx::operator^=;
using gfx::has_all;
using gfx::has_any;
using gfx::is_empty;
using gfx::to_string;

// =================================================================================================
// Enumerations
// =================================================================================================

/// @brief A part of the render graph, named by its errors ("[gfx::render_graph::COMPILATION] ...").
enum class RenderGraphSubsystem : std::uint8_t
{
    DECLARATION, ///< Passes, resources and their accesses as the application declares them.
    COMPILATION, ///< Validation, culling, ordering, queues, barriers, lifetimes and aliasing.
    EXECUTION,   ///< Physical resources, recording and submission.
};

/// @brief What a pass does, which decides what its execute callable receives and where it may run.
enum class PassKind : std::uint8_t
{
    RASTER,         ///< A rendering pass the graph begins from the declared attachments: execute gets RenderingCommands&.
    GRAPHICS,       ///< Graphics-queue work outside a rendering pass (blits, resolves, mip generation): GraphicsRecorder&.
    COMPUTE,        ///< Compute work on the graphics queue: ComputeRecorder&.
    ASYNC_COMPUTE,  ///< Compute work on the asynchronous compute queue when the device and the options allow it: ComputeRecorder&.
    TRANSFER,       ///< Copies on the graphics queue: TransferRecorder&.
    ASYNC_TRANSFER, ///< Copies on the transfer queue when the device and the options allow it: TransferRecorder&.
    RAY_TRACING,    ///< Ray tracing and acceleration structure builds on the graphics queue: ComputeRecorder&.
    HOST,           ///< CPU work run while the frame is recorded (writing host-visible buffers): no recorder.
};

/// @brief Where a pass runs once queues are assigned.
enum class PassQueue : std::uint8_t
{
    GRAPHICS, ///< The device's graphics queue.
    COMPUTE,  ///< The device's compute queue (asynchronous compute).
    TRANSFER, ///< The device's transfer queue.
    HOST,     ///< The CPU (host passes).
};

/// @brief The kind of a virtual resource.
enum class GraphResourceKind : std::uint8_t
{
    TEXTURE,                ///< An image (and the views the graph makes of it).
    BUFFER,                 ///< A buffer.
    ACCELERATION_STRUCTURE, ///< A ray tracing acceleration structure.
};

/// @brief Who owns a virtual resource's memory and how long its contents live.
enum class ResourceLifetime : std::uint8_t
{
    TRANSIENT,        ///< Created by the graph for the frame; its memory may alias other transients.
    IMPORTED,         ///< Owned by the application (a swapchain image, an asset's texture): states declared on import.
    HISTORY_PREVIOUS, ///< Last frame's contents of a history resource (read only).
    HISTORY_CURRENT,  ///< This frame's contents of a history resource, kept for the next frame.
};

/// @brief How a texture's extent is given.
enum class TextureSizeKind : std::uint8_t
{
    IN_TEXELS, ///< An extent in texels.
    SCALED,    ///< A scale of the graph's reference extent (resizes with it).
};

/// @brief How an access treats the contents it finds.
enum class AccessMode : std::uint8_t
{
    READ,       ///< Reads the contents.
    WRITE,      ///< Writes without reading: the previous contents are discarded.
    READ_WRITE, ///< Reads and writes: the previous contents are kept and modified.
};

/// @brief What an attachment access is.
enum class AttachmentRole : std::uint8_t
{
    NONE,          ///< Not an attachment.
    COLOR,         ///< A color attachment.
    DEPTH_STENCIL, ///< The depth/stencil attachment.
    RESOLVE,       ///< The single-sampled image a color attachment resolves into.
};

/// @brief What an attachment's contents are at the start of a rendering pass.
enum class LoadKind : std::uint8_t
{
    KEEP,    ///< The previous contents (a read and write access).
    CLEAR,   ///< Cleared to the given value.
    DISCARD, ///< Undefined: every pixel is written.
};

/// @brief When asynchronous queues are used.
enum class AsyncQueuePolicy : std::uint8_t
{
    AUTOMATIC, ///< Only when the asynchronous queue belongs to another queue family than the graphics queue (where it can
               ///< run beside it); on devices whose queues share one family, asynchronous passes run on the graphics queue.
    ALWAYS,    ///< Whenever the device has the queue (tests of semaphores on devices whose queues share a family).
    NEVER,     ///< Never: every pass runs on the graphics queue.
};

/// @brief Why a barrier exists.
enum class BarrierRole : std::uint8_t
{
    TRANSITION, ///< A hazard or layout change between two accesses on one queue.
    ALIASING,   ///< The first access of a transient placed where an earlier transient's memory was.
    RELEASE,    ///< The releasing half of a queue family ownership transfer.
    ACQUIRE,    ///< The acquiring half of a queue family ownership transfer.
    FINAL,      ///< An imported resource moved to its final state after its last access.
};

/// @brief What a validation found wrong (RenderGraphError lists every problem of a compilation).
enum class RenderGraphProblem : std::uint8_t
{
    READ_BEFORE_WRITE,      ///< A read of what no pass wrote this frame (a transient, a history's current version, an UNDEFINED import).
    CYCLE,                  ///< The passes' dependencies form a cycle.
    CONFLICTING_ACCESS,     ///< One pass accesses overlapping subresources in incompatible ways.
    CONFLICTING_WRITE,      ///< A version of a resource written by two passes (only the latest version may be written).
    INVALID_STATE,          ///< A state that does not apply to the resource kind, or a read with a writing state, a write with a reading one.
    STAGE_MISMATCH,         ///< A state whose stages the pass's kind cannot run (a fragment shader read in a compute pass).
    FORMAT_MISMATCH,        ///< An attachment whose format cannot be one (a depth format as a color attachment, ...).
    USAGE_MISMATCH,         ///< An imported resource without the usage an access needs.
    INVALID_SUBRESOURCE,    ///< Mip levels or array layers outside the texture, a byte range outside the buffer.
    INVALID_DESCRIPTION,    ///< A resource description that cannot be created (no format, an empty extent, ...).
    INVALID_HANDLE,         ///< A handle this graph did not issue this frame, or of the wrong kind.
    UNDECLARED_ACCESS,      ///< A pass used a resource it did not declare.
    HOST_READ_OF_GPU_WRITE, ///< A host pass reads what a GPU pass writes in the same frame.
    MISSING_ATTACHMENT,     ///< A raster pass without any attachment, or attachments of different extents.
    HISTORY_NOT_WRITTEN,    ///< A history resource's current contents not written by any pass.
};

// =================================================================================================
// Constants
// =================================================================================================

/// @brief Largest resource index a graph handle holds (20 bits; the all-ones value is the invalid handle).
inline constexpr std::uint32_t MAXIMUM_GRAPH_RESOURCE_INDEX = (1U << 20U) - 2U;

/// @brief Largest version of a resource (12 bits): each write makes the next version.
inline constexpr std::uint32_t MAXIMUM_GRAPH_RESOURCE_VERSION = (1U << 12U) - 1U;

/// @brief Bits of a graph handle holding the resource index.
inline constexpr std::uint32_t GRAPH_RESOURCE_INDEX_BITS = 20;

/// @brief Largest number of passes one frame declares.
inline constexpr std::uint32_t MAXIMUM_GRAPH_PASSES = 1U << 16U;

/// @brief Frames the CPU records ahead of the GPU unless the graph's description says otherwise.
inline constexpr std::uint32_t DEFAULT_GRAPH_FRAMES_IN_FLIGHT = 2;

/// @brief Compiled plans a graph keeps unless its description says otherwise: frames that alternate between topologies (a
///        pass now and then, captures every few frames, effects switched on and off) take their plan from the cache, and each
///        frame in flight keeps every cached plan's transients, placed in heaps the plans share.
inline constexpr std::uint32_t DEFAULT_GRAPH_CACHED_PLANS = 4;

/// @brief Bytes the per-frame arena of execute callables starts with (it grows to the largest frame, then stays).
inline constexpr std::size_t GRAPH_ARENA_INITIAL_BYTES = 64U * 1024U;

/// @brief Timestamps written per pass (its start and its end).
inline constexpr std::uint32_t GRAPH_TIMESTAMPS_PER_PASS = 2;

/// @brief Passes a recording chunk holds at most (a chunk is recorded by one job into one command buffer).
inline constexpr std::uint32_t GRAPH_PASSES_PER_CHUNK = 16;

/// @brief Queues a graph may submit to (graphics, compute, transfer).
inline constexpr std::uint32_t GRAPH_QUEUE_COUNT = 3;

/// @brief Largest number of surviving passes whose transients the compiler aliases (it keeps a bit per pair of passes);
///        larger frames give each transient its own memory.
inline constexpr std::uint32_t MAXIMUM_ALIASING_PASSES = 4096;

} // namespace gfx::render_graph

// =================================================================================================
// Enumeration traits (names, bitmask or not), verified below
// =================================================================================================

export namespace gfx
{

template<>
struct EnumerationTraits<render_graph::RenderGraphSubsystem>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::string_view BACKEND_LIBRARY = "gfx::render_graph"; ///< Errors name these "gfx::render_graph::<NAME>".
    static constexpr std::array NAMES{
        EnumeratorName{render_graph::RenderGraphSubsystem::DECLARATION, "DECLARATION"},
        EnumeratorName{render_graph::RenderGraphSubsystem::COMPILATION, "COMPILATION"},
        EnumeratorName{render_graph::RenderGraphSubsystem::EXECUTION, "EXECUTION"},
    };
};

template<>
struct EnumerationTraits<render_graph::PassKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{render_graph::PassKind::RASTER, "RASTER"},
        EnumeratorName{render_graph::PassKind::GRAPHICS, "GRAPHICS"},
        EnumeratorName{render_graph::PassKind::COMPUTE, "COMPUTE"},
        EnumeratorName{render_graph::PassKind::ASYNC_COMPUTE, "ASYNC_COMPUTE"},
        EnumeratorName{render_graph::PassKind::TRANSFER, "TRANSFER"},
        EnumeratorName{render_graph::PassKind::ASYNC_TRANSFER, "ASYNC_TRANSFER"},
        EnumeratorName{render_graph::PassKind::RAY_TRACING, "RAY_TRACING"},
        EnumeratorName{render_graph::PassKind::HOST, "HOST"},
    };
};

template<>
struct EnumerationTraits<render_graph::PassQueue>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{render_graph::PassQueue::GRAPHICS, "GRAPHICS"},
        EnumeratorName{render_graph::PassQueue::COMPUTE, "COMPUTE"},
        EnumeratorName{render_graph::PassQueue::TRANSFER, "TRANSFER"},
        EnumeratorName{render_graph::PassQueue::HOST, "HOST"},
    };
};

template<>
struct EnumerationTraits<render_graph::GraphResourceKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{render_graph::GraphResourceKind::TEXTURE, "TEXTURE"},
        EnumeratorName{render_graph::GraphResourceKind::BUFFER, "BUFFER"},
        EnumeratorName{render_graph::GraphResourceKind::ACCELERATION_STRUCTURE, "ACCELERATION_STRUCTURE"},
    };
};

template<>
struct EnumerationTraits<render_graph::ResourceLifetime>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{render_graph::ResourceLifetime::TRANSIENT, "TRANSIENT"},
        EnumeratorName{render_graph::ResourceLifetime::IMPORTED, "IMPORTED"},
        EnumeratorName{render_graph::ResourceLifetime::HISTORY_PREVIOUS, "HISTORY_PREVIOUS"},
        EnumeratorName{render_graph::ResourceLifetime::HISTORY_CURRENT, "HISTORY_CURRENT"},
    };
};

template<>
struct EnumerationTraits<render_graph::TextureSizeKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{render_graph::TextureSizeKind::IN_TEXELS, "IN_TEXELS"},
        EnumeratorName{render_graph::TextureSizeKind::SCALED, "SCALED"},
    };
};

template<>
struct EnumerationTraits<render_graph::AccessMode>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{render_graph::AccessMode::READ, "READ"},
        EnumeratorName{render_graph::AccessMode::WRITE, "WRITE"},
        EnumeratorName{render_graph::AccessMode::READ_WRITE, "READ_WRITE"},
    };
};

template<>
struct EnumerationTraits<render_graph::AttachmentRole>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{render_graph::AttachmentRole::NONE, "NONE"},
        EnumeratorName{render_graph::AttachmentRole::COLOR, "COLOR"},
        EnumeratorName{render_graph::AttachmentRole::DEPTH_STENCIL, "DEPTH_STENCIL"},
        EnumeratorName{render_graph::AttachmentRole::RESOLVE, "RESOLVE"},
    };
};

template<>
struct EnumerationTraits<render_graph::LoadKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{render_graph::LoadKind::KEEP, "KEEP"},
        EnumeratorName{render_graph::LoadKind::CLEAR, "CLEAR"},
        EnumeratorName{render_graph::LoadKind::DISCARD, "DISCARD"},
    };
};

template<>
struct EnumerationTraits<render_graph::AsyncQueuePolicy>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{render_graph::AsyncQueuePolicy::AUTOMATIC, "AUTOMATIC"},
        EnumeratorName{render_graph::AsyncQueuePolicy::ALWAYS, "ALWAYS"},
        EnumeratorName{render_graph::AsyncQueuePolicy::NEVER, "NEVER"},
    };
};

template<>
struct EnumerationTraits<render_graph::BarrierRole>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{render_graph::BarrierRole::TRANSITION, "TRANSITION"},
        EnumeratorName{render_graph::BarrierRole::ALIASING, "ALIASING"},
        EnumeratorName{render_graph::BarrierRole::RELEASE, "RELEASE"},
        EnumeratorName{render_graph::BarrierRole::ACQUIRE, "ACQUIRE"},
        EnumeratorName{render_graph::BarrierRole::FINAL, "FINAL"},
    };
};

template<>
struct EnumerationTraits<render_graph::RenderGraphProblem>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{render_graph::RenderGraphProblem::READ_BEFORE_WRITE, "READ_BEFORE_WRITE"},
        EnumeratorName{render_graph::RenderGraphProblem::CYCLE, "CYCLE"},
        EnumeratorName{render_graph::RenderGraphProblem::CONFLICTING_ACCESS, "CONFLICTING_ACCESS"},
        EnumeratorName{render_graph::RenderGraphProblem::CONFLICTING_WRITE, "CONFLICTING_WRITE"},
        EnumeratorName{render_graph::RenderGraphProblem::INVALID_STATE, "INVALID_STATE"},
        EnumeratorName{render_graph::RenderGraphProblem::STAGE_MISMATCH, "STAGE_MISMATCH"},
        EnumeratorName{render_graph::RenderGraphProblem::FORMAT_MISMATCH, "FORMAT_MISMATCH"},
        EnumeratorName{render_graph::RenderGraphProblem::USAGE_MISMATCH, "USAGE_MISMATCH"},
        EnumeratorName{render_graph::RenderGraphProblem::INVALID_SUBRESOURCE, "INVALID_SUBRESOURCE"},
        EnumeratorName{render_graph::RenderGraphProblem::INVALID_DESCRIPTION, "INVALID_DESCRIPTION"},
        EnumeratorName{render_graph::RenderGraphProblem::INVALID_HANDLE, "INVALID_HANDLE"},
        EnumeratorName{render_graph::RenderGraphProblem::UNDECLARED_ACCESS, "UNDECLARED_ACCESS"},
        EnumeratorName{render_graph::RenderGraphProblem::HOST_READ_OF_GPU_WRITE, "HOST_READ_OF_GPU_WRITE"},
        EnumeratorName{render_graph::RenderGraphProblem::MISSING_ATTACHMENT, "MISSING_ATTACHMENT"},
        EnumeratorName{render_graph::RenderGraphProblem::HISTORY_NOT_WRITTEN, "HISTORY_NOT_WRITTEN"},
    };
};

} // namespace gfx

namespace gfx::enumeration_verification
{

static_assert(verify<render_graph::RenderGraphSubsystem>(), "EnumerationTraits<RenderGraphSubsystem>::NAMES is out of sync with the enumeration");
static_assert(verify<render_graph::PassKind>(), "EnumerationTraits<PassKind>::NAMES is out of sync with the enumeration");
static_assert(verify<render_graph::PassQueue>(), "EnumerationTraits<PassQueue>::NAMES is out of sync with the enumeration");
static_assert(verify<render_graph::GraphResourceKind>(), "EnumerationTraits<GraphResourceKind>::NAMES is out of sync with the enumeration");
static_assert(verify<render_graph::ResourceLifetime>(), "EnumerationTraits<ResourceLifetime>::NAMES is out of sync with the enumeration");
static_assert(verify<render_graph::TextureSizeKind>(), "EnumerationTraits<TextureSizeKind>::NAMES is out of sync with the enumeration");
static_assert(verify<render_graph::AccessMode>(), "EnumerationTraits<AccessMode>::NAMES is out of sync with the enumeration");
static_assert(verify<render_graph::AttachmentRole>(), "EnumerationTraits<AttachmentRole>::NAMES is out of sync with the enumeration");
static_assert(verify<render_graph::LoadKind>(), "EnumerationTraits<LoadKind>::NAMES is out of sync with the enumeration");
static_assert(verify<render_graph::AsyncQueuePolicy>(), "EnumerationTraits<AsyncQueuePolicy>::NAMES is out of sync with the enumeration");
static_assert(verify<render_graph::BarrierRole>(), "EnumerationTraits<BarrierRole>::NAMES is out of sync with the enumeration");
static_assert(verify<render_graph::RenderGraphProblem>(), "EnumerationTraits<RenderGraphProblem>::NAMES is out of sync with the enumeration");

} // namespace gfx::enumeration_verification
