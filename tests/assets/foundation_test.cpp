// The asset libraries' foundation and identities: enumerations, GUIDs, errors, redirects, the lock-free queues (alone and
// under threads), sharded counters, Task coroutines.
#include <gtest/gtest.h>

import std;
import gfx.assets;
import gfx.tests.assets_support;

namespace
{

using namespace gfx;
using namespace gfx::assets;
using namespace gfx::assets::literals;

/// Every enumerator of @p Enumeration spelled and read back.
template<class Enumeration>
auto
round_trips() -> bool
{
    for (const auto& name : EnumerationTraits<Enumeration>::NAMES)
    {
        if (from_string<Enumeration>(gfx::to_string(name.value)) != name.value)
        {
            return false;
        }
    }
    return true;
}

TEST(AssetFoundationTest, EnumerationsSpellTheirEnumerators)
{
    EXPECT_TRUE(round_trips<AssetSubsystem>());
    EXPECT_TRUE(round_trips<AssetState>());
    EXPECT_TRUE(round_trips<RequestPriority>());
    EXPECT_TRUE(round_trips<AssetErrorCode>());
    EXPECT_EQ(gfx::to_string(AssetState::READY), "READY");
    EXPECT_EQ(ENUMERATOR_COUNT<RequestPriority>, 5U);
}

TEST(AssetFoundationTest, GuidsReadAndWriteTheirCanonicalForm)
{
    // The hyphenated and plain forms, either case; everything else refused.
    constexpr AssetGuid guid = "01234567-89ab-cdef-0123-456789ABCDEF"_guid;
    static_assert(guid.high() == 0x0123456789ABCDEFULL && guid.low() == 0x0123456789ABCDEFULL);
    EXPECT_EQ(std::format("{}", guid), "01234567-89ab-cdef-0123-456789abcdef");
    EXPECT_EQ(AssetGuid::parse("0123456789abcdef0123456789abcdef"), guid);
    EXPECT_EQ(AssetGuid::parse(std::format("{}", AssetGuid{1, 2})), (AssetGuid{1, 2}));
    EXPECT_FALSE(AssetGuid::parse("01234567-89ab-cdef-0123-456789abcde"));
    EXPECT_FALSE(AssetGuid::parse("01234567-89ab-cdef-0123_456789abcdef"));
    EXPECT_FALSE(AssetGuid::parse("0123456789abcdef0123456789abcdeg"));
    EXPECT_FALSE(AssetGuid{}.is_valid());
    EXPECT_TRUE(guid.is_valid());
    EXPECT_LT((AssetGuid{1, 0}), (AssetGuid{1, 1}));
    EXPECT_NE(std::hash<AssetGuid>{}(AssetGuid{1, 2}), std::hash<AssetGuid>{}(AssetGuid{2, 1}));
}

TEST(AssetFoundationTest, TypeIdsAreHashesOfTheNames)
{
    static_assert(asset_type_id<gfx::tests::TestNumber>() == AssetTypeId::from_name("TestNumber"));
    static_assert(asset_type_id<gfx::tests::TestNumber>() != asset_type_id<gfx::tests::TestBlob>());
    static_assert(AssetType<gfx::tests::TestNumber> && AssetType<gfx::tests::TestBlob>);
    static_assert(!AssetType<int>);
}

TEST(AssetFoundationTest, ErrorsNameTheSubsystemAndEveryProblem)
{
    try
    {
        throw AssetManagerError({.subsystem = AssetSubsystem::CORE, .operation = "Test::operation", .problems = {"first", "second"}, .suggestion = "do better"});
    }
    catch (const AssetManagerError& error)
    {
        const std::string_view text = error.what();
        EXPECT_NE(text.find("[gfx::assets::CORE] Test::operation"), std::string_view::npos) << text;
        EXPECT_NE(text.find("2 problems"), std::string_view::npos) << text;
        EXPECT_NE(text.find("second"), std::string_view::npos) << text;
        EXPECT_NE(text.find("Suggestion: do better"), std::string_view::npos) << text;
        EXPECT_EQ(error.problems().size(), 2U);
    }
    EXPECT_THROW(throw_unsupported(AssetSubsystem::GRAPHICS, "Test", "SPARSE", "no", "yes"), BackendCapabilityError);
}

TEST(AssetFoundationTest, RedirectsFollowChainsAndRefuseCycles)
{
    // a → b → c: both resolve to c at once; others resolve to themselves.
    const AssetGuid a{0, 1};
    const AssetGuid b{0, 2};
    const AssetGuid c{0, 3};
    const AssetRedirects redirects{std::array{AssetRedirect{a, b}, AssetRedirect{b, c}}};
    EXPECT_EQ(redirects.resolve(a), c);
    EXPECT_EQ(redirects.resolve(b), c);
    EXPECT_EQ(redirects.resolve(c), c);
    EXPECT_EQ(redirects.size(), 2U);

    // A cycle, a GUID redirected twice and a nil GUID are reported together.
    try
    {
        const AssetRedirects broken{std::array{AssetRedirect{a, b}, AssetRedirect{b, a}, AssetRedirect{c, b}, AssetRedirect{c, a}, AssetRedirect{{}, a}}};
        ADD_FAILURE() << "accepted";
    }
    catch (const AssetManagerError& error)
    {
        const std::string_view text = error.what();
        EXPECT_NE(text.find("cycle"), std::string_view::npos) << text;
        EXPECT_NE(text.find("redirected twice"), std::string_view::npos) << text;
        EXPECT_NE(text.find("nil GUID"), std::string_view::npos) << text;
    }
}

TEST(AssetFoundationTest, BoundedQueuesAreFifoAndBounded)
{
    BoundedQueue<std::uint32_t> queue{5};
    EXPECT_EQ(queue.capacity(), 8U);
    for (std::uint32_t value = 0; value < 8; ++value)
    {
        EXPECT_TRUE(queue.try_push(value));
    }
    EXPECT_FALSE(queue.try_push(99));
    EXPECT_EQ(queue.approximate_size(), 8U);
    for (std::uint32_t value = 0; value < 8; ++value)
    {
        EXPECT_EQ(queue.try_pop(), value);
    }
    EXPECT_FALSE(queue.try_pop());
}

TEST(AssetFoundationTest, BoundedQueuesLoseNothingUnderManyProducersAndConsumers)
{
    // Eight producers push disjoint values, eight consumers pop until every value is seen once.
    constexpr std::uint32_t PRODUCERS = 8;
    constexpr std::uint32_t PER_PRODUCER = 20000;
    BoundedQueue<std::uint32_t> queue{256};
    std::vector<std::atomic<std::uint8_t>> seen(PRODUCERS * PER_PRODUCER);
    std::atomic<std::uint32_t> popped{0};
    {
        std::vector<std::jthread> threads;
        for (std::uint32_t producer = 0; producer < PRODUCERS; ++producer)
        {
            threads.emplace_back([&, producer]
                                 {
                                     for (std::uint32_t index = 0; index < PER_PRODUCER; ++index)
                                     {
                                         while (!queue.try_push(producer * PER_PRODUCER + index))
                                         {
                                             std::this_thread::yield();
                                         }
                                     }
                                 });
        }
        for (std::uint32_t consumer = 0; consumer < 8; ++consumer)
        {
            threads.emplace_back([&]
                                 {
                                     while (popped.load() < PRODUCERS * PER_PRODUCER)
                                     {
                                         if (const std::optional<std::uint32_t> value = queue.try_pop())
                                         {
                                             seen[*value].fetch_add(1);
                                             popped.fetch_add(1);
                                         }
                                         else
                                         {
                                             std::this_thread::yield();
                                         }
                                     }
                                 });
        }
    }
    EXPECT_EQ(popped.load(), PRODUCERS * PER_PRODUCER);
    EXPECT_TRUE(std::ranges::all_of(seen, [](const std::atomic<std::uint8_t>& count) { return count.load() == 1; }));
}

TEST(AssetFoundationTest, SpscRingsKeepTheProducersOrder)
{
    SpscRing<std::uint64_t> ring{64};
    std::uint64_t expected = 0;
    bool ordered = true;
    {
        std::jthread producer{[&]
                              {
                                  for (std::uint64_t value = 0; value < 200000; ++value)
                                  {
                                      while (!ring.try_push(value))
                                      {
                                          std::this_thread::yield();
                                      }
                                  }
                              }};
        while (expected < 200000)
        {
            if (const std::optional<std::uint64_t> value = ring.try_pop())
            {
                ordered = ordered && *value == expected;
                ++expected;
            }
        }
    }
    EXPECT_TRUE(ordered);
    EXPECT_FALSE(ring.try_pop());
}

TEST(AssetFoundationTest, IndexStacksTakeEveryChainPushedFromManyThreads)
{
    // Sixteen threads push single indices and chains of four; the consumer takes everything (between pushes, too).
    constexpr std::uint32_t THREADS = 16;
    constexpr std::uint32_t PER_THREAD = 4000;
    std::vector<std::atomic<std::uint32_t>> links(THREADS * PER_THREAD);
    std::vector<std::uint8_t> seen(links.size(), 0);
    IndexStack stack;
    const auto link_of = [&](std::uint32_t index) -> std::atomic<std::uint32_t>& { return links[index]; };
    std::atomic<std::uint32_t> done{0};
    std::uint32_t taken = 0;
    const auto take = [&]
    {
        for (std::uint32_t index = stack.take_all(); index != NO_ASSET_INDEX;)
        {
            const std::uint32_t next = links[index].load(std::memory_order_relaxed);
            ++seen[index];
            ++taken;
            index = next;
        }
    };
    {
        std::vector<std::jthread> threads;
        for (std::uint32_t thread = 0; thread < THREADS; ++thread)
        {
            threads.emplace_back([&, thread]
                                 {
                                     const std::uint32_t first = thread * PER_THREAD;
                                     for (std::uint32_t index = first; index < first + PER_THREAD; index += 4)
                                     {
                                         if ((index / 4) % 2 == 0)
                                         {
                                             for (std::uint32_t single = index; single < index + 4; ++single)
                                             {
                                                 stack.push(single, link_of);
                                             }
                                         }
                                         else
                                         {
                                             links[index].store(index + 1);
                                             links[index + 1].store(index + 2);
                                             links[index + 2].store(index + 3);
                                             stack.push_chain(index, index + 3, link_of);
                                         }
                                     }
                                     done.fetch_add(1);
                                 });
        }
        while (done.load() < THREADS)
        {
            take();
        }
    }
    take();
    EXPECT_EQ(taken, THREADS * PER_THREAD);
    EXPECT_TRUE(std::ranges::all_of(seen, [](std::uint8_t count) { return count == 1; }));
    EXPECT_TRUE(stack.empty());
}

TEST(AssetFoundationTest, ShardedCountersSumEveryThreadsAdditions)
{
    ShardedCounter counter;
    {
        std::vector<std::jthread> threads;
        for (std::uint32_t thread = 0; thread < 12; ++thread)
        {
            threads.emplace_back([&]
                                 {
                                     for (std::uint32_t index = 0; index < 10000; ++index)
                                     {
                                         counter.add();
                                     }
                                 });
        }
    }
    counter.add(5);
    EXPECT_EQ(counter.total(), 120005U);
    EXPECT_LT(counter_shard(), ASSET_COUNTER_SHARDS);
}

/// A coroutine waiting on @p gate, then returning @p value.
auto
waits_then_returns(std::suspend_always& gate,
                   std::coroutine_handle<>& resume,
                   int value) -> Task<int>
{
    struct Gate
    {
        std::coroutine_handle<>& resume;

        [[nodiscard]] auto await_ready() const noexcept -> bool
        {
            return false;
        }

        void await_suspend(std::coroutine_handle<> coroutine) const noexcept
        {
            resume = coroutine;
        }

        void await_resume() const noexcept
        {
        }
    };
    static_cast<void>(gate);
    co_await Gate{resume};
    co_return value;
}

auto
adds(Task<int>& first,
     int increment) -> Task<int>
{
    const int value = co_await first;
    co_return value + increment;
}

auto
throws() -> Task<int>
{
    throw std::runtime_error{"thrown in a task"};
    co_return 0;
}

TEST(AssetFoundationTest, TasksStartAtOnceAndResumeWhoAwaitsThem)
{
    // Started eagerly: suspended at its gate; the awaiting task resumes when it completes.
    std::suspend_always gate;
    std::coroutine_handle<> resume;
    Task<int> first = waits_then_returns(gate, resume, 40);
    EXPECT_FALSE(first.done());
    Task<int> second = adds(first, 2);
    EXPECT_FALSE(second.done());
    resume.resume();
    EXPECT_TRUE(first.done());
    ASSERT_TRUE(second.done());
    EXPECT_EQ(second.result(), 42);

    // An exception travels to result().
    Task<int> failing = throws();
    EXPECT_TRUE(failing.done());
    EXPECT_THROW(static_cast<void>(failing.result()), std::runtime_error);

    // Destroyed while suspended: nothing leaks or runs.
    std::coroutine_handle<> abandoned;
    {
        Task<int> pending = waits_then_returns(gate, abandoned, 1);
        EXPECT_FALSE(pending.done());
    }
    EXPECT_TRUE(Task<int>{}.done());
}

} // namespace
