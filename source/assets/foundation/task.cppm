/// @file task.cppm
/// @brief Task<Value>: the coroutine type of the asset libraries' asynchronous forms (AssetManager::load_async(), tools,
///        loading screens). It starts at once (eager), runs until it awaits something, and keeps its result until read.
///        An awaiting coroutine resumes when the task completes (symmetric transfer, no recursion).
///
/// Threading: a task is used on one thread — the thread that awaits it, polls done() and destroys it. The asset manager
/// resumes its own awaiters on its owning thread, in pump(). The coroutine frame is allocated by the compiler (operator
/// new) when the task is made: tasks are for tools and loading screens, not the per-frame path.
export module gfx.assets.foundation:task;

import std;

export namespace gfx::assets
{

/// @brief An eagerly started coroutine producing a @p Value.
template<class Value>
class Task
{
public:
    /// @brief The promise the compiler makes for a coroutine returning Task<Value>.
    struct promise_type
    {
        std::optional<Value> result{};
        std::exception_ptr failure{};
        std::coroutine_handle<> continuation{};

        [[nodiscard]] auto get_return_object() noexcept -> Task
        {
            return Task{std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        [[nodiscard]] auto initial_suspend() const noexcept -> std::suspend_never
        {
            return {};
        }

        /// Suspends at the end (the result stays until the task is destroyed) and resumes the awaiting coroutine, if any.
        [[nodiscard]] auto final_suspend() const noexcept
        {
            struct Final
            {
                [[nodiscard]] auto await_ready() const noexcept -> bool
                {
                    return false;
                }

                [[nodiscard]] auto await_suspend(std::coroutine_handle<promise_type> coroutine) const noexcept -> std::coroutine_handle<>
                {
                    const std::coroutine_handle<> continuation = coroutine.promise().continuation;
                    return continuation ? continuation : std::noop_coroutine();
                }

                void await_resume() const noexcept
                {
                }
            };
            return Final{};
        }

        template<class From>
        void return_value(From&& value)
        {
            result.emplace(std::forward<From>(value));
        }

        void unhandled_exception() noexcept
        {
            failure = std::current_exception();
        }
    };

    /// @brief An empty task (done, no result).
    Task() noexcept = default;

    Task(Task&& other) noexcept
        : m_coroutine{std::exchange(other.m_coroutine, nullptr)}
    {
    }

    auto operator=(Task&& other) noexcept -> Task&
    {
        if (this != &other)
        {
            destroy();
            m_coroutine = std::exchange(other.m_coroutine, nullptr);
        }
        return *this;
    }

    Task(const Task&) = delete;
    auto operator=(const Task&) -> Task& = delete;

    /// @brief Destroys the coroutine (wherever it is suspended: its awaiters unregister themselves).
    ~Task()
    {
        destroy();
    }

    /// @brief Whether the coroutine has finished (its result or exception is ready); true for an empty task.
    [[nodiscard]] auto done() const noexcept -> bool
    {
        return !m_coroutine || m_coroutine.done();
    }

    /// @brief The result. Precondition: done() and not empty.
    /// @throws What the coroutine threw.
    [[nodiscard]] auto result() & -> Value&
    {
        const promise_type& promise = m_coroutine.promise();
        if (promise.failure)
        {
            std::rethrow_exception(promise.failure);
        }
        return *m_coroutine.promise().result;
    }

    /// @brief Awaits the task from another coroutine: resumes it when the task finishes, giving the result (moved out).
    [[nodiscard]] auto operator co_await() & noexcept
    {
        struct Awaiter
        {
            std::coroutine_handle<promise_type> coroutine;

            [[nodiscard]] auto await_ready() const noexcept -> bool
            {
                return !coroutine || coroutine.done();
            }

            void await_suspend(std::coroutine_handle<> awaiting) const noexcept
            {
                coroutine.promise().continuation = awaiting;
            }

            [[nodiscard]] auto await_resume() const -> Value
            {
                promise_type& promise = coroutine.promise();
                if (promise.failure)
                {
                    std::rethrow_exception(promise.failure);
                }
                return std::move(*promise.result);
            }
        };
        return Awaiter{m_coroutine};
    }

private:
    explicit Task(std::coroutine_handle<promise_type> coroutine) noexcept
        : m_coroutine{coroutine}
    {
    }

    void destroy() noexcept
    {
        if (m_coroutine)
        {
            m_coroutine.destroy();
            m_coroutine = nullptr;
        }
    }

private:
    std::coroutine_handle<promise_type> m_coroutine{};
};

} // namespace gfx::assets
