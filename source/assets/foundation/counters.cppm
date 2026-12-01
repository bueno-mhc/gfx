/// @file counters.cppm
/// @brief Counters many threads add to without sharing a cache line: each thread adds to its own shard (chosen once per
///        thread), and the total is summed when read (lazily: statistics are read far less often than counted).
export module gfx.assets.foundation:counters;

import std;
import gfx.assets.enums;

export namespace gfx::assets
{

/// @brief This thread's shard: an index in [0, ASSET_COUNTER_SHARDS) chosen at its first call (threads in turn).
[[nodiscard]] auto counter_shard() noexcept -> std::uint32_t;

/// @brief A 64-bit counter split over ASSET_COUNTER_SHARDS cache lines.
class ShardedCounter
{
public:
    /// @brief Adds @p amount on this thread's shard. Wait-free; any thread.
    void add(std::uint64_t amount = 1) noexcept
    {
        m_shards[counter_shard()].value.fetch_add(amount, std::memory_order_relaxed);
    }

    /// @brief The sum of every shard (exact when no thread adds meanwhile).
    [[nodiscard]] auto total() const noexcept -> std::uint64_t
    {
        std::uint64_t sum = 0;
        for (const Shard& shard : m_shards)
        {
            sum += shard.value.load(std::memory_order_relaxed);
        }
        return sum;
    }

private:
    struct alignas(CACHE_LINE_BYTES) Shard
    {
        std::atomic<std::uint64_t> value{0};
    };

private:
    std::array<Shard, ASSET_COUNTER_SHARDS> m_shards{};
};

} // namespace gfx::assets
