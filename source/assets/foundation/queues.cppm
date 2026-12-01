/// @file queues.cppm
/// @brief Lock-free queues of the asset libraries, allocating nothing after construction:
/// - BoundedQueue: multi-producer multi-consumer, bounded (Vyukov's algorithm: one sequence number per cell), FIFO.
/// - SpscRing: one producer, one consumer, bounded (the IO thread's completions to the owning thread from AM1 on).
/// - IndexStack: many producers push slot indices (or a pre-linked chain of them, in one atomic operation) through links
///   the caller stores; one consumer takes everything at once (an exchange). The links are the slots' own fields, so a
///   batch of requests enters with one compare-and-swap whatever its size.
export module gfx.assets.foundation:queues;

import std;
import gfx.assets.enums;

export namespace gfx::assets
{

/// @brief A bounded multi-producer multi-consumer FIFO queue of trivially copyable values.
template<class Value>
    requires std::is_trivially_copyable_v<Value>
class BoundedQueue
{
public:
    /// @param capacity Values it holds at most (rounded up to a power of two, at least 2).
    explicit BoundedQueue(std::size_t capacity)
        : m_mask{std::bit_ceil(std::max<std::size_t>(capacity, 2)) - 1}
        , m_cells{std::make_unique<Cell[]>(m_mask + 1)}
    {
        // Each cell starts expecting the producer of its own position.
        for (std::size_t position = 0; position <= m_mask; ++position)
        {
            m_cells[position].sequence.store(position, std::memory_order_relaxed);
        }
    }

    BoundedQueue(const BoundedQueue&) = delete;
    auto operator=(const BoundedQueue&) -> BoundedQueue& = delete;

    /// @brief Appends @p value; false when the queue is full. Lock-free; any thread.
    [[nodiscard]] auto try_push(const Value& value) noexcept -> bool
    {
        std::size_t position = m_enqueue.load(std::memory_order_relaxed);
        Cell* cell = nullptr;
        while (true)
        {
            // The cell is free for this position when its sequence equals the position; behind it: full.
            cell = &m_cells[position & m_mask];
            const std::size_t sequence = cell->sequence.load(std::memory_order_acquire);
            const std::intptr_t difference = static_cast<std::intptr_t>(sequence) - static_cast<std::intptr_t>(position);
            if (difference == 0)
            {
                if (m_enqueue.compare_exchange_weak(position, position + 1, std::memory_order_relaxed))
                {
                    break;
                }
            }
            else if (difference < 0)
            {
                return false;
            }
            else
            {
                position = m_enqueue.load(std::memory_order_relaxed);
            }
        }
        cell->value = value;
        cell->sequence.store(position + 1, std::memory_order_release);
        return true;
    }

    /// @brief Removes the oldest value; std::nullopt when the queue is empty. Lock-free; any thread.
    [[nodiscard]] auto try_pop() noexcept -> std::optional<Value>
    {
        std::size_t position = m_dequeue.load(std::memory_order_relaxed);
        Cell* cell = nullptr;
        while (true)
        {
            // The cell holds this position's value when its sequence is one past the position; behind it: empty.
            cell = &m_cells[position & m_mask];
            const std::size_t sequence = cell->sequence.load(std::memory_order_acquire);
            const std::intptr_t difference = static_cast<std::intptr_t>(sequence) - static_cast<std::intptr_t>(position + 1);
            if (difference == 0)
            {
                if (m_dequeue.compare_exchange_weak(position, position + 1, std::memory_order_relaxed))
                {
                    break;
                }
            }
            else if (difference < 0)
            {
                return std::nullopt;
            }
            else
            {
                position = m_dequeue.load(std::memory_order_relaxed);
            }
        }
        const Value value = cell->value;
        cell->sequence.store(position + m_mask + 1, std::memory_order_release);
        return value;
    }

    /// @brief Values it holds at most.
    [[nodiscard]] auto capacity() const noexcept -> std::size_t
    {
        return m_mask + 1;
    }

    /// @brief Values queued, approximately (exact when no other thread pushes or pops).
    [[nodiscard]] auto approximate_size() const noexcept -> std::size_t
    {
        const std::size_t enqueued = m_enqueue.load(std::memory_order_relaxed);
        const std::size_t dequeued = m_dequeue.load(std::memory_order_relaxed);
        return enqueued > dequeued ? enqueued - dequeued : 0;
    }

private:
    struct Cell
    {
        std::atomic<std::size_t> sequence{0};
        Value value{};
    };

private:
    std::size_t m_mask = 0;
    std::unique_ptr<Cell[]> m_cells;
    alignas(CACHE_LINE_BYTES) std::atomic<std::size_t> m_enqueue{0};
    alignas(CACHE_LINE_BYTES) std::atomic<std::size_t> m_dequeue{0};
};

/// @brief A bounded single-producer single-consumer FIFO ring of trivially copyable values.
template<class Value>
    requires std::is_trivially_copyable_v<Value>
class SpscRing
{
public:
    /// @param capacity Values it holds at most (rounded up to a power of two, at least 2).
    explicit SpscRing(std::size_t capacity)
        : m_mask{std::bit_ceil(std::max<std::size_t>(capacity, 2)) - 1}
        , m_values{std::make_unique<Value[]>(m_mask + 1)}
    {
    }

    SpscRing(const SpscRing&) = delete;
    auto operator=(const SpscRing&) -> SpscRing& = delete;

    /// @brief Appends @p value; false when full. The producer thread only.
    [[nodiscard]] auto try_push(const Value& value) noexcept -> bool
    {
        const std::size_t tail = m_tail.load(std::memory_order_relaxed);
        if (tail - m_head.load(std::memory_order_acquire) > m_mask)
        {
            return false;
        }
        m_values[tail & m_mask] = value;
        m_tail.store(tail + 1, std::memory_order_release);
        return true;
    }

    /// @brief Removes the oldest value; std::nullopt when empty. The consumer thread only.
    [[nodiscard]] auto try_pop() noexcept -> std::optional<Value>
    {
        const std::size_t head = m_head.load(std::memory_order_relaxed);
        if (head == m_tail.load(std::memory_order_acquire))
        {
            return std::nullopt;
        }
        const Value value = m_values[head & m_mask];
        m_head.store(head + 1, std::memory_order_release);
        return value;
    }

    /// @brief Values it holds at most.
    [[nodiscard]] auto capacity() const noexcept -> std::size_t
    {
        return m_mask + 1;
    }

private:
    std::size_t m_mask = 0;
    std::unique_ptr<Value[]> m_values;
    alignas(CACHE_LINE_BYTES) std::atomic<std::size_t> m_head{0};
    alignas(CACHE_LINE_BYTES) std::atomic<std::size_t> m_tail{0};
};

/// @brief An intrusive multi-producer single-consumer stack of indices: producers push an index (or a chain they linked
///        themselves) with one compare-and-swap; the consumer takes the whole stack with one exchange and walks it.
///        The links are the caller's: `link_of(index)` returns the std::atomic<std::uint32_t> holding the next index.
class IndexStack
{
public:
    /// @brief Pushes @p index. Lock-free; any thread. The caller owns @p index's link until it is taken.
    template<class LinkOf>
    void push(std::uint32_t index,
              LinkOf&& link_of) noexcept
    {
        push_chain(index, index, std::forward<LinkOf>(link_of));
    }

    /// @brief Pushes the chain @p first → ... → @p last (linked by the caller through link_of) at once: one atomic
    ///        operation whatever its length.
    template<class LinkOf>
    void push_chain(std::uint32_t first,
                    std::uint32_t last,
                    LinkOf&& link_of) noexcept
    {
        std::uint32_t head = m_head.load(std::memory_order_relaxed);
        do
        {
            link_of(last).store(head, std::memory_order_relaxed);
        } while (!m_head.compare_exchange_weak(head, first, std::memory_order_release, std::memory_order_relaxed));
    }

    /// @brief Takes every index pushed so far: the first one (NO_ASSET_INDEX when empty), whose links lead to the others
    ///        (most recent first). The consumer thread only.
    [[nodiscard]] auto take_all() noexcept -> std::uint32_t
    {
        return m_head.exchange(NO_ASSET_INDEX, std::memory_order_acquire);
    }

    /// @brief Whether nothing is pushed (approximate while producers push).
    [[nodiscard]] auto empty() const noexcept -> bool
    {
        return m_head.load(std::memory_order_relaxed) == NO_ASSET_INDEX;
    }

private:
    alignas(CACHE_LINE_BYTES) std::atomic<std::uint32_t> m_head{NO_ASSET_INDEX};
};

} // namespace gfx::assets
