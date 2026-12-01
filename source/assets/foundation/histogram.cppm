/// @file histogram.cppm
/// @brief Latency histograms: log-linear buckets (LATENCY_HISTOGRAM_SUB_BUCKETS per power of two, exact below that), so a
///        percentile is within 1/32 of the value recorded whatever its scale (a microsecond decode, a second-long load).
///        Recording is one relaxed atomic add (any thread, wait-free); reading sums the buckets (statistics are read far
///        less often than recorded). The asset pipeline records every stage of every asset into them.
export module gfx.assets.foundation:histogram;

import std;
import gfx.assets.enums;

export namespace gfx::assets
{

/// @brief Percentiles of a histogram, in nanoseconds (0 when it is empty).
struct LatencySummary
{
    std::uint64_t count = 0;                  ///< Values recorded.
    std::chrono::nanoseconds mean{};          ///< Their mean.
    std::chrono::nanoseconds p50{};           ///< Median.
    std::chrono::nanoseconds p90{};           ///< 90th percentile.
    std::chrono::nanoseconds p99{};           ///< 99th percentile.
    std::chrono::nanoseconds p999{};          ///< 99.9th percentile.
    std::chrono::nanoseconds maximum{};       ///< Largest value recorded.
};

/// @brief A histogram of durations (see the file's description).
class LatencyHistogram
{
public:
    /// @brief Buckets: values below LATENCY_HISTOGRAM_SUB_BUCKETS exactly, then LATENCY_HISTOGRAM_SUB_BUCKETS per power of two.
    static constexpr std::uint32_t BUCKETS = LATENCY_HISTOGRAM_SUB_BUCKETS * LATENCY_HISTOGRAM_OCTAVES;

    /// @brief The bucket of @p value (nanoseconds); the last bucket takes every larger value.
    [[nodiscard]] static constexpr auto bucket_of(std::uint64_t value) noexcept -> std::uint32_t
    {
        constexpr std::uint32_t SUB_BITS = std::countr_zero(LATENCY_HISTOGRAM_SUB_BUCKETS);
        if (value < LATENCY_HISTOGRAM_SUB_BUCKETS)
        {
            return static_cast<std::uint32_t>(value);
        }
        const auto exponent = static_cast<std::uint32_t>(std::bit_width(value) - 1);
        const auto mantissa = static_cast<std::uint32_t>((value >> (exponent - SUB_BITS)) & (LATENCY_HISTOGRAM_SUB_BUCKETS - 1));
        const std::uint32_t bucket = LATENCY_HISTOGRAM_SUB_BUCKETS * (exponent - SUB_BITS + 1) + mantissa;
        return std::min(bucket, BUCKETS - 1);
    }

    /// @brief The smallest value of bucket @p bucket.
    [[nodiscard]] static constexpr auto bucket_lower(std::uint32_t bucket) noexcept -> std::uint64_t
    {
        constexpr std::uint32_t SUB_BITS = std::countr_zero(LATENCY_HISTOGRAM_SUB_BUCKETS);
        if (bucket < LATENCY_HISTOGRAM_SUB_BUCKETS)
        {
            return bucket;
        }
        const std::uint32_t exponent = bucket / LATENCY_HISTOGRAM_SUB_BUCKETS + SUB_BITS - 1;
        const std::uint64_t mantissa = bucket % LATENCY_HISTOGRAM_SUB_BUCKETS;
        return (std::uint64_t{LATENCY_HISTOGRAM_SUB_BUCKETS} + mantissa) << (exponent - SUB_BITS);
    }

    /// @brief The value a percentile in bucket @p bucket reports: its middle (exact below LATENCY_HISTOGRAM_SUB_BUCKETS).
    [[nodiscard]] static constexpr auto bucket_value(std::uint32_t bucket) noexcept -> std::uint64_t
    {
        if (bucket < LATENCY_HISTOGRAM_SUB_BUCKETS)
        {
            return bucket;
        }
        const std::uint64_t lower = bucket_lower(bucket);
        const std::uint64_t upper = bucket + 1 < BUCKETS ? bucket_lower(bucket + 1) : lower * 2;
        return lower + (upper - lower) / 2;
    }

    /// @brief Records @p value. Any thread; wait-free.
    void record(std::chrono::nanoseconds value) noexcept
    {
        const auto nanoseconds = static_cast<std::uint64_t>(std::max<std::int64_t>(0, value.count()));
        m_buckets[bucket_of(nanoseconds)].fetch_add(1, std::memory_order_relaxed);
        m_sum.fetch_add(nanoseconds, std::memory_order_relaxed);
        std::uint64_t maximum = m_maximum.load(std::memory_order_relaxed);
        while (nanoseconds > maximum && !m_maximum.compare_exchange_weak(maximum, nanoseconds, std::memory_order_relaxed))
        {
        }
    }

    /// @brief Values recorded.
    [[nodiscard]] auto count() const noexcept -> std::uint64_t
    {
        std::uint64_t total = 0;
        for (const std::atomic<std::uint64_t>& bucket : m_buckets)
        {
            total += bucket.load(std::memory_order_relaxed);
        }
        return total;
    }

    /// @brief The value below which @p fraction (in [0, 1]) of the values lie (0 when empty).
    [[nodiscard]] auto percentile(double fraction) const noexcept -> std::chrono::nanoseconds
    {
        const std::uint64_t total = count();
        if (total == 0)
        {
            return std::chrono::nanoseconds{0};
        }
        const auto rank = static_cast<std::uint64_t>(std::ceil(std::clamp(fraction, 0.0, 1.0) * static_cast<double>(total)));
        std::uint64_t seen = 0;
        for (std::uint32_t bucket = 0; bucket < BUCKETS; ++bucket)
        {
            seen += m_buckets[bucket].load(std::memory_order_relaxed);
            if (seen >= std::max<std::uint64_t>(rank, 1))
            {
                // Never above the largest value recorded (the last bucket's middle may be).
                return std::chrono::nanoseconds{static_cast<std::int64_t>(std::min(bucket_value(bucket), m_maximum.load(std::memory_order_relaxed)))};
            }
        }
        return std::chrono::nanoseconds{static_cast<std::int64_t>(m_maximum.load(std::memory_order_relaxed))};
    }

    /// @brief Count, mean, the usual percentiles and the maximum.
    [[nodiscard]] auto summary() const noexcept -> LatencySummary
    {
        const std::uint64_t total = count();
        if (total == 0)
        {
            return LatencySummary{};
        }
        return LatencySummary{
            .count = total,
            .mean = std::chrono::nanoseconds{static_cast<std::int64_t>(m_sum.load(std::memory_order_relaxed) / total)},
            .p50 = percentile(0.5),
            .p90 = percentile(0.9),
            .p99 = percentile(0.99),
            .p999 = percentile(0.999),
            .maximum = std::chrono::nanoseconds{static_cast<std::int64_t>(m_maximum.load(std::memory_order_relaxed))},
        };
    }

    /// @brief Forgets every value (not atomic with concurrent recording: values recorded meanwhile may survive or not).
    void clear() noexcept
    {
        for (std::atomic<std::uint64_t>& bucket : m_buckets)
        {
            bucket.store(0, std::memory_order_relaxed);
        }
        m_sum.store(0, std::memory_order_relaxed);
        m_maximum.store(0, std::memory_order_relaxed);
    }

private:
    std::array<std::atomic<std::uint64_t>, BUCKETS> m_buckets{};
    std::atomic<std::uint64_t> m_sum{0};
    std::atomic<std::uint64_t> m_maximum{0};
};

// The buckets cover the range and are ordered.
static_assert(LatencyHistogram::bucket_of(0) == 0 && LatencyHistogram::bucket_of(15) == 15 && LatencyHistogram::bucket_of(16) == 16);
static_assert(LatencyHistogram::bucket_of(31) == 31 && LatencyHistogram::bucket_of(32) == 32 && LatencyHistogram::bucket_of(34) == 33);
static_assert(LatencyHistogram::bucket_lower(LatencyHistogram::bucket_of(1'000'000)) <= 1'000'000);
static_assert(LatencyHistogram::bucket_lower(LatencyHistogram::bucket_of(1'000'000) + 1) > 1'000'000);
static_assert(LatencyHistogram::bucket_of(std::numeric_limits<std::uint64_t>::max()) == LatencyHistogram::BUCKETS - 1);

} // namespace gfx::assets
