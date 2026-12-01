// The shard of each thread, chosen once (a thread_local here, in the implementation: a thread_local variable reached across
// module boundaries is not portable with GCC 16's modules, as the profiler found).
module gfx.assets.foundation;

import std;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

std::atomic<std::uint32_t> g_next_shard{0};

} // namespace

auto
counter_shard() noexcept -> std::uint32_t
{
    thread_local const std::uint32_t shard = g_next_shard.fetch_add(1, std::memory_order_relaxed) % ASSET_COUNTER_SHARDS;
    return shard;
}

} // namespace gfx::assets
