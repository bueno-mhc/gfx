/// @file foundation.cppm
/// @brief The foundation of the asset libraries (layer 1 of docs/asset-manager-design.md): lock-free queues (bounded MPMC,
///        SPSC ring, intrusive index stack), sharded counters and the Task coroutine type. The core and the pipeline are
///        built on them; nothing here knows about assets.
export module gfx.assets.foundation;

export import :queues;
export import :counters;
export import :task;
export import :histogram;
